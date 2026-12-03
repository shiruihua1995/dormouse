// 自绘控件实现（GDI+）
#include "gui/widgets.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include <objbase.h>  // IStream（gdiplus 依赖
#include <windows.h>
#include "gdiplus_compat.h"

#include "gui/dpi.h"
#include "gui/icons.h"
#include "gui/slider_math.h"
// 幅度条的配色分段位置（sound_lock_math::color_stop）是纯逻辑且已单测，绘制层复用它。
#include "sound_lock_math.h"

namespace gui {

namespace {

using Gdiplus::Graphics;

// void* -> Gdiplus::Graphics*（头文件避免暴露 gdiplus
Graphics* g(void* gfx) { return static_cast<Graphics*>(gfx); }

const Palette& pal() { return current_palette(); }

// theme::Color -> Gdiplus::Color
Gdiplus::Color to_gp(const Color& c) {
  return Gdiplus::Color::MakeARGB(c.a, c.r, c.g, c.b);
}

// 悬停/按下把颜色往白靠。刻意不用 draw_button 那套「加 alpha」：accent 本身不透明，
// alpha 加到 255 就被截断，等于没有任何反馈。滑块与开关共用（原先只写在 draw_slider 里）。
Color brighten(const Color& c, int delta) {
  const auto up = [delta](uint8_t v) {
    return static_cast<uint8_t>(std::min(255, static_cast<int>(v) + delta));
  };
  return Color(up(c.r), up(c.g), up(c.b), c.a);
}

// 线性插值两个颜色（t 钳到 [0,1]）。幅度条的「浅绿 → 浅黄 → 浅红」就是两次插值。
Color mix_color(const Color& a, const Color& b, float t) {
  const float k = std::clamp(t, 0.0f, 1.0f);
  const auto lerp = [k](uint8_t x, uint8_t y) {
    const float v = static_cast<float>(x) + (static_cast<float>(y) - static_cast<float>(x)) * k;
    return static_cast<uint8_t>(v + 0.5f);
  };
  return Color(lerp(a.r, b.r), lerp(a.g, b.g), lerp(a.b, b.b), lerp(a.a, b.a));
}

// 幅度百分比 → 填充色。分段位置由 sound_lock_math::color_stop 给出（0=绿 1=黄 2=红），
// 绘制层只负责插值，不重复写一遍「多少算高」—— 那样两处迟早会漂移。
Color meter_fill_color(float percent) {
  const Palette& p = pal();
  const float stop = sound_lock_math::color_stop(percent);
  if (stop <= 1.0f) return mix_color(p.meter_low, p.meter_mid, stop);
  return mix_color(p.meter_mid, p.meter_high, stop - 1.0f);
}

void fill_rounded(Gdiplus::Graphics* g, const RectF& r, const Color& fill, float radius) {
  Gdiplus::GraphicsPath path;
  float d = radius * 2;
  path.AddArc(r.x, r.y, d, d, 180, 90);
  path.AddArc(r.x + r.w - d, r.y, d, d, 270, 90);
  path.AddArc(r.x + r.w - d, r.y + r.h - d, d, d, 0, 90);
  path.AddArc(r.x, r.y + r.h - d, d, d, 90, 90);
  path.CloseFigure();
  Gdiplus::SolidBrush brush(to_gp(fill));
  g->FillPath(&brush, &path);
}

void stroke_rounded(Gdiplus::Graphics* g, const RectF& r, const Color& c, float radius,
                    float width) {
  Gdiplus::GraphicsPath path;
  float d = radius * 2;
  path.AddArc(r.x, r.y, d, d, 180, 90);
  path.AddArc(r.x + r.w - d, r.y, d, d, 270, 90);
  path.AddArc(r.x + r.w - d, r.y + r.h - d, d, d, 0, 90);
  path.AddArc(r.x, r.y + r.h - d, d, d, 90, 90);
  path.CloseFigure();
  Gdiplus::Pen pen(to_gp(c), width);
  g->DrawPath(&pen, &path);
}

// ---- 字体 ----

// font 编号: 0=正文13 1=次级12 2=标题16 3=大标20 4=等宽20 5=小号11 6=等宽14 7=小号加粗11
struct FontSpec {
  const wchar_t* family;
  float size;
  bool bold;
};

FontSpec font_spec(int font) {
  switch (font) {
    case 1: return {L"Segoe UI", 12.0f, false};
    case 2: return {L"Segoe UI", 16.0f, false};
    case 3: return {L"Segoe UI", 20.0f, false};
    case 4: return {L"Consolas", 20.0f, true};
    case 5: return {L"Segoe UI", 11.0f, false};
    case 6: return {L"Consolas", 14.0f, true};
    // 7：与 5 同字号同族，只多一个字重。悬停占用提示的标题用它 —— 标题与参数行同字号
    // 才能把卡片压薄（原先标题是 4 号，20 号字把卡片撑到 76px 高）。
    case 7: return {L"Segoe UI", 11.0f, true};
    default: return {L"Segoe UI", 13.0f, false};
  }
}

Gdiplus::Font* make_font(int font) {
  FontSpec s = font_spec(font);
  return new Gdiplus::Font(s.family, s.size, s.bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular,
                           Gdiplus::UnitPixel);
}

// 字体缓存：8 种字号各一个 Gdiplus::Font，跨帧复用。原先每帧每处 draw_text /
// measure_text 都 new + delete 一个 Font（一帧上百次），在 4K 下既费 CPU 又制造
// 大量 GDI+ 临时对象。世界变换（ScaleTransform）已统一负责缩放，字体本身只需按
// 96-DPI 逻辑字号创建一次，无需随 DPI 重建。
// 这些对象有意留到进程退出由系统回收（reset_font_cache 仅在 GdiplusShutdown 前
// 显式清理一次），避免 CRT 静态析构阶段销毁 GDI+ 对象导致崩溃。
std::vector<Gdiplus::Font*>& font_cache() {
  static std::vector<Gdiplus::Font*> cache(8, nullptr);
  return cache;
}

Gdiplus::Font* cached_font(int font) {
  auto& cache = font_cache();
  if (font < 0 || font >= static_cast<int>(cache.size())) font = 0;
  if (!cache[font]) cache[font] = make_font(font);
  return cache[font];
}

// UTF-8 -> UTF-16
std::wstring to_w(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, 0);
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
  return w;
}

}  // namespace

// 释放字体缓存（namespace gui 级，供 window.cpp 在 GdiplusShutdown 前调用）。
// 字体是 GDI+ 对象；缓存本身在上面的匿名命名空间内（内部链接），这里只负责删除。
void reset_font_cache() {
  for (auto*& f : font_cache()) {
    delete f;
    f = nullptr;
  }
}

// ───────────────────────── 文本 ─────────────────────────

float draw_text(void* gfx_, const std::string& text, float x, float y, int font,
                const Color& color, bool vcenter_in, float line_h) {
  Graphics* g_ = g(gfx_);
  if (text.empty()) return 0;
  const std::wstring w = to_w(text);
  Gdiplus::Font* f = cached_font(font);
  Gdiplus::SolidBrush brush(to_gp(color));
  Gdiplus::RectF bounds;
  // 一次 MeasureString 同时服务于垂直居中偏移与返回宽度，避免原实现测 2~3 次。
  g_->MeasureString(w.c_str(), -1, f, Gdiplus::PointF(0, 0), &bounds);
  Gdiplus::PointF pos(x, y);
  if (vcenter_in && line_h > 0) {
    pos.Y = y + (line_h - bounds.Height) / 2.0f;
  }
  g_->DrawString(w.c_str(), -1, f, pos, &brush);
  return bounds.Width;
}

float measure_text(const std::string& text, int font) {
  // 静态位图测量（主线UI 使用）。
  //
  // 刻意「只构造、不析构」：函数内静态对象要到 CRT 退出阶段才析构，而那时
  // GdiplusShutdown() 已经调用过，之后再销毁 GDI+ 对象会直接访问冲突——
  // 表现为点托盘「退出」后进程以 0xC0000005 结束（窗口已关、托盘图标已删，
  // 看起来像退出成功，实际是崩的）。这两个对象的生命周期与进程等长，
  // 退出由系统回收，不构成真实泄漏。
  static Gdiplus::Bitmap* bmp = new Gdiplus::Bitmap(1, 1, PixelFormat32bppARGB);
  static Gdiplus::Graphics* measure_g = new Gdiplus::Graphics(bmp);
  if (text.empty()) return 0;

  // ⚠️ 文本渲染提示必须与**实际绘制面**一致（window.cpp 的 render 用同一条规则）。
  //
  // 不一致的后果不是「差一点点」：ClearType 下的字距比默认提示宽，
  // 于是 ellipsize 判定「这一串放得下」，而 draw_text 画出来会越过卡片右边界 ——
  // 中文（字宽字距受 hinting 影响更大）且窗口较窄时最明显。用户实测报过
  // 「性能监控页的提示文字排版越界」，根因就在这里（不是文案太长）。
  //
  // 一帧要测上百次，因此只在提示需要变化时设置一次，不做每调用的开销。
  static int applied_hint = -1;
  const int hint = dpi::scale() >= 1.5f ? 1 : 0;
  if (hint != applied_hint) {
    applied_hint = hint;
    measure_g->SetTextRenderingHint(hint == 1 ? Gdiplus::TextRenderingHintAntiAlias
                                              : Gdiplus::TextRenderingHintClearTypeGridFit);
  }

  Gdiplus::Font* f = cached_font(font);
  Gdiplus::RectF bounds;
  measure_g->MeasureString(to_w(text).c_str(), -1, f, Gdiplus::PointF(0, 0), &bounds);
  return bounds.Width;
}

size_t utf8_len(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80) ++n;
  }
  return n;
}

namespace {

// 不能出现在**行首**的收尾标点（UTF-8 字面量）：断在这类标点前面会让下一行以一个孤零零的
// 「，」或「）」开头，是中文排版里最扎眼的一种断行错误。
const char* const kNoLineStart[] = {"，", "。", "、", "；", "：", "）", "】", "》",
                                    "」", "』", "！", "？", "…", "·"};
constexpr std::size_t kNoLineStartCount = sizeof(kNoLineStart) / sizeof(kNoLineStart[0]);

// pos 处是否是上述标点之一。
bool starts_with_no_line_start(const std::string& s, std::size_t pos) {
  if (pos >= s.size()) return false;
  for (std::size_t i = 0; i < kNoLineStartCount; ++i) {
    const std::string mark = kNoLineStart[i];
    if (s.compare(pos, mark.size(), mark) == 0) return true;
  }
  return false;
}

// 把 pos 退到「前一个 UTF-8 字符」的边界（pos <= 0 时返回 0）。
std::size_t prev_char_boundary(const std::string& s, std::size_t pos) {
  if (pos == 0) return 0;
  std::size_t cut = pos - 1;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
  return cut;
}

}  // namespace

std::vector<std::string> wrap_text(const std::string& text, int font, float max_w,
                                   std::size_t max_lines) {
  std::vector<std::string> lines;
  if (text.empty() || max_lines == 0) return lines;
  bool truncated = false;  // 因 max_lines 提前收尾（最后一行补 "…"，不静默丢字）
  // 先按换行切段，再对每段做宽度折行（按 UTF-8 字符推进，避免切断多字节序列）。
  std::size_t pos = 0;
  while (pos <= text.size() && lines.size() < max_lines) {
    const std::size_t nl = text.find('\n', pos);
    std::string para = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    while (!para.empty() && (para.back() == '\r' || para.back() == ' ')) para.pop_back();
    while (!para.empty() && lines.size() < max_lines) {
      if (measure_text(para, font) <= max_w) {
        lines.push_back(para);
        para.clear();
        break;
      }
      // 二分找最大可容纳的字节前缀（保证落在 UTF-8 边界上）
      std::size_t lo = 1, hi = para.size(), best = 0;
      while (lo <= hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        std::size_t cut = mid;
        while (cut > 0 && (static_cast<unsigned char>(para[cut]) & 0xC0) == 0x80) --cut;
        if (cut == 0) {
          lo = mid + 1;
          continue;
        }
        if (measure_text(para.substr(0, cut), font) <= max_w) {
          best = cut;
          lo = mid + 1;
        } else {
          hi = mid - 1;
        }
      }
      if (best == 0) break;  // 单字符也放不下（宽度异常），放弃本段
      // 断行点修正，两条都只往回收一点（收太多会让行长明显变短，反而更难看）：
      //   ① 尽量落在空格上：中文逐字断没问题，但英文词 / 标识符（"display_host"）被劈成
      //      "displ / ay_host" 极难读；回退到可容纳范围内的最后一个空格，但不得把这一行
      //      砍到不足一半宽。
      //   ② 避头尾：如果回退后的下一个字符是「，。、；：）」这类收尾标点，再退一个字符，
      //      让标点留在本行行尾。
      if (best < para.size() && best >= 2) {
        const std::size_t sp = para.rfind(' ', best);
        if (sp != std::string::npos && sp >= best / 2) best = sp + 1;
      }
      if (best < para.size() && starts_with_no_line_start(para, best)) {
        const std::size_t back = prev_char_boundary(para, best);
        if (back > 0 && back >= best / 2) best = back;
      }
      lines.push_back(para.substr(0, best));
      para.erase(0, best);
      if (para.empty()) break;
    }
    if (lines.size() >= max_lines) {
      // 本段没排完（para 非空）或后面还有段落（nl 命中）都算被截断
      if (!para.empty() || nl != std::string::npos) truncated = true;
      break;
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  // 被 max_lines 截断时给最后一行补省略号：原先直接丢掉剩余文字，用户看不出「还有下文」。
  if (truncated && !lines.empty()) {
    lines.back() = ellipsize(lines.back() + "…", font, max_w);
  }
  return lines;
}

std::string ellipsize(const std::string& text, int font, float max_w) {
  if (measure_text(text, font) <= max_w) return text;
  // 二分截断（UTF-8 字符边界
  size_t lo = 0, hi = utf8_len(text);
  while (lo < hi) {
    size_t mid = (lo + hi + 1) / 2;
    // 取前 mid 个字
    size_t cnt = 0, end = 0;
    for (size_t i = 0; i < text.size() && cnt < mid;) {
      size_t len = 1;
      unsigned char c = static_cast<unsigned char>(text[i]);
      if ((c & 0xF0) == 0xF0) len = 4;
      else if ((c & 0xE0) == 0xE0) len = 3;
      else if ((c & 0xC0) == 0xC0) len = 2;
      i += len;
      end = i;
      ++cnt;
    }
    if (measure_text(text.substr(0, end) + "…", font) <= max_w) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  // 重建截断
  size_t cnt = 0, end = 0;
  for (size_t i = 0; i < text.size() && cnt < lo;) {
    size_t len = 1;
    unsigned char c = static_cast<unsigned char>(text[i]);
    if ((c & 0xF0) == 0xF0) len = 4;
    else if ((c & 0xE0) == 0xE0) len = 3;
    else if ((c & 0xC0) == 0xC0) len = 2;
    i += len;
    end = i;
    ++cnt;
  }
  return text.substr(0, end) + "…";
}

// ───────────────────────── 卡片 / 线条 ─────────────────────────

void draw_card(void* gfx_, const RectF& r, float radius, bool hover) {
  Graphics* g_ = g(gfx_);
  const Palette& p = pal();
  fill_rounded(g_, r, p.surface_card, radius);
  // 悬停叠层画在卡片底与内容之间：先叠色再描边，页面随后画的内容不受影响。
  if (hover) fill_rounded(g_, r, p.control_hover, radius);
  stroke_rounded(g_, r, p.stroke_card, radius, 1.0f);
}

void draw_rounded_stroke(void* gfx_, const RectF& r, const Color& c, float radius,
                         float width) {
  stroke_rounded(g(gfx_), r, c, radius, width);
}

void fill_rounded_safe(void* gfx_, const RectF& r, const Color& fill, float radius) {
  Graphics* g_ = g(gfx_);
  const float d = radius * 2.0f;
  // 圆角直径超过矩形尺寸时圆弧会互相重叠导致路径畸变，降级为实心矩形。
  if (r.w < d || r.h < d) {
    Gdiplus::SolidBrush brush(to_gp(fill));
    // 用 RectF 重载：避免 INT 截断把逻辑坐标砍到整数，再经 ScaleTransform 缩放后
    // 在相邻色块接缝处留下 1px 残影缝（4K 150% 下尤其明显）。
    g_->FillRectangle(&brush, Gdiplus::RectF(r.x, r.y, r.w, r.h));
    return;
  }
  fill_rounded(g_, r, fill, radius);
}

void fill_rect(void* gfx_, const RectF& r, const Color& fill) {
  Gdiplus::SolidBrush brush(to_gp(fill));
  // RectF 重载（非 INT 四参数重载）：世界变换负责缩放，这里保持浮点精度，
  // 避免 1.5 / 2.5 倍 DPI 下整数截断造成的边缘接缝残影。
  g(gfx_)->FillRectangle(&brush, Gdiplus::RectF(r.x, r.y, r.w, r.h));
}

void draw_hline(void* gfx_, float x1, float x2, float y, const Color& c) {
  // 1px 细线在非整数缩放（150% / 250%）下若不吸附物理像素，会被抗锯齿成半透明
  // 的模糊线。按当前 DPI 把逻辑 y 吸附到「物理像素行中线」，保证 crisp 发丝线。
  const float s = dpi::scale();
  const float ys = (std::lround(y * s + 0.5f) - 0.5f) / s;
  Gdiplus::Pen pen(to_gp(c), 1.0f);
  g(gfx_)->DrawLine(&pen, Gdiplus::PointF(x1, ys), Gdiplus::PointF(x2, ys));
}

// ───────────────────────── 按钮 ─────────────────────────

void draw_button(void* gfx_, const Button& btn, BtnState state) {
  Graphics* g_ = g(gfx_);
  if (!btn.enabled) state = BtnState::Disabled;
  const Palette& p = pal();
  const bool dark = current_is_dark();
  RectF r = btn.rect;

  Color fill;
  Color fg;
  Color stroke = p.stroke_control;

  // Accent / Standard 的底色都是**不透明**的，原先那套「悬停就加 alpha」在这里等于完全没
  // 反馈（alpha 早就是 255，加到溢出被截断）—— 「蓝灰按钮悬停看不出来」就是这么来的。
  // 改为按主题调亮度：暗色往白靠（底色提亮），亮色往黑靠（亮色下往白靠会直接糊进白色卡片，
  // 按钮边界消失，比「不变化」还糟）。百分比是相对剩余空间的混合比例，见 shade。
  const int step = (state == BtnState::Hover)   ? (dark ? 14 : 12)
                   : (state == BtnState::Press) ? (dark ? 26 : 22)
                                                : 0;
  const auto shade = [&](Color base) {
    if (step == 0) return base;
    const float t = static_cast<float>(step) / 100.0f;
    const int to = dark ? 255 : 0;
    const auto move = [&](uint8_t v) {
      const int src = static_cast<int>(v);
      return static_cast<uint8_t>(src + static_cast<int>((to - src) * t));
    };
    return Color(move(base.r), move(base.g), move(base.b), base.a);
  };

  switch (btn.style) {
    case BtnStyle::Accent:
      fill = p.accent;
      fg = p.text_on_accent;
      break;
    case BtnStyle::Standard:
      fill = p.control_alt;
      fg = p.text_primary;
      break;
    case BtnStyle::Subtle:
      // 半透明叠层：底色本身是透明的，状态色就是「叠层色」，不参与上面的亮度调整。
      fill = (state == BtnState::Hover) ? p.control_hover
             : (state == BtnState::Press) ? p.control_press
                                          : Color(0, 0, 0, 0);
      fg = p.text_primary;
      stroke = Color(0, 0, 0, 0);
      break;
    case BtnStyle::Danger:
      // 危险按钮有专门的 hover 底色（danger_fill → danger_fill_hover），同样不叠加亮度。
      fill = (state == BtnState::Hover || state == BtnState::Press) ? p.danger_fill_hover
                                                                   : p.danger_fill;
      fg = Color(255, 255, 255);
      stroke = p.danger_fill;
      break;
  }
  // Accent / Standard 参与亮度调整。Accent 的描边与底色同色，跟着一起变，否则悬停时
  // 会留下一圈「底色原色」的细边。
  if (btn.style == BtnStyle::Accent || btn.style == BtnStyle::Standard) {
    fill = shade(fill);
    if (btn.style == BtnStyle::Accent) stroke = fill;
  }

  if (state == BtnState::Disabled) {
    fill = p.control_alt;
    fg = p.text_disabled;
    stroke = p.stroke_control;
  }

  if (fill.a > 0) fill_rounded(g_, r, fill, 4.0f);
  if (stroke.a > 0) stroke_rounded(g_, r, stroke, 4.0f, 1.0f);

  // 图标 + 文本组合布局。
  // 图标与文本之间的 6px 间距只在**两者都有**时计入：纯图标按钮（3.15.0 起唤醒页的
  // 「选择时刻」就是 30×30 的纯图标钮）带上这 6px 会把图标整体推右 3px，居中失效。
  float text_w = measure_text(btn.text, 0);
  float icon_size = 16.0f;
  float gap = (btn.icon && !btn.text.empty()) ? 6.0f : 0.0f;
  float total = (btn.icon ? icon_size : 0) + gap + text_w;
  float cx = r.x + (r.w - total) / 2.0f;
  float cy = r.y + r.h / 2.0f;
  if (btn.icon) {
    draw_icon(gfx_, btn.icon, cx + icon_size / 2, cy, icon_size, fg);
    cx += icon_size + gap;
  }
  draw_text(gfx_, btn.text, cx, r.y, 0, fg, true, r.h);
}

// ───────────────────────── 徽章 ─────────────────────────

void draw_chip(void* gfx_, const RectF& r, const Chip& chip) {
  Graphics* g_ = g(gfx_);
  const Palette& p = pal();
  fill_rounded(g_, r, p.tone_soft(chip.tone), r.h / 2.0f);
  float pad = 10.0f;
  float cx = r.x + pad;
  if (chip.dot) {
    fill_rounded(g_, RectF(cx, r.y + r.h / 2 - 3, 6, 6), p.tone_fg(chip.tone), 3);
    cx += 10;
  }
  draw_text(gfx_, chip.text, cx, r.y, 5, p.tone_fg(chip.tone), true, r.h);
}

// ───────────────────────── InfoBar ─────────────────────────

void draw_info_bar(void* gfx_, const InfoBar& bar) {
  Graphics* g_ = g(gfx_);
  const Palette& p = pal();
  RectF r = bar.rect;
  fill_rounded(g_, r, p.tone_soft(bar.tone), 4.0f);
  // 左侧语义竖条
  fill_rounded(g_, RectF(r.x, r.y, 3, r.h), p.tone_fg(bar.tone), 1.5f);

  float icon_size = 18.0f;
  float cx = r.x + 14;
  float cy = r.y + r.h / 2;
  const char* icon = icons::INFO;
  if (bar.tone == Tone::Caution) icon = icons::WARNING;
  if (bar.tone == Tone::Danger) icon = icons::ICON_ERROR;
  if (bar.tone == Tone::Success) icon = icons::CHECK;
  draw_icon(gfx_, icon, cx + icon_size / 2, cy, icon_size, p.tone_fg(bar.tone));
  cx += icon_size + 10;

  if (bar.desc.empty()) {
    draw_text(gfx_, bar.title, cx, r.y, 0, p.text_primary, true, r.h);
  } else {
    draw_text(gfx_, bar.title, cx, r.y + 8, 0, p.text_primary);
    draw_text(gfx_, bar.desc, cx, r.y + 26, 5, p.text_secondary);
  }

  if (bar.closable) {
    // 关闭按钮悬停底色（与导航项同一套 control_hover）：这个 X 原先既小又没有反馈，
    // 是典型的「隐形可点」——用户找不到它，点到了也不知道。
    if (bar.close_hover) {
      const float cxx = bar.close_rect.x + bar.close_rect.w / 2;
      const float cyy = bar.close_rect.y + bar.close_rect.h / 2;
      fill_rounded_safe(gfx_, RectF(cxx - 12, cyy - 12, 24, 24), p.control_hover, 4);
    }
    draw_icon(gfx_, icons::CLOSE, bar.close_rect.x + bar.close_rect.w / 2,
              r.y + r.h / 2, 14, p.text_tertiary);
  }
}

// ───────────────────────── 分段选择 ─────────────────────────

void draw_segmented(void* gfx_, const Segmented& seg) {
  Graphics* g_ = g(gfx_);
  const Palette& p = pal();
  fill_rounded(g_, seg.rect, p.control_alt, 4.0f);
  float n = static_cast<float>(seg.items.size());
  if (n <= 0) return;
  float seg_w = seg.rect.w / n;
  // 悬停格：只给「未选中」的格子叠色 —— 选中格已经是当前值，再叠一层反而分不清
  // 「我悬停的」和「已选中的」这两件事。
  if (seg.hover >= 0 && seg.hover < static_cast<int>(seg.items.size()) &&
      seg.hover != seg.selected) {
    fill_rounded(g_, RectF(seg.rect.x + seg.hover * seg_w, seg.rect.y, seg_w, seg.rect.h),
                 p.control_hover, 4.0f);
  }
  RectF sel(seg.rect.x + seg.selected * seg_w, seg.rect.y, seg_w, seg.rect.h);
  fill_rounded(g_, sel, p.surface_card, 4.0f);
  stroke_rounded(g_, sel, p.stroke_control, 4.0f, 1.0f);
  for (size_t i = 0; i < seg.items.size(); ++i) {
    const Color& c = (static_cast<int>(i) == seg.selected) ? p.text_primary : p.text_secondary;
    float tw = measure_text(seg.items[i], 0);
    draw_text(gfx_, seg.items[i], seg.rect.x + i * seg_w + (seg_w - tw) / 2, seg.rect.y, 0, c,
              true, seg.rect.h);
  }
}

// ───────────────────────── 滑块 ─────────────────────────

void draw_slider(void* gfx_, const Slider& s, BtnState state) {
  const Palette& p = pal();
  if (!s.enabled) state = BtnState::Disabled;

  // 轨道几何与拖拽换算共用 slider_math，页面侧把同一结果存进 UiState 供鼠标事件使用，
  // 因此「画在哪」与「点在哪」永远一致（不会出现手柄与命中错位）。
  const auto t = slider_math::track_geometry(s.rect.x, s.rect.y, s.rect.w, s.rect.h,
                                             kSliderTrackH, kSliderHandleSize);

  fill_rounded_safe(gfx_, RectF(t.x, t.y, t.w, t.h), p.control_alt, t.h / 2.0f);

  const float ratio = slider_math::ratio_of(s.value, s.min, s.max);
  const float cx = slider_math::handle_center_x(t.x, t.w, ratio);
  const float cy = t.y + t.h / 2.0f;

  // 悬停/按下把 RGB 往白靠（brighten 见文件顶部匿名命名空间）。
  Color fill = s.enabled ? p.accent : p.text_disabled;
  if (state == BtnState::Hover) fill = brighten(fill, 24);
  else if (state == BtnState::Press) fill = brighten(fill, 40);

  // 已填充段一直画到手柄圆心，视觉上由手柄把轨道「切断」。
  if (cx > t.x) {
    fill_rounded_safe(gfx_, RectF(t.x, t.y, cx - t.x, t.h), fill, t.h / 2.0f);
  }

  // 手柄 = 外圈（卡片底 + accent 描边）+ 内芯 accent 圆点。
  // 内芯恒定存在：无论 surface_card 与轨道底在亮/暗主题下多接近，手柄都不会糊在轨道里。
  const float r = kSliderHandleSize / 2.0f;
  const RectF outer(cx - r, cy - r, kSliderHandleSize, kSliderHandleSize);
  const float stroke_w = (state == BtnState::Hover || state == BtnState::Press) ? 2.5f : 2.0f;
  fill_rounded_safe(gfx_, outer, s.enabled ? p.surface_card : p.control_alt, r);
  draw_rounded_stroke(gfx_, outer, fill, r, stroke_w);

  if (s.enabled) {
    const float dot = s.dragging ? 10.0f : 8.0f;
    fill_rounded_safe(gfx_, RectF(cx - dot / 2, cy - dot / 2, dot, dot), fill, dot / 2);
  }
}

// ───────────────────────── 三频段幅度条（声音锁） ─────────────────────────

void draw_band_meter(void* gfx_, const BandMeter& meter) {
  const Palette& p = pal();

  const float line_w = meter.dragging ? sound_lock_math::kLimitLineW + 1.0f
                                      : sound_lock_math::kLimitLineW;
  for (int i = 0; i < kBandMeterCount; ++i) {
    const RectF bar = meter.bars[i];
    if (!(bar.w > 0.0f) || !(bar.h > 0.0f)) continue;

    const float radius = std::min(bar.h * 0.5f, 4.0f);
    fill_rounded_safe(gfx_, bar, p.meter_track, radius);
    if (meter.enabled) {
      float percent = meter.values[i];
      if (!(percent == percent)) percent = 0.0f;  // NaN 防御：脏数据不该让整条消失
      percent = std::clamp(percent, 0.0f, 100.0f);
      if (percent > 0.0f) {
        // 至少画 1px：幅度只有 1%~2% 时按比例算出来的宽度不足一个像素，
        // 会变成「有声音但条完全不亮」，看起来像没工作。
        const float fill_w = std::max(1.0f, bar.w * percent / 100.0f);
        const float fill_radius = std::min(radius, fill_w * 0.5f);
        fill_rounded_safe(gfx_, RectF(bar.x, bar.y, fill_w, bar.h), meter_fill_color(percent),
                          fill_radius);
      }
    }

    // 门限红线：每条**按自己的尺度**定位（各条的 80% 在同一比例上），上下各探出 3px
    // 让它视觉上「贯穿这条」。换算走 sound_lock_math::limit_line_x —— 与拖动换算同源。
    const float line_x = sound_lock_math::limit_line_x(bar.x, bar.w, meter.limit_percent);
    const RectF line(line_x - line_w * 0.5f, bar.y - 3.0f, line_w, bar.h + 6.0f);
    fill_rounded_safe(gfx_, line, meter.enabled ? p.limit_line : p.text_disabled, line_w * 0.5f);
  }
}

// ───────────────────────── 开关 ─────────────────────────

void draw_switch(void* gfx_, const Switch& sw, BtnState state) {
  const Palette& p = pal();
  if (!sw.enabled) state = BtnState::Disabled;

  RectF track = sw.rect;
  // 调用方给的是命中/摆放矩形，这里按标准尺寸收口：避免某页把轨道摆成 40×20 以外的
  // 尺寸后圆点跑出轨道（圆点位置是按 40×20 推的）。
  track.w = kSwitchTrackW;
  track.h = kSwitchTrackH;

  const float radius = track.h / 2.0f;
  // 开态 = accent 实心底（hover/press 提亮，与滑块同一套反馈）；关态/禁用 = control_alt 底。
  Color track_fill = (sw.enabled && sw.on) ? p.accent : p.control_alt;
  if (state == BtnState::Hover) track_fill = brighten(track_fill, 24);
  else if (state == BtnState::Press) track_fill = brighten(track_fill, 40);
  fill_rounded_safe(gfx_, track, track_fill, radius);

  // 关态再叠一层主题自带的半透明 hover/press：刻意不用 brighten —— 暗色下 #333 提亮有效，
  // 但亮色下 #F0F0F0 提亮到 #FFF 几乎看不出来；control_hover / control_press 是半透明层，
  // 叠上去在深浅两套主题里都有等量反馈。
  if (sw.enabled && !sw.on) {
    if (state == BtnState::Hover) {
      fill_rounded_safe(gfx_, track, p.control_hover, radius);
    } else if (state == BtnState::Press) {
      fill_rounded_safe(gfx_, track, p.control_press, radius);
    }
  }

  // 圆点：关 = 靠左，开 = 靠右，两端各内缩 2px。
  constexpr float kKnob = 16.0f;
  constexpr float kInset = 2.0f;
  const float knob_x = sw.on ? track.x + track.w - kInset - kKnob : track.x + kInset;
  // 禁用态圆点降为 text_disabled：纯白在亮色主题的浅灰轨道上会「消失」，
  // 用主题禁用色则深浅两套都能看出这是一颗停住的圆点。
  const Color knob_fill = sw.enabled ? Color(255, 255, 255) : p.text_disabled;
  fill_rounded_safe(gfx_, RectF(knob_x, track.y + kInset, kKnob, kKnob), knob_fill,
                    kKnob / 2.0f);
}

// ───────────────────────── 图标 ─────────────────────────

namespace {

// ── 图标光学尺寸归一化 ───────────────────────────────────────────────
// 这套 path 是从多个图标库逐个搬过来的（Fluent / Bytesize / Circum / Glyphs /
// EI …），各家画布留白习惯不同。实测「最长边占 20×20 viewBox 的比例」在
// 62.5% ~ 100% 之间摆动（中位数 78.1%），并排出现时大小差非常刺眼：操作栏里
// 「关闭」的 X 占 87.5%，而它右边的「删除」垃圾桶只占 66.7%，看上去 X 重一倍；
// CLOCK 更是顶满 0..20，一点余量都不留。
// 这里在渲染前统一归一到中位数，绝大多数字形保持不变，只收拢两端的离群值。
constexpr float kIconOpticalSize = 15.6f;  // 最长边目标：78% × 20

// 两端留余量，避免个别图标的包围盒被过度放大或压缩。
constexpr float kIconScaleMin = 0.70f;
constexpr float kIconScaleMax = 1.45f;

// 「小」且「偏」是刻意设计的字形（插入符 / 下拉箭头），不参与归一化。
bool keep_native_layout(const char* path_d) {
  return std::strcmp(path_d, icons::CHEVRON) == 0 ||
         std::strcmp(path_d, icons::DOWN) == 0;
}

// 整组折线等比缩放 + 平移，使「最长边 = kIconOpticalSize、包围盒中心 = viewBox 中心」。
// 只动坐标、不动描边：描边宽度本来就是 viewBox 单位，随 size 等比放大，
// 因此缩放路径不会改变线宽，整套图标的线宽依旧一致。
void normalize_optical_size(std::vector<std::vector<std::pair<float, float>>>& polys) {
  bool has = false;
  float min_x = 0.0f, min_y = 0.0f, max_x = 0.0f, max_y = 0.0f;
  for (const auto& poly : polys) {
    for (const auto& pt : poly) {
      if (!has) {
        min_x = max_x = pt.first;
        min_y = max_y = pt.second;
        has = true;
      } else {
        min_x = std::min(min_x, pt.first);
        max_x = std::max(max_x, pt.first);
        min_y = std::min(min_y, pt.second);
        max_y = std::max(max_y, pt.second);
      }
    }
  }
  if (!has) return;
  const float longest = std::max(max_x - min_x, max_y - min_y);
  if (longest <= 0.0f) return;
  const float k = std::clamp(kIconOpticalSize / longest, kIconScaleMin, kIconScaleMax);
  const float bx = (min_x + max_x) * 0.5f;
  const float by = (min_y + max_y) * 0.5f;
  constexpr float kViewCenter = 10.0f;
  for (auto& poly : polys) {
    for (auto& pt : poly) {
      pt.first = kViewCenter + (pt.first - bx) * k;
      pt.second = kViewCenter + (pt.second - by) * k;
    }
  }
}

}  // namespace

// 图标几何缓存：path_d 来自 icons.h 的字符串字面量（地址稳定），按地址缓存即可。
// 原本每帧每个图标都重新解析一遍 SVG path，纯属浪费；缓存后仅在首次遇到某图标时
// 解析 + 归一化一次。缓存内容是普通 std::vector（非 GDI+ 对象），退出阶段随
// 静态 map 析构无风险。
const std::vector<std::vector<std::pair<float, float>>>& cached_polys(
    const char* path_d) {
  using PolyList = std::vector<std::vector<std::pair<float, float>>>;
  static std::unordered_map<const char*, std::shared_ptr<PolyList>> cache;
  auto it = cache.find(path_d);
  if (it != cache.end()) return *it->second;
  auto p = std::make_shared<PolyList>(icons::parse(path_d));
  if (!keep_native_layout(path_d)) normalize_optical_size(*p);
  auto& slot = cache[path_d];
  slot = p;
  return *p;
}

// 设置齿轮：内圈实心圆 + 外圈 8 段虚线圆。
// path 子集（M/L/H/V/A/Z）没有 dash 指令，虚线外圈写不出来，只能单独绘制。
// 几何参数与 Rust 版 icons.rs::paint_gear、design 原型 i-settings 逐项对齐
// （20×20 viewBox）：内圆 r=2.5，外圈 r=6.3，8 段各占 45° 的 58%。
void draw_gear(void* gfx_, float cx, float cy, float size, const Color& color,
               float stroke) {
  Graphics* g_ = g(gfx_);
  const float s = size / 20.0f;
  Gdiplus::Pen pen(to_gp(color), std::max(0.75f, stroke * s));
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  pen.SetStartCap(Gdiplus::LineCapRound);
  pen.SetEndCap(Gdiplus::LineCapRound);

  const float r_in = 2.5f * s;
  g_->DrawEllipse(&pen, cx - r_in, cy - r_in, r_in * 2.0f, r_in * 2.0f);

  const float r_out = 6.3f * s;
  const float step = 3.14159265358979f / 4.0f;  // 45°
  constexpr int kSeg = 6;                       // 7 个采样点，与 Rust 版一致
  for (int k = 0; k < 8; ++k) {
    const float a0 = static_cast<float>(k) * step;
    const float sweep = step * 0.58f;
    Gdiplus::PointF pts[kSeg + 1];
    for (int t = 0; t <= kSeg; ++t) {
      const float a = a0 + sweep * (static_cast<float>(t) / kSeg);
      pts[t] = Gdiplus::PointF(cx + r_out * std::cos(a), cy + r_out * std::sin(a));
    }
    g_->DrawLines(&pen, pts, kSeg + 1);
  }
}

void draw_icon(void* gfx_, const char* path_d, float cx, float cy, float size,
               const Color& color, float stroke) {
  Graphics* g_ = g(gfx_);
  if (!path_d) return;
  // 设置齿轮是哨兵而非 path，按内容比较（调用方写了字面量也能命中）。
  if (std::strcmp(path_d, icons::SETTINGS_SPECIAL) == 0) {
    draw_gear(gfx_, cx, cy, size, color, stroke);
    return;
  }
  const float VIEW = 20.0f;
  float s = size / VIEW;
  float org_x = cx - size / 2.0f;
  float org_y = cy - size / 2.0f;

  const auto& polys = cached_polys(path_d);
  Gdiplus::Pen pen(to_gp(color), std::max(0.75f, stroke * s));
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  pen.SetStartCap(Gdiplus::LineCapRound);
  pen.SetEndCap(Gdiplus::LineCapRound);
  for (const auto& poly : polys) {
    if (poly.size() < 2) continue;
    std::vector<Gdiplus::PointF> pts;
    pts.reserve(poly.size());
    for (const auto& pt : poly) {
      pts.push_back(Gdiplus::PointF(org_x + pt.first * s, org_y + pt.second * s));
    }
    g_->DrawLines(&pen, pts.data(), static_cast<INT>(pts.size()));
  }
}

}  // namespace gui
