// 命令分派实现。
#include "gui/commands.h"

#include <algorithm>
#include <string>
#include <filesystem>
#include <vector>

#include <shellapi.h>

#include "clock_hm.h"
#include "config_store.h"
#include "device_auth.h"
#include "gui/bright_schedule_host.h"
#include "gui/cloud_link.h"
#include "gui/display_host.h"
#include "gui/hotkey_host.h"
#include "gui/idle_watch.h"
#include "gui/input_lock.h"
#include "gui/input_lock_math.h"
#include "gui/overlays.h"
#include "gui/edit_fields.h"
#include "gui/metrics_host.h"
#include "gui/monitor_off_countdown.h"
#include "gui/osd.h"
#include "gui/power_countdown.h"
#include "gui/runtime.h"
#include "gui/screenshot_host.h"
#include "gui/settings_host.h"
#ifdef HIBERNATE_CTL_WINUI_SETTINGS
#include "gui/winui_settings.h"
#endif
#include "screenshot/image_io.h"
#include "gui/slider_math.h"
#include "gui/thermal_guard.h"
#include "gui/window.h"
#include "gui/program_host.h"
#include "gui/program_picker.h"
#include "gui/program_toast_rules.h"
#include "gui/tray.h"
#include "metrics.h"
#include "power.h"
#include "power_remind.h"
#include "scheduler.h"
#include "sound_lock.h"
#include "sound_lock_math.h"
#include "timeutil.h"
#include "updater.h"
#include "wake_policy.h"
#include "wake_repeat.h"

namespace gui {

namespace {

// ── 共享动作 ──

// 明早 08:00 的 epoch ms（解析为今天 08:00 时顺延一天）
int64_t tomorrow_at_0800() {
  int64_t due = timeutil::resolve_at("08:00", now_ms(), power::local_offset_ms());
  if (due <= now_ms()) due += 86400000;
  return due;
}

// 电源动作倒计时的标题文案（窗口内 Toast 与操作中心通知共用一份）。
// 左侧必须是 std::string：action_label 返回 const char*，写成 "前缀" + label 会退化成
// 指针运算（const char[] 与 const char* 相加没有 std::string 的重载）。
std::string power_headline(const std::string& action, bool from_remote, int64_t countdown_ms) {
  return std::string(from_remote ? "收到远程指令：" : "") +
         std::to_string(countdown_ms / 1000) + " 秒后进入" +
         power_countdown::action_label(action);
}

// 把某个原生 EDIT 的当前文本拉回 UiState 的绑定字段。
//
// 为什么必须显式读一次：EDIT 的文本只在 **WM_KILLFOCUS** 时才写回绑定（见 edit_fields 的
// edit_proc），而各页的确认按钮都是主窗口自绘的 —— 点击落在主窗口客户区，鼠标消息被主窗口
// 自己消费掉（window.cpp 的 WM_LBUTTONDOWN/UP 都直接 return 0，从不走 DefWindowProc），系统
// 不会把焦点从输入框移走。于是控件**从未失焦、绑定一直停在上一次写回的文本**上：用户改完
// 数字直接点按钮，用的就是改之前的值（有生效中的重复日程时尤其像「点了没反应」，因为旧值
// 恰好是上一次生效的那个钟点）。
// 与 settings_host::apply_*（「显式读一次输入框（失焦时 binding 也会同步，这里兜底覆盖）」）
// 同一范式：确认按钮点下前一律显式读一次输入框，以控件里的当前文本为准，不依赖失焦时机。
void pull_edit_text(const char* name, std::string& mirror) {
  if (auto text = edit_fields::text_of(name)) mirror = *text;
}

// ── 「选择时刻」弹层（3.15.0，取代原生的 DTP 时间选择器）──
//
// 为什么要有它：原生 DTP 不吃 WM_CTLCOLOREDIT，深色主题下永远是一块白底输入框，
// 且内边距 / 字体 / 边框都没法和自绘界面统一（详见 version.h 3.15.0）。
// 现在钟点是普通 EDIT 文本 + 一个自绘的时/分网格面板：面板跟随主题，输入框仍可直接敲。

// 弹层作用的目标字段：0 = 计划中心的 plan_time，1 = 唤醒页的 wake_at，2 = 定时亮度的
// bright_plan_time（3.22.0）。刻意只认编号不认页面 —— 面板本身与目标无关（overlays.cpp
// 只读 hour/minute），新增一个目标只需在这里与它的两个读写点各加一路。
const char* time_picker_field(int target) {
  switch (target) {
    case 1: return "wake_at";
    case 2: return "bright_plan_time";
    default: return "plan_time";
  }
}

// 目标字段在 UiState 里的镜像。返回引用是为了让「读回 / 写回」两处共用同一份映射：
// 两份 switch 各写一遍，加第三个目标时就必然有一处漏掉（表现为「选完时刻没生效」）。
std::string& time_picker_mirror(UiState& st, int target) {
  switch (target) {
    case 1: return st.wake_at;
    case 2: return st.bright_schedule.time;
    default: return st.plan_center.time;
  }
}

// 打开弹层：初值取目标输入框的**当前文本**（先显式读一次控件，原因见 pull_edit_text）。
// 解析失败（空框 / 手改坏值）兜 08:00：面板必须有一格是选中的，否则用户看到的是
// 「什么都没选」，还得自己猜现在几点。
void open_time_picker(UiState& st, int target) {
  st.time_picker.target = target;
  std::string& mirror = time_picker_mirror(st, target);
  pull_edit_text(time_picker_field(target), mirror);
  int minute_of_day = 0;
  if (!clock_hm::parse_hhmm(mirror, minute_of_day)) minute_of_day = 8 * 60;
  st.time_picker.hour = minute_of_day / 60;
  st.time_picker.minute = minute_of_day % 60;
  st.dialog.kind = DlgKind::PickTime;
}

// 确定：把面板里的选择写回目标输入框。
// **镜像与控件都要写**：镜像字段（plan_center.time / wake_at / 定时亮度的 time）是命令层与
// 落盘的输入，原生控件是用户眼睛看到的那一个 —— 只写一处就会出现「选了 07:30、输入框还停在
// 08:00」这种表面成功的假象（DTP 时代正是靠 DTM_SETSYSTEMTIME 才避开它，别以为现在还能省）。
void apply_time_picker(UiState& st) {
  const std::string text = clock_hm::format_hhmm(st.time_picker.hour * 60 + st.time_picker.minute);
  time_picker_mirror(st, st.time_picker.target) = text;
  edit_fields::set_text(time_picker_field(st.time_picker.target), text);
}

// ── 各来源分部 ──

void on_nav_command(Cmd id, UiState& st) {
  switch (id) {
    case CMD_NAV_TOGGLE: st.nav_collapsed = !st.nav_collapsed; break;
    case CMD_NAV_HOME: st.page = Page::Home; break;
    case CMD_NAV_PLANS: st.page = Page::Plans; break;
    case CMD_NAV_WAKE: st.page = Page::Wake; break;
    case CMD_NAV_PROGRAMS: st.page = Page::Programs; break;
    case CMD_NAV_SETTINGS:
#ifdef HIBERNATE_CTL_WINUI_SETTINGS
      if (winui_settings::launch(runtime::main_hwnd.load())) break;
#endif
      st.page = Page::Settings;
      break;
    case CMD_NAV_DISPLAY: st.page = Page::Display; break;
    case CMD_NAV_METRICS: st.page = Page::Metrics; break;
    case CMD_NAV_SCREENSHOT: st.page = Page::Screenshot; break;
    default: break;
  }
  // 用显式谓词而不是区间比较：CMD_NAV_DISPLAY(7) 落在旧的
  // `CMD_NAV_HOME..CMD_NAV_SETTINGS` 区间之外，曾经会漏掉滚动归零。
  if (is_nav_page_command(static_cast<int>(id))) {
    // on_paint 检测到换页后也会重置，这里显式归零使行为一目了然
    st.scroll.offset = 0;
  }
}

void on_home_command(Cmd id, UiState& st, scheduler::SchedulerApp& app) {
  switch (id) {
    case CMD_HOME_HERO_HIB30:
    case CMD_HOME_HIB30: quick_hibernate(app, 30); break;
    case CMD_HOME_HIB60: quick_hibernate(app, 60); break;
    case CMD_HOME_HIB120: quick_hibernate(app, 120); break;
    case CMD_HOME_SET_WAKE: st.page = Page::Wake; break;
    case CMD_HOME_NOW_HIB: begin_power_countdown(st, "hibernate"); break;
    case CMD_HOME_NOW_SLEEP: begin_power_countdown(st, "sleep"); break;
    case CMD_HOME_WAKE_8H: create_wake(st, app, now_ms() + 8 * 3600000, ""); break;
    case CMD_HOME_WAKE_TMR8: create_wake(st, app, tomorrow_at_0800(), "明早唤醒"); break;
    case CMD_HOME_WAKE_DISARM: st.dialog.kind = DlgKind::Disarm; break;
    case CMD_DISMISS_HIB_WARN: st.dismiss_hibernate_warn = true; break;
    case CMD_DISMISS_UNCLAIMED: st.dismiss_unclaimed = true; break;
    default: break;
  }
}

// 计划中心表单里的「计划类型」→ 语义。电源三种对应 scheduler::Action，软件两种对应
// program_store::ProgramOperation（下标顺序与 ui_ids.h 的 kPlanKindCount 一致）。
struct PlanKind {
  bool program = false;
  scheduler::Action power_action = scheduler::Action::Sleep;
  program_store::ProgramOperation program_op = program_store::ProgramOperation::Start;
};

PlanKind plan_kind_of(int kind) {
  PlanKind out;
  switch (kind) {
    case 0: out.power_action = scheduler::Action::Hibernate; break;
    case 1: out.power_action = scheduler::Action::Sleep; break;
    case 2: out.power_action = scheduler::Action::Wake; break;
    case 3:
      out.program = true;
      out.program_op = program_store::ProgramOperation::Start;
      break;
    default:
      out.program = true;
      out.program_op = program_store::ProgramOperation::Stop;
      break;
  }
  return out;
}

// 表单的重复方式下标 → wake_repeat::Repeat。两者取值序刻意对齐（0=一次性 1=每天
// 2=工作日 3=每周），因此是一次 static_cast；越界一律按一次性，绝不猜一个会重复的默认值。
wake_repeat::Repeat plan_form_repeat(int index) {
  switch (index) {
    case 1: return wake_repeat::Repeat::Daily;
    case 2: return wake_repeat::Repeat::Weekdays;
    case 3: return wake_repeat::Repeat::Weekly;
    default: return wake_repeat::Repeat::Once;
  }
}

// 「重复次数」输入框 → 剩余次数（0 = 不限）。空串 = 不限；非法值返回 false（调用方报错）。
bool parse_repeat_count(const std::string& text, int& out) {
  out = 0;
  if (text.empty()) return true;
  try {
    const int value = std::stoi(text);
    if (value < 0) return false;
    out = value;
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

void submit_plan_center_form(UiState& st, scheduler::SchedulerApp& app) {
  PlanCenterState& form = st.plan_center;
  form.error.clear();
  // 表单里的控件不会因为点自绘的「创建计划」而失焦，必须显式读一次（原因见 pull_edit_text）：
  // 少了这一步，用户填完数值直接点创建，用的还是打开表单时那份旧文本。
  // 「倒计时」与「时刻」是同位置的两个控件（按触发方式二选一），两个都读：文本类返回原文，
  // 时间选择器返回 "HH:MM"；下面对应分支只取自己那一个。
  pull_edit_text("plan_countdown", form.countdown);
  pull_edit_text("plan_time", form.time);
  pull_edit_text("plan_repeat_count", form.repeat_count);
  pull_edit_text("plan_label", form.label);

  const PlanKind kind = plan_kind_of(form.kind);
  if (kind.program && form.program_id.empty()) {
    form.error = "请先选择目标软件";
    return;
  }

  const bool fixed_time = form.trigger == 1;
  const wake_repeat::Repeat mode = fixed_time ? plan_form_repeat(form.repeat)
                                              : wake_repeat::Repeat::Once;
  wake_repeat::Spec spec;
  spec.mode = mode;
  int64_t due = 0;
  if (!fixed_time) {
    // 倒计时（分钟）：只有一次，重复规则不参与（界面上也不显示重复选择器）。
    try {
      const double mins = std::stod(form.countdown);
      if (mins <= 0) throw std::invalid_argument("x");
      due = now_ms() + static_cast<int64_t>(mins * 60000);
    } catch (...) {
      form.error = "请输入大于 0 的分钟数";
      return;
    }
  } else {
    int minute_of_day = 0;
    if (!wake_repeat::parse_hhmm(form.time, minute_of_day)) {
      form.error = "请输入有效时刻（HH:MM）";
      return;
    }
    spec.minute_of_day = minute_of_day;
    spec.weekdays = form.weekdays;
    if (mode == wake_repeat::Repeat::Weekly && wake_repeat::normalize_weekdays(form.weekdays) == 0) {
      form.error = "请至少勾选一个星期";
      return;
    }
    if (mode == wake_repeat::Repeat::Once) {
      // 一次性定点：解析成「今天该时刻，已过则明天」的绝对时刻，与旧计划页一字未改。
      try {
        due = timeutil::resolve_at(form.time, now_ms(), power::local_offset_ms());
        if (due <= now_ms()) {
          form.error = "时刻已过去，将解析为明天";
        }
      } catch (const std::exception& e) {
        form.error = std::string("请输入有效时刻（HH:MM）：") + e.what();
        return;
      }
    } else {
      if (!parse_repeat_count(form.repeat_count, spec.remaining)) {
        form.error = "重复次数请填 0 或正整数（留空 = 不限）";
        return;
      }
      const auto next = wake_repeat::next_due(spec, now_ms(), power::local_offset_ms());
      if (!next.has_value()) {
        form.error = "这个重复日程排不出下一次触发时间";
        return;
      }
      due = *next;
    }
  }

  // ── 软件计划：与远程 program_schedule_upsert 共用同一条落库路径 ──
  if (kind.program) {
    program_host::ScheduleInput input;
    input.program_id = form.program_id;
    input.operation = kind.program_op;
    input.trigger = mode == wake_repeat::Repeat::Daily      ? program_store::Trigger::Daily
                    : mode == wake_repeat::Repeat::Weekdays ? program_store::Trigger::Weekdays
                    : mode == wake_repeat::Repeat::Weekly   ? program_store::Trigger::Weekly
                                                            : program_store::Trigger::Once;
    input.once_at_ms = due;
    input.local_time = fixed_time ? form.time : std::string();
    input.weekdays = form.weekdays;
    input.repeat_remaining = spec.remaining;
    input.label = form.label;
    const nlohmann::json result = program_host::add_program_schedule(st, input);
    const std::string status = result.value("status", "");
    if (status == "ok") {
      toast_queue().push("软件计划已创建", Tone::Success);
      form.open = false;
    } else if (status == "program_not_authorized") {
      form.error = "该软件不存在或已停用";
    } else {
      form.error = result.value("message", "计划无效");
    }
    return;
  }

  // ── 电源计划：先建条目，再把重复日程打在**新建的这一条**上 ──
  try {
    const scheduler::Schedule created = app.create_schedule(kind.power_action, due, form.label);
    if (mode != wake_repeat::Repeat::Once && !app.mark_wake_repeating(created.id, spec)) {
      // 理论上不可达（weekly 的掩码在上面校验过）。真出现就撤销刚建的这条：
      // 留一条「设了却不响」的计划比回一个错误更糟。
      app.cancel_schedule(created.id);
      form.error = "重复规则无效（请检查勾选的星期）";
      return;
    }
    toast_queue().push("计划已创建", Tone::Success);
    form.open = false;
  } catch (const std::exception& e) {
    form.error = e.what();
  }
}

void on_plan_center_command(Cmd id, UiState& st, scheduler::SchedulerApp& app, HWND hwnd) {
  (void)hwnd;
  PlanCenterState& form = st.plan_center;
  switch (id) {
    case CMD_PLANS_NEW:
      form.open = !form.open;
      form.error.clear();
      break;
    case CMD_PLANS_CREATE: submit_plan_center_form(st, app); break;
    case CMD_PLANS_CANCEL_FORM: form.open = false; break;
    // 「选择时刻」按钮：把表单里的 plan_time 交给自绘面板改（取代原生 DTP）。
    case CMD_PLANS_PICK_TIME: open_time_picker(st, 0); break;
    case CMD_PLANS_FILTER_ALL: st.plans_filter = 0; break;
    case CMD_PLANS_FILTER_ACTIVE: st.plans_filter = 1; break;
    case CMD_PLANS_FILTER_DONE: st.plans_filter = 2; break;
    case CMD_PLANS_PICK_PROGRAM: {
      // 打开弹层的同时把候选软件拍成快照：行号 ↔ 软件 id 的映射必须与绘制时一致
      //（弹层开着的时候配置可能被远程指令改动）。
      form.picker_items.clear();
      {
        std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
        for (const auto& profile : st.programs.store.profiles) {
          if (!profile.enabled) continue;  // 已停用的配置不能作为计划目标（建了也不会执行）
          form.picker_items.emplace_back(profile.id, profile.name);
        }
      }
      st.dialog.kind = DlgKind::PickProgram;
      break;
    }
    default:
      if (is_plan_program_cmd(static_cast<int>(id))) {
        // 弹层里的行选择：切回表单并回填目标软件。
        const int row = plan_program_index_of(static_cast<int>(id));
        if (row >= 0 && row < static_cast<int>(form.picker_items.size())) {
          form.program_id = form.picker_items[static_cast<size_t>(row)].first;
          form.error.clear();
        }
        st.dialog.close();
      } else if (id >= static_cast<Cmd>(kPlanKindCmdBase) &&
                 id < static_cast<Cmd>(kPlanKindCmdBase + kPlanKindCount)) {
        form.kind = static_cast<int>(id) - kPlanKindCmdBase;
        form.error.clear();
      } else if (id >= static_cast<Cmd>(kPlanTriggerCmdBase) &&
                 id < static_cast<Cmd>(kPlanTriggerCmdBase + kPlanTriggerCount)) {
        form.trigger = static_cast<int>(id) - kPlanTriggerCmdBase;
        form.error.clear();
      } else if (id >= static_cast<Cmd>(kPlanRepeatCmdBase) &&
                 id < static_cast<Cmd>(kPlanRepeatCmdBase + kPlanRepeatCount)) {
        form.repeat = static_cast<int>(id) - kPlanRepeatCmdBase;
        form.error.clear();
      } else if (id >= static_cast<Cmd>(kPlanWeekdayCmdBase) &&
                 id < static_cast<Cmd>(kPlanWeekdayCmdBase + kPlanWeekdayCount)) {
        const int weekday = static_cast<int>(id) - kPlanWeekdayCmdBase;
        form.weekdays = static_cast<uint8_t>(form.weekdays ^ (1u << weekday));
        form.error.clear();
      } else if (is_row_cmd(static_cast<int>(id))) {
        // 行内取消：**按来源分派**。两类计划的 id 空间互不相干，只按 id 删必然删错对象。
        const int row = row_index_of(static_cast<int>(id));
        if (row >= 0 && row < static_cast<int>(form.visible_rows.size())) {
          const PlanRowRef ref = form.visible_rows[static_cast<size_t>(row)];
          bool removed = false;
          if (ref.source == plan_center::Source::Power) {
            // 删掉的若是带重复日程的计划，那条链的续排已被一并掐断（cancel_schedule 会把
            // 该条的重复语义清回一次性）；其余计划互不影响。落盘由 plan_host 按修订号完成。
            removed = app.cancel_schedule(ref.id);
          } else {
            removed = program_host::delete_program_schedule(st, ref.id).value("status", "") == "ok";
          }
          toast_queue().push(removed ? "计划已删除" : "计划不存在或已结束",
                             removed ? Tone::Success : Tone::Caution);
        }
      }
      break;
  }
}

void on_wake_command(Cmd id, UiState& st, scheduler::SchedulerApp& app) {
  switch (id) {
    case CMD_WAKE_8H: create_wake(st, app, now_ms() + 8 * 3600000, ""); break;
    case CMD_WAKE_TMR8: create_wake(st, app, tomorrow_at_0800(), "明早唤醒"); break;
    case CMD_WAKE_DISARM: st.dialog.kind = DlgKind::Disarm; break;
    case CMD_WAKE_SET_HOURS: {
      // 先显式读一次输入框，否则用的是失焦时才写回的旧小时数（原因见 pull_edit_text）。
      pull_edit_text("wake_hours", st.wake_hours);
      try {
        const double h = std::stod(st.wake_hours);
        if (h > 0) create_wake(st, app, now_ms() + static_cast<int64_t>(h * 3600000), "");
      } catch (...) {
        toast_queue().push("请输入有效小时数", Tone::Danger);
      }
      break;
    }
    // 定点唤醒：重复方式由 st.wake_repeat_sel 决定，全部解析 / 布防 / 落盘都在这里收口。
    // 同样先读一次输入框：不然用户改完钟点点「定点布防」，用的还是改之前那个时刻。
    case CMD_WAKE_SET_AT:
      pull_edit_text("wake_at", st.wake_at);
      create_repeat_wake(st, app);
      break;
    // 重复方式分段选择：只改「新建时用哪种」这一输入意图，真正生效发生在上面那条「布防」里
    //（打在**新建的那一条**计划上）。这里顺手落盘，好让重启后选择器回填成用户上次的选择。
    case CMD_WAKE_REPEAT_ONCE:
    case CMD_WAKE_REPEAT_DAILY:
    case CMD_WAKE_REPEAT_WEEKDAY:
    case CMD_WAKE_REPEAT_WEEKLY: {
      const int index = id == CMD_WAKE_REPEAT_ONCE    ? 0
                        : id == CMD_WAKE_REPEAT_DAILY ? 1
                        : id == CMD_WAKE_REPEAT_WEEKDAY
                            ? 2
                            : 3;
      if (st.wake_repeat_sel != index) {
        st.wake_repeat_sel = index;
        settings_host::schedule_persist(st);
        runtime::invalidate();
      }
      break;
    }
    case CMD_WAKE_COPY_CMD:
      // 复制内容由电源策略结论决定：需要修复时给三行修复命令，正常时给验证命令，
      // 没读到给自查命令（见 wake_policy::copy_command）。改电源策略要管理员终端，
      // 所以只复制、不在这里提权自改（非管理员进程执行 powercfg 会直接报权限错误）。
      settings_host::copy_to_clipboard(runtime::main_hwnd.load(),
                                       wake_policy::copy_command(st.wake_policy));
      break;
    case CMD_WAKE_SET_KEEP:
      settings_host::apply_wake_keep_min(st);
      break;
    // 「选择时刻」按钮（3.15.0）：把定点唤醒的 wake_at 交给自绘面板改（取代原生 DTP）。
    case CMD_WAKE_PICK_TIME: open_time_picker(st, 1); break;
    default:
      // 唤醒页「每周」的周几勾选：与计划中心同一条语义（异或切换），落盘让重启后回填。
      if (id >= static_cast<Cmd>(kWakeWeekdayCmdBase) &&
          id < static_cast<Cmd>(kWakeWeekdayCmdBase + kWakeWeekdayCount)) {
        const int weekday = static_cast<int>(id) - kWakeWeekdayCmdBase;
        st.wake_repeat_weekdays =
            static_cast<uint8_t>(st.wake_repeat_weekdays ^ (1u << weekday));
        settings_host::schedule_persist(st);
        runtime::invalidate();
      }
      break;
  }
}

void on_settings_command(Cmd id, UiState& st, HWND hwnd) {
  switch (id) {
    case CMD_SET_AUTOSTART:
      st.settings.autostart = !st.settings.autostart;
      settings_host::apply_autostart(st.settings.autostart);
      settings_host::schedule_persist(st);
      break;
    case CMD_SET_TRAY_MIN:
      st.settings.minimize_to_tray = !st.settings.minimize_to_tray;
      settings_host::schedule_persist(st);
      break;
    case CMD_SET_REMIND:
      st.settings.remind = !st.settings.remind;
      // 同步生效值：调度线程读的是 power_remind 的原子量（提前量窗口在那里判定），
      // 只翻 UiState 上的开关等于这个开关没接线。
      power_remind::set_remind_enabled(st.settings.remind);
      settings_host::schedule_persist(st);
      break;
    case CMD_SET_REMIND_LEAD:
      settings_host::apply_remind_lead(st);
      break;
    case CMD_SET_THEME_LIGHT:
      st.settings.theme = ThemeMode::Light;
      settings_host::apply_theme(st);
      settings_host::schedule_persist(st);
      break;
    case CMD_SET_THEME_DARK:
      st.settings.theme = ThemeMode::Dark;
      settings_host::apply_theme(st);
      settings_host::schedule_persist(st);
      break;
    case CMD_SET_THEME_SYS:
      st.settings.theme = ThemeMode::System;
      settings_host::apply_theme(st);
      settings_host::schedule_persist(st);
      break;
    case CMD_SET_PAIR_DEVICE:
      cloud_link::pair_from_clipboard(hwnd);
      break;
    case CMD_SET_DISABLE_REMOTE:
      cloud_link::disable();
      break;
    case CMD_SET_OPEN_PROGRAM_CONFIG: {
      // 配置文件可能还不存在（用户没改过任何设置）：先落盘再交给编辑器。
      const std::wstring path = config_store::ensure_config_file();
      HINSTANCE launched = ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr,
                                        SW_SHOWNORMAL);
      if (reinterpret_cast<INT_PTR>(launched) <= 32) {
        // .toml 不一定有默认关联（ShellExecute 失败返回错误码），退到记事本保证按钮可用。
        ShellExecuteW(nullptr, L"open", L"notepad.exe", path.c_str(), nullptr, SW_SHOWNORMAL);
      }
      toast_queue().push("请编辑 programControl 后重启客户端", Tone::Neutral);
      break;
    }
    case CMD_SET_POLL_INTERVAL: settings_host::apply_cloud_poll_interval(st); break;
    case CMD_SET_CHECK_UPDATE: request_update_check(st); break;
    case CMD_SET_HISTORY_TOGGLE:
      // 纯展示开关（不落盘，见 SettingsState::history_expanded）：收起后只显示最新一条，
      // 展开列出全部版本改动。设置页内容高度随之变化，页面每帧按当前状态重算卡片高度。
      st.settings.history_expanded = !st.settings.history_expanded;
      break;
    default: break;
  }
}

// 显示与音量页：所有动作都只是「入队」，真正的系统调用在 display_host 工作线程
// （亮度 DDC/CI 单屏可阻塞数百毫秒，绝不能在这里同步执行）。
void on_display_command(Cmd id, UiState& st) {
  auto& dp = st.display;
  switch (id) {
    case CMD_DISPLAY_REFRESH:
      request_display_refresh(st);
      break;
    case CMD_DISPLAY_MUTE_TOGGLE:
      dp.error.clear();
      display_host::request_apply(display_host::ReqKind::ToggleMute, 0, -1);
      break;
    case CMD_DISPLAY_MONITOR_OFF:
      // 不再立刻息屏：先进 3 秒反悔窗口（期间任意键鼠输入即取消），到期才真正广播
      // （见 monitor_off_countdown.h 与 window.cpp 的 WM_TIMER）。
      begin_monitor_off_countdown(st);
      break;
    case CMD_DISPLAY_MONITOR_ON:
      dp.error.clear();
      display_host::request_apply(display_host::ReqKind::MonitorOn, 0, -1);
      break;
    case CMD_DISPLAY_DIAGNOSE:
      dp.error.clear();
      display_host::request_apply(display_host::ReqKind::Diagnose, 0, -1);
      break;
    case CMD_DISPLAY_VOL_STEP_DOWN:
    case CMD_DISPLAY_VOL_STEP_UP: {
      // 步进按钮与滑块共用同一套「先改本地值、再下发」的路径，避免两条逻辑各自漂移。
      // 基准取「当前显示值」而不是 dp.volume：在途期间两者可能不同（过期的刷新真值已经
      // 落到 dp.volume，而界面显示的是在途目标值），按 dp.volume 步进会让用户看到数字跳。
      const int delta = (id == CMD_DISPLAY_VOL_STEP_UP) ? 5 : -5;
      dp.volume = static_cast<int>(slider_math::clamp_value(
          static_cast<float>(display_volume_shown(dp) + delta), 0.0f, 100.0f));
      commit_display_volume(st);
      break;
    }
    case CMD_DISPLAY_VOLUME_EXPAND:
      toggle_display_volume_expanded(st);
      break;
    case CMD_DISPLAY_MONITOR_INFO_EXPAND:
      toggle_display_monitor_info_expanded(st);
      break;
    // ── 定时亮度（3.22.0）──
    case CMD_DISPLAY_BRIGHT_PLAN_TOGGLE_FORM: {
      BrightScheduleUi& bs = st.bright_schedule;
      bs.form_open = !bs.form_open;
      bs.error.clear();
      if (bs.form_open) {
        // 原生 EDIT 里可能还停着上次的文本（表单收起时不销毁控件），展开即回填镜像，
        // 否则用户看到的是「上次填的」，而命令层读的是镜像 —— 两处不一致会静默用错值。
        edit_fields::set_text("bright_plan_time", bs.time);
        edit_fields::set_text("bright_plan_percent", bs.percent);
        edit_fields::set_text("bright_plan_repeat_count", bs.repeat_count);
      }
      break;
    }
    case CMD_DISPLAY_BRIGHT_PLAN_CANCEL:
      st.bright_schedule.form_open = false;
      st.bright_schedule.error.clear();
      break;
    case CMD_DISPLAY_BRIGHT_PLAN_SAVE:
      // 三个控件都是原生 EDIT（失焦才写回），点自绘按钮不会让它们失焦 —— 必须显式读一次。
      pull_edit_text("bright_plan_time", st.bright_schedule.time);
      pull_edit_text("bright_plan_percent", st.bright_schedule.percent);
      pull_edit_text("bright_plan_repeat_count", st.bright_schedule.repeat_count);
      bright_schedule_host::save_form(st);
      runtime::invalidate();  // 校验失败时错误文案要立刻出现在表单下方
      break;
    case CMD_DISPLAY_BRIGHT_PLAN_PICK_TIME:
      open_time_picker(st, 2);
      break;
    case CMD_DISPLAY_BRIGHT_PLAN_TARGET: {
      // 目标屏循环切换：全部屏 → 各可用屏 → 全部屏。
      // 用循环按钮而不是分段控件：屏数多时一列格子会撑破卡片右缘（见 display_page_math 的
      // kTargetW 注释）。下标按 display::get_brightness 的 index 空间，执行时再校验。
      BrightScheduleUi& bs = st.bright_schedule;
      std::vector<int> order;
      order.push_back(-1);
      for (const auto& monitor : st.display.monitors) {
        if (monitor.index >= 0) order.push_back(monitor.index);
      }
      const auto it = std::find(order.begin(), order.end(), bs.target_monitor);
      if (it == order.end()) {
        bs.target_monitor = order.front();
      } else {
        const size_t next = (static_cast<size_t>(it - order.begin()) + 1) % order.size();
        bs.target_monitor = order[next];
      }
      break;
    }
    // 屏幕信息字段的悬浮提示锚点（3.18.1）：点它什么都不用做。这些命令号存在的唯一意义
    // 是「每个字段一个」，好让鼠标在字段之间移动时 hover_id 变化、提示跟着换
    // （见 ui_ids.h 同名注释）。
    case CMD_DISPLAY_IDLE_APPLY_MINUTES:
      idle_watch::apply_minutes(st);
      break;
    case CMD_DISPLAY_IDLE_APPLY_DIM_PERCENT:
      idle_watch::apply_dim_percent(st);
      break;
    case CMD_DISPLAY_SOUND_LOCK_TOGGLE:
      toggle_display_sound_lock(st);
      break;
    // 门限红线由 window.cpp 的拖拽路径处理（拖动中实时生效、松手才落盘），
    // 这里收到它什么都不用做 —— 与 CMD_DISPLAY_VOL_SLIDER 同一约定。
    case CMD_DISPLAY_SOUND_LOCK_LIMIT:
      // 响应速度的两条自定义滑块同理（拖动中实时写原子量、松手才落盘）。
    case CMD_DISPLAY_SOUND_LOCK_ATTACK:
    case CMD_DISPLAY_SOUND_LOCK_RECOVERY:
      break;
    default:
      if (is_display_sound_lock_speed_cmd(static_cast<int>(id))) {
        // 档位格：命令号 − 基址 = 档位下标。用下标而非「枚举 → 命令号」的映射，
        // 与 ui_ids.h 里「档位号位连续」的约定同源（那里有静态说明）。
        set_display_sound_lock_preset(
            st, sound_lock_math::preset_at(display_sound_lock_speed_index_of(static_cast<int>(id))));
      } else if (is_display_sound_lock_peak_cmd(static_cast<int>(id))) {
        // 峰值灵敏度档位格（3.15.3）：与上一支同一套「命令号 − 基址 = 档位下标」约定。
        set_display_sound_lock_peak_sense(
            st, sound_lock_math::peak_sense_at(
                    display_sound_lock_peak_index_of(static_cast<int>(id))));
      } else if (is_display_idle_action_cmd(static_cast<int>(id))) {
        // 闲置检测的动作格（3.19.0）：与声音锁档位格同一套「命令号 − 基址 = 档位下标」约定。
        idle_watch::set_action(
            st, idle_watch_math::action_at(display_idle_action_index_of(static_cast<int>(id))));
      } else if (is_display_volume_row_cmd(static_cast<int>(id))) {
        // 软件音量行：槽位 1（静音开关）走普通点击；槽位 0（滑块）由 window.cpp 的拖拽
        // 路径在松手时下发，这里收到它什么都不用做（命中表与拖拽共用同一个 ID）。
        if (display_volume_slot_of(static_cast<int>(id)) == kDisplayVolumeRowSlotMute) {
          toggle_display_session_mute(st, display_volume_row_of(static_cast<int>(id)));
        }
      } else if (is_bright_plan_repeat_cmd(static_cast<int>(id))) {
        // 重复方式四格：下标与 wake_repeat::Repeat 同序（0 一次性 / 1 每天 / 2 工作日 / 3 每周）。
        st.bright_schedule.repeat = bright_plan_repeat_index_of(static_cast<int>(id));
        st.bright_schedule.error.clear();
      } else if (is_bright_plan_weekday_cmd(static_cast<int>(id))) {
        // 周几方块：再点一次取消。掩码清高位后写回 —— 命令号来自 UI，但越界值仍要兜住。
        const int weekday = bright_plan_weekday_index_of(static_cast<int>(id));
        if (weekday >= 0 && weekday < 7) {
          BrightScheduleUi& bs = st.bright_schedule;
          bs.weekdays = wake_repeat::normalize_weekdays(
              static_cast<uint8_t>(bs.weekdays ^ static_cast<uint8_t>(1u << weekday)));
          bs.error.clear();
        }
      } else if (is_bright_plan_row_cmd(static_cast<int>(id))) {
        // 列表行尾「删除」：行号 → id 必须取本帧绘制时那份 rows（与命中矩形同源），
        // 不能按下标直接动 entries —— 两者在「有条目刚被 tick 结束」时可能差一拍。
        const int row = bright_plan_row_of(static_cast<int>(id));
        if (row >= 0 && row < static_cast<int>(st.bright_schedule.rows.size())) {
          bright_schedule_host::cancel_entry(st, st.bright_schedule.rows[static_cast<size_t>(row)].id);
        }
      }
      // 屏幕信息字段（3.18.1）：悬浮提示锚点，点击无动作 —— 见本函数上方的注释。
      // 逐屏亮度行是滑块，全程由 window.cpp 的拖拽路径处理，这里没有对应动作。
      break;
  }
}

std::wstring program_wide(const std::string& text) {
  if (text.empty()) return {};
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                      nullptr, 0);
  if (size <= 0) return {};
  std::wstring result(static_cast<size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
  return result;
}

std::string program_utf8(const std::wstring& text) {
  if (text.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                      nullptr, 0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string result(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size,
                      nullptr, nullptr);
  return result;
}

// 「字段为空」判定：只有空格/制表也算空。否则用户误敲一个空格，
// 「只填空字段」的自动填充会被静默跳过，看起来像功能失效。
bool text_blank(const std::string& text) {
  for (const char c : text) {
    if (c != ' ' && c != '\t') return false;
  }
  return true;
}

void sync_program_form(UiState& st) {
  const char* names[] = {"program_name", "program_executable_path", "program_arguments",
                         "program_working_directory", "program_process_name",
                         "program_window_title", "program_graceful_timeout"};
  std::string* values[] = {&st.programs_page.name, &st.programs_page.executable_path,
                           &st.programs_page.arguments, &st.programs_page.working_directory,
                           &st.programs_page.process_name, &st.programs_page.window_title,
                           &st.programs_page.graceful_timeout};
  for (size_t i = 0; i < std::size(names); ++i) {
    if (auto value = edit_fields::text_of(names[i])) *values[i] = *value;
  }
}

program_store::ProgramProfile form_profile(const UiState& st) {
  program_store::ProgramProfile profile;
  profile.id = st.programs_page.editing ? st.programs_page.selected_id
                                        : "program-" + std::to_string(now_ms());
  profile.name = st.programs_page.name;
  profile.executable_path = program_wide(st.programs_page.executable_path);
  profile.arguments = program_wide(st.programs_page.arguments);
  profile.working_directory = program_wide(st.programs_page.working_directory);
  profile.process_name = st.programs_page.process_name;
  profile.window_title = program_wide(st.programs_page.window_title);
  profile.elevate = st.programs_page.elevate;
  profile.force_terminate_after_close = st.programs_page.force_terminate;
  profile.close_before_hibernate = st.programs_page.close_before_hibernate;
  profile.close_before_sleep = st.programs_page.close_before_sleep;
  try {
    profile.graceful_close_timeout_sec = std::stoi(st.programs_page.graceful_timeout);
  } catch (...) {
    profile.graceful_close_timeout_sec = 0;
  }
  return profile;
}

// 把表单镜像（ProgramsPageState）推回输入控件。
// 镜像与控件是两份状态：原生 EDIT 子窗口不会跟着 page 一起归零，所以「开表单」必须显式回写。
// 原先「新增软件」只重置镜像不清控件，开表单看到的是上一条（甚至已保存那条）的残留文本，
// 保存时 sync_program_form 又把残留读回来 —— 「新增」实际变成了「复制上一条」。
void apply_program_form_fields(const UiState& st) {
  const auto& page = st.programs_page;
  edit_fields::set_text("program_name", page.name);
  edit_fields::set_text("program_executable_path", page.executable_path);
  edit_fields::set_text("program_arguments", page.arguments);
  edit_fields::set_text("program_working_directory", page.working_directory);
  edit_fields::set_text("program_process_name", page.process_name);
  edit_fields::set_text("program_window_title", page.window_title);
  edit_fields::set_text("program_graceful_timeout", page.graceful_timeout);
}

void on_programs_command(Cmd id, UiState& st, HWND hwnd) {
  auto& page = st.programs_page;
  if (id == CMD_PROGRAM_NEW) {
    page = ProgramsPageState{};  // 镜像归零（关闭超时回到默认 30），再同步清空控件
    page.form_open = true;
    apply_program_form_fields(st);
    edit_fields::update_visibility(st);
    return;
  }
  if (id == CMD_PROGRAM_CANCEL) {
    page.form_open = false;
    page.error.clear();
    edit_fields::update_visibility(st);
    return;
  }
  if (id == CMD_PROGRAM_SELECT) {
    const auto selected = program_picker::pick_executable(hwnd);
    if (!selected) return;  // 用户取消：一个字段都不动，也不弹提示
    const auto derived = program_picker::describe_executable(*selected);
    // EXE 路径每次都以所选文件为准（这就是「选择」的本意）；
    // 名称/进程名/工作目录只在原字段为空时补全 —— 编辑既有配置时，
    // 用户手改过的名字不该被 exe 里的版本资源覆盖。
    // 判空读 EDIT 实时文本：绑定只在失焦时写回 UiState，读镜像值会拿到过期内容。
    page.executable_path = program_utf8(*selected);
    edit_fields::set_text("program_executable_path", page.executable_path);
    const auto fill_if_blank = [&](const char* name, const std::string& value,
                                   std::string& mirror) {
      if (value.empty()) return;
      if (const auto current = edit_fields::text_of(name); current && !text_blank(*current)) return;
      mirror = value;
      edit_fields::set_text(name, value);
    };
    fill_if_blank("program_name", derived.name, page.name);
    fill_if_blank("program_process_name", derived.process_name, page.process_name);
    fill_if_blank("program_working_directory", derived.working_directory, page.working_directory);
    return;
  }
  if (id == CMD_PROGRAM_SAVE) {
    sync_program_form(st);
    const auto result = page.editing ? program_host::update_program_profile(st, form_profile(st))
                                     : program_host::create_program_profile(st, form_profile(st));
    if (result.value("status", "") == "ok") {
      page.form_open = false;
      page.error.clear();
      toast_queue().push("软件配置已保存", Tone::Success);
      edit_fields::update_visibility(st);
    } else {
      page.error = result.value("message", "软件配置无效");
    }
    return;
  }
  if (id == CMD_PROGRAM_TOGGLE_ELEVATE) page.elevate = !page.elevate;
  else if (id == CMD_PROGRAM_TOGGLE_FORCE) page.force_terminate = !page.force_terminate;
  else if (id == CMD_PROGRAM_TOGGLE_HIBERNATE) page.close_before_hibernate = !page.close_before_hibernate;
  else if (id == CMD_PROGRAM_TOGGLE_SLEEP) page.close_before_sleep = !page.close_before_sleep;
}

// 3.14.0：原「关闭规则」区块（新建 / 保存 / 取消 / 删除四个命令 + 一整段掩码反推逻辑）
// 整体删除 —— 软件计划现在统一在计划中心创建（可选启动 / 停止、可选重复与次数），
// 旧规则数据原样保留在 config.toml 里并出现在计划中心列表中，没有任何迁移动作。

void open_program_editor(UiState& st, int row) {
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  if (row < 0 || row >= static_cast<int>(st.programs.store.profiles.size())) return;
  const auto& profile = st.programs.store.profiles[static_cast<size_t>(row)];
  auto& page = st.programs_page;
  page.form_open = true;
  page.editing = true;
  page.selected_id = profile.id;
  page.name = profile.name;
  page.executable_path = program_utf8(profile.executable_path);
  page.arguments = program_utf8(profile.arguments);
  page.working_directory = program_utf8(profile.working_directory);
  page.process_name = profile.process_name;
  page.window_title = program_utf8(profile.window_title);
  page.graceful_timeout = std::to_string(profile.graceful_close_timeout_sec);
  page.elevate = profile.elevate;
  page.force_terminate = profile.force_terminate_after_close;
  page.close_before_hibernate = profile.close_before_hibernate;
  page.close_before_sleep = profile.close_before_sleep;
  page.error.clear();
  apply_program_form_fields(st);
}

// 行内「启动」：优先交给后台执行器 —— 提权启动要等用户点 UAC，
// 在 UI 线程同步调用会让整个窗口失去响应（本次修复的缺陷）。
void request_program_start(UiState& st, const std::string& program_id) {
  const auto accepted = program_host::request_start(st, program_id);
  if (accepted == program_host::AsyncAccept::Queued) {
    runtime::invalidate();  // 按钮变「启动中」并禁用，结果到达后由 kMsgProgramResult 收尾
    return;
  }
  if (accepted == program_host::AsyncAccept::NotAuthorized) {
    const auto copy = program_start_toast("program_not_authorized");
    toast_queue().push(copy.text, copy.tone);
    runtime::invalidate();  // Toast 本身不触发重绘，静态页要等 5Hz 心跳才可见
    return;
  }
  // 执行器未启动（离屏截图等不建窗口的路径）：回退同步接口，保持旧行为。
  const auto result = program_host::start_authorized_program(st, program_id);
  const auto copy = program_start_toast(result.value("status", ""));
  toast_queue().push(copy.text, copy.tone);
  runtime::invalidate();
}

// 行内「关闭」：同理。program_control::stop 发出 WM_CLOSE 后最多轮询等待
// graceful_close_timeout_sec（默认 30s），同步执行就是「点关闭后窗口卡住」的根因。
void request_program_stop(UiState& st, const std::string& program_id) {
  const auto accepted = program_host::request_stop(st, program_id);
  if (accepted == program_host::AsyncAccept::Queued) {
    runtime::invalidate();  // 按钮变「关闭中」并禁用
    return;
  }
  if (accepted == program_host::AsyncAccept::NotAuthorized) {
    const auto copy = program_stop_toast("program_not_authorized", "none");
    toast_queue().push(copy.text, copy.tone);
    runtime::invalidate();
    return;
  }
  const auto result = program_host::stop_authorized_program(st, program_id);
  const auto copy = program_stop_toast(result.value("status", ""), result.value("mode", "none"));
  toast_queue().push(copy.text, copy.tone);
  runtime::invalidate();
}

void on_program_row_command(Cmd id, UiState& st) {
  const int row = program_row_index_of(static_cast<int>(id));
  if (row < 0) return;
  std::string program_id;
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    if (row >= static_cast<int>(st.programs.store.profiles.size())) return;
    program_id = st.programs.store.profiles[static_cast<size_t>(row)].id;
  }
  const int slot = (static_cast<int>(id) - kProgramRowCmdBase) % kProgramRowCmdStride;
  if (slot == kProgramRowSlotSelect) {
    open_program_editor(st, row);
  } else if (slot == kProgramRowSlotStart) {
    request_program_start(st, program_id);
  } else if (slot == kProgramRowSlotStop) {
    request_program_stop(st, program_id);
  } else if (slot == kProgramRowSlotToggle) {
    program_host::toggle_program_profile(st, program_id);
  } else if (slot == kProgramRowSlotDelete) {
    const auto result = program_host::delete_program_profile(st, program_id);
    toast_queue().push(result.value("status", "") == "ok" ? "软件配置已删除" : "软件配置删除失败",
                       result.value("status", "") == "ok" ? Tone::Success : Tone::Danger);
  }
}

// 升级对话框的两个按钮。
//  「立即升级」把待安装版本交给 updater 工作线程（下载 → 校验 → 自替换），
//  完成后由 kMsgUpdateDone 收尾（重启新进程）。
//  「稍后」关闭对话框并记下该版本号（落盘），自动检查便不会对同一版本重复弹窗。
void on_update_command(Cmd id, UiState& st) {
  if (id == CMD_UPDATE_SHOW) {
    // 设置页入口：用户点过「稍后」后想反悔，从这里重新打开对话框
    if (st.update.has_update() && !st.update.installing) {
      st.update.error.clear();
      st.dialog.kind = DlgKind::Update;
    }
    runtime::invalidate();
    return;
  }
  if (id == CMD_UPDATE_INSTALL) {
    if (st.update.installing || !st.update.has_update()) return;
    st.update.error.clear();
    st.update.installing = true;
    st.update.manual = false;
    updater::request_install(st.update.release);
    toast_queue().push("开始下载新版本…", Tone::Neutral);
    runtime::invalidate();
    return;
  }
  // CMD_UPDATE_LATER（下载中按钮已禁用，这里再兜一层，防止自动重复/键盘触发）
  if (st.update.installing) return;
  st.update.error.clear();
  st.update.manual = false;
  if (!st.update.release.version.empty()) {
    st.settings.last_notified_update = st.update.release.version;
    settings_host::schedule_persist(st);
  }
  st.dialog.close();
  runtime::invalidate();
}

void on_dialog_command(Cmd id, UiState& st, scheduler::SchedulerApp& app) {
  switch (id) {
    case CMD_DLG_CONFIRM:
      // 「选择时刻」面板（3.15.0）：确定 = 把选中的时/分写回输入框后收起。
      if (st.dialog.kind == DlgKind::PickTime) {
        apply_time_picker(st);
        st.dialog.close();
        break;
      }
      // 只剩「撤销唤醒定时器」在用它（休眠 / 睡眠已改为点击即进入倒计时，没有确认这一步）。
      if (st.dialog.kind == DlgKind::Disarm) {
        // 多定时器并存后这里是「撤销全部」：每条被撤掉的唤醒计划都会连它的重复日程一起
        // 清掉（cancel_wake 内部做），因此撤销之后不会再有任何一条被自动布防回来。
        const int revoked = app.cancel_wake();
        if (revoked > 0) {
          toast_queue().push(revoked > 1 ? "已撤销 " + std::to_string(revoked) + " 条唤醒定时器"
                                         : "已撤销唤醒定时器",
                             Tone::Success);
        } else {
          toast_queue().push("当前没有唤醒定时器", Tone::Caution);
        }
        st.dialog.close();
      }
      break;
    case CMD_DLG_CANCEL:
      // 「目标软件」「选择时刻」两个弹层都是纯选择器：取消 / Esc 只收起弹层，不碰任何倒计时
      // 状态（走 cancel_power_countdown 会把 st.dialog 当成 Grace 处理，语义完全不同）。
      if (st.dialog.kind == DlgKind::PickProgram || st.dialog.kind == DlgKind::PickTime) {
        st.dialog.close();
        break;
      }
      cancel_power_countdown(st);
      break;
    case CMD_DLG_EXECUTE: execute_power_action(st); break;
    default:
      // 「选择时刻」面板的格子：编号语义见 gui/time_picker_math.h（纯逻辑 + 单测），
      // 这里只负责把新选择落进状态。kind 校验是为了兜住「命中表残留的一帧」——
      // 弹层已经换成别的类型时不该再改钟点。
      if (is_time_picker_cmd(static_cast<int>(id)) && st.dialog.kind == DlgKind::PickTime) {
        const time_picker_math::Selection sel = time_picker_math::apply_cmd(
            {st.time_picker.hour, st.time_picker.minute},
            time_picker_index_of(static_cast<int>(id)));
        st.time_picker.hour = sel.hour;
        st.time_picker.minute = sel.minute;
        runtime::invalidate();
      }
      break;
  }
}

}  // namespace

void begin_power_countdown(UiState& st, const std::string& action, bool from_remote,
                          int64_t countdown_ms) {
  const std::string headline = power_headline(action, from_remote, countdown_ms);
  st.dialog.kind = DlgKind::Grace;
  st.dialog.action = action;
  st.dialog.grace_deadline_ms = now_ms() + countdown_ms;
  st.dialog.grace_total_ms = countdown_ms;
  // from_remote 必须落进状态：置顶浮层靠它画「来自远程指令」徽章（原先只用于拼一次 Toast 文案）。
  st.dialog.from_remote = from_remote;
  // 三通道提醒：
  //   窗口内 Toast —— 窗口开着时最显眼；
  //   操作中心通知 —— 系统通知通道（Win10/11 呈现为 Toast）；
  //   置顶浮层 —— 主窗口没被用户看着时（未聚焦 / 被挡 / 收在托盘）由 window.cpp 弹出，
  //     这是唯一不受系统通知策略影响的通道（见 gui/power_alert.h）。
  // 不用 Tone::Danger：那是 sticky Toast，倒计时结束后还会一直挂在窗口上。
  toast_queue().push(headline + "，点「取消」可撤销", Tone::Caution);
  tray::notify(headline, "未保存的工作将会丢失，点「取消」可撤销", tray::NotifyLevel::Alert);
  runtime::invalidate();
}

void cancel_power_countdown(UiState& st) {
  if (!st.dialog.is_open()) return;
  // 倒计时之外的对话框（撤销唤醒定时器）也走这个入口（取消按钮与 Esc 的唯一收口点，
  // 免得两处各写一份「是不是 Grace」的分流），但它们只需关闭、不播报。
  const bool counting = st.dialog.kind == DlgKind::Grace;
  const std::string label = power_countdown::action_label(st.dialog.action);
  st.dialog.close();
  if (counting) toast_queue().push(std::string("已取消") + label, Tone::Success);
  runtime::invalidate();
}

void execute_power_action(UiState& st) {
  // action 先拷进局部变量：close() 会一并清空 st.dialog.action，而后续文案还要用它。
  const std::string action = st.dialog.action;
  if (action.empty()) return;  // 理论上不可达：没有动作就不会有倒计时
  const std::string label = power_countdown::action_label(action);
  st.dialog.close();
  // 先播报再断电：电源动作一进去系统就挂起了，之后推的通知要等唤醒才看得到。
  toast_queue().push(std::string("正在进入") + label, Tone::Neutral);
  tray::notify(std::string("正在进入") + label, "电脑即将断电，键盘鼠标会暂时无响应");

  const auto power_action = action == "hibernate" ? program_host::PowerAction::Hibernate
                                                  : program_host::PowerAction::Sleep;
  const auto close_result = program_host::close_before_power_action(st, power_action);
  if (close_result.value("failed", 0) > 0) {
    toast_queue().push("有软件未能关闭，将继续执行电源动作", Tone::Caution);
  }
  // 调试干跑（--debug-no-suspend）：播报照旧，但绝不真的挂起系统 —— 否则调试浮层时
  // 每试一次就要重启一次机器。
  if (!power_remind::dry_run()) {
    if (action == "hibernate") {
      power::hibernate();
    } else {
      power::sleep();
    }
  }
  runtime::invalidate();
}

void quick_hibernate(scheduler::SchedulerApp& app, int minutes) {
  const int64_t due = now_ms() + static_cast<int64_t>(minutes) * 60000;
  app.create_schedule(scheduler::Action::Hibernate, due, "");
  toast_queue().push(std::to_string(minutes) + " 分钟后将进入休眠", Tone::Success);
  runtime::invalidate();
}

void create_wake(UiState& st, scheduler::SchedulerApp& app, int64_t due_ms,
                 const std::string& label) {
  // st 不再参与布防：多定时器并存后没有「全局重复日程镜像」需要同步（重复方式记在计划条目
  // 上，落盘由 plan_host 按修订号完成）。保留形参是为了让各处调用点（主页 / 唤醒页 /
  // create_repeat_wake）保持同一种形态，不为省一个实参写两套分支。
  (void)st;
  try {
    app.create_schedule(scheduler::Action::Wake, due_ms, label);
    if (wake_policy::too_close_to_suspend(due_ms, now_ms())) {
      // 从下发休眠到固件真正断电要写 hiberfil（30~60 秒），唤醒时刻若离现在太近，闹钟可能
      // 已经是「过去时刻」而不会被布防 —— 这正是 2026-09 实机排查里踩到的第二个坑。
      // 只提示不禁用：用户可能只是想立刻试一次。
      toast_queue().push("已布防：距唤醒不足 2 分钟，休眠落盘期间闹钟可能已过时", Tone::Caution);
    } else {
      // 多定时器并存：明确说出「这是第几条」，否则用户按旧版的「新布防替换旧布防」心智
      // 会以为旧的已经被顶掉。
      const int armed = app.armed_wake_count();
      const std::string when = timeutil::fmt_local(due_ms, power::local_offset_ms());
      toast_queue().push("已布防 " + when + " 唤醒" +
                             (armed > 1 ? "（共 " + std::to_string(armed) + " 条）" : ""),
                         Tone::Success);
    }
  } catch (const std::exception& e) {
    toast_queue().push(std::string("布防失败：") + e.what(), Tone::Danger);
  }
  runtime::invalidate();
}

bool create_repeat_wake(UiState& st, scheduler::SchedulerApp& app) {
  const wake_repeat::Repeat mode = wake_repeat::from_index(st.wake_repeat_sel);
  const int64_t now = now_ms();
  int minute_of_day = 0;
  int64_t due = 0;
  if (mode == wake_repeat::Repeat::Once) {
    // 一次性：沿用 3.9.5 的解析路径（"HH:MM" 取今天、已过则明天，报错文案也一字未改），
    // 后续走 create_wake 同一条布防与收尾链路。
    try {
      due = timeutil::resolve_at(st.wake_at, now, power::local_offset_ms());
    } catch (const std::exception& e) {
      toast_queue().push(std::string("时刻无效：") + e.what(), Tone::Danger);
      runtime::invalidate();
      return false;
    }
    // 选择器是「新建时用哪种」的输入意图，顺手落盘好让重启后回填成用户上次的选择。
    settings_host::schedule_persist(st);
    create_wake(st, app, due, "");
    return true;
  }

  if (!wake_repeat::parse_hhmm(st.wake_at, minute_of_day)) {
    toast_queue().push("时刻无效：请输入 HH:MM（如 07:30）", Tone::Danger);
    runtime::invalidate();
    return false;
  }
  // 3.14.0：周几掩码与剩余次数一并进 Spec（与计划中心同一套 wake_repeat::Spec 语义，
  // 两边不可能跑出两种「每周」）。
  wake_repeat::Spec spec;
  spec.mode = mode;
  spec.minute_of_day = minute_of_day;
  spec.weekdays = st.wake_repeat_weekdays;
  if (mode == wake_repeat::Repeat::Weekly && wake_repeat::mask_of(spec) == 0) {
    toast_queue().push("请至少勾选一个星期", Tone::Danger);
    runtime::invalidate();
    return false;
  }
  // 次数输入框：先显式读一次（原因见 pull_edit_text），留空 = 不限。
  pull_edit_text("wake_repeat_count", st.wake_repeat_count);
  if (!parse_repeat_count(st.wake_repeat_count, spec.remaining)) {
    toast_queue().push("重复次数请填 0 或正整数（留空 = 不限）", Tone::Danger);
    runtime::invalidate();
    return false;
  }
  const auto next = wake_repeat::next_due(spec, now, power::local_offset_ms());
  if (!next.has_value()) {
    toast_queue().push("无法计算下一次唤醒时刻", Tone::Danger);
    runtime::invalidate();
    return false;
  }
  due = *next;
  const std::string when = wake_repeat::describe(spec);
  scheduler::Schedule created;
  try {
    created = app.create_schedule(scheduler::Action::Wake, due, when);
  } catch (const std::exception& e) {
    toast_queue().push(std::string("布防失败：") + e.what(), Tone::Danger);
    runtime::invalidate();
    return false;
  }
  // 布防成功之后才把重复日程打在**新建的这一条**上：create_schedule 返回的就是它。
  // 3.10.0 起没有全局生效态可写 —— 重复日程记在计划条目上，续排只认那一条，
  // 因此新建第二条唤醒不会影响第一条的重复日程，反之亦然。
  // 3.14.0 起传 Spec（含周几掩码与剩余次数）；失败时撤销刚布的这条，不留「设了却不响」的计划。
  if (!app.mark_wake_repeating(created.id, spec)) {
    app.cancel_schedule(created.id);
    toast_queue().push("重复规则无效（请检查勾选的星期）", Tone::Danger);
    runtime::invalidate();
    return false;
  }
  settings_host::schedule_persist(st);
  if (wake_policy::too_close_to_suspend(due, now)) {
    toast_queue().push("已布防：" + when + "，但距唤醒不足 2 分钟，休眠落盘期间闹钟可能已过时",
                       Tone::Caution);
  } else {
    toast_queue().push("已布防：" + when + " 唤醒（需客户端保持运行才能续排）", Tone::Success);
  }
  runtime::invalidate();
  return true;
}

void request_update_check(UiState& st) {
  if (!updater::enabled()) {
    toast_queue().push("当前构建未内置云端端点，无法检查更新", Tone::Caution);
    runtime::invalidate();
    return;
  }
  // 手动标记：结果无论有无新版都要给反馈（见 window.cpp 的 handle_update_ready）
  st.update.manual = true;
  st.update.error.clear();
  updater::request_check();
  toast_queue().push("正在检查更新…", Tone::Neutral);
  runtime::invalidate();
}

void request_display_refresh(UiState& st) {
  // 后台执行器没起来（如 --screenshot 离屏渲染路径）：不要进入「读取中」，
  // 否则页面会永远停在读取态且刷新按钮一直禁用。
  if (!display_host::running()) return;
  // 已在途就忽略：连点「刷新」或反复切页只应产生一次读取（DDC 读取很贵）。
  if (st.display.refreshing) return;
  st.display.refreshing = true;
  display_host::request_refresh();
}

void request_wake_policy(UiState& st) {
  (void)st;  // 结论由工作线程产出、经 kMsgDisplayResult 落地，这里不改 UI 状态
  // 后台执行器没起来（--screenshot 离屏渲染路径）时静默忽略：没有异步结果可等，
  // 页面会保持「未取到策略」，这比永远停在「检测中…」诚实。
  if (!display_host::running()) return;
  display_host::request_apply(display_host::ReqKind::WakePolicy, 0, -1);
}

void commit_display_volume(UiState& st) {
  if (!st.display.volume_ok) return;
  st.display.error.clear();
  const uint64_t seq =
      display_host::request_apply(display_host::ReqKind::SetVolume, st.display.volume, -1);
  // 记下在途意图：结果回来之前显示这个本地值，别让更旧的真值把滑块拉回去（见 display_intent.h）。
  display_intent::begin(st.display.volume_set, seq, st.display.volume, -1);
}

void commit_display_brightness_row(UiState& st, int row, int value) {
  auto& dp = st.display;
  if (row < 0 || row >= static_cast<int>(dp.monitors.size())) return;
  const display::MonitorBrightness& monitor = dp.monitors[static_cast<size_t>(row)];
  if (!display::is_brightness_supported(monitor)) return;

  // 行状态理论上已由 handle_display_result 对齐；尺寸不符时先补一次，保证「每次下发都留下
  // 在途意图」这条不变量 —— 少了意图兜底的滑块会在结果回来前先跳回旧值（抽搐）。
  if (dp.bright_rows.size() != dp.monitors.size()) {
    display_page_math::align_brightness_rows(dp.bright_rows, dp.monitors);
  }

  dp.error.clear();
  const uint64_t seq = display_host::request_apply(display_host::ReqKind::SetBrightness, value,
                                                   monitor.index);
  // 在途意图挂在**这一行**上：逐屏下发可能同时在途多行（连着拖两块屏），
  // 共用一个意图槽会让前一行在结果回来前失去保护。
  if (dp.bright_rows.size() == dp.monitors.size()) {
    display_page_math::BrightnessRow& state = dp.bright_rows[static_cast<size_t>(row)];
    state.drag_active = false;  // 松手：拖动值交给在途意图接管
    display_intent::begin(state.set, seq, value, monitor.index);
  }
}

void commit_display_brightness_for(UiState& st, int monitor_index, int value) {
  if (monitor_index < 0) return;
  const auto& monitors = st.display.monitors;
  const auto it = std::find_if(monitors.begin(), monitors.end(),
                               [monitor_index](const display::MonitorBrightness& m) {
                                 return m.index == monitor_index;
                               });
  // 找不到（面板打开期间拔了屏）：不下发，免得把一次滑块操作变成「作用于全部屏」
  // （display::set_brightness 对越界下标就是这样兜底的）。
  if (it == monitors.end()) return;
  commit_display_brightness_row(st, static_cast<int>(it - monitors.begin()), value);
}

void commit_display_session_volume(UiState& st, int row, int value) {
  auto& dp = st.display;
  if (row < 0 || row >= static_cast<int>(dp.sessions.size())) return;
  display_page_math::SessionRow& line = dp.sessions[static_cast<size_t>(row)];

  const int level =
      static_cast<int>(slider_math::clamp_value(static_cast<float>(value), 0.0f, 100.0f));
  dp.error.clear();
  line.drag_active = false;  // 松手：拖动值交给在途意图接管
  const uint64_t seq = display_host::request_session_apply(
      display_host::ReqKind::SetSessionVolume, level, line.info.pid, line.info.session_id);
  // seq == 0（后台执行器没起来）时 begin 会拒绝建立覆盖，滑块回落到真值 —— 与主音量一致。
  display_page_math::session_begin_volume(line, seq, level);
}

void toggle_display_session_mute(UiState& st, int row) {
  auto& dp = st.display;
  if (row < 0 || row >= static_cast<int>(dp.sessions.size())) return;
  display_page_math::SessionRow& line = dp.sessions[static_cast<size_t>(row)];

  // 目标取「当前显示值」的取反：在途期间显示值就是上一次的目标，连点两下才能真正切回来
  // （按 info.muted 取反会让第二次点击落回同一个目标，用户会以为开关坏了）。
  const bool target = !display_page_math::session_muted_shown(line);
  dp.error.clear();
  const uint64_t seq = display_host::request_session_apply(
      display_host::ReqKind::SetSessionMute, target ? 1 : 0, line.info.pid, line.info.session_id);
  display_page_math::session_begin_mute(line, seq, target);
}

// ───────────────────────── 声音锁 ─────────────────────────

void toggle_display_sound_lock(UiState& st) {
  auto& dp = st.display;
  dp.sound_lock_on = !dp.sound_lock_on;
  // **生效值只写原子量**：音频线程读的是它（与 wake_keepawake / power_remind 同一范式）。
  // UiState 上的字段只为「界面怎么画」，两处各存一份必然漂移。
  sound_lock::set_enabled(dp.sound_lock_on);
  // 重新开启时上一轮的电平早已过期：先退回「正在读取」，别让一次陈旧的满格电平当作现状。
  dp.sound_lock_levels_seen = false;
  settings_host::schedule_persist(st);
}

void commit_display_sound_lock_limit(UiState& st) {
  auto& dp = st.display;
  const int limit = sound_lock_math::normalize_limit_percent(dp.sound_lock_limit);
  dp.sound_lock_limit = limit;
  sound_lock::set_limit_percent(limit);
  settings_host::schedule_persist(st);
}

void set_display_sound_lock_preset(UiState& st, sound_lock_math::ResponsePreset preset) {
  // 先改档位镜像，再走下面同一条「写生效值 + 回读」的路径：切档位与拖滑块必须落成同一套
  // 数据流，否则迟早出现「切档位后界面显示的值与实际压制的不一致」。
  st.display.sound_lock_preset = preset;
  commit_display_sound_lock_speed(st);
}

void commit_display_sound_lock_speed(UiState& st) {
  auto& dp = st.display;
  dp.sound_lock_attack_ms = sound_lock_math::normalize_attack_ms(dp.sound_lock_attack_ms);
  dp.sound_lock_recovery_ms = sound_lock_math::normalize_recovery_ms(dp.sound_lock_recovery_ms);
  // 生效值只写原子量（音频线程每拍读它换算包络）。非自定义档会把这两个值换成档位表里的值
  // （见 sound_lock_math::resolve_params），因此这里传界面值不会污染档位表。
  sound_lock::set_response_params(dp.sound_lock_preset, dp.sound_lock_attack_ms,
                                  dp.sound_lock_recovery_ms);
  // 回读生效值：档位表的值与钳制后的自定义值都经由它回到界面，保证「显示 = 实际压制」。
  dp.sound_lock_attack_ms = sound_lock::attack_ms();
  dp.sound_lock_recovery_ms = sound_lock::recovery_ms();
  settings_host::schedule_persist(st);
}

void set_display_sound_lock_peak_sense(UiState& st, sound_lock_math::PeakSense sense) {
  auto& dp = st.display;
  // 先改镜像再写生效值：与 set_display_sound_lock_preset 同一条数据流。
  dp.sound_lock_peak_sense = sense;
  sound_lock::set_peak_sense(sense);
  // 回读生效档位：脏值 / 越界值经 peak_sense_at 退默认档（关闭），界面显示的必须是**
  // 实际生效**的那一档，否则会出现「显示保守、实际关闭」这种在任何地方都看不出来的漂移。
  dp.sound_lock_peak_sense = sound_lock::peak_sense();
  settings_host::schedule_persist(st);
}

std::string sound_lock_status_text(const DisplayPageState& dp) {
  // 优先级：读不到（降级）> 正在限幅 > 还没读到电平 > 当前没声音 > 使用说明。
  if (!dp.sound_lock_available) {
    return dp.sound_lock_reason.empty() ? std::string("音频采集不可用") : dp.sound_lock_reason;
  }
  if (!dp.sound_lock_levels_seen) return "正在读取音频电平…";
  if (dp.sound_lock_levels.limiting) {
    // 「谁在触发压制」必须写出来：宽带压制下三条频段是一起降的（分频段独立压制要有分频环节，
    // 见 docs/display-control-feasibility.md），不写清楚用户只会发现「声音变小了」却不知道
    // 是谁干的，也分不清是没生效、还是本来就没声音。
    // over_mask 带约 0.6s 保持：它空了而 limiting 仍为真，说明声音已经降下来了、
    // 只是增益还在按释放时间常数回升 —— 这时该说「正在恢复」，说「越线」会自相矛盾。
    const std::string bands = sound_lock_math::over_bands_label(dp.sound_lock_levels.over_mask);
    const int db = static_cast<int>(dp.sound_lock_levels.attenuation_db + 0.5f);
    if (bands.empty()) {
      // over_mask 为空却在压，有两种完全不同的情形，不能混成一句话：
      //   ① 时域真峰值触发（3.15.3，峰值灵敏度开启后）：FFT 三段的能量平均都没越线，
      //      但那一瞬间的样本峰值确实超了 —— 此时说「正在恢复」是自相矛盾的；
      //   ② 越线已过、增益还在按恢复时长回升 —— 这才是「正在恢复」。
      if (dp.sound_lock_levels.transient) {
        return db >= 1 ? ("正在限幅：瞬时峰值越线，整体压低约 " + std::to_string(db) + " dB")
                       : std::string("正在限幅：瞬时峰值越线");
      }
      return db >= 1 ? ("正在恢复音量：还剩约 " + std::to_string(db) + " dB")
                     : std::string("正在恢复音量…");
    }
    // 「越线但没有可控音源」是真实存在的情形（音频被独占模式占用 / 只有一个我们无权调整的
    // 会话）：此时如实说明，比让用户以为限幅坏了要好。
    if (!dp.sound_lock_levels.attenuating) {
      return bands + "越线，但没有可调节的音源（可能被独占模式占用）";
    }
    if (db >= 1) {
      return "正在限幅：" + bands + "越线，整体压低约 " + std::to_string(db) + " dB";
    }
    return "正在限幅：" + bands + "越线";
  }
  if (dp.sound_lock_levels.silent) return "当前系统没有播放声音";
  return "拖动红线调整门限；门限调低会压得更狠";
}

sound_lock_math::MeterPixels sound_lock_meter_pixels(const DisplayPageState& dp) {
  sound_lock_math::MeterPixels px;
  for (int i = 0; i < sound_lock_math::kBandCount; ++i) {
    px.bands[i] = sound_lock::band_percent(dp.sound_lock_levels, i);
  }
  px.limit_percent = dp.sound_lock_limit;
  // 状态行里写的就是取整后的整数 dB，因此比较也用同一个口径（不然 0.4dB 的抖动会白重绘）。
  px.atten_db = static_cast<int>(dp.sound_lock_levels.attenuation_db + 0.5f);
  px.over_mask = dp.sound_lock_levels.over_mask;
  // 瞬态触发会换状态行文案，属于像素的一部分，必须进这份「画了什么」的快照，
  // 否则表头会漏掉这次重绘、文案冻在旧值上。
  px.transient_trigger = dp.sound_lock_levels.transient;
  px.limiting = dp.sound_lock_levels.limiting;
  px.attenuating = dp.sound_lock_levels.attenuating;
  px.silent = dp.sound_lock_levels.silent;
  px.levels_seen = dp.sound_lock_levels_seen;
  px.available = dp.sound_lock_available;
  if (!dp.sound_lock_available) px.reason = dp.sound_lock_reason;  // 只在降级时才拷字符串
  return px;
}

void toggle_display_volume_expanded(UiState& st) {
  auto& dp = st.display;
  dp.volume_expanded = !dp.volume_expanded;
  if (!dp.volume_expanded) return;  // 收起不清数据：下次展开先显示上一次的列表，结果回来再覆盖

  // 展开时才读一次会话列表，且只读会话（request_session_refresh）：全量刷新会顺带做一轮
  // DDC/WMI 读取（单屏可阻塞数百毫秒），而这次交互根本不需要亮度值。
  if (!display_host::running()) return;  // 离屏渲染等路径：没有异步结果可等
  display_host::request_session_refresh();
}

void toggle_display_monitor_info_expanded(UiState& st) {
  auto& dp = st.display;
  dp.monitor_info_expanded = !dp.monitor_info_expanded;
  if (!dp.monitor_info_expanded) return;  // 收起不清数据：下次展开先显示上一次的内容

  // 采集已在途时不重复入队：刷新槽本来就是覆盖式的，但这里再排一次会让「结果先到、
  // 紧接着又排一次」的用户连点白跑一轮 WMI。
  if (dp.monitor_info_loading) return;

  // 离屏渲染等路径没有后台线程：不置「读取中」，否则展开块会永远停在那行提示上。
  if (!display_host::running()) return;
  dp.monitor_info_loading = true;
  display_host::request_monitor_info_refresh();
}

// ───────────────────────── 息屏 3 秒倒计时 ─────────────────────────

// 「已取消息屏」提示的展示时长：比倒计时略短，避免用户误以为又开了新一轮。
constexpr int64_t kMonitorOffHintMs = 2500;

void begin_monitor_off_countdown(UiState& st) {
  auto& dp = st.display;
  dp.error.clear();
  dp.monitor_off_pending = true;
  dp.monitor_off_deadline_ms = now_ms() + monitor_off_countdown::kCountdownMs;
  // 基线一律留到下一拍心跳再采：起倒计时的这次点击本身就是一次输入，
  // 此刻就采的话，下一拍一比较就会判成「用户又操作了」而自我取消（功能永不生效）。
  dp.monitor_off_have_baseline = false;
  dp.monitor_off_input_tick = 0;
  dp.monitor_off_cancelled_at_ms = 0;
  runtime::invalidate();
}

void cancel_monitor_off_countdown(UiState& st, bool by_input) {
  auto& dp = st.display;
  if (!dp.monitor_off_pending) return;
  dp.monitor_off_pending = false;
  dp.monitor_off_have_baseline = false;
  dp.monitor_off_deadline_ms = 0;
  if (by_input) dp.monitor_off_cancelled_at_ms = now_ms();
  runtime::invalidate();
}

void tick_monitor_off_countdown(UiState& st) {
  auto& dp = st.display;
  if (!dp.monitor_off_pending) return;

  LASTINPUTINFO li{sizeof(li)};
  const unsigned tick = GetLastInputInfo(&li) ? li.dwTime : 0;
  switch (monitor_off_countdown::evaluate(dp.monitor_off_pending, now_ms(),
                                          dp.monitor_off_deadline_ms,
                                          dp.monitor_off_have_baseline, dp.monitor_off_input_tick,
                                          tick)) {
    case monitor_off_countdown::Tick::EstablishBaseline:
      dp.monitor_off_input_tick = tick;
      dp.monitor_off_have_baseline = true;
      break;
    case monitor_off_countdown::Tick::Cancel:
      cancel_monitor_off_countdown(st, /*by_input=*/true);
      break;
    case monitor_off_countdown::Tick::Fire:
      dp.monitor_off_pending = false;
      dp.monitor_off_have_baseline = false;
      dp.monitor_off_deadline_ms = 0;
      // 到期：入队息屏广播（真正的系统调用在 display_host 工作线程，UI 线程不做）。
      display_host::request_apply(display_host::ReqKind::MonitorOff, 0, -1);
      break;
    case monitor_off_countdown::Tick::Wait:
    case monitor_off_countdown::Tick::Idle:
      break;
  }
}

bool monitor_off_hint_active(const DisplayPageState& dp, int64_t now) {
  if (dp.monitor_off_pending) return true;
  return dp.monitor_off_cancelled_at_ms > 0 &&
         now - dp.monitor_off_cancelled_at_ms < kMonitorOffHintMs;
}

int monitor_off_remaining_seconds(const DisplayPageState& dp, int64_t now) {
  if (!dp.monitor_off_pending) return 0;
  // 向上取整：刚点时显示「3 秒后息屏」，而不是「2 秒」（3000ms 被截成 2 会显得少一拍）。
  const int64_t remain = dp.monitor_off_deadline_ms - now;
  return remain > 0 ? static_cast<int>((remain + 999) / 1000) : 0;
}

std::string monitor_off_hint(const DisplayPageState& dp, int64_t now) {
  if (dp.monitor_off_pending) {
    return std::to_string(monitor_off_remaining_seconds(dp, now)) +
           " 秒后息屏，移动鼠标或按键可取消";
  }
  if (dp.monitor_off_cancelled_at_ms > 0 &&
      now - dp.monitor_off_cancelled_at_ms < kMonitorOffHintMs) {
    return "已取消息屏";
  }
  return std::string();
}

void on_quick_panel_command(Cmd id, UiState& st) {
  if (!is_quick_panel_cmd(static_cast<int>(id))) return;
  auto& dp = st.display;
  switch (quick_panel_slot_of(static_cast<int>(id))) {
    case kQuickPanelSlotMute:
      dp.error.clear();
      display_host::request_apply(display_host::ReqKind::ToggleMute, 0, -1);
      break;
    case kQuickPanelSlotMonitorOff:
      // 面板里的息屏按钮与显示页共用同一个 3 秒反悔窗口（状态在 dp 里，两个窗口都能看到）。
      begin_monitor_off_countdown(st);
      break;
    case kQuickPanelSlotQuit:
      // 复用托盘菜单「退出」的同一条路径（window::request_quit → kMsgTrayAction(Quit)）：
      // 面板是第二个顶层窗口，自己 DestroyWindow/PostQuitMessage 会绕过主窗口退出序列
      // （落盘配置、停线程、quick_panel::teardown 都在那里）。面板侧只负责先收起浮层。
      request_quit();
      break;
    case kQuickPanelSlotSoundLockToggle:
      // 与显示页共用同一个开关动作：生效值只写 sound_lock 的原子量，两个窗口自然一致。
      toggle_display_sound_lock(st);
      break;
    case kQuickPanelSlotScreenshot:
      // 面板自己会先收起（见 quick_panel.cpp 的分派）；这里只负责发起截图。
      screenshot_host::capture_now(st);
      break;
    default:
      // 滑块（音量 / 逐屏亮度）由面板拖拽路径在松手时经 commit_display_* 下发；
      // 「更多 ⋯」由面板自己弹原生菜单（tray::popup_menu）。两条都不该走到这里。
      break;
  }
}

void on_power_alert_command(Cmd id, UiState& st, scheduler::SchedulerApp& app) {
  if (!is_power_alert_cmd(static_cast<int>(id))) return;
  switch (power_alert_slot_of(static_cast<int>(id))) {
    case kPowerAlertSlotPrimary:
      if (st.remind_alert.active) {
        // 计划提醒态：主按钮是「取消计划」——撤销该计划（无人值守时这是唯一能在浮层上
        // 阻止本次断电的动作）。
        const std::string sid = st.remind_alert.schedule_id;
        if (app.cancel_schedule(sid)) {
          toast_queue().push("已取消该计划", Tone::Success);
        } else {
          toast_queue().push("计划不存在或已结束", Tone::Caution);
        }
        st.remind_alert = RemindAlertState{};
      } else {
        // 立即动作倒计时：与窗口内「取消」/ Esc 走同一条路径（会播报「已取消 X」）。
        cancel_power_countdown(st);
      }
      break;
    case kPowerAlertSlotSecondary:
      // 「知道了」：只收起浮层，计划照常执行（用户是在确认「我看到了」，不是要取消）。
      st.remind_alert.dismissed = true;
      break;
    default:
      break;
  }
  runtime::invalidate();
}

// ── 性能监控页（3.20.0）──
//
// 本页的慢活分两处：采样在 metrics_host 的采样线程；结束进程在 metrics_host 的结束线程
// （宽限期最长 3 秒，绝不能在 UI 线程同步做）。这里只做判定、入队与播报。

namespace {

// 行内「结束」：按行下标取回上一帧画出来的 (pid, name)，重新核对一次再执行。
//
// 为什么必须重核：命中表与行模型都是**上一帧产物**，而 PID 会被系统复用 ——
// 上一帧的 1234（比如某个浏览器）可能已经退出，新进程占了同一个号。
// 不比名字就点下去，等于对着一个陌生人按下强制结束。
void metrics_kill_row(UiState& st, int row) {
  const auto& rows = st.metrics.rows;
  if (row < 0 || static_cast<size_t>(row) >= rows.size()) {
    // 榜单单变了导致行数变少：不是错误，静默忽略即可（下一帧就正常了）。
    return;
  }
  const auto& drawn = rows[static_cast<size_t>(row)];

  if (!metrics::process_alive(drawn.pid)) {
    toast_queue().push("该进程已退出", Tone::Neutral);
    runtime::invalidate();
    return;
  }

  metrics_math::KillTarget target;
  target.pid = drawn.pid;
  std::string current_name;
  std::string current_path;
  const bool readable = metrics::query_process(drawn.pid, current_name, current_path);
  target.openable_medium = readable;
  target.name = readable ? current_name : drawn.name;
  target.path = current_path;
  target.is_self = drawn.pid == GetCurrentProcessId();
  // 打不开时名字取不到，此时 name_matches 必须判为 false（不能因为「读不到名字」就放行）。
  target.name_matches = readable && metrics_math::ascii_equal_ci(current_name, drawn.name);

  const metrics_math::KillDecision decision = metrics_math::evaluate_kill(target);
  if (!decision.allowed) {
    toast_queue().push(std::string("未结束：") + decision.reason, Tone::Caution);
    runtime::invalidate();
    return;
  }

  if (!metrics_host::request_kill(drawn.pid, drawn.name)) {
    toast_queue().push("上一个结束操作还在进行中，请稍候", Tone::Caution);
    runtime::invalidate();
    return;
  }
  toast_queue().push("正在结束 " + drawn.name + "…", Tone::Neutral);
  runtime::invalidate();
}

}  // namespace

void on_metrics_command(Cmd id, UiState& st) {
  auto& m = st.metrics;
  if (is_metrics_row_cmd(static_cast<int>(id))) {
    metrics_kill_row(st, metrics_row_of(static_cast<int>(id)));
    return;
  }

  switch (id) {
    case CMD_METRICS_REFRESH:
      // 采样线程本来就连续在跑，这里只是立刻把最新快照画出来。
      runtime::invalidate();
      return;
    case CMD_METRICS_SELECT_CPU: m.list_key = 0; break;
    case CMD_METRICS_SELECT_MEM: m.list_key = 1; break;
    case CMD_METRICS_SELECT_GPU: m.list_key = 2; break;
    case CMD_METRICS_TOGGLE_SAMPLING:
      // 采样总开关。关掉它连带停掉云端上报（set_cloud_wanted 在每拍由 window.cpp 同步），
      // 因此提示里必须说清「网页端历史曲线也停了」—— 只写「已停止采集」的话，
      // 用户会在几天后才发现网页端曲线断了却想不起自己点过这个开关。
      m.metrics_enabled = !m.metrics_enabled;
      settings_host::schedule_persist(st);
      toast_queue().push(m.metrics_enabled ? "已开始采集系统性能数据"
                                           : "已停止采集（网页端历史曲线同时停止记录）",
                         m.metrics_enabled ? Tone::Success : Tone::Neutral);
      break;
    case CMD_METRICS_TOGGLE_TASKBAR_TIP:
      m.taskbar_tip_enabled = !m.taskbar_tip_enabled;
      settings_host::schedule_persist(st);
      toast_queue().push(m.taskbar_tip_enabled ? "已开启：悬停任务栏图标显示占用"
                                               : "已关闭悬停占用提示",
                         m.taskbar_tip_enabled ? Tone::Success : Tone::Neutral);
      break;
    case CMD_METRICS_TOGGLE_TRAY_TIP: {
      m.tray_tip_enabled = !m.tray_tip_enabled;
      settings_host::schedule_persist(st);
      // 文案必须落在「托盘图标」上：主开关（任务栏按钮）有它自己的提示语，两者混起来
      // 用户分不清刚动的是哪一个。主开关关着时这一行本来就不生效（整条检测链路都不存在），
      // 那就如实说明，而不是给一个「已开启」的成功反馈。
      std::string text;
      Tone tone = Tone::Neutral;
      if (!m.taskbar_tip_enabled) {
        text = "已记录；悬停占用提示总开关未开启，托盘图标也不会弹";
      } else if (m.tray_tip_enabled) {
        text = "已开启：悬停托盘图标也显示占用";
        tone = Tone::Success;
      } else {
        text = "已关闭：托盘图标不再显示占用";
      }
      toast_queue().push(text, tone);
      break;
    }
    case CMD_METRICS_TOGGLE_GUARD:
      m.guard_enabled = !m.guard_enabled;
      settings_host::schedule_persist(st);
      toast_queue().push(m.guard_enabled
                             ? "高温守卫已开启（仅在「唤醒后保持清醒」时段内生效）"
                             : "高温守卫已关闭",
                         m.guard_enabled ? Tone::Success : Tone::Neutral);
      break;
    case CMD_METRICS_TOGGLE_TRUST_ACPI:
      m.trust_acpi_cpu = !m.trust_acpi_cpu;
      settings_host::schedule_persist(st);
      // 向用户说清这条开关的含义：热区温度不等于 CPU 封装温度，开它等于接受这个近似。
      toast_queue().push(m.trust_acpi_cpu
                             ? "已信任 ACPI 热区温度（热区 ≠ CPU 封装温度，请确认读数合理）"
                             : "已停止用 ACPI 热区温度触发守卫",
                         m.trust_acpi_cpu ? Tone::Caution : Tone::Neutral);
      break;
    case CMD_METRICS_ACTION_HIBERNATE:
      m.guard_action = metrics_math::GuardAction::Hibernate;
      settings_host::schedule_persist(st);
      break;
    case CMD_METRICS_ACTION_SLEEP:
      m.guard_action = metrics_math::GuardAction::Sleep;
      settings_host::schedule_persist(st);
      break;
    case CMD_METRICS_TOGGLE_OVERLAY:
      m.overlay_enabled = !m.overlay_enabled;
      settings_host::schedule_persist(st);
      toast_queue().push(m.overlay_enabled ? "已开启贴底占用悬浮条" : "已关闭贴底占用悬浮条",
                         m.overlay_enabled ? Tone::Success : Tone::Neutral);
      break;
    case CMD_METRICS_CANCEL_GUARD:
      // 取消在途的高温保护倒计时。取消后**必须重新确认满**才会再次介入 ——
      // 否则用户点完取消，下一拍就又布防上（点取消等于没点），详见 thermal_guard_math。
      thermal_guard::cancel(st);
      return;
    case CMD_METRICS_APPLY_CPU_MAX: settings_host::apply_metrics_cpu_max(st); break;
    case CMD_METRICS_APPLY_GPU_MAX: settings_host::apply_metrics_gpu_max(st); break;
    case CMD_METRICS_APPLY_FAN_MAX: settings_host::apply_metrics_fan_max(st); break;
    case CMD_METRICS_APPLY_NOTIFY_SEC: settings_host::apply_metrics_notify_sec(st); break;
    default: break;
  }
  runtime::invalidate();
}

// ── 截图页（3.23.0）──

namespace {

std::string wide_to_utf8(const std::wstring& w) {
  if (w.empty()) return std::string();
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string s(static_cast<std::size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
  return s;
}

std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring w(static_cast<std::size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

}  // namespace

void on_screenshot_command(Cmd id, UiState& st) {
  ScreenshotPageState& sc = st.screenshot;
  const int slot = screenshot_page_slot_of(static_cast<int>(id));

  switch (slot) {
    case kShotSlotCaptureNow:
      // 「立即截图」走与热键完全同一条路径（含让出规则与诊断回填）。
      screenshot_host::capture_now(st);
      return;
    case kShotSlotBackendAuto:
      sc.backend = "auto";
      break;
    case kShotSlotBackendGdi:
      sc.backend = "gdi";
      break;
    case kShotSlotBackendDxgi:
      // 选 DXGI 时先探一次：不可用就当场告诉用户真因，而不是等他截图失败一次。
      if (!sc.dxgi_checked) screenshot_host::probe_dxgi(st);
      sc.backend = "dxgi";
      break;
    case kShotSlotQualityMinus:
      sc.jpeg_quality = std::clamp(sc.jpeg_quality - 5, 1, 100);
      break;
    case kShotSlotQualityPlus:
      sc.jpeg_quality = std::clamp(sc.jpeg_quality + 5, 1, 100);
      break;
    case kShotSlotAlsoSave:
      sc.also_save = !sc.also_save;
      break;
    case kShotSlotExitAsk:
      sc.exit_ask = !sc.exit_ask;
      break;
    case kShotSlotBlockFullscreen:
      sc.block_fullscreen = !sc.block_fullscreen;
      break;
    case kShotSlotPinTop:
      sc.pin_top = !sc.pin_top;
      break;
    case kShotSlotPinBorder:
      sc.pin_border = !sc.pin_border;
      break;
    case kShotSlotTemplateDropdown:
      // 就地展开/收起（3.23.6）。不是落盘状态，只是 UI 瞬态。
      sc.template_dropdown_open = !sc.template_dropdown_open;
      runtime::invalidate();
      return;
    case kShotSlotBrowseDir: {
      const std::wstring current = utf8_to_wide(sc.save_dir);
      const std::wstring picked = screenshot::image_io::ask_folder(runtime::main_hwnd.load(), current);
      if (picked.empty()) return;  // 取消不是错误
      sc.save_dir = wide_to_utf8(picked);
      edit_fields::set_text("screenshot_save_dir", sc.save_dir);
      break;
    }
    case kShotSlotResetDefaults:
      sc.backend = "auto";
      sc.detect_level = 1;
      sc.theme = 0;
      sc.exit_ask = true;
      sc.format = 0;
      sc.jpeg_quality = 90;
      sc.also_save = false;
      sc.name_template = 0;
      sc.save_dir.clear();
      sc.block_fullscreen = false;
      sc.block_apps.clear();
      sc.pin_top = true;
      sc.pin_border = true;
      edit_fields::set_text("screenshot_save_dir", sc.save_dir);
      edit_fields::set_text("screenshot_block_apps", sc.block_apps);
      toast_queue().push("截图设置已恢复默认（快捷键在下方各行单独恢复）", Tone::Success);
      break;
    default:
      break;
  }

  // 三个「等差段」（识别粒度 / 格式 / 主题 / 模板）用「命令 − 基址 = 下标」解码。
  if (slot >= kShotSlotDetectFirst && slot < kShotSlotDetectFirst + kShotSlotDetectCount) {
    sc.detect_level = slot - kShotSlotDetectFirst;
  } else if (slot >= kShotSlotFormatFirst && slot < kShotSlotFormatFirst + kShotSlotFormatCount) {
    sc.format = slot - kShotSlotFormatFirst;
  } else if (slot >= kShotSlotThemeFirst && slot < kShotSlotThemeFirst + kShotSlotThemeCount) {
    sc.theme = slot - kShotSlotThemeFirst;
  } else if (slot >= kShotSlotTemplateFirst &&
             slot < kShotSlotTemplateFirst + kShotSlotTemplateCount) {
    sc.name_template = slot - kShotSlotTemplateFirst;
    // 选中一项后收起下拉（点行即选，与「目标软件」选择器同一手感）。
    sc.template_dropdown_open = false;
  }

  settings_host::schedule_persist(st);
  runtime::invalidate();
}

void dispatch_command(Cmd id, UiState& st, scheduler::SchedulerApp& app, HWND hwnd) {
  if (id == CMD_NONE) return;
  // 「文件名模板」就地展开的下拉：点到任何其它地方都先收起（3.23.6）。
  // 用槽位判定而不是命令对象：下拉项复用的就是 kShotSlotTemplateFirst..+7 那 7 个号。
  if (st.screenshot.template_dropdown_open) {
    const int sid = screenshot_page_slot_of(static_cast<int>(id));
    const bool dropdown_related =
        sid == kShotSlotTemplateDropdown ||
        (sid >= kShotSlotTemplateFirst && sid < kShotSlotTemplateFirst + kShotSlotTemplateCount);
    if (!dropdown_related) {
      st.screenshot.template_dropdown_open = false;
      runtime::invalidate();
    }
  }
  // 按命令所属区域分派；顺序仅影响可读性，ID 各自唯一
  if (is_nav_command(static_cast<int>(id))) {
    on_nav_command(id, st);
  } else if (id >= CMD_DISMISS_HIB_WARN && id <= CMD_DISMISS_UNCLAIMED) {
    on_home_command(id, st, app);
  } else if (id >= CMD_HOME_HIB30 && id <= CMD_HOME_HERO_HIB30) {
    on_home_command(id, st, app);
    // 计划中心：显式列出会随页面增多的固定命令，动态选项（类型 / 触发 / 重复 / 星期 /
    // 软件选择行 / 列表行）统一落到下面的兜底分支 —— 那里同样由 on_plan_center_command
    // 按各自的基址判定，改这里不会漏掉任何一段。
  } else if (id == CMD_PLANS_NEW || id == CMD_PLANS_CREATE || id == CMD_PLANS_CANCEL_FORM ||
             id == CMD_PLANS_FILTER_ALL || id == CMD_PLANS_FILTER_ACTIVE ||
             id == CMD_PLANS_FILTER_DONE || id == CMD_PLANS_PICK_PROGRAM ||
             id == CMD_PLANS_PICK_TIME) {
    on_plan_center_command(id, st, app, hwnd);
  } else if (is_wake_command(static_cast<int>(id))) {
    on_wake_command(id, st, app);
  } else if (id >= CMD_SET_AUTOSTART && id <= CMD_SET_CHECK_UPDATE) {
    on_settings_command(id, st, hwnd);
  } else if (id >= CMD_PROGRAM_NEW && id <= CMD_PROGRAM_SELECT) {
    on_programs_command(id, st, hwnd);
  } else if (is_program_row_cmd(static_cast<int>(id))) {
    on_program_row_command(id, st);
  } else if (is_screenshot_page_command(static_cast<int>(id))) {
    // 截图页（3.23.0）：必须排在兜底分支之前，否则会被 on_plan_center_command 接走
    // （与性能监控 / 全局热键同一条注意事项）。
    on_screenshot_command(id, st);
  } else if (is_display_command(static_cast<int>(id))) {
    on_display_command(id, st);
  } else if (is_metrics_command(static_cast<int>(id))) {
    // 性能监控（3.20.0）：必须排在兜底分支之前 —— 否则这些命令会被
    // on_plan_center_command 接走，表现为「点了没反应」（与全局热键同一条注意事项）。
    on_metrics_command(id, st);
  } else if (is_hotkey_command(static_cast<int>(id))) {
    // 全局热键（3.16.0）：必须排在兜底分支之前 —— 否则这些命令会被
    // on_plan_center_command 接走，表现为「点了没反应」。
    on_hotkey_command(id, st);
  } else if (is_input_lock_command(static_cast<int>(id))) {
    // 临时禁用鼠标 / 键盘（3.21.0）：同上，必须排在兜底分支之前。
    on_input_lock_command(id, st);
  } else if (is_edit_frame_cmd(static_cast<int>(id))) {
    // 输入框外框的留白也被注册成命中（见 edit_fields::draw_frame）：点上去等于点进输入框。
    edit_fields::focus_by_index(edit_frame_index_of(static_cast<int>(id)));
  } else if (id == CMD_UPDATE_INSTALL || id == CMD_UPDATE_LATER || id == CMD_UPDATE_SHOW) {
    on_update_command(id, st);
  } else if (is_dialog_command(id)) {
    on_dialog_command(id, st, app);
  } else {
    // 计划中心的动态选项（类型 / 触发 / 重复 / 星期 / 软件选择行 / 列表行内取消）：
    // 基址判定全部收在 on_plan_center_command 里，别在这里再复制一份区间比较。
    on_plan_center_command(id, st, app, hwnd);
  }
}

// ── 全局热键（3.16.0）──

namespace hk = hotkey_math;

// 录制捕获的超时：5 秒。取「人读完一行提示再伸手去按键」够用，又不至于让录制态
// 长时间挂着吞掉所有按键（那期间用户正常打字会毫无反应，极易被当成软件卡死）。
constexpr int64_t kHotkeyRecordTimeoutMs = 5000;

// 把一条候选绑定落到某个动作上：冲突检测 → 通过则写入 + 接线 + 落盘。
// 冲突时**保持录制态**（而不是退掉）：用户听到提示后可以直接改按同一个键重录，
// 退掉的话就得再点一次「录制」。
static bool commit_hotkey_binding(UiState& st, int action, const hk::Binding& candidate) {
  const int conflict = hk::find_conflict(st.settings.hotkey_bindings, candidate, action);
  if (conflict != hk::kNoConflict) {
    toast_queue().push(hk::conflict_message(conflict), Tone::Caution);
    runtime::invalidate();
    return false;
  }
  st.settings.hotkey_bindings[action] = candidate;
  // 截图动作（3.23.0）：**录完就生效**。
  // 全局快捷键总开关默认是关的（音量/亮度不该默认替用户装钩子），但用户在截图页亲手录了
  // 一条组合键，期待的是「按下就能截图」——只录不生效正是「录制的截图组合键未生效」的成因。
  // 这里代为打开总开关并说明，用户仍可随时在设置页关掉。
  bool auto_enabled = false;
  if (action >= hk::kVolumeActionCount && candidate.is_set() && !st.settings.hotkey_enabled) {
    st.settings.hotkey_enabled = true;
    auto_enabled = true;
  }
  // 生效值立刻跟着走：否则「界面显示已绑定、实际没绑定」会持续到下次启动。
  settings_host::apply_hotkey(st);
  settings_host::persist(st);
  if (auto_enabled) {
    toast_queue().push("已自动开启全局快捷键，现在按这条组合键即可截图（可在「设置」页关闭）",
                       Tone::Success);
  }
  runtime::invalidate();
  return true;
}

void cancel_hotkey_recording(UiState& st) {
  if (st.settings.hotkey_recording < 0) return;
  st.settings.hotkey_recording = -1;
  st.settings.hotkey_recording_trigger = hotkey_math::Trigger::None;
  st.settings.hotkey_recording_mods = 0;
  st.settings.hotkey_recording_deadline_ms = 0;
  // 恢复全局键盘钩子的拦截。忘了这一步会得到「录制一次之后就再也录不到了」，
  // 而且因为界面看不出差别，极难自查。
  hotkey_host::set_capture_active(false);
  runtime::invalidate();
}

void expire_hotkey_recording(UiState& st, int64_t now) {
  if (st.settings.hotkey_recording < 0) return;
  if (now < st.settings.hotkey_recording_deadline_ms) return;
  cancel_hotkey_recording(st);
  toast_queue().push("已取消录制（5 秒未按键）", Tone::Neutral);
}

bool capture_hotkey_key(UiState& st, int vk, bool sys_key, bool key_down) {
  const int action = st.settings.hotkey_recording;
  if (action < 0 || action >= hk::kActionCount) return false;
  // Esc 取消（按下就退出，不能等抬起）。
  if (key_down && vk == VK_ESCAPE) {
    cancel_hotkey_recording(st);
    return true;
  }
  const bool is_modifier = hk::is_modifier_vk(vk);
  const hk::Trigger trigger = st.settings.hotkey_recording_trigger;
  if (trigger == hk::Trigger::Key) {
    // ── 键盘触发：非修饰键按下即提交 ──
    // 抬起不提交，但仍然消费掉（否则它会落到内置快捷键 / 输入框里去）。
    if (!key_down || is_modifier) return true;
    const uint8_t mods = hotkey_host::sample_mods();
    if (mods == 0) {
      // 裸键的运行期语义是「吞掉该键在全系统的每一次按下」（见 hotkey_math::normalize），
      // 那等于让用户失去一个键。必须在这里说清，而不是默默不录。
      toast_queue().push("键盘触发至少需要一个修饰键（Ctrl / Alt / Shift / Win）",
                         Tone::Caution);
      runtime::invalidate();
      return true;
    }
    const hk::Binding candidate{mods, hk::Trigger::Key, vk};
    if (commit_hotkey_binding(st, action, candidate)) {
      toast_queue().push(std::string(hk::action_label(static_cast<hk::Action>(action))) +
                             "已设为 " + hk::binding_label(candidate),
                         Tone::Success);
      cancel_hotkey_recording(st);
    }
    return true;
  }
  // ── 滚轮触发 ──
  if (is_modifier) {
    if (key_down) {
      // 只更新快照，不提交：按下即提交会让「Ctrl+滚轮」录不出来（按 Ctrl 就结束了）。
      st.settings.hotkey_recording_mods = hotkey_host::sample_mods();
      runtime::invalidate();  // 让「已按住：Alt」这行提示实时更新
    } else {
      // 抬起最后一个按下的修饰键 = 提交。用的是按下瞬间的快照，所以
      // 「Ctrl 然后 Shift，松手顺序任意」都能得到 Ctrl+Shift。
      const hk::Binding candidate{st.settings.hotkey_recording_mods, trigger, 0};
      if (commit_hotkey_binding(st, action, candidate)) {
        toast_queue().push(std::string(hk::action_label(static_cast<hk::Action>(action))) +
                               "已设为 " + hk::binding_label(candidate),
                           Tone::Success);
        cancel_hotkey_recording(st);
      }
    }
    return true;
  }
  // 滚轮录制态下按了普通键：给一次提示而不是静默吞掉（否则用户会以为按键坏了）。
  if (key_down && !sys_key) {
    toast_queue().push("请按住 Ctrl / Alt / Shift / Win 后松开，或按 Esc 取消", Tone::Caution);
    runtime::invalidate();
  }
  return true;
}

void apply_hotkey(UiState& st, hk::Action action) {
  auto& dp = st.display;
  // 步进读生效值（原子量），不是界面镜像：钩子线程投递时镜像可能还没同步。
  const int step = hotkey_host::step_percent();
  switch (action) {
    case hk::Action::VolumeUp:
    case hk::Action::VolumeDown: {
      // 与 CMD_DISPLAY_VOL_STEP_UP/DOWN 逐字同构：基准取「当前显示值」而不是 dp.volume，
      // 否则在途期间用户会看到数字跳回。volume_ok 为假（没有音频端点）时什么都不做。
      if (!dp.volume_ok) return;
      const int delta = (action == hk::Action::VolumeUp) ? step : -step;
      dp.volume = static_cast<int>(
          slider_math::clamp_value(static_cast<float>(display_volume_shown(dp) + delta), 0.0f,
                                    100.0f));
      commit_display_volume(st);
      // 浮层显示的就是刚写下的目标值（与显示页在结果回来之前显示的数是同一个）。
      osd::View view;
      view.kind = osd::Kind::Volume;
      view.percent = dp.volume;
      view.muted = dp.muted;
      osd::show(view);
      break;
    }
    case hk::Action::BrightnessUp:
    case hk::Action::BrightnessDown: {
      // 逐屏下发，与「每块屏一行滑块」完全同一条路径。读不到 / 不支持的屏跳过
      // （display_brightness_shown_at 返回 -1），绝不用 -1 去算亮度。
      const int delta = (action == hk::Action::BrightnessUp) ? step : -step;
      // 浮层只报光标所在屏的数值，所以要拿与 MonitorBrightness::index 同一 index 空间的下标。
      const int cursor_index = display::monitor_index_under_cursor();
      int cursor_row = -1;
      int adjusted = 0;
      for (int row = 0; row < static_cast<int>(dp.monitors.size()); ++row) {
        const int shown = display_brightness_shown_at(dp, row);
        if (shown < 0) continue;
        if (dp.monitors[static_cast<size_t>(row)].index == cursor_index) cursor_row = row;
        const int next =
            static_cast<int>(slider_math::clamp_value(static_cast<float>(shown + delta), 0.0f,
                                                      100.0f));
        commit_display_brightness_row(st, row, next);
        ++adjusted;
      }
      // 一块屏都没下发（全都不支持亮度）：没有任何数值可报，不弹浮层。
      if (adjusted > 0) {
        // 在 commit 之后回读：在途意图保证这里拿到的是刚下发的新值（与显示页同口径）。
        const int cursor_shown =
            cursor_row >= 0 ? display_brightness_shown_at(dp, cursor_row) : -1;
        osd::View view;
        view.kind = osd::Kind::Brightness;
        view.adjusted_monitors = adjusted;
        // 光标所在屏不支持亮度时如实写「不支持 + 已调节其他 N 块屏」，
        // 不拿别的屏的数字冒充它的数值。
        view.unsupported = cursor_shown < 0;
        if (cursor_shown >= 0) view.percent = cursor_shown;
        osd::show(view);
      }
      break;
    }
    case hk::Action::Screenshot:
    case hk::Action::QuickCapture:
    case hk::Action::PinClipboard:
    case hk::Action::TogglePins:
      // 截图类动作（3.23.0）：交给 screenshot_host 统一处理（含「让出热键」判定与
      // 配置快照）。这里直接 return —— 它们自己会开覆盖层 / 弹 Toast / 请求重绘，
      // 末尾那次 invalidate 对它们没有意义。
      screenshot_host::on_hotkey(st, static_cast<int>(action));
      return;
    default:
      return;
  }
  // 只补一次重绘，不弹 Toast：热键是**连续**触发的，每格弹一次提示会立刻变成噪音。
  runtime::invalidate();
}

void handle_hotkey_status(UiState& st) {
  // 回读生效值刷新界面镜像（装 / 卸钩是异步的，镜像会落后一小段时间）。
  const bool was_enabled = st.settings.hotkey_enabled;
  st.settings.hotkey_enabled = hotkey_host::enabled();
  st.settings.hotkey_step_percent = hotkey_host::step_percent();
  hotkey_host::copy_bindings(st.settings.hotkey_bindings);
  if (st.settings.hotkey_enabled && !hotkey_host::mouse_hook_installed() &&
      !hotkey_host::keyboard_hook_installed()) {
    // 开关开着但一个钩子都没挂上：把界面弹回关闭，不让「显示开着、按了没反应」成立。
    const std::string why = hotkey_host::last_error();
    st.settings.hotkey_enabled = false;
    hotkey_host::apply_config(false, st.settings.hotkey_step_percent,
                              st.settings.hotkey_bindings);
    settings_host::persist(st);
    toast_queue().push(why.empty()
                           ? std::string("全局快捷键钩子安装失败，已关闭该功能")
                           : ("全局快捷键钩子安装失败：" + why + "，已关闭该功能"),
                       Tone::Danger);
  } else if (was_enabled != st.settings.hotkey_enabled) {
    settings_host::persist(st);
  }
  // 热键的数值全部来自 UiState::display（音量基准、逐屏亮度列表），而这两个字段原先只在
  // **进入显示页**时才被填充（window.cpp 换页分支里的 request_display_refresh）。于是
  // 「开机即托盘驻留、从没打开过显示页」的机器上：亮度热键完全无效（monitors 为空，
  // 循环 0 行），音量热键还会以本地初值 50 为基准跳变 —— 浮层要显示的正是这个数，
  // 所以开启热键时预热一次真值。request_display_refresh 本身幂等（已在途即忽略）。
  //
  // 预热只做在「进程内首次拿到热键已开启」与「之后每次由关到开」两处：kMsgHotkeyStatus
  // 在改步进 / 改绑定 / 恢复默认时也会来，那些时候真值已经在手里，再预热会让显示页进入
  // 「读取中…」并禁用它自己的刷新按钮几百毫秒。
  //
  // 判据必须是**上一次观察到的生效值**（下面这个 static），不能用 was_enabled ——
  // settings_host::toggle_hotkey 在投递 kMsgHotkeyStatus **之前**就把 UiState 镜像翻成了
  // 新值（先 `st.settings.hotkey_enabled = next`，装 / 卸钩完成后钩子线程才回投状态消息），
  // 于是状态消息到达时 was_enabled 恒等于 hotkey_host::enabled()，`!was_enabled` 永远是假，
  // 「由关到开」会退化成死条件（预热变成「每进程一次」，比不写还窄：旧代码在关→开时是
  // **会**预热的）。static 记的是上一次状态消息看到的生效值，与本次回读值比较才真正代表
  // 「由关到开」；首次为 false，因此冷启动即已开启的路径也命中。
  static bool last_enabled = false;
  if (st.settings.hotkey_enabled && !last_enabled) request_display_refresh(st);
  last_enabled = st.settings.hotkey_enabled;
  runtime::invalidate();
}

// ── 临时禁用鼠标 / 键盘（3.21.0）──

namespace {

namespace il = input_lock_math;

// 起 3 秒反悔窗口。目标集合是「当前已锁的 + 本次要加的」：锁定中再加禁一个设备时，
// 到点落成的必须是两个设备都禁用，而不是把已锁的那个解掉（那是「关掉一个开关」的语义）。
void begin_input_lock_arm(UiState& st, bool mouse, bool keyboard) {
  auto& state = st.input_lock;
  state.pending = true;
  state.pending_deadline_ms = now_ms() + il::kArmCountdownMs;
  state.pending_mouse = mouse;
  state.pending_keyboard = keyboard;
  state.cancelled_at_ms = 0;
  toast_queue().push(
      std::to_string(il::countdown_seconds(il::kArmCountdownMs)) + " 秒后禁用" +
          il::devices_label(mouse, keyboard) + "，点「取消」可撤回",
      Tone::Caution);
  runtime::invalidate();
}

// 撤销反悔窗口（用户点了「取消」或又点了一次开关）。
void cancel_input_lock_arm(UiState& st) {
  auto& state = st.input_lock;
  if (!state.pending) return;
  state.pending = false;
  state.pending_deadline_ms = 0;
  state.pending_mouse = false;
  state.pending_keyboard = false;
  state.cancelled_at_ms = now_ms();
  toast_queue().push("已取消键鼠禁用", Tone::Neutral);
  runtime::invalidate();
}

}  // namespace

void release_input_lock(UiState& st, const char* reason) {
  auto& state = st.input_lock;
  // 「本来就没锁」只能在调用 input_lock::release() **之前**判定：那之后原子量已经清了。
  const bool was_locked = il::any_locked(state.mouse, state.keyboard);
  state.pending = false;
  state.pending_deadline_ms = 0;
  state.pending_mouse = false;
  state.pending_keyboard = false;
  input_lock::release();
  settings_host::refresh_input_lock(st);
  state.error.clear();
  if (was_locked && reason != nullptr && reason[0] != '\0') {
    toast_queue().push(reason, Tone::Neutral);
  }
  runtime::invalidate();
}

void on_input_lock_command(Cmd id, UiState& st) {
  auto& state = st.input_lock;
  const int slot = input_lock_slot_of(static_cast<int>(id));

  // 反悔窗口期间点任何键鼠禁用控件 = 撤回（不再解释本次点击的其它含义）：
  // 否则「点开关起倒计时，又点一次想取消」会立刻开始一轮新的倒计时，用户永远撤不掉。
  if (state.pending && slot != kInputLockSlotApply) {
    cancel_input_lock_arm(st);
    return;
  }

  switch (slot) {
    case kInputLockSlotMouse:
    case kInputLockSlotKeyboard: {
      const bool is_mouse = (slot == kInputLockSlotMouse);
      const bool now_locked = is_mouse ? state.mouse : state.keyboard;
      bool want_mouse = state.mouse;
      bool want_keyboard = state.keyboard;
      if (is_mouse) {
        want_mouse = !want_mouse;
      } else {
        want_keyboard = !want_keyboard;
      }

      if (!want_mouse && !want_keyboard) {
        release_input_lock(st, "已解除键鼠禁用");
        return;
      }
      if (now_locked) {
        // 缩小集合（关掉其中一个）：立即生效，且**不动**截止时刻 ——
        // 走 apply 会把另一个设备剩余的时长重置成满值（等于点一下鼠标就续了 15 分钟）。
        input_lock::set_devices(want_mouse, want_keyboard);
        settings_host::refresh_input_lock(st);
        toast_queue().push(il::devices_label(want_mouse, want_keyboard) + "已解除",
                           Tone::Neutral);
        break;
      }
      // 加禁：本机点击一律先走 3 秒反悔窗口（鼠标一锁就再也点不到「取消」）。
      begin_input_lock_arm(st, want_mouse, want_keyboard);
      break;
    }
    case kInputLockSlotCancel:
      cancel_input_lock_arm(st);
      break;
    case kInputLockSlotRelease:
      release_input_lock(st, "已解除键鼠禁用");
      break;
    case kInputLockSlotApply:
      // 输入框解析 / 落盘 / 锁定中重新计时都在 settings_host 里（远程指令走同一条 apply 语义）。
      settings_host::apply_input_lock_minutes(st);
      break;
    default:
      break;
  }
  runtime::invalidate();
}

void tick_input_lock(UiState& st) {
  auto& state = st.input_lock;
  const int64_t now = now_ms();

  // 1) 反悔窗口到期 → 真正生效。判定用「到点即落地」，与 power_countdown 同款口径。
  if (state.pending && now >= state.pending_deadline_ms) {
    const bool mouse = state.pending_mouse;
    const bool keyboard = state.pending_keyboard;
    state.pending = false;
    state.pending_deadline_ms = 0;
    if (il::any_locked(mouse, keyboard)) {
      input_lock::apply(mouse, keyboard, state.minutes);
      settings_host::refresh_input_lock(st);
      toast_queue().push(il::devices_label(mouse, keyboard) + "已禁用 " +
                             std::to_string(state.minutes) + " 分钟，紧急解除 " +
                             il::kEmergencyHotkeyText,
                         Tone::Caution);
    }
    runtime::invalidate();
  }

  // 2) 到期自动解除。remain_ms == 0 是唯一判据（单调钟，system 校时不影响它）。
  //    这里也顺手接住「远程把时长改短」等外部改动的结果 —— 镜像每拍都会回读到真值。
  const input_lock::State live = input_lock::state();
  if (il::any_locked(live.mouse, live.keyboard)) {
    if (live.remain_ms == 0) {
      release_input_lock(st, "键鼠禁用已到期，已自动解除");
    } else if (live.mouse != state.mouse || live.keyboard != state.keyboard ||
               live.until_epoch_ms != state.until_ms) {
      // 生效值被别的入口改了（云端指令 / 装钩结果）：镜像必须跟着走，否则界面会一直显示旧值。
      settings_host::refresh_input_lock(st);
      runtime::invalidate();
    }
  } else if (il::any_locked(state.mouse, state.keyboard)) {
    // 反向漂移（原子量已经清了但镜像还留着）：同样以生效值为准。
    settings_host::refresh_input_lock(st);
    runtime::invalidate();
  }

  // 3) 「已取消禁用」提示窗口过期 → 补一帧把文案清掉（否则会一直留在界面上）。
  if (state.cancelled_at_ms > 0 && now - state.cancelled_at_ms >= il::kCancelledHintMs) {
    state.cancelled_at_ms = 0;
    runtime::invalidate();
  }
}

bool input_lock_subsecond(const UiState& st) { return st.input_lock.pending; }

bool input_lock_second_ticker(const UiState& st) {
  if (st.page != Page::Settings) return false;
  const auto& state = st.input_lock;
  return state.pending || state.cancelled_at_ms > 0 ||
         il::any_locked(state.mouse, state.keyboard);
}

void handle_input_lock_unlock(UiState& st) {
  // 紧急组合命中：不管此刻是谁触发的，一律解除（含在途的反悔窗口）。
  release_input_lock(st, "已通过紧急组合解除键鼠禁用");
}

void handle_input_lock_status(UiState& st) {
  settings_host::refresh_input_lock(st);
  const input_lock::State live = input_lock::state();
  const std::string why = input_lock::last_error();
  st.input_lock.error = why;

  const bool mouse_broken = live.mouse && !input_lock::mouse_hook_installed();
  const bool keyboard_broken = live.keyboard && !input_lock::keyboard_hook_installed();
  if (!mouse_broken && !keyboard_broken) {
    runtime::invalidate();
    return;
  }

  // 请求了但钩子没挂上：绝不留在「开关开着、实际没生效」的自相矛盾状态 ——
  // 现场动一下鼠标就露馅，而用户会以为是自己没设对。直接回滚成未禁用并说明真因。
  const std::string who = il::devices_label(mouse_broken, keyboard_broken);
  input_lock::release();
  settings_host::refresh_input_lock(st);
  toast_queue().push((who.empty() ? std::string("键鼠") : who) + "禁用未生效：" +
                         (why.empty() ? std::string("未知原因") : why),
                     Tone::Danger);
  runtime::invalidate();
}

void on_hotkey_command(Cmd id, UiState& st) {
  const int raw = static_cast<int>(id);
  auto& settings = st.settings;

  if (raw == kHotkeyToggleCmd) {
    // 点开关前先退出录制：录制态与开关并存会出现「开关关了但钩子还挂着」的错觉
    // （钩子的存废由 apply_config 按 enabled 决定，而录制期间是透明的）。
    cancel_hotkey_recording(st);
    settings_host::toggle_hotkey(st);
    return;
  }
  if (raw == kHotkeyResetCmd) {
    cancel_hotkey_recording(st);
    settings_host::reset_hotkey_defaults(st);
    return;
  }
  if (is_hotkey_step_cmd(raw)) {
    const int step = settings_host::set_hotkey_step(
        st, hotkey_math::step_option_at(hotkey_step_index_of(raw)));
    toast_queue().push("每格步进 " + std::to_string(step) + "%", Tone::Success);
    runtime::invalidate();  // Toast 是后弹的，补一次重绘（与 apply_remind_lead 同款顺序）
    return;
  }
  if (!is_hotkey_row_cmd(raw)) return;

  const int row = hotkey_row_of(raw);
  const int slot = hotkey_row_slot_of(raw);
  if (row < 0 || row >= hotkey_math::kActionCount) return;

  // 三个触发器按钮**就是录制入口**：点一下 = 「把这条动作绑成这个触发器，现在开始录」。
  // 再点同一个按钮 = 取消录制（同一个按钮既进又出，符合「点一下开始、再点一下结束」）。
  if (slot == kHotkeySlotTriggerUp || slot == kHotkeySlotTriggerDown ||
      slot == kHotkeySlotTriggerKey) {
    const hotkey_math::Trigger trigger = hotkey_math::trigger_at(slot);
    if (settings.hotkey_recording == row && settings.hotkey_recording_trigger == trigger) {
      cancel_hotkey_recording(st);
      return;
    }
    cancel_hotkey_recording(st);
    settings.hotkey_recording = row;
    settings.hotkey_recording_trigger = trigger;
    settings.hotkey_recording_deadline_ms = now_ms() + kHotkeyRecordTimeoutMs;
    // 种子取「此刻按住的修饰键」：于是「按住 Alt → 点按钮 → 松开 Alt」也能录到 Alt。
    settings.hotkey_recording_mods = hotkey_host::sample_mods();
    // 让全局键盘钩子透传，否则它会先吃掉第一下按键，录制永远录不到。
    hotkey_host::set_capture_active(true);
    runtime::invalidate();
    return;
  }
  if (slot == kHotkeySlotClear) {
    cancel_hotkey_recording(st);
    settings.hotkey_bindings[row] = hotkey_math::Binding{};
    settings_host::apply_hotkey(st);
    settings_host::persist(st);
    toast_queue().push(std::string(hotkey_math::action_label(
                           static_cast<hotkey_math::Action>(row))) +
                           "快捷键已清除",
                       Tone::Neutral);
    runtime::invalidate();
  }
}

bool dispatch_shortcut(int vk, bool ctrl, UiState& st) {
  if (!ctrl) return false;
  switch (vk) {
    case '1': st.page = Page::Home; return true;
    case '2': st.page = Page::Plans; return true;
    case '3': st.page = Page::Wake; return true;
    case '4': st.page = Page::Programs; return true;
    case '5':
#ifdef HIBERNATE_CTL_WINUI_SETTINGS
      if (winui_settings::launch(runtime::main_hwnd.load())) return true;
#endif
      st.page = Page::Settings;
      return true;
    // Ctrl+6 = 显示与音量（侧栏顺序排在设置之前，但号段沿用递增，避免改掉既有肌肉记忆）
    case '6': st.page = Page::Display; return true;
    // Ctrl+7 = 性能监控（3.20.0）
    case '7': st.page = Page::Metrics; return true;
    case 'N': st.page = Page::Plans; st.plan_center.open = true; return true;
    default: return false;
  }
}

}  // namespace gui
