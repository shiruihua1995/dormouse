// Win32 主窗口实现：窗口生命周期 / 消息循环 / WM_PAINT 编排。
//
// 模块划分（职责已拆出，本文件只做编排）：
//   page_nav / page_home / page_plans / page_wake / page_settings —— 页面绘制
//   overlays        —— Toast、模态对话框、滚动条
//   edit_fields     —— 输入控件（子类化 / 摆放 / UTF-8 读写）
//   commands        —— 命令分派与键盘快捷键
//   program_host    —— 已授权软件托管（启停 / 到期调度 / 落盘）
//   program_runner  —— 软件控制页启停的后台执行器（最长 30s 的关闭等待不在 UI 线程）
//   settings_host   —— 设置读写（防抖落盘 / 自启 / 主题 / 剪贴板）
//   hotkey_host     —— 全局热键钩子线程（按需装卸；回调只识别 + 投递，不下发任何动作）
//   cloud_link      —— 云端轮询线程与远程指令
//   updater         —— 升级推送（版本检查 / 下载 / 自替换）
//   runtime         —— 跨线程共享句柄（主窗口 / 运行标志 / 退出事件）
#include "gui/window.h"

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>  // IStream（gdiplus 依赖）
#include <shellapi.h>
// WTSRegisterSessionNotification / WM_WTSSESSION_CHANGE：锁屏 / 注销 / 切换用户时
// 自动解除键鼠禁用（3.21.0）。链接库 wtsapi32 见 CMakeLists。
#include <wtsapi32.h>

#include "gdiplus_compat.h"

#include "cloud_poll_config.h"
#include "config_store.h"
#include "device_auth.h"
#include "gui/cloud_link.h"
#include "gui/commands.h"
#include "gui/display_host.h"
#include "gui/dpi.h"
#include "gui/dpi_math.h"
#include "gui/edit_fields.h"
#include "gui/frame_context.h"
#include "gui/app_icon.h"
#include "gui/hotkey_host.h"
#include "gui/input_lock.h"
#include "gui/metrics_host.h"
#include "metrics.h"
#include "gui/overlays.h"
#include "gui/thermal_guard.h"
#include "gui/overlay_taskbar.h"
#include "gui/taskbar_tip.h"
#include "gui/pages.h"
#include "gui/paint_cadence.h"
#include "gui/power_alert.h"
#include "gui/osd.h"
#include "gui/bright_schedule_host.h"
#include "gui/idle_watch.h"
#include "gui/power_countdown.h"
#include "gui/program_host.h"
#include "gui/plan_host.h"
#include "gui/program_runner.h"
#include "gui/program_toast_rules.h"
#include "gui/quick_panel.h"
#include "gui/debug_log.h"
#include "gui/runtime.h"
#include "gui/screenshot_host.h"
#include "gui/screenshot_naming.h"
#include "gui/screenshot_overlay.h"
#include "gui/scroll_math.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"
#include "screenshot/snap.h"
#include "gui/slider_math.h"
#include "gui/settings_host.h"
#ifdef HIBERNATE_CTL_WINUI_SETTINGS
#include "gui/winui_settings.h"
#endif
#include "gui/tray.h"
#include "gui/widgets.h"
#include "power.h"
#include "power_remind.h"
#include "sound_lock.h"
#include "sound_lock_math.h"
#include "timeutil.h"
#include "updater.h"
#include "version.h"

namespace gui {

namespace {

// ───────────────────────── 双缓冲（复用，仅尺寸变化时重建） ─────────────────────────

HDC g_mem_dc = nullptr;
HBITMAP g_mem_bmp = nullptr;
// 选入 DC 前的旧位图。销毁前必须先选回：位图仍被 DC 占用时 DeleteObject 会失败，
// 此前每次窗口缩放都会因此泄漏一个 GDI 位图对象。
HBITMAP g_mem_bmp_old = nullptr;
SIZE g_mem_size{0, 0};

void release_backbuffer() {
  if (g_mem_dc && g_mem_bmp_old) SelectObject(g_mem_dc, g_mem_bmp_old);
  if (g_mem_bmp) {
    DeleteObject(g_mem_bmp);
    g_mem_bmp = nullptr;
  }
  if (g_mem_dc) {
    DeleteDC(g_mem_dc);
    g_mem_dc = nullptr;
  }
  g_mem_bmp_old = nullptr;
  g_mem_size = SIZE{0, 0};
}

// ───────────────────────── 应用状态 ─────────────────────────

UiState g_ui;
scheduler::SchedulerApp* g_app = nullptr;

// 命中表：on_paint 每帧清空重建，鼠标事件在两帧之间查询（与绘制顺序互为契约，
// 见 frame_context.h 的 HitRegistry 注释）。
HitRegistry g_hits;

bool g_mouse_tracked = false;

// 上一拍心跳是否在展示「息屏倒计时 / 已取消息屏」提示。用于在提示消失的那一拍补一次重绘：
// 显示页是静态页、面板也只在提示期内按需重绘，少了这一帧，「已取消息屏」会作为最后一帧
// 留在窗口上永不消失（真机验证时肉眼可见）。
bool g_monitor_off_hint_last_tick = false;

// 上一拍是否在展示闲置检测的倒计时 / 取消提示。与 g_monitor_off_hint_last_tick 同一用途：
// 显示页不是秒级动态页，提示消失的那一拍不补一次重绘，文案会留在界面上永不消失。
bool g_idle_hint_last_tick = false;

// ───────────────────────── 滑块拖拽 ─────────────────────────
//
// 本程序此前没有任何拖拽先例（普通点击一律在 WM_LBUTTONUP 时派发命令），滑块是第一个：
//   WM_LBUTTONDOWN：命中滑块 → 记住目标 + SetCapture + 立即按按下位置跳值
//   WM_MOUSEMOVE（已捕获）：只把鼠标 x 换算成本地数值并重绘，**不下发**
//   WM_LBUTTONUP：以松手位置为准，释放捕获，再下发给 display_host 工作线程
//
// 几何不在这里重新推导：绘制时已把本帧的轨迹矩形写进 UiState.display（主音量 volume_track、
// 逐屏 bright_tracks[i]、逐软件音量 session_tracks[i]），这里只做「像素 → 数值」的换算
// （slider_math::value_from_x）。这样「画在哪」与「拖到哪」永远同源，且不受页面滚动影响
// （只用到 x）。
struct SliderDrag {
  bool active = false;
  Cmd id = CMD_NONE;
  HWND hwnd = nullptr;
};

SliderDrag g_drag;

// 放弃拖拽（捕获被抢 / 拖拽中途弹出对话框）：把「按住」视觉与逐行拖动标记一起复位。
// 拖到一半的值刻意不保留 —— 中断的拖动本来就不该生效，下一帧回落到在途意图或设备真值。
void clear_slider_drag_state(DisplayPageState& dp) {
  dp.volume_dragging = false;
  dp.sound_lock_dragging = false;
  dp.sound_lock_attack_dragging = false;
  dp.sound_lock_recovery_dragging = false;
  for (auto& row : dp.bright_rows) row.drag_active = false;
  for (auto& line : dp.sessions) line.drag_active = false;
}

// 正在被拖动的那一行（-1 = 没有）。
//
// 整段拖拽期间行号由「哪一行处于 drag_active」决定，而不是按下时的行号：两张列表都可能
// 在拖拽途中因为一次后台结果而重排（软件音量列表按名字排序，新程序开始发声就会插到前面；
// 逐屏亮度列表按枚举顺序）。若按按下时的行号继续换算，半路就会改成拖另一个程序/另一块屏。
template <typename Rows>
int active_drag_row(const Rows& rows) {
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].drag_active) return static_cast<int>(i);
  }
  return -1;
}

// 某一行滑块当前应显示的数值（拖到自己行才算拖拽；其余行按各自状态显示）。
// 拖动中的值一律落在「行」上（BrightnessRow / SessionRow 的 drag_active + drag_value），
// 而不是 UiState 里再存一份：行会在刷新时被搬动/移除，值必须跟着行走。
bool drag_row_value(Cmd id, float logical_x, int& row_out, int& value_out) {
  constexpr float kMin = 0.0f;
  constexpr float kMax = 100.0f;
  row_out = -1;
  value_out = 0;
  auto& dp = g_ui.display;

  if (is_display_bright_row_cmd(static_cast<int>(id))) {
    // 优先认「正在拖的那一行」（列表重排后行号会变），没找到才退回按下时的行号。
    int row = active_drag_row(dp.bright_rows);
    if (row < 0) row = display_bright_row_of(static_cast<int>(id));
    if (row < 0 || row >= static_cast<int>(dp.bright_tracks.size()) ||
        row >= static_cast<int>(dp.bright_rows.size())) {
      return false;
    }
    const RectF& track = dp.bright_tracks[static_cast<size_t>(row)];
    row_out = row;
    value_out = static_cast<int>(
        slider_math::value_from_x(logical_x, track.x, track.w, kMin, kMax) + 0.5f);
    return true;
  }

  if (is_display_volume_row_cmd(static_cast<int>(id)) &&
      display_volume_slot_of(static_cast<int>(id)) == kDisplayVolumeRowSlotSlider) {
    int row = active_drag_row(dp.sessions);
    if (row < 0) row = display_volume_row_of(static_cast<int>(id));
    if (row < 0 || row >= static_cast<int>(dp.session_tracks.size()) ||
        row >= static_cast<int>(dp.sessions.size())) {
      return false;
    }
    const RectF& track = dp.session_tracks[static_cast<size_t>(row)];
    row_out = row;
    value_out = static_cast<int>(
        slider_math::value_from_x(logical_x, track.x, track.w, kMin, kMax) + 0.5f);
    return true;
  }
  return false;
}

// 按当前鼠标位置更新拖拽中的滑块数值（含越界钳制）。
void update_slider_from_cursor(float logical_x) {
  if (!g_drag.active) return;
  // 拖拽过程中弹出对话框：立刻放弃拖拽，不要绕过模态屏蔽。
  if (g_ui.dialog.is_open()) {
    if (g_drag.hwnd && GetCapture() == g_drag.hwnd) ReleaseCapture();
    g_drag = SliderDrag{};
    clear_slider_drag_state(g_ui.display);
    return;
  }
  auto& dp = g_ui.display;
  if (g_drag.id == CMD_DISPLAY_VOL_SLIDER) {
    dp.volume = static_cast<int>(
        slider_math::value_from_x(logical_x, dp.volume_track.x, dp.volume_track.w, 0.0f,
                                  100.0f) + 0.5f);
    dp.volume_dragging = true;
    return;
  }
  if (g_drag.id == CMD_DISPLAY_SOUND_LOCK_LIMIT) {
    // 三条频段行的条 x/w 完全相同，因此一份轨迹就够：在任意一行上拖，三条红线一起走。
    // 条还没画过时轨迹为零宽，换算只会得到下限值 —— 直接放弃这一拍。
    const RectF& bar = dp.sound_lock_bar;
    if (!(bar.w > 0.0f)) return;
    const int limit = sound_lock_math::limit_percent_from_x(logical_x, bar.x, bar.w);
    dp.sound_lock_limit = limit;
    dp.sound_lock_dragging = true;
    // 拖动即时生效：门限是本地设置，音频线程读的就是这个原子量，没理由等松手。
    sound_lock::set_limit_percent(limit);
    return;
  }
  if (g_drag.id == CMD_DISPLAY_SOUND_LOCK_ATTACK ||
      g_drag.id == CMD_DISPLAY_SOUND_LOCK_RECOVERY) {
    // 响应速度的两条自定义滑块（3.15.2）：整行热区 + 内缩半个手柄的轨道，与主音量同一套换算。
    // 同样「拖动即时生效」——它改的是本地设置，音频线程每拍读的就是那两个原子量。
    const bool attack = g_drag.id == CMD_DISPLAY_SOUND_LOCK_ATTACK;
    const RectF& track = attack ? dp.sound_lock_attack_track : dp.sound_lock_recovery_track;
    if (!(track.w > 0.0f)) return;  // 还没画过（轨迹为零宽）：换算只会得到最小值，放弃这一拍
    const float lo = static_cast<float>(attack ? sound_lock_math::kMinAttackMs
                                              : sound_lock_math::kMinRecoveryMs);
    const float hi = static_cast<float>(attack ? sound_lock_math::kMaxAttackMs
                                              : sound_lock_math::kMaxRecoveryMs);
    const int value =
        static_cast<int>(slider_math::value_from_x(logical_x, track.x, track.w, lo, hi) + 0.5f);
    if (attack) {
      dp.sound_lock_attack_ms = value;
      dp.sound_lock_attack_dragging = true;
    } else {
      dp.sound_lock_recovery_ms = value;
      dp.sound_lock_recovery_dragging = true;
    }
    sound_lock::set_response_params(dp.sound_lock_preset, dp.sound_lock_attack_ms,
                                    dp.sound_lock_recovery_ms);
    return;
  }

  int row = -1;
  int value = 0;
  if (!drag_row_value(g_drag.id, logical_x, row, value)) return;
  if (is_display_bright_row_cmd(static_cast<int>(g_drag.id))) {
    display_page_math::BrightnessRow& state = dp.bright_rows[static_cast<size_t>(row)];
    state.drag_active = true;
    state.drag_value = value;
  } else {
    display_page_math::SessionRow& line = dp.sessions[static_cast<size_t>(row)];
    line.drag_active = true;
    line.drag_value = value;
  }
}

// 松手：释放捕获并把本地数值真正下发给设备（每行一次，而不是拖动期间每帧一次）。
void commit_slider_drag() {
  if (!g_drag.active) return;
  const Cmd id = g_drag.id;
  if (g_drag.hwnd && GetCapture() == g_drag.hwnd) ReleaseCapture();
  g_drag = SliderDrag{};
  auto& dp = g_ui.display;
  // 立刻退出「按住」视觉：DDC/CI 写入可能要几百毫秒才有结果回来，
  // 若等结果再复位，松开鼠标后滑块会继续显示成被按住的样子。
  dp.volume_dragging = false;
  dp.sound_lock_dragging = false;
  dp.sound_lock_attack_dragging = false;
  dp.sound_lock_recovery_dragging = false;

  if (id == CMD_DISPLAY_VOL_SLIDER) {
    commit_display_volume(g_ui);
  } else if (id == CMD_DISPLAY_SOUND_LOCK_LIMIT) {
    // 松手才算「改完了」：拖动期间已经实时生效（原子量），这里只做规范化 + 防抖落盘。
    commit_display_sound_lock_limit(g_ui);
  } else if (id == CMD_DISPLAY_SOUND_LOCK_ATTACK || id == CMD_DISPLAY_SOUND_LOCK_RECOVERY) {
    // 同上：拖动期间已实时生效，松手只做规范化（钳制到合法区间）+ 回读生效值 + 防抖落盘。
    commit_display_sound_lock_speed(g_ui);
  } else if (is_display_bright_row_cmd(static_cast<int>(id))) {
    // 松手值取本行记录的 drag_value（WM_LBUTTONUP 会先用松手位置刷新它）：
    // 行可能已被后台刷新搬到别的位置，只有行状态里的那份值才属于「用户拖的那一行」。
    // 行号同样按 drag_active 认（见 active_drag_row），找不到才退回按下时的行号。
    int row = active_drag_row(dp.bright_rows);
    if (row < 0) row = display_bright_row_of(static_cast<int>(id));
    if (row >= 0 && row < static_cast<int>(dp.bright_rows.size())) {
      commit_display_brightness_row(g_ui, row,
                                    dp.bright_rows[static_cast<size_t>(row)].drag_value);
    }
  } else if (is_display_volume_row_cmd(static_cast<int>(id))) {
    int row = active_drag_row(dp.sessions);
    if (row < 0) row = display_volume_row_of(static_cast<int>(id));
    if (row >= 0 && row < static_cast<int>(dp.sessions.size())) {
      commit_display_session_volume(g_ui, row, dp.sessions[static_cast<size_t>(row)].drag_value);
    }
  }
  runtime::invalidate();
}



// ───────────────────────── 悬浮提示（tooltip）状态 ─────────────────────────
//
// 文案与锚点全部来自命中表（HitTarget），因此与绘制同源、不会错位；
// 但命中表每帧重建，所以这里立刻把文案与矩形拷贝进 UiState（不跨帧持有命中表指针）。
// 提示的绘制在 overlays::draw_tooltip，本文件只负责「什么时候该显示」。

// 悬停目标变化时重置提示状态并重新计时。
// 计时而非立刻显示是刻意的：鼠标横扫一排按钮时，立刻显示会闪出一串气泡。
void set_hover_target(UiState& st, const HitTarget* target) {
  st.hover_tooltip_shown = false;
  st.hover_since_ms = now_ms();
  if (target && !target->tooltip.empty()) {
    st.hover_tooltip = target->tooltip;
    st.hover_tooltip_anchor = target->rect;
  } else {
    st.hover_tooltip.clear();
    st.hover_tooltip_anchor = RectF();
  }
}

// 收起提示并保持「不再弹出」：连文案一起清掉，因此在鼠标移出当前悬停目标之前，
// 即便 WM_TIMER 到点也不会重新弹出（点击后就地消失，符合系统 tooltip 的手感）。
void clear_hover_tooltip(UiState& st) {
  st.hover_tooltip.clear();
  st.hover_tooltip_anchor = RectF();
  st.hover_tooltip_shown = false;
  st.hover_since_ms = now_ms();
}

// ───────────────────────── 重绘节拍（paint_cadence 接入） ─────────────────────────
//
// 把「逻辑心跳」与「重绘节拍」按窗口关注度分三档（决策真源见 gui/paint_cadence.h）：
//   前台        200ms 心跳，仅亚秒内容每拍重绘，纯秒级页（主页/计划/唤醒）跨秒才重绘；
//   后台可见    1000ms 心跳，秒级页跨秒重绘（数字仍每秒走），静态页不重绘；
//   隐藏/最小化  1000ms 心跳（到期判定不能停，evaluate 迟到补偿兜底），绝不重绘。
// 效果：前台动态页与失焦状态的全窗 GDI+ 重绘从 5Hz 降到 1Hz（CPU 约 1/5），隐藏接近 0；
// 回前台/回可见由 WM_ACTIVATE 等事件钩子立即补帧，观感无感知。
//
// 状态全部即时查询（GetForegroundWindow / IsWindowVisible / IsIconic 均为极轻的用户态
// 调用），不缓存窗口关注度——消除「事件路径漏了某条消息导致状态漂移」一整类 bug。

// 窗口关注度三态。最小化窗口 IsWindowVisible 仍为 TRUE，必须加 IsIconic；
// 隐藏到托盘走 ShowWindow(SW_HIDE)，IsWindowVisible 为 FALSE。
paint_cadence::Visibility current_visibility(HWND hwnd) {
  if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
    return paint_cadence::Visibility::Hidden;
  }
  return GetForegroundWindow() == hwnd ? paint_cadence::Visibility::Foreground
                                       : paint_cadence::Visibility::Background;
}

// 亚秒内容：存在期间优先级高于一切降频（含后台/隐藏——息屏 3 秒反悔窗口的键鼠取消
// 检测、Grace 到期判定都必须维持 200ms 精度，见 paint_cadence.h 契约 1）。
//  1) 对话框（含 Grace 倒计时 / 升级进度对话框）
//  2) 升级进度（对话框意外关闭时的兜底）
//  3) Toast 的**过渡时刻**（刚入队 / 即将过期）：见 ToastQueue::needs_repaint ——
//     Toast 画面是静态的，「有可见 Toast 就保持 5Hz」会让一条常驻错误提示把 CPU 永久顶高；
//  4) 息屏倒计时与「已取消息屏」淡出窗口（kMonitorOffHintMs=2500，秒数文案要跳动）
bool has_subsecond_content() {
  return g_ui.dialog.is_open() || g_ui.update.installing ||
         toast_queue().needs_repaint(now_ms()) ||
         monitor_off_hint_active(g_ui.display, now_ms()) ||
         // 闲置检测的锁屏倒计时 / 「已取消锁屏」提示（3.19.0）：与息屏反悔窗口同理，
         // 期间心跳必须留在 200ms 档，否则「任意输入即取消」的精度退化到最长 1 秒。
         idle_watch::has_subsecond_content(g_ui) ||
         // 键鼠禁用的 3 秒反悔窗口（3.21.0）：倒计时秒数要跳、到期要准 —— 心跳一旦降到 1s，
         // 用户点完开关后最多要等 4 秒才真正生效，看起来像「点了没反应」。
         input_lock_subsecond(g_ui) ||
         // 热键 OSD：0.8s 保持 + 0.6s 淡出全是亚秒动画，期间心跳必须留在 200ms 档，
         // 否则主窗口在托盘里（空闲 1000ms 档）时淡出会被整段跳过，看起来是「突然消失」。
         osd::active();
}

// 纯秒级动态页：主页 / 唤醒设置 / 计划。这三页的全部动态内容都是秒级数字
// （fmt_countdown(remain/1000) 等），没有亚秒动画——跨秒才重绘，视觉零差异。
bool page_has_second_ticker() {
  // 设置页平时是静态页（不该按秒重绘），但键鼠禁用的剩余时间 / 取消提示是秒级数字，
  // 因此由 input_lock_second_ticker 按「该页且确实有倒计时」单独放行。
  return g_ui.page == Page::Home || g_ui.page == Page::Wake || g_ui.page == Page::Plans ||
         input_lock_second_ticker(g_ui);
}

// 表头（声音锁三频段实时幅度条）画在哪个界面上 —— 决定表头定时器要不要开、以什么周期重绘。
// 隐藏到托盘时这两个标志**照常返回真**（照旧：「页在显示页」/「面板可见」）；
// 主窗口隐藏这件事由 decide() 用 visibility 自己判断（隐藏则不重画主窗口）。
// 音频采集与压制根本不依赖 UI 可见性（音频线程独立跑，关掉窗口也照常限幅）。
bool sound_lock_meter_in_main() {
  return sound_lock::enabled() && g_ui.page == Page::Display;
}

bool sound_lock_meter_in_panel() {
  return sound_lock::enabled() && quick_panel::visible();
}

// 上次秒级重绘所在的秒桶（now_ms()/1000）。跨桶才允许秒级页重绘；初始 -1 保证第一拍必绘。
int64_t g_last_second_bucket = -1;
// 当前心跳周期。0 表示尚未创建定时器；只在目标周期不同才 SetTimer ——
// SetTimer 会重置计时，每拍调用会让节拍漂移、倒计时抖动。
unsigned g_timer_interval_ms = 0;
// 声音锁表头定时器的当前周期（0 = 未创建/已 KillTimer）与「这一档要不要重画主窗口」。
// 同样只在目标周期不同才动定时器（同上：SetTimer 会重置计时）。
unsigned g_meter_interval_ms = 0;
bool g_meter_repaint_main = false;

// 性能监控：上一帧画过的采样修订号。采样线程每成功采到一拍自增一次，
// 与它不同才重绘 —— 这正是「内容没变不重绘」的既有范式（同 sound_lock_math::same_meter_pixels）。
// 性能页因此**不需要**进 page_has_second_ticker：它的刷新节奏由采样节奏（1s）驱动，
// 数据没变时一帧都不画（比按秒盲刷更省）。
uint64_t g_metrics_revision = 0;

// 每拍节拍决策（WM_TIMER 末尾调用，替代原先恒 5Hz 的 needs_live_repaint）：
// 返回本拍是否应重绘，顺带完成周期差量更新与秒桶推进。
//
// 诊断：设环境变量 HIBERNATE_CTL_DEBUG_CADENCE=1 后，档位/关注度变化时向调试器
// 输出一行（GUI 子系统没有 stdout，用 DebugView 或 VS「输出」窗口捕获）。
// 仅在变化时输出，不刷屏。
bool cadence_debug_enabled() {
  static const bool enabled = [] {
    wchar_t buf[8] = {};
    const DWORD n = GetEnvironmentVariableW(L"HIBERNATE_CTL_DEBUG_CADENCE", buf, 8);
    return n > 0 && n < 8 && buf[0] == L'1';
  }();
  return enabled;
}

void log_cadence_change(HWND hwnd, unsigned interval_ms) {
  if (!cadence_debug_enabled()) return;
  static const wchar_t* kVisName[] = {L"foreground", L"background", L"hidden"};
  const paint_cadence::Visibility v = current_visibility(hwnd);
  wchar_t line[96] = {};
  std::swprintf(line, 96, L"[paint_cadence] vis=%s interval=%u\n",
                kVisName[static_cast<int>(v)], interval_ms);
  OutputDebugStringW(line);
}

bool tick_paint_cadence(HWND hwnd) {
  paint_cadence::Inputs in;
  in.visibility = current_visibility(hwnd);
  in.subsecond_content = has_subsecond_content();
  in.second_ticker = page_has_second_ticker();
  in.meter_in_main = sound_lock_meter_in_main();
  in.meter_in_panel = sound_lock_meter_in_panel();
  const int64_t bucket = now_ms() / 1000;
  in.second_bucket_elapsed = (bucket != g_last_second_bucket);
  const paint_cadence::Decision d = paint_cadence::decide(in);
  if (d.timer_interval_ms != g_timer_interval_ms) {
    log_cadence_change(hwnd, d.timer_interval_ms);
    SetTimer(hwnd, kTimerUI, d.timer_interval_ms, nullptr);
    g_timer_interval_ms = d.timer_interval_ms;
  }
  // 表头定时器：同样是差量更新（SetTimer 会重置计时）。0 = 没人画表头 → KillTimer，
  // 这一档完全不占节拍。
  if (d.meter_interval_ms != g_meter_interval_ms) {
    if (d.meter_interval_ms == 0) {
      KillTimer(hwnd, kTimerMeter);
    } else {
      SetTimer(hwnd, kTimerMeter, d.meter_interval_ms, nullptr);
    }
    g_meter_interval_ms = d.meter_interval_ms;
  }
  g_meter_repaint_main = d.meter_repaint_main;
  // 亚秒内容期间的重绘不推进秒桶：对话框关闭后回到秒级页的第一拍 bucket_elapsed
  // 仍为真，立即补一帧，避免倒计时数字在对话框收起后停顿最长 1 秒。
  if (d.repaint && !in.subsecond_content) g_last_second_bucket = bucket;
  return d.repaint;
}

// 立刻把逻辑心跳提到活跃档（200ms），并就地更新 g_timer_interval_ms 以免下一拍
// 又按旧值差量重设一次。
//
// 为什么需要：OSD 的起点是**消息**（kMsgHotkey）而不是心跳，而主窗口在托盘里时心跳处于
// 空闲档（1000ms）—— 不提前拉高的话第一拍最晚 1 秒后才到，淡出会被整段跳过。
// 与 tick_paint_cadence 同一条约束：只在**与当前不同**时才 SetTimer（它会重置计时）。
void promote_to_active_cadence(HWND hwnd) {
  if (g_timer_interval_ms == paint_cadence::kActiveIntervalMs) return;
  SetTimer(hwnd, kTimerUI, paint_cadence::kActiveIntervalMs, nullptr);
  g_timer_interval_ms = paint_cadence::kActiveIntervalMs;
}

// 表头（声音锁三频段幅度条）的独立重绘节拍。只做两件事：
//   1) 取一次电平快照（无锁读，音频线程写、UI 线程拷贝）；
//   2) 内容**真的变了**才重绘（判定见 sound_lock_math::same_meter_pixels）。
// 刻意不跑任何逻辑：远程指令消费、到期判定、落盘防抖都挂在逻辑心跳上，不该被这个
// 10Hz 的节拍带上来。开着锁但没声音时（表最常待的状态）这里一次重绘都不会发生。
void tick_meter() {
  auto& dp = g_ui.display;
  if (!dp.sound_lock_on) return;  // 定时器理论上此时已关掉，兜底

  sound_lock::Levels levels;
  if (sound_lock::take_levels(levels)) {
    dp.sound_lock_levels = levels;
    dp.sound_lock_levels_seen = true;
  }
  dp.sound_lock_available = sound_lock::available();
  // 降级原因要上锁 + 拷字符串，只在确实不可用时才去取（正常状态每拍省一次锁与分配）。
  if (dp.sound_lock_available) {
    if (!dp.sound_lock_reason.empty()) dp.sound_lock_reason.clear();
  } else if (const std::string reason = sound_lock::unavailable_reason();
             reason != dp.sound_lock_reason) {
    dp.sound_lock_reason = reason;
  }

  const sound_lock_math::MeterPixels now = sound_lock_meter_pixels(dp);
  if (sound_lock_math::same_meter_pixels(now, dp.sound_lock_drawn)) return;
  dp.sound_lock_drawn = now;
  if (g_meter_repaint_main) runtime::invalidate();
  // 面板是独立窗口：主窗口的重绘带不上它，必须单独通知（未显示时是空操作）。
  if (quick_panel::visible()) quick_panel::invalidate();
}

// 性能监控（3.20.0）每拍推进。三件事，一件都不能省：
//   1) 决定采样线程要不要跑。「有人看」= 性能页可见（**隐藏到托盘时不算**）——
//      否则关掉窗口后还会一直枚举全部进程，违背本项目的空闲开销要求
//      （对照「开启声音锁才采集」的同一条取舍）；
//   2) 采样结果到达时补一帧重绘。性能页不是秒级页（见 page_has_second_ticker 的注释），
//      它的刷新节奏完全由这里驱动；
//   3) 取走「结束进程」的结果并播报 —— 成功与失败都要有话说，不允许静默。
void tick_metrics(HWND hwnd) {
  const bool visible = current_visibility(hwnd) != paint_cadence::Visibility::Hidden;
  const bool watching = g_ui.page == Page::Metrics && visible;
  // 「需要采样」= 有人在看页面 或 高温守卫正处在保持清醒窗口内（它的唯一判据来源就是采样）。
  // 漏掉后半句的后果是静默失效：用户开着守卫但从不打开性能页 → 守卫永远拿不到读数 →
  // 该睡的时候不睡，而界面上一切正常 —— 这类「什么都没发生」的缺陷最难被发现。
  const bool guard_needs = g_app != nullptr && thermal_guard::needs_metrics(g_ui, *g_app);
  metrics_host::set_wanted(watching || guard_needs);
  // 云端这一路独立：开着采样开关时，即使本地页面没打开也要持续采 ——
  // 否则网页端的历史曲线在用户不看本地页面时就是空的。
  metrics_host::set_cloud_wanted(g_ui.metrics.metrics_enabled);

  metrics_host::KillResult kill_result;
  if (metrics_host::take_kill_result(kill_result)) {
    toast_queue().push(kill_result.message, kill_result.ok ? Tone::Success : Tone::Caution);
    runtime::invalidate();
  }

  if (!watching) return;
  const uint64_t revision = metrics_host::revision();
  if (revision != g_metrics_revision) {
    g_metrics_revision = revision;
    runtime::invalidate();
  }
}

// 高温守卫（3.20.0）每拍推进。放在 kTimerUI 分支里、与 idle_watch::tick 同批 ——
// 两者都是「每拍逻辑」：与主窗口要不要重画无关（倒计时在托盘里也要照走）。
void tick_thermal_guard() {
  if (g_app == nullptr) return;
  thermal_guard::tick(g_ui, *g_app);
}

// 窗口关注度变化的事件钩子（WM_ACTIVATE / WM_ACTIVATEAPP / WM_SHOWWINDOW / 最小化）。
// 立即按新状态切档；回前台/回可见时补一帧 —— 只改周期的话界面会停在最后一帧
// 最长 1 秒（空闲档的下一拍才来），违反「恢复零感知」。
void on_attention_changed(HWND hwnd) {
  tick_paint_cadence(hwnd);
  if (current_visibility(hwnd) != paint_cadence::Visibility::Hidden) {
    runtime::invalidate();
  }
}

// ───────────────────── 置顶倒计时提醒浮层（第三个窗口） ─────────────────────

// 主窗口是否「正被用户看着」：可见 **且** 是当前前台窗口。
// 只看可见性不够 —— 窗口被别的程序挡在后面、或用户正在另一块屏上工作时，窗口内的模态倒计时
// 他八成也看不到；只看前台也不对 —— 最小化/隐藏到托盘时 GetForegroundWindow 永远不是它，
// 而那正是最需要提醒的时候。两者同时满足，才认为「窗口内提示已经足够」。
bool main_window_attended() {
  const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed);
  if (!hwnd) return false;
  return IsWindowVisible(hwnd) != FALSE && GetForegroundWindow() == hwnd;
}

// 排空调度线程投递的事件（计划进入提前量窗口 / 即将执行电源动作），转成三条通道：
// 窗口内 Toast + 系统通知 + （由 tick_power_alert 决定是否）置顶浮层。
void drain_scheduler_notices() {
  if (!g_app) return;
  const std::vector<scheduler::Notice> notices = g_app->take_notices();
  for (const scheduler::Notice& n : notices) {
    const std::string action = scheduler::action_str(n.action);
    const std::string label = power_countdown::action_label(action);
    if (n.kind == scheduler::Notice::Kind::Remind) {
      // 在途提醒落进 UiState：浮层据此倒数，「取消计划」/「知道了」都改写它。
      g_ui.remind_alert = RemindAlertState{};
      g_ui.remind_alert.active = true;
      g_ui.remind_alert.schedule_id = n.schedule_id;
      g_ui.remind_alert.action = action;
      g_ui.remind_alert.label = n.label;
      g_ui.remind_alert.due_at_ms = n.due_at_ms;
      const int remain = power_countdown::remaining_seconds(true, now_ms(), n.due_at_ms);
      const std::string title = std::to_string(remain) + " 秒后将自动" + label;
      const std::string detail =
          n.label.empty() ? std::string("计划已进入提前量，可在浮层或计划页取消")
                          : ("计划：" + n.label);
      toast_queue().push(title, Tone::Caution);
      tray::notify(title, detail, tray::NotifyLevel::Alert);
    } else {
      // 到点了：调度线程紧接着就断电（先播报再断电，与 execute_power_action 同策略）。
      // 同时清掉在途提醒，否则浮层会对着一条已经执行的计划继续倒数。
      g_ui.remind_alert = RemindAlertState{};
      toast_queue().push(std::string("正在进入") + label, Tone::Neutral);
      tray::notify(std::string("正在进入") + label, "电脑即将断电，键盘鼠标会暂时无响应");
    }
  }
}

// 每拍算出浮层该展示什么，交给 power_alert（它自己决定显示 / 刷新 / 收起）。
// 注意：这个调用**不能**放进 tick_paint_cadence 的重绘门控里 —— 那门控只管主窗口重绘，
// 静态页（设置/软件）下浮层同样要被驱动（浮层是独立窗口，重绘由模块内部自管）。
void tick_power_alert() {
  if (!g_app) return;

  // 在途提醒的失效校验：计划被取消 / 已执行 / 已到点，都不能再对着它倒数。
  if (g_ui.remind_alert.active) {
    const std::string sid = g_ui.remind_alert.schedule_id;
    bool alive = false;
    for (const auto& s : g_app->snapshot()) {
      if (s.id == sid && s.status == "scheduled") {
        alive = true;
        break;
      }
    }
    if (!alive || now_ms() >= g_ui.remind_alert.due_at_ms) {
      g_ui.remind_alert = RemindAlertState{};
    }
  }

  power_alert::View view;
  if (g_ui.dialog.kind == DlgKind::Grace) {
    view.active = true;
    view.remind = false;
    view.from_remote = g_ui.dialog.from_remote;
    view.action = g_ui.dialog.action;
    view.due_at_ms = g_ui.dialog.grace_deadline_ms;
    // 用本次倒计时的真实总时长（默认 10 秒；调试干跑可能是 N 秒），否则进度条会按 10 秒算。
    view.total_ms = g_ui.dialog.grace_total_ms > 0 ? g_ui.dialog.grace_total_ms
                                                  : power_countdown::kCountdownMs;
  } else if (g_ui.remind_alert.active && !g_ui.remind_alert.dismissed) {
    view.active = true;
    view.remind = true;
    view.action = g_ui.remind_alert.action;
    view.label = g_ui.remind_alert.label;
    view.due_at_ms = g_ui.remind_alert.due_at_ms;
    // 进度条以「提前量」为总长；提前量被设成 0（关闭）时给个兜底，避免除零。
    const int lead = power_remind::remind_lead_sec();
    view.total_ms = lead > 0 ? static_cast<int64_t>(lead) * 1000 : 1;
  }

  // 主窗口正被看着 → 窗口内模态倒计时已经足够，不叠一个浮层上去。
  if (view.active && main_window_attended()) view.active = false;
  power_alert::update(g_ui, *g_app, view);
}

// ───────────────────────── WM_PAINT ─────────────────────────

// 单帧绘制（窗口 on_paint 与离屏截图共用）。W/H 为**物理像素**；内部按当前 DPI 做
// 世界变换，全程以 96-DPI 逻辑单位描述布局。定义在 render_frame 一节（本文件后半）。
void render_frame(Gdiplus::Graphics& g, int W, int H);

void on_paint() {
  const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed);
  if (!hwnd) return;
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

  // 防止漏掉 WM_DPICHANGED：每次重绘复核一次 DPI（仅一次 syscall，开销极低）。
  // 缩放系数由 render_frame 内部读取，这里只需保证缓存是最新的。
  dpi::refresh(hwnd);

  // 双缓冲「容量只增」：仅在需要更大尺寸时重建；缩小仅在「新尺寸不足当前一半」时
  // 回收，避免 4K 下拖拽窗口边缘时反复分配/释放 10MB 级位图（卡顿 + 内存抖动）。
  const bool need_rebuild =
      !g_mem_dc || W > g_mem_size.cx || H > g_mem_size.cy ||
      (g_mem_size.cx > 0 && W * 2 < g_mem_size.cx) ||
      (g_mem_size.cy > 0 && H * 2 < g_mem_size.cy);
  if (need_rebuild) {
    release_backbuffer();
    g_mem_dc = CreateCompatibleDC(hdc);
    g_mem_bmp = CreateCompatibleBitmap(hdc, W, H);
    g_mem_bmp_old = static_cast<HBITMAP>(SelectObject(g_mem_dc, g_mem_bmp));
    g_mem_size.cx = W;
    g_mem_size.cy = H;
  }
  HDC mem = g_mem_dc;

  {
    Gdiplus::Graphics g(mem);
    render_frame(g, W, H);  // 绘制逻辑抽到 render_frame，供 --screenshot 离屏复用
  }

  BitBlt(hdc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
  EndPaint(hwnd, &ps);
}

// 单帧绘制（窗口 on_paint 与离屏截图共用）。W/H 为物理像素；内部按当前 DPI 做
// 世界变换，全程以 96-DPI 逻辑单位描述布局。
void render_frame(Gdiplus::Graphics& g, int W, int H) {
  const float s = dpi::scale();
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // 高 DPI（≥150%）下 ClearType 亚像素渲染收益为负（还易产生色边），
  // 统一降为灰度抗锯齿；低于 150% 保留 ClearType（与旧版观感一致）。
  if (s >= 1.5f) {
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
  } else {
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
  }

  // 背景：清除整张物理位图（Clear 无视裁剪与世界变换，铺满全窗）
  const Palette& p = current_palette();
  g.Clear(Gdiplus::Color(p.bg_mica.a, p.bg_mica.r, p.bg_mica.g, p.bg_mica.b));

  // 世界变换：之后所有页面/控件以 96-DPI 逻辑单位书写，统一缩放到物理像素。
  // 这样现有几百个硬编码像素常量无需改动，缩放只在这一点发生（探针已验证
  // GDI+ DrawString 在世界变换下走矢量渲染，不会像 DWM 拉伸那样变糊）。
  g.ScaleTransform(s, s);

  // 换页时重置滚动；进入显示页顺带读一次真值（音量即时、逐屏亮度走 DDC 较慢，
  // 因此 request_display_refresh 只入队，结果由 kMsgDisplayResult 异步回来）。
  // 放在这里而不是各条命令里：导航、Ctrl+6、托盘等所有入口都经过这一处。
  if (g_ui.scroll.last_page != g_ui.page) {
    const Page previous_page = g_ui.scroll.last_page;
    g_ui.scroll.last_page = g_ui.page;
    g_ui.scroll.offset = 0;
    // 离开截图页时补一次落盘：保存目录 / 让出程序名这两个输入框只在失焦时写回 UiState，
    // 用户「输完直接按快捷键切走」也不会丢（防抖窗口内再合并一次没有代价）。
    if (previous_page == Page::Screenshot) settings_host::schedule_persist(g_ui);
    // 换页即收起提示：鼠标没动时 hover_id 不会更新，不清理会让上一页的气泡浮在新页面上
    // （锚点矩形来自上一页的命中表，位置也早已没有意义）。
    clear_hover_tooltip(g_ui);
    g_ui.hover_id = CMD_NONE;
    if (g_ui.page == Page::Display) request_display_refresh(g_ui);
    // 唤醒页同理读一次电源策略（RTCWAKE 与当前供电方式），判定在 src/wake_policy.h。
    // 同样放在换页这一处：导航、Ctrl+4、托盘「唤醒定时器」等入口都经过它。
    if (g_ui.page == Page::Wake) request_wake_policy(g_ui);
    // 截图页：进场时探测一次 DXGI 可用性（建 D3D11 设备，几十毫秒）。**只探一次**，
    // 用户想重探可以点页面上的「抓屏后端 = DXGI」再失败一次看真因。
    // 放在换页这一处而不是绘制帧里：绘制路径不许有慢调用（与显示页同一条规矩）。
    if (g_ui.page == Page::Screenshot && !g_ui.screenshot.dxgi_checked) {
      screenshot_host::probe_dxgi(g_ui);
    }
  }

  // 客户区物理像素 ÷ scale → 逻辑单位，交给布局计算。
  const float lw = static_cast<float>(W) / s;
  const float lh = static_cast<float>(H) / s;
  const Layout base = current_layout(lw, lh, g_ui.nav_collapsed);

  // 命中表**每帧重建**（这里就是那个「每帧」）：少了这一句，上一帧乃至上一个页面/上一个窗口
  // 尺寸留下的命中矩形会一直留在表里，而 hit_test 反向遍历取最新的那个 —— 于是出现
  // 「鼠标没在按钮上，点下去却触发了它」（当前位置本帧没有目标，命中了旧帧残留的矩形）、
  // 「悬停高亮跳到别的按钮上」（残留在别处的同一命令 ID 被命中）以及整表无界增长
  // （5Hz 重绘 × 几十个目标，跑一分钟就是上万条，每次鼠标移动都要线性扫一遍）。
  // 清空与紧跟其后的绘制必须在同一帧内完成：两者之间不会有任何鼠标事件（同属 UI 线程）。
  g_hits.clear();
  g_hits.reserve(96);  // 本帧目标数（导航 8 + 页面几十个），避免每帧都重新分配
  FrameContext fc(&g, g_app, g_ui, g_hits, base, lw, lh);

  // 原生输入框避让（3.14.2）：气泡矩形必须在页面绘制**之前**交给 edit_fields —— place() 每帧
  // 都会把控件重新摆出来，若等到最后一步的 draw_tooltip 才知道气泡在哪，这一帧的输入框仍然
  // 压在气泡上（用户看到的就是「提示被下方输入框遮住」），而且藏起来还要在同一帧内补一次重绘
  // 才看得见。没有气泡时必须显式解除，否则被收起的控件会一直停在隐藏态。
  if (const auto tip = tooltip_bubble_rect(g_ui, lw, lh)) {
    edit_fields::set_avoid_rect(tip->x, tip->y, tip->w, tip->h);
  } else {
    edit_fields::clear_avoid_rect();
  }

  // 绘制顺序即命中优先级（后注册优先）：导航 → 页面 → 滚动条 → 对话框 → Toast
  draw_page_nav(fc, g_ui);

  g_ui.scroll.max_offset = 0;
  const bool clip =
      (g_ui.page == Page::Settings || g_ui.page == Page::Programs ||
       g_ui.page == Page::Display || g_ui.page == Page::Plans ||
       g_ui.page == Page::Metrics || g_ui.page == Page::Screenshot);
  const Gdiplus::GraphicsState clip_state = g.Save();
  if (clip) {
    const RectF clip_r(base.x - 16, base.y - 4, base.w + 32, base.h + 8);
    fc.set_content_clip(clip_r);  // 供 EDIT 子控件判定可视性
    g.SetClip(Gdiplus::RectF(clip_r.x, clip_r.y, clip_r.w, clip_r.h));
  }
  switch (g_ui.page) {
    case Page::Home:
      draw_page_home(fc);
      break;
    case Page::Plans: {
      // 同设置页：带滚动偏移的布局副本进页面（计划条数一多就会超出可视区），
      // 命中与滚动条仍用未滚动的 base。3.14.0 起本页是「计划中心」（两类来源聚合）。
      Layout page_layout = base;
      page_layout.y = base.y - g_ui.scroll.offset;
      const float content_bottom = draw_page_plan_center(fc, g_ui, page_layout);
      g_ui.scroll.max_offset =
          scroll_math::max_scroll(content_bottom, page_layout.y + page_layout.h);
      break;
    }
    case Page::Wake:
      draw_page_wake(fc);
      break;
    case Page::Programs:
      draw_page_programs(fc, g_ui);
      break;
    case Page::Settings: {
      // 滚动只影响页面内容坐标系：布局副本进入页面，命中与滚动条仍用未滚动的 base
      Layout page_layout = base;
      page_layout.y = base.y - g_ui.scroll.offset;
      const float content_bottom = draw_page_settings(fc, page_layout);
      g_ui.scroll.max_offset =
          scroll_math::max_scroll(content_bottom, page_layout.y + page_layout.h);
      break;
    }
    case Page::Display: {
      // 同设置页：带滚动偏移的布局副本进页面，命中与滚动条仍用未滚动的 base。
      // 页面回写的两条滑块轨迹也在同一个（已偏移的）坐标系里，与鼠标逻辑坐标一致。
      Layout page_layout = base;
      page_layout.y = base.y - g_ui.scroll.offset;
      const float content_bottom = draw_page_display(fc, g_ui, page_layout);
      g_ui.scroll.max_offset =
          scroll_math::max_scroll(content_bottom, page_layout.y + page_layout.h);
      break;
    }
    case Page::Metrics: {
      // 同设置页/显示页：带滚动偏移的布局副本进页面（卡片叠起来会超出一屏）。
      // 页面回写的「本帧榜单行 → pid」也是同一帧产物，点击时按下标取回。
      Layout page_layout = base;
      page_layout.y = base.y - g_ui.scroll.offset;
      const float content_bottom = draw_page_metrics(fc, g_ui, page_layout);
      g_ui.scroll.max_offset =
          scroll_math::max_scroll(content_bottom, page_layout.y + page_layout.h);
      break;
    }
    case Page::Screenshot: {
      // 截图页（3.23.0）：热键卡 + 抓屏 + 输出 + 行为，内容必然超过一屏。
      Layout page_layout = base;
      page_layout.y = base.y - g_ui.scroll.offset;
      const float content_bottom = draw_page_screenshot(fc, g_ui, page_layout);
      g_ui.scroll.max_offset =
          scroll_math::max_scroll(content_bottom, page_layout.y + page_layout.h);
      break;
    }
  }
  if (clip) {
    g.Restore(clip_state);
    if (g_ui.scroll.offset > g_ui.scroll.max_offset) {
      g_ui.scroll.offset = g_ui.scroll.max_offset;
    }
    if (g_ui.scroll.offset < 0) g_ui.scroll.offset = 0;
    draw_scrollbar(fc, base, g_ui.scroll.offset, g_ui.scroll.max_offset);
  }
  draw_dialog(fc);
  draw_toasts(fc);
  // 悬浮提示画在最后：内容区的 SetClip/Restore 已经配对结束，气泡不会被内容区裁掉，
  // 也不会被 Toast 盖住。
  draw_tooltip(fc);
}

// 把离屏位图保存为 PNG（调试截图用）。返回是否成功。
bool save_png(Gdiplus::Bitmap* bmp, const wchar_t* path) {
  UINT num = 0, size = 0;
  if (Gdiplus::GetImageEncodersSize(&num, &size) != Gdiplus::Ok || size == 0)
    return false;
  auto* encoders =
      static_cast<Gdiplus::ImageCodecInfo*>(std::malloc(size));
  if (!encoders) return false;
  Gdiplus::GetImageEncoders(num, size, encoders);
  CLSID clsid = {};
  bool found = false;
  for (UINT i = 0; i < num; ++i) {
    if (std::wcscmp(encoders[i].MimeType, L"image/png") == 0) {
      clsid = encoders[i].Clsid;
      found = true;
      break;
    }
  }
  std::free(encoders);
  if (!found) return false;
  return bmp->Save(path, &clsid, nullptr) == Gdiplus::Ok;
}

// UTF-8 → UTF-16（本文件局部；edit_fields.cpp 的同名函数在其匿名命名空间内，不可见）。
std::wstring to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                                    nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], n);
  return out;
}

// --screenshot-page=NAME → Page。名字对不上时返回 nullopt，由调用方报错退出：
// 静默退回首页会让「截出来的是首页」被当成「目标页布局没问题」，比报错危险得多。
std::optional<Page> page_from_name(const std::string& name) {
  if (name == "home") return Page::Home;
  if (name == "plans") return Page::Plans;
  if (name == "wake") return Page::Wake;
  if (name == "programs") return Page::Programs;
  if (name == "metrics") return Page::Metrics;
  if (name == "display") return Page::Display;
  if (name == "settings") return Page::Settings;
  if (name == "screenshot") return Page::Screenshot;
  return std::nullopt;
}

// 命中表的自检上限（逻辑单位数量级，不是像素）。单帧目标数：导航 ~8 + 一个页面几十个，
// reserve(96) 就是按这个量级留的。跨帧累积时它会线性增长（5Hz × 几十个/帧），几十帧内
// 必然越过这条线，因此这个上限是一条「每帧重建」契约的可靠绊线。
constexpr std::size_t kHitTargetTripwire = 512;

// 调试：离屏渲染一帧到 PNG（--screenshot=），并可做 paint-stress 压力测试
// （--paint-stress=N）检测 GDI 对象泄漏。逻辑尺寸固定 960×680，按当前 DPI 放大为
// 物理像素后交给 render_frame（它的 W/H 参数就是物理像素）。
// 返回进程退出码：0 = 正常；3 = 命中表疑似跨帧累积（见下面的绊线）。
int debug_render_to_file(const std::string& path, int stress) {
  const float s = dpi::scale();
  const int pw = dpi::to_physical(static_cast<float>(kWindowW));
  const int ph = dpi::to_physical(static_cast<float>(kWindowH));
  std::fprintf(stderr, "[debug] logical=%dx%d scale=%.3f physical=%dx%d\n", kWindowW,
               kWindowH, s, pw, ph);

  Gdiplus::Bitmap bmp(pw, ph, PixelFormat32bppARGB);
  const DWORD before = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
  for (int i = 0; i <= stress; ++i) {
    Gdiplus::Graphics g(&bmp);
    render_frame(g, pw, ph);
  }
  const DWORD after = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
  std::fprintf(stderr, "[debug] paint-stress=%d gdi_objects before=%lu after=%lu\n",
               stress, static_cast<unsigned long>(before),
               static_cast<unsigned long>(after));
  // 命中表也是「每帧重建」的产物，同样要在这里暴露并兜底：它一旦跨帧累积，除了无界增长，
  // 还会让「鼠标不在按钮上也能点中」（旧帧残留的矩形仍参与命中）。正常值不随 stress 变化。
  std::fprintf(stderr, "[debug] hit-targets=%zu（每帧重建，不应随 stress 增长）\n",
               g_hits.size());
  if (g_hits.size() > kHitTargetTripwire) {
    std::fprintf(stderr,
                 "[debug] 命中表疑似跨帧累积：%zu > %zu（render_frame 里少了 g_hits.clear()？）\n",
                 g_hits.size(), kHitTargetTripwire);
    return 3;
  }
  if (!path.empty()) {
    if (save_png(&bmp, to_wide(path).c_str())) {
      std::fprintf(stderr, "[debug] screenshot saved: %s\n", path.c_str());
    } else {
      std::fprintf(stderr, "[debug] screenshot FAILED: %s\n", path.c_str());
    }
  }
  return 0;
}

// ───────────────────────── 升级推送（UI 线程消费工作线程结果） ─────────────────────────

// 版本检查到达：有新版则弹对话框（同一版本只自动提示一次）并推托盘气泡；
// 手动检查无论有无新版都给一次 Toast，否则用户点了按钮像没反应。
void handle_update_ready() {
  updater::CheckOutcome outcome;
  if (!updater::take_check_result(outcome)) return;

  const bool manual = g_ui.update.manual;
  g_ui.update.manual = false;

  if (!outcome.found_newer) {
    g_ui.update.available = false;
    g_ui.update.release = updater::ReleaseInfo{};
    if (manual) {
      std::string text;
      Tone tone = Tone::Success;
      if (!outcome.error.empty()) {
        text = "检查更新失败：" + outcome.error;
        tone = Tone::Caution;
      } else if (!outcome.release.version.empty() &&
                 updater::is_newer_version(HIBERNATE_CTL_VERSION, outcome.release.version)) {
        // 云端最新发布记录比本机版本还旧：正常只可能是「新版本构建/发布了，但没在
        // 后台『版本发布』里写 hibernate_releases」。这种情况必须显式报出来 ——
        // 否则升级推送链路整条断掉，界面却依然显示「已是最新版本」，问题被藏住。
        text = "云端最新发布仍为 v" + outcome.release.version + "，低于当前 v" +
               HIBERNATE_CTL_VERSION + "，请检查后台「版本发布」记录";
        tone = Tone::Caution;
      } else {
        text = std::string("已是最新版本 v") + HIBERNATE_CTL_VERSION;
      }
      toast_queue().push(text, tone);
      runtime::invalidate();
    }
    return;
  }

  g_ui.update.release = outcome.release;
  g_ui.update.available = true;
  g_ui.update.error.clear();

  // 自动检查：同一版本已提示过就静默跳过（设置页仍可手动打开对话框）
  if (!manual && g_ui.settings.last_notified_update == outcome.release.version) return;

  g_ui.settings.last_notified_update = outcome.release.version;
  settings_host::schedule_persist(g_ui);

  // 推送提示：托盘气泡（窗口可能收在托盘里）+ 模态对话框（用户点一下即可升级）
  tray::notify("发现新版本 v" + outcome.release.version,
               "打开主窗口点击「立即升级」即可完成更新");
  g_ui.dialog.kind = DlgKind::Update;
  runtime::invalidate();
}

// 下载 / 安装结果：成功 → 启动新二进制并退出本进程；失败 → 对话框内展示原因。
void handle_update_done() {
  updater::InstallOutcome outcome;
  if (!updater::take_install_result(outcome)) return;
  g_ui.update.installing = false;
  g_ui.dialog.kind = DlgKind::Update;  // 失败重试 / 成功收尾都让对话框可见

  // 安装前工作线程重拉过发布记录（结果回带在 outcome.release 里）：把刷新后的版本写回
  // UI —— 跨版本升级时它可能比缓存那份新，失败重试时对话框与设置页才显示真正要装的版本；
  // 若云端最新已不高于本机（发布被撤回），available 置假让「立即升级」随即禁用。
  if (!outcome.release.version.empty()) {
    g_ui.update.release = outcome.release;
    g_ui.update.available =
        updater::is_newer_version(outcome.release.version, HIBERNATE_CTL_VERSION);
  }

  if (!outcome.ok) {
    g_ui.update.error = outcome.error.empty() ? "未知错误" : outcome.error;
    toast_queue().push("升级失败：" + g_ui.update.error, Tone::Danger);
    runtime::invalidate();
    return;
  }

  // 自替换已完成：当前进程仍跑着旧映像，启动新二进制后由本进程退出收尾。
  g_ui.update.error.clear();
  if (!updater::launch_replaced_binary()) {
    g_ui.update.error = "新版本已就位，但无法自动启动，请手动重启程序";
    toast_queue().push(g_ui.update.error, Tone::Caution);
    runtime::invalidate();
    return;
  }
  toast_queue().push("升级完成，正在重启…", Tone::Success);
  runtime::invalidate();
  runtime::running.store(false);
  if (const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed)) {
    DestroyWindow(hwnd);  // WM_DESTROY -> PostQuitMessage
  } else {
    PostQuitMessage(0);
  }
}

// ───────────────────────── 显示与音量页（UI 线程消费后台结果） ─────────────────────────

// display_host 工作线程的结果落地。工作线程只投递消息，字段改写全在 UI 线程：
// 音量真值、逐屏亮度、软件音量会话、诊断结果、失败原因，都是「有则覆盖、无则保留」。
void handle_display_result() {
  display_host::Snapshot snap;
  if (!display_host::take(snap)) return;  // 结果已被前一条消息取走（合并入队的正常情形）
  auto& dp = g_ui.display;

  // 默认播放设备被换掉（插耳机 / 连蓝牙 / 切 HDMI）：这条结果**不带任何真值**，
  // 要做的是「把属于上一台设备的旧数字整体作废，再立刻重读」。少了这一步，用户切换
  // 扬声器后看到的还是上一台设备的音量与程序列表，直到手点「刷新」——而音量滑块此时
  // 显示的是一个跟当前设备无关的数，比空着更糟。
  // 屏幕信息（monitor_info）刻意不在这条作废范围内：它描述的是显示器硬件，与默认音频
  // 端点无关；真要换屏，亮度刷新（每次进页面 / 点刷新都会跑）自然会更新它。
  if (snap.device_changed) {
    dp.error.clear();
    dp.volume_set = display_intent::Pending{};  // 在途意图是发给旧设备的，作废
    dp.volume_dragging = false;
    dp.sessions.clear();          // 会话属于旧端点，整表作废
    dp.session_tracks.clear();
    dp.sessions_loaded = false;   // 「还没读到」而不是「确实没人在响」
    dp.sessions_ok = true;
    dp.sound_lock_levels_seen = false;  // 声音锁的电平同样要重来
    dp.sound_lock_levels = sound_lock::Levels{};
    request_display_refresh(g_ui);      // 立刻读新设备的真值（音量即时、亮度走 DDC 较慢）
    runtime::invalidate();
    quick_panel::invalidate();
    return;
  }

  using display_host::ReqKind;
  switch (snap.kind) {
    case ReqKind::Refresh:
      dp.refreshing = false;
      dp.volume_ok = snap.volume_ok;
      if (snap.volume_ok) {
        dp.volume = snap.volume;
        dp.muted = snap.muted;
      }
      break;
    case ReqKind::SetVolume:
    case ReqKind::ToggleMute:
      // 写失败（无音频端点）时才把整卡降级；成功一律以回读到的设备真值为准。
      dp.volume_ok = snap.volume_ok;
      if (snap.volume_ok) {
        dp.volume = snap.volume;
        dp.muted = snap.muted;
      }
      break;
    case ReqKind::WakePolicy:
      // 唤醒页的策略结论：不属于显示页，因此在改完状态后**立即返回**。
      // 往下走会把一次探测失败写进显示页的 error 并弹 Toast（那是「显示与音量」出错的语义），
      // 还会用本次请求序号去解锁显示页的在途滑块意图。
      if (snap.has_wake_policy) g_ui.wake_policy = snap.wake_advice;
      runtime::invalidate();  // 唤醒页是静态页，不补这次重绘结论不会显示出来
      return;
    case ReqKind::RefreshMonitors:
      // 屏幕信息采集在途标记：清掉之后展开块才从「正在读取…」切到内容/空态。
      dp.monitor_info_loading = false;
      break;
    default: break;
  }

  // 只有带亮度结果的请求才覆盖亮度列表：否则一次音量操作会把页面上的
  // 「N 块屏 · 支持情况」整段清空。
  if (snap.has_monitors) {
    if (snap.monitors_partial) {
      // 单屏亮度下发的结果只含被操作的那一块屏：按 index 合并，其余屏的行原地保留
      // （数值 / 位置都不动）。整表替换会把列表从 N 块收缩成 1 块 —— 面板上少一条
      // 亮度行、显示页少几条滑块行。
      display::merge_monitor_brightness(dp.monitors, snap.monitors);
    } else {
      // 全量真值（刷新 / 全屏下发）：整表替换，拔掉的屏才会从列表里消失。
      dp.monitors = std::move(snap.monitors);
    }
    dp.bright_ok = display::any_brightness_supported(dp.monitors);
    // 行状态（在途意图 / 拖动值）按 monitor index 跟着真值列表走：拔屏后旧行必须消失，
    // 否则行号与屏错位，下一次拖动会把值写到另一块屏上。
    display_page_math::align_brightness_rows(dp.bright_rows, dp.monitors);
  }

  // 闲置检测的「调低」写入落地标记（见 IdleWatchState::dim_landed）：必须在**合并之后**，
  // 否则恢复判据读到的还是调低前的真值 —— 每块屏都会被判成「用户自己改过」而一块都不写回。
  if (snap.kind == ReqKind::SetBrightness && g_ui.idle_watch.dimmed) {
    g_ui.idle_watch.dim_landed = true;
  }

  // 逐软件音量：全量枚举整表替换（会话结束就必须从列表里消失），单条结果按键合并。
  if (snap.has_sessions) {
    if (snap.sessions_partial) {
      // 单条结果刻意不带 sessions_ok：它不能覆盖「枚举是否可用」这个整体状态，
      // 否则一次音量调整就会把界面降级成「未检测到音频设备」。
      for (const auto& info : snap.sessions) {
        display_page_math::apply_session_patch(dp.sessions, info);
      }
    } else {
      dp.sessions_ok = snap.sessions_ok;
      dp.sessions_loaded = true;
      display_page_math::apply_session_truth(dp.sessions, snap.sessions);
    }
  }

  if (snap.has_diagnose) {
    dp.diagnose_ok = snap.diagnose_ok;
    dp.diagnose_requests = std::move(snap.diagnose_requests);
    dp.idle_ms = snap.idle_ms;
  }

  // 闲置检测的活动探测结论（3.19.0）：不属于显示页，落地后**立即返回** ——
  // 往下走会把一次「探测」当成显示页操作（清 error / 解锁滑块意图 / 重绘面板）。
  if (snap.has_idle_probe) {
    idle_watch::on_probe_result(g_ui, snap.idle_probe_active, snap.idle_probe_reason,
                                snap.idle_probe_skip, snap.idle_probe_powercfg_available);
    return;
  }

  // 屏幕信息：恒为全量（枚举一次拿到每块屏的身份），整表替换即可，拔掉的屏自然消失。
  // 刻意独立成块、不并进上面的 has_monitors 分支：本次结果里没有任何亮度真值，
  // 混进去等于让「展开一次屏幕信息」把页面上的亮度列表清空。
  if (snap.has_monitor_info) {
    dp.monitor_info = std::move(snap.monitor_info);
  }

  // 在途下发意图（乐观值）的解锁：只有产生于本次下发之后的结果才算数 —— 过期刷新
  // （面板每次弹出都会先发一轮真值，而逐屏亮度走 DDC/WMI 要数百毫秒）不解锁，否则
  // 滑块会在松手后先跳回旧值再跳回新值。规则与序号契约见 gui/display_intent.h。
  //
  // 按目标分别解锁：一次「只枚举会话」或「逐软件音量」的结果里没有任何亮度真值，
  // 用它去解锁逐屏亮度行，会把「刚拖完、结果还在途」的那一行提前交回旧真值（抽搐）。
  // 同理，RefreshMonitors（屏幕信息）也**不在**下面两个条件里 —— 它的结果里既没有
  // 亮度真值也没有会话真值，解锁不了任何东西，加进去只会把过期真值当成新值放行。
  if (snap.kind == ReqKind::Refresh || snap.kind == ReqKind::SetBrightness) {
    for (auto& row : dp.bright_rows) display_intent::settle(row.set, snap.seq);
  }
  if (snap.kind == ReqKind::Refresh || snap.kind == ReqKind::RefreshSessions ||
      snap.kind == ReqKind::SetSessionVolume || snap.kind == ReqKind::SetSessionMute) {
    for (auto& line : dp.sessions) display_page_math::session_settle(line, snap.seq);
  }
  display_intent::settle(dp.volume_set, snap.seq);

  dp.volume_dragging = false;
  dp.error = snap.ok ? std::string() : snap.error;

  // 失败一定要说清楚原因（DDC 不受支持、无音频设备等），且只对用户主动发起的操作
  // 弹 Toast —— 进页面时的自动刷新失败只留在页内提示，不打扰用户。
  if (!snap.ok && !snap.error.empty() && snap.kind != ReqKind::Refresh) {
    toast_queue().push(snap.error, Tone::Caution);
  }
  runtime::invalidate();
  // 快捷面板是独立窗口，主窗口的重绘不会带上它；数据（音量 / 逐屏亮度）到达后单独通知。
  // 面板未显示时是空操作，因此不必在这里判断可见性。
  quick_panel::invalidate();
}

// program_runner 工作线程的结果落地。工作线程只投递消息，字段改写与 Toast 全在 UI 线程：
// 可能有多条结果先于消息处理到达（连着操作几个软件、或一条消息合并了多次投递），
// 因此必须循环取空结果队列，否则剩下的结果要等下一次消息才被消费。
void handle_program_result() {
  program_runner::Result result;
  while (program_runner::take(result)) {
    const auto outcome = program_host::apply_runner_result(g_ui, result);
    const auto copy = outcome.is_start
                          ? program_start_toast(outcome.status)
                          : program_stop_toast(outcome.status, outcome.mode);
    toast_queue().push(copy.text, copy.tone);
  }
  runtime::invalidate();
}

#ifdef HIBERNATE_CTL_WINUI_SETTINGS
void show_legacy_settings(HWND hwnd) {
  g_ui.page = Page::Settings;
  runtime::invalidate();
  if (hwnd) {
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
  }
}

void handle_winui_request(HWND hwnd, winui_settings::Request& request) {
  using nlohmann::json;
  try {
    const auto input = json::parse(request.input);
    const std::string op = input.at("op").get<std::string>();
    Cmd command = CMD_NONE;
    if (op == "open_legacy_settings") {
      show_legacy_settings(hwnd);
    } else if (op == "set_autostart" || op == "set_minimize_to_tray" || op == "set_remind") {
      const bool value = input.at("value").get<bool>();
      if (op == "set_autostart" && value != g_ui.settings.autostart) command = CMD_SET_AUTOSTART;
      if (op == "set_minimize_to_tray" && value != g_ui.settings.minimize_to_tray) command = CMD_SET_TRAY_MIN;
      if (op == "set_remind" && value != g_ui.settings.remind) command = CMD_SET_REMIND;
    } else if (op == "set_theme") {
      const auto value = input.at("value").get<std::string>();
      if (value == "light") command = CMD_SET_THEME_LIGHT;
      else if (value == "dark") command = CMD_SET_THEME_DARK;
      else if (value == "system") command = CMD_SET_THEME_SYS;
      else throw std::invalid_argument("invalid theme");
    } else if (op == "set_remind_lead" || op == "set_poll_interval") {
      const auto& value = input.at("value");
      if (!value.is_number_integer() || (value.is_number_unsigned() && value.get<uint64_t>() > 2147483647ULL))
        throw std::invalid_argument("expected integer");
      const int64_t number = value.get<int64_t>();
      if (op == "set_remind_lead") {
        if (number != 0 && (number < 5 || number > 600)) throw std::invalid_argument("invalid reminder lead");
        g_ui.settings.remind_lead_text = std::to_string(number);
        edit_fields::set_text("remind_lead", g_ui.settings.remind_lead_text);
        command = CMD_SET_REMIND_LEAD;
      } else {
        if (number < 10 || number > 2147483647LL) throw std::invalid_argument("invalid poll interval");
        g_ui.settings.cloud_poll_interval_text = std::to_string(number);
        edit_fields::set_text("poll_interval", g_ui.settings.cloud_poll_interval_text);
        command = CMD_SET_POLL_INTERVAL;
      }
    } else if (op == "check_update" || op == "open_program_config") {
      ShowWindow(hwnd, SW_SHOW);
      SetForegroundWindow(hwnd);
      command = op == "check_update" ? CMD_SET_CHECK_UPDATE : CMD_SET_OPEN_PROGRAM_CONFIG;
    } else if (op != "get_state") {
      throw std::invalid_argument("unsupported operation");
    }
    if (command != CMD_NONE && g_app) dispatch_command(command, g_ui, *g_app, hwnd);
    runtime::invalidate();
    json state = {
        {"autostart", g_ui.settings.autostart},
        {"minimize_to_tray", g_ui.settings.minimize_to_tray},
        {"remind", g_ui.settings.remind},
        {"remind_lead", power_remind::remind_lead_sec()},
        {"theme", theme_mode_str(g_ui.settings.theme)},
        {"poll_interval", g_ui.settings.cloud_poll_interval_sec.load()}};
    request.output = json{{"ok", true}, {"state", std::move(state)}}.dump();
  } catch (const std::exception&) {
    request.output = json{{"ok", false}, {"error", "invalid or unsupported request"}}.dump();
  }
}
#endif

// ───────────────────────── 托盘动作（UI 线程执行） ─────────────────────────

void handle_tray_action(TrayAction action, LPARAM param) {
  const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed);
  switch (action) {
    case TrayAction::ToggleWindow:
      if (hwnd) {
        if (IsWindowVisible(hwnd)) {
          ShowWindow(hwnd, SW_HIDE);
        } else {
          ShowWindow(hwnd, SW_SHOW);
          SetForegroundWindow(hwnd);
        }
      }
      break;
    case TrayAction::ShowWindow:
      if (hwnd) {
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
      }
      break;
    case TrayAction::QuickPanel:
      // 托盘右键：在光标处弹出快捷控制面板。建窗/定位/读取真值全在这里做 ——
      // 托盘线程只投递消息（见 tray.cpp 的线程约定）。
      quick_panel::show(g_ui);
      break;
    case TrayAction::QuickHibernate:
      quick_hibernate(*g_app, static_cast<int>(param));
      break;
    case TrayAction::NowHibernate:
      // 点菜单即进入 10 秒倒计时（不再有二次确认弹窗）。窗口可能正收在托盘里：
      // 倒计时照跑，操作中心通知会提醒用户点回来取消（见 commands::begin_power_countdown）。
      begin_power_countdown(g_ui, "hibernate");
      break;
    case TrayAction::NowSleep:
      begin_power_countdown(g_ui, "sleep");
      break;
    case TrayAction::GotoWake:
      g_ui.page = Page::Wake;
      runtime::invalidate();
      break;
    case TrayAction::GotoSettings:
#ifdef HIBERNATE_CTL_WINUI_SETTINGS
      if (!winui_settings::launch(hwnd)) show_legacy_settings(hwnd);
#else
      g_ui.page = Page::Settings;
      runtime::invalidate();
#endif
      break;
    case TrayAction::CheckUpdate:
      // 先亮窗口：检查结果与升级对话框都画在主窗口上，藏在托盘里等于没提示
      if (hwnd) {
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
      }
      request_update_check(g_ui);
      break;
    case TrayAction::Quit:
      runtime::running.store(false);
      if (hwnd) {
        DestroyWindow(hwnd);  // WM_DESTROY -> PostQuitMessage，消息循环随之结束
      } else {
        // 主窗口已销毁（窗口创建失败/正在退出等时序）时没有句柄可投递，
        // 必须在当前（UI）线程直接结束消息循环，否则点「退出」毫无反应。
        PostQuitMessage(0);
      }
      break;
  }
}

// ───────────────────────── 窗口过程 ─────────────────────────

LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
#ifdef HIBERNATE_CTL_WINUI_SETTINGS
    case winui_settings::kRequestMessage:
      if (!lParam) show_legacy_settings(hwnd);
      else if (winui_settings::is_request(lParam))
        handle_winui_request(hwnd, *reinterpret_cast<winui_settings::Request*>(lParam));
      return 0;
#endif
    case WM_CREATE:
      return 0;
    case WM_ERASEBKGND:
      return 1;  // 避免闪烁
    case WM_PAINT:
      on_paint();
      return 0;
    case WM_CTLCOLOREDIT:
      // 输入框的文字/底色：WM_CTLCOLOREDIT 是发给**父窗口**的（不是发给 EDIT 自己），
      // 所以必须在这里应答。命中本程序的输入控件时返回按主题缓存的画刷，
      // 否则交给 DefWindowProcW（不吞掉其它控件的默认配色）。
      if (HBRUSH brush = edit_fields::ctl_color(reinterpret_cast<HDC>(wParam),
                                               reinterpret_cast<HWND>(lParam))) {
        return reinterpret_cast<LRESULT>(brush);
      }
      break;
    case WM_COMMAND:
      // 输入框的 EN_CHANGE：转给 edit_fields 维护占位提示的空态（见其注释）。
      // 其它 WM_COMMAND（菜单/加速键等）本程序没有，直接交给 DefWindowProcW。
      if (HIWORD(wParam) == EN_CHANGE && lParam != 0) {
        edit_fields::on_text_changed(reinterpret_cast<HWND>(lParam));
      }
      break;
    case WM_POWERBROADCAST:
      // 电源状态变化（笔记本插拔电源、切换电池/交流）：RTCWAKE 是 AC/DC 两套独立值，
      // 唤醒页的策略结论必须跟着当前供电方式变，否则会一直显示插电那一刻的结论。
      // 这里只入队一次探测，真正的系统调用仍在 display_host 工作线程。
      if (wParam == PBT_APMPOWERSTATUSCHANGE) {
        request_wake_policy(g_ui);
        return TRUE;
      }
      // 休眠 / 睡眠前必须先把键鼠解锁（3.21.0）：低级钩子活得过睡眠，醒来时若还挡着，
      // 用户面对的是一个「键鼠全无反应」的登录界面 —— 此时没有任何界面入口可点，
      // 只能靠 Ctrl+Alt+Del 或强制断电。系统进入睡眠前的这次广播是最后的时机。
      if (wParam == PBT_APMSUSPEND) {
        release_input_lock(g_ui, "系统即将休眠 / 睡眠，已自动解除键鼠禁用");
        return TRUE;
      }
      // 唤醒回来再兜一次：个别机型（快速启动 / 混合睡眠）不发 PBT_APMSUSPEND。
      // release 幂等，没锁时它只清界面镜像，不会产生任何副作用。
      if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
        release_input_lock(g_ui, nullptr);
        return TRUE;
      }
      break;
    case WM_QUERYENDSESSION:
      // 关机 / 重启 / 注销：先解锁再放行。钩子本身会随进程消失，但「关机过程中键鼠还挡着」
      // 会让用户以为系统卡死在天黑屏，这是本功能最容易被误判成「搞坏了电脑」的形态。
      release_input_lock(g_ui, nullptr);
      return TRUE;
    case WM_WTSSESSION_CHANGE:
      // 锁屏（Win+L）/ 注销 / 切换用户 / 远程会话断开：一律解除。
      // 用户已经离开这台机器的前台会话，继续挡着只会换来「回到登录界面动不了键盘」。
      if (wParam == WTS_SESSION_LOCK || wParam == WTS_SESSION_LOGOFF ||
          wParam == WTS_SESSION_TERMINATE || wParam == WTS_CONSOLE_DISCONNECT ||
          wParam == WTS_REMOTE_DISCONNECT) {
        release_input_lock(g_ui, "会话已锁屏 / 注销 / 切换，已自动解除键鼠禁用");
      }
      return 0;
    case kMsgTrayAction:
      // 托盘菜单运行在独立线程，回调只投递消息，动作在 UI 线程执行
      handle_tray_action(static_cast<TrayAction>(wParam), lParam);
      return 0;
    case kMsgUpdateReady:
      // 升级推送：版本检查结果到达（结果槽位由 updater 持有，这里取走）
      handle_update_ready();
      return 0;
    case kMsgUpdateDone:
      // 升级推送：下载/校验/自替换结束
      handle_update_done();
      return 0;
    case kMsgDisplayResult:
      // 显示与音量页：后台真值读取 / 操作执行结果到达
      handle_display_result();
      return 0;
    case kMsgProgramResult:
      // 软件控制页：启动 / 关闭结果到达（见 program_runner 的线程模型）
      handle_program_result();
      return 0;
    case WM_HOTKEY: {
      // 系统级热键（3.23.3）：键盘组合键优先走 RegisterHotKey，提权窗口在前台时也照常触发
      // （低级钩子收不到那种按键，见 hotkey_host.h 第 4 条）。这里的动作编号由
      // hotkey_host 解码，别在窗口过程里自己减常数。
      const int action = hotkey_host::action_from_hotkey_id(static_cast<unsigned long long>(wParam));
      if (action < 0) break;
      // 记一行来源：与钩子那条 `hotkey action=` 对照，就能看出这次是系统热键还是钩子触发的。
      debug_log::append(L"screenshot.log", "wm_hotkey action=" + std::to_string(action));
      apply_hotkey(g_ui, static_cast<hotkey_math::Action>(action));
      promote_to_active_cadence(hwnd);  // 与 kMsgHotkey 同一条：让 OSD 的淡出不被空闲档跳过
      return 0;
    }
    case kMsgHotkey:
      // 全局热键命中（3.16.0）：钩子线程只投递了动作编号（wParam），这里落成真实的
      // 音量 / 亮度下发 —— 慢调用一律经 display_host 的后台执行器，绝不在这里做。
      apply_hotkey(g_ui, static_cast<hotkey_math::Action>(wParam));
      // OSD 是这次动作的即时反馈：把心跳提到活跃档，让它的 0.6s 淡出不被空闲档跳过。
      promote_to_active_cadence(hwnd);
      return 0;
    case kMsgHotkeyStatus:
      // 钩子装 / 卸结果：刷新界面镜像，失败时弹一次 Toast 并把开关弹回关闭。
      handle_hotkey_status(g_ui);
      return 0;
    case kMsgInputLockUnlock:
      // 紧急解锁组合被按下（3.21.0）：键盘钩子只投递消息，解除动作在 UI 线程做
      // （钩子回调里绝不能做设备动作，见 input_lock.h 第 2 条）。
      handle_input_lock_unlock(g_ui);
      // 解锁是「用户刚按过键」的事件：补一帧，让设置页的剩余时间/状态行立刻消失。
      promote_to_active_cadence(hwnd);
      return 0;
    case kMsgInputLockStatus:
      // 键鼠禁用钩子的装 / 卸结果：回读镜像，装钩失败即回滚并说明真因。
      handle_input_lock_status(g_ui);
      return 0;
    case kMsgRequestQuit:
      // 外部请求退出（打包脚本经 tools\stop-running-instance.ps1 投递）。
      // 只调 request_quit()：它与托盘菜单「退出」共用 kMsgTrayAction(Quit) 这一条实现，
      // 于是退出前的 flush_persist + plan_host::flush 落盘序列一个不少。
      // 这里**不能**直接 DestroyWindow —— 那是 UI 线程自己的活，且会跳过停线程的收尾。
      request_quit();
      return 0;
    case WM_GETMINMAXINFO: {
      // 最小可拖拽尺寸也要按 DPI 放大，否则 4K 下最小窗口比逻辑尺寸还小
      dpi::refresh(hwnd);
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
      mmi->ptMinTrackSize.x = dpi::to_physical(static_cast<float>(kMinW));
      mmi->ptMinTrackSize.y = dpi::to_physical(static_cast<float>(kMinH));
      return 0;
    }
    case WM_GETDPISCALEDSIZE: {
      // 在跨显示器拖动（DPI 变化）时保持「逻辑尺寸」不变：把当前物理矩形先 ÷旧
      // DPI 还原成逻辑尺寸，再 ×新 DPI 换算回物理，写回 lParam 建议矩形。此刻
      // 模块级 DPI 仍是旧值（WM_DPICHANGED 尚未到达），scale() 即旧 DPI。
      const UINT new_dpi = static_cast<UINT>(wParam);
      auto* rect = reinterpret_cast<RECT*>(lParam);
      const float old_s = dpi::scale();
      const int lw = static_cast<int>((rect->right - rect->left) / old_s + 0.5f);
      const int lh = static_cast<int>((rect->bottom - rect->top) / old_s + 0.5f);
      const float new_s = dpi_math::scale_from_dpi(new_dpi);
      rect->right = rect->left + static_cast<long>(lw * new_s + 0.5f);
      rect->bottom = rect->top + static_cast<long>(lh * new_s + 0.5f);
      return TRUE;
    }
    case WM_DPICHANGED: {
      // 新 DPI 已生效：刷新模块级缓存、重建依赖物理像素的 EDIT 字体，并按系统建议
      // 矩形调整窗口。若不调 SetWindowPos，DWM 会把旧尺寸位图拉伸，4K 适配前功尽弃。
      dpi::refresh(hwnd);
      edit_fields::rebuild_edit_font();
      // 托盘是 HWND_MESSAGE 消息窗，收不到 WM_DPICHANGED，跨线程转发让它重建图标。
      tray::notify_dpi_change(dpi::current());
      const auto* suggested = reinterpret_cast<RECT*>(lParam);
      SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                   suggested->right - suggested->left,
                   suggested->bottom - suggested->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      runtime::invalidate();  // SetWindowPos 触发 WM_SIZE → invalidate，这里再保底一次
      return 0;
    }
    case WM_SIZE:
      // 最小化进入 Hidden 态：立即切到空闲档并停掉周期重绘（最小化窗口的
      // InvalidateRect 是无用脏标记，GDI+ 整窗重绘是纯浪费）。注意不能只靠 WM_TIMER
      // 每拍兜底 —— 那样最小化后最长 1 秒内还会照旧 5Hz 重绘。
      if (wParam == SIZE_MINIMIZED) {
        tick_paint_cadence(hwnd);
        return 0;
      }
      runtime::invalidate();
      return 0;
    case WM_ACTIVATE:
      // 关注度变化（点回本窗口 / 切到别的窗口）。刻意不用 WM_KILLFOCUS 判定失焦：
      // 点击本窗口内的原生 EDIT 子控件也会触发它，会把正常操作误判成失焦。
      // 面板（quick_panel）抢走激活同样会送 WA_INACTIVE，但对主窗口的可见性判定
      // 没有影响（GetForegroundWindow 兜底纠正）。
      on_attention_changed(hwnd);
      break;
    case WM_ACTIVATEAPP:
      // 跨进程激活切换的兜底（Alt+Tab / 任务栏点击等不总走 WM_ACTIVATE 的路径）。
      // 幂等：钩子内部即时查询三态，重复调用只是白算一拍，没有副作用。
      on_attention_changed(hwnd);
      break;
    case WM_SHOWWINDOW:
      // 隐藏到托盘（SW_HIDE）与从托盘恢复（SW_SHOW）都会到达这里：
      // 恢复时立即切档并补一帧，隐藏时切到 Hidden 档停掉周期重绘。
      on_attention_changed(hwnd);
      break;
    case WM_SETTINGCHANGE: {
      // 系统深浅色变化（用户在「设置 → 个性化 → 颜色」里切换、或定时切到暗色）。
      // 只对「跟随系统」模式有意义：用户显式选了浅色/深色时不能被系统改回去 —— 那是用户
      // 自己的选择，静默翻转会让设置页的三个选项看起来失灵。
      // lParam 指向变化的区域名字符串（本消息专属语义，不是普通指针参数），其它设置变化
      // 也会广播，所以必须先比对再动手；系统可能连发多条，重算主题本身是幂等的。
      if (lParam && g_ui.settings.theme == ThemeMode::System &&
          std::wcscmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
        settings_host::apply_theme(g_ui);  // 重读注册表 → 换 Palette + 标题栏 + 输入框配色
        runtime::invalidate();
      }
      break;
    }
    case WM_MOUSEMOVE: {
      // 滑块拖拽优先：带捕获期间不更新 hover（否则光标滑出滑块就会丢高亮），
      // 只把鼠标 x 换算成数值并重绘；真正下发延迟到 WM_LBUTTONUP。
      if (g_drag.active) {
        update_slider_from_cursor(
            dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam))));
        runtime::invalidate();
        return 0;
      }
      // 首次进入或 MOUSELEAVE 之后重新注册 hover 追踪
      if (!g_mouse_tracked) {
        TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd, 0};
        if (TrackMouseEvent(&t)) g_mouse_tracked = true;
      }
      // 鼠标坐标为物理像素，命中表在逻辑坐标系，先 ÷scale 还原
      const HitTarget* target = g_hits.hit_target(
          dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam))),
          dpi::to_logical(static_cast<int>(GET_Y_LPARAM(lParam))));
      Cmd hover = target ? target->id : CMD_NONE;
      // 模态：对话框打开时屏蔽底层命中（原先点击遮罩外会误触页面按钮）
      if (g_ui.dialog.is_open() && !passes_dialog_modal(hover)) {
        hover = CMD_NONE;
        target = nullptr;  // 模态下连提示一起屏蔽（draw_tooltip 也会再兜一层）
      }
      if (hover != g_ui.hover_id) {
        g_ui.hover_id = hover;
        set_hover_target(g_ui, target);
        runtime::invalidate();
      }
      return 0;
    }
    case WM_MOUSEWHEEL: {
      // 仅内容超出可视区时滚动（目前设置页需要）
      if (g_ui.scroll.max_offset > 0) {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const float step = 48.0f;  // 单格约 3 行
        g_ui.scroll.offset -= delta / static_cast<float>(WHEEL_DELTA) * step;
        if (g_ui.scroll.offset < 0) g_ui.scroll.offset = 0;
        if (g_ui.scroll.offset > g_ui.scroll.max_offset) {
          g_ui.scroll.offset = g_ui.scroll.max_offset;
        }
        runtime::invalidate();
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      g_ui.hover_id = CMD_NONE;
      clear_hover_tooltip(g_ui);
      g_mouse_tracked = false;  // 复位：下次 MOUSEMOVE 重新注册追踪
      runtime::invalidate();
      return 0;
    case WM_LBUTTONDOWN: {
      // 按下即收起提示：气泡浮在被指控件旁边，按住时留着会挡视线；清掉文案后
      // 在鼠标移出当前目标之前不会重弹（见 clear_hover_tooltip 注释）。
      if (g_ui.hover_tooltip_shown) {
        clear_hover_tooltip(g_ui);
        runtime::invalidate();
      }
      // 只有滑块在这里处理（按下即跳值并开始拖拽）；普通按钮仍走 WM_LBUTTONUP 派发，
      // 保持「按下后移开再松手即取消」的既有手感。
      const float px = dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam)));
      const float py = dpi::to_logical(static_cast<int>(GET_Y_LPARAM(lParam)));
      Cmd id = g_hits.hit_test(px, py);
      if (g_ui.dialog.is_open() && !passes_dialog_modal(id)) id = CMD_NONE;
      if (!is_slider_command(static_cast<int>(id))) return 0;
      g_drag.active = true;
      g_drag.id = id;
      g_drag.hwnd = hwnd;
      SetCapture(hwnd);
      g_ui.hover_id = id;  // 拖拽期间保持高亮，视觉上「按住」不丢
      update_slider_from_cursor(px);
      runtime::invalidate();
      return 0;
    }
    case WM_LBUTTONUP: {
      // 拖拽结束：以松手位置为准，释放捕获后再下发（不入队普通命令）
      if (g_drag.active) {
        update_slider_from_cursor(
            dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam))));
        commit_slider_drag();
        return 0;
      }
      // 鼠标坐标为物理像素，命中表在逻辑坐标系，先 ÷scale 还原
      Cmd id = g_hits.hit_test(dpi::to_logical(static_cast<int>(GET_X_LPARAM(lParam))),
                               dpi::to_logical(static_cast<int>(GET_Y_LPARAM(lParam))));
      if (g_ui.dialog.is_open() && !passes_dialog_modal(id)) id = CMD_NONE;
      dispatch_command(id, g_ui, *g_app, hwnd);
      edit_fields::update_visibility(g_ui);
      runtime::invalidate();
      return 0;
    }
    case WM_CAPTURECHANGED:
      // 捕获被系统/其它窗口抢走（Alt+Tab、被弹窗抢占、拖拽期间窗口失活等）：
      // 必须同步清掉拖拽态，否则下一次 WM_MOUSEMOVE 会继续按旧轨迹改数值。
      if (g_drag.active) {
        g_drag = SliderDrag{};
        clear_slider_drag_state(g_ui.display);
        runtime::invalidate();
      }
      return 0;
    case WM_TIMER: {
      // 表头定时器（3.12.3）：独立的一档，只做「取电平快照 + 变了才重绘」，不跑任何逻辑。
      // 必须放在 kTimerUI 的判断**之前** —— 两者是同一个窗口上的两个定时器。
      if (wParam == kTimerMeter) {
        tick_meter();
        return 0;
      }
      if (wParam != kTimerUI) break;
      // 调度线程投递的事件（计划进入提前量窗口 / 即将执行）：本拍转成 Toast / 系统通知 / 浮层。
      // 放在本拍靠前位置，早于下面的 Grace 到期处理，避免同拍内事件顺序反直觉。
      drain_scheduler_notices();
      program_host::run_due_program_schedules(g_ui);
      // 软件控制页在途请求兜底：结果久不回（工作线程异常 / 消息丢失）时解除按钮禁用，
      // 否则「启动中 / 关闭中」会把该行永久锁死。正常路径不会命中这里。
      if (program_host::expire_pending(g_ui) > 0) {
        toast_queue().push("启停请求超时未返回，请刷新后重试", Tone::Caution);
        runtime::invalidate();
      }
      // 休眠 / 睡眠倒计时到期。判定走 power_countdown::evaluate（now >= deadline 才 Fire，
      // 心跳迟到时补执行），窗口最小化到托盘也不受影响 —— 本拍由 WM_TIMER 驱动，
      // 与可见性、绘制帧无关。
      if (g_ui.dialog.kind == DlgKind::Grace &&
          power_countdown::evaluate(true, now_ms(), g_ui.dialog.grace_deadline_ms) ==
              power_countdown::Tick::Fire) {
        execute_power_action(g_ui);
      }
      // 息屏 3 秒倒计时：到期真正息屏，期间检测到键鼠输入即取消。复用这拍 200ms 心跳
      // （不新开定时器）；起停的状态变化由 commands 侧 invalidate 立即反映。
      tick_monitor_off_countdown(g_ui);
      // 闲置检测（3.19.0）：每拍推进（取键鼠空闲 → 需要时入队一次活动探测 → 执行动作 /
      // 恢复亮度）。放在重绘门控之前 —— 它是「每拍逻辑」，与主窗口要不要重画无关。
      idle_watch::tick(g_ui);
      // 定时亮度（3.22.0）：到期判定 → 只**入队** display_host 写亮度（DDC/WMI 单屏数百毫秒，
      // 绝不能在这拍里同步写）。放在 idle_watch 之后：同拍撞车时以显式计划为准 ——
      // display_host 的 apply 槽是覆盖式的，后入队的顶掉先入队的。
      bright_schedule_host::tick(g_ui);
      // 键鼠禁用（3.21.0）：反悔窗口到期落地 → 锁定到期自动解除 → 镜像回读。
      // 同样放在重绘门控之前：到期解除与主窗口要不要重画无关（隐藏到托盘也必须解除）。
      tick_input_lock(g_ui);
      // 性能监控（3.20.0）：按需起停采样线程 + 采样到达时补帧 + 取走结束进程的结果。
      // 同样是「每拍逻辑」，与主窗口要不要重画无关，因此放在重绘门控之前。
      tick_metrics(hwnd);
      // 高温守卫：门控 → 越线确认 → 30s 倒计时 → 触发（先清保持清醒、再执行电源动作）。
      // 必须在 tick_metrics 之后：它要用这一拍刚确认过的采样快照。
      tick_thermal_guard();
      // 贴底悬浮条：按开关显示/隐藏，并在采样有新数据时重绘。
      // 放在这一拍里而不是自建定时器：数据本来就是一秒一拍的，
      // 多一个定时器只会多一份「什么时候该重绘」的判断。
      overlay_taskbar::set_enabled(g_ui.metrics.overlay_enabled);
      overlay_taskbar::tick();
      // 悬停任务栏按钮的占用提示（需求第 8 条原话那个手势）。
      // 检测在它自己的线程里做（UIA 命中一次几十毫秒，放在这里会把界面拖卡）。
      taskbar_tip::set_enabled(g_ui.metrics.taskbar_tip_enabled);
      // 通知区第三方托盘图标那一类是否也弹（3.20.6）：独立开关，每拍同步给检测线程。
      // 系统图标不受它影响（那一类永远不弹，判据见 gui/taskbar_tip_math.h）。
      taskbar_tip::set_tray_icons_enabled(g_ui.metrics.tray_tip_enabled);
      taskbar_tip::tick();
      {
        // 提示期内每拍刷新（「N 秒后息屏」的秒数要动），提示消失的那一拍再补一次，
        // 把文案清掉。主窗口与面板都要（面板是独立窗口，主窗口的重绘带不上它）。
        const bool hint_now = monitor_off_hint_active(g_ui.display, now_ms());
        if (hint_now || g_monitor_off_hint_last_tick) {
          runtime::invalidate();
          quick_panel::invalidate();
        }
        g_monitor_off_hint_last_tick = hint_now;
      }
      {
        // 闲置检测的状态行同理：倒计时秒数要跳（由上面的 subsecond 门控覆盖），
        // 提示消失的那一拍再补一次，把文案清掉。
        const bool idle_hint_now = idle_watch::hint_active(g_ui, now_ms());
        if (idle_hint_now || g_idle_hint_last_tick) runtime::invalidate();
        g_idle_hint_last_tick = idle_hint_now;
      }
      // 声音锁的电平取用与表头重绘**不在这里**：它们挂在独立定时器 kTimerMeter 上
      // （见 tick_meter）。逻辑心跳只负责与表头无关的事（见上方注释与 paint_cadence.h）。
      // 配置写入防抖：到期落盘（窗口销毁时另行强制 flush）
      settings_host::flush_persist(g_ui);
      // 计划持久化：调度器修订号变了就标脏并防抖落盘（计划增删改、到期执行、重复续排都在内）。
      plan_host::tick(g_ui, *g_app);
      // 升级残留（hibernate-ctl.old.exe / .new.exe）即时清理：启动那次删除时旧进程
      // 往往还活着（.old 正是它的映像），旧进程一退出这一拍就能删掉，不必等下次启动。
      // 安装期间必须跳过：自替换进行中 .old 是回滚副本（见 updater::tick_cleanup）。
      if (!g_ui.update.installing) updater::tick_cleanup();
      // 悬浮提示延时到点：软件控制页是静态页（tick_paint_cadence 不为其触发重绘），
      // 少了这次主动重绘，提示永远不会出现 —— 别把它当成「needs_live_repaint 的重复」删掉。
      // 拖拽中不弹（滑块按住时鼠标一直停在控件上，弹气泡纯属打扰）。
      if (!g_ui.hover_tooltip_shown && !g_ui.hover_tooltip.empty() && !g_drag.active &&
          now_ms() - g_ui.hover_since_ms >= kTooltipDelayMs) {
        g_ui.hover_tooltip_shown = true;
        runtime::invalidate();
      }
      // 全局热键录制超时兜底（3.16.0）：复用这拍 200ms 心跳，不新开定时器 ——
      // 没有它，用户点完「录制」去干别的，录制态会一直挂着并吞掉所有按键。
      expire_hotkey_recording(g_ui, now_ms());
      // 置顶倒计时提醒浮层：每拍重算视图（显示条件包含「主窗口是否被看着」，用户中途点回
      // 主窗口就该自动收起）。刻意不放进下面的重绘门控里 —— 那是主窗口的重绘节拍开关，
      // 与浮层（独立窗口、重绘自管）无关。空闲档下浮层收起最坏晚 1s，可接受。
      tick_power_alert();
      // 热键 OSD：每拍算 alpha / 到点隐藏。与上面的浮层同理，刻意不放进下面的重绘门控
      // —— 门控只管主窗口重绘，OSD 是独立窗口、重绘自管。
      osd::update();
      // 重绘门控 + 动态调档（原 needs_live_repaint 的唯一调用点，契约见 gui/paint_cadence.h）：
      // 前台仅亚秒内容每拍重绘、纯秒级页跨秒才重绘；后台/隐藏降空闲档。倒计时到期、
      // 对话框、Toast、远程指令等仍会经 runtime::invalidate() 即时重绘，不受门控影响。
      if (tick_paint_cadence(hwnd)) runtime::invalidate();
      return 0;
    }
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_KEYDOWN:
    case WM_KEYUP: {
      // ── 全局热键录制捕获（3.16.0）──────────────────────────────────────
      // 放在最前面，且**早于对话框 Esc 与内置 Ctrl 快捷键**：
      //   · 录制态下 Esc 必须只取消录制，不能顺手把对话框关掉；
      //   · 录制态下 Ctrl+3 必须被录成一条绑定，而不是同时切到唤醒页；
      //   · Alt 组合只发 WM_SYSKEYDOWN（不发 WM_KEYDOWN），漏掉它 Alt+X 类根本录不到。
      // 抬起事件也要过：滚轮类绑定正是靠「最后按下的修饰键抬起」来提交的。
      if (g_ui.settings.hotkey_recording >= 0) {
        const bool key_down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
        const bool sys_key = (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP);
        if (capture_hotkey_key(g_ui, static_cast<int>(wParam), sys_key, key_down)) {
          edit_fields::update_visibility(g_ui);
          runtime::invalidate();
          return 0;
        }
      }
      // 非录制态：抬起事件没有我们的处理逻辑，交回 DefWindowProc。
      if (msg == WM_KEYUP || msg == WM_SYSKEYUP) break;
      // Esc 关对话框；升级下载中除外（关掉就看不到进度，也无法取消已入队的安装）
      // 就地展开的下拉（文件名模板）优先吃掉 Esc：只收起下拉，不切页、不关主窗口。
      if (wParam == VK_ESCAPE && g_ui.page == Page::Screenshot &&
          g_ui.screenshot.template_dropdown_open) {
        g_ui.screenshot.template_dropdown_open = false;
        runtime::invalidate();
        return 0;
      }
      if (wParam == VK_ESCAPE && g_ui.dialog.is_open()) {
        if (g_ui.update.installing) return 0;
        // 与对话框上的「取消」按钮同一条路径：倒计时被取消时要播报「已取消 X」。
        cancel_power_countdown(g_ui);
        return 0;
      }
      // Ctrl+1..4 切页、Ctrl+N 新建
      const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (ctrl && dispatch_shortcut(static_cast<int>(wParam), ctrl, g_ui)) {
        // 切页后立即刷新输入控件可见性（原先要等下一次鼠标点击才出现）
        edit_fields::update_visibility(g_ui);
        runtime::invalidate();
        return 0;
      }
      break;
    }
    case WM_CLOSE:
      // 最小化到托盘或退出
      if (g_ui.settings.minimize_to_tray) {
        ShowWindow(hwnd, SW_HIDE);
        return 0;
      }
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      settings_host::flush_persist(g_ui);  // 退出前落盘未写入的配置
      if (g_app != nullptr) plan_host::flush(g_ui, *g_app);  // 退出前落盘未写入的计划
      bright_schedule_host::flush(g_ui);   // 退出前落盘未写入的定时亮度计划
      // 键鼠禁用（3.21.0）：窗口销毁前立刻解锁 + 注销会话通知。
      // 解锁本身在 run() 的清理序列里还会做一次（input_lock::stop），这里先做是因为
      // 「窗口都没了还挡着键鼠」是纯粹的失控：钩子回调不再有任何界面能撤回它。
      release_input_lock(g_ui, nullptr);
      WTSUnRegisterSessionNotification(hwnd);
      runtime::main_hwnd.store(nullptr);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

// ───────────────────────── 公共 API（window.h 声明） ─────────────────────────

void request_refresh() {
  if (const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed)) {
    PostMessageW(hwnd, kMsgTrayAction, static_cast<WPARAM>(TrayAction::Refresh), 0);
  }
}

void request_quit() {
  // 与托盘菜单「退出」共用 TrayAction::Quit 这一个实现点（handle_tray_action）：
  // 退出序列（running=false → DestroyWindow → WM_DESTROY 落盘 → PostQuitMessage）
  // 只此一份，调用方（托盘线程、快捷面板）一律只投递消息。
  if (const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed)) {
    PostMessageW(hwnd, kMsgTrayAction, static_cast<WPARAM>(TrayAction::Quit), 0);
  }
}

void toast(const std::string& text, const std::string& tone) {
  toast_queue().push(text, toast_tone_from_string(tone));
  runtime::invalidate();
}

// ───────────────────────── 生命周期 ─────────────────────────

int run(GuiContext ctx) {
  g_app = ctx.app;
  runtime::running.store(true);
  runtime::stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);

  // COM（STA）：WASAPI 音量控制（volume.cpp）在 UI 线程执行需要。
  // RPC_E_CHANGED_MODE 等异常情况由 volume.cpp 内的 ScopedCom 各自兼容。
  const bool com_initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));

  // GDI+ 初始化（失败则直接退出，避免后续绘制崩溃）
  Gdiplus::GdiplusStartupInput gdi_input;
  ULONG_PTR gdi_token = 0;
  if (Gdiplus::GdiplusStartup(&gdi_token, &gdi_input, nullptr) != Gdiplus::Ok) {
    if (runtime::stop_event) {
      CloseHandle(runtime::stop_event);
      runtime::stop_event = nullptr;
    }
    runtime::running.store(false);
    return 1;
  }

  // 载入设置与设备身份
  const auto settings = config_store::load_settings();
  settings_host::load(g_ui);
  // 调试开关（见 GuiContext 的说明）：都是进程级一次性设置，不落盘、不影响配置文件。
  if (ctx.debug_no_lock) power::set_lock_dry_run(true);
  if (ctx.debug_idle_sec > 0) {
    // 阈值用「分钟」表达（配置口径）：N 秒向上取整到分钟（--debug-idle=30 也至少 1 分钟），
    // 再走 normalize_minutes 钳到 1~120 边界。
    // 只写 debug_idle_minutes 这个内存覆盖：minutes 是 settings_host::persist 序列化的配置
    // 值（s["idleMinutes"]），任何一次 schedule_persist（切档 / 换主题 / 托盘开关 / 升级提示）
    // 都会在 2 秒后把它写进用户的 config.toml，调试值就此活过这次运行。
    g_ui.idle_watch.debug_idle_minutes =
        idle_watch_math::normalize_minutes((ctx.debug_idle_sec + 59) / 60);
  }
  program_host::init(g_ui, settings);
  // 定时亮度（3.22.0）：读回 brightness-schedules.json，已过期的条目顺延（重复）或标记过期
  // （一次性）。必须在首帧绘制前完成，否则卡片会先空一下再出现计划。
  bright_schedule_host::init(g_ui);
  // 计划持久化：读回 plans.json（剪枝 7 天）并让调度器恢复计划（未来到期的唤醒尽力重布防）。
  // 放在 settings_host::load 之后：唤醒页的「重复方式 / 定点时刻」是 UI 意图，与计划条目
  // 互相独立，但两者都要在首帧绘制前就绪。
  if (g_app != nullptr) plan_host::init(g_ui, *g_app);

  // 升级自替换会留下 hibernate-ctl.old.exe / .new.exe（运行中的 exe 无法删除）。
  // 越早尝试清理越好：此时还没有任何文件句柄占用它们。删不掉的（旧进程还活着，
  // .old 正是它的映像）由 WM_TIMER 每拍重试，见 updater::tick_cleanup。
  updater::cleanup_previous_version();

  // --force-dpi=N：必须在任何 dpi::refresh() 之前设置，否则会被真实 DPI 覆盖。
  if (ctx.force_dpi != 0) dpi::set_forced(ctx.force_dpi);

  // --screenshot=path：离屏渲染一帧存 PNG 后直接退出。不创建窗口、不进消息循环，
  // 因此可以在无 4K 显示器的机器上配合 --force-dpi 验证 2 倍缩放下的几何正确性。
  if (!ctx.screenshot_path.empty() || ctx.paint_stress > 0 || !ctx.capture_test_path.empty() ||
      !ctx.debug_glyphs_path.empty() || ctx.debug_snap) {
  dpi::refresh(nullptr);
    // --debug-snap：元素识别自检（见 window.h 里这条开关的说明）。
    if (ctx.debug_snap) {
      RECT virt{};
      {
        std::vector<RECT> rects;
        if (!screenshot::monitor_rects(rects) || rects.empty()) {
          std::fprintf(stderr, "[debug-snap] 枚举显示器失败\n");
          return 2;
        }
        virt = rects[0];
        for (const RECT& rc : rects) {
          virt.left = std::min(virt.left, rc.left);
          virt.top = std::min(virt.top, rc.top);
          virt.right = std::max(virt.right, rc.right);
          virt.bottom = std::max(virt.bottom, rc.bottom);
        }
      }
      // 与 screenshot_overlay 建窗时同款的置顶全屏窗口（这里只要窗口存在，不需要内容）。
      static const wchar_t* kProbeClass = L"hibernate-ctl.snap.probe";
      WNDCLASSEXW wc{};
      wc.cbSize = sizeof(wc);
      wc.lpfnWndProc = ::DefWindowProcW;
      wc.hInstance = ::GetModuleHandleW(nullptr);
      wc.lpszClassName = kProbeClass;
      ::RegisterClassExW(&wc);
      HWND probe = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kProbeClass, L"probe",
                                     WS_POPUP, virt.left, virt.top, virt.right - virt.left,
                                     virt.bottom - virt.top, nullptr, nullptr,
                                     ::GetModuleHandleW(nullptr), nullptr);
      if (probe != nullptr) {
        ::ShowWindow(probe, SW_SHOWNOACTIVATE);
        ::Sleep(80);  // 等 DWM 真的把它放上屏幕
      }
      POINT pt{};
      ::GetCursorPos(&pt);
      int rc_out = 0;
      static const char* kLevelNames[3] = {"windows", "controls", "elements"};
      for (int level = 0; level < 2; ++level) {  // elements 档走 Daemon 线程，这里只测同步两档
        const auto chain = screenshot::snap::chain_at(
            pt, screenshot::snap::level_at(level), 300, probe);
        std::fprintf(stderr, "[debug-snap] %s: %d 个候选\n", kLevelNames[level],
                     static_cast<int>(chain.size()));
        for (const auto& c : chain) {
          std::fprintf(stderr, "    %ldx%ld @ (%ld,%ld) class=%ls\n", c.rc.right - c.rc.left,
                       c.rc.bottom - c.rc.top, c.rc.left, c.rc.top, c.cls.c_str());
        }
        if (chain.empty()) rc_out = 1;
      }
      if (probe != nullptr) ::DestroyWindow(probe);
      reset_font_cache();
      Gdiplus::GdiplusShutdown(gdi_token);
      if (com_initialized) CoUninitialize();
      if (runtime::stop_event) {
        CloseHandle(runtime::stop_event);
        runtime::stop_event = nullptr;
      }
      runtime::running.store(false);
      return rc_out;
    }
    // --debug-glyphs=PATH：18 个工具栏图标一行对照图（20px 与 30px 各一行，模拟窄/常规两种格子）。
    if (!ctx.debug_glyphs_path.empty()) {
      int rc = 0;
      const float cell = 30.0f;
      const int w = static_cast<int>(cell * 18.0f) + 24;
      const int h = static_cast<int>(cell * 2.0f) + 36;
      Gdiplus::Bitmap bmp(w, h, PixelFormat32bppARGB);
      Gdiplus::Graphics g(&bmp);
      Gdiplus::SolidBrush bg(Gdiplus::Color(255, 32, 32, 32));
      g.FillRectangle(&bg, 0, 0, w, h);
      screenshot_overlay::debug_render_glyphs(&g, 12.0f, 12.0f, cell);
      screenshot_overlay::debug_render_glyphs(&g, 12.0f, 12.0f + cell + 6.0f, cell * 0.8f);
      if (!save_png(&bmp, to_wide(ctx.debug_glyphs_path).c_str())) rc = 1;
      reset_font_cache();
      Gdiplus::GdiplusShutdown(gdi_token);
      if (com_initialized) CoUninitialize();
      if (runtime::stop_event) {
        CloseHandle(runtime::stop_event);
        runtime::stop_event = nullptr;
      }
      runtime::running.store(false);
      return rc;
    }
    // --capture-test=PATH：只验抓屏 + 编码这条链路（与 UI 渲染无关，先处理完直接返回）。
    if (!ctx.capture_test_path.empty()) {
      int rc = 0;
      screenshot::Snapshot snap;
      std::string error;
      const bool want_dxgi = g_ui.screenshot.backend != "gdi";
      const bool captured = screenshot::take(want_dxgi ? "dxgi" : "gdi", snap, error);
      if (!captured) {
        std::fprintf(stderr, "[capture-test] 抓屏失败：%s\n", error.c_str());
        rc = 1;
      } else {
        std::string save_error;
        const bool saved = screenshot::image_io::save_bgra(
            to_wide(ctx.capture_test_path), snap.bits, snap.vw, snap.vh, snap.pitch,
            screenshot_naming::Format::Png, 90, save_error);
        std::fprintf(stderr,
                     "[capture-test] backend=%s %dx%d tiles=%d gaps=%d %lldms 回退=%s 保存=%s\n",
                     snap.from_dxgi ? "dxgi" : "gdi", snap.vw, snap.vh,
                     static_cast<int>(snap.tiles.size()), snap.gaps ? 1 : 0,
                     static_cast<long long>(snap.grab_ms),
                     snap.backend_error.empty() ? "无" : snap.backend_error.c_str(),
                     saved ? "ok" : save_error.c_str());
        if (!saved) rc = 1;
      }
      screenshot::free_snapshot(snap);
      reset_font_cache();
      Gdiplus::GdiplusShutdown(gdi_token);
      if (com_initialized) CoUninitialize();
      if (runtime::stop_event) {
        CloseHandle(runtime::stop_event);
        runtime::stop_event = nullptr;
      }
      runtime::running.store(false);
      return rc;
    }
    if (!ctx.screenshot_page.empty()) {
      const auto page = page_from_name(ctx.screenshot_page);
      if (!page.has_value()) {
        std::fprintf(stderr, "[debug] 未知 --screenshot-page=%s\n", ctx.screenshot_page.c_str());
        reset_font_cache();
        Gdiplus::GdiplusShutdown(gdi_token);
        if (com_initialized) CoUninitialize();
        return 2;
      }
      g_ui.page = *page;
      // 一并把「上一页」也设成它，免得渲染帧里再走一次换页副作用（重置滚动、入队探测）。
      g_ui.scroll.last_page = *page;
      // 性能页要同步采一拍真实数据：离屏路径没有采样线程，不采的话截图上永远停在
      // 「正在采集第一拍…」——榜单行（结束按钮 + 不可结束的原因）整段绘制路径都没被
      // 走到，「截图看着没问题」就是假的。
      if (*page == Page::Metrics) metrics_host::sample_once_for_debug();
      // --screenshot-scroll=N：内容超出一屏的页面（设置 / 显示 / 计划中心 / 性能监控）
      // 下半部分在离屏路径下**永远看不到**，加这个参数才能验收整页。
      if (ctx.screenshot_scroll > 0) {
        g_ui.scroll.offset = static_cast<float>(ctx.screenshot_scroll);
      }
    }
    const int render_rc = debug_render_to_file(ctx.screenshot_path, ctx.paint_stress);
    reset_font_cache();
    Gdiplus::GdiplusShutdown(gdi_token);
    if (com_initialized) CoUninitialize();
    if (runtime::stop_event) {
      CloseHandle(runtime::stop_event);
      runtime::stop_event = nullptr;
    }
    runtime::running.store(false);
    return render_rc;  // 0 = 正常；3 = 命中表跨帧累积（debug_render_to_file 的绊线）
  }

  // 窗口类：WNDCLASSEX 才能挂 hIcon/hIconSm，否则 Alt+Tab / 任务栏只能用
  // 系统默认图标。图标从嵌入资源 IDI_APP_ICON 加载，32/16 覆盖标题栏和
  // 小图标场景（系统会按需缩放；多分辨率 .ico 在 4K 屏也是原生的）。
  HINSTANCE hinst = GetModuleHandleW(nullptr);
  HICON hIconBig = app_icon::load(32);
  HICON hIconSm  = app_icon::load(16);
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = wndproc;
  wc.hInstance = hinst;
  wc.hIcon = hIconBig;
  wc.hIconSm = hIconSm;
  wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  wc.lpszClassName = L"hibernate_ctl_main";
  RegisterClassExW(&wc);
  // 类注册用了我们加载的 HICON，但窗口创建后系统仍可能因为 DPI 变化、
  // 任务栏重启等原因清空 hIcon —— 显式 WM_SETICON 兜底，确保 Alt+Tab /
  // 任务栏拿到的是同一份资源；用完 DestroyIcon 还回去（LR_SHARED 关了，
  // 共享句柄才不需要 DestroyIcon；这里走的是拷贝语义）。
  // 这里只 SetIcon(hIcon, ICON_BIG/SMALL) 不会复制，必须保留 HICON 句柄到
  // 进程结束，所以不 DestroyIcon（系统会在窗口销毁时释放）。
  (void)0;

  // 窗口尺寸（居中）。WS_CLIPCHILDREN：子 EDIT 区域不参与父窗口每帧 BitBlt，
  // 否则输入框会被整幅背景覆盖造成闪烁。
  // 初始尺寸按主显示器 DPI 放大：DPI 感知进程里 CreateWindowEx 的坐标是物理像素，
  // 若仍传 960×680 逻辑值，4K 屏(200%)上窗口只会是桌面的约 1/4 大。
  dpi::refresh(nullptr);
  const int win_cx = dpi::to_physical(static_cast<float>(kWindowW));
  const int win_cy = dpi::to_physical(static_cast<float>(kWindowH));
  const int sw = GetSystemMetrics(SM_CXSCREEN);
  const int sh = GetSystemMetrics(SM_CYSCREEN);
  const int x = (sw - win_cx) / 2;
  const int y = (sh - win_cy) / 2;

  HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"睡鼠管家 · 电源计划",
                              WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, win_cx,
                              win_cy, nullptr, nullptr, wc.hInstance, nullptr);
  if (!hwnd) {
    Gdiplus::GdiplusShutdown(gdi_token);
    if (runtime::stop_event) {
      CloseHandle(runtime::stop_event);
      runtime::stop_event = nullptr;
    }
    runtime::running.store(false);
    return 1;
  }
  // 兜底 WM_SETICON：即使 WNDCLASSEX 已经设了 hIcon，少数场景（Vista 的
  // UAC 弹窗降级、远程桌面、第三方外壳）会忽略类图标。两次 SetIcon 把
  // ICON_BIG (32px 标题栏) / ICON_SMALL (16px 任务栏) 都明确给一次。
  SendMessageW(hwnd, WM_SETICON, ICON_BIG,   (LPARAM)hIconBig);
  SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIconSm);
  runtime::main_hwnd.store(hwnd);

  // 标题栏（非客户区）不归我们画：把当前主题同步给 DWM，深色模式下首帧就是暗色标题栏。
  // settings_host::load() 里那次 apply_theme() 发生在建窗之前，那时只能空操作，这里必须补一次。
  settings_host::apply_titlebar_theme();

  edit_fields::create(hwnd, g_ui);
  edit_fields::update_visibility(g_ui);

  // 托盘：回调只投递消息（kMsgTrayAction），动作统一回 UI 线程执行。
  // tooltip_text 回调从未被调用（tray::update_tooltip 无调用点），不再注册。
  tray::Callbacks tcbs;
  const auto post_tray = [](TrayAction a, LPARAM param = 0) {
    if (const HWND h = runtime::main_hwnd.load(std::memory_order_relaxed)) {
      PostMessageW(h, kMsgTrayAction, static_cast<WPARAM>(a), param);
    }
  };
  tcbs.toggle_window = [post_tray]() { post_tray(TrayAction::ToggleWindow); };
  tcbs.show_window = [post_tray]() { post_tray(TrayAction::ShowWindow); };
  tcbs.quick_hibernate = [post_tray](int m) {
    post_tray(TrayAction::QuickHibernate, static_cast<LPARAM>(m));
  };
  tcbs.power_action = [post_tray](const std::string& a) {
    post_tray(a == "hibernate" ? TrayAction::NowHibernate : TrayAction::NowSleep);
  };
  tcbs.goto_wake = [post_tray]() { post_tray(TrayAction::GotoWake); };
  tcbs.goto_settings = [post_tray]() { post_tray(TrayAction::GotoSettings); };
  tcbs.check_update = [post_tray]() { post_tray(TrayAction::CheckUpdate); };
  tcbs.quit = [post_tray]() { post_tray(TrayAction::Quit); };
  // 右键：不再弹原生菜单，而是弹出快捷控制面板（面板底部「更多 ⋯」再回那份菜单）。
  tcbs.quick_panel = [post_tray]() { post_tray(TrayAction::QuickPanel); };
  const bool tray_ready = tray::start(tcbs);

  runtime::claim_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  std::thread cloud_thread([]() { cloud_link::cloud_worker(g_ui); });

  // 升级推送工作线程：启动后延迟数秒首查，此后每 24h 一次；手动检查另走队列。
  // 与云端链路一样，结果经 PostMessage 回到 UI 线程消费，工作线程不碰 UiState。
  updater::start_worker(hwnd, kMsgUpdateReady, kMsgUpdateDone);

  // 显示与音量页后台执行器：亮度 DDC/CI、powercfg 诊断、息屏广播都在这里执行，
  // UI 线程绝不直接调用（见 display_host.h 的线程模型）。
  display_host::start(hwnd, kMsgDisplayResult);

  // 全局热键钩子线程（3.16.0）。与 display_host 同一时机：建窗之后、消息循环之前。
  // **默认关闭时一个钩子都不会被装上**（见 hotkey_host.h），因此这里的成本只是一个
  // 空闲阻塞在 GetMessage 上的线程。这也意味着 --screenshot 那种不建窗口的路径若要支持
  // 热键，得另找入口 —— 目前它不会走到这里。
  hotkey_host::start(hwnd, kMsgHotkey, kMsgHotkeyStatus);
  // 启动一行基线日志：版本 + 可执行文件路径 + PID。
  // 排查「热键/截图不对劲」时，第一个要排除的就是「你跑的不是你以为那个 exe」
  // （开机自启里留着旧副本时几乎必然发生）。
  {
    wchar_t exe[MAX_PATH * 2] = {0};
    ::GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(sizeof(exe) / sizeof(exe[0])));
    char utf8[MAX_PATH * 3] = {0};
    ::WideCharToMultiByte(CP_UTF8, 0, exe, -1, utf8, static_cast<int>(sizeof(utf8)), nullptr,
                          nullptr);
    debug_log::append(L"screenshot.log", std::string("app start version=") +
                                             HIBERNATE_CTL_VERSION + " pid=" +
                                             std::to_string(::GetCurrentProcessId()) + " exe=" +
                                             utf8);
  }

  // 键鼠禁用的钩子线程（3.21.0）：与上面同款「按需装钩」，两个开关都关时不装任何钩子。
  // 启动时必然是「未禁用」（启用状态不落盘），因此这里的成本只是一个空闲线程。
  input_lock::start(hwnd, kMsgInputLockUnlock, kMsgInputLockStatus);
  // 会话通知：锁屏 / 注销 / 切换用户 / 远程断开 → 自动解除（见 WM_WTSSESSION_CHANGE）。
  // 注册失败不致命（最坏情况是这几个时机不自动解除，仍有三条兜底：倒计时到期、
  // 紧急组合、休眠前的电源广播），因此不弹错误、不中断启动。
  WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION);

  // 声音锁的音频线程：常驻（是否采集/压制由 sound_lock 的原子开关决定，起停线程不跟着开关走）。
  // 启动时开关通常还是「关闭」（默认值），线程会先空转等开关，不占 CPU。
  sound_lock::start();

  // 软件控制页启停后台执行器：优雅关闭最长等 graceful_close_timeout_sec（默认 30s）、
  // 提权启动要等 UAC，UI 线程绝不直接调用（见 program_runner.h 的线程模型）。
  program_runner::start(hwnd, kMsgProgramResult);

  // --updated：由升级后的新进程启动时带上，给用户一次「升级成功」的确认反馈
  if (ctx.updated) {
    toast(std::string("已升级到 v") + HIBERNATE_CTL_VERSION, "success");
  }

  // --tray 且托盘可用 → 只留图标，不显示窗口；托盘注册失败则回退显示，
  // 避免出现「窗口没影、托盘也没图标」的隐形进程。
  const bool hide_on_start = ctx.start_hidden && tray_ready;
  if (!hide_on_start) {
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
  }
  if (!tray_ready) {
    //托盘注册失败**一律**提示，不只 --tray 启动时。
    //
    // 原来只在 ctx.start_hidden 为真时弹，于是无参数双击启动（窗口本来就显示）时
    // NIM_ADD 失败完全静默 —— 用户只看到「没有图标」，根本分不清是没注册上、
    // 还是注册上了但被收进了溢出区、还是 explorer 重启把它清掉了。
    // 托盘不可用是**功能缺失**（关窗口后程序还在、却找不回来），必须让用户知道。
    //
    // 文案按启动形态分两种：--tray 时窗口会藏起来（这才是「已显示主窗口」这句话有意义
    // 的场景）；正常启动时窗口本来就在，该说的是「托盘不可用，从窗口使用」。
    // 两行前缀都刻意写短：它后面还要接 last_error 的细节，而 toast 是单行不折行
    // （超宽时左端会被推出窗口外，见 process_integrity::low_integrity_advice 的注释）。
    const std::string why = tray::last_error();
    const std::string tail = why.empty() ? std::string() : ("：" + why);
    toast(ctx.start_hidden ? ("托盘图标创建失败，已显示主窗口" + tail)
                           : ("托盘图标创建失败，托盘不可用" + tail),
          "caution");
  }

  // UI 心跳定时器：初始周期按启动形态选档（--tray 启动即隐藏 → 直接进 Hidden 空闲档），
  // 此后由 tick_paint_cadence 按窗口关注度差量调档，分档契约见 gui/paint_cadence.h
  // （前台 200ms / 后台可见 1000ms / 隐藏不重绘，亚秒内容强制回 200ms）。
  g_timer_interval_ms = hide_on_start ? paint_cadence::kIdleIntervalMs
                                      : paint_cadence::kActiveIntervalMs;
  SetTimer(hwnd, kTimerUI, g_timer_interval_ms, nullptr);

  // --simulate-dpi-change=N：窗口显示后立刻模拟一次 DPI 切换，走完整的
  // WM_DPICHANGED 链路（字体缓存失效 → EDIT 字体重建 → 窗口按建议矩形调整 →
  // 托盘图标重建）。在没有第二块高 DPI 显示器时用于验证切换路径不崩、不错位。
  if (ctx.simulate_dpi_change != 0) {
    RECT wr = {};
    GetWindowRect(hwnd, &wr);
    const unsigned old_dpi = dpi::current();
    dpi::set_forced(ctx.simulate_dpi_change);
    const int nw = MulDiv(wr.right - wr.left, static_cast<int>(ctx.simulate_dpi_change),
                          static_cast<int>(old_dpi));
    const int nh = MulDiv(wr.bottom - wr.top, static_cast<int>(ctx.simulate_dpi_change),
                          static_cast<int>(old_dpi));
    RECT suggested = {wr.left, wr.top, wr.left + nw, wr.top + nh};
    SendMessageW(hwnd, WM_DPICHANGED, MAKEWPARAM(ctx.simulate_dpi_change, ctx.simulate_dpi_change),
                 reinterpret_cast<LPARAM>(&suggested));
  }

  // --debug-thermal=N：高温守卫干跑（强制越线 + 放行保持清醒门控 + 倒计时 N 秒）。
  // 本路径已在上游置上 power_remind 的干跑标志，因此最终那一步不会真的挂起系统。
  if (ctx.debug_thermal_sec > 0) {
    thermal_guard::set_debug_thermal_seconds(ctx.debug_thermal_sec);
  }

  // --debug-overlay：强制展开悬浮条（展开形态平时只由鼠标移入触发，截图路径碰不到它）
  if (ctx.debug_overlay) {
    overlay_taskbar::set_debug_expanded(true);
  }
  // --debug-tip=NAME：强制显示悬停占用提示（「悬停任务栏按钮」这个手势截图路径做不到）
  if (!ctx.debug_tip_name.empty()) {
    taskbar_tip::set_debug_forced(ctx.debug_tip_name);
  }
  // --debug-uia-trace：把悬停检测看到的 UIA 原始数据写进 <app_data>\uia_trace.log。
  // 内部会顺带把检测线程拉起来（配置里 taskbarTipEnabled 关着也能用），并且期间不会被
  // 每拍的配置同步关掉 —— 见 taskbar_tip::set_debug_trace / set_enabled 的注释。
  if (ctx.debug_uia_trace) {
    taskbar_tip::set_debug_trace(true);
  }

  // --debug-no-suspend=N：干跑一次休眠倒计时（进程级已禁止真的挂起，见 power_remind::dry_run）。
  // 此时主窗口按 --tray 隐藏，因此走的是「用户没看着窗口」这条路径 —— 也就是置顶浮层。
  // 这是验证浮层唯一可行的入口：--screenshot 离屏路径不创建窗口，拍不到它。
  if (ctx.debug_no_suspend_sec > 0) {
    const int64_t countdown_ms = static_cast<int64_t>(ctx.debug_no_suspend_sec) * 1000;
    begin_power_countdown(g_ui, "hibernate", /*from_remote=*/true, countdown_ms);
  }
  // 消息循环
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  // 清理
  runtime::running.store(false);
  if (runtime::stop_event) SetEvent(runtime::stop_event);  // 立即唤醒云端线程
  KillTimer(hwnd, kTimerUI);
  tray::stop();
  if (cloud_thread.joinable()) cloud_thread.join();
  // 云端线程已 join，不再有人等待该事件，此时关闭是安全的（句柄只有这一份持有者）
  if (runtime::claim_event) {
    CloseHandle(runtime::claim_event);
    runtime::claim_event = nullptr;
  }
  updater::stop_worker();  // 下载在数据块之间检查停止标志，join 不会长时间阻塞
  // 声音锁线程：先停它再停 display_host —— 它退出时会把压过的会话音量写回基准值，
  // 必须赶在 COM（CoUninitialize）与 GDI+ 反初始化之前完成，否则可能留下半音量的会话。
  sound_lock::stop();
  display_host::stop();    // 等到当前 DDC 调用结束，保证线程不活过 COM/GDI+ 反初始化
  // 性能监控采样线程与「结束进程」工作线程（3.20.0）：与 display_host 同批收掉。
  // 两条线程都只做 Win32 / 驱动调用，但绝不能让它们活过 GDI+ 与字体缓存的反初始化
  // （采样线程持有的 Collector 里还有 GPU 后端的 DLL 句柄）。
  metrics_host::stop();
  // 全局热键钩子：排在 CoUninitialize / GdiplusShutdown 之前停掉。它本身不碰 COM 与
  // GDI+，唯一的硬约束是不能活过窗口销毁 —— 钩子投递要用的 HWND 在 WM_DESTROY 里已置空，
  // 残留的钩子会一直白挂在系统钩子链上直到进程退出。
  // 与 display_host::stop() 的先后无所谓（消息循环已结束，不会再有 kMsgHotkey 被处理）。
  // 键鼠禁用钩子：必须排在 hotkey_host::stop() 之前 —— 它挡的是用户的输入通道，
  // 一旦在收尾序列里滞留下来，后面所有清理（含落盘）都在「键鼠还在被挡」的状态下进行。
  // stop() 内部先 release（卸钩）再 join，因此不会把锁定带出调用方。
  input_lock::stop();
  hotkey_host::stop();
  program_runner::stop();  // 置中断标志：正在等关闭的工作线程最多再等一个轮询间隔（~250ms）
  // 面板与置顶浮层是第二 / 第三个窗口：先于字体缓存与 GDI+ 反初始化销毁（它们的位图与自绘
  // 都依赖 GDI+）。顺序无所谓，但都不能挪到 reset_font_cache() 之后。
  quick_panel::teardown();
  power_alert::teardown();
  osd::teardown();  // 第四个顶层窗：与面板 / 提醒浮层一样，不能活过字体缓存与 GDI+ 反初始化
  overlay_taskbar::teardown();  // 第五个顶层窗（贴底悬浮条），同一条约束
  taskbar_tip::teardown();      // 第六个顶层窗（悬停占用提示），还会停掉 UIA 检测线程
  // 截图覆盖层与贴图窗口（3.23.0）：都必须先于 reset_font_cache / GdiplusShutdown。
  // 覆盖层内还挂着一个 UIA 识别线程（Daemon），shutdown 里先 join 再销毁窗口 ——
  // 否则它可能往已销毁的 HWND 投消息（与 taskbar_tip 同一类事故）。
  screenshot_host::shutdown();
  edit_fields::teardown();
  release_backbuffer();
  if (runtime::stop_event) {
    CloseHandle(runtime::stop_event);
    runtime::stop_event = nullptr;
  }
  runtime::main_hwnd.store(nullptr);
  if (com_initialized) CoUninitialize();
  // 在 GdiplusShutdown 之前释放字体缓存：字体是 GDI+ 对象，若留到 CRT 退出阶段才
  // 析构，GDI+ 已关闭，会访问冲突导致进程以 0xC0000005 结束。
  reset_font_cache();
  if (gdi_token) Gdiplus::GdiplusShutdown(gdi_token);
  return 0;
}

// 注意：本函数必须留在 window.cpp 的**匿名命名空间之外**（那个 namespace 从文件中部一直
// 覆盖到 run() 之前）—— 落进去会变成内部链接，main.cpp 引用它就报 LNK2019，
// 而报错信息只会说「无法解析的外部符号」，不会指出是匿名命名空间导致的。
// --debug-kill=PID 的实现。刻意**逐步复用生产链路**，而不是另写一条「差不多」的：
// 判定与执行各只有一份实现，验证才有意义（写两条等于验证了另一条）。
int debug_kill_probe(unsigned long pid) {
  const uint32_t target_pid = static_cast<uint32_t>(pid);
  if (!metrics::process_alive(target_pid)) {
    std::fprintf(stderr, "[debug-kill] pid=%lu 不在运行（或无权查询）\n", pid);
    return 1;
  }

  std::string name;
  std::string path;
  const bool readable = metrics::query_process(target_pid, name, path);
  metrics_math::KillTarget target;
  target.pid = target_pid;
  target.name = name;
  target.path = path;
  target.openable_medium = readable;
  // 名字取自同一个进程对象，等价于「下发的 expected_name 与实际名字一致」。
  // 「名字对不上」这条判据由 test_metrics_kill_rules 直接钉住，这里不重复造场景。
  target.name_matches = readable;
  target.is_self = target_pid == GetCurrentProcessId();

  const metrics_math::KillDecision decision = metrics_math::evaluate_kill(target);
  std::fprintf(stderr, "[debug-kill] pid=%lu name=\"%s\" 可读=%d 判定=%s%s\n", pid, name.c_str(),
               readable ? 1 : 0, decision.allowed ? "允许" : "拒绝：", decision.reason);
  if (!decision.allowed) return 1;

  if (!metrics_host::request_kill(target_pid, name)) {
    std::fprintf(stderr, "[debug-kill] 已有一次结束操作在途\n");
    return 1;
  }

  metrics_host::KillResult result;
  for (int i = 0; i < 120; ++i) {  // 最多等 12 秒：宽限 3 秒 + 进程树终止与收尾
    Sleep(100);
    if (metrics_host::take_kill_result(result)) break;
  }
  std::fprintf(stderr, "[debug-kill] 结果：%s\n",
               result.message.empty() ? "（超时未取到结果）" : result.message.c_str());
  // 本路径没有消息循环，也没有采样线程；显式收尾结束进程的线程后再返回。
  metrics_host::stop();
  return result.ok ? 0 : 1;
}

}  // namespace gui
