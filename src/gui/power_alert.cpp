// 置顶倒计时提醒浮层实现。模块职责与线程契约见 power_alert.h。
//
// 绘制复用主窗口那一套（FrameContext / widgets / power_alert_math），因此观感与
// 「即将休眠」对话框同族；差别与快捷面板一致：自成一套命中表/hover、底色与圆角靠
// SetWindowRgn 裁出来、瞬态浮层不做跨屏迁移。
#include "gui/power_alert.h"

#include <algorithm>
#include <string>

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>  // IStream：gdiplus 头依赖它（与 window.cpp / quick_panel.cpp 同一处理）

#include "gdiplus_compat.h"

#include "gui/commands.h"
#include "gui/dpi.h"
#include "gui/frame_context.h"
#include "gui/pages.h"
#include "gui/power_alert_math.h"
#include "gui/power_countdown.h"
#include "gui/ui_ids.h"
#include "gui/widgets.h"

namespace gui {
namespace power_alert {

namespace {

using namespace gui::power_alert_math;

constexpr wchar_t kClass[] = L"hibernate_ctl_power_alert";

// 「需要重绘吗」的判定键：只有这些字段变了才重画（心跳 5Hz，而内容按秒推进）。
struct RenderKey {
  int remain = -1;
  bool remind = false;
  bool from_remote = false;
  std::string action;
  std::string label;
};

bool same_key(const RenderKey& a, const RenderKey& b) {
  return a.remain == b.remain && a.remind == b.remind && a.from_remote == b.from_remote &&
         a.action == b.action && a.label == b.label;
}

struct State {
  HWND hwnd = nullptr;
  bool visible = false;
  UiState* st = nullptr;                  // 指向全局 g_ui，进程生命周期内稳定
  scheduler::SchedulerApp* app = nullptr;
  View view;
  HitRegistry hits;                       // 浮层自己的命中表：每帧重建、反向遍历
  Cmd hover = CMD_NONE;
  bool mouse_tracked = false;
  bool have_key = false;
  RenderKey key;

  // 双缓冲（容量只增，与主窗口 / 面板同策略）。
  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  HBITMAP mem_bmp_old = nullptr;
  int mem_w = 0, mem_h = 0;
  // SetWindowRgn 不回收旧 HRGN：只在尺寸变化时重建，避免每次弹出泄漏一个区域对象。
  int region_w = 0, region_h = 0;
};

State g;

RectF to_rect(const Box& b) { return RectF(b.x, b.y, b.w, b.h); }

void release_backbuffer() {
  if (g.mem_dc && g.mem_bmp_old) SelectObject(g.mem_dc, g.mem_bmp_old);
  if (g.mem_bmp) {
    DeleteObject(g.mem_bmp);
    g.mem_bmp = nullptr;
  }
  if (g.mem_dc) {
    DeleteDC(g.mem_dc);
    g.mem_dc = nullptr;
  }
  g.mem_bmp_old = nullptr;
  g.mem_w = 0;
  g.mem_h = 0;
}

// 圆角：用窗口区域裁出来（与快捷面板同一做法，不依赖 dwmapi / Win11）。
void apply_region(HWND hwnd, int w, int h) {
  if (w == g.region_w && h == g.region_h) return;
  const int diameter = dpi::to_physical(kRadius) * 2;
  HRGN region = CreateRoundRectRgn(0, 0, w + 1, h + 1, diameter, diameter);
  if (!region) return;
  SetWindowRgn(hwnd, region, TRUE);  // 成功后区域归系统所有，不能再持有该句柄
  g.region_w = w;
  g.region_h = h;
}

// 剩余秒数：复用 power_countdown 的取整规则（向上取整），避免两处各写一份而在
// 「刚弹出来显示 10 还是 9」这种细节上漂移。
int view_remaining_seconds(const View& v, int64_t now) {
  return power_countdown::remaining_seconds(true, now, v.due_at_ms);
}

RenderKey key_of(const View& v, int64_t now) {
  RenderKey k;
  k.remain = view_remaining_seconds(v, now);
  k.remind = v.remind;
  k.from_remote = v.from_remote;
  k.action = v.action;
  k.label = v.label;
  return k;
}

void render(Gdiplus::Graphics& gfx, int W, int H) {
  if (!g.st) return;
  const Palette& p = current_palette();
  const float s = dpi::scale();

  gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // 与主窗口同策略：≥150% 关闭 ClearType 亚像素渲染（收益为负且易产生色边）。
  if (s >= 1.5f) {
    gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
  } else {
    gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
  }
  gfx.Clear(Gdiplus::Color(p.bg_mica.a, p.bg_mica.r, p.bg_mica.g, p.bg_mica.b));
  gfx.ScaleTransform(s, s);

  const float lw = static_cast<float>(W) / s;
  const float lh = static_cast<float>(H) / s;

  // 变量名刻意不叫 layout：power_alert_math::layout() 是排版函数，同名会被这个局部变量遮蔽。
  Layout frame_layout;  // 浮层没有侧栏与滚动：整块客户区就是内容区
  frame_layout.w = lw;
  frame_layout.h = lh;
  g.hits.clear();
  FrameContext fc(&gfx, g.app, *g.st, g.hits, frame_layout, lw, lh);
  fc.set_hover_id(g.hover);

  const View& v = g.view;
  const Card c = layout(v.remind);
  const int64_t now = now_ms();
  const int remain = view_remaining_seconds(v, now);

  // 卡片底：圆角 + 描边（0.5 偏移让 1px 描边落在物理像素内）。
  draw_card(&gfx, RectF(0.5f, 0.5f, lw - 1.0f, lh - 1.0f), kRadius);

  // ── 标题行：动作身份色圆点 + 标题 + （远程时）来源徽章 ──
  const int action_idx = v.action == "sleep" ? 1 : 0;
  const Color& identity = action_color(action_idx);
  fill_rounded_safe(&gfx,
                    RectF(c.title.x, c.title.y + (c.title.h - 12.0f) * 0.5f, 12.0f, 12.0f),
                    identity, 6.0f);
  draw_text(&gfx, title(v.remind, v.action), c.title.x + 20.0f, c.title.y, 2, p.text_primary,
            true, c.title.h);
  const std::string badge_text = badge(v.remind, v.from_remote);
  if (!badge_text.empty()) {
    Chip chip;
    chip.text = badge_text;
    chip.tone = Tone::Accent;
    draw_chip(&gfx, to_rect(c.badge), chip);
  }

  // ── 副标题：计划名（立即动作态没有「哪条计划」的概念，槽位留空）──
  const std::string sub = subtitle(v.remind, v.label);
  if (!sub.empty()) {
    draw_text(&gfx, ellipsize(sub, 5, c.subtitle.w), c.subtitle.x, c.subtitle.y, 5,
              p.text_tertiary, true, c.subtitle.h);
  }

  // ── 倒计时：大号等宽数字 + 说明 ──
  draw_text(&gfx, std::to_string(remain), c.seconds.x, c.seconds.y, 4, identity, true,
            c.seconds.h);
  draw_text(&gfx, caption(v.remind, v.action), c.caption.x, c.caption.y, 0, p.text_secondary,
            true, c.caption.h);

  // ── 进度条：剩余比例，从右向左收缩（只是宽度变小，左端固定）──
  fill_rounded_safe(&gfx, to_rect(c.progress), p.control_alt, kProgressH * 0.5f);
  const int64_t remain_ms = std::max<int64_t>(0, v.due_at_ms - now);
  const int64_t total_ms = v.total_ms > 0 ? v.total_ms : 1;
  const float frac = progress(static_cast<float>(remain_ms), static_cast<float>(total_ms));
  if (frac > 0.0f) {
    fill_rounded_safe(&gfx,
                      RectF(c.progress.x, c.progress.y, c.progress.w * frac, c.progress.h),
                      identity, kProgressH * 0.5f);
  }

  // ── 说明 + 按钮 ──
  draw_text(&gfx, ellipsize(hint(v.remind), 5, c.hint.w), c.hint.x, c.hint.y, 5,
            p.text_tertiary, true, c.hint.h);

  Button primary;
  primary.text = primary_label(v.remind);
  primary.style = BtnStyle::Danger;
  primary.rect = to_rect(c.primary);
  draw_command_button(fc, primary, power_alert_cmd(kPowerAlertSlotPrimary));

  if (c.has_secondary) {
    Button secondary;
    secondary.text = secondary_label(v.remind);
    secondary.style = BtnStyle::Standard;
    secondary.rect = to_rect(c.secondary);
    draw_command_button(fc, secondary, power_alert_cmd(kPowerAlertSlotSecondary));
  }
}

void paint(HWND hwnd) {
  PAINTSTRUCT ps;
  HDC hdc = BeginPaint(hwnd, &ps);
  RECT rc;
  GetClientRect(hwnd, &rc);
  const int W = rc.right - rc.left;
  const int H = rc.bottom - rc.top;
  if (W <= 0 || H <= 0 || !g.st) {
    EndPaint(hwnd, &ps);
    return;
  }
  dpi::refresh(hwnd);

  const bool need_rebuild = !g.mem_dc || W > g.mem_w || H > g.mem_h;
  if (need_rebuild) {
    release_backbuffer();
    g.mem_dc = CreateCompatibleDC(hdc);
    g.mem_bmp = CreateCompatibleBitmap(hdc, W, H);
    g.mem_bmp_old = static_cast<HBITMAP>(SelectObject(g.mem_dc, g.mem_bmp));
    g.mem_w = W;
    g.mem_h = H;
  }
  {
    Gdiplus::Graphics gfx(g.mem_dc);
    render(gfx, W, H);
  }
  BitBlt(hdc, 0, 0, W, H, g.mem_dc, 0, 0, SRCCOPY);
  EndPaint(hwnd, &ps);
}

void on_click(float lx, float ly) {
  const Cmd id = g.hits.hit_test(lx, ly);
  if (!is_power_alert_cmd(static_cast<int>(id))) return;
  if (!g.st || !g.app) return;
  // 先收起浮层再派发命令：取消 / 知道了 之后窗口内的状态已经变了，立即收起比等下一拍
  // （200ms 后 update() 才会算出 active=false）更跟手。
  hide();
  on_power_alert_command(id, *g.st, *g.app);
}

LRESULT CALLBACK alert_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;  // 双缓冲整幅重画，避免闪烁
    case WM_PAINT:
      paint(hwnd);
      return 0;
    case WM_MOUSEACTIVATE:
      // 点击本窗口不要激活它（WS_EX_NOACTIVATE 的配套保险）：抢焦点会打断用户正在输入的内容。
      return MA_NOACTIVATE;
    case WM_MOUSEMOVE: {
      const float lx = dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam)));
      const float ly = dpi::to_logical(static_cast<int>(GET_Y_LPARAM(lParam)));
      if (!g.mouse_tracked) {
        TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd, 0};
        if (TrackMouseEvent(&t)) g.mouse_tracked = true;
      }
      const Cmd hover = g.hits.hit_test(lx, ly);
      if (hover != g.hover) {
        g.hover = hover;
        invalidate();
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      g.mouse_tracked = false;
      if (g.hover != CMD_NONE) {
        g.hover = CMD_NONE;
        invalidate();
      }
      return 0;
    case WM_LBUTTONUP: {
      on_click(dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam))),
               dpi::to_logical(static_cast<int>(GET_Y_LPARAM(lParam))));
      return 0;
    }
    case WM_DPICHANGED:
      // 瞬态浮层不做跨屏迁移：先收起，下一拍（≤200ms）update() 会按新屏重新定位与缩放。
      // 用户把窗口拖到另一块缩放的显示器上时，这比现场按新 DPI 重排更不容易出错。
      hide();
      return 0;
    case WM_DESTROY:
      g.hwnd = nullptr;
      g.visible = false;
      g.region_w = 0;
      g.region_h = 0;
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ensure_window() {
  if (g.hwnd) return;
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  // CS_DROPSHADOW：系统「在菜单下显示阴影」关闭时自动降级为无阴影。
  wc.style = CS_DROPSHADOW;
  wc.lpfnWndProc = alert_wndproc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  wc.lpszClassName = kClass;
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

  // WS_EX_TOPMOST  浮在最上层（提醒的全部意义就在这里）；
  // WS_EX_NOACTIVATE 绝不抢焦点（关键字在别的软件里时不能打断输入）；
  // WS_EX_TOOLWINDOW 不进任务栏与 Alt+Tab（它是个瞬态提醒，不是应用窗口）。
  g.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kClass,
                           L"睡鼠管家 提醒", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                           wc.hInstance, nullptr);
}

// 定位并显示：光标所在显示器工作区居中偏上（弹在用户正在看的那块屏上）。
void show_window() {
  ensure_window();
  if (!g.hwnd) return;  // 创建失败：静默降级到窗口内提示 + 系统通知

  POINT pt{};
  GetCursorPos(&pt);
  // 先把窗口挪到光标所在屏再读 DPI（与快捷面板同一处理）：多显示器缩放不同时，
  // 沿用主窗口的缩放会算出过大/过小的浮层。
  SetWindowPos(g.hwnd, HWND_TOPMOST, pt.x, pt.y, 1, 1, SWP_NOACTIVATE | SWP_NOREDRAW);
  dpi::refresh(g.hwnd);

  const int w = dpi::to_physical(kCardW);
  const int h = dpi::to_physical(kCardH);
  int x = pt.x;
  int y = pt.y;
  if (const HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST)) {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(monitor, &mi)) {
      power_alert_math::position(
          static_cast<float>(mi.rcWork.left), static_cast<float>(mi.rcWork.top),
          static_cast<float>(mi.rcWork.right - mi.rcWork.left),
          static_cast<float>(mi.rcWork.bottom - mi.rcWork.top), static_cast<float>(w),
          static_cast<float>(h), &x, &y);
    }
  }
  SetWindowPos(g.hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
  apply_region(g.hwnd, w, h);
  ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);

  if (GetCapture() == g.hwnd) ReleaseCapture();
  g.visible = true;
  g.hover = CMD_NONE;
  g.mouse_tracked = false;
  InvalidateRect(g.hwnd, nullptr, FALSE);
}

}  // namespace

void update(UiState& st, scheduler::SchedulerApp& app, const View& view) {
  g.st = &st;
  g.app = &app;

  if (!view.active) {
    hide();
    return;
  }

  ensure_window();
  if (!g.hwnd) return;  // 创建失败：本拍放弃显示，下一拍会再试（成本仅为一次 CreateWindowExW 失败）

  g.view = view;
  const RenderKey key = key_of(view, now_ms());
  const bool key_changed = !g.have_key || !same_key(key, g.key);
  g.key = key;
  g.have_key = true;

  if (!g.visible) {
    show_window();
    return;  // show_window 内部已 invalidate
  }
  if (key_changed) invalidate();
}

void hide() {
  g.have_key = false;
  if (g.hwnd && GetCapture() == g.hwnd) ReleaseCapture();
  g.mouse_tracked = false;
  g.hover = CMD_NONE;
  if (!g.visible) return;
  g.visible = false;
  if (g.hwnd) ShowWindow(g.hwnd, SW_HIDE);
}

bool visible() { return g.visible; }

void invalidate() {
  if (!g.hwnd || !g.visible) return;
  InvalidateRect(g.hwnd, nullptr, FALSE);
}

void teardown() {
  if (g.hwnd) {
    DestroyWindow(g.hwnd);  // WM_DESTROY 里已把句柄与可见性清干净
    g.hwnd = nullptr;
  }
  release_backbuffer();
  g.visible = false;
  g.st = nullptr;
  g.app = nullptr;
  g.have_key = false;
  g.region_w = 0;
  g.region_h = 0;
}

}  // namespace power_alert
}  // namespace gui
