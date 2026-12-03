// 热键数值提示浮层实现。模块职责与线程契约见 osd.h。
//
// 绘制复用主窗口那一套（widgets / theme），观感与快速控制面板同族；几何与文案一律走
// osd_math.h 的纯函数（test_osd_math 回归），本文件只做「开窗、定位、画、按时淡出」。
#include "gui/osd.h"

#include <cstdint>
#include <string>

#include <windows.h>
#include <objbase.h>  // IStream：gdiplus 头依赖它（与 window.cpp / quick_panel.cpp 同一处理）

#include "gdiplus_compat.h"

#include "gui/dpi.h"
#include "gui/icons.h"
#include "gui/osd_math.h"
#include "gui/theme.h"
#include "gui/ui_ids.h"
#include "gui/widgets.h"

namespace gui {
namespace osd {

namespace {

using namespace gui::osd_math;

constexpr wchar_t kClass[] = L"hibernate_ctl_osd";

struct State {
  HWND hwnd = nullptr;
  bool visible = false;
  bool have_view = false;   // 有在展示的内容（false = 无需再驱动 alpha / 到期判定）
  View view;
  // 最后一次 show() / 续期时刻：alpha 与到期全部由它推，绝不在多处各存一份时间。
  int64_t shown_at_ms = 0;
  int last_alpha = -1;      // 差量写 alpha，避免每拍一次 SetLayeredWindowAttributes

  // 双缓冲（容量只增，与主窗口 / 面板 / 提醒浮层同策略）。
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
  if (g.mem_dc) {
    if (g.mem_bmp_old) SelectObject(g.mem_dc, g.mem_bmp_old);
    DeleteDC(g.mem_dc);
    g.mem_dc = nullptr;
  }
  if (g.mem_bmp) {
    DeleteObject(g.mem_bmp);
    g.mem_bmp = nullptr;
  }
  g.mem_bmp_old = nullptr;
  g.mem_w = 0;
  g.mem_h = 0;
}

// 圆角：用窗口区域裁出来（与面板 / 提醒浮层同一做法，不依赖 dwmapi / Win11）。
// 与 WS_EX_LAYERED 的整窗 alpha 可共存：区域裁剪发生在合成之前。
void apply_region(HWND hwnd, int w, int h) {
  if (w == g.region_w && h == g.region_h) return;
  const int diameter = dpi::to_physical(kRadius) * 2;
  HRGN region = CreateRoundRectRgn(0, 0, w + 1, h + 1, diameter, diameter);
  if (!region) return;
  if (SetWindowRgn(hwnd, region, TRUE) == 0) {
    // SetWindowRgn 成功时区域归系统所有（不能再碰该句柄）；失败时不归系统所有，
    // 所以必须自己回收，否则每次失败泄漏一个区域对象。
    // 同时**不写** region_w/h —— 写了会让同尺寸再也不会重试圆角（永久方角）。
    DeleteObject(region);
    return;
  }
  g.region_w = w;
  g.region_h = h;
}

void render(Gdiplus::Graphics& gfx, int W, int H) {
  const Palette& p = current_palette();
  const float s = dpi::scale();

  gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // 与主窗口同策略：>=150% 关闭 ClearType 亚像素渲染（收益为负且易产生色边）。
  if (s >= 1.5f) {
    gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
  } else {
    gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
  }
  gfx.Clear(Gdiplus::Color(p.bg_mica.a, p.bg_mica.r, p.bg_mica.g, p.bg_mica.b));
  gfx.ScaleTransform(s, s);

  const float lw = static_cast<float>(W) / s;
  const float lh = static_cast<float>(H) / s;

  const View& v = g.view;
  const bool has_sub = has_subtitle(v.unsupported, v.muted, v.adjusted_monitors);
  const Card c = layout(has_sub);

  // 卡片底：圆角 + 描边（0.5 偏移让 1px 描边落在物理像素内）。
  draw_card(&gfx, RectF(0.5f, 0.5f, lw - 1.0f, lh - 1.0f), kRadius);

  const char* icon = v.kind == Kind::Volume ? icons::VOLUME : icons::SUN;
  draw_icon(&gfx, icon, c.icon.x + c.icon.w * 0.5f, c.icon.y + c.icon.h * 0.5f, kIconSize,
            p.accent);

  draw_text(&gfx, value_text(v.unsupported, v.percent), c.value.x, c.value.y, 4,
            p.text_primary, true, c.value.h);

  // 进度条：轨道 + accent 填充。0% 不画填充段（零宽矩形在 GDI+ 下会画出诡异图形）。
  fill_rounded_safe(&gfx, to_rect(c.bar), p.control_alt, kBarH * 0.5f);
  const float frac = v.unsupported ? 0.0f : fraction(v.percent);
  if (frac > 0.0f) {
    fill_rounded_safe(&gfx, RectF(c.bar.x, c.bar.y, c.bar.w * frac, c.bar.h), p.accent,
                      kBarH * 0.5f);
  }

  if (has_sub) {
    draw_text(&gfx, subtitle_text(v.unsupported, v.muted, v.adjusted_monitors), c.sub.x,
              c.sub.y, 5, p.text_tertiary, true, c.sub.h);
  }
}

void paint(HWND hwnd) {
  PAINTSTRUCT ps;
  HDC hdc = BeginPaint(hwnd, &ps);
  RECT rc;
  GetClientRect(hwnd, &rc);
  const int W = rc.right - rc.left;
  const int H = rc.bottom - rc.top;
  if (W <= 0 || H <= 0) {
    EndPaint(hwnd, &ps);
    return;
  }
  dpi::refresh(hwnd);

  const bool need_rebuild = !g.mem_dc || W > g.mem_w || H > g.mem_h;
  if (need_rebuild) {
    release_backbuffer();
    g.mem_dc = CreateCompatibleDC(hdc);
    if (g.mem_dc) g.mem_bmp = CreateCompatibleBitmap(hdc, W, H);
    if (!g.mem_dc || !g.mem_bmp) {
      // 位图 / DC 创建失败（极少见：GDI 句柄耗尽）：本帧直接放弃，不进 BitBlt —— GDI+
      // Graphics 挂在空 DC 上会构造失败、BitBlt 会画出一片黑或什么都不画。
      // 不写 mem_w/mem_h，下一次 WM_PAINT 会按新尺寸再试一遍。
      release_backbuffer();
      EndPaint(hwnd, &ps);
      return;
    }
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

void hide() {
  g.have_view = false;
  if (!g.visible) return;
  g.visible = false;
  if (g.hwnd) ShowWindow(g.hwnd, SW_HIDE);
}

LRESULT CALLBACK osd_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;  // 双缓冲整幅重画，避免闪烁
    case WM_PAINT:
      paint(hwnd);
      return 0;
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;  // WS_EX_NOACTIVATE 的配套保险（点击穿透窗口通常收不到）
    case WM_DPICHANGED:
      // 瞬态浮层不做跨屏迁移：直接收起，下一次热键会按新屏重新定位与缩放。
      hide();
      return 0;
    case WM_DESTROY:
      g.hwnd = nullptr;
      g.visible = false;
      g.have_view = false;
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
  wc.lpfnWndProc = osd_wndproc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  wc.lpszClassName = kClass;
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

  // WS_EX_TOPMOST       数值提示的全部意义就是「在任何软件上都看得见」；
  // WS_EX_NOACTIVATE    绝不抢焦点（用户可能正在别的软件里打字）；
  // WS_EX_TOOLWINDOW    不进任务栏与 Alt+Tab；
  // WS_EX_LAYERED       整窗 alpha 淡出（配 SetLayeredWindowAttributes 的 LWA_ALPHA）；
  // WS_EX_TRANSPARENT   点击穿透 —— 它只活 1.4 秒，不该吃掉右下角底下的点击。
  g.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE |
                               WS_EX_LAYERED | WS_EX_TRANSPARENT,
                           kClass, L"睡鼠管家 数值提示", WS_POPUP, 0, 0, 1, 1, nullptr,
                           nullptr, wc.hInstance, nullptr);
  if (g.hwnd) SetLayeredWindowAttributes(g.hwnd, 0, 255, LWA_ALPHA);
}

// 定位并显示：光标所在显示器工作区右下角（弹在用户正在看的那块屏上）。
void place_and_show(int alpha) {
  POINT pt{};
  GetCursorPos(&pt);
  // 先把窗口挪到光标所在屏再读 DPI（与快捷面板 / 提醒浮层同一处理）：多显示器缩放不同时，
  // 沿用主窗口的缩放会算出过大 / 过小的浮层。
  SetWindowPos(g.hwnd, HWND_TOPMOST, pt.x, pt.y, 1, 1, SWP_NOACTIVATE | SWP_NOREDRAW);
  dpi::refresh(g.hwnd);

  const bool has_sub =
      has_subtitle(g.view.unsupported, g.view.muted, g.view.adjusted_monitors);
  const int w = dpi::to_physical(kCardW);
  const int h = dpi::to_physical(card_height(has_sub));
  int x = pt.x;
  int y = pt.y;
  if (const HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST)) {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(monitor, &mi)) {
      position(static_cast<float>(mi.rcWork.left), static_cast<float>(mi.rcWork.top),
               static_cast<float>(mi.rcWork.right - mi.rcWork.left),
               static_cast<float>(mi.rcWork.bottom - mi.rcWork.top), static_cast<float>(w),
               static_cast<float>(h), &x, &y);
    }
  }
  SetWindowPos(g.hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
  apply_region(g.hwnd, w, h);
  SetLayeredWindowAttributes(g.hwnd, 0, static_cast<BYTE>(alpha), LWA_ALPHA);
  ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
  g.visible = true;
  InvalidateRect(g.hwnd, nullptr, FALSE);
}

}  // namespace

void show(const View& v) {
  g.view = v;
  g.have_view = true;
  ensure_window();
  if (!g.hwnd) return;  // 创建失败：静默降级（热键本身照常生效，只是没有提示）
  // 连续触发：起点重置 + alpha 直接拉回不透明。不重播出现动画，也不闪。
  g.shown_at_ms = now_ms();
  g.last_alpha = 255;
  place_and_show(255);
}

void update() {
  if (!g.have_view) return;
  if (!g.visible) {
    g.have_view = false;
    return;
  }
  const int64_t elapsed = now_ms() - g.shown_at_ms;
  if (expired_at(elapsed)) {
    hide();
    return;
  }
  const int alpha = alpha_at(elapsed);
  if (alpha == g.last_alpha) return;
  g.last_alpha = alpha;
  SetLayeredWindowAttributes(g.hwnd, 0, static_cast<BYTE>(alpha), LWA_ALPHA);
  InvalidateRect(g.hwnd, nullptr, FALSE);
}

bool active() { return g.visible; }

void teardown() {
  if (g.hwnd) {
    DestroyWindow(g.hwnd);  // WM_DESTROY 里已把句柄与可见性清干净
    g.hwnd = nullptr;
  }
  release_backbuffer();
  g.visible = false;
  g.have_view = false;
  g.region_w = 0;
  g.region_h = 0;
}

}  // namespace osd
}  // namespace gui
