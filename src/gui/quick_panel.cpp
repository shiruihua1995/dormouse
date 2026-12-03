// 托盘右键快捷控制面板实现。模块职责与线程契约见 quick_panel.h。
//
// 绘制复用主窗口那一套（FrameContext / widgets / slider_math），因此观感与显示页逐参数一致；
// 差别只有三点：
//   1) 面板是**第二个窗口**，命中表、hover、拖拽状态都必须自成一套（不能借用主窗口的
//      UiState::hover_id 与 g_hits）；hover 通过 FrameContext::set_hover_id 覆盖给复用控件。
//   2) 面板的底色与圆角由窗口区域（SetWindowRgn）裁出来，不再是整窗 BitBlt 背景。
//   3) 面板是瞬态浮层：失去激活就收起，跨屏 DPI 变化直接收起（下次右键按新 DPI 重算）。
#include "gui/quick_panel.h"

#include <string>

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>  // IStream：gdiplus 头依赖它（与 window.cpp 同一处理）

#include "gdiplus_compat.h"

#include "gui/commands.h"
#include "gui/dpi.h"
#include "gui/frame_context.h"
#include "gui/icons.h"
#include "gui/pages.h"
#include "gui/quick_panel_math.h"
#include "gui/slider_math.h"
#include "gui/tray.h"
#include "gui/widgets.h"
#include "sound_lock.h"
#include "sound_lock_math.h"

namespace gui {
namespace quick_panel {

namespace {

using namespace gui::quick_panel_math;

constexpr wchar_t kPanelClass[] = L"hibernate_ctl_quick_panel";
constexpr float kPanelRadius = 10.0f;  // 浮层圆角（比卡片 8 略大，视觉上更像浮层）
constexpr float kMoreBtnW = 76.0f;
constexpr float kMuteLabelGap = 8.0f;

// 面板自己的拖拽状态。与主窗口的 g_drag 平行、互不相干：两个窗口可能同时存在
// （主窗口开着显示页 + 托盘浮层），共用一个拖拽态会让「在浮层拖、主窗口跟着变」。
struct DragState {
  bool active = false;
  Cmd id = CMD_NONE;
  int value = 0;  // 拖动中的本地数值：拖动期间只改它，松手才下发（DDC/WMI 有速率限制）
};

struct PanelState {
  HWND hwnd = nullptr;
  UiState* st = nullptr;  // 指向全局 g_ui，进程生命周期内稳定
  bool visible = false;
  bool mouse_tracked = false;
  bool menu_action_taken = false;  // 「更多 ⋯」菜单里确实选了条目 → 选完收起面板
  Cmd hover = CMD_NONE;
  DragState drag;

  // 面板自己的命中表：每帧重建、反向遍历（与主窗口同一约定）。
  HitRegistry hits;

  // 本帧绘制产物：滑块轨迹矩形（拖拽换算用，与显示页同一约定）。
  float volume_track_x = 0, volume_track_w = 0;
  float bright_track_x[kMaxBrightnessRows] = {};
  float bright_track_w[kMaxBrightnessRows] = {};
  // 声音锁门限的轨迹：三条频段行的条 x/w 完全相同，一份就够（拖任意一行都按同一把尺）。
  float meter_track_x = 0, meter_track_w = 0;

  // 双缓冲（容量只增，与主窗口 on_paint 同策略）。
  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  HBITMAP mem_bmp_old = nullptr;
  int mem_w = 0, mem_h = 0;
  // 已应用过的窗口区域尺寸：SetWindowRgn 不回收旧 HRGN，只在尺寸变化时才重建，
  // 避免每次弹出都泄漏一个区域对象。
  int region_w = 0, region_h = 0;
};

PanelState g;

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

// ───────────────────────── 数值：显示值 / 拖拽换算 ─────────────────────────

// 拖动中的那条滑块显示本地值（否则会随设备真值回来跳一下）；松手之后由 ui_state.h 的
// display_*_shown 接着兜住「已下发、结果未回」那一段。取值三级优先：拖动值 → 在途意图
// → 设备真值，且与显示页共用同一份判断（两处各写一份迟早漂移，历史上的抽搐正是
// 「拖动期间有保护、松手后没有」）。
int volume_shown() {
  if (g.st && g.drag.active &&
      quick_panel_slot_of(static_cast<int>(g.drag.id)) == kQuickPanelSlotVolumeSlider) {
    return g.drag.value;
  }
  return g.st ? display_volume_shown(g.st->display) : 0;
}

int brightness_shown(int row) {
  if (!g.st) return 0;
  if (g.drag.active) {
    const int slot = quick_panel_slot_of(static_cast<int>(g.drag.id));
    if (is_quick_panel_brightness_slot(slot) && quick_panel_brightness_row_of(slot) == row) {
      return g.drag.value;
    }
  }
  if (row < 0 || row >= static_cast<int>(g.st->display.monitors.size())) return 0;
  // 松手后到逐屏真值更新之间（DDC/WMI 写入结果要数百毫秒）显示在途目标值，
  // 少了这一步这一行就会「先跳回旧值、结果回来再跳到新值」。
  // 返回值是**界面百分比**（0~100）而不是设备原始档位：0~255 位宽的屏由
  // display::brightness_percent 统一换算，滑块与读数才不会显示成 128%。
  const int percent = display_brightness_row_shown(
      g.st->display, g.st->display.monitors[static_cast<size_t>(row)]);
  return percent < 0 ? 0 : percent;  // 读不到亮度（不支持）时滑块显示 0，但整行是禁用态
}

// ───────────────────────── 状态文案 / 面板应有布局 ─────────────────────────

// 状态文案分两类，这是「卡片贴着任务栏、又不跳版」的关键：
//   footer = true  —— 需要一整行的文案（失败原因、屏数溢出提示），画在按钮行下方，
//                     会让面板变高；变高时底边不动、顶边上移（见 sync_size 的贴底语义）。
//   footer = false —— 瞬时提示（读取中 / 已取消息屏），画在标题行右侧、紧贴「更多 ⋯」，
//                     **不占高度**。这类提示每开一次面板就出现一次，若让它们撑高卡片，
//                     用户会看到卡片「先长出来再缩回去」，正是历史上被反复投诉的跳动。
struct PanelStatus {
  std::string text;
  Color color;
  bool footer = false;
};

PanelStatus resolve_status(const DisplayPageState& dp, int rows, int64_t now) {
  const Palette& p = current_palette();
  PanelStatus s;
  if (!dp.error.empty()) {
    // 失败原因必须完整、醒目：占页脚一整行。
    s.text = dp.error;
    s.color = p.danger;
    s.footer = true;
  } else if (const int count = static_cast<int>(dp.monitors.size()); count > rows) {
    // 屏数溢出是持续状态（多于 4 块屏一直存在）：也占一整行，否则标题行的短位放不下。
    s.text = "另有 " + std::to_string(count - rows) + " 块屏未列出（显示页可逐屏调整）";
    s.color = p.text_tertiary;
    s.footer = true;
  } else if (!dp.monitor_off_pending && monitor_off_hint_active(dp, now)) {
    // 息屏倒计时本身不在这里重复（按钮就地写着「N 秒后息屏…」），只提示「已取消息屏」这种
    // 一次性结果 —— 它短，放标题行右侧正合适。
    s.text = monitor_off_hint(dp, now);
    s.color = p.success;
  } else if (dp.refreshing) {
    s.text = "读取中…";
    s.color = p.text_tertiary;
  }
  return s;
}

// 本帧的面板几何 + 状态文案。窗口尺寸、缓存清空与绘制必须共用这一个入口：
// 面板高度取决于「屏数 + 有没有页脚文案」，任何一处自行算高度都会造成文案被窗口裁掉
// （窗口按无文案算）或底部留出空白（窗口按有文案算）。
struct PanelLayout {
  PanelMetrics m;
  PanelStatus status;
};

PanelLayout panel_layout(const DisplayPageState& dp, int64_t now) {
  const int count = static_cast<int>(dp.monitors.size());
  PanelLayout lay;
  lay.status = resolve_status(dp, brightness_rows(count), now);
  lay.m = metrics(count, lay.status.footer && !lay.status.text.empty(), dp.sound_lock_on);
  return lay;
}

// 把鼠标逻辑 x 换算成 0~100（越界钳制）。轨迹矩形取自上一帧绘制产物，因此
// 「画在哪」与「拖到哪」永远同源。
void update_drag_from_cursor(float logical_x) {
  if (!g.drag.active) return;
  const int slot = quick_panel_slot_of(static_cast<int>(g.drag.id));
  float track_x = 0, track_w = 0;
  if (slot == kQuickPanelSlotVolumeSlider) {
    track_x = g.volume_track_x;
    track_w = g.volume_track_w;
  } else if (slot == kQuickPanelSlotSoundLockLimit) {
    // 门限是本地设置（不是一个要发消息去读的设备值）：拖动期间直接写生效原子量，
    // 音频线程下一拍就读到，手感与「即时生效」一致；松手才落盘（见 commit_drag）。
    if (!(g.meter_track_w > 0.0f)) return;  // 条还没画过：不拿空轨迹换算
    const int limit =
        sound_lock_math::limit_percent_from_x(logical_x, g.meter_track_x, g.meter_track_w);
    g.drag.value = limit;
    sound_lock::set_limit_percent(limit);
    if (g.st) g.st->display.sound_lock_limit = limit;
    return;
  } else if (is_quick_panel_brightness_slot(slot)) {
    const int row = quick_panel_brightness_row_of(slot);
    if (row >= 0 && row < kMaxBrightnessRows) {
      track_x = g.bright_track_x[row];
      track_w = g.bright_track_w[row];
    }
  }
  const float value = slider_math::value_from_x(logical_x, track_x, track_w, 0.0f, 100.0f);
  g.drag.value = static_cast<int>(value + 0.5f);
}

// 松手：释放捕获并把本地数值真正下发给设备（一次，而不是拖动期间每帧一次）。
void commit_drag() {
  if (!g.drag.active) return;
  const Cmd id = g.drag.id;
  const int value = g.drag.value;
  if (g.hwnd && GetCapture() == g.hwnd) ReleaseCapture();
  g.drag = DragState{};
  if (g.st) {
    const int slot = quick_panel_slot_of(static_cast<int>(id));
    if (slot == kQuickPanelSlotVolumeSlider) {
      g.st->display.volume = value;  // commit_display_volume 读的就是这个字段
      commit_display_volume(*g.st);
    } else if (is_quick_panel_brightness_slot(slot)) {
      const int row = quick_panel_brightness_row_of(slot);
      if (row >= 0 && row < static_cast<int>(g.st->display.monitors.size())) {
        commit_display_brightness_for(*g.st, g.st->display.monitors[static_cast<size_t>(row)].index,
                                      value);
      }
    } else if (slot == kQuickPanelSlotSoundLockLimit) {
      // 拖动期间已经实时生效（update_drag_from_cursor 直接写了原子量），
      // 松手只补一次「规范化 + 防抖落盘」。
      commit_display_sound_lock_limit(*g.st);
    }
  }
  invalidate();
}

// ───────────────────────── 绘制 ─────────────────────────

// 画一条滑块并登记命中，同时把轨迹矩形回写给调用方（拖拽换算用）。
// 面板里音量与逐屏亮度共用这一份，避免两处各写一遍几何。
void draw_panel_slider(FrameContext& fc, void* gfx, const Box& box, int value, bool enabled,
                       bool dragging, Cmd cmd, float& track_x_out, float& track_w_out) {
  Slider slider;
  slider.value = static_cast<float>(value);
  slider.enabled = enabled;
  slider.dragging = dragging;
  slider.rect = to_rect(box);
  if (!enabled) {
    track_x_out = 0;
    track_w_out = 0;
    draw_slider(gfx, slider, BtnState::Disabled);
    return;
  }
  fc.register_hit(slider.rect, cmd);
  const auto track = slider_math::track_geometry(slider.rect.x, slider.rect.y, slider.rect.w,
                                                slider.rect.h, kSliderTrackH, kSliderHandleSize);
  track_x_out = track.x;
  track_w_out = track.w;
  const BtnState state = fc.hover_id() == cmd
                             ? (dragging ? BtnState::Press : BtnState::Hover)
                             : BtnState::Normal;
  draw_slider(gfx, slider, state);
}

// 右端读数：右对齐到读数列右缘，数字宽度变化时不推动滑块。
void draw_readout(void* gfx, const Box& box, const std::string& text, bool enabled,
                  const Palette& p) {
  const float w = measure_text(text, 0);
  draw_text(gfx, text, box.x + box.w - w, box.y, 0,
            enabled ? p.text_primary : p.text_disabled, true, box.h);
}

void render(Gdiplus::Graphics& gfx, int W, int H) {
  if (!g.st) return;
  UiState& st = *g.st;
  DisplayPageState& dp = st.display;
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
  // 与窗口尺寸（sync_size / show）共用同一份布局判定：面板高度含不含状态行由这里说了算。
  const PanelLayout lay = panel_layout(dp, now_ms());
  const PanelMetrics& m = lay.m;

  Layout layout;  // 面板没有侧栏与滚动：整块客户区就是一个内容区
  layout.w = lw;
  layout.h = lh;
  g.hits.clear();
  FrameContext fc(&gfx, nullptr, st, g.hits, layout, lw, lh);
  fc.set_hover_id(g.hover);

  // 面板底：卡片色 + 1px 描边。0.5 偏移让 1px 描边落在物理像素内（与 draw_card 的用法一致）。
  draw_card(&gfx, RectF(0.5f, 0.5f, lw - 1.0f, lh - 1.0f), kPanelRadius);

  // ── 1. 标题行 + 「更多 ⋯」 + 瞬时状态 ──
  draw_text(&gfx, "快捷控制", m.content_x, m.title_y, 2, p.text_primary, true, kRowH);
  {
    const RectF more_rect = to_rect(more_button(m, kMoreBtnW));
    // 瞬时状态（读取中 / 已取消息屏）画在标题行右侧、紧贴「更多 ⋯」左边：短、次要、不占高度。
    // 它若撑高卡片，用户每开一次面板都会看到卡片长出来再缩回去；放这里则完全不影响布局。
    if (!lay.status.footer && !lay.status.text.empty()) {
      const float gap = kInnerGap;
      const float avail =
          more_rect.x - gap - (m.content_x + measure_text("快捷控制", 2) + gap);
      if (avail > 0) {
        const std::string text = ellipsize(lay.status.text, 5, avail);
        draw_text(&gfx, text, more_rect.x - gap - measure_text(text, 5), m.title_y, 5,
                  lay.status.color, true, kRowH);
      }
    }
    Button more;
    more.text = "更多 ⋯";
    more.style = BtnStyle::Subtle;
    more.rect = more_rect;
    draw_command_button(fc, more, quick_panel_cmd(kQuickPanelSlotMore));
  }

  // ── 2. 音量标签行：图标 + 「音量」 + 静音开关 ──
  const bool volume_ok = dp.volume_ok;
  draw_icon(&gfx, icons::VOLUME, m.content_x + 9, m.volume_label_y + kRowH * 0.5f, 18,
            volume_ok ? p.accent : p.text_disabled);
  draw_text(&gfx, "音量", m.content_x + 26, m.volume_label_y, 0, p.text_primary, true, kRowH);
  {
    Switch sw;
    sw.on = dp.muted;
    sw.enabled = volume_ok;
    sw.rect = to_rect(mute_switch(m, kSwitchTrackW, kSwitchTrackH));
    const Cmd mute_cmd = quick_panel_cmd(kQuickPanelSlotMute);
    const std::string label = dp.muted ? "已静音" : "静音";
    const float label_w = measure_text(label, 5);
    draw_text(&gfx, label, sw.rect.x - kMuteLabelGap - label_w, m.volume_label_y, 5,
              volume_ok ? p.text_secondary : p.text_disabled, true, kRowH);
    if (volume_ok) {
      // 「文字 + 开关」整块可点：只点 40×20 的开关太考验手速。
      fc.register_hit(RectF(sw.rect.x - kMuteLabelGap - label_w, m.volume_label_y,
                            label_w + kMuteLabelGap + sw.rect.w, kRowH),
                      mute_cmd);
      draw_switch(&gfx, sw, fc.hover_id() == mute_cmd ? BtnState::Hover : BtnState::Normal);
    } else {
      draw_switch(&gfx, sw, BtnState::Disabled);
    }
  }

  // ── 3. 音量滑块行 ──
  {
    const auto row = slider_row(m, m.volume_slider_y, false);
    const Cmd cmd = quick_panel_cmd(kQuickPanelSlotVolumeSlider);
    draw_panel_slider(fc, &gfx, row.slider, volume_shown(), volume_ok,
                      g.drag.active && g.drag.id == cmd, cmd, g.volume_track_x,
                      g.volume_track_w);
    draw_readout(&gfx, row.value, std::to_string(volume_shown()) + "%", volume_ok, p);
  }

  // ── 4. 声音锁：开关行常驻；开启后画三条平行幅度条 + 可拖门限红线 + 每条读数与状态 ──
  //
  // 位置刻意排在**主音量之后、屏幕亮度之前**：声音锁是音量的事，紧跟着音量才找得到。
  // 开关一开一关只推动它下面的亮度行与电源行，上面一行都不动。
  {
    const bool lock_on = dp.sound_lock_on;
    const float lock_y = m.sound_lock_y;
    draw_icon(&gfx, icons::SHIELD, m.content_x + 9, lock_y + kRowH * 0.5f, 18,
              lock_on ? p.accent : p.text_disabled);
    draw_text(&gfx, "声音锁", m.content_x + 26, lock_y, 0, p.text_primary, true, kRowH);
    {
      Switch sw;
      sw.on = lock_on;
      sw.enabled = true;
      sw.rect = to_rect(sound_lock_switch(m, kSwitchTrackW, kSwitchTrackH));
      const Cmd cmd = quick_panel_cmd(kQuickPanelSlotSoundLockToggle);
      const std::string label =
          lock_on ? ("限度 " + std::to_string(dp.sound_lock_limit) + "%") : std::string("已关闭");
      const float label_w = measure_text(label, 5);
      draw_text(&gfx, label, sw.rect.x - kMuteLabelGap - label_w, lock_y, 5, p.text_secondary,
                true, kRowH);
      // 「文字 + 开关」整块可点（与音量行的静音开关同一约定）。
      fc.register_hit(RectF(sw.rect.x - kMuteLabelGap - label_w, lock_y,
                            label_w + kMuteLabelGap + sw.rect.w, kRowH),
                      cmd);
      draw_switch(&gfx, sw, fc.hover_id() == cmd ? BtnState::Hover : BtnState::Normal);
    }

    if (lock_on) {
      const SoundLockBoxes boxes = sound_lock_boxes(m);
      const Cmd limit_cmd = quick_panel_cmd(kQuickPanelSlotSoundLockLimit);
      BandMeter meter;
      meter.limit_percent = dp.sound_lock_limit;
      meter.enabled = dp.sound_lock_available;
      meter.dragging = g.drag.active && g.drag.id == limit_cmd;
      for (int i = 0; i < kSoundLockBandCount; ++i) {
        meter.bars[i] = to_rect(boxes.rows[i].bar);
        meter.values[i] = static_cast<float>(sound_lock::band_percent(dp.sound_lock_levels, i));
      }
      draw_band_meter(&gfx, meter);
      // 本帧绘制产物：门限拖拽换算用（三行同 x/w，一份即可）。
      g.meter_track_x = boxes.bar.x;
      g.meter_track_w = boxes.bar.w;
      // 拖动热区覆盖三条条所在的一列：在任意一行上按住都能拖门限。
      fc.register_hit(to_rect(boxes.limit_hit), limit_cmd);

      // 每条一行：「低频」+ 条 + 右端读数（与显示页同一套排布）。
      for (int i = 0; i < kSoundLockBandCount; ++i) {
        const SoundLockBandRow& row = boxes.rows[i];
        draw_text(&gfx, sound_lock_math::band_label(static_cast<sound_lock_math::Band>(i)),
                  row.label.x, row.label.y, 0, p.text_secondary, true, kSoundLockBandRowH);
        draw_readout(&gfx, row.value, std::to_string(sound_lock::band_percent(dp.sound_lock_levels, i)) + "%",
                     dp.sound_lock_available, p);
      }

      const bool warn = !dp.sound_lock_available ||
                        (dp.sound_lock_levels_seen && dp.sound_lock_levels.limiting);
      draw_text(&gfx, ellipsize(sound_lock_status_text(dp), 5, m.content_w), m.content_x,
                m.meter_status_y, 5, warn ? p.caution : p.text_tertiary, true, kSoundLockLineH);
    } else {
      g.meter_track_x = 0;
      g.meter_track_w = 0;
    }
  }

  // ── 5. 逐屏亮度：每块屏一行，拖哪一行调哪一块 ──
  const auto& monitors = dp.monitors;
  for (int i = 0; i < m.rows; ++i) {
    const float y = brightness_row_y(m, i);
    if (i >= static_cast<int>(monitors.size())) {
      // 兜底行（0 块屏）：占位说明，不注册任何命中。
      draw_text(&gfx, "未检测到显示器", m.content_x, y, 5, p.text_tertiary, true, kRowH);
      continue;
    }
    const auto& monitor = monitors[static_cast<size_t>(i)];
    const bool ok = display::is_brightness_supported(monitor);
    const auto row = slider_row(m, y, true);
    const std::string name =
        monitor.name.empty() ? ("显示器 " + std::to_string(i + 1)) : monitor.name;
    draw_text(&gfx, ellipsize(name, 5, row.label.w), row.label.x, y, 5,
              ok ? p.text_secondary : p.text_disabled, true, kRowH);

    const Cmd cmd = quick_panel_cmd(kQuickPanelSlotBrightnessBase + i);
    float& track_x = g.bright_track_x[i];
    float& track_w = g.bright_track_w[i];
    draw_panel_slider(fc, &gfx, row.slider, brightness_shown(i), ok,
                      g.drag.active && g.drag.id == cmd, cmd, track_x, track_w);
    draw_readout(&gfx, row.value, ok ? (std::to_string(brightness_shown(i)) + "%") : "不支持", ok,
                 p);
  }

  // ── 6. 电源行 ──
  {
    Button off;
    // 倒计时期间按钮就地变成倒计时文案并禁用：面板常驻托盘场景下没有别的反馈渠道
    // （Toast 画在主窗口上，而主窗口可能一直藏着）。
    const int remain = monitor_off_remaining_seconds(dp, now_ms());
    off.text = dp.monitor_off_pending ? (std::to_string(remain) + " 秒后息屏…") : "息屏";
    off.icon = icons::MOON;
    off.style = BtnStyle::Standard;
    off.enabled = !dp.monitor_off_pending;
    off.rect = to_rect(power_button(m, 0));
    draw_command_button(fc, off, quick_panel_cmd(kQuickPanelSlotMonitorOff));

    // 第二格：截图（3.23.0）。点击即按当前设置发起一次框选截图，面板自己先收起
    // （否则它会出现在截图里，也会挡住光标下的选区）。
    Button shot;
    shot.text = "截图";
    shot.icon = icons::SCREENSHOT;
    shot.style = BtnStyle::Standard;
    shot.tooltip = "按当前设置发起一次截图";
    shot.rect = to_rect(power_button(m, 1));
    draw_command_button(fc, shot, quick_panel_cmd(kQuickPanelSlotScreenshot));

    // 第三格是「退出软件」而不是「点亮显示器」：面板常态驻留托盘时，点亮入口与显示页
    // 完全重复（息屏后任意键鼠输入本就自动亮屏），而关机/退出才是这个位置真正的高频动作。
    Button quit;
    quit.text = "退出软件";
    quit.icon = icons::POWER;
    quit.style = BtnStyle::Standard;
    quit.rect = to_rect(power_button(m, 2));
    draw_command_button(fc, quit, quick_panel_cmd(kQuickPanelSlotQuit));
  }

  // ── 6. 页脚状态行：失败原因 / 屏数溢出提示（需要一整行的文案）──
  // 文案由 panel_layout 统一解析（它同时决定面板高度要不要含这一行）：这里只负责画。
  // 瞬时提示已在标题行就地画过，不占这一行、也不改高度。
  if (lay.status.footer && !lay.status.text.empty()) {
    draw_text(&gfx, ellipsize(lay.status.text, 5, m.content_w), m.content_x, m.status_y, 5,
              lay.status.color, true, kStatusH);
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

// ───────────────────────── 窗口与交互 ─────────────────────────

// 圆角：用窗口区域裁出圆角，而不是让 DWM 帮我们做（那需要 dwmapi，且只在 Win11 生效）。
void apply_region(HWND hwnd, int w, int h) {
  if (w == g.region_w && h == g.region_h) return;
  const int diameter = dpi::to_physical(kPanelRadius) * 2;
  HRGN region = CreateRoundRectRgn(0, 0, w + 1, h + 1, diameter, diameter);
  if (!region) return;
  SetWindowRgn(hwnd, region, TRUE);  // 成功后区域归系统所有，不能再持有该句柄
  g.region_w = w;
  g.region_h = h;
}

// 把窗口尺寸对齐到「当前屏数 + 当前是否有页脚文案」应有的高度，并保持贴底关系。
//
// 面板高度由 quick_panel_math::metrics **与页脚文案是否存在**共同决定，而窗口尺寸原先只在
// show() 时算过一次：只要可见期间屏数或页脚行占用发生变化，渲染想要的布局就会与窗口高度
// 不一致——超出窗口（与圆角区域）的部分被裁掉。真实触发路径有三条：
//   1) 进程内第一次右键时还没有任何逐屏数据（面板按 1 行占位建窗），真值回来后要画 N 行；
//   2) 热插拔显示器 / 远程会话切换；
//   3) 页脚文案的出现或消失（写入失败原因 / 屏数溢出提示）。
// 数据一到就由 handle_display_result（或 WM_TIMER 的息屏提示拍）调 invalidate() 触发这里；
// 尺寸没变时只是一次常数级比较，拖拽期间每帧调用也不会产生额外的窗口消息。
//
// **贴底语义**：托盘右键时面板被钳到工作区下沿（光标在任务栏里，任务栏不在工作区内），
// 也就是常态下「卡片底边正贴任务栏上沿」。尺寸变化必须沿用这个关系——若只保持顶边不动，
// 卡片一收高底边就往上跑，用户看到的是卡片从任务栏上沿「飘起来」（用户反馈的正是这个）。
// 因此：原来贴底的继续贴底（顶边随高度让位），没贴底的保持顶边、仅在越界时整体上移。
//
// metrics 的 with_status 不影响任何控件 y，所以无论哪种情形，滑块与按钮都不会横向漂移；
// 贴底时高度变化会让整列控件纵向让位，这是必要的（否则卡片会盖住任务栏）。
void sync_size() {
  if (!g.hwnd || !g.visible || !g.st) return;

  const PanelMetrics m = panel_layout(g.st->display, now_ms()).m;
  const int w = dpi::to_physical(m.width);
  const int h = dpi::to_physical(m.height);

  RECT client;
  if (!GetClientRect(g.hwnd, &client)) return;
  if (client.right == w && client.bottom == h) return;  // 尺寸没变：什么都不做

  RECT wr;
  if (!GetWindowRect(g.hwnd, &wr)) return;
  int x = wr.left, y = wr.top;
  // 变高变矮都不能跑出工作区：与 show() 同一套钳制（面板是瞬态浮层，跑到屏幕外就等于消失）。
  if (const HMONITOR monitor = MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST)) {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(monitor, &mi)) {
      const RECT& work = mi.rcWork;
      // wr 是变化前的窗口矩形（WS_POPUP 没有边框，窗口矩形即客户区矩形）。
      const bool was_flush_bottom = wr.bottom >= work.bottom;
      if (was_flush_bottom || y + h > work.bottom) y = work.bottom - h;
      if (x + w > work.right) x = work.right - w;
      if (x < work.left) x = work.left;
      if (y < work.top) y = work.top;
    }
  }
  // SWP_NOACTIVATE：不能抢焦点（失活会走 WM_ACTIVATE(WA_INACTIVE) 把面板收起）；
  // SWP_NOZORDER：保持 TOPMOST，别把面板弄到别的窗口后面。
  if (!SetWindowPos(g.hwnd, nullptr, x, y, w, h, SWP_NOACTIVATE | SWP_NOZORDER)) return;
  apply_region(g.hwnd, w, h);  // 圆角区域跟着新尺寸重建（内部按尺寸缓存，不会泄漏 HRGN）
}

void reset_interaction() {
  if (g.hwnd && GetCapture() == g.hwnd) ReleaseCapture();
  g.drag = DragState{};
  g.hover = CMD_NONE;
  g.mouse_tracked = false;
}

// 「更多 ⋯」：弹出与托盘右键同一份原生菜单。菜单命令以 WM_COMMAND 回到本窗口过程，
// 由 tray::dispatch_menu_command 派发到既有动作（不在菜单的消息循环里执行回调）。
void open_more_menu(HWND hwnd) {
  POINT pt;
  GetCursorPos(&pt);
  g.menu_action_taken = false;
  tray::popup_menu(hwnd, pt);
  // 选了条目就收起面板：例如「立即休眠」，面板继续浮着只会碍事（倒计时本身画在主窗口上）。
  if (g.menu_action_taken) hide();
}

void on_click(HWND hwnd, float lx, float ly) {
  const Cmd id = g.hits.hit_test(lx, ly);
  if (id == CMD_NONE) return;
  if (is_quick_panel_slider(static_cast<int>(id))) return;  // 滑块走 DOWN/MOVE/UP 拖拽路径
  if (id == quick_panel_cmd(kQuickPanelSlotMore)) {
    open_more_menu(hwnd);
    return;
  }
  if (!g.st) return;
  // 退出：先收起浮层再投递退出请求。真正的销毁在退出路径的 quick_panel::teardown()，
  // 但主窗口会在请求被处理时先行销毁，面板继续浮在前台会显得像程序卡住。
  if (id == quick_panel_cmd(kQuickPanelSlotQuit)) hide();
  // 截图（3.23.0）：必须先收起面板 —— 覆盖层要抓的是「面板之下」的桌面，
  // 而且面板本身是置顶窗口，留着会挡住选区与鼠标。
  if (id == quick_panel_cmd(kQuickPanelSlotScreenshot)) hide();
  on_quick_panel_command(id, *g.st);
  invalidate();
}

LRESULT CALLBACK panel_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;  // 双缓冲整幅重画，避免闪烁
    case WM_PAINT:
      paint(hwnd);
      return 0;
    case WM_ACTIVATE:
      // 点面板外任意处（或 Alt+Tab 切走）即收起。比 WM_KILLFOCUS 可靠：菜单、任务栏
      // 交互等场景都会先经过 WM_ACTIVATE(WA_INACTIVE)。
      if (LOWORD(wParam) == WA_INACTIVE && g.visible) hide();
      return 0;
    case WM_KEYDOWN:
      if (wParam == VK_ESCAPE) {
        hide();
        return 0;
      }
      break;
    case WM_COMMAND:
      // 「更多 ⋯」弹出的原生菜单命令（该菜单的 owner 是本窗口）。
      if (HIWORD(wParam) == 0 || HIWORD(wParam) == 1) {
        if (tray::dispatch_menu_command(LOWORD(wParam))) g.menu_action_taken = true;
        return 0;
      }
      break;
    case WM_MOUSEMOVE: {
      const float lx = dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam)));
      if (g.drag.active) {
        // 拖拽期间不更新 hover（鼠标滑出滑块就丢高亮），只改数值并重绘；下发延迟到松手。
        update_drag_from_cursor(lx);
        invalidate();
        return 0;
      }
      if (!g.mouse_tracked) {
        TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd, 0};
        if (TrackMouseEvent(&t)) g.mouse_tracked = true;
      }
      const Cmd hover =
          g.hits.hit_test(lx, dpi::to_logical(static_cast<int>(GET_Y_LPARAM(lParam))));
      if (hover != g.hover) {
        g.hover = hover;
        invalidate();
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      g.mouse_tracked = false;
      if (!g.drag.active && g.hover != CMD_NONE) {
        g.hover = CMD_NONE;
        invalidate();
      }
      return 0;
    case WM_LBUTTONDOWN: {
      const float lx = dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam)));
      const float ly = dpi::to_logical(static_cast<int>(GET_Y_LPARAM(lParam)));
      const Cmd id = g.hits.hit_test(lx, ly);
      if (!is_quick_panel_slider(static_cast<int>(id))) return 0;
      g.drag.active = true;
      g.drag.id = id;
      SetCapture(hwnd);
      g.hover = id;  // 拖拽期间保持高亮
      update_drag_from_cursor(lx);
      invalidate();
      return 0;
    }
    case WM_LBUTTONUP: {
      const float lx = dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam)));
      const float ly = dpi::to_logical(static_cast<int>(GET_Y_LPARAM(lParam)));
      if (g.drag.active) {
        update_drag_from_cursor(lx);  // 以松手位置为准
        commit_drag();
        return 0;
      }
      on_click(hwnd, lx, ly);
      return 0;
    }
    case WM_CAPTURECHANGED:
      // 捕获被抢（Alt+Tab、别的窗口弹模态、拖拽期间失活）：必须同步清掉拖拽态，
      // 否则下一次鼠标移动会继续按旧轨迹改数值。
      if (g.drag.active) {
        g.drag = DragState{};
        invalidate();
      }
      return 0;
    case WM_DPICHANGED:
      // 瞬态浮层不做跨屏迁移：直接收起，下次右键在新屏按新 DPI 重新算尺寸与位置。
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
  wc.lpfnWndProc = panel_wndproc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  wc.lpszClassName = kPanelClass;
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

  // WS_EX_TOOLWINDOW：不进任务栏与 Alt+Tab；WS_EX_TOPMOST：像托盘浮层一样浮在最上层。
  g.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kPanelClass, L"快捷控制",
                           WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
}

}  // namespace

void show(UiState& st) {
  g.st = &st;
  ensure_window();
  if (!g.hwnd) return;

  POINT pt;
  GetCursorPos(&pt);

  // 先把窗口挪到光标所在屏再读 DPI：面板可能出现在与主窗口不同缩放的显示器上，
  // 沿用主窗口的缩放会算出过大/过小的浮层。
  SetWindowPos(g.hwnd, HWND_TOP, pt.x, pt.y, 1, 1, SWP_NOACTIVATE | SWP_NOREDRAW);
  dpi::refresh(g.hwnd);

  // 先发起真值读取：标题行右侧的「读取中…」从首帧就显示（音量即时、逐屏亮度走 DDC/WMI 较慢）。
  // 它与尺寸计算没有先后依赖 —— 读取中属于「不占高度」的瞬时提示，只有页脚文案（失败原因 /
  // 屏数溢出）才会让卡片变高，因此这里放前面只是让提示尽早出现。
  request_display_refresh(st);

  const PanelMetrics m = panel_layout(st.display, now_ms()).m;
  const int w = dpi::to_physical(m.width);
  const int h = dpi::to_physical(m.height);

  // 钳制到光标所在屏的工作区：任务栏/屏幕边缘右键时面板不能跑到屏幕外，
  // 否则用户看不到它、也点不到（还会以为程序没反应）。
  int x = pt.x, y = pt.y;
  if (const HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST)) {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(monitor, &mi)) {
      const RECT& work = mi.rcWork;
      if (x + w > work.right) x = work.right - w;
      if (y + h > work.bottom) y = work.bottom - h;
      if (x < work.left) x = work.left;
      if (y < work.top) y = work.top;
    }
  }
  SetWindowPos(g.hwnd, HWND_TOP, x, y, w, h, SWP_NOACTIVATE);
  apply_region(g.hwnd, w, h);

  ShowWindow(g.hwnd, SW_SHOW);
  // 必须拿到焦点：点面板外收起依赖 WM_ACTIVATE(WA_INACTIVE)，且 Esc 关闭也要求有焦点。
  // 这一步在托盘右键场景下是有效的 —— 用户刚与我们的托盘图标交互，且面板是真实窗口
  // （历史实现在 HWND_MESSAGE 消息窗上调用，注定失败）。
  SetForegroundWindow(g.hwnd);

  g.visible = true;
  reset_interaction();
  // 真值读取已在算尺寸前发起（见上）；结果回投主窗口后由 handle_display_result
  // 调 invalidate() 刷新本面板，并在那次调用里按「还有没有状态文案」重新对齐高度。
  invalidate();
}

void hide() {
  if (!g.visible) return;
  reset_interaction();
  if (g.hwnd) ShowWindow(g.hwnd, SW_HIDE);
  g.visible = false;
}

bool visible() { return g.visible; }

void invalidate() {
  if (!g.hwnd || !g.visible) return;  // 未显示：空操作（与隐藏期间的调用方约定一致）
  // 数据可能刚带来了新的屏数（首个真值结果 / 热插拔）或状态文案的有无（读取完成、失败、
  // 息屏倒计时起止）：先把窗口对齐到应有的高度再重绘，否则渲染会按新布局画而窗口还是旧的
  // 尺寸，状态行或底部亮度行被裁掉。
  sync_size();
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
  g.region_w = 0;
  g.region_h = 0;
}

}  // namespace quick_panel
}  // namespace gui
