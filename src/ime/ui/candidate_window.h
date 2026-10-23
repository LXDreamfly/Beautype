#pragma once

// windows.h 的 min/max 宏会破坏 std::min/std::max（GDI+ 圆角计算用到 std::min）。
// 必须在 include <windows.h> **之前**定义 NOMINMAX（若放 .cpp 里，本头文件
// 先于宏定义引入 windows.h，宏已展开，定义无效——C2589）。
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include "skin/theme.h"

namespace ime::ui {

struct NinePatchRect {
  int sx = 0, sy = 0, sw = 0, sh = 0;
  int dx = 0, dy = 0, dw = 0, dh = 0;
};
constexpr int kNinePatchCount = 9;

// 计算 9 段源/目标矩形（可无头测试的纯函数）。顺序：
// 0 左上角 1 上边 2 右上角 3 左边 4 中间 5 右边 6 左下角 7 下边 8 右下角。
// 不变形保证：四角 dw==sw 且 dh==sh；上/下边 dh==sh；左/右边 dw==sw。
// 中间区（文字区）双向拉伸。尺寸不足时按最小 1px 夹紧。
void ComputeNinePatch(int img_w, int img_h, int dst_w, int dst_h,
                      const skin::SkinBorders& b, NinePatchRect out[kNinePatchCount]);

class CandidateWindow {
 public:
  CandidateWindow() = default;
  ~CandidateWindow();

  CandidateWindow(const CandidateWindow&) = delete;
  CandidateWindow& operator=(const CandidateWindow&) = delete;

  void SetTheme(const skin::Theme& theme);
  // caret_top = 光标行 top（DLL 上报 rc.top）：屏幕底部放不下时翻到光标上方
  void SetPosition(int x, int y, int caret_top = 0);

  // 月亮比候选框高出来的 Y 偏移（role_height - content_height）。
  // 用于窗口位置计算：把整个窗口往上移 offset，让候选框（在窗口底部）
  // 刚好落在光标下方，不被月亮推远。
  int GetRoleOffsetY() const;

  void SetConfigDir(const std::string& config_dir);

  void SetSchemaTitle(const std::string& schema_id);

  void SetPreedit(const std::string& utf8) { preedit_ = utf8; }
  const std::string& preedit() const { return preedit_; }

  // 更新候选并显示（交互会话）；candidates 为当前页候选文本，highlighted 为高亮下标。
  void Show(const std::vector<std::string>& candidates, int highlighted);
  void Hide();

  void CreateMainWindow();

  bool RenderToPng(const std::string& utf8_path,
                   const std::vector<std::string>& candidates, int highlighted) const;

  using ClickCallback = std::function<void(int index)>;
  using ScrollCallback = std::function<void(bool up)>;  // true=上滚(上一页) false=下滚(下一页)
  using RightClickCallback = std::function<void(void)>;  // 右键候选窗（弹输入法菜单）
  void SetClickCallback(ClickCallback cb) { click_cb_ = std::move(cb); }
  void SetScrollCallback(ScrollCallback cb) { scroll_cb_ = std::move(cb); }
  void SetRightClickCallback(RightClickCallback cb) { right_click_cb_ = std::move(cb); }

  // 窗口过程入口（自由函数 CandidateWindowProc 调用；内部做命中测试并触发回调）
  void HandleMouseClick(int x, int y) {
    const int idx = HitTestCandidate(x, y);
    if (idx >= 0 && click_cb_) {
      click_cb_(idx);
    }
  }
  void HandleMouseWheel(bool up) {
    if (scroll_cb_) {
      scroll_cb_(up);
    }
  }
  // 右键候选窗：触发输入法菜单回调（WndProc WM_RBUTTONUP 调用）
  void HandleRightClick() {
    if (right_click_cb_) {
      right_click_cb_();
    }
  }

  // role 角色图大小拖拽调整（窗口过程调用）
  void HandleRoleDoubleClick(int x, int y);
  void HandleRoleMouseMove(int x, int y, bool left_down);
  void HandleRoleKeyDown(WPARAM key);

  // 纯逻辑测量：给定候选列表计算窗口尺寸（不依赖 HWND；GDI 文本测量可无头运行）。
  // config_dir 用于解析皮肤图片相对路径（PNG 皮肤模式；纯色模式可省略）。
  // preedit 非空时顶部多一行组合区（已选词+剩余拼音），窗口高度相应增加。
  static SIZE Measure(const skin::Theme& theme,
                      const std::vector<std::string>& candidates,
                      const std::string& config_dir = {},
                      const std::string& preedit = {});

  // 离屏渲染冒烟：按主题把 candidates 渲染到 32bpp BGRA 内存位图（argb 需
  // width*height*4 字节）；返回是否产生非背景像素（证明文本真的画出来了）。
  // 不依赖 HWND，可无头运行。
  bool RenderToMemoryDib(const std::vector<std::string>& candidates, int highlighted,
                         int width, int height, std::uint8_t* argb) const;

 private:
  void EnsureWindow();
  void RenderToLayeredWindow();
  bool RenderLines(HDC dc, int width, int height,
                   const std::vector<std::string>& candidates, int highlighted) const;
  // 命中测试：窗口坐标 → 候选下标（-1 = 未命中候选文字区；与 RenderLines 同布局）
  int HitTestCandidate(int x, int y) const;

  void EnsureRoleWindow();
  void ShowRoleLayer();   // 按当前 theme/config_dir 渲染 role 图并显示/定位
  void HideRoleLayer();    // 随候选窗一起隐藏

  skin::Theme theme_;
  skin::Theme scaled_theme_;
  float dpi_scale_ = 1.0f;     // DPI 缩放系数（dpi / 96.0）
  bool dpi_inited_ = false;    // DPI 是否已初始化（只获取一次）
  std::string config_dir_;  // 皮肤图片目录（相对文件名 → 绝对路径解析用）
  std::vector<std::string> candidates_;
  std::string preedit_;     // 组合区文本（已选词+剩余拼音；空 = 不显示组合区）
  int highlighted_ = -1;
  ClickCallback click_cb_;
  ScrollCallback scroll_cb_;
  RightClickCallback right_click_cb_;
  int pos_x_ = 0;
  int pos_y_ = 0;
  bool has_position_ = false;
  // 位置未就绪时挂起的 Show 请求：SetPosition 到位后补弹。
  bool pending_show_ = false;
  // 的 m_sticky，WeaselPanel.cpp:1222-1292）：候选窗在屏幕底部被翻到光标
  // 上方后记住，内容/位置微小变化不弹回下方（防弹跳）；位置大幅变化
  // （>50px）或候选清空时重置。
  bool sticky_ = false;
  SIZE size_cache_{0, 0};  // 最近一次测量尺寸（防御日志用）
  HWND hwnd_ = nullptr;
  HWND role_hwnd_ = nullptr;  // role 角色图独立浮层窗口
  static const wchar_t kWindowClass[];
  static const wchar_t kRoleWindowClass[];

  bool role_edit_mode_ = false;    // 是否在编辑模式
  bool role_dragging_ = false;     // 是否正在拖拽
  POINT role_drag_start_{0,0};     // 拖拽起点
  int role_drag_start_height_ = 0; // 拖拽开始时的角色图高度
  int role_offset_x_ = 0;
  int role_drag_start_offset_x_ = 0; // 拖拽开始时的 x 偏移
};

}  // namespace ime::ui
