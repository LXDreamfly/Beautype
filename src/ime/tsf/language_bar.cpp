// 见 language_bar.h 顶部注释。实现对齐小狼毫 CLangBarItemButton 语义。
#include "tsf/language_bar.h"

#include "i18n/strings.h"

#include <objbase.h>
#include <string>
#include <olectl.h>  // CONNECT_E_*（AdviseSink 错误码）

extern HMODULE g_hinst;

namespace ime {
namespace tsf {

namespace {

// 本输入法 CLSID（与 tsf_dll.cpp / register_tip.cpp 同值，内部链接避免重复定义）
const CLSID kClsidBeautypeTSF = {
    0xB17E78C8, 0xABAF, 0x4891, {0x84, 0x41, 0x42, 0xFC, 0x45, 0xF4, 0x75, 0xA4}};

static bool SystemIsDarkForMenu() {
  HKEY hk = nullptr;
  if (::RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &hk) != ERROR_SUCCESS) {
    return false;
  }
  DWORD value = 1, size = sizeof(value), type = 0;
  const LONG ret = ::RegQueryValueExW(hk, L"AppsUseLightTheme", nullptr, &type,
                                      reinterpret_cast<LPBYTE>(&value), &size);
  ::RegCloseKey(hk);
  return ret == ERROR_SUCCESS && value == 0;
}
static void EnableNativeMenuDarkMode() {
  if (!SystemIsDarkForMenu()) {
    return;
  }
  HMODULE ux = ::LoadLibraryW(L"uxtheme.dll");
  if (ux == nullptr) {
    return;
  }
  typedef int(WINAPI* PFNSetPreferredAppMode)(int);  // PreferredAppMode::AllowDark = 1
  PFNSetPreferredAppMode fn =
      reinterpret_cast<PFNSetPreferredAppMode>(::GetProcAddress(ux, MAKEINTRESOURCEA(135)));
  if (fn != nullptr) {
    fn(1);
  }
  ::FreeLibrary(ux);
}

// 程序化绘制 16x16 语言栏图标（中文态“中”/英文态“A”），避免依赖外部图标文件
HICON MakeTextIcon(const wchar_t* text, COLORREF bg, COLORREF fg) {
  const int kSize = 16;
  HDC screen = GetDC(nullptr);
  if (screen == nullptr) {
    return nullptr;
  }
  HDC mem = CreateCompatibleDC(screen);
  HBITMAP bmp = CreateCompatibleBitmap(screen, kSize, kSize);
  if (mem == nullptr || bmp == nullptr) {
    if (bmp) DeleteObject(bmp);
    if (mem) DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return nullptr;
  }
  HBITMAP old_bmp = static_cast<HBITMAP>(SelectObject(mem, bmp));
  RECT rc = {0, 0, kSize, kSize};
  HBRUSH brush = CreateSolidBrush(bg);
  FillRect(mem, &rc, brush);
  DeleteObject(brush);
  SetBkMode(mem, TRANSPARENT);
  SetTextColor(mem, fg);
  HFONT font = CreateFontW(12, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei");
  HFONT old_font = static_cast<HFONT>(SelectObject(mem, font));
  RECT tr = {0, 1, kSize, kSize + 1};
  DrawTextW(mem, text, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  SelectObject(mem, old_font);
  DeleteObject(font);
  SelectObject(mem, old_bmp);

  ICONINFO ii = {};
  ii.fIcon = TRUE;
  ii.hbmColor = bmp;
  // 全 0 掩码 = 图标全部不透明
  ii.hbmMask = CreateBitmap(kSize, kSize, 1, 1, nullptr);
  HICON icon = (ii.hbmMask != nullptr) ? CreateIconIndirect(&ii) : nullptr;
  if (ii.hbmMask) DeleteObject(ii.hbmMask);
  DeleteObject(bmp);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return icon;
}

// 语言栏图标：DLL 资源内嵌 Beautype 蝴蝶 logo（langbar-zh.ico / langbar-en.ico）。
// g_hinst（DLL 实例句柄）+ LoadImageW(MAKEINTRESOURCEW, IMAGE_ICON,
// SM_CXSMICON, SM_CYSMICON, LR_SHARED)。修复前用
// GetModuleHandleW(L"rime_tsf.dll") 按模块名找句柄，部署改名 beautype_tsf.dll
// 后返回空 → 图标加载失败（蓝底白问号）。注：官方另有 current_ascii_icon /
// current_zhung_icon 配置覆盖分支，Beautype 无此配置项，不新增（避免越修越多）。
HICON ChineseIcon() {
  static HICON icon = static_cast<HICON>(::LoadImageW(
      g_hinst, MAKEINTRESOURCEW(102),  // IDI_LANGBAR_ZH
      IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
      LR_SHARED));
  return icon;
}
HICON EnglishIcon() {
  static HICON icon = static_cast<HICON>(::LoadImageW(
      g_hinst, MAKEINTRESOURCEW(103),  // IDI_LANGBAR_EN
      IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
      LR_SHARED));
  return icon;
}

const DWORD kLangBarItemSinkCookie = 0x4242BEAU;

}  // namespace

LanguageBarButton::LanguageBarButton(REFGUID guid, REFCLSID clsid,
                                     ITfThreadMgr* thread_mgr,
                                     std::function<void(bool)> ascii_toggle_cb,
                                     std::function<void(UINT)> tray_command_cb,
                                     std::function<void()> open_pet_cb)
    : ref_(1),
      guid_(guid),
      clsid_(clsid),
      thread_mgr_(thread_mgr),
      status_(0),
      sink_cookie_(0),
      sink_(nullptr),
      ascii_mode_(false),
      ascii_toggle_cb_(std::move(ascii_toggle_cb)),
      tray_command_cb_(std::move(tray_command_cb)),
      open_pet_cb_(std::move(open_pet_cb)) {}

LanguageBarButton::~LanguageBarButton() {
  if (sink_ != nullptr) {
    sink_->Release();
    sink_ = nullptr;
  }
}

void LanguageBarButton::UpdateAsciiMode(bool ascii_mode) {
  if (ascii_mode_ == ascii_mode) {
    return;
  }
  ascii_mode_ = ascii_mode;
  NotifyUpdate(TF_LBI_ICON | TF_LBI_STATUS);
}

STDMETHODIMP LanguageBarButton::QueryInterface(REFIID riid, void** ppv) {
  if (ppv == nullptr) {
    return E_INVALIDARG;
  }
  *ppv = nullptr;
  if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfLangBarItem) ||
      IsEqualIID(riid, IID_ITfLangBarItemButton)) {
    *ppv = static_cast<ITfLangBarItemButton*>(this);
  } else if (IsEqualIID(riid, IID_ITfSource)) {
    *ppv = static_cast<ITfSource*>(this);
  }
  if (*ppv != nullptr) {
    AddRef();
    return S_OK;
  }
  return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) LanguageBarButton::AddRef() { return ++ref_; }

STDMETHODIMP_(ULONG) LanguageBarButton::Release() {
  const ULONG n = --ref_;
  if (n == 0) {
    delete this;
  }
  return n;
}

STDMETHODIMP LanguageBarButton::GetInfo(TF_LANGBARITEMINFO* pInfo) {
  if (pInfo == nullptr) {
    return E_INVALIDARG;
  }
  pInfo->clsidService = clsid_;
  pInfo->guidItem = guid_;
  pInfo->dwStyle = TF_LBI_STYLE_BTN_BUTTON | TF_LBI_STYLE_BTN_MENU |
                   TF_LBI_STYLE_SHOWNINTRAY;
  pInfo->ulSort = 1;
  lstrcpyW(pInfo->szDescription, ime::i18n::TrW(ime::i18n::Str::kBrandDescription));
  return S_OK;
}

STDMETHODIMP LanguageBarButton::GetStatus(DWORD* pdwStatus) {
  if (pdwStatus == nullptr) {
    return E_INVALIDARG;
  }
  *pdwStatus = status_;
  return S_OK;
}

STDMETHODIMP LanguageBarButton::Show(BOOL fShow) {
  const DWORD hidden = TF_LBI_STATUS_HIDDEN;
  if (fShow) {
    status_ &= ~hidden;
  } else {
    status_ |= hidden;
  }
  NotifyUpdate(TF_LBI_STATUS);
  return S_OK;
}

STDMETHODIMP LanguageBarButton::GetTooltipString(BSTR* pbstrToolTip) {
  if (pbstrToolTip == nullptr) {
    return E_INVALIDARG;
  }
  *pbstrToolTip = SysAllocString(
      ascii_mode_ ? ime::i18n::TrW(ime::i18n::Str::kTooltipEnglish)
                  : ime::i18n::TrW(ime::i18n::Str::kTooltipChinese));
  return (*pbstrToolTip != nullptr) ? S_OK : E_OUTOFMEMORY;
}

// 帮助/论坛/更新等 weasel 专属项对 Beautype 无意义，不引入）
HMENU LanguageBarButton::BuildPopupMenu() {
  HMENU menu = CreatePopupMenu();
  if (menu == nullptr) {
    return nullptr;
  }
  ime::i18n::ReloadLanguage();
  using ime::i18n::Str;
  const bool en = ime::i18n::IsEnglish();
  AppendMenuW(menu, MF_STRING, kLangBarAsciiToggle,
              ascii_mode_ ? ime::i18n::TrW(Str::kToggleToChinese)
                          : ime::i18n::TrW(Str::kToggleToEnglish));
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kLangBarSettings, ime::i18n::TrW(Str::kMenuSettings));
  AppendMenuW(menu, MF_STRING, kLangBarDict, ime::i18n::TrW(Str::kMenuDictionary));
  AppendMenuW(menu, MF_STRING, kLangBarSync, ime::i18n::TrW(Str::kMenuSync));
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kLangBarOpenPet, ime::i18n::TrW(Str::kMenuOpenPet));
  AppendMenuW(menu, MF_STRING, kLangBarPetTop, ime::i18n::TrW(Str::kMenuPinPet));
  AppendMenuW(menu, MF_STRING, kLangBarUserConfig, ime::i18n::TrW(Str::kMenuUserDir));
  AppendMenuW(menu, MF_STRING, kLangBarLogDir, ime::i18n::TrW(Str::kMenuLogDir));
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kLangBarDeploy, ime::i18n::TrW(Str::kMenuDeploy));
  AppendMenuW(menu, MF_STRING, kLangBarCheckUpdate,
              ime::i18n::TrW(Str::kMenuCheckUpdate));
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

  HMENU lang_menu = CreatePopupMenu();
  if (lang_menu != nullptr) {
    AppendMenuW(lang_menu, MF_STRING | (en ? 0 : MF_CHECKED), kLangBarLangZh,
                ime::i18n::TrW(Str::kLanguageChinese));
    AppendMenuW(lang_menu, MF_STRING | (en ? MF_CHECKED : 0), kLangBarLangEn,
                ime::i18n::TrW(Str::kLanguageEnglish));
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(lang_menu),
                ime::i18n::TrW(Str::kLanguageMenuTitle));
  }
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kLangBarExit, ime::i18n::TrW(Str::kMenuExit));
  return menu;
}

void LanguageBarButton::HandleMenuCommand(UINT cmd) {
  if (cmd == kLangBarAsciiToggle) {
    if (ascii_toggle_cb_) {
      ascii_toggle_cb_(!ascii_mode_);
    }
  } else if (cmd == kLangBarOpenPet) {
    // 「打开桌宠」：本进程直接拉起（不依赖 server 运行状态；路径经
    // text_service LaunchPetFromLangBar 读注册表 InstallDir → pet\pet_preview.exe）
    if (open_pet_cb_) {
      open_pet_cb_();
    }
  } else if (cmd == kLangBarLangZh || cmd == kLangBarLangEn) {
    // 界面语言只在本进程切换并写配置；服务端托盘/设置窗下次打开时读配置。
    ime::i18n::SetLanguage(cmd == kLangBarLangZh ? ime::i18n::Lang::Zh
                                                 : ime::i18n::Lang::En);
    NotifyUpdate(TF_LBI_TOOLTIP);
  } else if (cmd != 0 && tray_command_cb_) {
    // 其余菜单项：命令 ID 与服务端托盘 IDM_* 一致，经 TrayCommand IPC 执行
    tray_command_cb_(cmd);
  }
}

STDMETHODIMP LanguageBarButton::OnClick(TfLBIClick click, POINT pt,
                                        const RECT*) {
  if (click == TF_LBI_CLK_LEFT) {
    if (ascii_toggle_cb_) {
      ascii_toggle_cb_(!ascii_mode_);
    }
  } else if (click == TF_LBI_CLK_RIGHT) {
    HWND hwnd = GetFocusedContextWindow();
    if (hwnd == nullptr) {
      return S_OK;
    }
    HMENU menu = BuildPopupMenu();
    if (menu != nullptr) {
      EnableNativeMenuDarkMode();  // 原生菜单跟随系统深浅色（WPS 等宿主也生效）
      const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY |
                                                TPM_RIGHTBUTTON,
                                      pt.x, pt.y, 0, hwnd, nullptr);
      DestroyMenu(menu);
      HandleMenuCommand(cmd);
    }
  }
  return S_OK;
}

// ThreadMgr→GetFocus(docMgr)→GetTop(context)→GetActiveView(view)→GetWnd。
// 返回当前聚焦的 TSF 文档上下文所属窗口（与本语言栏按钮同线程）。
HWND LanguageBarButton::GetFocusedContextWindow() {
  HWND hwnd = nullptr;
  if (thread_mgr_ == nullptr) {
    return hwnd;
  }
  ITfDocumentMgr* doc_mgr = nullptr;
  if (SUCCEEDED(thread_mgr_->GetFocus(&doc_mgr)) && doc_mgr != nullptr) {
    ITfContext* context = nullptr;
    if (SUCCEEDED(doc_mgr->GetTop(&context)) && context != nullptr) {
      ITfContextView* view = nullptr;
      if (SUCCEEDED(context->GetActiveView(&view)) && view != nullptr) {
        view->GetWnd(&hwnd);
        view->Release();
      }
      context->Release();
    }
    doc_mgr->Release();
  }
  return hwnd;
}

STDMETHODIMP LanguageBarButton::InitMenu(ITfMenu* pMenu) {
  if (pMenu == nullptr) {
    return E_INVALIDARG;
  }
  ime::i18n::ReloadLanguage();
  using ime::i18n::Str;
  const bool en = ime::i18n::IsEnglish();
  auto add = [&](UINT id, DWORD flags, const wchar_t* text) {
    pMenu->AddMenuItem(id, flags, nullptr, nullptr, text,
                       static_cast<ULONG>(wcslen(text)), nullptr);
  };
  add(kLangBarAsciiToggle, 0,
      ascii_mode_ ? ime::i18n::TrW(Str::kToggleToChinese)
                  : ime::i18n::TrW(Str::kToggleToEnglish));
  pMenu->AddMenuItem(0, TF_LBMENUF_SEPARATOR, nullptr, nullptr, nullptr, 0,
                     nullptr);
  add(kLangBarSettings, 0, ime::i18n::TrW(Str::kMenuSettings));
  add(kLangBarDict, 0, ime::i18n::TrW(Str::kMenuDictionary));
  add(kLangBarSync, 0, ime::i18n::TrW(Str::kMenuSync));
  pMenu->AddMenuItem(0, TF_LBMENUF_SEPARATOR, nullptr, nullptr, nullptr, 0,
                     nullptr);
  add(kLangBarOpenPet, 0, ime::i18n::TrW(Str::kMenuOpenPet));
  add(kLangBarPetTop, 0, ime::i18n::TrW(Str::kMenuPinPet));
  add(kLangBarUserConfig, 0, ime::i18n::TrW(Str::kMenuUserDir));
  add(kLangBarLogDir, 0, ime::i18n::TrW(Str::kMenuLogDir));
  pMenu->AddMenuItem(0, TF_LBMENUF_SEPARATOR, nullptr, nullptr, nullptr, 0,
                     nullptr);
  add(kLangBarDeploy, 0, ime::i18n::TrW(Str::kMenuDeploy));
  add(kLangBarCheckUpdate, 0, ime::i18n::TrW(Str::kMenuCheckUpdate));
  pMenu->AddMenuItem(0, TF_LBMENUF_SEPARATOR, nullptr, nullptr, nullptr, 0,
                     nullptr);
  add(kLangBarLangZh, en ? 0 : TF_LBMENUF_CHECKED,
      ime::i18n::TrW(Str::kLanguageChinese));
  add(kLangBarLangEn, en ? TF_LBMENUF_CHECKED : 0,
      ime::i18n::TrW(Str::kLanguageEnglish));
  pMenu->AddMenuItem(0, TF_LBMENUF_SEPARATOR, nullptr, nullptr, nullptr, 0,
                     nullptr);
  add(kLangBarExit, 0, ime::i18n::TrW(Str::kMenuExit));
  return S_OK;
}

STDMETHODIMP LanguageBarButton::OnMenuSelect(UINT wID) {
  HandleMenuCommand(wID);
  return S_OK;
}

STDMETHODIMP LanguageBarButton::GetIcon(HICON* phIcon) {
  if (phIcon == nullptr) {
    return E_INVALIDARG;
  }
  *phIcon = ascii_mode_ ? EnglishIcon() : ChineseIcon();
  return (*phIcon != nullptr) ? S_OK : E_FAIL;
}

STDMETHODIMP LanguageBarButton::GetText(BSTR* pbstrText) {
  if (pbstrText == nullptr) {
    return E_INVALIDARG;
  }
  *pbstrText = SysAllocString(L"Beautype");
  return (*pbstrText != nullptr) ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP LanguageBarButton::AdviseSink(REFIID riid, IUnknown* punk,
                                           DWORD* pdwCookie) {
  if (pdwCookie == nullptr) {
    return E_INVALIDARG;
  }
  if (!IsEqualIID(riid, IID_ITfLangBarItemSink)) {
    return CONNECT_E_CANNOTCONNECT;
  }
  if (sink_ != nullptr) {
    return CONNECT_E_ADVISELIMIT;
  }
  if (punk == nullptr ||
      FAILED(punk->QueryInterface(IID_ITfLangBarItemSink,
                                  reinterpret_cast<void**>(&sink_)))) {
    sink_ = nullptr;
    return E_NOINTERFACE;
  }
  *pdwCookie = kLangBarItemSinkCookie;
  return S_OK;
}

STDMETHODIMP LanguageBarButton::UnadviseSink(DWORD dwCookie) {
  if (dwCookie != kLangBarItemSinkCookie || sink_ == nullptr) {
    return CONNECT_E_NOCONNECTION;
  }
  sink_->Release();
  sink_ = nullptr;
  return S_OK;
}

void LanguageBarButton::NotifyUpdate(DWORD dwFlags) {
  if (sink_ != nullptr) {
    sink_->OnUpdate(dwFlags);
  }
}

}  // namespace tsf
}  // namespace ime
