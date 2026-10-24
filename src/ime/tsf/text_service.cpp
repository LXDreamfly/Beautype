#include "text_service.h"

// tsf_dll.cpp 中 DEFINE_GUID 定义的同 DLL 文本服务 CLSID
extern "C" const GUID CLSID_BeautypeTSF;

#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>
#include <vector>
#include <oleauto.h>  // VariantClear / SysAllocString
#include <ctffunc.h>  // GUID_LBI_INPUTMODE
#include <shellapi.h>  // ShellExecuteW（拉起服务进程）
#include <tlhelp32.h>

// kKeyMask* 修饰键位常量（与 librime/weasel 一致：SHIFT=1<<0, LOCK=1<<1,
// CONTROL=1<<2, ALT=1<<3）。text_service.h 刻意不引 rime_engine.h（服务化后
// DLL 不加载 librime 引擎），此处仅取常量定义。
#include "engine/rime_engine.h"
#include "log/log.h"
#include "i18n/strings.h"

// 出厂默认桌宠皮肤文件名（统一约定，勿散落硬编码）。
// 以后想换默认动画：把新做好的 .riv 命名为 beautype_pet.riv 替换安装包里的文件即可，
// 无需改代码。改名时全局搜索 kDefaultRivName 同步（server/text_service/pet_preview/install.nsi）。
inline constexpr wchar_t kDefaultRivName[] = L"beautype_pet.riv";

// DLL 模块句柄（tsf_dll.cpp DllMain 赋值）。定义在本文件（rime_frontend
// 静态库成员，rime_tsf 与 test_tsf 共用；tsf_dll.cpp 仅 extern 声明），
// GetModuleHandleW(L"rime_tsf.dll") 返回空，本 DLL 内取自身路径/资源
// 一律用此实例句柄。
HMODULE g_hinst = nullptr;

#define LOG(fmt, ...)                                                          \
  do {                                                                         \
    if (::ime::g_log != nullptr) {                                             \
      ::ime::LogF( fmt, ##__VA_ARGS__);                          \
      std::fflush(::ime::g_log);   \
    }                                                                          \
  } while (0)

namespace {

std::string ToUtf8(const std::wstring& w) {
  if (w.empty()) {
    return {};
  }
  const int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0,
                                      nullptr, nullptr);
  if (len <= 1) {
    return {};
  }
  std::string s(static_cast<std::size_t>(len - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], len, nullptr, nullptr);
  return s;
}

std::wstring RimeServerInstallDir() {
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
  if (r != ERROR_SUCCESS || buf[0] == L'\0') {
    return {};
  }
  std::wstring dir(buf);
  while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L' ')) {
    dir.pop_back();
  }
  return dir;
}

int CountRimeServerProcesses() {
  int count = 0;
  const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) {
    return 0;
  }
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      if (_wcsicmp(pe.szExeFile, L"BeautypeServer.exe") == 0 ||
          _wcsicmp(pe.szExeFile, L"rime_server.exe") == 0) {
        ++count;
      }
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);
  return count;
}

// start_service.bat，路径来自注册表 WeaselRoot；我们直接 ShellExecute
// rime_server.exe，SW_HIDE 无窗口、异步返回）。注册表缺失/路径不存在时
// 记日志并跳过，不硬编码路径。
void LaunchRimeServer() {
  const std::wstring dir = RimeServerInstallDir();
  if (dir.empty()) {
    LOG("[tsf] 注册表无 Beautype InstallDir，跳过拉起服务进程\n");
    return;
  }
  // 仅作残留回退（安装器会清理旧实体，正常路径不会走到）。
  std::wstring exe = dir + L"\\BeautypeServer.exe";
  if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
    exe = dir + L"\\rime_server.exe";
  }
  if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
    LOG("[tsf] 拉起失败：%ls 不存在（安装目录异常）\n", exe.c_str());
    return;
  }
  const HINSTANCE hr = ::ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr,
                                       dir.c_str(), SW_HIDE);
  LOG("[tsf] 拉起 BeautypeServer.exe dir=%ls ret=%d\n", dir.c_str(),
      static_cast<int>(reinterpret_cast<intptr_t>(hr)));
}

// 语言栏右键「打开桌宠」（M5 便携轮）：读注册表 InstallDir → pet\pet_preview.exe
// + 默认皮肤 riv → ShellExecuteW（参数 = riv 路径，完全对齐 server_main.cpp
// LaunchPetIfInstalled 的拉起方式）。本进程直接拉起，不依赖 server 运行状态
// （server 被停/被杀时语言栏菜单仍能打开桌宠）。
void LaunchPetFromLangBar() {
  const std::wstring dir = RimeServerInstallDir();
  if (dir.empty()) {
    LOG("[tsf] 注册表无 Beautype InstallDir，跳过打开桌宠\n");
    return;
  }
  const std::wstring exe = dir + L"\\pet\\pet_preview.exe";
  const std::wstring riv = dir + L"\\pet\\" + kDefaultRivName;
  if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(riv.c_str()) == INVALID_FILE_ATTRIBUTES) {
    LOG("[tsf] 桌宠组件缺失（%ls / %ls），跳过打开桌宠\n", exe.c_str(),
        riv.c_str());
    return;
  }
  const std::wstring args = L"\"" + riv + L"\"";
  const HINSTANCE hr = ::ShellExecuteW(nullptr, L"open", exe.c_str(),
                                       args.c_str(), dir.c_str(), SW_SHOWNORMAL);
  LOG("[tsf] 打开桌宠 pet_preview.exe ret=%d（组件: %ls）\n",
      static_cast<int>(reinterpret_cast<intptr_t>(hr)), exe.c_str());
}

int VkToRimeKey(int vk, bool shift_down, bool caps_on, int scan_code,
                bool extended) {
  if (vk >= 'A' && vk <= 'Z') {
    (void)shift_down;  // shift/caps 均由发送的 mask 表达，keycode 恒小写
    (void)caps_on;
    return vk + ('a' - 'A');  // XK_a-z（大小写交给 librime + mask）
  }
  // 数字：无 shift → XK 与 VK 一致；shift → 上档字符 keysym（1→! 2→@ … 0→)）
  if (vk >= '0' && vk <= '9') {
    if (shift_down) {
      static const int kShiftedDigit[] = {')', '!', '@', '#', '$', '%',
                                          '^', '&', '*', '('};
      return kShiftedDigit[vk - '0'];
    }
    return vk;
  }
  if (vk == VK_SPACE) {
    return 0x0020;  // XK_space
  }
  if (vk >= VK_F1 && vk <= VK_F12) {
    return 0xFFBE + (vk - VK_F1);  // XK_F1(0xFFBE) .. XK_F12(0xFFC9)
  }
  switch (vk) {
    case VK_RETURN: return 0xFF0D;   // XK_Return
    case VK_BACK: return 0xFF08;     // XK_BackSpace
    case VK_TAB: return 0xFF09;      // XK_Tab
    case VK_ESCAPE: return 0xFF1B;   // XK_Escape
    case VK_SELECT: return VK_SELECT;  // 0x29：点击候选后服务端 SendInput 的模拟键，
                                       // 服务端 select_pending_ 分支按 keycode==VK_SELECT
                                       // 消费并回传 commit（beautype_handler.cpp:318）
    case VK_CAPITAL: return 0xFFE5;
                                     // 键也要进引擎；切换仍由系统完成）
    case VK_SHIFT:
                                     // （KeyEvent.cpp:75-80）：scanCode 0x36
                                     // 是右 Shift → XK_Shift_R，否则 XK_Shift_L
      return (scan_code == 0x36) ? 0xFFE2 : 0xFFE1;
    case VK_CONTROL:                 // 官方 KeyEvent.cpp:81-86：isExtended →
                                     // XK_Control_R，否则 XK_Control_L
      return extended ? 0xFFE4 : 0xFFE3;
    case VK_MENU: return 0xFFE9;     // XK_Alt_L（官方 VK_MENU 恒 Alt_L）
    case VK_LWIN: return 0xFFE7;     // XK_Meta_L（官方 KeyEvent.cpp:143-144）
    case VK_RWIN: return 0xFFE8;     // XK_Meta_R
    case VK_PRIOR: return 0xFF55;    // XK_Page_Up
    case VK_NEXT: return 0xFF56;     // XK_Page_Down
    case VK_END: return 0xFF57;      // XK_End
    case VK_HOME: return 0xFF50;     // XK_Home
    case VK_LEFT: return 0xFF51;     // XK_Left
    case VK_UP: return 0xFF52;       // XK_Up
    case VK_RIGHT: return 0xFF53;    // XK_Right
    case VK_DOWN: return 0xFF54;     // XK_Down
    case VK_INSERT: return 0xFF63;   // XK_Insert
    case VK_DELETE: return 0xFFFF;   // XK_Delete
    // 标点：无 shift → 半角 keysym；shift → 上档 keysym（X11 keysymdef.h 值）
    case VK_OEM_1: return shift_down ? 0x003A : 0x003B;  // XK_colon : / XK_semicolon ;
    case VK_OEM_PLUS: return shift_down ? 0x002B : 0x003D;  // XK_plus + / XK_equal =
    case VK_OEM_COMMA: return shift_down ? 0x003C : 0x002C;  // XK_less < / XK_comma ,
    case VK_OEM_MINUS: return shift_down ? 0x005F : 0x002D;  // XK_underscore _ / XK_minus -
    case VK_OEM_PERIOD: return shift_down ? 0x003E : 0x002E;  // XK_greater > / XK_period .
    case VK_OEM_2: return shift_down ? 0x003F : 0x002F;  // XK_question ? / XK_slash /
    case VK_OEM_3: return shift_down ? 0x007E : 0x0060;  // XK_asciitilde ~ / XK_grave `
    case VK_OEM_4: return shift_down ? 0x007B : 0x005B;  // XK_braceleft { / XK_bracketleft [
    case VK_OEM_5: return shift_down ? 0x007C : 0x005C;  // XK_bar | / XK_backslash
    case VK_OEM_6: return shift_down ? 0x007D : 0x005D;  // XK_braceright } / XK_bracketright ]
    case VK_OEM_7: return shift_down ? 0x0022 : 0x0027;  // XK_quotedbl " / XK_apostrophe '
    default: return 0;  // 无 keysym 映射（未识别系统键）→ 调用方走官方
                        // ToUnicodeEx 兜底（KeyEvent.cpp:44-55）
  }
}

class CommitEditSession final : public ITfEditSession {
 public:
  CommitEditSession(ITfContext* ctx, std::wstring text)
      : ctx_(ctx), text_(std::move(text)) {}

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfEditSession)) {
      *ppv = static_cast<ITfEditSession*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    ITfInsertAtSelection* insert = nullptr;
    HRESULT hr = ctx_->QueryInterface(IID_ITfInsertAtSelection,
                                      reinterpret_cast<void**>(&insert));
    if (SUCCEEDED(hr) && insert != nullptr) {
      ITfRange* range = nullptr;
      hr = insert->InsertTextAtSelection(ec, 0, text_.c_str(),
                                         static_cast<LONG>(text_.size()), &range);
      if (range != nullptr) range->Release();
      insert->Release();
    }
    return S_OK;
  }

 private:
  ITfContext* ctx_;
  std::wstring text_;
  volatile ULONG ref_ = 1;
};

class CandidatePositionEditSession final : public ITfEditSession {
 public:
  CandidatePositionEditSession(ime::RimeTextService* svc, ITfContext* ctx,
                               ITfComposition* comp,
                               ime::ui::CandidateWindow* win,
                               std::vector<std::string> texts, int highlighted)
      : svc_(svc), ctx_(ctx), comp_(comp), win_(win),
        texts_(std::move(texts)), highlighted_(highlighted) {
    if (svc_ != nullptr) svc_->AddRef();
    if (ctx_ != nullptr) ctx_->AddRef();
  }
  ~CandidatePositionEditSession() {
    if (svc_ != nullptr) svc_->Release();
    if (ctx_ != nullptr) ctx_->Release();
  }

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfEditSession)) {
      *ppv = static_cast<ITfEditSession*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    // 异步会话可能在 Deactivate 后执行：服务未激活则不显示（防悬垂）
    if (svc_ == nullptr || !svc_->activated() || ctx_ == nullptr) {
      return S_OK;
    }
    RECT rc{};
    bool positioned = false;
    ITfContextView* view = nullptr;
    if (SUCCEEDED(ctx_->GetActiveView(&view)) && view != nullptr) {
      // 1) 优先：行内组合的 range（weasel 同款，位置最准确）
      if (comp_ != nullptr) {
        ITfRange* comp_range = nullptr;
        if (SUCCEEDED(comp_->GetRange(&comp_range)) && comp_range != nullptr) {
          comp_range->Collapse(ec, TF_ANCHOR_END);
          BOOL clipped = FALSE;
          // weasel CGetTextExtentEditSession: 只检查 S_OK && (rc.left!=0||rc.top!=0)，
          // 不检查 clipped（很多应用 clipped=TRUE 但坐标仍正确）
          const HRESULT hrExt = view->GetTextExt(ec, comp_range, &rc, &clipped);
          if (SUCCEEDED(hrExt) && (rc.left != 0 || rc.top != 0)) {
            positioned = true;
          } else if (::ime::g_log) {
            ::ime::LogF(
                         "[candidate] comp GetTextExt hr=0x%08X rc=(%d,%d)\n",
                         hrExt, rc.left, rc.top);
            std::fflush(::ime::g_log);
          }
          comp_range->Release();
        }
      }
      if (!positioned) {
        TF_SELECTION sel = {};
        ULONG count = 0;
        if (SUCCEEDED(ctx_->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel,
                                         &count)) &&
            count > 0 && sel.range != nullptr) {
          BOOL clipped = FALSE;
          const HRESULT hrExt = view->GetTextExt(ec, sel.range, &rc, &clipped);
          if (SUCCEEDED(hrExt) && (rc.left != 0 || rc.top != 0)) {
            positioned = true;
          } else if (::ime::g_log) {
            ::ime::LogF(
                         "[candidate] sel GetTextExt hr=0x%08X rc=(%d,%d)\n",
                         hrExt, rc.left, rc.top);
            std::fflush(::ime::g_log);
          }
          sel.range->Release();
        }
      }
      view->Release();
    } else if (::ime::g_log) {
      ::ime::LogF( "[candidate] GetActiveView FAILED\n");
      std::fflush(::ime::g_log);
    }
    // weasel enhanced_position: GetTextExt 成功但坐标在前台窗口外时，
    // 用 GetCaretPos 偏移修正（Word/UWP 等应用坐标系统一问题）
    if (positioned) {
      HWND fg = GetForegroundWindow();
      RECT rcFg{};
      if (fg && GetWindowRect(fg, &rcFg)) {
        if (rc.left < rcFg.left || rc.left > rcFg.right ||
            rc.top < rcFg.top || rc.top > rcFg.bottom) {
          POINT pt{};
          BOOL hasCaret = GetCaretPos(&pt);
          int ox = rcFg.left - rc.left + (hasCaret ? pt.x : 0);
          int oy = rcFg.top - rc.top + (hasCaret ? pt.y : 0);
          rc.left += ox; rc.right += ox;
          rc.top += oy; rc.bottom += oy;
        }
      }
    }
    if (!positioned) {
      POINT pt{};
      bool ok = GetCaretPos(&pt) && (pt.x != 0 || pt.y != 0);
      if (!ok) {
        // 无 caret 应用（浏览器/Electron/部分 UWP）：取前台线程的 caret 矩形
        // （GetGUIThreadInfo 比 GetCaretPos 更可靠，带 hwndCaret 可换算屏幕坐标）
        HWND fg = GetForegroundWindow();
        DWORD tid = (fg != nullptr) ? GetWindowThreadProcessId(fg, nullptr) : 0;
        GUITHREADINFO gti{};
        gti.cbSize = sizeof(gti);
        if (tid != 0 && GetGUIThreadInfo(tid, &gti) && gti.hwndCaret != nullptr) {
          POINT cpt{gti.rcCaret.left, gti.rcCaret.bottom};
          ClientToScreen(gti.hwndCaret, &cpt);
          pt.x = cpt.x;
          pt.y = cpt.y;
          ok = true;
        } else if (tid != 0 && GetGUIThreadInfo(tid, &gti) &&
                   gti.hwndFocus != nullptr) {
          // 最终兜底：输入焦点窗口底部中央（绝不钉屏幕左上角 (0,0)）
          RECT rw{};
          if (GetWindowRect(gti.hwndFocus, &rw)) {
            pt.x = (rw.left + rw.right) / 2;
            pt.y = rw.bottom;
            ok = true;
          }
        }
      }
      if (ok) {
        RECT wa{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        if (pt.x < wa.left || pt.x > wa.right || pt.y < wa.top ||
            pt.y > wa.bottom) {
          HWND fg2 = GetForegroundWindow();
          RECT rw{};
          if (fg2 != nullptr && GetWindowRect(fg2, &rw)) {
            pt.x = (rw.left + rw.right) / 2;
            pt.y = rw.bottom;
          } else {
            pt.x = wa.left + (wa.right - wa.left) / 2;
            pt.y = wa.top + (wa.bottom - wa.top) / 2;
          }
        }
        rc.left = pt.x; rc.top = pt.y;
        rc.right = pt.x + 20; rc.bottom = pt.y + 16;
        positioned = true;
        if (::ime::g_log) {
          ::ime::LogF(
                       "[candidate] GetTextExt 失败 fallback caret=(%d,%d)\n",
                       pt.x, pt.y);
          std::fflush(::ime::g_log);
        }
      }
    }
    if (positioned) {
      win_->SetPosition(rc.left, rc.bottom + 4);
      if (::ime::g_log) {
        ::ime::LogF(
                     "[candidate] 定位 rc=(%d,%d)-(%d,%d) -> win@(%d,%d)\n",
                     rc.left, rc.top, rc.right, rc.bottom,
                     rc.left, rc.bottom + 4);
        std::fflush(::ime::g_log);
      }
    } else {
      if (::ime::g_log) {
        ::ime::LogF( "[candidate] 定位全失败\n");
        std::fflush(::ime::g_log);
      }
    }
    win_->Show(texts_, highlighted_);
    return S_OK;
  }

 private:
  ime::RimeTextService* svc_;  // 保活（AddRef），异步会话期间服务不删除
  ITfContext* ctx_;            // 保活（AddRef）
  ITfComposition* comp_;       // 非拥有（服务持有）
  ime::ui::CandidateWindow* win_;
  std::vector<std::string> texts_;
  int highlighted_;
  volatile ULONG ref_ = 1;
};

class ServerPositionEditSession final : public ITfEditSession {
 public:
  ServerPositionEditSession(ime::RimeTextService* svc, ITfContext* ctx,
                            ITfComposition* comp)
      : svc_(svc), ctx_(ctx), comp_(comp) {
    if (svc_ != nullptr) svc_->AddRef();
    if (ctx_ != nullptr) ctx_->AddRef();
  }
  ~ServerPositionEditSession() {
    if (svc_ != nullptr) svc_->Release();
    if (ctx_ != nullptr) ctx_->Release();
  }

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfEditSession)) {
      *ppv = static_cast<ITfEditSession*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    // 异步会话可能在 Deactivate 后执行：服务未激活则不处理（防悬垂）
    if (svc_ == nullptr || !svc_->activated() || ctx_ == nullptr) {
      return S_OK;
    }
    RECT rc{};
    bool positioned = false;
    ITfContextView* view = nullptr;
    // 官方 weasel 取 view 用 ITfContext::GetActiveView（Composition.cpp:215）
    if (SUCCEEDED(ctx_->GetActiveView(&view)) && view != nullptr) {
      // 官方 CGetTextExtentEditSession（Composition.cpp:159-210）正流程：
      // 一次选 range、一次 GetTextExt——组合存在时用组合 range（锚 START，
      // 拼音起点），组合不存在（组合结束）时用 selection（光标）。
      ITfRange* pRange = nullptr;
      if (comp_ != nullptr) {
        ITfRange* comp_range = nullptr;
        if (SUCCEEDED(comp_->GetRange(&comp_range)) && comp_range != nullptr) {
          comp_range->Collapse(ec, TF_ANCHOR_START);
          pRange = comp_range;
        }
      } else {
        // 组合不存在（官方 Composition.cpp:178-180 "composition end" 分支）：
        // 官方直接用 selection.range（空 range = 光标位置），保持服务端位置
        // 与光标同步。
        TF_SELECTION sel = {};
        ULONG count = 0;
        if (SUCCEEDED(ctx_->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel,
                                         &count)) &&
            count > 0 && sel.range != nullptr) {
          pRange = sel.range;
        }
      }
      if (pRange != nullptr) {
        BOOL clipped = FALSE;
        // weasel: 只检查 S_OK && (rc.left!=0||rc.top!=0)，不检查 clipped
        const HRESULT hrExt = view->GetTextExt(ec, pRange, &rc, &clipped);
        if (SUCCEEDED(hrExt) && (rc.left != 0 || rc.top != 0)) {
          positioned = true;
        } else if (::ime::g_log) {
          ::ime::LogF("[candidate] server GetTextExt hr=0x%08X rc=(%d,%d)\n",
                      hrExt, rc.left, rc.top);
          std::fflush(::ime::g_log);
        }
        pRange->Release();
      } else if (::ime::g_log) {
        ::ime::LogF("[candidate] server 无组合且无 selection，保持原位不跳\n");
        std::fflush(::ime::g_log);
      }
      view->Release();
    }
    // 3) enhanced_position 修正：GetTextExt 坐标在前台窗口外时按 caret 偏移
    //    （weasel CGetTextExtentEditSession 同款，Word/UWP 坐标系统一）
    if (positioned) {
      HWND fg = GetForegroundWindow();
      RECT rcFg{};
      if (fg != nullptr && GetWindowRect(fg, &rcFg)) {
        if (rc.left < rcFg.left || rc.left > rcFg.right ||
            rc.top < rcFg.top || rc.top > rcFg.bottom) {
          POINT pt{};
          const BOOL hasCaret = GetCaretPos(&pt);
          const int ox = rcFg.left - rc.left + (hasCaret ? pt.x : 0);
          const int oy = rcFg.top - rc.top + (hasCaret ? pt.y : 0);
          rc.left += ox; rc.right += ox;
          rc.top += oy; rc.bottom += oy;
        }
      }
    }
    if (!positioned) {
      ::ime::LogF("[candidate] server 定位 GetTextExt 两路全失败，保持原位不跳\n");
      std::fflush(::ime::g_log);
    }
    if (positioned) {
      svc_->ReportServerPosition(rc);
    }
    return S_OK;
  }

 private:
  ime::RimeTextService* svc_;  // 保活（AddRef），异步会话期间服务不删除
  ITfContext* ctx_;            // 保活（AddRef）
  ITfComposition* comp_;       // 非拥有（服务持有）
  volatile ULONG ref_ = 1;
};

// 行内组合编辑会话族（对齐小狼毫 Composition.cpp 的 CStartComposition /
// CEndComposition / CInlinePreedit / CInsertText 系列）。
// 开始组合：QUERYONLY 插入点 range → StartComposition → 光标到组合末尾。
class StartCompositionEditSession final : public ITfEditSession {
 public:
  StartCompositionEditSession(ime::RimeTextService* svc, ITfContext* ctx)
      : svc_(svc), ctx_(ctx) {}
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfEditSession)) {
      *ppv = static_cast<ITfEditSession*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    ITfInsertAtSelection* insert = nullptr;
    if (FAILED(ctx_->QueryInterface(IID_ITfInsertAtSelection,
                                    reinterpret_cast<void**>(&insert)))) {
      return E_FAIL;
    }
    ITfRange* range = nullptr;
    HRESULT hr = insert->InsertTextAtSelection(ec, TF_IAS_QUERYONLY, nullptr,
                                               0, &range);
    insert->Release();
    if (FAILED(hr) || range == nullptr) {
      return E_FAIL;
    }
    ITfContextComposition* ctx_comp = nullptr;
    ITfComposition* composition = nullptr;
    hr = ctx_->QueryInterface(IID_ITfContextComposition,
                              reinterpret_cast<void**>(&ctx_comp));
    if (SUCCEEDED(hr) && ctx_comp != nullptr) {
      hr = ctx_comp->StartComposition(ec, range, svc_, &composition);
      ctx_comp->Release();
    }
    if (SUCCEEDED(hr) && composition != nullptr) {
      svc_->SetComposition(composition);
      // 光标放到组合末尾
      range->Collapse(ec, TF_ANCHOR_END);
      TF_SELECTION tf_sel = {};
      tf_sel.range = range;
      tf_sel.style.ase = TF_AE_NONE;
      tf_sel.style.fInterimChar = FALSE;
      ctx_->SetSelection(ec, 1, &tf_sel);
      svc_->OnCompositionStarted(ctx_);
      composition->Release();
    }
    range->Release();
    return S_OK;
  }

 private:
  ime::RimeTextService* svc_;
  ITfContext* ctx_;
  volatile ULONG ref_ = 1;
};

// 结束组合：clear=true 清空组合文本（取消/失焦）；false 保留已提交文本。
class EndCompositionEditSession final : public ITfEditSession {
 public:
  EndCompositionEditSession(ime::RimeTextService* svc, ITfContext* ctx,
                            ITfComposition* comp, bool clear)
      : svc_(svc), ctx_(ctx), comp_(comp), clear_(clear) {}
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfEditSession)) {
      *ppv = static_cast<ITfEditSession*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    if (comp_ == nullptr) {
      return S_OK;
    }
    ITfRange* cr = nullptr;
    if (SUCCEEDED(comp_->GetRange(&cr)) && cr != nullptr) {
      svc_->ClearCompositionDisplayAttributes(ec, ctx_, cr);
      cr->Release();
    }
    HRESULT hrClearText = S_OK;
    if (clear_) {
      ITfRange* range = nullptr;
      if (SUCCEEDED(comp_->GetRange(&range)) && range != nullptr) {
        hrClearText = range->SetText(ec, 0, L"", 0);
        range->Release();
      }
    }
    // 先让服务释放组合引用再 EndComposition（weasel：避免同步回调误判外部中止）
    svc_->FinalizeComposition();
    const HRESULT hrEnd = comp_->EndComposition(ec);
    ::ime::LogF(
        "[candidate] 提交 EndComposition=0x%08lX 清空文本=0x%08lX\n",
        static_cast<unsigned long>(hrEnd),
        static_cast<unsigned long>(hrClearText));
    std::fflush(::ime::g_log);
    return S_OK;
  }

 private:
  ime::RimeTextService* svc_;
  ITfContext* ctx_;
  ITfComposition* comp_;
  bool clear_;
  volatile ULONG ref_ = 1;
};

// 更新行内预编辑文本 + 光标（weasel CInlinePreeditEditSession）。
class InlinePreeditEditSession final : public ITfEditSession {
 public:
  InlinePreeditEditSession(ime::RimeTextService* svc, ITfContext* ctx,
                           ITfComposition* comp, std::wstring preedit,
                           int sel_cursor)
      : svc_(svc), ctx_(ctx), comp_(comp), preedit_(std::move(preedit)),
        sel_cursor_(sel_cursor) {}
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfEditSession)) {
      *ppv = static_cast<ITfEditSession*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    if (comp_ == nullptr) {
      return E_FAIL;
    }
    ITfRange* range = nullptr;
    if (FAILED(comp_->GetRange(&range)) || range == nullptr) {
      return E_FAIL;
    }
    HRESULT hrText = range->SetText(ec, 0, preedit_.c_str(),
                                    static_cast<LONG>(preedit_.length()));
    if (FAILED(hrText)) {
      range->Release();
      return E_FAIL;
    }
    BOOL empty = FALSE;
    range->IsEmpty(ec, &empty);
    svc_->SetCompositionDisplayAttributes(ec, ctx_, range);
    // 光标：sel_cursor<0 → 组合末尾；否则组合开头 + ShiftStart(sel_cursor)
    if (sel_cursor_ < 0) {
      range->Collapse(ec, TF_ANCHOR_END);
    } else {
      range->Collapse(ec, TF_ANCHOR_START);
      LONG cch = 0;
      range->ShiftStart(ec, sel_cursor_, &cch, nullptr);
    }
    TF_SELECTION tf_sel = {};
    tf_sel.range = range;
    tf_sel.style.ase = TF_AE_NONE;
    tf_sel.style.fInterimChar = FALSE;
    HRESULT hrSel = ctx_->SetSelection(ec, 1, &tf_sel);
    ::ime::LogF(
        "[tsf] 行内更新 preedit=%ls settext=0x%08lX range空=%d setsel=0x%08lX\n",
        preedit_.c_str(), static_cast<unsigned long>(hrText), empty ? 1 : 0,
        static_cast<unsigned long>(hrSel));
    std::fflush(::ime::g_log);
    range->Release();
    return S_OK;
  }

 private:
  ime::RimeTextService* svc_;
  ITfContext* ctx_;
  ITfComposition* comp_;
  std::wstring preedit_;
  int sel_cursor_;
  volatile ULONG ref_ = 1;
};

class CommitCompositionEditSession final : public ITfEditSession {
 public:
  CommitCompositionEditSession(ime::RimeTextService* svc, ITfContext* ctx,
                               ITfComposition* comp, std::wstring commit)
      : svc_(svc), ctx_(ctx), comp_(comp), commit_(std::move(commit)) {}
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfEditSession)) {
      *ppv = static_cast<ITfEditSession*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    if (comp_ == nullptr) {
      return E_FAIL;
    }
    ITfRange* range = nullptr;
    if (FAILED(comp_->GetRange(&range)) || range == nullptr) {
      ::ime::LogF( "[candidate] 提交 FAIL: GetRange 失败\n");
      return E_FAIL;
    }
    // 用 commit 文本替换组合里的拼音
    const HRESULT hrSet = range->SetText(ec, 0, commit_.c_str(),
                                         static_cast<LONG>(commit_.length()));
    ::ime::LogF( "[candidate] 提交 SetText=0x%08lX len=%d\n",
                 static_cast<unsigned long>(hrSet),
                 static_cast<int>(commit_.length()));
    if (FAILED(hrSet)) {
      range->Release();
      return E_FAIL;
    }
    // 光标移到提交文本末尾
    range->Collapse(ec, TF_ANCHOR_END);
    TF_SELECTION tf_sel = {};
    tf_sel.range = range;
    tf_sel.style.ase = TF_AE_NONE;
    tf_sel.style.fInterimChar = FALSE;
    ctx_->SetSelection(ec, 1, &tf_sel);
    range->Release();
    // 结束组合（不清空文本——commit 已在 range 内，保留提交）
    ITfRange* cr = nullptr;
    if (SUCCEEDED(comp_->GetRange(&cr)) && cr != nullptr) {
      svc_->ClearCompositionDisplayAttributes(ec, ctx_, cr);
      cr->Release();
    }
    svc_->FinalizeComposition();
    const HRESULT hrEnd = comp_->EndComposition(ec);
    ::ime::LogF( "[candidate] 提交 EndComposition=0x%08lX\n",
                 static_cast<unsigned long>(hrEnd));
    return S_OK;
  }

 private:
  ime::RimeTextService* svc_;
  ITfContext* ctx_;
  ITfComposition* comp_;
  std::wstring commit_;
  volatile ULONG ref_ = 1;
};

// 行内组合显示属性信息（TF_DISPLAYATTRIBUTE：下划线样式，对齐微软 TSF Sample
// 与 weasel 的组合下划线）。
class DisplayAttributeInfoImpl final : public ITfDisplayAttributeInfo {
 public:
  explicit DisplayAttributeInfoImpl(const GUID& guid) : guid_(guid) {}
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) ||
        IsEqualIID(riid, IID_ITfDisplayAttributeInfo)) {
      *ppv = static_cast<ITfDisplayAttributeInfo*>(this);
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }
  STDMETHODIMP GetGUID(GUID* pguid) override {
    if (pguid == nullptr) return E_INVALIDARG;
    *pguid = guid_;
    return S_OK;
  }
  STDMETHODIMP GetDescription(BSTR* pbstrDesc) override {
    if (pbstrDesc == nullptr) return E_INVALIDARG;
    ime::i18n::ReloadLanguage();
    *pbstrDesc = SysAllocString(
        ime::i18n::TrW(ime::i18n::Str::kCompositionDescription));
    return (*pbstrDesc == nullptr) ? E_OUTOFMEMORY : S_OK;
  }
  STDMETHODIMP GetAttributeInfo(TF_DISPLAYATTRIBUTE* pAttr) override {
    if (pAttr == nullptr) return E_INVALIDARG;
    pAttr->crText.type = TF_CT_COLORREF;
    pAttr->crText.cr = RGB(0, 0, 0);
    pAttr->crBk.type = TF_CT_COLORREF;
    pAttr->crBk.cr = RGB(255, 255, 255);
    pAttr->lsStyle = TF_LS_SOLID;
    pAttr->fBoldLine = FALSE;
    pAttr->crLine.type = TF_CT_COLORREF;
    pAttr->crLine.cr = RGB(128, 128, 128);
    pAttr->bAttr = TF_ATTR_INPUT;
    return S_OK;
  }
  STDMETHODIMP SetAttributeInfo(const TF_DISPLAYATTRIBUTE*) override {
    return E_NOTIMPL;  // 只读属性
  }
  STDMETHODIMP Reset() override { return S_OK; }

 private:
  GUID guid_;
  volatile ULONG ref_ = 1;
};

}  // namespace

namespace ime {

RimeTextService::RimeTextService() = default;

void RimeTextService::SetTheme(const skin::Theme& theme) { candidate_window_.SetTheme(theme); }

void RimeTextService::SetConfigDir(const std::string& config_dir) {
  candidate_window_.SetConfigDir(config_dir);
}
void RimeTextService::SetCommitCallback(std::function<void(const std::string&)> cb) {
  commit_callback_ = std::move(cb);
}

void RimeTextService::HandleKeyUp(int vk, int mask) {
  // 标准 OnKeyUp 语义：IME 收到按键释放但不消费（librime 引擎不依赖 KEYUP）。
  LOG("[tsf] 收到按键释放 0x%02X（VK，mask=%d）——放行\n",
      static_cast<unsigned int>(vk), mask);
}

void RimeTextService::SetupCandidateInteractions() {
  candidate_window_.SetClickCallback([this](int index) { OnCandidateClicked(index); });
  candidate_window_.SetScrollCallback([this](bool up) { OnCandidateScroll(up); });
}

void RimeTextService::OnCandidateClicked(int index) {
  // 服务化：鼠标点击候选 → 服务端 SelectCandidateOnCurrentPage（官方机制，
  // 服务端经 VK_SELECT 模拟键回传响应 → 本函数下一条 ProcessKey 前先消费）。
  if (!activated_ || index < 0 || !EnsureSession()) {
    return;
  }
  LOG("[tsf] 候选鼠标点选 #%d\n", index);
  client_.SelectCandidateOnCurrentPage(static_cast<std::size_t>(index));
  client_.GetResponseData(std::ref(parser_));
  last_commit_ = ToUtf8(last_commit_wide_);
  if (!last_commit_.empty()) {
    InsertCommitText(last_commit_);
    last_commit_.clear();
  }
  UpdateCandidateWindow();
}

void RimeTextService::OnCandidateScroll(bool up) {
  // 服务化：滚轮翻页 → 服务端 ChangePage（官方机制）
  if (!activated_ || !EnsureSession()) {
    return;
  }
  LOG("[tsf] 候选滚轮翻页（%s）\n", up ? "上" : "下");
  client_.ChangePage(up);
  client_.GetResponseData(std::ref(parser_));
  UpdateCandidateWindow();
}

STDMETHODIMP RimeTextService::QueryInterface(REFIID riid, void** ppv) {
  if (ppv == nullptr) {
    return E_POINTER;
  }
  *ppv = nullptr;
  // 对齐小狼毫 WeaselTSF：一个服务类暴露全部 TSF 接口族
  if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfTextInputProcessor) ||
      IsEqualIID(riid, IID_ITfTextInputProcessorEx)) {
    // Ex 继承自 ITfTextInputProcessor：一个指针两个 IID 都成立
    *ppv = static_cast<ITfTextInputProcessorEx*>(this);
  } else if (IsEqualIID(riid, IID_ITfSource)) {
    *ppv = static_cast<ITfSource*>(this);
  } else if (IsEqualIID(riid, IID_ITfKeyEventSink)) {
    *ppv = static_cast<ITfKeyEventSink*>(this);
  } else if (IsEqualIID(riid, IID_ITfThreadMgrEventSink)) {
    *ppv = static_cast<ITfThreadMgrEventSink*>(this);
  } else if (IsEqualIID(riid, IID_ITfTextEditSink)) {
    *ppv = static_cast<ITfTextEditSink*>(this);
  } else if (IsEqualIID(riid, IID_ITfTextLayoutSink)) {
    *ppv = static_cast<ITfTextLayoutSink*>(this);
  } else if (IsEqualIID(riid, IID_ITfThreadFocusSink)) {
    *ppv = static_cast<ITfThreadFocusSink*>(this);
  } else if (IsEqualIID(riid, IID_ITfCompositionSink)) {
    *ppv = static_cast<ITfCompositionSink*>(this);
  } else if (IsEqualIID(riid, IID_ITfDisplayAttributeProvider)) {
    *ppv = static_cast<ITfDisplayAttributeProvider*>(this);
  } else if (IsEqualIID(riid, IID_ITfCompartmentEventSink)) {
    *ppv = static_cast<ITfCompartmentEventSink*>(this);
  } else if (IsEqualIID(riid, IID_ITfActiveLanguageProfileNotifySink)) {
    *ppv = static_cast<ITfActiveLanguageProfileNotifySink*>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

STDMETHODIMP_(ULONG) RimeTextService::AddRef() { return ++ref_count_; }

STDMETHODIMP_(ULONG) RimeTextService::Release() {
  const ULONG n = --ref_count_;
  if (n == 0) {
    delete this;
  }
  return n;
}

STDMETHODIMP RimeTextService::Activate(ITfThreadMgr* pThreadMgr, TfClientId tfClientId) {
  LOG("[tsf] Activate tfClientId=%u\n", static_cast<unsigned int>(tfClientId));
  // 对齐小狼毫：Activate 转 ActivateEx，全套初始化在 ActivateEx 完成
  return ActivateEx(pThreadMgr, tfClientId, 0U);
}

STDMETHODIMP RimeTextService::ActivateEx(ITfThreadMgr* pThreadMgr,
                                         TfClientId tfClientId,
                                         DWORD dwFlags) {
  if (pThreadMgr == nullptr) {
    return E_INVALIDARG;
  }
  thread_mgr_ = pThreadMgr;
  client_id_ = tfClientId;
  activate_flags_ = dwFlags;
  document_mgr_ = nullptr;
  context_ = nullptr;
  HRESULT hr = S_OK;
  // ---- 对齐小狼毫 ActivateEx 初始化顺序（WeaselTSF.cpp）----
  // 1) 线程管理器事件 sink（文档管理器生命周期）
  InitThreadMgrEventSink();
  // 2) 焦点文档管理器的 TextEdit / TextLayout sink（外部修改文档/布局变化）
  ITfDocumentMgr* pDocMgrFocus = nullptr;
  if (SUCCEEDED(thread_mgr_->GetFocus(&pDocMgrFocus)) && pDocMgrFocus != nullptr) {
    InitTextEditSink(pDocMgrFocus);
    InitTextLayoutSink(pDocMgrFocus);
    pDocMgrFocus->Release();
  }
  // 3) 键盘事件 sink：TSF 文本服务必须经 ITfKeystrokeMgr::AdviseKeyEventSink
  //    注册 ITfKeyEventSink，否则按键不会送达（微软官方 Text Service Basics）。
  ITfKeystrokeMgr* keystroke_mgr = nullptr;
  hr = pThreadMgr->QueryInterface(IID_ITfKeystrokeMgr,
                                  reinterpret_cast<void**>(&keystroke_mgr));
  if (SUCCEEDED(hr) && keystroke_mgr != nullptr) {
    const HRESULT hrSink =
        keystroke_mgr->AdviseKeyEventSink(tfClientId, this, TRUE);
    keystroke_mgr->Release();
    LOG("[tsf] AdviseKeyEventSink(fForeground=TRUE): 0x%08lX\n",
        static_cast<unsigned long>(hrSink));
  } else {
    LOG("[tsf] FAIL: 获取 ITfKeystrokeMgr 失败 0x%08lX\n",
        static_cast<unsigned long>(hr));
  }
  // 4) 显示属性提供者（行内组合下划线）
  InitDisplayAttribute();
  // 5) 语言栏按钮（weasel：_InitLanguageBar 在 _SetKeyboardOpen 之前）
  InitLanguageBar();
  // 5.1) conversion compartment 监听（weasel Compartment.cpp）：系统中/英
  // 指示器、点击切换等能同步回引擎，避免"切到英文后点不回来"
  InitCompartment();
  candidate_ui_ = new (std::nothrow) ime::tsf::CandidateListUI(thread_mgr_);
  if (candidate_ui_ != nullptr) {
    candidate_ui_->SetAbortCallback([this]() { AbortComposition(); });
  }
  // 7) 键盘开关 compartment：激活时强制置开（weasel _SetKeyboardOpen(TRUE)）
  SetKeyboardOpen(TRUE);
  // NotifySink：重激活时语言栏状态刷新，避免"切走再切回指示消失"）
  InitActiveLanguageProfileNotifySink();
  // _UpdateLanguageBar）
  UpdateLanguageBarCompartment();
  // 8) 线程焦点 sink（OnKillThreadFocus → 中止组合）
  InitThreadFocusSink();
  activated_ = true;
  SetupCandidateInteractions();
  // WeaselTSF.cpp:164）：服务进程不在时 EnsureSession 内含重试+自动拉起。
  EnsureSession();
  LOG("[tsf] 服务激活（ActivateEx，flags=0x%lX）：文档管理器 + 上下文已入栈，"
      "sink 全家桶就绪（client_id=%llu）\n",
      static_cast<unsigned long>(dwFlags),
      static_cast<unsigned long long>(client_id_));
  return S_OK;
}

STDMETHODIMP RimeTextService::Deactivate() {
  // 对齐小狼毫 Deactivate：候选窗销毁 → 组合中止 → 逆序注销全部 sink
  candidate_window_.Hide();
  AbortComposition();
  // 服务化：结束 IPC 会话并断开（官方 Deactivate 同序）
  if (client_connected_) {
    if (session_started_) {
      client_.EndSession();
      session_started_ = false;
    }
    client_.Disconnect();
    client_connected_ = false;
  }
  SetKeyboardOpen(FALSE);
  // P2：语言栏按钮注销 + UWP 候选结束（weasel Deactivate 同序）
  UninitLanguageBar();
  UninitCompartment();
  UninitActiveLanguageProfileNotifySink();
  if (candidate_ui_ != nullptr) {
    candidate_ui_->DestroyAll();
    delete candidate_ui_;
    candidate_ui_ = nullptr;
  }
  UninitThreadFocusSink();
  UninitTextLayoutSink();
  UninitTextEditSink();
  UninitThreadMgrEventSink();
  UninitDisplayAttribute();
  // 先注销键盘事件 sink，再释放线程管理器引用
  if (thread_mgr_ != nullptr) {
    ITfKeystrokeMgr* keystroke_mgr = nullptr;
    if (SUCCEEDED(thread_mgr_->QueryInterface(
            IID_ITfKeystrokeMgr, reinterpret_cast<void**>(&keystroke_mgr))) &&
        keystroke_mgr != nullptr) {
      keystroke_mgr->UnadviseKeyEventSink(client_id_);
      keystroke_mgr->Release();
      LOG("[tsf] UnadviseKeyEventSink 完成\n");
    }
  }
  // 按键回调 pContext 提供，Deactivate 无需 Pop/Release）
  context_ = nullptr;
  client_id_ = 0;
  thread_mgr_ = nullptr;
  activated_ = false;
  LOG("[tsf] 服务停用：全部 sink 注销，上下文已出栈并释放\n");
  return S_OK;
}

STDMETHODIMP RimeTextService::AdviseSink(REFIID riid, IUnknown* punk, DWORD* pdwCookie) {
  if (pdwCookie == nullptr || punk == nullptr) {
    return E_INVALIDARG;
  }
  if (!IsEqualIID(riid, IID_ITfKeyEventSink)) {
    return E_NOINTERFACE;
  }
  *pdwCookie = sink_cookie_next_++;
  key_sink_advised_ = true;
  LOG("[tsf] ITfSource::AdviseSink(ITfKeyEventSink) 注册握手完成（cookie=%lu）\n",
      static_cast<unsigned long>(*pdwCookie));
  return S_OK;
}

STDMETHODIMP RimeTextService::UnadviseSink(DWORD dwCookie) {
  if (dwCookie == 0) {
    return E_INVALIDARG;
  }
  key_sink_advised_ = false;
  return S_OK;
}

STDMETHODIMP RimeTextService::OnSetFocus(BOOL fForeground) {
  LOG("[tsf] OnSetFocus fForeground=%d client_connected=%d session_started=%d\n",
      fForeground ? 1 : 0, client_connected_ ? 1 : 0, session_started_ ? 1 : 0);
  if (fForeground && client_connected_ && session_started_) {
#ifdef _WIN64
    LOG("[tsf] OnSetFocus(TRUE) x64：跳过自动拉起桌宠（语言栏菜单可手动打开）\n");
#else
    client_.ImeActivated(true);
#endif
  } else if (fForeground) {
    pending_ime_on_focus_ = true;
    pending_focus_in_ = true;
  } else if (client_connected_ && session_started_) {
    client_.ImeActivated(false);
  }
  if (!fForeground) {
    candidate_window_.Hide();
    if (client_connected_ && session_started_) {
      client_.FocusOut();
      AbortComposition();
      last_reported_rc_ = {};
      last_reported_session_ = ~0ull;
      LOG("[tsf] 失焦：FocusOut + AbortComposition\n");
    }
  } else if (client_connected_ && session_started_) {
    client_.FocusIn();
  }
  return S_OK;
}

static int CurrentModifierMask() {
  BYTE ks[256] = {0};
  if (!GetKeyboardState(ks)) {
    return 0;
  }
  int mask = 0;
  if (ks[VK_SHIFT] & 0x80) mask |= kKeyMaskShift;
  if (ks[VK_CONTROL] & 0x80) mask |= kKeyMaskControl;
  if (ks[VK_MENU] & 0x80) mask |= kKeyMaskAlt;
  if (ks[VK_CAPITAL] & 0x01) mask |= kKeyMaskCapsLock;
  return mask;
}

STDMETHODIMP RimeTextService::OnTestKeyDown(ITfContext* pContext, WPARAM wParam,
                                            LPARAM lParam, BOOL* pfEaten) {
  LOG("[tsf] >>> OnTestKeyDown vk=0x%02X pending=%d\n", (unsigned)wParam, (int)f_test_key_down_pending_);
  if (pContext != nullptr) {
    context_ = pContext;
  }
  // 对齐小狼毫 KeyEventSink.cpp：TSF 会对同一按键多次调 OnTestKeyDown
  //（MS Word 2010 x64），且部分应用只发 OnKeyDown 不发 OnTestKeyDown
  //（QQ2012）。首个 OnTestKeyDown 实际处理按键并置 pending 位，后续去重；
  // OnKeyDown 时若已置位则直接 pfEaten=TRUE 不重复处理。
  if (pfEaten == nullptr) {
    return E_INVALIDARG;
  }
  if (f_test_key_down_pending_) {
    *pfEaten = TRUE;
    return S_OK;
  }
  *pfEaten = FALSE;
  if (activated_ && client_connected_) {
    HandleRawKeyEx(static_cast<int>(wParam), CurrentModifierMask(), lParam,
                   false, pfEaten);
    if (*pfEaten) {
      f_test_key_down_pending_ = TRUE;
    }
  }
  return S_OK;
}

STDMETHODIMP RimeTextService::OnKeyDown(ITfContext* pContext, WPARAM wParam,
                                        LPARAM lParam, BOOL* pfEaten) {
  if (pContext != nullptr) {
    context_ = pContext;
  }
  if (pfEaten == nullptr) {
    return E_INVALIDARG;
  }
  if (f_test_key_down_pending_) {
    f_test_key_down_pending_ = FALSE;
    *pfEaten = TRUE;
    return S_OK;
  }
  *pfEaten = FALSE;
  if (activated_ && client_connected_) {
    HandleRawKeyEx(static_cast<int>(wParam), CurrentModifierMask(), lParam,
                   false, pfEaten);
  }
  return S_OK;
}

void RimeTextService::HandleRawKey(int vk, int mask, BOOL* pfEaten) {
  // 演示宿主路径：无 lParam（scan=0、非扩展），按按下处理
  HandleRawKeyEx(vk, mask, 0, false, pfEaten);
}

void RimeTextService::HandleRawKeyEx(int vk, int mask, LPARAM lparam,
                                     bool is_up, BOOL* pfEaten) {
  if (!activated_ || !client_connected_) {
    if (pfEaten != nullptr) {
      *pfEaten = FALSE;
    }
    return;
  }
  // EMPTYCONTEXT compartment）时放行按键，输入法不处理
  if (IsKeyboardDisabled()) {
    if (pfEaten != nullptr) {
      *pfEaten = FALSE;
    }
    return;
  }
  // 官方 KeyInfo（include/KeyEvent.h:3-15）：lParam 位域——bit16-23 扫描码、
  // bit24 扩展键（区分左右 Ctrl/数字键盘 Enter）
  const int scan_code =
      static_cast<int>((static_cast<ULONG_PTR>(lparam) >> 16) & 0xFF);
  const bool extended = (lparam & 0x01000000) != 0;
  int effective_mask = mask;
  if (is_up) {
    // RELEASE_MASK（1<<14），服务端 expand_ibus_modifier 展开成 librime
    // kReleaseMask（1<<30）——librime 1.17.0 ascii_composer 的 Shift 短按
    // 切换（500ms 内 release → ToggleAsciiMode）完全依赖此位
    effective_mask |= kKeyMaskRelease;
  }
  if (vk == VK_SHIFT && !is_up) {
    effective_mask &= ~kKeyMaskShift;
  }
  // Ctrl+Space：中英切换（自研快捷键；吃键，不传给应用）。
  // 直接拦截等价实现（ToggleAsciiMode → librime ascii_mode）。
  if (!is_up && vk == VK_SPACE && (mask & kKeyMaskControl) != 0 &&
      (mask & kKeyMaskAlt) == 0) {
    ToggleAsciiMode();
    if (pfEaten != nullptr) {
      *pfEaten = TRUE;
    }
    return;
  }
  // F4 方案菜单：服务化后由服务端托盘承担（本地菜单停用，schema_menu_mode_
  // 恒为 false，此分支为死代码但保留结构防误触）
  if (!is_up && schema_menu_mode_) {
    if (vk >= '1' && vk <= '9' || vk == VK_ESCAPE) {
      schema_menu_mode_ = false;
      if (pfEaten != nullptr) *pfEaten = TRUE;
      return;
    }
  }
  LOG("[tsf] %s按键 0x%02X（VK，mask=%d）\n", is_up ? "释放" : "收到",
      static_cast<unsigned int>(vk), mask);
  // KeyEventSink.cpp:40-58）：rime 假定 XK_Caps_Lock 在修饰变化之前发送，
  // 而 VK_CAPITAL 收到时系统已切换 caps 状态 → 按下时反转 LOCK 位再进引擎
  // （keyup 不反转，官方 !kinfo.isKeyUp 条件）；caps 键由 librime ascii_composer
  // 的 switch_key Caps_Lock: clear 处理（default.yaml），eaten 由引擎定。
  if (vk == VK_CAPITAL) {
    BOOL eaten_flag = FALSE;
    HandleKey(0xFFE5 /*XK_Caps_Lock*/,
              effective_mask ^ (is_up ? 0 : kKeyMaskCapsLock), &eaten_flag);
    const bool eaten = eaten_flag != FALSE;
    if (prev_key_keycode_ == 0xFFE5 && prev_key_eaten_ &&
        (effective_mask & kKeyMaskRelease) && (key_count_to_simulate_ == 0)) {
      if (GetKeyState(VK_CAPITAL) & 0x01) {
        if (last_key_had_commit_ || (!eaten && ipc_status_.composing)) {
          key_count_to_simulate_ = 2;
          INPUT inputs[2] = {};
          inputs[0].type = INPUT_KEYBOARD;
          inputs[0].ki.wVk = VK_CAPITAL;
          inputs[1].type = INPUT_KEYBOARD;
          inputs[1].ki.wVk = VK_CAPITAL;
          inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
          ::SendInput(2, inputs, sizeof(INPUT));
        }
      }
      if (pfEaten != nullptr) {
        *pfEaten = TRUE;
      }
    }
    if (key_count_to_simulate_ > 0) {
      key_count_to_simulate_--;
    }
    prev_key_keycode_ = 0xFFE5;
    prev_key_eaten_ = eaten;
    return;
  }
  // VK 码 → librime keysym（字母按 shift/caps 取大小写；标点按 shift 位取
  // 上档 keysym；scan/extended 区分左右 Shift/Ctrl，见 VkToRimeKey）
  int keycode =
      VkToRimeKey(vk, (effective_mask & kKeyMaskShift) != 0,
                  (effective_mask & kKeyMaskCapsLock) != 0, scan_code,
                  extended);
  if (keycode == 0 && !is_up) {
    // 官方 ConvertKeyEvent（KeyEvent.cpp:44-55）兜底：未映射 VK 清 Ctrl/Alt
    // 状态后 ToUnicodeEx 转字符（OEM 特殊键等）
    BYTE table[256] = {0};
    if (GetKeyboardState(table)) {
      table[VK_CONTROL] = 0;
      table[VK_MENU] = 0;
      WCHAR buf[8] = {0};
      const int ret = ToUnicodeEx(
          static_cast<UINT>(vk), static_cast<UINT>(lparam & 0xFFFFFFFF), table,
          buf, 8, 0, nullptr);
      if (ret == 1) {
        keycode = static_cast<int>(buf[0]);
      }
    }
  }
  if (keycode == 0) {
    // 无 keysym 映射：不拦截，放行给系统
    if (pfEaten != nullptr) {
      *pfEaten = FALSE;
    }
    return;
  }
  HandleKey(keycode, effective_mask, pfEaten);
  // 记录本次按键（官方 _ProcessKeyEvent 末尾 prevfEaten/prevKeyEvent）
  prev_key_keycode_ = keycode;
  prev_key_eaten_ = (pfEaten != nullptr && *pfEaten != FALSE);
}

STDMETHODIMP RimeTextService::OnTestKeyUp(ITfContext* pContext, WPARAM wParam,
                                          LPARAM lParam, BOOL* pfEaten) {
  // 结束）；up pending 已置则直接 eat 返回（去重，防 Word 等应用重复发
  // OnTestKeyUp）；否则把 keyup（带 RELEASE 位）发给服务端 + 刷新组合。
  f_test_key_down_pending_ = FALSE;
  if (pfEaten == nullptr) {
    return E_INVALIDARG;
  }
  if (f_test_key_up_pending_) {
    *pfEaten = TRUE;
    return S_OK;
  }
  *pfEaten = FALSE;
  if (activated_ && client_connected_) {
    HandleRawKeyEx(static_cast<int>(wParam), CurrentModifierMask(), lParam,
                   true, pfEaten);
    if (*pfEaten) {
      f_test_key_up_pending_ = TRUE;
    }
  }
  // 官方 OnTestKeyUp 里 _UpdateComposition 无条件调用（组合刷新幂等）
  if (pContext != nullptr && activated_ && client_connected_ &&
      session_started_ && ipc_status_.composing) {
    UpdateCandidateWindow();
  }
  return S_OK;
}

STDMETHODIMP RimeTextService::OnKeyUp(ITfContext* pContext, WPARAM wParam,
                                      LPARAM lParam, BOOL* pfEaten) {
  // 并 eat（去重）；否则把 keyup（带 RELEASE 位）发给服务端。
  f_test_key_down_pending_ = FALSE;
  if (pfEaten == nullptr) {
    return E_INVALIDARG;
  }
  if (f_test_key_up_pending_) {
    f_test_key_up_pending_ = FALSE;
    *pfEaten = TRUE;
    return S_OK;
  }
  *pfEaten = FALSE;
  if (activated_ && client_connected_) {
    HandleRawKeyEx(static_cast<int>(wParam), CurrentModifierMask(), lParam,
                   true, pfEaten);
  }
  if (pContext != nullptr && activated_ && client_connected_ &&
      session_started_ && ipc_status_.composing) {
    UpdateCandidateWindow();
  }
  return S_OK;
}

STDMETHODIMP RimeTextService::OnPreservedKey(ITfContext*, REFGUID, BOOL* pfEaten) {
  if (pfEaten != nullptr) {
    *pfEaten = FALSE;
  }
  return S_OK;
}

bool RimeTextService::EnsureSession() {
  for (int attempt = 0; attempt < 10; ++attempt) {
    bool ok = client_connected_ && client_.Echo();
    if (!ok) {
      if (client_connected_) {
        client_.Disconnect();
        client_connected_ = false;
        last_reported_rc_ = {};
        last_reported_session_ = ~0ull;
      }
      if (client_.Connect()) {
        client_connected_ = true;
        client_.StartSession();
        session_started_ = true;
        LOG("[tsf] IPC 会话已启动（pipe=%ls）\n", weasel::GetPipeName().c_str());
        // 补发 OnSetFocus(TRUE) 时 IPC 未连的 ImeActivated（桌宠拉起）；
        // x64 版按 M6 定案跳过自动拉起（见 OnSetFocus 处注释）
        if (pending_ime_on_focus_) {
#ifndef _WIN64
          client_.ImeActivated(true);
#endif
          pending_ime_on_focus_ = false;
          LOG("[tsf] 补发 ImeActivated(true)（OnSetFocus 时 IPC 未连）\n");
        }
        if (pending_focus_in_) {
          client_.FocusIn();
          pending_focus_in_ = false;
          LOG("[tsf] 补发 FocusIn（OnSetFocus 时 IPC 未连）\n");
        }
        if (client_.GetResponseData(std::ref(parser_))) {
          last_ascii_mode_ = ipc_status_.ascii_mode;
          if (lang_bar_ != nullptr) {
            lang_bar_->UpdateAsciiMode(last_ascii_mode_);
          }
          UpdateLanguageBarCompartment();
        }
        ok = true;
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
      }
    }
    if (ok) {
      break;
    }
    if (attempt == 5 && CountRimeServerProcesses() == 0) {
      LOG("[tsf] 服务进程不在，拉起 BeautypeServer.exe\n");
      LaunchRimeServer();
    }
  }
  if (!client_connected_ || !client_.Echo()) {
    LOG("[tsf] FAIL: 无法连接 Beautype 服务进程\n");
    return false;
  }
  return true;
}

bool RimeTextService::SendKeyToServer(int keycode, int mask) {
  if (!EnsureSession()) {
    return false;
  }
  weasel::KeyEvent ke(static_cast<UINT>(keycode), static_cast<UINT>(mask));
  const bool eaten = client_.ProcessKeyEvent(ke);
  LOG("[tsf] key→server vk=0x%02X mask=0x%02X eaten=%d\n",
      static_cast<unsigned int>(keycode), static_cast<unsigned int>(mask),
      eaten ? 1 : 0);
  if (!eaten) {
    LOG("[tsf] 服务端未吃键（keycode=0x%02X mask=0x%02X），仍读响应同步状态\n",
        static_cast<unsigned int>(keycode), static_cast<unsigned int>(mask));
  }
  last_commit_wide_.clear();
  if (!client_.GetResponseData(std::ref(parser_))) {
    LOG("[tsf] GetResponseData 解析失败\n");
    return false;
  }
  last_ascii_mode_ = ipc_status_.ascii_mode;
  last_commit_ = ToUtf8(last_commit_wide_);
  if (::ime::g_log && !last_commit_wide_.empty()) {
    const unsigned char* cb =
        reinterpret_cast<const unsigned char*>(last_commit_wide_.c_str());
    const std::size_t dump_n =
        (last_commit_wide_.size() * sizeof(wchar_t) < 24)
            ? last_commit_wide_.size() * sizeof(wchar_t)
            : 24;
    std::string hex;
    char buf[8];
    for (std::size_t i = 0; i < dump_n; ++i) {
      std::snprintf(buf, sizeof(buf), "%02X ", cb[i]);
      hex += buf;
    }
    LOG("[tsf] commit宽字符字节(dump24)=%s\n", hex.c_str());
  }
  if (lang_bar_ != nullptr) {
    lang_bar_->UpdateAsciiMode(last_ascii_mode_);
  }
  UpdateLanguageBarCompartment();
  return eaten;
}

void RimeTextService::HandleKey(int keycode, int mask, BOOL* pfEaten) {
  if (!EnsureSession()) {
    if (pfEaten != nullptr) {
      *pfEaten = FALSE;
    }
    return;
  }

  last_key_had_commit_ = false;
  const bool eaten = SendKeyToServer(keycode, mask);

  if (!last_commit_wide_.empty()) {
    last_key_had_commit_ = true;
    // 直接用 last_commit_wide_（UTF-16），不再 ToUtf8 → MultiByteToWideChar 转来转去
    // （两次编码转换可能引入多余空格/控制字符，导致 Chromium 渲染英文时字间距异常宽）
    std::wstring commit_wide = std::move(last_commit_wide_);
    last_commit_wide_.clear();
    last_commit_.clear();
    CommitComposition(std::move(commit_wide));
  } else {
    UpdateCandidateWindow();
  }
  if (pfEaten != nullptr) {
    *pfEaten = eaten ? TRUE : FALSE;
  }
}

bool RimeTextService::ProcessKeySync(int vk, int mask, std::string* commit_out) {
  if (!activated_ || !client_connected_) {
    return false;
  }
  // 英文模式（服务端 ascii_mode=true）：放行给应用原生输入
  if (last_ascii_mode_ && vk >= 0x20 && vk <= 0x7E && vk != VK_BACK) {
    return false;
  }
  // 组合清理 + 模式切换）；eaten 由引擎定
  if (vk == VK_CAPITAL) {
    const int capsmask = mask ^ kKeyMaskCapsLock;
    if (!SendKeyToServer(0xFFE5 /*XK_Caps_Lock*/, capsmask)) {
      return false;
    }
    if (commit_out != nullptr) {
      *commit_out = last_commit_;
    }
    return true;
  }
  const int keycode =
      VkToRimeKey(vk, (mask & kKeyMaskShift) != 0,
                  (mask & kKeyMaskCapsLock) != 0, 0 /*scan*/, false /*ext*/);
  if (keycode == 0) {
    // 无 keysym 映射（修饰键/系统键）：放行给系统
    return false;
  }
  if (!SendKeyToServer(keycode, mask)) {
    return false;
  }
  if (commit_out != nullptr) {
    *commit_out = last_commit_;
  }
  return true;
}

void RimeTextService::ApplyKeyResult() {
  if (!activated_) {
    last_commit_.clear();
    return;
  }
  if (!last_commit_.empty()) {
    InsertCommitText(last_commit_);
    last_commit_.clear();
  } else {
    UpdateCandidateWindow();
  }
  last_commit_.clear();
}

void RimeTextService::InsertCommitText(const std::string& commit) {
  if (commit_callback_) {
    commit_callback_(commit);  // 演示宿主回显（真实 TSF 路径不设回调，无副作用）
  }
  if (context_ == nullptr || commit.empty()) {
    return;
  }
  int wlen = MultiByteToWideChar(CP_UTF8, 0, commit.c_str(), -1, nullptr, 0);
  std::wstring wide(wlen > 1 ? static_cast<std::size_t>(wlen - 1) : 0, L'\0');
  if (wlen > 1) {
    MultiByteToWideChar(CP_UTF8, 0, commit.c_str(), -1, &wide[0], wlen);
  }
  CommitEditSession* session =
      new (std::nothrow) CommitEditSession(context_, std::move(wide));
  if (session == nullptr) {
    return;
  }
  HRESULT hrSession = S_OK;
  const HRESULT hr = context_->RequestEditSession(
      client_id_, session, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hrSession);
  session->Release();
  LOG("[tsf] 上屏：%s（RequestEditSession 0x%08lX / 会话 0x%08lX）\n",
      commit.c_str(), static_cast<unsigned long>(hr),
      static_cast<unsigned long>(hrSession));
}

void RimeTextService::SetCandidateWindowAnchor(HWND anchor) {
  if (anchor == nullptr) {
    return;
  }
  RECT rc{};
  if (GetWindowRect(anchor, &rc)) {
    candidate_window_.SetPosition(rc.right + 8, rc.top + 8, rc.top);
  }
}

void RimeTextService::UpdateCandidateWindow() {
  // 服务化：候选窗由服务进程（rime_server.exe）自绘弹出，本 DLL 只负责
  // 行内组合（拼音下划线）显示 + 上报输入位置（官方 UpdateInputPosition 语义）。
  const std::wstring preedit = ipc_context_.preedit.str;
  int preedit_cursor = -1;
  for (const auto& attr : ipc_context_.preedit.attributes) {
    if (attr.type == weasel::HIGHLIGHTED && attr.range.cursor >= 0) {
      preedit_cursor = attr.range.cursor;
      break;
    }
  }
  const bool composing = ipc_status_.composing;
  LOG("[tsf] 组合刷新：composing=%d preedit=%ls cursor=%d\n",
      composing ? 1 : 0, preedit.c_str(), preedit_cursor);
  if (composing == last_composing_ && preedit == last_preedit_ &&
      preedit_cursor == last_preedit_cursor_) {
    return;
  }
  last_composing_ = composing;
  last_preedit_ = preedit;
  last_preedit_cursor_ = preedit_cursor;
  if (!composing) {
    // 组合因取消/清空而结束：清空文档里的组合文本（clear=true）
    if (composition_ != nullptr) {
      EndComposition(true);
    }
    return;
  }
  if (context_ == nullptr) {
    return;
  }
  if (composition_ == nullptr) {
    StartComposition(context_);
    // 异步 StartComposition 回调（OnCompositionStarted）会再触发定位
    return;
  }
  UpdateComposition(context_, preedit, preedit_cursor);
  ITfEditSession* pos_session =
      new ServerPositionEditSession(this, context_, composition_);
  HRESULT hrPos = S_OK;
  context_->RequestEditSession(client_id_, pos_session,
                               TF_ES_ASYNCDONTCARE | TF_ES_READ, &hrPos);
  pos_session->Release();
}

void RimeTextService::RepositionCandidateWindow() {
  if (!activated_ || !client_connected_ || context_ == nullptr ||
      composition_ == nullptr) {
    return;
  }
  ITfEditSession* pos_session =
      new ServerPositionEditSession(this, context_, composition_);
  HRESULT hrPos = S_OK;
  context_->RequestEditSession(client_id_, pos_session,
                               TF_ES_ASYNCDONTCARE | TF_ES_READ, &hrPos);
  pos_session->Release();
}

void RimeTextService::ReportServerPosition(const RECT& rc) {
  if (!activated_ || !client_connected_) {
    return;
  }
  if (last_reported_session_ == session_ &&
      rc.left == last_reported_rc_.left && rc.top == last_reported_rc_.top &&
      rc.right == last_reported_rc_.right && rc.bottom == last_reported_rc_.bottom) {
    return;
  }
  const bool session_switched = (last_reported_session_ != session_);
  last_reported_rc_ = rc;
  last_reported_session_ = session_;
  if (::ime::g_log) {
    ::ime::LogF( "[tsf] 上报候选窗位置 rc=(%d,%d)-(%d,%d)%s\n",
                 rc.left, rc.top, rc.right, rc.bottom,
                 session_switched ? "（会话切换强制上报）" : "");
    std::fflush(::ime::g_log);
  }
  client_.UpdateInputPosition(rc);
}

// 托盘/服务端菜单 ID（与服务进程 server_main.cpp 一致）
enum { kTrayAsciiToggle = 1001 };

void RimeTextService::ToggleAsciiMode() {
  // 服务化：中英切换在服务端（SetAsciiModeForAll 全局语义），
  // DLL 经官方 TrayCommand 触发，本地状态立即同步显示。
  if (!activated_ || !EnsureSession()) return;
  client_.TrayCommand(kTrayAsciiToggle);
  last_ascii_mode_ = !last_ascii_mode_;
  if (lang_bar_ != nullptr) {
    lang_bar_->UpdateAsciiMode(last_ascii_mode_);
  }
  UpdateLanguageBarCompartment();
  LOG("[tsf] 中英切换请求：ascii=%d\n", last_ascii_mode_ ? 1 : 0);
}

// ITfCompartmentEventSink：系统中/英指示器、Win+Space 等改变 conversion
// 与当前 ascii_mode_on_ 一致则不动作（我们 SetCompartmentDWORD 会再触发本回调）。
STDMETHODIMP RimeTextService::OnChange(REFGUID guidCompartment) {
  if (IsEqualGUID(guidCompartment,
                  GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION)) {
    DWORD flags = 0;
    if (GetCompartmentDWORD(flags, guidCompartment)) {
      const bool native = (flags & TF_CONVERSIONMODE_NATIVE) != 0;
      const bool chinese = !last_ascii_mode_;
      if (native != chinese) {
        LOG("[tsf] compartment 变化：native=%d 当前ascii=%d 同步服务端\n",
            native ? 1 : 0, last_ascii_mode_ ? 1 : 0);
        SetAsciiMode(!native);
      }
    }
  }
  return S_OK;
}

bool RimeTextService::InitCompartment() {
  if (thread_mgr_ == nullptr || compartment_sink_cookie_ != TF_INVALID_COOKIE) {
    return false;
  }
  ITfCompartmentMgr* mgr = nullptr;
  if (FAILED(thread_mgr_->QueryInterface(IID_ITfCompartmentMgr,
                                         reinterpret_cast<void**>(&mgr)))) {
    return false;
  }
  ITfCompartment* comp = nullptr;
  if (FAILED(mgr->GetCompartment(
          GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, &comp))) {
    mgr->Release();
    return false;
  }
  ITfSource* src = nullptr;
  HRESULT hr = E_NOINTERFACE;
  if (SUCCEEDED(comp->QueryInterface(IID_ITfSource,
                                     reinterpret_cast<void**>(&src)))) {
    hr = src->AdviseSink(IID_ITfCompartmentEventSink,
                         static_cast<ITfCompartmentEventSink*>(this),
                         &compartment_sink_cookie_);
    src->Release();
  }
  comp->Release();
  mgr->Release();
  if (FAILED(hr)) {
    compartment_sink_cookie_ = TF_INVALID_COOKIE;
    return false;
  }
  LOG("[tsf] compartment sink 已注册 cookie=%lu\n",
      static_cast<unsigned long>(compartment_sink_cookie_));
  return true;
}

void RimeTextService::UninitCompartment() {
  if (thread_mgr_ == nullptr ||
      compartment_sink_cookie_ == TF_INVALID_COOKIE) {
    return;
  }
  ITfCompartmentMgr* mgr = nullptr;
  if (SUCCEEDED(thread_mgr_->QueryInterface(
          IID_ITfCompartmentMgr, reinterpret_cast<void**>(&mgr)))) {
    ITfCompartment* comp = nullptr;
    if (SUCCEEDED(mgr->GetCompartment(
            GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, &comp))) {
      ITfSource* src = nullptr;
      if (SUCCEEDED(comp->QueryInterface(IID_ITfSource,
                                         reinterpret_cast<void**>(&src)))) {
        src->UnadviseSink(compartment_sink_cookie_);
        src->Release();
      }
      comp->Release();
    }
    mgr->Release();
  }
  compartment_sink_cookie_ = TF_INVALID_COOKIE;
}

void RimeTextService::SetAsciiMode(bool on) {
  if (!activated_ || !EnsureSession()) return;
  if (last_ascii_mode_ == on) return;
  // 服务端全局翻转（官方 TrayCommand → ServerImpl 菜单动作）
  client_.TrayCommand(kTrayAsciiToggle);
  last_ascii_mode_ = on;
  if (lang_bar_ != nullptr) {
    lang_bar_->UpdateAsciiMode(last_ascii_mode_);
  }
  UpdateLanguageBarCompartment();
  LOG("[tsf] ascii_mode set: %s", last_ascii_mode_ ? "EN" : "ZH");
}

void RimeTextService::ShowSchemaMenu() {
  // 服务化后方案切换改由服务端托盘菜单提供（官方架构：schema 切换走
  // 托盘/配置，TSF 端不做本地菜单）；此入口保留为空实现。
  LOG("[tsf] ShowSchemaMenu：服务端托盘菜单承担方案切换\n");
}

void RimeTextService::StartComposition(ITfContext* ctx) {
  if (ctx == nullptr || composition_ != nullptr) {
    return;
  }
  StartCompositionEditSession* s =
      new (std::nothrow) StartCompositionEditSession(this, ctx);
  if (s == nullptr) {
    return;
  }
  HRESULT hrSession = S_OK;
  const HRESULT hr = ctx->RequestEditSession(
      client_id_, s, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hrSession);
  s->Release();
  LOG("[tsf] 启动行内组合（Request 0x%08lX / 会话 0x%08lX）\n",
      static_cast<unsigned long>(hr), static_cast<unsigned long>(hrSession));
}

void RimeTextService::EndComposition(bool clear) {
  ITfContext* ctx = composition_context_;
  ITfComposition* comp = composition_;
  if (ctx == nullptr || comp == nullptr) {
    return;
  }
  EndCompositionEditSession* s =
      new (std::nothrow) EndCompositionEditSession(this, ctx, comp, clear);
  if (s == nullptr) {
    return;
  }
  HRESULT hrSession = S_OK;
  ctx->RequestEditSession(client_id_, s, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE,
                          &hrSession);
  s->Release();
  LOG("[tsf] 结束行内组合（clear=%d，会话 0x%08lX）\n", clear ? 1 : 0,
      static_cast<unsigned long>(hrSession));
  // 立即置空（不等异步回调）
  FinalizeComposition();
}

void RimeTextService::AbortComposition() {
  if (client_connected_ && session_started_) {
    client_.ClearComposition();
  }
  if (composition_ != nullptr) {
    EndComposition(true);
  }
  if (composition_ != nullptr) {  // 兜底：编辑会话失败也强制释放引用
    FinalizeComposition();
  }
}

void RimeTextService::UpdateComposition(ITfContext* ctx,
                                        const std::wstring& preedit,
                                        int sel_cursor) {
  ITfComposition* comp = composition_;
  if (ctx == nullptr || comp == nullptr) {
    return;
  }
  InlinePreeditEditSession* s = new (std::nothrow)
      InlinePreeditEditSession(this, ctx, comp, preedit, sel_cursor);
  if (s == nullptr) {
    return;
  }
  HRESULT hrSession = S_OK;
  ctx->RequestEditSession(client_id_, s, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE,
                          &hrSession);
  s->Release();
}

void RimeTextService::CommitComposition(const std::wstring& commit) {
  if (commit.empty()) {
    return;
  }
  // 组合存在 → 替换组合文本并结束（标准 TSF 提交）；否则直接插入
  if (composition_ != nullptr && composition_context_ != nullptr) {
    ITfComposition* comp = composition_;
    ITfContext* ctx = composition_context_;
    CommitCompositionEditSession* s = new (std::nothrow)
        CommitCompositionEditSession(this, ctx, comp, commit);
    if (s != nullptr) {
      HRESULT hrSession = S_OK;
      ctx->RequestEditSession(
          client_id_, s, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hrSession);
      s->Release();
      LOG("[tsf] 上屏（组合提交）：%ls（会话 0x%08lX）\n", commit.c_str(),
          static_cast<unsigned long>(hrSession));
      // 立即在同步路径置空（不等异步回调）：下一次按键会 StartComposition
      // 新组合，不会把新拼音写进旧 range 导致 commit 残留 preedit 里。
      // 异步会话里 comp_->EndComposition 仍正常执行（comp 是局部拷贝）。
      FinalizeComposition();
      return;
    }
  }
  // 无组合：直接插入（现有路径）
  std::string utf8;
  int len = WideCharToMultiByte(CP_UTF8, 0, commit.c_str(), -1, nullptr, 0,
                                nullptr, nullptr);
  if (len > 1) {
    utf8.resize(static_cast<std::size_t>(len - 1));
    WideCharToMultiByte(CP_UTF8, 0, commit.c_str(), -1, &utf8[0], len, nullptr,
                        nullptr);
  }
  InsertCommitText(utf8);
}

void RimeTextService::SetComposition(ITfComposition* pComposition) {
  composition_ = pComposition;
  composition_context_ = context_;
}

void RimeTextService::OnCompositionStarted(ITfContext* ctx) {
  // weasel CStartCompositionEditSession 末尾：StartComposition 成功后立即定位。
  // 服务化：组合文本 + 候选窗数据来自服务端响应（parser_），此处只负责
  // 行内 preedit 更新与输入位置上报（服务端候选窗跟随）。
  if (ctx == nullptr) {
    return;
  }
  UpdateCandidateWindow();
}

void RimeTextService::FinalizeComposition() {
  composition_ = nullptr;
  composition_context_ = nullptr;
}

void RimeTextService::SetCompositionDisplayAttributes(TfEditCookie ec,
                                                      ITfContext* ctx,
                                                      ITfRange* range) {
  if (display_attribute_guid_atom_ == TF_INVALID_GUIDATOM || range == nullptr) {
    LOG("[tsf] 属性设置跳过: atom=%u range=%p\n",
        display_attribute_guid_atom_, static_cast<void*>(range));
    return;
  }
  BOOL empty = FALSE;
  range->IsEmpty(ec, &empty);
  if (empty) {
    LOG("[tsf] 属性设置跳过（空 range，防脏属性）\n");
    return;
  }
  ITfProperty* prop = nullptr;
  HRESULT hrProp = ctx->GetProperty(GUID_PROP_ATTRIBUTE, &prop);
  HRESULT hrSet = E_FAIL;
  if (SUCCEEDED(hrProp) && prop != nullptr) {
    VARIANT var = {};
    var.vt = VT_I4;
    var.lVal = static_cast<LONG>(display_attribute_guid_atom_);
    hrSet = prop->SetValue(ec, range, &var);
    prop->Release();
  }
  LOG("[tsf] 属性设置 range空=%d atom=%u getprop=0x%08lX setvalue=0x%08lX\n",
      empty ? 1 : 0, display_attribute_guid_atom_,
      static_cast<unsigned long>(hrProp), static_cast<unsigned long>(hrSet));
  ITfProperty* propComp = nullptr;
  if (SUCCEEDED(ctx->GetProperty(GUID_PROP_COMPOSING, &propComp)) &&
      propComp != nullptr) {
    IEnumTfRanges* pEnum = nullptr;
    HRESULT hrEnum = propComp->EnumRanges(ec, &pEnum, nullptr);
    if (SUCCEEDED(hrEnum) && pEnum != nullptr) {
      ITfRange* seg = nullptr;
      int segIdx = 0;
      while (pEnum->Next(1, &seg, nullptr) == S_OK) {
        VARIANT vSeg = {};
        HRESULT hrVal = propComp->GetValue(ec, seg, &vSeg);
        const LONG vLong =
            (SUCCEEDED(hrVal) && vSeg.vt == VT_I4) ? vSeg.lVal : -1;
        WCHAR buf[64] = {};
        ULONG cchGot = 0;
        ITfRange* segClone = nullptr;
        if (SUCCEEDED(seg->Clone(&segClone)) && segClone != nullptr) {
          segClone->GetText(ec, 0, buf, 63, &cchGot);
          segClone->Release();
        }
        LOG("[tsf] GUID_PROP_COMPOSING 段%d 值=%ld 文本=%ls(长度%lu)\n",
            segIdx++, vLong, buf, cchGot);
        seg->Release();
      }
      pEnum->Release();
    }
    propComp->Release();
  }
}

void RimeTextService::ClearCompositionDisplayAttributes(TfEditCookie ec,
                                                        ITfContext* ctx,
                                                        ITfRange* range) {
  if (display_attribute_guid_atom_ == TF_INVALID_GUIDATOM || range == nullptr) {
    LOG("[tsf] 属性清除跳过: atom=%u range=%p\n",
        display_attribute_guid_atom_, static_cast<void*>(range));
    return;
  }
  BOOL empty = FALSE;
  range->IsEmpty(ec, &empty);
  ITfProperty* prop = nullptr;
  HRESULT hrProp = ctx->GetProperty(GUID_PROP_ATTRIBUTE, &prop);
  HRESULT hrClear = E_FAIL;
  if (SUCCEEDED(hrProp) && prop != nullptr) {
    hrClear = prop->Clear(ec, range);
    prop->Release();
  }
  LOG("[tsf] 属性清除 range空=%d atom=%u attr=0x%08lX/0x%08lX\n",
      empty ? 1 : 0, display_attribute_guid_atom_,
      static_cast<unsigned long>(hrProp), static_cast<unsigned long>(hrClear));
}

bool RimeTextService::InitThreadMgrEventSink() {
  if (thread_mgr_ == nullptr) {
    return false;
  }
  ITfSource* source = nullptr;
  if (FAILED(thread_mgr_->QueryInterface(IID_ITfSource,
                                         reinterpret_cast<void**>(&source)))) {
    return false;
  }
  const HRESULT hr = source->AdviseSink(IID_ITfThreadMgrEventSink,
                                        static_cast<ITfThreadMgrEventSink*>(this),
                                        &thread_mgr_event_sink_cookie_);
  source->Release();
  LOG("[tsf] ITfThreadMgrEventSink: 0x%08lX（cookie=%lu）\n",
      static_cast<unsigned long>(hr),
      static_cast<unsigned long>(thread_mgr_event_sink_cookie_));
  return SUCCEEDED(hr);
}

void RimeTextService::UninitThreadMgrEventSink() {
  if (thread_mgr_ == nullptr ||
      thread_mgr_event_sink_cookie_ == TF_INVALID_COOKIE) {
    return;
  }
  ITfSource* source = nullptr;
  if (SUCCEEDED(thread_mgr_->QueryInterface(
          IID_ITfSource, reinterpret_cast<void**>(&source)))) {
    source->UnadviseSink(thread_mgr_event_sink_cookie_);
    source->Release();
  }
  thread_mgr_event_sink_cookie_ = TF_INVALID_COOKIE;
}

bool RimeTextService::InitTextEditSink(ITfDocumentMgr* pDocMgrFocus) {
  if (pDocMgrFocus == nullptr) {
    UninitTextEditSink();
    return false;
  }
  ITfContext* pContext = nullptr;
  if (FAILED(pDocMgrFocus->GetTop(&pContext)) || pContext == nullptr) {
    return false;
  }
  ITfSource* source = nullptr;
  bool ok = false;
  // weasel _InitTextEditSink: 保存当前焦点上下文指针，OnLayoutChange/OnEndEdit
  // 比对（闸门2）——跨文档的布局事件直接忽略
  text_edit_sink_context_ = pContext;
  if (SUCCEEDED(pContext->QueryInterface(IID_ITfSource,
                                         reinterpret_cast<void**>(&source)))) {
    const HRESULT hr = source->AdviseSink(
        IID_ITfTextEditSink, static_cast<ITfTextEditSink*>(this),
        &text_edit_sink_cookie_);
    source->Release();
    ok = SUCCEEDED(hr);
    LOG("[tsf] ITfTextEditSink: 0x%08lX（cookie=%lu）ctx=%p\n",
        static_cast<unsigned long>(hr),
        static_cast<unsigned long>(text_edit_sink_cookie_),
        static_cast<void*>(pContext));
  }
  // 注意：pContext 由本函数 AddRef 持有（GetTop 返回的是带引用的指针），
  // 但这里不 Release——text_edit_sink_context_ 借用它，OnUninit 时再释放。
  return ok;
}

void RimeTextService::UninitTextEditSink() {
  text_edit_sink_context_ = nullptr;
  if (text_edit_sink_cookie_ == TF_INVALID_COOKIE) {
    return;
  }
  ITfDocumentMgr* pDocMgr = nullptr;
  if (thread_mgr_ != nullptr &&
      SUCCEEDED(thread_mgr_->GetFocus(&pDocMgr)) && pDocMgr != nullptr) {
    ITfContext* pContext = nullptr;
    if (SUCCEEDED(pDocMgr->GetTop(&pContext)) && pContext != nullptr) {
      ITfSource* source = nullptr;
      if (SUCCEEDED(pContext->QueryInterface(
              IID_ITfSource, reinterpret_cast<void**>(&source)))) {
        source->UnadviseSink(text_edit_sink_cookie_);
        source->Release();
      }
      pContext->Release();
    }
    pDocMgr->Release();
  }
  text_edit_sink_cookie_ = TF_INVALID_COOKIE;
}

bool RimeTextService::InitTextLayoutSink(ITfDocumentMgr* pDocMgrFocus) {
  if (pDocMgrFocus == nullptr) {
    UninitTextLayoutSink();
    return false;
  }
  ITfContext* pContext = nullptr;
  if (FAILED(pDocMgrFocus->GetTop(&pContext)) || pContext == nullptr) {
    return false;
  }
  ITfSource* source = nullptr;
  bool ok = false;
  if (SUCCEEDED(pContext->QueryInterface(IID_ITfSource,
                                         reinterpret_cast<void**>(&source)))) {
    const HRESULT hr = source->AdviseSink(
        IID_ITfTextLayoutSink, static_cast<ITfTextLayoutSink*>(this),
        &text_layout_sink_cookie_);
    source->Release();
    ok = SUCCEEDED(hr);
    LOG("[tsf] ITfTextLayoutSink: 0x%08lX（cookie=%lu）\n",
        static_cast<unsigned long>(hr),
        static_cast<unsigned long>(text_layout_sink_cookie_));
  }
  pContext->Release();
  return ok;
}

void RimeTextService::UninitTextLayoutSink() {
  if (text_layout_sink_cookie_ == TF_INVALID_COOKIE) {
    return;
  }
  ITfDocumentMgr* pDocMgr = nullptr;
  if (thread_mgr_ != nullptr &&
      SUCCEEDED(thread_mgr_->GetFocus(&pDocMgr)) && pDocMgr != nullptr) {
    ITfContext* pContext = nullptr;
    if (SUCCEEDED(pDocMgr->GetTop(&pContext)) && pContext != nullptr) {
      ITfSource* source = nullptr;
      if (SUCCEEDED(pContext->QueryInterface(
              IID_ITfSource, reinterpret_cast<void**>(&source)))) {
        source->UnadviseSink(text_layout_sink_cookie_);
        source->Release();
      }
      pContext->Release();
    }
    pDocMgr->Release();
  }
  text_layout_sink_cookie_ = TF_INVALID_COOKIE;
}

bool RimeTextService::InitThreadFocusSink() {
  if (thread_mgr_ == nullptr) {
    return false;
  }
  ITfSource* source = nullptr;
  if (FAILED(thread_mgr_->QueryInterface(IID_ITfSource,
                                         reinterpret_cast<void**>(&source)))) {
    return false;
  }
  const HRESULT hr = source->AdviseSink(
      IID_ITfThreadFocusSink, static_cast<ITfThreadFocusSink*>(this),
      &thread_focus_sink_cookie_);
  source->Release();
  LOG("[tsf] ITfThreadFocusSink: 0x%08lX（cookie=%lu）\n",
      static_cast<unsigned long>(hr),
      static_cast<unsigned long>(thread_focus_sink_cookie_));
  return SUCCEEDED(hr);
}

void RimeTextService::UninitThreadFocusSink() {
  if (thread_mgr_ == nullptr ||
      thread_focus_sink_cookie_ == TF_INVALID_COOKIE) {
    return;
  }
  ITfSource* source = nullptr;
  if (SUCCEEDED(thread_mgr_->QueryInterface(
          IID_ITfSource, reinterpret_cast<void**>(&source)))) {
    source->UnadviseSink(thread_focus_sink_cookie_);
    source->Release();
  }
  thread_focus_sink_cookie_ = TF_INVALID_COOKIE;
}

// ==================== ITfActiveLanguageProfileNotifySink ====================

bool RimeTextService::InitActiveLanguageProfileNotifySink() {
  if (thread_mgr_ == nullptr ||
      lang_profile_cookie_ != TF_INVALID_COOKIE) {
    return false;
  }
  // ITfInputProcessorProfiles 是全局对象，经其 ITfSource 注册
  // _InitActiveLanguageProfileNotifySink 语义：重激活时刷新语言栏状态）
  ITfInputProcessorProfiles* profiles = nullptr;
  if (FAILED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr,
                              CLSCTX_INPROC_SERVER, IID_ITfInputProcessorProfiles,
                              reinterpret_cast<void**>(&profiles))) ||
      profiles == nullptr) {
    LOG("[tsf] FAIL: 获取 ITfInputProcessorProfiles 失败\n");
    return false;
  }
  ITfSource* source = nullptr;
  HRESULT hr = E_NOINTERFACE;
  if (SUCCEEDED(profiles->QueryInterface(
          IID_ITfSource, reinterpret_cast<void**>(&source)))) {
    hr = source->AdviseSink(IID_ITfActiveLanguageProfileNotifySink,
                            static_cast<ITfActiveLanguageProfileNotifySink*>(this),
                            &lang_profile_cookie_);
    source->Release();
  }
  profiles->Release();
  if (FAILED(hr)) {
    lang_profile_cookie_ = TF_INVALID_COOKIE;
    LOG("[tsf] FAIL: AdviseSink(ITfActiveLanguageProfileNotifySink) 0x%08lX\n",
        static_cast<unsigned long>(hr));
    return false;
  }
  LOG("[tsf] 语言档案通知 sink 已注册 cookie=%lu\n",
      static_cast<unsigned long>(lang_profile_cookie_));
  return true;
}

void RimeTextService::UninitActiveLanguageProfileNotifySink() {
  if (thread_mgr_ == nullptr ||
      lang_profile_cookie_ == TF_INVALID_COOKIE) {
    return;
  }
  ITfInputProcessorProfiles* profiles = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr,
                                 CLSCTX_INPROC_SERVER,
                                 IID_ITfInputProcessorProfiles,
                                 reinterpret_cast<void**>(&profiles))) &&
      profiles != nullptr) {
    ITfSource* source = nullptr;
    if (SUCCEEDED(profiles->QueryInterface(
            IID_ITfSource, reinterpret_cast<void**>(&source)))) {
      source->UnadviseSink(lang_profile_cookie_);
      source->Release();
    }
    profiles->Release();
  }
  lang_profile_cookie_ = TF_INVALID_COOKIE;
}

bool RimeTextService::InitDisplayAttribute() {
  using TF_CreateCategoryMgr_t = HRESULT(WINAPI*)(ITfCategoryMgr**);
  HMODULE h = LoadLibraryW(L"msctf.dll");
  if (h == nullptr) {
    LOG("[tsf] FAIL: 加载 msctf.dll 失败\n");
    return false;
  }
  const auto fn = reinterpret_cast<TF_CreateCategoryMgr_t>(
      GetProcAddress(h, "TF_CreateCategoryMgr"));
  if (fn == nullptr) {
    LOG("[tsf] FAIL: 获取 TF_CreateCategoryMgr 失败\n");
    return false;
  }
  ITfCategoryMgr* mgr = nullptr;
  const HRESULT hr = fn(&mgr);
  if (FAILED(hr) || mgr == nullptr) {
    LOG("[tsf] FAIL: TF_CreateCategoryMgr 0x%08lX\n",
        static_cast<unsigned long>(hr));
    return false;
  }
  const HRESULT hr2 = mgr->RegisterGUID(kGuidCompositionDisplayAttribute,
                                        &display_attribute_guid_atom_);
  mgr->Release();
  LOG("[tsf] 显示属性 RegisterGUID atom=%u（0x%08lX）\n",
      static_cast<unsigned int>(display_attribute_guid_atom_),
      static_cast<unsigned long>(hr2));
  return SUCCEEDED(hr2);
}

void RimeTextService::UninitDisplayAttribute() {
  display_attribute_guid_atom_ = TF_INVALID_GUIDATOM;
}

// ==================== 键盘开关 compartment（GUID_COMPARTMENT_KEYBOARD_OPENCLOSE） ====================

bool RimeTextService::IsKeyboardOpen() {
  if (thread_mgr_ == nullptr) {
    return false;
  }
  ITfCompartmentMgr* mgr = nullptr;
  bool open = false;
  if (SUCCEEDED(thread_mgr_->QueryInterface(
          IID_ITfCompartmentMgr, reinterpret_cast<void**>(&mgr))) &&
      mgr != nullptr) {
    ITfCompartment* compartment = nullptr;
    if (SUCCEEDED(mgr->GetCompartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE,
                                      &compartment)) &&
        compartment != nullptr) {
      VARIANT var = {};
      if (SUCCEEDED(compartment->GetValue(&var)) && var.vt == VT_I4) {
        open = (var.lVal != 0);
      }
      compartment->Release();
    }
    mgr->Release();
  }
  return open;
}

HRESULT RimeTextService::SetKeyboardOpen(bool open) {
  if (thread_mgr_ == nullptr) {
    return E_FAIL;
  }
  ITfCompartmentMgr* mgr = nullptr;
  HRESULT hr = E_FAIL;
  if (SUCCEEDED(thread_mgr_->QueryInterface(
          IID_ITfCompartmentMgr, reinterpret_cast<void**>(&mgr))) &&
      mgr != nullptr) {
    ITfCompartment* compartment = nullptr;
    if (SUCCEEDED(mgr->GetCompartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE,
                                      &compartment)) &&
        compartment != nullptr) {
      VARIANT var = {};
      var.vt = VT_I4;
      var.lVal = open ? 1 : 0;
      hr = compartment->SetValue(client_id_, &var);
      compartment->Release();
    }
    mgr->Release();
  }
  return hr;
}

// GUID_COMPARTMENT_KEYBOARD_DISABLED 或 GUID_COMPARTMENT_EMPTYCONTEXT 置位
// → 系统禁用键盘（如触屏手写/无障碍），输入法必须放行按键。
bool RimeTextService::IsKeyboardDisabled() {
  if (thread_mgr_ == nullptr) {
    return false;
  }
  ITfDocumentMgr* doc_mgr_focus = nullptr;
  if (FAILED(thread_mgr_->GetFocus(&doc_mgr_focus)) ||
      doc_mgr_focus == nullptr) {
    return true;
  }
  ITfContext* ctx = nullptr;
  if (FAILED(doc_mgr_focus->GetTop(&ctx)) || ctx == nullptr) {
    doc_mgr_focus->Release();
    return true;
  }
  bool disabled = false;
  ITfCompartmentMgr* comp_mgr = nullptr;
  if (SUCCEEDED(ctx->QueryInterface(
          IID_ITfCompartmentMgr, reinterpret_cast<void**>(&comp_mgr)))) {
    ITfCompartment* comp = nullptr;
    if (SUCCEEDED(comp_mgr->GetCompartment(
            GUID_COMPARTMENT_KEYBOARD_DISABLED, &comp))) {
      VARIANT var = {};
      if (SUCCEEDED(comp->GetValue(&var)) && var.vt == VT_I4) {
        disabled = (var.lVal != 0);
      }
      comp->Release();
    }
    if (!disabled) {
      if (SUCCEEDED(comp_mgr->GetCompartment(
              GUID_COMPARTMENT_EMPTYCONTEXT, &comp))) {
        VARIANT var = {};
        if (SUCCEEDED(comp->GetValue(&var)) && var.vt == VT_I4) {
          disabled = (var.lVal != 0);
        }
        comp->Release();
      }
    }
    comp_mgr->Release();
  }
  ctx->Release();
  doc_mgr_focus->Release();
  return disabled;
}

// ==================== ITfThreadMgrEventSink ====================

STDMETHODIMP RimeTextService::OnInitDocumentMgr(ITfDocumentMgr*) {
  return S_OK;
}

STDMETHODIMP RimeTextService::OnUninitDocumentMgr(ITfDocumentMgr* pDocMgr) {
  if (pDocMgr == document_mgr_) {
    candidate_window_.Hide();
    AbortComposition();
    LOG("[tsf] 文档管理器销毁：候选窗与组合已清场\n");
  }
  return S_OK;
}

STDMETHODIMP RimeTextService::OnSetFocus(ITfDocumentMgr* pDocMgrFocus,
                                         ITfDocumentMgr*) {
  if (pDocMgrFocus != nullptr) {
    UninitTextEditSink();
    UninitTextLayoutSink();
    InitTextEditSink(pDocMgrFocus);
    InitTextLayoutSink(pDocMgrFocus);
  }
  return S_OK;
}

STDMETHODIMP RimeTextService::OnPushContext(ITfContext*) {
  return S_OK;
}

STDMETHODIMP RimeTextService::OnPopContext(ITfContext*) {
  return S_OK;
}

// ==================== ITfTextEditSink / ITfTextLayoutSink ====================

STDMETHODIMP RimeTextService::OnEndEdit(ITfContext* pContext,
                                        TfEditCookie, ITfEditRecord* pEditRecord) {
  if (composition_ == nullptr || pContext != text_edit_sink_context_) {
    return S_OK;
  }
  // 本服务自己发起的编辑 → 忽略
  BOOL fInWriteSession = FALSE;
  if (SUCCEEDED(pContext->InWriteSession(client_id_, &fInWriteSession)) &&
      fInWriteSession) {
    return S_OK;
  }
  // 检查选区是否移出组合 range（weasel：_CheckComposition）
  if (pEditRecord == nullptr) {
    return S_OK;
  }
  // 轻量判据：选区变化 → 结束组合（不清空引擎状态，交给下一次按键）。
  BOOL fSelectionChanged = FALSE;
  if (SUCCEEDED(pEditRecord->GetSelectionStatus(&fSelectionChanged)) &&
      fSelectionChanged) {
    // 光标走了 → 结束组合（不清空 commit，让引擎自己处理）
    LOG("[tsf] 选区移出组合范围：结束组合\n");
    EndComposition(false);
  }
  return S_OK;
}

STDMETHODIMP RimeTextService::OnLayoutChange(ITfContext* pContext, TfLayoutCode lcode,
                                             ITfContextView*) {
  // weasel TextEditSink.cpp OnLayoutChange 三道闸门：
  // 闸门1: 没在组合 → 直接返回（不 StartComposition、不定位）
  if (composition_ == nullptr) {
    return S_OK;
  }
  // 闸门2: 不是当前 TextEditSink 监听的上下文 → 忽略（防递归/跨文档）
  if (pContext != text_edit_sink_context_) {
    return S_OK;
  }
  // 闸门3: 只做轻量重新定位，不 UpdateCandidateWindow（不 StartComposition/
  // 不改文本）。weasel 这里只 _UpdateCompositionWindow(pContext)。
  if (!activated_ || !client_connected_) {
    return S_OK;
  }
  if (ipc_context_.preedit.str.empty()) {
    return S_OK;
  }
  if (lcode == TF_LC_CHANGE || lcode == TF_LC_CREATE) {
    RepositionCandidateWindow();
  }
  return S_OK;
}

// ==================== ITfThreadFocusSink ====================

STDMETHODIMP RimeTextService::OnSetThreadFocus() {
  if (client_connected_ && client_.Echo()) {
    UpdateLanguageBarCompartment();
  }
  return S_OK;
}

STDMETHODIMP RimeTextService::OnKillThreadFocus() {
  // _AbortComposition()）
  candidate_window_.Hide();
  AbortComposition();
  return S_OK;
}

// ==================== ITfActiveLanguageProfileNotifySink ====================

STDMETHODIMP RimeTextService::OnActivated(REFCLSID clsid, REFGUID,
                                          BOOL isActivated) {
  if (!IsEqualCLSID(clsid, CLSID_BeautypeTSF)) {
    return S_OK;
  }
  if (isActivated) {
    if (lang_bar_ != nullptr) {
      lang_bar_->Show(TRUE);
    }
    UpdateLanguageBarCompartment();
  } else {
    if (lang_bar_ != nullptr) {
      lang_bar_->Show(FALSE);
    }
    if (candidate_ui_ != nullptr) {
      candidate_ui_->DestroyAll();
    }
  }
  return S_OK;
}

// ==================== ITfCompositionSink ====================

STDMETHODIMP RimeTextService::OnCompositionTerminated(TfEditCookie ec,
                                                       ITfComposition* pComposition) {
  // weasel OnCompositionTerminated:
  //   if (!_IsCurrentComposition(pComposition)) return;
  //   if (_status.composing) { _FinalizeComposition(); return; }
  //   _AbortComposition();
  if (composition_ != nullptr && composition_ == pComposition) {
    LOG("[tsf] 组合被宿主终止 activated=%d client=%d composing=%d preedit=%ls ctx=%p\n",
        activated_ ? 1 : 0, client_connected_ ? 1 : 0,
        ipc_status_.composing ? 1 : 0, ipc_context_.preedit.str.c_str(),
        static_cast<void*>(context_));
    ITfRange* tr = nullptr;
    if (SUCCEEDED(pComposition->GetRange(&tr)) && tr != nullptr) {
      ITfContext* tctx = nullptr;
      tr->GetContext(&tctx);
      if (tctx != nullptr) {
        ClearCompositionDisplayAttributes(ec, tctx, tr);
        tctx->Release();
      }
      tr->Release();
    }
    if (activated_ && client_connected_ && ipc_status_.composing) {
      // 服务端还在 composing：只释放 TSF 组合，不清服务端状态（weasel _FinalizeComposition）
      FinalizeComposition();
    } else {
      // 服务端已空：彻底中止
      AbortComposition();
    }
    candidate_window_.Hide();
  }
  return S_OK;
}

// ==================== ITfDisplayAttributeProvider ====================

STDMETHODIMP RimeTextService::EnumDisplayAttributeInfo(
    IEnumTfDisplayAttributeInfo** ppEnum) {
  if (ppEnum == nullptr) {
    return E_INVALIDARG;
  }
  *ppEnum = nullptr;
  return E_NOTIMPL;  // 仅提供单个属性，枚举非必需
}

STDMETHODIMP RimeTextService::GetDisplayAttributeInfo(
    REFGUID guid, ITfDisplayAttributeInfo** ppInfo) {
  if (ppInfo == nullptr) {
    return E_INVALIDARG;
  }
  *ppInfo = nullptr;
  if (IsEqualGUID(guid, kGuidCompositionDisplayAttribute)) {
    DisplayAttributeInfoImpl* info = new (std::nothrow)
        DisplayAttributeInfoImpl(kGuidCompositionDisplayAttribute);
    if (info == nullptr) {
      return E_OUTOFMEMORY;
    }
    *ppInfo = info;
    return S_OK;
  }
  return E_INVALIDARG;
}

namespace {
// 本输入法 CLSID（与 tsf_dll.cpp / register_tip.cpp 同值；内部链接避免重复定义）
const CLSID kClsidBeautypeTSF = {
    0xB17E78C8, 0xABAF, 0x4891, {0x84, 0x41, 0x42, 0xFC, 0x45, 0xF4, 0x75, 0xA4}};
}  // namespace

bool RimeTextService::InitLanguageBar() {
  if (thread_mgr_ == nullptr) {
    return false;
  }
  ITfLangBarItemMgr* mgr = nullptr;
  if (FAILED(thread_mgr_->QueryInterface(
          IID_ITfLangBarItemMgr, reinterpret_cast<void**>(&mgr))) ||
      mgr == nullptr) {
    LOG("[tsf] FAIL: 获取 ITfLangBarItemMgr 失败\n");
    return false;
  }
  lang_bar_ = new (std::nothrow) ime::tsf::LanguageBarButton(
      GUID_LBI_INPUTMODE, kClsidBeautypeTSF, thread_mgr_,
      [this](bool target) { SetAsciiMode(target); },
      [this](UINT cmd) {
        // 经官方 TrayCommand IPC 发服务端 AddMenuHandler 执行
        if (client_connected_ && cmd != 0) {
          client_.TrayCommand(cmd);
        }
      },
      LaunchPetFromLangBar);
  if (lang_bar_ == nullptr) {
    mgr->Release();
    return false;
  }
  const HRESULT hr = mgr->AddItem(lang_bar_);
  if (FAILED(hr)) {
    LOG("[tsf] FAIL: 语言栏 AddItem 0x%08lX\n", static_cast<unsigned long>(hr));
    delete lang_bar_;
    lang_bar_ = nullptr;
    mgr->Release();
    return false;
  }
  lang_bar_->Show(TRUE);
  lang_bar_->UpdateAsciiMode(last_ascii_mode_);
  mgr->Release();
  LOG("[tsf] 语言栏按钮已注册（GUID_LBI_INPUTMODE）\n");
  return true;
}

void RimeTextService::UninitLanguageBar() {
  if (lang_bar_ == nullptr) {
    return;
  }
  if (thread_mgr_ != nullptr) {
    ITfLangBarItemMgr* mgr = nullptr;
    if (SUCCEEDED(thread_mgr_->QueryInterface(
            IID_ITfLangBarItemMgr, reinterpret_cast<void**>(&mgr))) &&
        mgr != nullptr) {
      mgr->RemoveItem(lang_bar_);
      mgr->Release();
    }
  }
  delete lang_bar_;
  lang_bar_ = nullptr;
}

void RimeTextService::UpdateLanguageBarCompartment() {
  // 的中/英位（TF_CONVERSIONMODE_NATIVE），让系统输入法状态（含任务栏图标）
  // 与 ascii_mode 一致
  DWORD flags = 0;
  GetCompartmentDWORD(flags, GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION);
  if (last_ascii_mode_) {
    flags &= ~TF_CONVERSIONMODE_NATIVE;
  } else {
    flags |= TF_CONVERSIONMODE_NATIVE;
  }
  SetCompartmentDWORD(flags, GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION);
}

bool RimeTextService::GetCompartmentDWORD(DWORD& value, REFGUID guid) {
  if (thread_mgr_ == nullptr) {
    return false;
  }
  ITfCompartmentMgr* mgr = nullptr;
  if (FAILED(thread_mgr_->QueryInterface(
          IID_ITfCompartmentMgr, reinterpret_cast<void**>(&mgr))) ||
      mgr == nullptr) {
    return false;
  }
  ITfCompartment* comp = nullptr;
  const HRESULT hr = mgr->GetCompartment(guid, &comp);
  mgr->Release();
  if (FAILED(hr) || comp == nullptr) {
    return false;
  }
  VARIANT var = {};
  const HRESULT hr2 = comp->GetValue(&var);
  bool ok = false;
  if (SUCCEEDED(hr2) && var.vt == VT_I4) {
    value = static_cast<DWORD>(var.lVal);
    ok = true;
  }
  VariantClear(&var);
  comp->Release();
  return ok;
}

bool RimeTextService::SetCompartmentDWORD(DWORD value, REFGUID guid) {
  if (thread_mgr_ == nullptr) {
    return false;
  }
  ITfCompartmentMgr* mgr = nullptr;
  if (FAILED(thread_mgr_->QueryInterface(
          IID_ITfCompartmentMgr, reinterpret_cast<void**>(&mgr))) ||
      mgr == nullptr) {
    return false;
  }
  ITfCompartment* comp = nullptr;
  const HRESULT hr = mgr->GetCompartment(guid, &comp);
  mgr->Release();
  if (FAILED(hr) || comp == nullptr) {
    return false;
  }
  VARIANT var = {};
  var.vt = VT_I4;
  var.lVal = static_cast<LONG>(value);
  const HRESULT hr2 = comp->SetValue(client_id_, &var);
  comp->Release();
  return SUCCEEDED(hr2);
}

void RimeTextService::ProcessCapsLockKey(int mask) {
  // CapsLock：服务化后由服务端 librime 处理（雾凇配置 good_old_caps_lock /
  // Caps_Lock: noop → 标准大写锁，系统完成切换，DLL 放行）。
  // HandleRawKey 已对 VK_CAPITAL 直接放行，本函数保留为空实现。
  (void)mask;
}

}  // namespace ime
