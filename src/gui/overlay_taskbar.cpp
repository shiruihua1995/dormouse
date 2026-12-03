// 贴底占用悬浮条实现。窗口范式（区域裁剪 + 双缓冲 + 整窗 alpha + DPI 跟随）
// 全部沿用 osd.cpp：那套已经在多屏 / 125%150% / 明暗主题下用过，不另起一套。

#include "gui/overlay_taskbar.h"

#include <windows.h>

#include <objbase.h>  // IStream：gdiplus 头依赖它（与 osd.cpp / window.cpp 同一处理）
#include "gdiplus_compat.h"

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

#include "gui/dpi.h"
#include "gui/metrics_host.h"
#include "gui/overlays.h"
#include "gui/theme.h"
#include "gui/widgets.h"
#include "metrics_math.h"
#include "power.h"

namespace gui {
namespace overlay_taskbar {

namespace {

constexpr wchar_t kClass[] = L"hibernate_ctl_overlay_taskbar";

// ── 布局（逻辑单位；全部经 dpi 缩放）──
constexpr float kHandleW = 176.0f;
constexpr float kHandleH = 26.0f;
constexpr float kPanelW = 452.0f;
constexpr float kHeaderH = 24.0f;
constexpr float kRowH = 30.0f;
constexpr float kPanelPad = 12.0f;
constexpr float kRadius = 10.0f;
constexpr float kEdgeGap = 6.0f;  // 距工作区底边的间隙

// 展开后右键「点两次才执行」的确认窗口。第一次点亮的行在 3 秒内保持待确认。
constexpr int64_t kKillConfirmMs = 3000;
constexpr UINT_PTR kTimerCollapse = 1;
constexpr UINT kCollapseDelayMs = 320;

// 折叠形态下，鼠标移出到收起之间的延迟。
// 不做延迟的话，鼠标沿底部横向划过时会「闪一下又收起」——观感像是窗口在抖。
struct State {
  HWND hwnd = nullptr;
  bool visible = false;
  bool expanded = false;
  bool tracking_leave = false;
  bool debug_expanded = false;

  // 已绘制的采样版本：同一版本不重绘（与主窗口「内容没变不重画」同一约定）。
  uint64_t painted_revision = 0;
  bool painted_enabled = false;

  // 上次布局尺寸（物理像素），用于判断是否需要重建双缓冲。
  int layout_w = 0;
  int layout_h = 0;

  // 待确认结束的行（右键第一次），配合 3 秒窗口。
  uint32_t pending_pid = 0;
  std::string pending_name;
  int64_t pending_at_ms = 0;

  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  HBITMAP mem_bmp_old = nullptr;
  int mem_w = 0, mem_h = 0;
  int region_w = 0, region_h = 0;
};

State g;

std::atomic<bool> g_enabled{false};

// ── 进程名缩略（首个字母/汉字）──
//
// 刻意不做「从 exe 路径提取真图标」：那需要为每行取一次可执行路径并
// ExtractIconEx + 缓存 HICON（还要处理图标销毁），而悬浮条是**每秒重绘**的常驻窗口，
// 一旦缓存键设计不当就是每秒几十次系统调用。首字母方块虽然朴素，但零成本、不闪烁，
// 且不依赖任何外部资源。若将来要做真图标，务必复用 metrics_host 已有的路径查询与缓存。
std::string monogram(const std::string& name) {
  if (name.empty()) return "?";
  // 取 UTF-8 的首个字符：中文应用名占 3 字节，直接取 1 字节会得到乱码。
  const unsigned char first = static_cast<unsigned char>(name[0]);
  size_t length = 1;
  if ((first & 0xE0) == 0xC0) {
    length = 2;
  } else if ((first & 0xF0) == 0xE0) {
    length = 3;
  } else if ((first & 0xF8) == 0xF0) {
    length = 4;
  }
  if (name.size() < length) return name.substr(0, 1);
  std::string head = name.substr(0, length);
  // 去掉常见后缀噪音，让方块里显示「chrome」而不是「c」（.exe 的后缀在名称列已经能看到）
  return head;
}

// ── 数据 ──
struct RowView {
  uint32_t pid = 0;
  std::string name;
  std::string cpu;
  std::string mem;
  std::string gpu;
  bool kill_allowed = false;
  std::string kill_reason;
};

std::vector<RowView> collect_rows(bool& has_data) {
  const metrics_host::Snapshot snap = metrics_host::snapshot();
  has_data = snap.valid;
  std::vector<RowView> rows;
  rows.reserve(snap.overlay_rows.size());
  for (const auto& row : snap.overlay_rows) {
    RowView view;
    view.pid = row.pid;
    view.name = row.name;
    view.cpu = metrics_math::format_percent(row.cpu_pct);
    view.mem = metrics_math::format_memory(row.mem_mb);
    view.gpu = metrics_math::format_percent(row.gpu_pct);
    view.kill_allowed = row.kill_allowed;
    view.kill_reason = row.kill_reason;
    rows.push_back(view);
  }
  return rows;
}

// ── 布局计算 ──
struct Layout {
  int win_w = 0;  // 物理像素
  int win_h = 0;
  int x = 0;
  int y = 0;
  float logical_w = 0;
  float logical_h = 0;
  float panel_h = 0;  // 展开时面板高度（逻辑）
};

Layout compute_layout(bool expanded, size_t row_count) {
  const unsigned rows = static_cast<unsigned>(std::max<size_t>(1, row_count));

  const float panel_h = expanded
                            ? kPanelPad * 2.0f + kHeaderH + static_cast<float>(rows) * kRowH
                            : 0.0f;
  const float logical_w = expanded ? kPanelW : kHandleW;
  // 展开时窗口 = 面板 + 把手（把手留在最底部，鼠标不必在两个分离的窗口间来回移动）
  const float logical_h = expanded ? panel_h + kHandleH : kHandleH;

  Layout out;
  out.logical_w = logical_w;
  out.logical_h = logical_h;
  out.panel_h = panel_h;
  out.win_w = dpi::to_physical(logical_w);
  out.win_h = dpi::to_physical(logical_h);

  // 定位：工作区（排除任务栏）底边居中。
  // 用工作区而不是全屏：贴在全屏底边会被任务栏盖住，用户永远看不到。
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const int work_w = work.right - work.left;
  const int work_h = work.bottom - work.top;
  out.x = work.left + (work_w - out.win_w) / 2;
  out.y = work.top + work_h - out.win_h - dpi::to_physical(kEdgeGap);
  return out;
}

// ── 绘制 ──
void render(Gdiplus::Graphics& gfx, const Layout& out, bool expanded,
            const std::vector<RowView>& rows, bool has_data, const Palette& p) {
  const float s = dpi::scale();
  gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  if (s >= 1.5f) {
    gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
  } else {
    gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
  }
  // 整窗透明底：悬浮条只用卡片占据的部分可见，其余是透明的（WS_EX_LAYERED 的 alpha
  // 作用在整窗上，所以底色必须用全透明而不是主题背景色，否则会是一块方形遮罩）。
  gfx.Clear(Gdiplus::Color(0, 0, 0, 0));
  gfx.ScaleTransform(s, s);

  const float w = out.logical_w;
  const float handle_y = expanded ? out.panel_h : 0.0f;

  if (expanded) {
    const RectF panel(0.5f, 0.5f, w - 1.0f, out.panel_h - 1.0f);
    draw_card(&gfx, panel, kRadius);

    float ry = kPanelPad;
    const std::string header = has_data
                                   ? "占用最高的应用（右键两次结束）"
                                   : "尚未采集到数据（性能采集可能已关闭）";
    draw_text(&gfx, header, kPanelPad, ry, 5, p.text_tertiary, true, kHeaderH);
    ry += kHeaderH;

    // 列位置：名称 / CPU / 内存 / 显卡（三列读数右对齐，等宽数字对齐更整齐）
    const float icon_x = kPanelPad;
    const float name_x = icon_x + 22.0f;
    const float name_w = 176.0f;
    const float cpu_x = name_x + name_w;
    const float cpu_w = 74.0f;
    const float mem_x = cpu_x + cpu_w;
    const float mem_w = 84.0f;
    const float gpu_x = mem_x + mem_w;

    for (size_t i = 0; i < rows.size(); ++i) {
      const RowView& row = rows[i];
      const RectF line(kPanelPad * 0.5f, ry, w - kPanelPad, kRowH);
      const bool pending = g.pending_pid == row.pid && !g.pending_name.empty() &&
                           power::now_epoch_ms() - g.pending_at_ms <= kKillConfirmMs;
      // 待确认的行高亮：右键两次确认如果没有任何视觉反馈，用户第二次点的时候
      // 会怀疑「第一次到底生效了没有」，于是反复点。
      if (pending) {
        fill_rounded_safe(&gfx, line, row.kill_allowed ? p.accent : p.control_alt, 6.0f);
      }

      // 首字母方块：用 accent / 静音色区分「可结束」与「受保护」
      const RectF badge(icon_x, ry + (kRowH - 18.0f) * 0.5f, 18.0f, 18.0f);
      fill_rounded_safe(&gfx, badge, row.kill_allowed ? p.accent : p.control_alt, 5.0f);
      draw_text(&gfx, monogram(row.name), badge.x + 5.0f, badge.y + 1.0f, 5,
                row.kill_allowed ? p.text_on_accent : p.text_tertiary, true, badge.h);

      draw_text(&gfx, ellipsize(row.name, 5, name_w - 8.0f), name_x, ry, 5, p.text_primary, true,
                kRowH);
      draw_text(&gfx, row.cpu, cpu_x, ry, 5, p.text_secondary, true, kRowH);
      draw_text(&gfx, row.mem, mem_x, ry, 5, p.text_secondary, true, kRowH);
      draw_text(&gfx, row.gpu, gpu_x, ry, 5, p.text_secondary, true, kRowH);
      ry += kRowH;
    }
  }

  // 把手：贴底的一条窄带。文字必须说明「悬停展开」，否则用户只会看到一个没用的标签。
  const RectF handle(0.5f, handle_y + 0.5f, w - 1.0f, kHandleH - 1.0f);
  draw_card(&gfx, handle, expanded ? 6.0f : kRadius);
  const std::string label = expanded ? "收起" : (has_data ? "资源占用" : "资源占用（未采集）");
  draw_text(&gfx, label, 12.0f, handle_y, 5, p.text_secondary, true, kHandleH);
  // 右侧提示：把交互方式写出来（鼠标移入展开 / 右键两次结束）
  draw_text(&gfx, expanded ? "移开自动收起" : "鼠标移入展开", w - 108.0f, handle_y, 5,
            p.text_tertiary, true, kHandleH);
}

// ── 双缓冲与区域（与 osd.cpp 同策略）──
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

void apply_region(HWND hwnd, int w, int h) {
  if (w == g.region_w && h == g.region_h) return;
  const int diameter = dpi::to_physical(kRadius) * 2;
  HRGN region = CreateRoundRectRgn(0, 0, w + 1, h + 1, diameter, diameter);
  if (!region) return;
  if (SetWindowRgn(hwnd, region, TRUE) == 0) {
    DeleteObject(region);
    return;
  }
  g.region_w = w;
  g.region_h = h;
}

// 把整窗内容画进给定 HDC。WM_PAINT 与 WM_PRINTCLIENT 共用这一份，
// 两处各写一份必然漂（典型症状：屏幕上是新的、截图里是旧的）。
void render_to_dc(HWND hwnd, HDC hdc, int W, int H) {
  if (W <= 0 || H <= 0 || hdc == nullptr) return;
  dpi::refresh(hwnd);

  bool has_data = false;
  const std::vector<RowView> rows = collect_rows(has_data);

  const bool need_rebuild = !g.mem_dc || W > g.mem_w || H > g.mem_h;
  if (need_rebuild) {
    release_backbuffer();
    g.mem_dc = CreateCompatibleDC(hdc);
    if (g.mem_dc) g.mem_bmp = CreateCompatibleBitmap(hdc, W, H);
    if (!g.mem_dc || !g.mem_bmp) {
      // 位图 / DC 创建失败（极少见：GDI 句柄耗尽）：本帧直接放弃，不写 mem_w/mem_h，
      // 下一次 WM_PAINT 会按新尺寸再试一遍。
      release_backbuffer();
      return;
    }
    g.mem_bmp_old = static_cast<HBITMAP>(SelectObject(g.mem_dc, g.mem_bmp));
    g.mem_w = W;
    g.mem_h = H;
  }
  {
    const Layout out = compute_layout(g.expanded, rows.size());
    Gdiplus::Graphics gfx(g.mem_dc);
    render(gfx, out, g.expanded, rows, has_data, current_palette());
  }
  BitBlt(hdc, 0, 0, W, H, g.mem_dc, 0, 0, SRCCOPY);
}

void paint(HWND hwnd) {
  PAINTSTRUCT ps;
  HDC hdc = BeginPaint(hwnd, &ps);
  RECT rc;
  GetClientRect(hwnd, &rc);
  render_to_dc(hwnd, hdc, rc.right - rc.left, rc.bottom - rc.top);
  EndPaint(hwnd, &ps);
}

// ── 显示与定位 ──
void apply_layout(HWND hwnd) {
  bool has_data = false;
  const std::vector<RowView> rows = collect_rows(has_data);
  const Layout out = compute_layout(g.expanded, rows.size());
  const RECT target{out.x, out.y, out.x + out.win_w, out.y + out.win_h};
  // 尺寸变化时 SetWindowPos 会触发 WM_PAINT；不变时只移动，避免闪烁。
  const bool need_resize = (target.right - target.left) != g.layout_w ||
                           (target.bottom - target.top) != g.layout_h;
  if (need_resize) {
    g.layout_w = target.right - target.left;
    g.layout_h = target.bottom - target.top;
    // 尺寸变了：区域缓存必须失效（否则圆角会按旧尺寸裁）
    g.region_w = 0;
    g.region_h = 0;
  }
  SetWindowPos(hwnd, HWND_TOPMOST, target.left, target.top, g.layout_w, g.layout_h,
               SWP_NOACTIVATE | SWP_SHOWWINDOW);
  apply_region(hwnd, g.layout_w, g.layout_h);
}

void show(bool expanded) {
  if (!g.hwnd) return;
  const bool changed = g.expanded != expanded;
  g.expanded = expanded;
  if (!g.visible) {
    g.visible = true;
    // alpha 只在首次显示时设一次（后续形态切换不需要改透明度）
    SetLayeredWindowAttributes(g.hwnd, 0, 255, LWA_ALPHA);
  }
  if (changed) release_backbuffer();  // 尺寸变了：位图按新尺寸重建
  apply_layout(g.hwnd);
  InvalidateRect(g.hwnd, nullptr, FALSE);
}

void hide() {
  g.expanded = false;
  if (!g.visible) return;
  g.visible = false;
  if (g.hwnd) {
    KillTimer(g.hwnd, kTimerCollapse);
    ShowWindow(g.hwnd, SW_HIDE);
  }
}

// ── 命中：把鼠标坐标（物理像素）换算回逻辑，判断落在哪一行 ──
int hit_row(int mouse_y, size_t row_count) {
  if (!g.expanded || row_count == 0) return -1;
  const float logical_y = dpi::to_logical(mouse_y);
  // 面板高度必须按**当前行数**算（行数随榜单变化），写成常量会在行数变少时
  // 让下方空白区也算作命中，右键点到空处却报「已受理」。
  const float panel_h =
      kPanelPad * 2.0f + kHeaderH + static_cast<float>(row_count) * kRowH;
  if (logical_y < 0 || logical_y > panel_h) return -1;
  const float rel = logical_y - kPanelPad - kHeaderH;
  if (rel < 0) return -1;
  const int index = static_cast<int>(rel / kRowH);
  if (index < 0 || index >= static_cast<int>(row_count)) return -1;
  return index;
}

// ── 右键两次确认结束 ──
void handle_right_click(int mouse_y) {
  bool has_data = false;
  const std::vector<RowView> rows = collect_rows(has_data);
  const int index = hit_row(mouse_y, rows.size());
  if (index < 0) return;
  const RowView& row = rows[static_cast<size_t>(index)];

  if (!row.kill_allowed) {
    // 受保护的行必须回绝并说明原因（与页面上的置灰同一份判据，避免两处口径不一致）
    toast_queue().push("无法结束 " + row.name + "：" +
                           (row.kill_reason.empty() ? "该进程受保护" : row.kill_reason),
                       Tone::Caution);
    return;
  }

  const int64_t now = power::now_epoch_ms();
  const bool armed = g.pending_pid == row.pid && !g.pending_name.empty() &&
                     now - g.pending_at_ms <= kKillConfirmMs;
  if (!armed) {
    // 第一次：只记下待确认，并给出明确提示。
    // 之所以用「右键两次」而不是弹一个确认对话框：悬浮条是 WS_EX_NOACTIVATE 的常驻小窗，
    // 为它拉一个模态框会抢焦点并打断用户当前的操作；而结束进程是不可逆动作，
    // 又不能不做确认。两次右键是小窗场景下代价最低、又能被学会的确认方式。
    g.pending_pid = row.pid;
    g.pending_name = row.name;
    g.pending_at_ms = now;
    toast_queue().push("再次右键确认结束 " + row.name + "（" +
                           std::to_string(kKillConfirmMs / 1000) + " 秒内有效）",
                       Tone::Caution);
    InvalidateRect(g.hwnd, nullptr, FALSE);
    return;
  }

  g.pending_pid = 0;
  g.pending_name.clear();
  g.pending_at_ms = 0;
  // 真正执行：走与页面、云端完全同一条链路（metrics_host 内部仍会复核名字与黑名单）
  metrics_host::request_kill(row.pid, row.name);
  InvalidateRect(g.hwnd, nullptr, FALSE);
}

void ensure_window() {
  if (g.hwnd) return;
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
    switch (msg) {
      case WM_MOUSEMOVE: {
        if (!g.expanded) {
          show(true);
        }
        if (!g.tracking_leave) {
          TRACKMOUSEEVENT tme = {};
          tme.cbSize = sizeof(tme);
          tme.dwFlags = TME_LEAVE;
          tme.hwndTrack = hwnd;
          if (TrackMouseEvent(&tme)) g.tracking_leave = true;
        }
        return 0;
      }
      case WM_MOUSELEAVE: {
        g.tracking_leave = false;
        // 延迟收起：鼠标沿底边横向划过时不应来回抖动
        SetTimer(hwnd, kTimerCollapse, kCollapseDelayMs, nullptr);
        return 0;
      }
      case WM_RBUTTONUP: {
        // 不用 GET_Y_LPARAM：它需要 windowsx.h；HIWORD 取有符号低 16 位就是同一件事
        // （鼠标 y 为负的极端多屏布局下，GET_Y_LPARAM 的符号处理也依赖同一套宏）。
        handle_right_click(static_cast<int>(static_cast<short>(HIWORD(lParam))));
        return 0;
      }
      case WM_LBUTTONUP: {
        // 左键切换形态：给「不想等悬停」的用户一个确定性入口
        KillTimer(hwnd, kTimerCollapse);
        show(!g.expanded);
        return 0;
      }
      case WM_TIMER: {
        if (wParam == kTimerCollapse) {
          KillTimer(hwnd, kTimerCollapse);
          if (!g.debug_expanded) hide();
        }
        return 0;
      }
      case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
      case WM_PRINTCLIENT: {
        // 支持被截图/辅助工具捕获。**这不是可选的装饰**：
        // 悬浮条是 WS_EX_LAYERED 窗口，用 BitBlt 抓屏（Graphics.CopyFromScreen）
        // 抓不到它 —— 会拍到它背后的桌面。要有 PrintWindow 这条路才可能验证它长什么样。
        RECT rc;
        GetClientRect(hwnd, &rc);
        render_to_dc(hwnd, reinterpret_cast<HDC>(wParam), rc.right - rc.left, rc.bottom - rc.top);
        return 0;
      }
      case WM_ERASEBKGND:
        return 1;  // 全部自绘，禁掉系统擦背景（否则会闪白）
      case WM_PAINT:
        paint(hwnd);
        return 0;
      case WM_NCDESTROY: {
        g.hwnd = nullptr;
        return 0;
      }
      default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
  };
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = kClass;
  wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

  // WS_EX_TOPMOST      贴在一切窗口之上（否则会被浏览器全屏盖住，等于没有）
  // WS_EX_NOACTIVATE   绝不抢焦点（用户可能正在别的软件里打字）
  // WS_EX_TOOLWINDOW   不进任务栏与 Alt+Tab
  // WS_EX_LAYERED      整窗 alpha（配合下方 SetLayeredWindowAttributes）
  // 刻意**不加** WS_EX_TRANSPARENT：展开时要能接收右键，点击穿透会吃掉它。
  g.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                           kClass, L"睡鼠管家 资源占用", WS_POPUP, 0, 0, 1, 1, nullptr,
                           nullptr, wc.hInstance, nullptr);
}

}  // namespace

void set_enabled(bool enabled) {
  // 干跑期间由调试开关独占控制：配置里 overlayEnabled 缺键时是关的（3.20.2 起默认关），
  // 若不禁用这条路径，每一拍心跳的 set_enabled(false) 会把
  // set_debug_expanded 刚打开的悬浮条立刻关掉 —— 干跑于是什么都没验到。
  if (g.debug_expanded) return;
  if (enabled == g_enabled.load(std::memory_order_relaxed)) return;
  g_enabled.store(enabled, std::memory_order_relaxed);
  if (!enabled) {
    hide();
    // 关闭时**销毁**窗口而不是留着隐藏：它是一个常驻顶层窗口，
    // 留着就仍会被别的一些工具（录屏、窗口枚举、Alt+Tab 替代品）看见。
    if (g.hwnd) {
      DestroyWindow(g.hwnd);
      g.hwnd = nullptr;
    }
    release_backbuffer();
    g.region_w = 0;
    g.region_h = 0;
    g.layout_w = 0;
    g.layout_h = 0;
    g.painted_revision = 0;
  }
}

bool enabled() { return g_enabled.load(std::memory_order_relaxed); }

bool expanded() { return g.expanded; }

void set_debug_expanded(bool value) {
  g.debug_expanded = value;
  if (value) {
    g_enabled.store(true, std::memory_order_relaxed);
    ensure_window();
    if (g.hwnd) show(true);
  }
}

void tick() {
  const bool want = g_enabled.load(std::memory_order_relaxed) || g.debug_expanded;
  if (!want) {
    if (g.visible || g.hwnd) hide();
    return;
  }

  // 采集没在跑时**不显示**：悬浮条的全部内容都来自采样快照，
  // 采样关闭时它只会是一条写着「未采集」的空条，留着占位没有意义。
  const bool sampling = metrics_host::running() || metrics_host::cloud_wanted();
  if (!sampling) {
    hide();
    return;
  }

  ensure_window();
  if (!g.hwnd) return;

  if (!g.visible) {
    // 常态显示折叠把手（由 set_debug_expanded 打开调试时直接展开）
    show(g.debug_expanded);
    g.painted_revision = metrics_host::revision();
    return;
  }

  // 数据没变就不重绘：采样一秒一拍，界面不必跟着每拍重画
  //（本窗口是常驻顶层窗口，无谓重绘会持续占一点 GPU，还会让数值闪）。
  const uint64_t revision = metrics_host::revision();
  if (revision != g.painted_revision) {
    g.painted_revision = revision;
    // ⚠️ 必须重新布局，不能只 InvalidateRect：窗口尺寸是按**行数**算出来的
    //（面板高度 = 表头 + 行数 × 行高），而首次显示时采样往往还没有数据（0 行）。
    // 只重绘不 SetWindowPos 的后果是数据到达后多出来的行被画在窗口之外直接裁掉 ——
    // 现象是「悬浮条永远只显示第一行」，而数据其实有 6 条。实测踩过：窗口停在 104px
    //（= 1 行 + 把手），6 条数据只看得见一条。
    apply_layout(g.hwnd);
    InvalidateRect(g.hwnd, nullptr, FALSE);
  }
}

void teardown() {
  set_enabled(false);
  g.debug_expanded = false;
}

}  // namespace overlay_taskbar
}  // namespace gui
