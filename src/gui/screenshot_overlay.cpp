// 截图覆盖层实现。
//
// 文件较长但结构固定，按顺序读即可：
//   1. 全局状态与几何辅助
//   2. 工具栏布局（纯几何，绘制与命中同源）
//   3. 绘制（glyph / 工具栏 / 放大镜 / 主 render）
//   4. 输入处理（鼠标 / 键盘 / 文字输入）
//   5. 输出（复制 / 保存 / 贴图 / 关闭）
//   6. 窗口过程与生命周期
#include "gui/screenshot_overlay.h"

#include <objbase.h>
#include <windows.h>
#include <windowsx.h>  // GET_X_LPARAM / GET_Y_LPARAM

#include "gdiplus_compat.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "gui/annot_math.h"
#include "gui/pin_window.h"
#include "gui/screenshot_math.h"
#include "gui/theme.h"
#include "gui/ui_ids.h"
#include "gui/widgets.h"
#include "screenshot/annot.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"
#include "screenshot/snap.h"

namespace gui::screenshot_overlay {
namespace {

namespace sm = gui::screenshot_math;
namespace am = gui::annot_math;

const wchar_t* kClass = L"hibernate_ctl_screenshot_overlay";
// 元素识别工作线程回报（避开 ui_ids.h 已占用的 WM_APP+5..12）。
constexpr UINT kMsgSnapReady = WM_APP + 13;
constexpr UINT_PTR kIdleTimer = 0x5C01;
constexpr UINT kIdleTimerMs = 400;

// 手柄边长与抓取容差（逻辑像素，按 DPI 缩放后使用）。
constexpr int kHandleSize = 8;
constexpr int kGrabTolerance = 4;
constexpr int kMinSelection = 4;
constexpr int kMagnifierCols = 25;
constexpr int kMagnifierRows = 19;

struct State {
  HWND hwnd = nullptr;
  screenshot::Snapshot snap;
  Options opt;
  bool active = false;
  bool editing = false;  // 已选定选区，进入标注阶段

  // 选区
  RECT sel{};
  bool dragging_sel = false;
  sm::PointI drag_start{};
  sm::Handle drag_handle = sm::Handle::None;
  RECT handle_base{};
  sm::PointI handle_origin{};
  // 指针工具下拖选区本体（平移整个截图范围）。与「拖手柄改尺寸」是两条独立的手势，
  // 共用 drag_handle 会让「在选区内按下」被误判成 resize。
  bool moving_sel = false;
  RECT move_base{};
  sm::PointI move_origin{};

  // 标注
  am::Doc doc;
  int tool = -1;  // -1 = 指针（选中 / 移动）
  uint32_t color = 0xFFFF3B30;
  int thickness = 3;
  bool drawing = false;
  am::Shape draft;
  int dragging_shape = -1;
  sm::PointI shape_origin{};
  am::Shape shape_base;

  // 文字输入（原生 EDIT 子窗口，Enter 提交 / Esc 取消 / 失焦提交）
  //
  // 为什么用原生 EDIT 而不是自己处理 WM_CHAR：中文必须走 IME，而 IME 的候选窗定位依赖
  // 真实的光标/组合窗口配合，自绘输入法编辑器是另一个量级的工作。
  // 但**外观必须自己控**：原生 EDIT 默认是系统白底黑字，直接贴在暗幕上就是一个刺眼的白框，
  // 且深色主题下白色文字会与白色背景一起消失（用户实测「输入的文字看不见」）。
  // 颜色在 overlay_proc 的 WM_CTLCOLOREDIT 里按调色板下发（见下方），不要用 ES_* 样式去凑。
  HWND edit = nullptr;
  // 提交时文字要落到的位置（虚屏坐标）。**没有它就会跑到屏幕左上角** —— commit_text 里
  // 新形状的 rect 是默认构造（0,0），只补 w/h 就会出现「文字全叠在原点」。
  sm::PointI text_anchor{};
  int text_shape = -1;
  WNDPROC edit_old_proc = nullptr;
  // 编辑框配色：背景取「点击处那一像素」的颜色、文字取它的对比色，
  // 于是输入时看不到刺眼的白底，文字也永远与背景有对比（深浅截图上都看得见）。
  HBRUSH text_bg_brush = nullptr;
  COLORREF text_fg = RGB(255, 255, 255);
  COLORREF text_bg = RGB(0, 0, 0);

  // 悬停（工具栏项命令号）
  Cmd hover = CMD_NONE;

  // 元素识别
  std::vector<screenshot::snap::Candidate> chain;
  int chain_index = 0;
  screenshot::snap::Daemon daemon;
  int64_t last_chain_ms = 0;

  // 光标与放大镜
  POINT cursor{};
  bool cursor_inside = false;

  // 后备缓冲
  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  int mem_w = 0;
  int mem_h = 0;

  // 覆盖层内的短提示（「已复制」这类，不打断交互）
  std::string toast;
  int64_t toast_until = 0;
  bool toast_error = false;

  // 绘制节流：鼠标移动会疯狂触发 WM_PAINT，4K 全屏重绘 60fps 没有意义。
  int64_t last_paint_ms = 0;

  Diagnostics diag;
  FinishCallback cb = nullptr;
  void* cb_ctx = nullptr;
};

State g;

// 工具栏的调色板与线宽档位。**必须只有这一份**：绘制（draw_toolbar）、点击（apply_toolbar_command）
// 与新增的键盘快捷键（数字键选色、[ ] 调线宽）三处都要用，各写一份迟早对不上 ——
// 那种「键盘选的色与色块高亮不一致」的错误极难被发现。
constexpr uint32_t kOverlayColors[kOverlaySlotColorCount] = {
    0xFFFF3B30, 0xFFFF9500, 0xFFFFCC00, 0xFF34C759, 0xFF32ADE6,
    0xFF007AFF, 0xFFAF52DE, 0xFFFFFFFF, 0xFF1C1C1E};
constexpr int kOverlaySizes[kOverlaySlotThicknessCount] = {1, 2, 3, 5, 8};

// ───────────────────────── 基础 ─────────────────────────

int64_t now_ms() { return static_cast<int64_t>(::GetTickCount64()); }

sm::PointI to_pi(POINT p) { return sm::PointI{p.x, p.y}; }
sm::RectI to_ri(const RECT& r) {
  return sm::RectI{r.left, r.top, static_cast<int>(r.right - r.left),
                   static_cast<int>(r.bottom - r.top)};
}
RECT to_rect(const sm::RectI& r) { return RECT{r.x, r.y, r.right(), r.bottom()}; }

float dpi_scale() {
  // 覆盖层铺满虚屏，可能横跨不同缩放的屏；这里用「光标所在屏」的缩放，
  // 保证工具栏与手柄在当前操作的屏上手感正确（跨屏拖框时会有轻微变化，可接受）。
  const HMONITOR mon = ::MonitorFromPoint(g.cursor, MONITOR_DEFAULTTONEAREST);
  if (mon != nullptr) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(mon, &mi)) {
      for (const screenshot::MonitorTile& tile : g.snap.tiles) {
        if (tile.rc.left == mi.rcMonitor.left && tile.rc.top == mi.rcMonitor.top) {
          return tile.scale > 0.0f ? tile.scale : 1.0f;
        }
      }
    }
  }
  return 1.0f;
}

int scaled(int value) { return static_cast<int>(std::lround(value * dpi_scale())); }

// 浮点版：圆角半径 / 线宽这类参数是 float，直接传 scaled() 会触发 C4244
// （/W4 下本工程不允许新告警 —— 告警一多，真正的隐患就没人看了）。
float scaled_f(int value) { return static_cast<float>(scaled(value)); }

const Palette& pal() {
  if (g.opt.theme == 1) return Palette::light();
  if (g.opt.theme == 2) return Palette::dark();
  return current_palette();
}

RECT screen_rect() { return RECT{g.snap.vx, g.snap.vy, g.snap.vx + g.snap.vw, g.snap.vy + g.snap.vh}; }

RECT current_selection() {
  if (g.dragging_sel) {
    const sm::RectI r = sm::normalize(g.drag_start, sm::PointI{g.cursor.x, g.cursor.y});
    return RECT{r.x, r.y, r.right(), r.bottom()};
  }
  return g.sel;
}

bool sel_valid(const RECT& r) { return r.right > r.left && r.bottom > r.top; }

screenshot::RenderContext render_context() {
  screenshot::RenderContext rc;
  rc.desktop = g.snap.bits;
  rc.desktop_pitch = g.snap.pitch;
  rc.vx = g.snap.vx;
  rc.vy = g.snap.vy;
  rc.vw = g.snap.vw;
  rc.vh = g.snap.vh;
  rc.dpi = 96;
  return rc;
}

void invalidate() {
  if (g.hwnd != nullptr) ::InvalidateRect(g.hwnd, nullptr, FALSE);
}

void show_toast(const std::string& text, bool error_like) {
  g.toast = text;
  g.toast_error = error_like;
  g.toast_until = now_ms() + 1800;
  if (g.hwnd != nullptr) ::SetTimer(g.hwnd, kIdleTimer, kIdleTimerMs, nullptr);
  invalidate();
}

void select_candidate(int index) {
  if (g.chain.empty()) return;
  const int n = static_cast<int>(g.chain.size());
  g.chain_index = ((index % n) + n) % n;
  g.sel = g.chain[static_cast<std::size_t>(g.chain_index)].rc;
  g.editing = false;
  invalidate();
}

// ───────────────────────── 工具栏布局 ─────────────────────────

struct ToolItem {
  RectF rect;
  Cmd cmd = CMD_NONE;
};

struct ToolbarLayout {
  RECT bar{};
  std::vector<ToolItem> items;
  bool valid = false;
};

// 纯几何：绘制与命中都用它，因此「画在哪就能点哪」不需要第二份坐标。
ToolbarLayout layout_toolbar() {
  ToolbarLayout out;
  const RECT sel = g.sel;
  if (!sel_valid(sel)) return out;

  int btn = scaled(30);
  int gap = scaled(2);
  int pad = scaled(8);
  int sep = scaled(9);
  int color_w = scaled(20);
  int thick_w = scaled(24);

  // 宽度**必须与下面的 add() 逐段同构**。第一版这里按「sep + N 个格宽」手算，
  // 漏掉了每一格后面的 gap（颜色 9 格 + 线宽 5 格共 14 个 gap，减去三段 sep 里的 3 个），
  // 结果卡片比内容窄约 22px —— 最后一个「关闭」按钮有一半露在卡片外面（用户截图里可见）。
  auto measure = [&](int btn_size) {
    int x = pad;
    x += 12 * (btn_size + gap);  // 指针 + 11 个工具
    x += (sep - gap) + kOverlaySlotColorCount * (color_w + gap);
    x += (sep - gap) + kOverlaySlotThicknessCount * (thick_w + gap);
    x += (sep - gap) + 6 * (btn_size + gap);  // 撤销 / 重做 / 复制 / 保存 / 贴图 / 关闭
    // add() 在最后一格后面也推进了一个 gap，那个 gap 不属于内容宽度。
    return x + pad - gap;
  };

  int bar_w = measure(btn);
  const RECT screen = screen_rect();
  if (bar_w > screen.right - screen.left - scaled(16)) {
    // 窄屏（或虚屏被竖屏切成窄条）时挤一挤：按钮 24、色块 16、线宽 20。
    btn = scaled(24);
    gap = scaled(1);
    color_w = scaled(16);
    thick_w = scaled(20);
    bar_w = measure(btn);
  }
  const int bar_h = btn + pad * 2;
  const sm::SizeI size{bar_w, bar_h};
  const sm::RectI screen_i{screen.left, screen.top, screen.right - screen.left,
                           screen.bottom - screen.top};
  const sm::RectI anchored = sm::anchor_toolbar(
      sm::RectI{sel.left, sel.top, sel.right - sel.left, sel.bottom - sel.top}, size, screen_i,
      scaled(8));
  out.bar = RECT{anchored.x, anchored.y, anchored.right(), anchored.bottom()};

  int x = anchored.x + pad;
  const int y = anchored.y + pad;
  auto add = [&](Cmd cmd, int w) {
    ToolItem item;
    item.rect = RectF(static_cast<float>(x), static_cast<float>(y), static_cast<float>(w),
                      static_cast<float>(btn));
    item.cmd = cmd;
    out.items.push_back(item);
    x += w + gap;
  };

  add(overlay_cmd(kOverlaySlotPointer), btn);
  for (int i = 0; i < am::kToolCount; ++i) add(overlay_cmd(kOverlaySlotToolFirst + i), btn);
  x += sep - gap;
  for (int i = 0; i < kOverlaySlotColorCount; ++i) add(overlay_cmd(kOverlaySlotColorFirst + i), color_w);
  x += sep - gap;
  for (int i = 0; i < kOverlaySlotThicknessCount; ++i) {
    add(overlay_cmd(kOverlaySlotThicknessFirst + i), thick_w);
  }
  x += sep - gap;
  add(overlay_cmd(kOverlaySlotUndo), btn);
  add(overlay_cmd(kOverlaySlotRedo), btn);
  // 3.23.2：复制与关闭互换位置 —— **复制（确认类主操作）落在最右端**，
  // 关闭退到它左边一格。理由：工具条右端是鼠标最常扫过的位置（也是 sniplite 的
  // B_...CLOSE, B_OK 同一取舍），把「复制」放这里、让「关闭」离开边缘，可以明显减少
  // 「想复制却点到 X」的误触。
  add(overlay_cmd(kOverlaySlotClose), btn);
  add(overlay_cmd(kOverlaySlotSave), btn);
  add(overlay_cmd(kOverlaySlotPin), btn);
  add(overlay_cmd(kOverlaySlotCopy), btn);

  out.valid = true;
  return out;
}

Cmd hit_toolbar(const POINT& pt) {
  const ToolbarLayout layout = layout_toolbar();
  for (const ToolItem& item : layout.items) {
    if (item.rect.contains(static_cast<float>(pt.x), static_cast<float>(pt.y))) return item.cmd;
  }
  return CMD_NONE;
}

// ───────────────────────── 绘制原语 ─────────────────────────

Gdiplus::Color gd(uint32_t argb) {
  return Gdiplus::Color(static_cast<BYTE>((argb >> 24) & 0xFF), static_cast<BYTE>((argb >> 16) & 0xFF),
                        static_cast<BYTE>((argb >> 8) & 0xFF), static_cast<BYTE>(argb & 0xFF));
}

Gdiplus::Color gd(const Color& c, BYTE alpha = 255) {
  return Gdiplus::Color(alpha, c.r, c.g, c.b);
}

Gdiplus::Rect gr(const RectF& r) {
  return Gdiplus::Rect(static_cast<INT>(r.x), static_cast<INT>(r.y), static_cast<INT>(r.w),
                       static_cast<INT>(r.h));
}

void fill(Gdiplus::Graphics& gfx, const RECT& r, const Gdiplus::Color& c) {
  Gdiplus::SolidBrush brush(c);
  gfx.FillRectangle(&brush, Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
}

// 手绘工具图标：在 20×20 的格子里画几何。
//
// 为什么不用 icons 库：那套 path 常量受限于本工程的迷你 path 解析器（只支持
// M/L/H/V/A/Z），而截图工具栏有 17 个图标（指针 + 11 工具 + 撤销/重做/复制/保存/贴图/
// 关闭）。逐个手写路径既啰嗦又摆不准，这里直接用 GDI+ 画几何 —— 但**必须画准**：
// 第一版把画笔/荧光笔画成了两条折线（看上去就是两个「N」）、撤销/重做画成了两个小钩，
// 24px 下完全认不出是什么工具（用户第一次试用就报「图标是乱的」）。
//
// 视觉语言与左栏图标一致：描边 1.5、圆头圆角、实心只用在「尖端/色块」这类必须强调的地方。
// 所有几何都按格子的内切正方形定位（s = 半边长），窄屏按钮从 30 缩到 24 时整体等比缩小。
void draw_glyph(Gdiplus::Graphics& gfx, int slot, const RectF& r, const Color& color) {
  Gdiplus::Pen pen(gd(color), 1.5f);
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  Gdiplus::SolidBrush brush(gd(color));
  const float cx = r.x + r.w / 2;
  const float cy = r.y + r.h / 2;
  const float s = std::min(r.w, r.h) * 0.30f;

  // 撤销 / 重做共用：一段 3/4 圆弧 + 端点切向箭头。
  // 圆弧用 AddArc（角度制，0° 指向右、顺时针为正）；箭头按**切向**摆放，
  // 这样「从哪来 / 往哪去」一眼能看出来，而不是两个方向都像的小钩子。
  auto draw_arc_arrow = [&](bool redo) {
    const float rx = s;
    const float ry = s * 0.78f;
    const float start = redo ? 200.0f : 160.0f;
    const float sweep = redo ? 140.0f : -140.0f;
    Gdiplus::GraphicsPath path;
    path.AddArc(cx - rx, cy - ry, rx * 2, ry * 2, start, sweep);
    gfx.DrawPath(&pen, &path);

    const float rad = (start + sweep) * 3.14159265f / 180.0f;
    const float ex = cx + rx * std::cos(rad);
    const float ey = cy + ry * std::sin(rad);
    // 切向（对参数角求导再按 sweep 正负取方向）
    const float tx = -std::sin(rad) * (sweep > 0 ? 1.0f : -1.0f);
    const float ty = std::cos(rad) * (sweep > 0 ? 1.0f : -1.0f);
    const float len = std::max(std::sqrt(tx * tx + ty * ty), 0.001f);
    const float ux = tx / len;
    const float uy = ty / len;
    const float head = s * 0.55f;
    const float wing = s * 0.42f;
    Gdiplus::PointF tri[3] = {
        {ex + ux * head, ey + uy * head},
        {ex - uy * wing, ey + ux * wing},
        {ex + uy * wing, ey - ux * wing},
    };
    gfx.FillPolygon(&brush, tri, 3);
  };

  switch (slot) {
    case kOverlaySlotPointer: {
      // 指针：标准鼠标光标的剪影（尖角在左上，右侧一条斜边，尾部两笔）。
      // 第一版只有 5 个点、尾部没闭合，画出来像个「带缺口的三角形」，用户直接报「绘制有问题」。
      Gdiplus::PointF pts[7] = {
          {cx - s * 0.95f, cy - s * 0.95f},  // 尖角
          {cx - s * 0.95f, cy + s * 0.75f},  // 左边缘到底
          {cx - s * 0.35f, cy + s * 0.2f},   // 内凹
          {cx - s * 0.1f, cy + s * 0.95f},   // 尾部左
          {cx + s * 0.35f, cy + s * 0.72f},  // 尾部右
          {cx + s * 0.05f, cy + s * 0.05f},  // 回到斜边
          {cx + s * 0.5f, cy - s * 0.3f},    // 右边缘
      };
      gfx.FillPolygon(&brush, pts, 7);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Rect):
      draw_rounded_stroke(&gfx, RectF(cx - s, cy - s, s * 2, s * 2), color, 2.0f);
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Ellipse):
      gfx.DrawEllipse(&pen, Gdiplus::RectF(cx - s, cy - s, s * 2, s * 2));
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Line):
      gfx.DrawLine(&pen, cx - s * 0.9f, cy + s * 0.9f, cx + s * 0.9f, cy - s * 0.9f);
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Arrow): {
      // 箭杆留短一点，把空间让给箭头 —— 杆子满格时箭头只剩一小坨，看不出方向。
      const Gdiplus::PointF tail(cx - s * 0.9f, cy + s * 0.9f);
      const Gdiplus::PointF tip(cx + s * 0.85f, cy - s * 0.85f);
      gfx.DrawLine(&pen, tail.X, tail.Y, cx + s * 0.35f, cy - s * 0.35f);
      // 45° 方向的箭头：底边垂直于杆，等腰三角形。
      const float k = s * 0.62f;   // 箭头高度
      const float w = s * 0.42f;   // 半底宽
      Gdiplus::PointF tri[3] = {
          {tip.X, tip.Y},
          {tip.X - k * 0.7071f - w * 0.7071f, tip.Y + k * 0.7071f - w * 0.7071f},
          {tip.X - k * 0.7071f + w * 0.7071f, tip.Y + k * 0.7071f + w * 0.7071f},
      };
      gfx.FillPolygon(&brush, tri, 3);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Pen): {
      // 画笔：一条 S 形曲线 + 左下笔尖。第一版这里是「四段折线」（=N 字形），认不出是笔。
      Gdiplus::GraphicsPath path;
      path.AddBezier(cx - s * 0.95f, cy + s * 0.55f, cx - s * 0.25f, cy + s * 0.75f,
                     cx + s * 0.2f, cy - s * 0.75f, cx + s * 0.95f, cy - s * 0.5f);
      gfx.DrawPath(&pen, &path);
      Gdiplus::PointF nib[3] = {{cx - s * 0.98f, cy + s * 0.95f},
                                {cx - s * 0.92f, cy + s * 0.45f},
                                {cx - s * 0.48f, cy + s * 0.92f}};
      gfx.FillPolygon(&brush, nib, 3);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Marker): {
      // 荧光笔：一根 -35° 的粗圆头笔触（比折线更像「划重点」）。
      const Gdiplus::GraphicsState st = gfx.Save();
      gfx.TranslateTransform(cx, cy);
      gfx.RotateTransform(-35.0f);
      Gdiplus::Pen thick(gd(color), std::max(s * 0.85f, 3.0f));
      thick.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
      gfx.DrawLine(&thick, -s * 0.85f, 0.0f, s * 0.85f, 0.0f);
      gfx.Restore(st);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Mosaic): {
      // 马赛克：3×3 交错色块（2 格只画得出「田」字，像色块而不像马赛克）。
      const float cell = s * 0.6f;
      const float gap = s * 0.08f;
      for (int iy = 0; iy < 3; ++iy) {
        for (int ix = 0; ix < 3; ++ix) {
          if (((ix + iy) & 1) != 0) continue;
          gfx.FillRectangle(&brush, cx - cell * 1.5f + ix * cell + gap,
                            cy - cell * 1.5f + iy * cell + gap, cell - gap * 2, cell - gap * 2);
        }
      }
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Text): {
      // 文字图标用「字形高度」而不是文本框高度对齐：字体 2 的 "T" 只占一个字高，
      // 第一版按 s*2.1 的高度垂直居中，实际渲染出来比旁边图标小一号（用户指出）。
      const char* kT = "T";
      const float h = s * 2.4f;  // 与其它图标的 2s 视觉高度对齐（字形本身留有行距）
      const float tw = measure_text(kT, 2);
      draw_text(&gfx, kT, cx - tw / 2, cy - h / 2, 2, color, true, h);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Number):
      gfx.DrawEllipse(&pen, Gdiplus::RectF(cx - s * 0.95f, cy - s * 0.95f, s * 1.9f, s * 1.9f));
      draw_text(&gfx, "1", cx - measure_text("1", 5) / 2, cy - s * 0.62f, 5, color, true, s * 1.24f);
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Spot):
      // 聚光灯：外圈 + 中心实心点（表示「只亮中间」）。
      gfx.DrawEllipse(&pen, Gdiplus::RectF(cx - s, cy - s, s * 2, s * 2));
      gfx.FillEllipse(&brush, Gdiplus::RectF(cx - s * 0.42f, cy - s * 0.42f, s * 0.84f, s * 0.84f));
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Lens):
      // 放大标注：放大镜（圆 + 手柄 + 镜内一个小十字，与「取色放大镜」区分开）。
      gfx.DrawEllipse(&pen, Gdiplus::RectF(cx - s * 0.95f, cy - s * 0.95f, s * 1.6f, s * 1.6f));
      gfx.DrawLine(&pen, cx + s * 0.42f, cy + s * 0.42f, cx + s * 0.95f, cy + s * 0.95f);
      gfx.DrawLine(&pen, cx - s * 0.55f, cy - s * 0.15f, cx + s * 0.25f, cy - s * 0.15f);
      gfx.DrawLine(&pen, cx - s * 0.15f, cy - s * 0.55f, cx - s * 0.15f, cy + s * 0.25f);
      break;
    case kOverlaySlotUndo:
      draw_arc_arrow(false);
      break;
    case kOverlaySlotRedo:
      draw_arc_arrow(true);
      break;
    case kOverlaySlotCopy:
      // 复制：两张错位的圆角卡片（与主窗口「复制」按钮同一处理）。
      draw_rounded_stroke(&gfx, RectF(cx - s * 0.95f, cy - s * 0.35f, s * 1.25f, s * 1.25f), color,
                          1.5f);
      draw_rounded_stroke(&gfx, RectF(cx - s * 0.3f, cy - s * 0.95f, s * 1.25f, s * 1.25f), color,
                          1.5f);
      break;
    case kOverlaySlotSave:
      // 保存：软盘（外框 + 顶部滑盖实心 + 底部标签框）。
      draw_rounded_stroke(&gfx, RectF(cx - s, cy - s, s * 2, s * 2), color, 1.5f);
      gfx.FillRectangle(&brush, cx - s * 0.45f, cy - s, s * 0.9f, s * 0.5f);
      gfx.DrawRectangle(&pen, Gdiplus::RectF(cx - s * 0.55f, cy + s * 0.1f, s * 1.1f, s * 0.9f));
      break;
    case kOverlaySlotPin: {
      // 贴图：图钉（圆头 + 收颈 + 尖针）。
      // 走到这一版是第三稿：①「斜线 + 圆环」像杂符；②「横杠 + 竖杠」像字母 Ŧ（用户截图里
      // 就是它）—— 都要靠「头大、颈收、针尖」这个轮廓才认得出是图钉。
      gfx.FillEllipse(&brush, Gdiplus::RectF(cx - s * 0.62f, cy - s * 0.95f, s * 1.24f, s * 0.95f));
      gfx.DrawLine(&pen, cx - s * 0.28f, cy - s * 0.12f, cx - s * 0.16f, cy + s * 0.28f);
      gfx.DrawLine(&pen, cx + s * 0.28f, cy - s * 0.12f, cx + s * 0.16f, cy + s * 0.28f);
      gfx.DrawLine(&pen, cx - s * 0.16f, cy + s * 0.28f, cx, cy + s * 0.95f);
      gfx.DrawLine(&pen, cx + s * 0.16f, cy + s * 0.28f, cx, cy + s * 0.95f);
      break;
    }
    case kOverlaySlotClose:
      gfx.DrawLine(&pen, cx - s * 0.85f, cy - s * 0.85f, cx + s * 0.85f, cy + s * 0.85f);
      gfx.DrawLine(&pen, cx + s * 0.85f, cy - s * 0.85f, cx - s * 0.85f, cy + s * 0.85f);
      break;
    default:
      break;
  }
}

// ───────────────────────── 主绘制 ─────────────────────────

void draw_dim(Gdiplus::Graphics& gfx, const RECT& keep) {
  const RECT v = screen_rect();
  const Gdiplus::Color dim(112, 0, 0, 0);
  if (!sel_valid(keep)) {
    fill(gfx, v, dim);
    return;
  }
  fill(gfx, RECT{v.left, v.top, v.right, keep.top}, dim);
  fill(gfx, RECT{v.left, keep.bottom, v.right, v.bottom}, dim);
  fill(gfx, RECT{v.left, keep.top, keep.left, keep.bottom}, dim);
  fill(gfx, RECT{keep.right, keep.top, v.right, keep.bottom}, dim);
}

void draw_desktop_region(Gdiplus::Graphics& gfx, const RECT& region) {
  if (g.snap.empty()) return;
  const int w = region.right - region.left;
  const int h = region.bottom - region.top;
  if (w <= 0 || h <= 0) return;
  Gdiplus::Bitmap desk(g.snap.vw, g.snap.vh, g.snap.pitch, PixelFormat32bppRGB,
                       const_cast<BYTE*>(g.snap.bits));
  if (desk.GetLastStatus() != Gdiplus::Ok) return;
  gfx.DrawImage(&desk, Gdiplus::Rect(region.left, region.top, w, h), region.left - g.snap.vx,
                region.top - g.snap.vy, w, h, Gdiplus::UnitPixel);
}

void draw_selection_frame(Gdiplus::Graphics& gfx, const RECT& sel) {
  const Palette& p = pal();
  Gdiplus::Pen pen(gd(p.accent), 1.0f);
  gfx.DrawRectangle(&pen, Gdiplus::Rect(sel.left, sel.top, static_cast<INT>(sel.right - sel.left) - 1, static_cast<INT>(sel.bottom - sel.top) - 1));

  if (!g.editing) return;
  const int size = scaled(kHandleSize);
  const sm::RectI sel_i{sel.left, sel.top, sel.right - sel.left, sel.bottom - sel.top};
  const auto rects = sm::handle_rects(sel_i, size);
  Gdiplus::SolidBrush brush(gd(p.accent));
  Gdiplus::Pen border(gd(p.bg_mica), 1.0f);
  for (const sm::RectI& hr : rects) {
    gfx.FillRectangle(&brush, hr.x, hr.y, hr.w, hr.h);
    gfx.DrawRectangle(&border, Gdiplus::Rect(hr.x, hr.y, hr.w - 1, hr.h - 1));
  }
}

void draw_selection_label(Gdiplus::Graphics& gfx, const RECT& sel) {
  const Palette& p = pal();
  const std::string text = sm::selection_label(
      sm::RectI{sel.left, sel.top, sel.right - sel.left, sel.bottom - sel.top});
  const int font = 5;
  const float tw = measure_text(text, font);
  const int pad = scaled(6);
  const float w = tw + pad * 2;
  const float h = static_cast<float>(scaled(22));
  float x = static_cast<float>(sel.right) - w;
  float y = static_cast<float>(sel.top) - h - scaled(4);
  if (y < static_cast<float>(g.snap.vy)) y = static_cast<float>(sel.bottom) + scaled(4);
  // 选区贴右边缘时标签会跑出屏幕：夹回来，宁可压住一点点内容也不要看不见。
  x = std::clamp(x, static_cast<float>(g.snap.vx) + 2,
                 static_cast<float>(g.snap.vx + g.snap.vw) - w - 2);
  const RectF box(x, y, w, h);
  fill_rounded_safe(&gfx, box, p.layer, scaled_f(6));
  draw_rounded_stroke(&gfx, box, p.stroke_card, scaled_f(6));
  draw_text(&gfx, text, x + pad, y, font, p.text_primary, true, h);
}

void draw_toolbar(Gdiplus::Graphics& gfx) {
  const ToolbarLayout layout = layout_toolbar();
  if (!layout.valid) return;
  const Palette& p = pal();
  const RectF bar(static_cast<float>(layout.bar.left), static_cast<float>(layout.bar.top),
                  static_cast<float>(layout.bar.right - layout.bar.left),
                  static_cast<float>(layout.bar.bottom - layout.bar.top));
  // 卡片 + 描边（与主窗口的 draw_card 同一套视觉，但这里不透明：工具栏浮在截图内容上，
  // 半透明会让下方的彩色内容影响图标可读性）。
  fill_rounded_safe(&gfx, bar, p.layer, scaled_f(10));
  draw_rounded_stroke(&gfx, bar, p.stroke_card, scaled_f(10));

  for (const ToolItem& item : layout.items) {
    const int slot = overlay_slot_of(static_cast<int>(item.cmd));
    const bool hovered = g.hover == item.cmd;
    const bool active = (slot == kOverlaySlotPointer && g.tool < 0) ||
                        (slot >= kOverlaySlotToolFirst && slot < kOverlaySlotToolFirst + am::kToolCount &&
                         g.tool == slot - kOverlaySlotToolFirst);
    if (active) {
      fill_rounded_safe(&gfx, item.rect, p.accent_subtle, scaled_f(5));
      draw_rounded_stroke(&gfx, item.rect, p.accent, scaled_f(5));
    } else if (hovered) {
      fill_rounded_safe(&gfx, item.rect, p.control_hover, scaled_f(5));
    }

    if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
      const int index = slot - kOverlaySlotColorFirst;
      const uint32_t c = kOverlayColors[index];
      const RectF dot(item.rect.x + scaled(3), item.rect.y + scaled(7),
                      item.rect.w - scaled(6), item.rect.h - scaled(14));
      Gdiplus::SolidBrush brush(gd(c));
      gfx.FillRectangle(&brush, gr(dot));
      const bool selected = ((g.color >> 16) & 0xFF) == ((c >> 16) & 0xFF) &&
                            ((g.color >> 8) & 0xFF) == ((c >> 8) & 0xFF) &&
                            (g.color & 0xFF) == (c & 0xFF);
      draw_rounded_stroke(&gfx, dot, selected ? p.accent : p.stroke_strong, 3.0f);
      continue;
    }

    if (slot >= kOverlaySlotThicknessFirst &&
        slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
      const int px = kOverlaySizes[slot - kOverlaySlotThicknessFirst];
      Gdiplus::SolidBrush brush(gd(p.text_primary));
      const float dot = std::min<float>(static_cast<float>(scaled(px + 2)), item.rect.h - 8.0f);
      gfx.FillEllipse(&brush, item.rect.x + (item.rect.w - dot) / 2,
                      item.rect.y + (item.rect.h - dot) / 2, dot, dot);
      continue;
    }

    const Color fg = active ? p.accent : p.text_primary;
    draw_glyph(gfx, slot, item.rect, fg);
  }
}

// 工具栏项的快捷键文案（与 on_key_down 里的那张表**必须逐字对应**）。
std::string shortcut_of_slot(int slot) {
  if (slot == kOverlaySlotPointer) return "V";
  if (slot >= kOverlaySlotToolFirst && slot < kOverlaySlotToolFirst + am::kToolCount) {
    // Ctrl+1..9（与 sniplite 一致）；第 10 / 11 个工具没有数字键，返回空串让提示只显示名称。
    const int index = slot - kOverlaySlotToolFirst;
    if (index >= 9) return std::string();
    return "Ctrl+" + std::to_string(index + 1);
  }
  if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
    return "Shift+" + std::to_string(slot - kOverlaySlotColorFirst + 1);
  }
  if (slot >= kOverlaySlotThicknessFirst &&
      slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
    return "[ ]";
  }
  switch (slot) {
    case kOverlaySlotUndo:
      return "Ctrl+Z";
    case kOverlaySlotRedo:
      return "Ctrl+Y";
    case kOverlaySlotCopy:
      return "Ctrl+C";
    case kOverlaySlotSave:
      return "Ctrl+S";
    case kOverlaySlotPin:
      return "Ctrl+T";
    case kOverlaySlotClose:
      return "Esc";
    default:
      return std::string();
  }
}

std::string name_of_slot(int slot) {
  if (slot == kOverlaySlotPointer) return "移动选区 / 选中标注";
  if (slot >= kOverlaySlotToolFirst && slot < kOverlaySlotToolFirst + am::kToolCount) {
    return am::tool_label(static_cast<am::Tool>(slot - kOverlaySlotToolFirst));
  }
  if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
    return "标注颜色";
  }
  if (slot >= kOverlaySlotThicknessFirst &&
      slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
    return "线宽";
  }
  switch (slot) {
    case kOverlaySlotUndo:
      return "撤销";
    case kOverlaySlotRedo:
      return "重做";
    case kOverlaySlotCopy:
      return "复制到剪贴板";
    case kOverlaySlotSave:
      return "另存为文件";
    case kOverlaySlotPin:
      return "贴到屏幕上";
    case kOverlaySlotClose:
      return "关闭截图";
    default:
      return std::string();
  }
}

// 悬停工具栏按钮时在它上方显示「名称 · 快捷键」。
//
// 为什么要它：快捷键是**固定表**（见 on_key_down），没有它的话用户根本不知道有哪些键 ——
// 工具栏上只有图标，快捷键等于藏起来了。提示条与按钮同宽居中，贴着工具条上沿 4px。
void draw_toolbar_tip(Gdiplus::Graphics& gfx) {
  if (!g.editing || g.hover == CMD_NONE) return;
  const ToolbarLayout layout = layout_toolbar();
  if (!layout.valid) return;
  const RectF* target = nullptr;
  for (const ToolItem& item : layout.items) {
    if (item.cmd == g.hover) {
      target = &item.rect;
      break;
    }
  }
  if (target == nullptr) return;

  const int slot = overlay_slot_of(static_cast<int>(g.hover));
  const std::string name = name_of_slot(slot);
  if (name.empty()) return;
  const std::string key = shortcut_of_slot(slot);
  const std::string text = key.empty() ? name : (name + "  " + key);

  const Palette& p = pal();
  const int font = 5;
  const float tw = measure_text(text, font);
  const float w = tw + scaled_f(16);
  const float h = static_cast<float>(scaled(22));
  const RECT v = screen_rect();
  float x = target->x + target->w / 2 - w / 2;
  float y = static_cast<float>(layout.bar.top) - h - scaled_f(4);
  if (y < static_cast<float>(v.top) + 2) y = static_cast<float>(layout.bar.bottom) + scaled_f(4);
  x = std::clamp(x, static_cast<float>(v.left) + 2,
                 static_cast<float>(v.right) - w - 2);
  const RectF box(x, y, w, h);
  fill_rounded_safe(&gfx, box, p.layer, scaled_f(6));
  draw_rounded_stroke(&gfx, box, p.stroke_card, scaled_f(6));
  draw_text(&gfx, text, x + scaled_f(8), y, font, p.text_primary, true, h);
}

void draw_magnifier(Gdiplus::Graphics& gfx) {
  if (!g.cursor_inside || g.editing) return;
  // 光标落在工具栏上时不弹放大镜（那会挡住要点的按钮）。
  // 两边都是虚屏坐标（bar 来自 layout_toolbar，cursor 来自 on_mouse_move 的换算），
  // 不要再减 vx/vy —— 减了在原点非 0 的多屏布局上会判断到别的屏上去。
  const RECT bar = layout_toolbar().bar;
  if (PtInRect(&bar, POINT{g.cursor.x, g.cursor.y})) return;

  const Palette& p = pal();
  const int zoom = scaled(8);
  const int cols = kMagnifierCols;
  const int rows = kMagnifierRows;
  const int img_w = cols * zoom;
  const int img_h = rows * zoom;
  const int pad = scaled(8);
  const int color_row = scaled(26);
  const int card_w = img_w + pad * 2;
  const int card_h = img_h + pad * 2 + color_row;

  const RECT v = screen_rect();
  int x = g.cursor.x + scaled(22);
  int y = g.cursor.y + scaled(22);
  if (x + card_w > v.right) x = g.cursor.x - card_w - scaled(22);
  if (y + card_h > v.bottom) y = g.cursor.y - card_h - scaled(22);
  x = std::max(x, static_cast<int>(v.left) + 2);
  y = std::max(y, static_cast<int>(v.top) + 2);

  const RectF card(static_cast<float>(x), static_cast<float>(y), static_cast<float>(card_w),
                   static_cast<float>(card_h));
  fill_rounded_safe(&gfx, card, p.layer, scaled_f(8));
  draw_rounded_stroke(&gfx, card, p.stroke_card, scaled_f(8));

  const RECT src = [&]() {
    const sm::RectI sample = sm::magnifier_source(
        sm::PointI{g.cursor.x, g.cursor.y}, cols, rows,
        sm::RectI{v.left, v.top, v.right - v.left, v.bottom - v.top});
    return RECT{sample.x, sample.y, sample.right(), sample.bottom()};
  }();

  if (!g.snap.empty()) {
    Gdiplus::Bitmap desk(g.snap.vw, g.snap.vh, g.snap.pitch, PixelFormat32bppRGB,
                         const_cast<BYTE*>(g.snap.bits));
    if (desk.GetLastStatus() == Gdiplus::Ok) {
      gfx.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
      gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      gfx.DrawImage(&desk, Gdiplus::Rect(x + pad, y + pad, img_w, img_h), src.left - g.snap.vx,
                    src.top - g.snap.vy, cols, rows, Gdiplus::UnitPixel);
    }
  }

  // 十字准星：放大镜看的是光标周围，没有准星就分不清中心那个像素是哪一格。
  {
    Gdiplus::Pen cross(gd(p.accent, 160), 1.0f);
    const float cxp = static_cast<float>(x + pad + img_w / 2);
    const float cyp = static_cast<float>(y + pad + img_h / 2);
    gfx.DrawLine(&cross, cxp, static_cast<float>(y + pad), cxp,
                 static_cast<float>(y + pad + img_h));
    gfx.DrawLine(&cross, static_cast<float>(x + pad), cyp,
                 static_cast<float>(x + pad + img_w), cyp);
  }

  const uint32_t px = screenshot::pixel_at(g.snap, g.cursor.x, g.cursor.y);
  const std::string hex = sm::hex_label(px);
  const std::string rgb = sm::rgb_label(px);
  Gdiplus::SolidBrush swatch(gd(0xFF000000u | px));
  const float sy = static_cast<float>(y + pad + img_h + scaled(4));
  gfx.FillRectangle(&swatch, static_cast<float>(x + pad), sy, static_cast<float>(scaled(18)),
                    static_cast<float>(scaled(18)));
  draw_text(&gfx, hex, static_cast<float>(x + pad + scaled(24)), sy, 6, p.text_primary, false, 0);
  draw_text(&gfx, rgb, static_cast<float>(x + pad + scaled(24)),
            sy + static_cast<float>(scaled(12)), 5, p.text_secondary, false, 0);
}

void draw_hint(Gdiplus::Graphics& gfx) {
  const Palette& p = pal();
  std::string text;
  if (!g.editing) {
    text = "拖拽选择区域 · 滚轮切换窗口/控件 · 单击选中高亮 · 方向键微调 · Esc 取消";
  } else {
    // 3.23.1：工具栏每个按钮都有固定快捷键，悬停即可看到（见 draw_toolbar_tip）。
    text = "拖动标注可移动 · Delete 删除 · Ctrl+Z 撤销 · Enter 复制 · Esc 退出 · 悬停按钮看快捷键";
  }
  const float tw = measure_text(text, 5);
  const float w = tw + scaled(20);
  const float h = static_cast<float>(scaled(26));
  const RECT v = screen_rect();
  const float x = static_cast<float>(v.left) + (static_cast<float>(v.right - v.left) - w) / 2;
  float y = static_cast<float>(v.bottom) - h - scaled(18);
  if (g.editing && sel_valid(g.sel)) {
    // 避免压住选区（选区在屏幕下半部分时把提示挪到顶部）
    if (static_cast<float>(g.sel.bottom) > y - scaled(10)) {
      y = static_cast<float>(v.top) + scaled(18);
    }
  }
  const RectF box(x, y, w, h);
  fill_rounded_safe(&gfx, box, p.layer, h / 2);
  draw_rounded_stroke(&gfx, box, p.stroke_card, h / 2);
  draw_text(&gfx, text, x + scaled(10), y, 5, p.text_secondary, true, h);
}

void draw_toast(Gdiplus::Graphics& gfx) {
  if (g.toast.empty() || now_ms() > g.toast_until) return;
  const Palette& p = pal();
  const Color fg = g.toast_error ? p.danger : p.text_primary;
  const float tw = measure_text(g.toast, 5);
  const float w = tw + scaled(24);
  const float h = static_cast<float>(scaled(30));
  const RECT v = screen_rect();
  const float x = static_cast<float>(v.right - v.left) / 2 + static_cast<float>(v.left) - w / 2;
  const float y = static_cast<float>(v.top) + scaled(24);
  const RectF box(x, y, w, h);
  fill_rounded_safe(&gfx, box, p.layer, scaled_f(8));
  draw_rounded_stroke(&gfx, box, p.stroke_card, scaled_f(8));
  draw_text(&gfx, g.toast, x + scaled(12), y, 5, fg, true, h);
}

void render(Gdiplus::Graphics& gfx) {
  gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // 全部绘制都用**虚屏坐标**书写（选区、标注、工具条都以虚屏为准），而位图的 (0,0) 是虚屏
  // 左上角。副屏在左 / 上时虚屏原点是负数，不在这里平移一次，整幅画面就会偏出去
  // （单屏原点为 0 时看不出来，副屏一插到主屏左边立刻错位）。
  gfx.TranslateTransform(static_cast<float>(-g.snap.vx), static_cast<float>(-g.snap.vy));
  const RECT v = screen_rect();

  draw_desktop_region(gfx, v);

  const RECT sel = current_selection();
  const bool has_sel = sel_valid(sel);

  // 非编辑阶段：待选中的候选高亮比「已选中」弱一档（虚线），避免误以为已经选定。
  RECT dim_keep = sel;
  if (!g.editing && g.chain.empty()) dim_keep = RECT{0, 0, 0, 0};
  draw_dim(gfx, dim_keep);

  if (has_sel) {
    draw_desktop_region(gfx, sel);
    const screenshot::RenderContext rc = render_context();
    const std::vector<am::Shape>& shapes = g.doc.shapes();
    for (std::size_t i = 0; i < shapes.size(); ++i) {
      const bool selected = g.editing && g.doc.selected() == static_cast<int>(i);
      screenshot::draw_shape(&gfx, rc, shapes[i], selected);
    }
    if (g.drawing) screenshot::draw_shape(&gfx, rc, g.draft, false);
    draw_selection_frame(gfx, sel);
    draw_selection_label(gfx, sel);
  } else if (!g.chain.empty()) {
    const screenshot::snap::Candidate& c = g.chain[static_cast<std::size_t>(g.chain_index)];
    Gdiplus::Pen pen(gd(pal().accent), 2.0f);
    gfx.DrawRectangle(&pen, Gdiplus::Rect(c.rc.left, c.rc.top, static_cast<INT>(c.rc.right - c.rc.left) - 1, static_cast<INT>(c.rc.bottom - c.rc.top) - 1));
  }

  if (g.editing && has_sel) {
    draw_toolbar(gfx);
    draw_toolbar_tip(gfx);
  }
  draw_magnifier(gfx);
  draw_hint(gfx);
  draw_toast(gfx);
}

void ensure_backbuffer(HDC hdc, int w, int h) {
  if (g.mem_dc != nullptr && w <= g.mem_w && h <= g.mem_h) return;
  if (g.mem_dc != nullptr) {
    if (g.mem_bmp != nullptr) ::DeleteObject(::SelectObject(g.mem_dc, g.mem_bmp));
    ::DeleteDC(g.mem_dc);
    g.mem_dc = nullptr;
    g.mem_bmp = nullptr;
  }
  g.mem_dc = ::CreateCompatibleDC(hdc);
  if (g.mem_dc != nullptr) g.mem_bmp = ::CreateCompatibleBitmap(hdc, w, h);
  if (g.mem_dc == nullptr || g.mem_bmp == nullptr) {
    if (g.mem_dc != nullptr) {
      ::DeleteDC(g.mem_dc);
      g.mem_dc = nullptr;
    }
    g.mem_bmp = nullptr;
    return;
  }
  ::SelectObject(g.mem_dc, g.mem_bmp);
  g.mem_w = w;
  g.mem_h = h;
}

void paint(HWND hwnd) {
  PAINTSTRUCT ps{};
  HDC hdc = ::BeginPaint(hwnd, &ps);
  RECT rc{};
  ::GetClientRect(hwnd, &rc);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  if (w <= 0 || h <= 0) {
    ::EndPaint(hwnd, &ps);
    return;
  }
  ensure_backbuffer(hdc, w, h);
  if (g.mem_dc == nullptr) {
    ::EndPaint(hwnd, &ps);
    return;
  }
  {
    Gdiplus::Graphics gfx(g.mem_dc);
    render(gfx);
  }
  ::BitBlt(hdc, 0, 0, w, h, g.mem_dc, 0, 0, SRCCOPY);
  ::EndPaint(hwnd, &ps);
  g.last_paint_ms = now_ms();
}

// ───────────────────────── 文字输入 ─────────────────────────

// 原生 EDIT 用的 HFONT：按 DPI 缩放后的消息字体。
// 为什么不用 DEFAULT_GUI_FONT：它是 96 DPI 的固定字号，在 150% / 200% 屏上与小一号的
// 截图内容放在一起会显得「字比框小」，也与工具栏文字不成比例。缓存一份即可（只在
// 字号变化时重建），退出时由 release_edit_font 释放。
HFONT edit_hfont(int px) {
  static HFONT cached = nullptr;
  static int cached_px = 0;
  if (px <= 0) {  // 释放（退出清理用）
    if (cached != nullptr) {
      ::DeleteObject(cached);
      cached = nullptr;
      cached_px = 0;
    }
    return nullptr;
  }
  if (cached != nullptr && cached_px == px) return cached;
  NONCLIENTMETRICSW ncm{};
  ncm.cbSize = sizeof(ncm);
  if (!::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) return nullptr;
  LOGFONTW lf = ncm.lfMessageFont;
  lf.lfHeight = -px;
  lf.lfQuality = CLEARTYPE_QUALITY;
  if (cached != nullptr) ::DeleteObject(cached);
  cached = ::CreateFontIndirectW(&lf);
  cached_px = px;
  return cached;
}

void commit_text(bool keep);

LRESULT CALLBACK edit_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (msg == WM_KEYDOWN) {
    if (wParam == VK_RETURN) {
      commit_text(true);
      return 0;
    }
    if (wParam == VK_ESCAPE) {
      commit_text(false);
      return 0;
    }
  }
  if (msg == WM_KILLFOCUS) {
    // 点别处即提交：这是截图工具里最符合直觉的行为（sniplite 同款）。
    commit_text(true);
    return 0;
  }
  if (g.edit_old_proc != nullptr) return ::CallWindowProcW(g.edit_old_proc, hwnd, msg, wParam, lParam);
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

void destroy_edit() {
  if (g.edit != nullptr) {
    HWND hwnd = g.edit;
    g.edit = nullptr;  // 先清，避免 WM_KILLFOCUS 里再次进入 commit
    ::DestroyWindow(hwnd);
  }
  g.text_shape = -1;
  g.edit_old_proc = nullptr;
  if (g.text_bg_brush != nullptr) {
    ::DeleteObject(g.text_bg_brush);
    g.text_bg_brush = nullptr;
  }
  if (g.hwnd != nullptr) ::SetFocus(g.hwnd);
}

void commit_text(bool keep) {
  if (g.edit == nullptr) return;
  wchar_t buf[1024] = {0};
  const int len = ::GetWindowTextW(g.edit, buf, static_cast<int>(sizeof(buf) / sizeof(buf[0])));
  const HWND edit = g.edit;
  g.edit = nullptr;
  ::DestroyWindow(edit);
  g.edit_old_proc = nullptr;

  if (keep && len > 0) {
    am::Shape shape;
    bool editing_existing = false;
    if (g.text_shape >= 0) {
      const am::Shape* existing = g.doc.at(g.text_shape);
      if (existing != nullptr) {
        shape = *existing;
        editing_existing = true;
      }
    }
    shape.tool = am::Tool::Text;
    shape.text.assign(buf, static_cast<std::size_t>(len));
    shape.argb = g.color;
    shape.thickness = g.thickness;
    // 新文字落在**点击处**（虚屏坐标）。第一版只补了 w/h，x/y 留在默认的 0，
    // 于是输入完成后文字全跳到屏幕左上角 —— 正是用户报的那个现象。
    if (!editing_existing) {
      shape.rect.x = g.text_anchor.x;
      shape.rect.y = g.text_anchor.y;
    }
    const std::string utf8 = screenshot::wide_to_utf8(shape.text);
    shape.rect.h = static_cast<int>(std::lround(scaled(22)));
    shape.rect.w = static_cast<int>(std::lround(measure_text(utf8, 2) + scaled(4)));
    if (editing_existing) {
      g.doc.replace(g.text_shape, shape);
    } else {
      g.doc.add(shape);
    }
  } else if (g.text_shape >= 0 && g.doc.at(g.text_shape) != nullptr) {
    // 清空文字等于删除这条标注（否则屏幕上留下一个看不见的空框）。
    g.doc.remove(g.text_shape);
  }
  g.text_shape = -1;
  if (g.hwnd != nullptr) ::SetFocus(g.hwnd);
  invalidate();
}

void begin_text(const sm::PointI& pt) {
  if (g.edit != nullptr) commit_text(true);
  if (g.hwnd == nullptr) return;

  const int x = pt.x - g.snap.vx;
  const int y = pt.y - g.snap.vy;
  g.text_anchor = pt;

  // 编辑框配色：底色取点击处那一像素（输入时几乎「直接写在画面上」），
  // 文字取它的对比色 —— 深色截图上用白字、浅色截图上用黑字，两种都不会「看不见」。
  const uint32_t px = screenshot::pixel_at(g.snap, pt.x, pt.y);
  const int pr = static_cast<int>((px >> 16) & 0xFF);
  const int pg = static_cast<int>((px >> 8) & 0xFF);
  const int pb = static_cast<int>(px & 0xFF);
  g.text_bg = RGB(pr, pg, pb);
  // 相对亮度（sRGB 近似，够用）：亮底配黑字，暗底配白字。
  const int luma = (pr * 299 + pg * 587 + pb * 114) / 1000;
  g.text_fg = luma > 140 ? RGB(0, 0, 0) : RGB(255, 255, 255);
  if (g.text_bg_brush != nullptr) ::DeleteObject(g.text_bg_brush);
  g.text_bg_brush = ::CreateSolidBrush(g.text_bg);

  g.edit = ::CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_LEFT | ES_AUTOHSCROLL, x, y,
                             scaled(220), scaled(24), g.hwnd, nullptr,
                             ::GetModuleHandleW(nullptr), nullptr);
  if (g.edit == nullptr) return;
  // 字体跟随 DPI（DEFAULT_GUI_FONT 是固定 96 DPI 字号，高缩放下会显得比框小一号）。
  HFONT font = edit_hfont(std::max(scaled(15), 12));
  ::SendMessageW(g.edit, WM_SETFONT,
                 reinterpret_cast<WPARAM>(font != nullptr ? font
                                                         : ::GetStockObject(DEFAULT_GUI_FONT)),
                 TRUE);
  g.edit_old_proc = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(
      g.edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(edit_proc)));
  ::SetFocus(g.edit);
  g.text_shape = -1;
  invalidate();
}

// ───────────────────────── 输出 ─────────────────────────

void notify_finish(const std::string& message, bool error_like) {
  if (g.cb != nullptr) g.cb(g.cb_ctx, message, error_like);
}

void close_overlay(const std::string& message, bool error_like);
void destroy_overlay();  // 只关窗、不汇报结论（贴图用，见 finish_pin）

void finish_copy() {
  const RECT sel = g.sel;
  if (!sel_valid(sel)) {
    show_toast("请先框选区域", true);
    return;
  }
  std::string error;
  const bool ok = screenshot::image_io::copy_region(g.hwnd, g.snap, g.doc.shapes(), sel, error);
  if (!ok) {
    show_toast(error.empty() ? "复制失败" : error, true);
    return;
  }
  std::wstring saved_path;
  if (g.opt.also_save) {
    const std::wstring target = screenshot::image_io::resolve_target(g.opt.save_dir,
                                                                    g.opt.name_template,
                                                                    g.opt.format);
    std::string save_error;
    if (screenshot::image_io::save_region(g.snap, g.doc.shapes(), sel, target, g.opt.format,
                                          g.opt.jpeg_quality, save_error)) {
      saved_path = target;
    } else {
      show_toast("已复制，但保存失败：" + save_error, true);
      return;
    }
  }
  std::string message = "已复制到剪贴板";
  if (!saved_path.empty()) message += "（同时保存）";
  close_overlay(message, false);
}

void finish_save() {
  const RECT sel = g.sel;
  if (!sel_valid(sel)) {
    show_toast("请先框选区域", true);
    return;
  }
  std::wstring dir = g.opt.save_dir;
  if (dir.empty()) dir = screenshot::image_io::pictures_dir();
  const std::wstring suggested =
      screenshot::image_io::default_path(dir, g.opt.name_template, g.opt.format);
  const std::wstring path =
      screenshot::image_io::ask_save_path(g.hwnd, suggested, g.opt.format);
  if (path.empty()) return;  // 取消不是错误
  std::string error;
  if (!screenshot::image_io::save_region(g.snap, g.doc.shapes(), sel, path, g.opt.format,
                                         g.opt.jpeg_quality, error)) {
    show_toast(error.empty() ? "保存失败" : error, true);
    return;
  }
  close_overlay("已保存", false);
}

void finish_pin() {
  const RECT sel = g.sel;
  if (!sel_valid(sel)) {
    show_toast("请先框选区域", true);
    return;
  }
  int w = 0;
  int h = 0;
  std::vector<uint8_t> pixels =
      screenshot::image_io::region_to_bgra(g.snap, g.doc.shapes(), sel, w, h);
  if (pixels.empty()) {
    show_toast("选区为空", true);
    return;
  }
  // 顺序（3.23.12）：**先把覆盖层关掉，再建贴图窗口**。覆盖层是 TOPMOST 全屏窗口，销毁那一
  // 刻 Windows 会把原来的前台窗口重新激活并抬到非置顶带最上层；「关闭贴图恒置顶」后贴图只是
  // 普通窗口，先建就会被这个刚被激活的窗口压住 —— 表现是贴图完全看不见（选区一带正好是原
  // 前台窗口的内容）。恒置顶开着时贴图在 TOPMOST 带，永远压得住，所以这个顺序此前没暴露。
  // 像素与选项都在关窗之前取好：destroy_overlay 会释放 snapshot 与标注文档。
  pin_window::Options opt;
  opt.topmost = g.opt.pin_top;
  opt.show_border = g.opt.pin_border;
  const POINT pos{sel.left, sel.top};
  destroy_overlay();
  std::string error;
  if (!pin_window::show_pin(pixels.data(), w, h, w * 4, pos, opt, error)) {
    notify_finish(error.empty() ? "贴图失败" : error, true);
    return;
  }
  notify_finish("已贴图（滚轮缩放 / Ctrl+滚轮调透明度 / 双击关闭）", false);
}

bool has_content() {
  // 只认「用户真的动过手」：初始高亮的候选不算 —— 否则每次按 Esc 都要确认一次。
  return g.editing || !g.doc.empty();
}

void destroy_overlay() {
  if (g.hwnd != nullptr) ::DestroyWindow(g.hwnd);  // WM_DESTROY 里做完整清理
}

void close_overlay(const std::string& message, bool error_like) {
  notify_finish(message, error_like);
  destroy_overlay();
}

void request_cancel() {
  if (has_content() && g.opt.exit_ask) {
    const int answer = ::MessageBoxW(g.hwnd, L"当前截图尚未复制或保存，确定退出？",
                                     L"放弃这张截图", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
    if (answer != IDYES) return;
  }
  close_overlay("已取消截图", false);
}

// ───────────────────────── 输入 ─────────────────────────

void apply_toolbar_command(Cmd cmd) {
  const int slot = overlay_slot_of(static_cast<int>(cmd));
  if (slot == kOverlaySlotPointer) {
    g.tool = -1;
  } else if (slot >= kOverlaySlotToolFirst && slot < kOverlaySlotToolFirst + am::kToolCount) {
    g.tool = slot - kOverlaySlotToolFirst;
  } else if (slot == kOverlaySlotUndo) {
    if (!g.doc.undo()) show_toast("没有可撤销的操作", false);
  } else if (slot == kOverlaySlotRedo) {
    if (!g.doc.redo()) show_toast("没有可重做的操作", false);
  } else if (slot == kOverlaySlotCopy) {
    finish_copy();
    return;
  } else if (slot == kOverlaySlotSave) {
    finish_save();
    return;
  } else if (slot == kOverlaySlotPin) {
    finish_pin();
    return;
  } else if (slot == kOverlaySlotClose) {
    request_cancel();
    return;
  } else if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
    g.color = kOverlayColors[slot - kOverlaySlotColorFirst];
    // 改颜色时同步到当前选中的标注（否则用户会以为「改了没反应」）。
    if (g.doc.selected() >= 0) {
      am::Shape shape = *g.doc.at(g.doc.selected());
      shape.argb = g.color;
      g.doc.replace(g.doc.selected(), shape);
    }
  } else if (slot >= kOverlaySlotThicknessFirst &&
             slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
    g.thickness = kOverlaySizes[slot - kOverlaySlotThicknessFirst];
    if (g.doc.selected() >= 0) {
      am::Shape shape = *g.doc.at(g.doc.selected());
      shape.thickness = g.thickness;
      g.doc.replace(g.doc.selected(), shape);
    }
  } else if (slot == kOverlaySlotDelete) {
    if (g.doc.selected() >= 0) g.doc.remove(g.doc.selected());
  }
  invalidate();
}

void update_element_chain(bool force) {
  const int64_t now = now_ms();
  if (!force && now - g.last_chain_ms < 40) return;
  g.last_chain_ms = now;
  if (g.opt.detect_level >= 2) {
    // UIA 档：**只投递请求**，结果由 kMsgSnapReady 异步取回。
    // 3.23.0 这里直接 return，等于 UIA 档只在 begin() 里算过一次 —— 鼠标移动完全没有新请求，
    // 覆盖层就永远停在那一次的结果上（用户看到的就是「元素档完全没反应」）。
    g.daemon.request(g.cursor, screenshot::snap::Level::Elements, g.hwnd);
    return;
  }
  const auto level = screenshot::snap::level_at(g.opt.detect_level);
  g.chain = screenshot::snap::chain_at(g.cursor, level, 0, g.hwnd);
  if (g.chain.empty()) {
    g.chain_index = 0;
  } else if (g.chain_index >= static_cast<int>(g.chain.size())) {
    g.chain_index = 0;
  }
  // 未进入编辑阶段时，选区预显示为当前候选（用户点一下就能确认这个窗口）。
  if (!g.editing) {
    if (!g.chain.empty()) {
      g.sel = g.chain[static_cast<std::size_t>(g.chain_index)].rc;
    } else {
      g.sel = RECT{0, 0, 0, 0};
    }
  }
}

// 手柄几何（定义在下面，on_mouse_move 与按下/抬起都要用）
sm::Handle hit_handle_at(const sm::PointI& pt);
sm::Handle handle_at_point(const sm::PointI& pt);
void apply_handle_drag(const sm::PointI& pt);
void update_cursor_shape();

void on_mouse_move(POINT client) {
  const sm::PointI pt{client.x + g.snap.vx, client.y + g.snap.vy};
  g.cursor.x = pt.x;
  g.cursor.y = pt.y;
  g.cursor_inside = true;

  if (g.dragging_sel) {
    g.sel = current_selection();
    invalidate();
    return;
  }
  if (g.drag_handle != sm::Handle::None) {
    apply_handle_drag(pt);
    invalidate();
    return;
  }
  if (g.moving_sel) {
    // 平移整个选区：把位移夹在虚屏内（拖出屏幕后选区就再也抓不回来了，
    // 与 resize_by_handle 的 bounds 约束同一条理由）。
    const int base_l = static_cast<int>(g.move_base.left);
    const int base_t = static_cast<int>(g.move_base.top);
    const int base_w = static_cast<int>(g.move_base.right - g.move_base.left);
    const int base_h = static_cast<int>(g.move_base.bottom - g.move_base.top);
    const RECT v = screen_rect();
    const int dx = std::clamp(pt.x - g.move_origin.x, static_cast<int>(v.left) - base_l,
                              static_cast<int>(v.right) - (base_l + base_w));
    const int dy = std::clamp(pt.y - g.move_origin.y, static_cast<int>(v.top) - base_t,
                              static_cast<int>(v.bottom) - (base_t + base_h));
    g.sel = RECT{base_l + dx, base_t + dy, base_l + dx + base_w, base_t + dy + base_h};
    invalidate();
    return;
  }
  if (g.drawing) {
    if (am::is_drag_tool(static_cast<am::Tool>(g.tool))) {
      g.draft.pts.push_back(pt);
      g.draft.rect = am::shape_bounds(g.draft);
    } else if (am::is_two_point_tool(static_cast<am::Tool>(g.tool))) {
      g.draft.pts.resize(2);
      g.draft.pts[1] = pt;
      g.draft.rect = am::shape_bounds(g.draft);
    } else {
      g.draft.rect = am::clamp_to_selection(sm::normalize(g.shape_origin, pt), to_ri(g.sel));
    }
    invalidate();
    return;
  }
  if (g.dragging_shape >= 0) {
    const int dx = pt.x - g.shape_origin.x;
    const int dy = pt.y - g.shape_origin.y;
    am::Shape moved = g.shape_base;
    am::translate_shape(moved, dx, dy);
    g.doc.replace(g.dragging_shape, moved);
    invalidate();
    return;
  }

  const Cmd hover = g.editing ? hit_toolbar(client) : CMD_NONE;
  if (hover != g.hover) {
    g.hover = hover;
    invalidate();
  }
  if (!g.editing) update_element_chain(false);
  invalidate();
}

sm::Handle hit_handle_at(const sm::PointI& pt) {
  if (!g.editing) return sm::Handle::None;
  const sm::RectI sel{g.sel.left, g.sel.top, g.sel.right - g.sel.left, g.sel.bottom - g.sel.top};
  return sm::hit_handle(sel, pt, scaled(kHandleSize), scaled(kMinSelection));
}

// 手柄 / 边的命中：先按容差认 8 个手柄；**点在选区之外**时，就近的那条边（或角）也算命中。
//
// 为什么必须这样：用户明确要求「点截图范围右侧，右边框应该跟到点击的位置」。只认 ±tol
// 的一圈会让「点在右侧空白处」落到后面的「重新拖一个选区」分支上，与期待正好相反。
// 外侧的判定按半平面分区（左/右/上/下各占一半，角上取两边），因此无论点多远，
// 被拖动的那条边一定是「离你最近、且方向正确」的那一条。
sm::Handle handle_at_point(const sm::PointI& pt) {
  const sm::Handle tol = hit_handle_at(pt);  // 注：不能用 near —— windows.h 里 near/far 是宏
  if (tol != sm::Handle::None) return tol;
  if (!g.editing || !sel_valid(g.sel)) return sm::Handle::None;

  const bool out_l = pt.x < g.sel.left;
  const bool out_r = pt.x > g.sel.right;
  const bool out_t = pt.y < g.sel.top;
  const bool out_b = pt.y > g.sel.bottom;
  if (!out_l && !out_r && !out_t && !out_b) return sm::Handle::None;  // 在选区内

  if (out_l && out_t) return sm::Handle::TopLeft;
  if (out_r && out_t) return sm::Handle::TopRight;
  if (out_l && out_b) return sm::Handle::BottomLeft;
  if (out_r && out_b) return sm::Handle::BottomRight;
  if (out_l) return sm::Handle::Left;
  if (out_r) return sm::Handle::Right;
  if (out_t) return sm::Handle::Top;
  return sm::Handle::Bottom;
}

// 按当前 drag_handle 与 handle_origin 重算选区（按下与拖动共用同一条公式）。
void apply_handle_drag(const sm::PointI& pt) {
  const sm::RectI base{static_cast<int>(g.handle_base.left),
                       static_cast<int>(g.handle_base.top),
                       static_cast<int>(g.handle_base.right - g.handle_base.left),
                       static_cast<int>(g.handle_base.bottom - g.handle_base.top)};
  const RECT v = screen_rect();
  const sm::RectI bounds{v.left, v.top, v.right - v.left, v.bottom - v.top};
  const sm::RectI resized =
      sm::resize_by_handle(base, g.drag_handle, pt.x - g.handle_origin.x, pt.y - g.handle_origin.y,
                           scaled(kMinSelection), bounds);
  g.sel = RECT{resized.x, resized.y, resized.right(), resized.bottom()};
}

void on_lbutton_down(POINT client) {
  const sm::PointI pt{client.x + g.snap.vx, client.y + g.snap.vy};
  g.cursor.x = pt.x;
  g.cursor.y = pt.y;

  if (g.editing) {
    const Cmd cmd = hit_toolbar(client);
    if (cmd != CMD_NONE) {
      apply_toolbar_command(cmd);
      return;
    }
    const sm::Handle handle = handle_at_point(pt);
    if (handle != sm::Handle::None) {
      // 点在选区**外面**时，先把对应的边搬到点击处，再以这个矩形为基准拖动 ——
      // 于是「单击右侧空白」当场就把右边框拉过去（不必先拖一段距离），
      // 之后的拖动从这个位置继续。这是用户明确要求的手感。
      const bool inside = pt.x >= g.sel.left && pt.x <= g.sel.right && pt.y >= g.sel.top &&
                          pt.y <= g.sel.bottom;
      RECT base = g.sel;
      if (!inside) {
        const bool l = handle == sm::Handle::Left || handle == sm::Handle::TopLeft ||
                       handle == sm::Handle::BottomLeft;
        const bool r = handle == sm::Handle::Right || handle == sm::Handle::TopRight ||
                       handle == sm::Handle::BottomRight;
        const bool t = handle == sm::Handle::Top || handle == sm::Handle::TopLeft ||
                       handle == sm::Handle::TopRight;
        const bool b = handle == sm::Handle::Bottom || handle == sm::Handle::BottomLeft ||
                       handle == sm::Handle::BottomRight;
        if (l) base.left = pt.x;
        if (r) base.right = pt.x;
        if (t) base.top = pt.y;
        if (b) base.bottom = pt.y;
      }
      g.drag_handle = handle;
      g.handle_base = base;
      g.handle_origin = pt;
      apply_handle_drag(pt);  // 立刻生效一次：单击不拖也看得见边框跟过来
      ::SetCapture(g.hwnd);
      return;
    }
    if (g.tool < 0) {
      // 指针模式：优先选中/移动已有标注；没有标注则**平移整个选区**（工具栏第一个按钮的语义）。
      const int hit = am::hit_shape(g.doc.shapes(), pt, scaled(kGrabTolerance));
      g.doc.select(hit);
      if (hit >= 0) {
        g.dragging_shape = hit;
        g.shape_origin = pt;
        g.shape_base = *g.doc.at(hit);
        ::SetCapture(g.hwnd);
      } else {
        g.moving_sel = true;
        g.move_base = g.sel;
        g.move_origin = pt;
        ::SetCapture(g.hwnd);
      }
      invalidate();
      return;
    }
    if (am::is_text_tool(static_cast<am::Tool>(g.tool))) {
      begin_text(pt);
      return;
    }
    if (am::Tool::Number == static_cast<am::Tool>(g.tool)) {
      const int size = scaled(8 + g.thickness * 4);
      am::Shape shape;
      shape.tool = am::Tool::Number;
      shape.rect = sm::RectI{pt.x - size / 2, pt.y - size / 2, size, size};
      shape.argb = g.color;
      shape.thickness = g.thickness;
      shape.number = am::next_number(g.doc.shapes());
      g.doc.add(shape);
      invalidate();
      return;
    }
    g.drawing = true;
    g.shape_origin = pt;
    g.draft = am::Shape{};
    g.draft.tool = static_cast<am::Tool>(g.tool);
    g.draft.argb = g.color;
    g.draft.thickness = g.thickness;
    g.draft.pts.push_back(pt);
    if (am::is_two_point_tool(g.draft.tool)) g.draft.pts.push_back(pt);
    g.draft.rect = sm::RectI{pt.x, pt.y, 1, 1};
    ::SetCapture(g.hwnd);
    return;
  }

  // 选区阶段：从按下点开始拖框；若只是单击，则采用当前高亮的候选。
  g.dragging_sel = true;
  g.drag_start = pt;
  ::SetCapture(g.hwnd);
  invalidate();
}

void on_lbutton_up(POINT client) {
  const sm::PointI pt{client.x + g.snap.vx, client.y + g.snap.vy};

  if (g.drag_handle != sm::Handle::None) {
    g.drag_handle = sm::Handle::None;
    ::ReleaseCapture();
    return;
  }
  if (g.moving_sel) {
    g.moving_sel = false;
    ::ReleaseCapture();
    return;
  }
  if (g.dragging_shape >= 0) {
    g.dragging_shape = -1;
    ::ReleaseCapture();
    return;
  }
  if (g.drawing) {
    g.drawing = false;
    ::ReleaseCapture();
    am::Shape shape = g.draft;
    const bool too_small = !am::is_track_tool(shape.tool) &&
                           (shape.rect.w < 2 || shape.rect.h < 2);
    if (!too_small && !shape.rect.empty()) {
      shape.rect = am::clamp_to_selection(shape.rect, to_ri(g.sel));
      if (!shape.rect.empty()) g.doc.add(shape);
    }
    g.draft = am::Shape{};
    invalidate();
    return;
  }
  if (!g.dragging_sel) return;
  g.dragging_sel = false;
  ::ReleaseCapture();

  const sm::RectI dragged = sm::normalize(g.drag_start, pt);
  if (dragged.w < 3 && dragged.h < 3) {
    // 单击：用当前高亮的候选（元素识别结果），没有候选就沿用已有选区。
    if (!g.chain.empty()) {
      g.sel = g.chain[static_cast<std::size_t>(g.chain_index)].rc;
    }
  } else {
    g.sel = RECT{dragged.x, dragged.y, dragged.right(), dragged.bottom()};
  }
  if (sel_valid(g.sel)) g.editing = true;
  invalidate();
}

void on_mousewheel(int delta) {
  if (g.editing) return;
  if (g.chain.empty()) return;
  select_candidate(g.chain_index + (delta > 0 ? 1 : -1));
}

void on_key_down(int vk, bool ctrl, bool shift) {
  if (g.edit != nullptr) return;  // 文字输入期间所有键交给 EDIT

  switch (vk) {
    case VK_ESCAPE:
      request_cancel();
      return;
    case VK_RETURN:
      if (g.editing) {
        finish_copy();
      } else if (sel_valid(g.sel)) {
        g.editing = true;
        invalidate();
      }
      return;
    case VK_DELETE:
    case VK_BACK:
      if (g.doc.selected() >= 0) {
        g.doc.remove(g.doc.selected());
        invalidate();
      }
      return;
    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN: {
      if (!sel_valid(g.sel) || g.dragging_sel) return;
      const int step = sm::nudge_step(shift);
      int dx = 0;
      int dy = 0;
      if (vk == VK_LEFT) dx = -step;
      if (vk == VK_RIGHT) dx = step;
      if (vk == VK_UP) dy = -step;
      if (vk == VK_DOWN) dy = step;
      const RECT v = screen_rect();
      const sm::RectI moved = sm::nudge(
          sm::RectI{g.sel.left, g.sel.top, g.sel.right - g.sel.left, g.sel.bottom - g.sel.top}, dx,
          dy, sm::RectI{v.left, v.top, v.right - v.left, v.bottom - v.top});
      g.sel = RECT{moved.x, moved.y, moved.right(), moved.bottom()};
      invalidate();
      return;
    }
    default:
      break;
  }
  // ── 工具栏快捷键（固定表，与 sniplite 的内置快捷键同一思路：不占设置项、装上就能用）──
  //
  // 全部转投 apply_toolbar_command：命令的副作用（比如改颜色要同步到当前选中的标注）
  // 只写一份，键盘与鼠标不会走出两种行为。
  if (ctrl) {
    // Ctrl+1..9：选第 1..9 个标注工具 —— 与 sniplite 的默认键位一致
    // （它的 .Lky_tool 分支就是 `lea eax, [rbx - K_1]; cmp eax, 8`）。
    // 工具只有前 9 个有数字键（第 10 个聚光灯 / 第 11 个放大没有），与参考实现相同。
    if (vk >= '1' && vk <= '9') {
      const int index = vk - '1';
      if (index < am::kToolCount) {
        apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + index));
      }
      return;
    }
    switch (vk) {
      case 'Z':
        apply_toolbar_command(overlay_cmd(kOverlaySlotUndo));
        return;
      case 'Y':
        apply_toolbar_command(overlay_cmd(kOverlaySlotRedo));
        return;
      case 'C':
        apply_toolbar_command(overlay_cmd(kOverlaySlotCopy));
        return;
      case 'S':
        apply_toolbar_command(overlay_cmd(kOverlaySlotSave));
        return;
      case 'T':  // 贴图：Ctrl+T（sniplite 同键位）
      case 'P':  // 兼容上一版已写进提示的 Ctrl+P
        apply_toolbar_command(overlay_cmd(kOverlaySlotPin));
        return;
      default:
        return;  // 其它 Ctrl 组合不处理，也不落到下面的字母键分支
    }
  }

  switch (vk) {
    // 工具：字母首字母助记（与工具栏提示里的快捷键一致）
    case 'V':
      apply_toolbar_command(overlay_cmd(kOverlaySlotPointer));
      return;
    case 'R':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Rect)));
      return;
    case 'E':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Ellipse)));
      return;
    case 'L':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Line)));
      return;
    case 'A':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Arrow)));
      return;
    case 'P':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Pen)));
      return;
    case 'H':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Marker)));
      return;
    case 'M':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Mosaic)));
      return;
    case 'T':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Text)));
      return;
    case 'N':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Number)));
      return;
    case 'S':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Spot)));
      return;
    case 'D':
      apply_toolbar_command(overlay_cmd(kOverlaySlotToolFirst + static_cast<int>(am::Tool::Lens)));
      return;
    // 线宽：[ 细一档 / ] 粗一档
    case VK_OEM_4:
    case VK_OEM_6: {
      int index = 0;
      for (int i = 0; i < kOverlaySlotThicknessCount; ++i) {
        if (kOverlaySizes[i] == g.thickness) {
          index = i;
          break;
        }
      }
      const int next = index + (vk == VK_OEM_6 ? 1 : -1);
      if (next >= 0 && next < kOverlaySlotThicknessCount) {
        apply_toolbar_command(overlay_cmd(kOverlaySlotThicknessFirst + next));
      }
      return;
    }
    default:
      break;
  }
  // Shift+1~9：选第 N 个预设颜色。
  // 为什么从裸数字改成 Shift+数字：裸数字 1..9 与 sniplite 的 Ctrl+数字不是一回事，
  // 但「数字键选工具」一旦成为习惯，裸数字再拿去选颜色就会互相干扰（少按一个 Ctrl 就选错东西）。
  if (shift && vk >= '1' && vk <= '9') {
    const int index = vk - '1';
    if (index < kOverlaySlotColorCount) {
      apply_toolbar_command(overlay_cmd(kOverlaySlotColorFirst + index));
    }
  }
}

void update_cursor_shape() {
  if (g.hwnd == nullptr) return;
  const sm::PointI pt{g.cursor.x, g.cursor.y};
  LPCWSTR name = (LPCWSTR)IDC_CROSS;
  if (g.editing) {
    // 拖动进行中优先：光标要一直停在「正在做的那个手势」的形状上，
    // 否则拖过工具栏/选区边缘时形状会来回跳。
    if (g.moving_sel || g.dragging_shape >= 0) {
      name = (LPCWSTR)IDC_SIZEALL;  // 四向箭头：正在平移选区 / 拖动标注
    } else if (g.drawing) {
      name = (LPCWSTR)IDC_CROSS;
    } else if (g.hover != CMD_NONE) {
      name = (LPCWSTR)IDC_HAND;
    } else {
      // 命中判定用 handle_at_point 而不是 hit_handle_at：选区**外侧**也算命中（点那里会把
      // 就近那条边拉过来），光标必须同步预告这件事，否则「看着是普通箭头、点下去却改了尺寸」。
      switch (handle_at_point(pt)) {
        case sm::Handle::TopLeft:
        case sm::Handle::BottomRight:
          name = (LPCWSTR)IDC_SIZENWSE;
          break;
        case sm::Handle::TopRight:
        case sm::Handle::BottomLeft:
          name = (LPCWSTR)IDC_SIZENESW;
          break;
        case sm::Handle::Left:
        case sm::Handle::Right:
          name = (LPCWSTR)IDC_SIZEWE;
          break;
        case sm::Handle::Top:
        case sm::Handle::Bottom:
          name = (LPCWSTR)IDC_SIZENS;
          break;
        case sm::Handle::None:
          // 指针工具在选区内 = 「按下去可以整体平移」，用四向箭头预告（用户要的「十字箭头」）。
          name = g.tool < 0 ? (LPCWSTR)IDC_SIZEALL : (LPCWSTR)IDC_CROSS;
          break;
      }
    }
  }
  ::SetCursor(::LoadCursorW(nullptr, name));
}

void release_resources();

LRESULT CALLBACK overlay_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_CTLCOLOREDIT: {
      // 文字输入框的配色（3.23.0）。**必须由父窗口应答**：原生 EDIT 自己只能取系统色，
      // 在暗幕上就是一个纯白框，而且深色主题下白字白底 = 什么都看不见（用户实测）。
      // 背景取点击处那一像素、前景取它的对比色（见 begin_text），所以「看起来像直接写在图上」。
      HDC dc = reinterpret_cast<HDC>(wParam);
      ::SetTextColor(dc, g.text_fg);
      ::SetBkColor(dc, g.text_bg);
      if (g.text_bg_brush == nullptr) g.text_bg_brush = ::CreateSolidBrush(g.text_bg);
      return reinterpret_cast<LRESULT>(g.text_bg_brush);
    }
    case WM_PAINT:
      paint(hwnd);
      return 0;
    case WM_MOUSEMOVE: {
      const POINT client{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      // 节流：4K 全屏每 2ms 重绘一次会拖垮手感，而 30fps 足够跟手。
      if (now_ms() - g.last_paint_ms < 16 && !g.dragging_sel && g.drag_handle == sm::Handle::None &&
          !g.drawing && g.dragging_shape < 0) {
        return 0;
      }
      on_mouse_move(client);
      // 状态变了就同步一次光标：拖选区 / 拖标注 / 拖手柄期间形状要一直跟着手势走，
      // 不能等下一次 WM_SETCURSOR（它只在光标跨过窗口边界或系统决定重设时才来）。
      update_cursor_shape();
      return 0;
    }
    case WM_LBUTTONDOWN: {
      ::SetCapture(hwnd);
      on_lbutton_down(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
      update_cursor_shape();
      return 0;
    }
    case WM_LBUTTONUP:
      on_lbutton_up(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
      update_cursor_shape();
      return 0;
    case WM_RBUTTONUP:
      request_cancel();
      return 0;
    case WM_MOUSEWHEEL:
      on_mousewheel(static_cast<short>(HIWORD(wParam)));
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lParam) == HTCLIENT) {
        update_cursor_shape();
        return TRUE;
      }
      break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
      const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
      const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
      on_key_down(static_cast<int>(wParam), ctrl, shift);
      return 0;
    }
    case WM_CHAR:
      // 文字输入走子控件 EDIT，主窗口吞掉字符避免响铃。
      return 0;
    case kMsgSnapReady: {
      std::vector<screenshot::snap::Candidate> chain;
      if (g.daemon.take(chain)) {
        g.chain = std::move(chain);
        if (g.chain_index >= static_cast<int>(g.chain.size())) g.chain_index = 0;
        if (!g.editing && !g.chain.empty()) {
          g.sel = g.chain[static_cast<std::size_t>(g.chain_index)].rc;
        }
        invalidate();
      }
      return 0;
    }
    case WM_TIMER:
      if (wParam == kIdleTimer) {
        if (now_ms() > g.toast_until && !g.toast.empty()) {
          g.toast.clear();
          ::KillTimer(hwnd, kIdleTimer);
          invalidate();
        }
      }
      return 0;
    case WM_DPICHANGED:
      invalidate();
      return 0;
    case WM_DESTROY:
      // 完整清理放在这里（窗口销毁是唯一入口：复制/保存/贴图/取消/退出都走 DestroyWindow）。
      release_resources();
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ensure_class() {
  static bool registered = false;
  if (registered) return true;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = overlay_proc;
  wc.hInstance = ::GetModuleHandleW(nullptr);
  wc.hCursor = ::LoadCursorW(nullptr, (LPCWSTR)IDC_CROSS);
  wc.lpszClassName = kClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  registered = true;
  return true;
}

void release_resources() {
  if (g.edit != nullptr) {
    HWND edit = g.edit;
    g.edit = nullptr;
    ::DestroyWindow(edit);
  }
  if (g.mem_dc != nullptr) {
    if (g.mem_bmp != nullptr) ::DeleteObject(::SelectObject(g.mem_dc, g.mem_bmp));
    ::DeleteDC(g.mem_dc);
    g.mem_dc = nullptr;
  }
  g.mem_bmp = nullptr;
  g.mem_w = 0;
  g.mem_h = 0;
  g.daemon.stop();
  screenshot::free_snapshot(g.snap);
  g.active = false;
  g.editing = false;
  g.drawing = false;
  g.dragging_sel = false;
  g.drag_handle = sm::Handle::None;
  g.dragging_shape = -1;
  g.tool = -1;
  g.chain.clear();
  g.chain_index = 0;
  g.doc = am::Doc{};
  g.sel = RECT{0, 0, 0, 0};
  g.toast.clear();
  g.hwnd = nullptr;
  if (g.text_bg_brush != nullptr) {
    ::DeleteObject(g.text_bg_brush);
    g.text_bg_brush = nullptr;
  }
  edit_hfont(0);  // 释放缓存的输入框字体（GDI 对象不能活过窗口销毁）
}

}  // namespace

// ───────────────────────── 对外接口 ─────────────────────────

bool begin(const Options& opt, std::string& error) {
  error.clear();
  if (g.active) {
    error = "截图已在进行中";
    return false;
  }
  g.cb = g.cb;  // 保留已注册的回调（set_finish_callback 在进程生命周期内只设一次）
  g.opt = opt;
  g.color = opt.color;
  g.thickness = opt.thickness;

  std::string backend = opt.backend;
  if (backend == "auto") backend = "dxgi";
  if (backend != "dxgi") backend = "gdi";

  std::string capture_error;
  if (!screenshot::take(backend, g.snap, capture_error)) {
    error = capture_error.empty() ? "抓屏失败" : capture_error;
    return false;
  }
  g.diag.backend_used = g.snap.from_dxgi ? "dxgi" : "gdi";
  g.diag.note = g.snap.backend_error;
  g.diag.grab_ms = g.snap.grab_ms;
  g.diag.monitor_count = static_cast<int>(g.snap.tiles.size());
  g.diag.gaps = g.snap.gaps;

  if (!ensure_class()) {
    screenshot::free_snapshot(g.snap);
    error = "注册覆盖层窗口类失败";
    return false;
  }

  const RECT v = g.snap.rect();
  g.hwnd = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, L"截图", WS_POPUP, v.left,
                             v.top, v.right - v.left, v.bottom - v.top, nullptr, nullptr,
                             ::GetModuleHandleW(nullptr), nullptr);
  if (g.hwnd == nullptr) {
    screenshot::free_snapshot(g.snap);
    error = "创建覆盖层窗口失败";
    return false;
  }

  g.active = true;
  g.editing = false;
  g.sel = RECT{0, 0, 0, 0};
  g.doc = am::Doc{};
  g.tool = -1;
  g.hover = CMD_NONE;
  g.cursor_inside = false;

  ::GetCursorPos(&g.cursor);
  const screenshot::snap::Level level = screenshot::snap::level_at(opt.detect_level);
  if (level == screenshot::snap::Level::Elements) {
    g.daemon.start(g.hwnd, kMsgSnapReady);
    g.daemon.request(g.cursor, level, g.hwnd);
  } else {
    g.chain = screenshot::snap::chain_at(g.cursor, level, 0, g.hwnd);
    if (!g.chain.empty()) g.sel = g.chain[0].rc;
  }

  ::ShowWindow(g.hwnd, SW_SHOW);
  // 抢焦点（3.23.3）：前台是**提权窗口**（任务管理器 / 以管理员运行的命令行 / 终端）时，
  // 低完整性进程调 SetForegroundWindow 会被拒绝。这时截图窗口虽然置顶显示了，却拿不到
  // 键盘焦点 —— 用户看到窗口却按 Esc / Ctrl+C 都没反应，体感仍然是「快捷键没生效」。
  // 处理：先 SetForegroundWindow；失败就提到最前再试一次；仍失败则明确告诉用户点一下窗口
  // （鼠标点击不受 UIPI 限制，点哪都行）。
  bool activated = ::SetForegroundWindow(g.hwnd) != FALSE;
  if (!activated) {
    ::BringWindowToTop(g.hwnd);
    ::SetWindowPos(g.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    activated = ::SetForegroundWindow(g.hwnd) != FALSE;
  }
  if (!activated) {
    // 前台锁（规则：只有前台进程、或刚收到输入事件的进程才能抢前台）挡住的第二种情况：
    // 前台是本进程之外、**但同为普通权限**的应用。此时可以把自己的输入队列挂到前台线程上，
    // 短暂取到前台权后再摘掉 —— 这是绕过前台锁的标准做法（UIPI 下 attach 会失败，无副作用）。
    const HWND fg = ::GetForegroundWindow();
    const DWORD fg_tid = fg != nullptr ? ::GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD self_tid = ::GetCurrentThreadId();
    bool attached = false;
    if (fg_tid != 0 && fg_tid != self_tid) {
      attached = ::AttachThreadInput(self_tid, fg_tid, TRUE) != FALSE;
    }
    if (attached) {
      ::BringWindowToTop(g.hwnd);
      activated = ::SetForegroundWindow(g.hwnd) != FALSE;
      ::AttachThreadInput(self_tid, fg_tid, FALSE);
    }
  }
  ::SetActiveWindow(g.hwnd);
  ::SetFocus(g.hwnd);
  g.diag.activated = (::GetForegroundWindow() == g.hwnd);
  if (!g.diag.activated) {
    show_toast("前台程序是管理员权限，点一下截图窗口即可用键盘操作", false);
  }
  ::InvalidateRect(g.hwnd, nullptr, FALSE);
  return true;
}

bool active() { return g.active; }

HWND hwnd() { return g.hwnd; }

void set_finish_callback(FinishCallback cb, void* ctx) {
  g.cb = cb;
  g.cb_ctx = ctx;
}

const Diagnostics& diagnostics() { return g.diag; }

void teardown() {
  if (g.hwnd != nullptr) ::DestroyWindow(g.hwnd);
  release_resources();
}

void debug_render_glyphs(void* gfx, float x, float y, float cell) {
  auto* graphics = static_cast<Gdiplus::Graphics*>(gfx);  // 别叫 g：会遮蔽文件级的 g（C4459）
  if (graphics == nullptr) return;
  graphics->SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // 0..17 覆盖全部「字形类」槽位（指针 + 11 工具 + 撤销/重做/复制/保存/贴图/关闭）；
  // 颜色（20..28）与线宽（30..34）不是字形，跳过。
  for (int slot = 0; slot < 18; ++slot) {
    const RectF rect(x + static_cast<float>(slot) * cell, y, cell, cell);
    draw_glyph(*graphics, slot, rect, Color{255, 255, 255, 255});
  }
}

}  // namespace gui::screenshot_overlay
