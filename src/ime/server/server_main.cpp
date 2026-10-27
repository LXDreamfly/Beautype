#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <string>
#include <thread>  // 异步部署/同步/设置窗线程

#include <windows.h>
#include <tlhelp32.h>  // PetPreviewProcessExists（进程级去重，防桌宠双开）
#include <shellapi.h>
#include <shellscalingapi.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

// WTL 全局模块对象：官方 WeaselServer.cpp:19 定义 CAppModule _Module;
// WeaselServerImpl::Run() 的 CMessageLoop 依赖它（WTL header-only，无 wtl.lib）。
#include <atlbase.h>
#include <WTL/atlapp.h>
CAppModule _Module;

#include <WeaselIPC.h>
#include <WeaselUtility.h>

#include "engine/rime_engine.h"
#include "log/log.h"
#include "fs_util.h"
#include "i18n/strings.h"
#include "skin/theme.h"
#include "skin/skin_applier.h"
#include "server/beautype_handler.h"
#include "server/pet_push_server.h"
#include "ui/candidate_window.h"
#include "updater/updater.h"
// 设置面板已搬到独立进程 BeautypeDeployer.exe（/settings）；server 内不再直接跑
// RunSettingsDialog（hang 隔离），故不再 include settings_window.h。

// 出厂默认桌宠皮肤文件名（统一约定，勿散落硬编码）。
// 以后想换默认动画：把新做好的 .riv 命名为 beautype_pet.riv 替换安装包里的文件即可，
// 无需改代码。改名时全局搜索 kDefaultRivName 同步（server/text_service/pet_preview/install.nsi）。
inline constexpr wchar_t kDefaultRivName[] = L"beautype_pet.riv";

static LONG WINAPI BeautypeUnhandledFilter(EXCEPTION_POINTERS* ep) {
  wchar_t dir[MAX_PATH] = {};
  ExpandEnvironmentStringsW(L"%TEMP%\\rime.beautype", dir, MAX_PATH);
  CreateDirectoryW(dir, nullptr);
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t name[MAX_PATH] = {};
  _snwprintf_s(name, MAX_PATH,
               L"%s\\BeautypeServer-%04d%02d%02d-%02d%02d%02d.%lu.dmp", dir,
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
               GetCurrentProcessId());
  HANDLE f = CreateFileW(name, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) {
    MINIDUMP_EXCEPTION_INFORMATION info{};
    info.ExceptionPointers = ep;
    info.ThreadId = GetCurrentThreadId();
    info.ClientPointers = TRUE;
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                      MiniDumpNormal, &info, nullptr, nullptr);
    CloseHandle(f);
  }
  return EXCEPTION_EXECUTE_HANDLER;
}

// 放在 namespace 开头：BuildTrayMenu/TrayWindowProc 等函数定义在其后。
enum {
  IDM_ASCII_TOGGLE = 1001,  // 中英切换
  IDM_SCHEMA = 1002,        // 方案（父菜单，子项 1100+）
  IDM_SETTINGS = 1003,      // 设置面板（settings_window）
  IDM_DEPLOY = 1004,        // 重新部署（异步 + 完成通知）
  IDM_DICT = 1005,          // 字典管理（备份/查看词典）
  IDM_SYNC = 1006,
  IDM_USERCONFIG = 1007,
  IDM_LOGDIR = 1008,        // 打开日志目录
  IDM_EXIT = 1009,          // 退出
  IDM_PET_TOP = 1010,       // 置顶桌宠（系统托盘菜单；找回置顶入口：桌宠被遮挡/屏外时拉回）
  IDM_PET_TOP_LANGBAR = 1011, // 置顶桌宠（TSF 语言栏右键菜单，同一置顶逻辑，经 TrayCommand IPC 到达）
  IDM_CHECK_UPDATE = 1012,  // 检查更新（托盘 + TSF 语言栏共用：GitHub Releases 主源 + 镜像兜底）
  IDM_LANG_ZH = 1013,       // 界面语言：中文（仅服务进程内存态 + 写配置）
  IDM_LANG_EN = 1014,       // 界面语言：英文
  IDM_SCHEMA_BASE = 1100,   // 方案子菜单起始（+i = 第 i 个方案）
};
constexpr UINT kTrayMsg = WM_APP + 100;
constexpr UINT kApplyThemeMsg = WM_APP + 101;  // 设置窗保存后：主线程换肤

namespace {

bool IsSystemDarkMode() {
  HKEY key = nullptr;
  DWORD value = 1, size = sizeof(value);
  if (::RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &key) == ERROR_SUCCESS) {
    ::RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, nullptr,
                       reinterpret_cast<LPBYTE>(&value), &size);
    ::RegCloseKey(key);
  }
  return value == 0;
}

// ---- 托盘辅助窗口 ----
// 官方用 SystemTraySDK 的内部窗口处理托盘消息并弹出资源菜单（IDR_MENU_POPUP，
// WeaselTrayIcon.cpp:22-38）；我们用代码构建弹出菜单（官方菜单项同款），
// TrackPopupMenu 的命令经 WM_COMMAND 回 ServerImpl 窗口（OnCommand 分发
// AddMenuHandler，WeaselServerImpl.cpp:110-132）。
// 全局状态（main 内装配后填充）：
struct TrayState {
  HWND server_hwnd = nullptr;            // ServerImpl 窗口（WM_COMMAND 去向）
  HWND tray_hwnd = nullptr;              // 托盘辅助窗口（kApplyThemeMsg 去向）
  weasel::Server* server = nullptr;      // Stop() 用
  ime::server::BeautypeHandler* handler = nullptr;
  ime::RimeEngine* engine = nullptr;
  ime::ui::CandidateWindow* win = nullptr;
  std::string user_dir;
  std::string log_path;
  std::string config_dir;                // theme.yaml 目录（换肤重载用）
  bool dark = false;
  NOTIFYICONDATAW nid{};                 // 托盘通知（balloon）用
};
TrayState g_tray;

// 托盘气泡通知（官方 WeaselTrayIcon::ShowBalloon 语义；部署/同步完成提示）
void NotifyBalloon(const wchar_t* title, const wchar_t* text) {
  NOTIFYICONDATAW& nid = g_tray.nid;
  nid.uFlags = NIF_INFO;
  wcscpy_s(nid.szInfoTitle, title);
  wcscpy_s(nid.szInfo, text);
  nid.dwInfoFlags = NIIF_INFO;
  ::Shell_NotifyIconW(NIM_MODIFY, &nid);
  nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;  // 还原基础标志
}

// 构建托盘弹出菜单（方案子菜单动态：引擎 schema 列表）
HMENU BuildTrayMenu() {
  HMENU menu = ::CreatePopupMenu();
  ime::i18n::ReloadLanguage();
  using ime::i18n::Str;
  const bool en = ime::i18n::IsEnglish();
  ::AppendMenuW(menu, MF_STRING, IDM_ASCII_TOGGLE,
                ime::i18n::TrW(Str::kMenuAsciiToggle));
  // 方案子菜单（引擎 schema 列表）
  HMENU schema_menu = ::CreatePopupMenu();
  if (g_tray.engine != nullptr) {
    const auto schemas = g_tray.engine->GetSchemaList();
    for (std::size_t i = 0; i < schemas.size() && i < 16; ++i) {
      const std::string& id = schemas[i];
      std::wstring name(id.begin(), id.end());
      ::AppendMenuW(schema_menu, MF_STRING, IDM_SCHEMA_BASE + static_cast<UINT>(i),
                    name.c_str());
    }
  }
  ::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(schema_menu),
                ime::i18n::TrW(Str::kMenuSchema));
  ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  ::AppendMenuW(menu, MF_STRING, IDM_DEPLOY, ime::i18n::TrW(Str::kMenuDeploy));
  ::AppendMenuW(menu, MF_STRING, IDM_CHECK_UPDATE,
                ime::i18n::TrW(Str::kMenuCheckUpdate));
  ::AppendMenuW(menu, MF_STRING, IDM_DICT, ime::i18n::TrW(Str::kMenuDictionary));
  ::AppendMenuW(menu, MF_STRING, IDM_SYNC, ime::i18n::TrW(Str::kMenuSync));
  ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  ::AppendMenuW(menu, MF_STRING, IDM_SETTINGS, ime::i18n::TrW(Str::kMenuSettings));
  ::AppendMenuW(menu, MF_STRING, IDM_USERCONFIG,
                ime::i18n::TrW(Str::kMenuUserDir));
  ::AppendMenuW(menu, MF_STRING, IDM_LOGDIR, ime::i18n::TrW(Str::kMenuLogDir));
  const bool pet_running = ::FindWindowW(L"BeautypePetPreview", nullptr) != nullptr;
  ::AppendMenuW(menu, MF_STRING | (pet_running ? 0 : MF_GRAYED), IDM_PET_TOP,
                ime::i18n::TrW(Str::kMenuPinPet));
  ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

  HMENU lang_menu = ::CreatePopupMenu();
  if (lang_menu != nullptr) {
    ::AppendMenuW(lang_menu, MF_STRING | (en ? 0 : MF_CHECKED), IDM_LANG_ZH,
                  ime::i18n::TrW(Str::kLanguageChinese));
    ::AppendMenuW(lang_menu, MF_STRING | (en ? MF_CHECKED : 0), IDM_LANG_EN,
                  ime::i18n::TrW(Str::kLanguageEnglish));
    ::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(lang_menu),
                  ime::i18n::TrW(Str::kLanguageMenuTitle));
  }
  ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  ::AppendMenuW(menu, MF_STRING, IDM_EXIT, ime::i18n::TrW(Str::kMenuExit));
  return menu;
}

// 弹输入法菜单（托盘/候选窗右键共用）：光标位置 TrackPopupMenu，
// 命令经 WM_COMMAND 回 ServerImpl 窗口（OnCommand 分发 AddMenuHandler）。
void PopTrayMenu() {
  POINT pt;
  ::GetCursorPos(&pt);
  HMENU menu = BuildTrayMenu();
  HWND owner = g_tray.tray_hwnd != nullptr ? g_tray.tray_hwnd : g_tray.server_hwnd;
  if (owner != nullptr) {
    ::SetForegroundWindow(owner);
    const UINT cmd = static_cast<UINT>(
        ::TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                         pt.x, pt.y, 0, owner, nullptr));
    if (cmd != 0 && g_tray.server_hwnd != nullptr) {
      ::PostMessageW(g_tray.server_hwnd, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
    }
  }
  ::DestroyMenu(menu);
}

LRESULT CALLBACK TrayWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (msg == kTrayMsg) {
    switch (LOWORD(lParam)) {
      case WM_RBUTTONUP:
      case NIN_SELECT:
      case WM_LBUTTONUP: {
        PopTrayMenu();
        return 0;
      }
    }
  } else if (msg == kApplyThemeMsg) {
    // 设置窗保存：主线程重载 theme.yaml → 候选窗换肤（手动主题优先）
    if (g_tray.win != nullptr && !g_tray.config_dir.empty()) {
      ime::skin::Theme t = ime::skin::DefaultTheme();
      const auto yaml = std::filesystem::path(g_tray.config_dir) / "theme.yaml";
      if (std::filesystem::exists(yaml) &&
          ime::skin::LoadThemeFromYaml(yaml.string(), &t)) {
        g_tray.win->SetTheme(t);
        if (::ime::g_log != nullptr) {
          ::ime::LogF( "[server] 设置保存：候选窗已换肤（%s）\n",
                       t.name.c_str());
        }
      }
    }
    return 0;
  } else if (msg >= ime::updater::kMsgUpdateFound &&
             msg <= ime::updater::kMsgUpdateDone) {
    // 自动更新流程消息（检查完成/发现新版/下载完成/失败）转发给更新模块
    ime::updater::HandleUpdateMessage(hwnd, msg);
    return 0;
  } else if (msg == WM_SETTINGCHANGE) {
    // 深色模式跟随（AppsUseLightTheme 变化；手动主题优先）
    if (g_tray.win != nullptr && g_tray.dark) {
      const bool dark = IsSystemDarkMode();
      if (dark != g_tray.dark) {
        g_tray.dark = dark;
        ime::skin::Theme t = ime::skin::DefaultTheme();
        const auto yaml = std::filesystem::path(g_tray.config_dir) / "theme.yaml";
        if (std::filesystem::exists(yaml))
          ime::skin::LoadThemeFromYaml(yaml.string(), &t);
        if (dark) {
          t.colors.background = 0xFF2B2B2B;
          t.colors.text = 0xFFE6E6E6;
          t.colors.highlight_text = 0xFFFFFFFF;
          t.colors.highlight_background = 0xFF4A4A4A;
        }
        g_tray.win->SetTheme(t);
        if (::ime::g_log != nullptr) {
          ::ime::LogF( "[server] 深色模式切换：%s\n",
                       dark ? "dark" : "light");
        }
      }
    }
    return 0;
  }
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

// 创建托盘辅助窗口（注册类 + 建窗；消息由 ServerImpl 同一线程的消息循环泵送）
HWND CreateTrayWindow(HINSTANCE hinst) {
  static const wchar_t kTrayWndClass[] = L"BeautypeTrayHost";
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = TrayWindowProc;
  wc.hInstance = hinst;
  wc.lpszClassName = kTrayWndClass;
  ::RegisterClassExW(&wc);
  return ::CreateWindowExW(0, kTrayWndClass, L"", WS_POPUP, 0, 0, 0, 0,
                           nullptr, nullptr, hinst, nullptr);
}

// 日志（仅 %APPDATA%\Beautype\rime_server.log 文件日志；正式版 WIN32 子系统无 stdout）
#define LOG(fmt, ...)                                                         \
  do {                                                                        \
    if (::ime::g_log != nullptr) {                                            \
      ::ime::LogF( fmt, ##__VA_ARGS__);                         \
      std::fflush(::ime::g_log);                                              \
    }                                                                         \
  } while (0)

// ---- 拉起桌宠（M4 集成：装完即用） ----
// 读注册表 InstallDir（NSIS 默认 32 位视图写入 → KEY_WOW64_32KEY 读，
// 对齐 text_service.cpp RimeServerInstallDir 语义）→ 检查 $dir\pet\ 下
// pet_preview.exe + 默认皮肤 riv 存在 → ShellExecuteW 拉起（传 riv 路径参数）。
// 桌宠自带单实例互斥（重复拉起自动退出）+ PushServer 退避重连（乱序启动安全）。
// 失败只记日志不影响输入法（桌宠是附属功能，降级为无桌宠）。
std::wstring BeautypeInstallDirForPet() {
  HKEY key = nullptr;
  if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Beautype", 0,
                      KEY_READ | KEY_WOW64_32KEY, &key) != ERROR_SUCCESS) {
    return {};
  }
  wchar_t buf[MAX_PATH] = {};
  DWORD size = sizeof(buf);
  const LSTATUS r = ::RegGetValueW(key, nullptr, L"InstallDir", RRF_RT_REG_SZ,
                                   nullptr, buf, &size);
  ::RegCloseKey(key);
  if (r != ERROR_SUCCESS || buf[0] == L'\0') return {};
  std::wstring dir(buf);
  while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L' ')) dir.pop_back();
  return dir;
}

// 桌宠进程是否已存在（CreateToolhelp32 按进程名匹配 pet_preview.exe）。
// 进程启动远早于窗口创建：连续两次 ImeActivated 时，第二次检查窗口类可能还没
// 建好（FindWindowW 查不到），进程级检查在拉起瞬间即命中，避免"固定开两个桌宠"。
bool PetPreviewProcessExists() {
  HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  bool found = false;
  if (::Process32FirstW(snap, &pe)) {
    do {
      if (_wcsicmp(pe.szExeFile, L"pet_preview.exe") == 0) {
        found = true;
        break;
      }
    } while (::Process32NextW(snap, &pe));
  }
  ::CloseHandle(snap);
  return found;
}

void LaunchPetIfInstalled() {
  if (::FindWindowW(L"BeautypePetPreview", nullptr) != nullptr ||
      PetPreviewProcessExists()) {
    LOG("[server] 桌宠已在运行，跳过重复拉起\n");
    return;
  }
  const std::wstring dir = BeautypeInstallDirForPet();
  if (dir.empty()) {
    LOG("[server] 注册表无 Beautype InstallDir，跳过拉起桌宠\n");
    return;
  }
  const std::wstring exe = dir + L"\\pet\\pet_preview.exe";
  const std::wstring riv = dir + L"\\pet\\" + kDefaultRivName;
  if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(riv.c_str()) == INVALID_FILE_ATTRIBUTES) {
    LOG("[server] 桌宠组件缺失（%ls / %ls），跳过拉起（输入法正常，仅无桌宠）\n",
        exe.c_str(), riv.c_str());
    return;
  }
  const std::wstring args = L"\"" + riv + L"\"";
  const HINSTANCE hr = ::ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(),
                                       dir.c_str(), SW_SHOWNORMAL);
  const intptr_t ret = reinterpret_cast<intptr_t>(hr);
  LOG("[server] 拉起桌宠 pet_preview.exe ret=%lld（组件: %ls）\n",
      static_cast<long long>(ret), exe.c_str());
  if (ret <= 32) {
    LOG("[server] 警告: 桌宠拉起失败（ShellExecute 错误码 %lld）\n",
        static_cast<long long>(ret));
  }
}

std::string ToUtf8(const std::filesystem::path& p) {
  const std::wstring ws = p.wstring();
  const int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
  std::string s(n > 1 ? static_cast<std::size_t>(n - 1) : 0, '\0');
  if (n > 1)
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, &s[0], n, nullptr, nullptr);
  return s;
}

std::filesystem::path UserDataDir() {
  const char* appdata = std::getenv("APPDATA");
  if (appdata == nullptr || *appdata == '\0')
    return std::filesystem::current_path() / "user";
  return std::filesystem::path(appdata) / "Beautype" / "user";
}

// 共享数据目录（同 demo main：exe 上溯 data/rime → 安装版命中）
std::filesystem::path FindSharedDataDir() {
  if (const wchar_t* env = _wgetenv(L"RIME_SHARED_DATA_DIR"); env != nullptr && *env != L'\0')
    return std::filesystem::path(env);
  const std::filesystem::path kOwn("data/rime");
  wchar_t buf[MAX_PATH] = {};
  if (GetModuleFileNameW(nullptr, buf, MAX_PATH) > 0) {
    std::filesystem::path dir = std::filesystem::path(buf).parent_path();
    for (int i = 0; i < 6 && !dir.empty(); ++i, dir = dir.parent_path()) {
      const auto own = dir / kOwn;
      if (std::filesystem::is_directory(own))
        return own;
    }
  }
  return kOwn;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR lpstrCmdLine, int) {
  if (!wcscmp(lpstrCmdLine, L"/userdir")) {
    const auto root = UserDataDir().parent_path();  // %APPDATA%\Beautype（user 的上层）
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    // 官方 explore() 实现（WeaselServerApp.h:25-29）：ShellExecuteW explore + 引号路径
    const std::wstring quoted(L"\"" + root.wstring() + L"\"");
    ::ShellExecuteW(nullptr, L"explore", quoted.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return 0;
  }
  bool quit = !wcscmp(lpstrCmdLine, L"/q") || !wcscmp(lpstrCmdLine, L"/quit");
  if (quit) {
    weasel::Client client;
    if (client.Connect()) {  // 连接到正在运行的服务
      client.ShutdownServer();  // 优雅关闭服务
      // 重试最多 10 次，确保服务完全关闭
      int retry = 0;
      while (client.Connect() && retry < 10) {
        client.ShutdownServer();
        retry++;
        Sleep(50);
      }
    }
    return 0;
  }

  if (__argv == nullptr) {
    static char argv0_buf[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, argv0_buf, MAX_PATH) == 0) {
      argv0_buf[0] = '\0';
    }
    static char* argv_storage[2] = { argv0_buf, nullptr };
    __argc = 1;
    __argv = argv_storage;
  }

  if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
    SetProcessDPIAware();
  ::SetUnhandledExceptionFilter(BeautypeUnhandledFilter);

  _Module.Init(nullptr, ::GetModuleHandleW(nullptr));

  // ---- 单实例（官方同款互斥体） ----
  const std::wstring instance_name = L"(Beautype)Rime-Server-" + getUsername();
  HANDLE h_mutex = ::CreateMutexW(nullptr, FALSE, instance_name.c_str());
  if (::GetLastError() == ERROR_ALREADY_EXISTS) {
    LOG("[server] 已有 Beautype 服务进程在运行，退出");
    return 0;
  }
  // 部署器/安装器运行中（写 user 数据）时，本服务推迟部署类操作，避免数据竞争
  HANDLE h_deploy_mutex = ::CreateMutexW(nullptr, TRUE, L"BeautypeDeployerMutex");
  const bool deployer_running =
      (h_deploy_mutex != nullptr && ::GetLastError() == ERROR_ALREADY_EXISTS);
  if (h_deploy_mutex != nullptr) ::CloseHandle(h_deploy_mutex);
  if (deployer_running)
    LOG("[server] 部署器正在运行（BeautypeDeployerMutex），延迟部署类操作\n");

  // ---- 目录 + 日志 ----
  const auto user_dir = UserDataDir();
  std::error_code ec;
  std::filesystem::create_directories(user_dir, ec);
  const auto log_path = user_dir.parent_path() / "BeautypeServer.log";
  // 日志轮转：当前文件 >10MB → 删旧 .1 → 改名 .1。磁盘上限≈20MB/份
  // （.1 保留上次历史、下次轮转被删；测试期也能收敛既有大日志存量）
  {
    const auto log_path1 = user_dir.parent_path() / "BeautypeServer.log.1";
    if (std::filesystem::file_size(log_path, ec) > 10LL * 1024 * 1024) {
      std::filesystem::remove(log_path1, ec);
      std::filesystem::rename(log_path, log_path1, ec);
    }
  }
  ::ime::g_log = std::fopen(ToUtf8(log_path).c_str(), "a");
  // 日志级别：默认随构建（测试 0 全量 / 发布 1 INFO 起）；
  // config\log_level 文本文件显式覆盖（排障写 0 重启即全量复现）
  {
    const auto lv_path = user_dir.parent_path() / "config" / "log_level";
    std::ifstream lf(lv_path);
    int lv = -1;
    if (lf >> lv) ::ime::SetLogLevel(lv);
    LOG("[server] 日志级别=%d（%s）\n", ::ime::GetLogLevel(),
        lf ? "config 覆盖" : "默认随构建");
  }
  LOG("[server] Beautype IME server starting\n");

  const std::string shared_data_dir = ToUtf8(FindSharedDataDir());

  // ---- 引擎（雾凇拼音默认，方案切换走引擎） ----
  ime::RimeEngine engine;
  if (!engine.Initialize(shared_data_dir, ToUtf8(user_dir), "rime_ice")) {
    LOG("[server] FAIL: 引擎初始化失败（shared=%s user=%s）\n",
        shared_data_dir.c_str(), ToUtf8(user_dir).c_str());
    return 1;
  }
  LOG("[server] librime %s 就绪（shared=%s）\n", engine.version().c_str(),
      shared_data_dir.c_str());

  // ---- 主题（%APPDATA%\Beautype\config\theme.yaml；缺省落盘默认主题） ----
  const auto config_dir = user_dir.parent_path() / "config";
  std::filesystem::create_directories(config_dir, ec);
  ime::skin::Theme theme = ime::skin::DefaultTheme();
  const auto theme_yaml = config_dir / "theme.yaml";
  if (std::filesystem::exists(theme_yaml) &&
      ime::skin::LoadThemeFromYaml(ToUtf8(theme_yaml), &theme)) {
    LOG("[server] 主题已加载: %s\n", theme.name.c_str());
  } else {
    ime::skin::ApplyThemeToConfig(theme, ToUtf8(config_dir));
  }

  bool user_saved = std::filesystem::exists(config_dir / L"user_theme.saved");
  if (!user_saved) {
    const auto presets_dir = config_dir / L"presets";
    if (std::filesystem::exists(presets_dir)) {
      std::error_code pec;
      for (const auto& entry :
           std::filesystem::directory_iterator(presets_dir, pec)) {
        if (pec) break;
        if (entry.is_regular_file(pec) &&
            entry.path().extension() == L".yaml") {
          user_saved = true;
          break;
        }
      }
    }
  }
  if (!user_saved) {
    const ime::skin::Theme def = ime::skin::DefaultTheme();
    user_saved = (theme.colors.background != def.colors.background ||
                  theme.colors.text != def.colors.text ||
                  theme.colors.highlight_text != def.colors.highlight_text ||
                  theme.colors.highlight_background !=
                      def.colors.highlight_background ||
                  theme.font.family != def.font.family ||
                  theme.skin.mode != def.skin.mode);
  }
  if (user_saved) {
    std::filesystem::path newest_preset;
    std::filesystem::file_time_type newest_ft{};
    const auto presets_dir = config_dir / L"presets";
    if (std::filesystem::exists(presets_dir)) {
      std::error_code pec;
      for (const auto& entry :
           std::filesystem::directory_iterator(presets_dir, pec)) {
        if (pec) break;
        if (!entry.is_regular_file(pec)) continue;
        if (entry.path().extension() != L".yaml") continue;
        const auto ft = entry.last_write_time(pec);
        if (newest_preset.empty() || ft > newest_ft) {
          newest_preset = entry.path();
          newest_ft = ft;
        }
      }
    }
    if (!newest_preset.empty()) {
      ime::skin::Theme saved = theme;
      if (ime::skin::LoadThemeFromYaml(ToUtf8(newest_preset), &saved)) {
        saved.background_image = theme.background_image;
        saved.skin.role_image  = theme.skin.role_image;
        saved.skin.frame_image = theme.skin.frame_image;
        theme = saved;
        LOG("[server] 自动读取用户最新配置: %s (图片路径保留自 theme.yaml)\n",
            newest_preset.filename().string().c_str());
      }
    }
    g_tray.dark = false;
  }

  if (!user_saved) {
    const bool dark = IsSystemDarkMode();
    g_tray.dark = dark;
    if (dark) {
      theme.colors.background = 0xFF2B2B2B;          // 深底
      theme.colors.text = 0xFFE6E6E6;                // 浅字
      theme.colors.highlight_text = 0xFFFFFFFF;
      theme.colors.highlight_background = 0xFF4A4A4A;
      LOG("[server] 深色模式：应用深色主题\n");
    }
  }

  ime::ui::CandidateWindow cand_win;
  cand_win.SetTheme(theme);
  cand_win.SetConfigDir(ToUtf8(config_dir));
  cand_win.SetSchemaTitle("rime_ice");

  // ---- RequestHandler（引擎 + 候选窗联动） ----
  ime::server::BeautypeHandler handler(engine, cand_win);

  handler.set_global_ascii_mode(false);

  // ---- 桌宠事件推送服务器（M3-4）----
  // TCP loopback 随机端口 + token 鉴权 + 端口文件
  // （%LOCALAPPDATA%\rime_beautify\runtime\ime.port.json）；
  // 桌宠连接后，ProcessKeyEvent 把真实按键转发过去（istyping 打字动画 +
  // 按键 HUD）。失败不影响输入法主功能（桌宠降级为无动画）。
  ime::server::PetPushServer pet_push;
  if (!pet_push.Start()) {
    LOG("[server] 警告: 桌宠推送服务器启动失败（桌宠将无打字动画/按键 HUD）\n");
  }
  handler.set_pet_push(&pet_push);
  handler.set_pet_launcher([]() { LaunchPetIfInstalled(); });
  // Deployer 经 IPC 发 StartMaintenance → handler.StartMaintenance → 本回调 NIM_ADD；
  // EndMaintenance → NIM_DELETE（默认隐藏态）。server 内不再自己弹 UI/重 IO。
  handler.set_maintenance_listener([](bool on) {
    if (on) {
      ::Shell_NotifyIconW(NIM_ADD, &g_tray.nid);
      LOG("[server] 维护模式：托盘图标短暂显示（Deployer 运行中）\n");
    } else {
      ::Shell_NotifyIconW(NIM_DELETE, &g_tray.nid);
      LOG("[server] 维护结束：托盘图标收回（恢复默认隐藏）\n");
    }
  });
  pet_push.SetOnPetBye([&handler]() {
    handler.SetPetUserExited();
    LOG("[server] 用户已主动退出桌宠，本次服务不再自动拉起（重启服务恢复）\n");
  });

  cand_win.SetClickCallback([&handler](int index) {
    handler.SelectCandidateOnCurrentPage(static_cast<size_t>(index),
                                         handler.shown_session());
    INPUT inputs[2] = {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki = {VK_SELECT, 0, 0, 0, 0};
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki = {VK_SELECT, 0, KEYEVENTF_KEYUP, 0, 0};
    ::SendInput(2, inputs, sizeof(INPUT));
  });
  cand_win.SetScrollCallback([&handler](bool up) {
    handler.ChangePage(up, handler.shown_session(), nullptr);
  });
  cand_win.SetRightClickCallback([]() { PopTrayMenu(); });

  // ---- 官方 IPC Server（WeaselServerImpl：管道 + 消息窗口 + 托盘刷新） ----
  weasel::Server server;
  server.SetRequestHandler(&handler);

  // ---- g_tray 装配（托盘辅助窗口 + 异步动作共用） ----
  g_tray.handler = &handler;
  g_tray.engine = &engine;
  g_tray.win = &cand_win;
  g_tray.user_dir = ToUtf8(user_dir);
  g_tray.log_path = ToUtf8(log_path);

  server.AddMenuHandler(IDM_ASCII_TOGGLE, [&handler]() -> bool {
    // 中英切换：所有会话 ascii_mode 翻转（托盘全局语义）
    const bool now = handler.global_ascii_mode();
    handler.SetAsciiModeForAll(!now);
    handler.set_global_ascii_mode(!now);
    return true;
  });
  // execute(WeaselDeployer.exe, args)：设置/部署/同步全在独立进程，server 内无 UI/重 IO，
  // 根除"打开设置面板宿主进程 AppHang"）。维护期图标由 handler.StartMaintenance/
  auto LaunchDeployer = [](const wchar_t* arg) {
    wchar_t exe_path[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    const std::filesystem::path deployer =
        std::filesystem::path(exe_path).parent_path() / L"BeautypeDeployer.exe";
    if (!std::filesystem::exists(deployer)) {
      LOG("[server] FAIL: BeautypeDeployer.exe 不存在（%ls）\n", deployer.c_str());
      return;
    }
    ::ShellExecuteW(nullptr, L"open", deployer.c_str(), arg, nullptr, SW_SHOWNORMAL);
  };
  // 重新部署：ShellExecute 独立进程 Deployer（部署/维护全在 Deployer 进程）
  server.AddMenuHandler(IDM_DEPLOY, [&]() -> bool {
    LaunchDeployer(L"/deploy");
    return true;
  });
  server.AddMenuHandler(IDM_DICT, []() -> bool {
    ::ShellExecuteW(nullptr, L"open", L"explorer.exe",
                    std::wstring(L"/select,\"").append(
                        std::wstring(g_tray.user_dir.begin(),
                                     g_tray.user_dir.end()))
                        .append(L"\"")
                        .c_str(),
                    nullptr, SW_SHOWNORMAL);
    return true;
  });
  server.AddMenuHandler(IDM_SYNC, [&]() -> bool {
    LaunchDeployer(L"/sync");
    return true;
  });
  server.AddMenuHandler(IDM_USERCONFIG, []() -> bool {
    ::ShellExecuteW(nullptr, L"open", L"explorer.exe",
                    std::wstring(g_tray.user_dir.begin(), g_tray.user_dir.end())
                        .c_str(),
                    nullptr, SW_SHOWNORMAL);
    return true;
  });
  server.AddMenuHandler(IDM_LOGDIR, []() -> bool {
    const std::wstring log_path(g_tray.log_path.begin(), g_tray.log_path.end());
    ::ShellExecuteW(nullptr, L"open", L"explorer.exe",
                    std::wstring(L"/select,\"").append(log_path).append(L"\"").c_str(),
                    nullptr, SW_SHOWNORMAL);
    return true;
  });
  auto topmost_pet = []() -> bool {
    HWND pet = ::FindWindowW(L"BeautypePetPreview", nullptr);
    if (pet == nullptr) {
      LOG("[server] 置顶桌宠：未找到桌宠窗口（菜单已置灰，正常不可达）\n");
      return true;
    }
    RECT rc{};
    ::GetWindowRect(pet, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    const POINT c{ rc.left + w / 2, rc.top + h / 2 };
    MONITORINFO mi{ sizeof(mi) };
    const bool visible =
        ::GetMonitorInfoW(::MonitorFromPoint(c, MONITOR_DEFAULTTONEAREST), &mi) &&
        c.x >= mi.rcWork.left && c.x < mi.rcWork.right &&
        c.y >= mi.rcWork.top && c.y < mi.rcWork.bottom;
    const UINT flags = SWP_NOSIZE | SWP_NOACTIVATE;
    if (!visible) {
      // 屏外 → 回移主屏右下角（对齐 pet_preview 默认右下角语义：工作区 - 尺寸 - 20px）
      RECT work{};
      ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
      constexpr int kPetMargin = 20;
      ::SetWindowPos(pet, HWND_TOPMOST, work.right - w - kPetMargin,
                     work.bottom - h - kPetMargin, 0, 0, flags);
      LOG("[server] 置顶桌宠：窗口在屏外，回移主屏右下角 (%d,%d) 并置顶\n",
          work.right - w - kPetMargin, work.bottom - h - kPetMargin);
    } else {
      ::SetWindowPos(pet, HWND_TOPMOST, 0, 0, 0, 0, flags | SWP_NOMOVE);
      LOG("[server] 置顶桌宠：已置顶（窗口 (%d,%d) %dx%d）\n", rc.left, rc.top, w, h);
    }
    return true;
  };
  server.AddMenuHandler(IDM_PET_TOP, topmost_pet);
  server.AddMenuHandler(IDM_PET_TOP_LANGBAR, topmost_pet);
  // 检查更新（托盘 + 语言栏共用）：异步检查 GitHub Releases，结果回调托盘窗口
  server.AddMenuHandler(IDM_CHECK_UPDATE, [&]() -> bool {
    ime::updater::StartCheckUpdate(g_tray.tray_hwnd);
    return true;
  });
  // 设置面板：ShellExecute 独立进程 Deployer（/settings 开 RunSettingsDialog；
  // 设置窗口在 Deployer 进程，server 内无窗口/消息循环，hang 不传染宿主进程。
  // theme.yaml 写盘后由文件监听线程 PostMessage kApplyThemeMsg 换肤）
  server.AddMenuHandler(IDM_SETTINGS, [&]() -> bool {
    LaunchDeployer(L"/settings");
    return true;
  });
  // 界面语言：仅切换服务进程内存态并写配置；TSF DLL / Deployer 下次启动或打开窗口时读取。
  auto set_tray_language = [](ime::i18n::Lang lang) -> bool {
    ime::i18n::SetLanguage(lang);
    wcscpy_s(g_tray.nid.szTip,
             ime::i18n::TrW(ime::i18n::Str::kBrandDescription));
    if (g_tray.tray_hwnd != nullptr) {
      g_tray.nid.uFlags = NIF_TIP;
      ::Shell_NotifyIconW(NIM_MODIFY, &g_tray.nid);
    }
    return true;
  };
  server.AddMenuHandler(IDM_LANG_ZH, [set_tray_language]() -> bool {
    return set_tray_language(ime::i18n::Lang::Zh);
  });
  server.AddMenuHandler(IDM_LANG_EN, [set_tray_language]() -> bool {
    return set_tray_language(ime::i18n::Lang::En);
  });
  server.AddMenuHandler(IDM_EXIT, [&server]() -> bool {
    server.Stop();
    return true;
  });
  // 方案切换（官方托盘「方案」子菜单 → SelectSchema 全部会话；
  // 候选窗 schema 标题同步，DLL 状态经下次响应回传）
  {
    const auto schemas = engine.GetSchemaList();
    for (std::size_t i = 0; i < schemas.size() && i < 16; ++i) {
      const std::string sid = schemas[i];
      server.AddMenuHandler(
          IDM_SCHEMA_BASE + static_cast<UINT>(i),
          [&handler, &cand_win, sid]() -> bool {
            handler.SelectSchemaForAll(sid);
            cand_win.SetSchemaTitle(sid);
            LOG("[server] 方案切换 → %s", sid.c_str());
            return true;
          });
    }
  }

  const HWND server_hwnd = server.Start();
  if (server_hwnd == nullptr) {
    LOG("[server] FAIL: 服务窗口创建失败\n");
    engine.Finalize();
    return 1;
  }
  g_tray.server_hwnd = server_hwnd;
  g_tray.server = &server;

  // ---- 右下角托盘（Shell_NotifyIcon；消息由辅助窗口处理 → 弹出菜单） ----
  const HWND tray_hwnd = CreateTrayWindow(GetModuleHandleW(nullptr));
  g_tray.tray_hwnd = tray_hwnd;
  g_tray.config_dir = ToUtf8(config_dir);
  NOTIFYICONDATAW& nid = g_tray.nid;
  nid.cbSize = sizeof(nid);
  nid.hWnd = tray_hwnd;
  nid.uID = 1;
  nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  nid.uCallbackMessage = kTrayMsg;
  // 从同目录加载 Beautype logo（与 exe 同目录部署；LR_LOADFROMFILE 外部资源，免嵌入 rc）
  {
    wchar_t exe_path[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    std::filesystem::path icon_path = std::filesystem::path(exe_path).parent_path() / L"beautype-logo.ico";
    nid.hIcon = reinterpret_cast<HICON>(
        ::LoadImageW(nullptr, icon_path.c_str(), IMAGE_ICON, 0, 0,
                     LR_LOADFROMFILE | LR_DEFAULTSIZE));
    if (nid.hIcon == nullptr) {
      nid.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);  // 兜底
    }
  }
  wcscpy_s(nid.szTip, ime::i18n::TrW(ime::i18n::Str::kBrandDescription));
  ::Shell_NotifyIconW(NIM_ADD, &nid);
  ::Shell_NotifyIconW(NIM_DELETE, &nid);  // 默认不显示（官方 display_tray_icon=false）

  {
    wchar_t cur_ver[32] = {};
    ::MultiByteToWideChar(CP_UTF8, 0, BEAUTYPE_VERSION, -1, cur_ver, 32);
    HKEY key = nullptr;
    if (::RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Beautype", 0, nullptr,
                          0, KEY_WRITE, nullptr, &key, nullptr) ==
        ERROR_SUCCESS) {
      ::RegSetValueExW(key, L"LastVersion", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(cur_ver),
                       static_cast<DWORD>((wcslen(cur_ver) + 1) *
                                          sizeof(wchar_t)));
      ::RegCloseKey(key);
    }
  }

  // ---- theme.yaml 文件监听线程（换肤生效：设置面板在 Deployer 进程写盘，
  // server 靠文件变化 PostMessage kApplyThemeMsg 触发主线程换肤）----
  // 现有 kApplyThemeMsg 处理（TrayWindowProc:189-203）原样复用，监听线程只负责
  // "发现文件变了 → PostMessage"，不做实际换肤。
  std::thread([]() {
    if (g_tray.config_dir.empty()) return;
    std::wstring dir(g_tray.config_dir.begin(), g_tray.config_dir.end());
    HANDLE h = ::FindFirstChangeNotificationW(
        dir.c_str(), FALSE, FILE_NOTIFY_CHANGE_LAST_WRITE);
    if (h == INVALID_HANDLE_VALUE) return;
    while (::WaitForSingleObject(h, INFINITE) == WAIT_OBJECT_0) {
      if (g_tray.tray_hwnd != nullptr)
        ::PostMessageW(g_tray.tray_hwnd, kApplyThemeMsg, 0, 0);
      ::FindNextChangeNotification(h);
    }
  }).detach();

  LOG("[server] 托盘已就绪，等待 DLL 连接（pipe=%ls）\n", weasel::GetPipeName().c_str());

  cand_win.CreateMainWindow();
  LOG("[server] 候选窗窗口已在主线程创建\n");

  // 消息循环（Server::Run 内部 WTL CMessageLoop；托盘消息在此分发）
  const int rc = server.Run();

  ::Shell_NotifyIconW(NIM_DELETE, &nid);
  ::CloseHandle(h_mutex);
  engine.Finalize();
  LOG("[server] 退出 rc=%d\n", rc);
  if (::ime::g_log != nullptr) {
    std::fclose(::ime::g_log);
    ::ime::g_log = nullptr;
  }
  return rc;
}
