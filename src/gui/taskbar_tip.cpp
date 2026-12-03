// 悬停任务栏按钮时的自绘占用提示。实现说明见头文件（含「为什么不是改原生 tooltip」）。

#include "gui/taskbar_tip.h"

#include <windows.h>

#include <objbase.h>  // IStream：gdiplus 头依赖它
#include "gdiplus_compat.h"
#include <uiautomation.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config_store.h"  // --debug-uia-trace 的日志落到 <app_data>\uia_trace.log
#include "gui/dpi.h"
#include "gui/metrics_host.h"
#include "gui/taskbar_tip_math.h"  // 「这是不是系统图标」的判据（纯逻辑，另有单测）
#include "gui/theme.h"
#include "gui/widgets.h"
#include "metrics_math.h"
#include "power.h"

namespace gui {
namespace taskbar_tip {

namespace {

constexpr wchar_t kClass[] = L"hibernate_ctl_taskbar_tip";

constexpr int kPollMs = 120;         // 检测线程轮询间隔（光标是否在任务栏上，纯 Win32，很便宜）
constexpr int kUiaThrottleMs = 220;  // UIA 命中节流：单次调用几十毫秒，不能按 120ms 打
constexpr int kMoveThresholdPx = 3;  // 光标移动超过它才重新命中（同一按钮上别反复问 UIA）
// 右击后「不再弹」的解除距离（3.20.9）：光标离开右击点这么远才算离开。
// 取 24px（≈ 任务栏按钮高度的一半）：在同一个按钮上抖不会解除，挪到别的按钮 / 菜单里就会。
constexpr int kLatchReleasePx = 24;

constexpr float kTipW = 306.0f;
constexpr float kPad = 8.0f;         // 卡片内边距（3.20.4：12 → 8）
constexpr float kAccentW = 3.0f;     // 左侧 accent 竖条宽度
constexpr float kAccentGap = 8.0f;   // 竖条到文字的间距
constexpr float kTitleH = 16.0f;     // 标题行高
constexpr float kLineGap = 2.0f;     // 标题行与参数行的间距
constexpr float kDetailH = 16.0f;    // 参数行高
// 卡片高度由行高与内边距**算出来**，不再是手写的 76（3.20.4 紧凑化）：高度一旦是手写常数，
// 改字号就得同时改三处，忘了改的那次就是「文字离卡片底边多出一大截」。
constexpr float kTipH = kPad * 2 + kTitleH + kLineGap + kDetailH;  // = 50
constexpr float kRadius = 8.0f;
// 提示框底边与按钮顶边的间距。3.20.4：8 → 2 —— 任务栏按钮的顶边基本就是任务栏顶边，
// 8px 的缝会让卡片「浮」在任务栏上方，而任务栏预览浮层也在那一带，遮得更多。
constexpr float kGapAbove = 2.0f;

// ── 检测结果：工作线程写，UI 线程读 ──
struct Hit {
  bool valid = false;
  std::wstring name;
  RECT button{};  // 按钮的屏幕矩形
  // 命中的是「显示隐藏的图标」展开面板里的图标时，面板自身的矩形（卡片据此摆到面板左侧）。
  bool has_panel = false;
  RECT panel{};
  POINT at{};  // 命中时的光标位置（用于「移动超过阈值才重查」）
  int64_t at_ms = 0;
};

std::mutex g_hit_mutex;
Hit g_hit;
std::mutex g_forced_mutex;
std::wstring g_forced_name;  // 非空 = 调试强制显示
std::atomic<bool> g_running{false};
std::atomic<bool> g_stop{false};
// 通知区第三方托盘图标是否也弹占用（3.20.6）。UI 线程每拍写、检测线程读。
// 与 g_running 分开：主开关关掉时整条链路都不存在（无线程、无窗口），这个是「已经跑着，
// 但托盘图标那一类放不放行」。
std::atomic<bool> g_tray_enabled{false};
// --debug-uia-trace：把检测线程每一拍看到的 UIA 原始数据写进日志（见 set_debug_trace）。
// 日志由检测线程（每次命中）与 UI 线程（真正弹了哪张卡片）两处写，因此要一把锁。
std::atomic<bool> g_trace{false};
std::mutex g_trace_mutex;
FILE* g_trace_file = nullptr;  // 懒打开；进程退出由 CRT 收尾，不必显式 fclose
bool g_trace_open_failed = false;
std::thread g_thread;
HANDLE g_wake = nullptr;

// ── 提示窗状态 ──
struct WindowState {
  HWND hwnd = nullptr;
  bool visible = false;
  RECT target{};
  std::wstring name;
  uint32_t pid = 0;
  bool same_name = false;

  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  HBITMAP mem_bmp_old = nullptr;
  int mem_w = 0, mem_h = 0;
  int region_w = 0, region_h = 0;
};

WindowState g;

std::string to_utf8(const std::wstring& text) {
  if (text.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string out(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), size,
                      nullptr, nullptr);
  return out;
}

std::wstring to_wide(const std::string& text) {
  if (text.empty()) return {};
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                       nullptr, 0);
  if (size <= 0) return {};
  std::wstring out(static_cast<size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), size);
  return out;
}

std::string lower_ascii(std::string text) {
  for (char& ch : text) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return text;
}

// 取名字的第一行（并去掉首尾空白）。
//
// 托盘图标的 UIA 名字是它那条**原生 tooltip 的全文**，多行应用的图标就是好几行 —— 实测
// Snipaste：「Snipaste 2.8.1-Beta\n截屏快捷键: Alt+1\n贴图快捷键: Alt+3\n贴图: 0 [Default]」。
// 卡片只有一行标题的位置，把多行丢给 GDI+ 会在卡片里画出 3~4 行、压到下面的参数行上
// （用户报的重叠就是这个，只有多行 tooltip 的应用会中）。第一行正好是应用自己的名字，
// 顺带让 match_pid 拿到一个更干净的比对串（原来那串带换行，标题比对基本必然失配）。
std::wstring first_line(std::wstring text) {
  const std::size_t pos = text.find_first_of(L"\r\n");
  if (pos != std::wstring::npos) text.resize(pos);
  const std::size_t begin = text.find_first_not_of(L" \t\r\n\u3000");
  if (begin == std::wstring::npos) return std::wstring();
  const std::size_t end = text.find_last_not_of(L" \t\r\n\u3000");
  return text.substr(begin, end - begin + 1);
}

// 渲染前的兜底：把任何空白（含换行 / 制表）折叠成一个空格。
// 取名那一步已经取过第一行，但 --debug-tip=NAME 这类入口可以塞进任意字符串，而卡片高度
// 只有一行 —— 宁可多一道折叠，也不能再让它把卡片撑开。
// 只动 ASCII 空白字节，多字节 UTF-8 序列（高位为 1）原样通过。
std::string collapse_whitespace(std::string text) {
  std::string out;
  out.reserve(text.size());
  bool pending_space = false;
  for (char ch : text) {
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
      pending_space = !out.empty();
      continue;
    }
    if (pending_space) {
      out.push_back(' ');
      pending_space = false;
    }
    out.push_back(ch);
  }
  return out;
}

// ── 「光标是否在任务栏上」──
//
// 判定对象是**任务栏窗口本身**，不是「屏幕底部那一带」：任务栏可以放在上/左/右、
// 可以自动隐藏、可以有多块（第二屏的 Shell_SecondaryTrayWnd）。
// 用「窗口类 + 祖先进程」判定这三件事全都不用管，交给系统。
//
// 类名**必须与「属主是桌面 shell」取与**，不能只按类名判（3.20.8）：
// 白名单里的 Windows.UI.Core.CoreWindow 是 UWP 应用的内容窗口类名，微软应用商店里
// 遍地都是它 —— 只按类名判，光标划过商店里的任意一张卡片 / 按钮都会被当成「停在任务栏
// 上」，UIA 命中那个 Button 后弹出一张毫无意义的占用卡片。任务栏 / 通知区 / 溢出面板
// 全是 explorer.exe 自己的窗口，按属主判一次就能把**任意应用内**的内容挡在外面，而且
// 以后系统再换任务栏的窗口类名也照样安全（类名可以随版本变，属主不会）。
bool name_is_explorer(const std::wstring& file_name) {
  return CompareStringOrdinal(file_name.c_str(), -1, L"explorer.exe", -1, TRUE) == CSTR_EQUAL;
}

// 进程映像全路径；权限不足或进程已退出时返回空串。
// 要 PROCESS_QUERY_LIMITED_INFORMATION：这是非提权进程也拿得到的最高档查询权限。
std::wstring process_image_path(DWORD pid) {
  if (pid == 0) return {};
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) return {};
  wchar_t buffer[MAX_PATH * 2] = {};
  DWORD length = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
  std::wstring path;
  if (QueryFullProcessImageNameW(process, 0, buffer, &length)) path.assign(buffer, length);
  CloseHandle(process);
  return path;
}

std::wstring file_name_of(const std::wstring& path) {
  const std::size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

// 窗口是不是桌面 shell（explorer.exe）的。
//
// 主判据是**属主 pid == 桌面窗口的 pid**：GetShellWindow() 返回的桌面窗口永远属于
// shell，一次比较就够，不碰 OpenProcess（提权 / 同权限都不受影响，开销只有两次
// GetWindowThreadProcessId）。取不到桌面窗口时（启动极早期、shell 重启的空档）才退回
// 按映像名比对 explorer.exe —— 那条路要开进程句柄，因此只在兜底里走。
bool owned_by_shell(HWND hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0) return false;
  const HWND shell = GetShellWindow();
  if (shell != nullptr) {
    DWORD shell_pid = 0;
    GetWindowThreadProcessId(shell, &shell_pid);
    if (shell_pid != 0) return pid == shell_pid;
  }
  return name_is_explorer(file_name_of(process_image_path(pid)));
}

// 是否有 Win32 弹出菜单正在显示（类名 #32768 —— Win10 任务栏按钮的跳转列表、托盘图标
// 菜单、任意程序的右键菜单都是它）。
//
// 为什么需要它：卡片贴在按钮正上方、又是 WS_EX_TOPMOST，跳转列表正好画在同一块区域 ——
// 不收起就会盖住用户要点的那一条（3.20.9 用户报的「右击应用时浮窗挡操作」）。右击那一刻
// 就收起是主力（见 worker 里的右键闩），这一路兜的是「菜单已经开着、光标才移到任务栏上」
// 以及托盘 / 系统菜单之类不是从我们的手势打开的情形。
//
// Win11 的跳转列表是 XAML 弹层、没有 #32768，因此不靠它单打独斗：右键闩挡住「刚右击、
// 菜单还没进 UIA」那段盲区，光标移进菜单后由 UIA 的 Menu/MenuItem 判据接手。
bool menu_window_visible() {
  struct State {
    bool found = false;
  } state;
  EnumWindows(
      [](HWND hwnd, LPARAM param) -> BOOL {
        auto* out = reinterpret_cast<State*>(param);
        if (!IsWindowVisible(hwnd)) return TRUE;
        wchar_t cls[32] = {};
        if (GetClassNameW(hwnd, cls, 32) && wcscmp(cls, L"#32768") == 0) {
          out->found = true;
          return FALSE;  // 找到一个就够了
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&state));
  return state.found;
}

bool cursor_over_taskbar(POINT pt) {
  HWND h = WindowFromPoint(pt);
  if (!h) return false;
  // 从命中窗口一路往上查：按钮是任务栏的子窗口，直接命中得到的往往是子窗口。
  HWND current = h;
  for (int depth = 0; depth < 6 && current; ++depth) {
    wchar_t cls[128] = {};
    if (GetClassNameW(current, cls, 128) &&
        taskbar_tip_math::is_taskbar_surface(cls, owned_by_shell(current))) {
      return true;
    }
    HWND parent = GetParent(current);
    if (!parent) parent = GetAncestor(current, GA_ROOT);
    if (parent == current) break;
    current = parent;
  }
  return false;
}

// 光标的 Win32 窗口链里有没有通知区容器（TrayNotifyWnd / SysPager / …，判据见
// taskbar_tip_math::is_notification_area_host_class）。
//
// 只服务于「命中不到按钮」那一支：Win10 的网络 / 音量 / 电源图标根本不是 UIA 的 Button
// （是通知区工具栏的 item），UIA 只会返回工具栏本身。此时若按「保留上一拍」处理，上一张
// 别的应用卡片就会一直停在通知区不走 —— 用户报的「电源、网络还在弹」正是这条（3.20.10）。
bool cursor_over_notification_area(POINT pt) {
  HWND current = WindowFromPoint(pt);
  for (int depth = 0; depth < 6 && current; ++depth) {
    wchar_t cls[128] = {};
    if (GetClassNameW(current, cls, 128) &&
        taskbar_tip_math::is_notification_area_host_class(cls)) {
      return true;
    }
    HWND parent = GetParent(current);
    if (!parent) parent = GetAncestor(current, GA_ROOT);
    if (parent == current) break;
    current = parent;
  }
  return false;
}

// ── UIA 命中：拿到按钮的名字 / 类名 / AutomationId、是否位于通知区，以及屏幕矩形 ──
//
// 这几个字段只服务于「是不是系统图标」这一问（见 taskbar_tip_math.h）：
//   · Win11 通知区图标在无障碍树里是 "Item N"、系统按钮（开始 / 搜索 / 输入法 / 显示桌面）
//     有固定类名，任务栏应用按钮两者都为空；
//   · 更稳的一条是**容器**：通知区那一族（含「显示隐藏的图标」箭头、网络 / 音量 / 时钟、
//     以及被折叠起来的第三方托盘图标）整棵子树都挂在 TrayNotifyWnd / SysPager 下，
//     而任务栏应用按钮挂在 XAML 岛那个窗口下 —— 实测见下面的 in_tray_area。
struct ButtonHit {
  // 卡片标题用的名字（**第一行**，见 first_line）。
  std::wstring name;
  // 无障碍名字原文（可能多行）：**分类必须用它**（3.20.11）。网络图标的原文是
  // 「DSJ\r\nInternet 访问」—— 只拿第一行去分类就只剩 SSID，认不出「网络」。
  std::wstring tooltip;
  std::wstring class_name;
  std::wstring automation_id;
  bool in_tray_area = false;
  // 命中的东西在**右键菜单 / 跳转列表**里（3.20.9）：Win10 的跳转列表是 Win32 弹出菜单
  // （类名 #32768），Win11 的是 XAML 弹层，条目在 UIA 里是 Menu / MenuItem（有时甚至是
  // Button）。无论哪种，卡片都该收起 —— 它正好压在菜单上。
  bool in_menu = false;
  // 光标下的图标在「显示隐藏的图标」那个展开面板里时，带上面板自身的矩形：
  // 卡片要摆到面板**外面**（左侧），否则会盖住用户正在看的那一格格子。
  bool in_overflow_panel = false;
  RECT panel{};
  RECT rect{};
};

std::wstring element_class(IUIAutomationElement* element) {
  BSTR raw = nullptr;
  if (FAILED(element->get_CurrentClassName(&raw)) || raw == nullptr) return {};
  std::wstring cls(raw, SysStringLen(raw));
  SysFreeString(raw);
  return cls;
}

bool uia_hit_button(IUIAutomation* automation, POINT pt, ButtonHit& out) {
  if (!automation) return false;
  IUIAutomationElement* element = nullptr;
  if (FAILED(automation->ElementFromPoint(pt, &element)) || element == nullptr) return false;

  // 命中点常常落在按钮内部的图标 / 文字上，因此向上找几层里的 Button 控件。
  IUIAutomationTreeWalker* walker = nullptr;
  automation->get_ControlViewWalker(&walker);

  IUIAutomationElement* current = element;
  current->AddRef();
  bool found = false;
  // 6 层：按钮自己可能在 1~3 层（图标 → 按钮），通知区容器还要再往上 1~2 层
  // （Button → ToolbarWindow32 → SysPager → TrayNotifyWnd）。
  for (int depth = 0; depth < 6 && current; ++depth) {
    const std::wstring cls = element_class(current);
    if (cls == L"TrayNotifyWnd" || cls == L"SysPager") out.in_tray_area = true;
    // Win32 弹出菜单的固定类名（Win10 的跳转列表、托盘图标菜单、任意程序的右键菜单）。
    if (cls == L"#32768") out.in_menu = true;
    // 展开的溢出面板：里面的图标**就是被折叠起来的那些托盘图标**，因此同样归到「通知区」，
    // 由托盘开关统一管辖；顺带记下面板矩形，供卡片落位避开它（见 place）。
    if (cls == L"NotifyIconOverflowWindow") {
      out.in_tray_area = true;
      RECT panel{};
      if (SUCCEEDED(current->get_CurrentBoundingRectangle(&panel)) && panel.right > panel.left) {
        out.in_overflow_panel = true;
        out.panel = panel;
      }
    }
    CONTROLTYPEID type = 0;
    current->get_CurrentControlType(&type);
    // 菜单语境：Win11 的跳转列表条目在 UIA 里是 Menu / MenuItem（个别版本是 Button），
    // 而它挂在 XAML 岛那个窗口下、属主也是 explorer —— 只看类名分不出来，因此按控件类型认。
    if (type == UIA_MenuControlTypeId || type == UIA_MenuItemControlTypeId) out.in_menu = true;
    if (!found && type == UIA_ButtonControlTypeId) {
      BSTR raw_name = nullptr;
      if (SUCCEEDED(current->get_CurrentName(&raw_name)) && raw_name != nullptr) {
        // 原文留给分类（网络图标的「Internet 访问」在第二行，砍掉就认不出来，3.20.11）；
        // 第一行留给卡片标题 —— 多行 tooltip 会把卡片撑爆，而且带换行的名字在 match_pid
        // 里必然失配（见 first_line 的注释）。
        out.tooltip.assign(raw_name, SysStringLen(raw_name));
        out.name = first_line(out.tooltip);
        SysFreeString(raw_name);
      }
      BSTR raw_class = nullptr;
      if (SUCCEEDED(current->get_CurrentClassName(&raw_class)) && raw_class != nullptr) {
        out.class_name.assign(raw_class, SysStringLen(raw_class));
        SysFreeString(raw_class);
      }
      BSTR raw_id = nullptr;
      if (SUCCEEDED(current->get_CurrentAutomationId(&raw_id)) && raw_id != nullptr) {
        out.automation_id.assign(raw_id, SysStringLen(raw_id));
        SysFreeString(raw_id);
      }
      RECT bounds{};
      const bool has_rect =
          SUCCEEDED(current->get_CurrentBoundingRectangle(&bounds)) && bounds.right > bounds.left;
      if (!out.name.empty() && has_rect) {
        out.rect = bounds;
        found = true;
      }
      // 这里**不能 break**：通知区那一族容器的类名要看祖先才拿得到，拿到按钮就走会漏掉
      // TrayNotifyWnd —— 而那正是「光标停在托盘图标 / 溢出区箭头上」的主要判据。
    }
    if (found && out.in_tray_area) break;
    if (!walker) break;
    IUIAutomationElement* parent = nullptr;
    if (FAILED(walker->GetParentElement(current, &parent)) || parent == nullptr) break;
    current->Release();
    current = parent;
  }
  if (current) current->Release();
  if (walker) walker->Release();
  element->Release();
  return found;
}

// ── --debug-uia-trace：把检测线程「看到了什么」写成可读日志 ──
//
// 为什么需要它：这条链路里剩下的未知量都在**别人家的无障碍树**上 —— 光标下的元素是不是
// Button、名字 / 类名 / AutomationId 长什么样、宿主窗口类名在不在「光标是否在任务栏上」的
// 白名单里、最终分类成哪一类。这些只有把鼠标真的划过去才看得到，而用户在屏幕那一头，
// 这一头拿不到 —— 于是留一条可观测通道：日志落到 <app_data>\uia_trace.log（与 config.toml
// 同目录），同时打到 stderr（在控制台里跑时能直接看）。
//
// 只在 --debug-uia-trace 下被调用，绝不影响检测本身；文件打不开就降级成只打 stderr。
void trace_write(const std::string& line) {
  std::lock_guard<std::mutex> lock(g_trace_mutex);
  std::fprintf(stderr, "[uia] %s\n", line.c_str());
  if (g_trace_file == nullptr && !g_trace_open_failed) {
    // "wb" 而不是 "ab"：每次运行（每次打开）都从空文件开始，日志不会被上一次的运行淹没。
    const std::string path = to_utf8(config_store::app_data_dir()) + "\\uia_trace.log";
    g_trace_file = std::fopen(path.c_str(), "wb");
    if (g_trace_file == nullptr) g_trace_open_failed = true;
  }
  if (g_trace_file != nullptr) {
    std::fprintf(g_trace_file, "%s\n", line.c_str());
    std::fflush(g_trace_file);  // 用户随时可能在任务管理器里结束进程，不能靠缓冲区
  }
}

std::string trace_stamp() {
  SYSTEMTIME st{};
  GetLocalTime(&st);
  char buffer[32] = {0};
  std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d.%03d", st.wHour, st.wMinute, st.wSecond,
                st.wMilliseconds);
  return std::string(buffer);
}

// UIA 控件类型编号 → 常见类型的短名（日志里看到 50033 这种数字没法读）。
const char* control_type_name(int type) {
  switch (type) {
    case UIA_ButtonControlTypeId: return "Button";
    case UIA_PaneControlTypeId: return "Pane";
    case UIA_WindowControlTypeId: return "Window";
    case UIA_ImageControlTypeId: return "Image";
    case UIA_TextControlTypeId: return "Text";
    case UIA_ListItemControlTypeId: return "ListItem";
    case UIA_ListControlTypeId: return "List";
    case UIA_ToolBarControlTypeId: return "ToolBar";
    case UIA_GroupControlTypeId: return "Group";
    case UIA_CustomControlTypeId: return "Custom";
    case UIA_MenuItemControlTypeId: return "MenuItem";
    case UIA_ToolTipControlTypeId: return "ToolTip";
    default: return "?";
  }
}

std::string trace_element(IUIAutomationElement* element) {
  if (element == nullptr) return "element=null";
  CONTROLTYPEID type = 0;
  element->get_CurrentControlType(&type);
  BSTR raw_name = nullptr;
  std::wstring name;
  if (SUCCEEDED(element->get_CurrentName(&raw_name)) && raw_name != nullptr) {
    name.assign(raw_name, SysStringLen(raw_name));
    SysFreeString(raw_name);
  }
  BSTR raw_id = nullptr;
  std::wstring id;
  if (SUCCEEDED(element->get_CurrentAutomationId(&raw_id)) && raw_id != nullptr) {
    id.assign(raw_id, SysStringLen(raw_id));
    SysFreeString(raw_id);
  }
  return std::string("ct=") + control_type_name(type) + "(" + std::to_string(type) + ") cls='" +
         to_utf8(element_class(element)) + "' name='" + to_utf8(name) + "' id='" + to_utf8(id) + "'";
}

// 光标下那个元素 + 它的祖先类名链。命中不到 Button 时（`hit=0`）或者光标压根不在白名单窗口上
// 时（`over=0`）用它：这两种情况正是「那个图标到底长什么样、宿主窗口是谁」的答案所在。
std::string trace_point(IUIAutomation* automation, POINT pt) {
  if (automation == nullptr) return "uia=null";
  IUIAutomationElement* element = nullptr;
  if (FAILED(automation->ElementFromPoint(pt, &element)) || element == nullptr) {
    return "element=null";
  }
  std::string line = trace_element(element);
  IUIAutomationTreeWalker* walker = nullptr;
  automation->get_ControlViewWalker(&walker);
  IUIAutomationElement* current = element;
  current->AddRef();
  std::string chain;
  for (int depth = 0; depth < 5 && current; ++depth) {
    const std::wstring cls = element_class(current);
    if (!cls.empty()) {
      chain += (chain.empty() ? "" : " > ");
      chain += to_utf8(cls);
    }
    if (walker == nullptr) break;
    IUIAutomationElement* parent = nullptr;
    if (FAILED(walker->GetParentElement(current, &parent)) || parent == nullptr) break;
    current->Release();
    current = parent;
  }
  if (current) current->Release();
  if (walker) walker->Release();
  element->Release();
  if (!chain.empty()) line += " chain='" + chain + "'";
  return line;
}

// 光标下的 **Win32** 窗口链（类名 + 属主 + 属主是不是 shell）。
//
// 与 trace_point 的 UIA 链互补：UIA 说的是「无障碍树里那个元素是谁」，这条说的是
// 「Win32 这一层的宿主窗口是谁、归哪个进程」。over=0 时最该看的就是它 ——
// 「类名命中白名单但属主不是 explorer」正是「应用内容被当成任务栏」的那一类
// （3.20.8 的 Microsoft Store：CoreWindow 属于商店进程，不属于 shell）。
std::string trace_win32_chain(POINT pt) {
  HWND hwnd = WindowFromPoint(pt);
  if (hwnd == nullptr) return "win32=none";
  std::string chain;
  HWND current = hwnd;
  for (int depth = 0; depth < 6 && current; ++depth) {
    wchar_t cls[128] = {};
    if (!GetClassNameW(current, cls, 128)) cls[0] = L'\0';
    DWORD pid = 0;
    GetWindowThreadProcessId(current, &pid);
    const std::string class_utf8 = to_utf8(cls);
    chain += (chain.empty() ? "" : " > ");
    chain += "'" + class_utf8 + "'(pid=" + std::to_string(pid) +
             " shell=" + (owned_by_shell(current) ? "1" : "0") + ")";
    HWND parent = GetParent(current);
    if (!parent) parent = GetAncestor(current, GA_ROOT);
    if (parent == current) break;
    current = parent;
  }
  return "win32=" + chain;
}

const char* kind_name(taskbar_tip_math::TargetKind kind) {
  switch (kind) {
    case taskbar_tip_math::TargetKind::App: return "App";
    case taskbar_tip_math::TargetKind::TrayIcon: return "TrayIcon";
    case taskbar_tip_math::TargetKind::SystemIcon: return "SystemIcon";
  }
  return "?";
}

std::string trace_rect(const RECT& rect) {
  return "(" + std::to_string(rect.left) + "," + std::to_string(rect.top) + "," +
         std::to_string(rect.right) + "," + std::to_string(rect.bottom) + ")";
}

// ── 按钮名 → 进程 ──
//
// 三条路，按可靠性排序：
//   ① 顶层窗口标题（任务栏按钮名基本就是窗口标题，或它的截断形式）——最准；
//   ② 进程名（exe 主干名）包含匹配——兜住「标题被系统改写」的情况（如浏览器把标题
//      改成当前标签页）；多个候选时取 CPU 最高的那个；
//   ③ （3.20.6）**名字归一化**后再比一遍：托盘图标的名字是应用自己起的展示名，
//      与 exe 名/窗口标题常有空格、连字符、括号上的出入（「Twinkle Tray (80%)」对
//      Twinkle Tray.exe、「Clash Verge」对 clash-verge.exe），去掉空格与标点就合上了。
//      窗口标题这一路还额外看一眼**不可见的顶层窗口** —— 托盘化之后主窗口是 SW_HIDE 的，
//      但它照样带着标题（微信 / 豆包这类中文名就靠它）。
// 全部匹配不上就返回 0：宁可提示「未采集到该程序的占用」，也不要拿别人的数字充数。
std::string normalize_for_match(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (char ch : lower_ascii(text)) {
    if (ch >= 'a' && ch <= 'z') out.push_back(ch);
    if (ch >= '0' && ch <= '9') out.push_back(ch);
  }
  return out;
}

uint32_t match_pid(const std::string& tip_name_utf8) {
  const std::string needle = lower_ascii(tip_name_utf8);
  if (needle.empty()) return 0;
  const std::string needle_norm = normalize_for_match(tip_name_utf8);

  // ① 窗口标题
  struct Candidate {
    std::wstring title;
    uint32_t pid;
    bool visible;
  };
  std::vector<Candidate> windows;
  EnumWindows(
      [](HWND hwnd, LPARAM param) -> BOOL {
        auto* out = reinterpret_cast<std::vector<Candidate>*>(param);
        const int length = GetWindowTextLengthW(hwnd);
        if (length <= 0) return TRUE;
        std::wstring title(static_cast<size_t>(length), L'\0');
        const int copied = GetWindowTextW(hwnd, title.data(), length + 1);
        if (copied <= 0) return TRUE;
        title.resize(static_cast<size_t>(copied));
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != 0) {
          out->push_back(Candidate{title, static_cast<uint32_t>(pid), IsWindowVisible(hwnd) != 0});
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&windows));

  // 可见窗口优先：托盘图标（不可见主窗口）只在可见的都匹配不上时才用，
  // 免得一个应用的隐藏辅助窗口抢走本该属于别的窗口的结果。
  for (int pass = 0; pass < 2; ++pass) {
    const bool want_visible = pass == 0;
    for (const auto& item : windows) {
      if (item.visible != want_visible) continue;
      if (lower_ascii(to_utf8(item.title)) == needle) return item.pid;
    }
    for (const auto& item : windows) {
      if (item.visible != want_visible) continue;
      const std::string title = normalize_for_match(to_utf8(item.title));
      if (!needle_norm.empty() && !title.empty() &&
          (title == needle_norm || title.rfind(needle_norm, 0) == 0 ||
           needle_norm.rfind(title, 0) == 0)) {
        return item.pid;
      }
    }
  }
  // ② 进程名主干
  const metrics_host::Snapshot snap = metrics_host::snapshot();
  uint32_t best_pid = 0;
  double best_cpu = -1.0;
  for (const auto& process : snap.all_processes) {
    std::string base = lower_ascii(process.name);
    const std::string suffix = ".exe";
    if (base.size() > suffix.size() &&
        base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0) {
      base.resize(base.size() - suffix.size());
    }
    if (base.empty()) continue;
    // 原样包含，或归一化后包含（「Twinkle Tray (80%)」对 twinkle tray.exe、
    // 「Clash Verge」对 clash-verge.exe 都靠这一条合上）。
    const bool plain_hit = needle.find(base) != std::string::npos;
    const std::string base_norm = normalize_for_match(base);
    const bool norm_hit = !needle_norm.empty() && !base_norm.empty() &&
                          (needle_norm.find(base_norm) != std::string::npos ||
                           base_norm.find(needle_norm) != std::string::npos);
    if (!plain_hit && !norm_hit) continue;
    if (process.cpu_pct > best_cpu) {
      best_cpu = process.cpu_pct;
      best_pid = process.pid;
    }
  }
  return best_pid;
}

// ── 检测线程 ──
void worker_main() {
  // UIA 需要 COM；本线程独立初始化（主线程用的是 STA，UIA 在 MTA 下更省心）。
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  IUIAutomation* automation = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&automation)))) {
    // 命中要拿到「按钮」而不是它上面的文字层，因此全用当前值（不缓存）。
  }

  POINT last_hit_pt{-1, -1};
  int64_t last_hit_ms = 0;
  // 追踪日志自己的节流（与检测那份分开）：日志要能看到「光标不在任务栏上」这种情形，
  // 而检测路径在那时会把 last_hit_pt 清掉，共用一份会把日志节流搅乱。
  POINT last_trace_pt{-1, -1};
  int64_t last_trace_ms = 0;
  // 右键闩（3.20.9）：右击任务栏按钮后卡片立刻收起，并在光标离开右击点之前不再弹。
  // 只在检测线程读写，不需要锁。
  bool right_latch = false;
  POINT right_latch_pt{-1, -1};
  while (!g_stop.load(std::memory_order_relaxed)) {
    POINT pt{};
    GetCursorPos(&pt);
    const bool over = cursor_over_taskbar(pt);
    const bool trace = g_trace.load(std::memory_order_relaxed);

    if (!over) {
      right_latch = false;  // 光标离开任务栏表面：闩自动解除
      std::lock_guard<std::mutex> lock(g_hit_mutex);
      g_hit.valid = false;
      g_hit.name.clear();
      last_hit_pt = POINT{-1, -1};
      if (trace) {
        // over=0 也要留痕：光标明明停在某个东西上却没进来，往往是「宿主窗口类名不在
        // cursor_over_taskbar 的白名单里」，或者「类名命中了但属主不是 shell」—— 后者
        // 正是 3.20.8 修掉的那类误判（UWP 应用的 CoreWindow），两种情形都靠这条分得清。
        const int64_t now = power::now_epoch_ms();
        const int moved = std::abs(pt.x - last_trace_pt.x) + std::abs(pt.y - last_trace_pt.y);
        if (moved >= kMoveThresholdPx && now - last_trace_ms >= kUiaThrottleMs) {
          last_trace_ms = now;
          last_trace_pt = pt;
          trace_write(trace_stamp() + " pt=(" + std::to_string(pt.x) + "," +
                      std::to_string(pt.y) + ") over=0（光标不在任务栏表面：类名不在白名单，"
                      "或窗口不属于 explorer.exe） " + trace_win32_chain(pt) + " " +
                      trace_point(automation, pt));
        }
      }
    } else {
      // ── 右键 / 菜单：先收起卡片，再谈要不要弹 ──
      //
      // 右击任务栏按钮弹出的是跳转列表，它和卡片占同一块区域；卡片是 WS_EX_TOPMOST，
      // 不收拾就盖住用户要点的那一条（3.20.9）。这里用 GetAsyncKeyState 轮询而不是装
      // 低级鼠标钩子：这条链路本来就有 120ms 心跳，为一次「收起」去装全局钩子不值当
      // （与全局热键「不用就不装钩子」的约定一致）。
      //
      // 低字节那一位是「上一拍之后按下过」：120ms 一拍，快一点的右击（按下到松开 < 120ms）
      // 光看按下态会漏。它不权威（别的进程也在读，可能被抢），因此只当补充触发：漏了还有
      // 下一拍的 #32768 判据兜着（Win10），Win11 的 XAML 跳转列表则靠下面 skip_menu 那条。
      const SHORT rbutton = GetAsyncKeyState(VK_RBUTTON);
      const bool right_down = (rbutton & 0x8000) != 0;
      const bool right_clicked = (rbutton & 0x0001) != 0;
      if ((right_down || right_clicked) && !right_latch) {
        right_latch = true;
        right_latch_pt = pt;
      }
      if (right_latch) {
        const int away = std::abs(pt.x - right_latch_pt.x) + std::abs(pt.y - right_latch_pt.y);
        if (taskbar_tip_math::right_click_latch_released(right_down, away, kLatchReleasePx)) {
          right_latch = false;
        }
      }
      const bool menu_open = menu_window_visible();
      if (right_latch || menu_open) {
        // 收起并把命中作废：tick() 下一拍就会隐藏窗口。last_hit_pt 也清掉，这样菜单关掉
        // 之后立刻重新命中，不用等光标再挪 3px。
        //
        // 刻意的「黏」：菜单关掉后光标原地不动不会再弹，要挪开 24px 才恢复。宁可少弹一次，
        // 也不能让卡片在菜单上闪出来 —— 那一下正好是用户要点的位置。
        {
          std::lock_guard<std::mutex> lock(g_hit_mutex);
          g_hit.valid = false;
          g_hit.name.clear();
        }
        last_hit_pt = POINT{-1, -1};
        if (trace) {
          const int64_t now_ms = power::now_epoch_ms();
          const int moved_trace =
              std::abs(pt.x - last_trace_pt.x) + std::abs(pt.y - last_trace_pt.y);
          if (moved_trace >= kMoveThresholdPx && now_ms - last_trace_ms >= kUiaThrottleMs) {
            last_trace_ms = now_ms;
            last_trace_pt = pt;
            const std::string reason =
                right_latch ? (menu_open ? "右键闩 + 菜单展开" : "右键闩") : "菜单展开";
            trace_write(trace_stamp() + " pt=(" + std::to_string(pt.x) + "," +
                        std::to_string(pt.y) + ") over=1 收起（" + reason + "） " +
                        trace_win32_chain(pt));
          }
        }
      } else {
        const int64_t now = power::now_epoch_ms();
        const int moved = std::abs(pt.x - last_hit_pt.x) + std::abs(pt.y - last_hit_pt.y);
        // 节流：光标没怎么动就不必再问 UIA（同一按钮上反复命中纯属浪费）
        if (moved >= kMoveThresholdPx && now - last_hit_ms >= kUiaThrottleMs) {
          last_hit_ms = now;
          last_hit_pt = pt;
          last_trace_ms = now;
          last_trace_pt = pt;
          ButtonHit hit;
          const bool tray_icons = g_tray_enabled.load(std::memory_order_relaxed);
          const bool got = uia_hit_button(automation, pt, hit);
          auto kind = taskbar_tip_math::TargetKind::App;
          if (got) {
            // 分类用**无障碍名字原文**（可多行），不能用卡片标题那一行：网络图标的
            // 「Internet 访问」在第二行（3.20.11）。
            kind = taskbar_tip_math::classify(hit.tooltip.empty() ? hit.name : hit.tooltip,
                                              hit.class_name, hit.automation_id,
                                              hit.in_tray_area);
          }
          const bool skip_menu = got && hit.in_menu;
          const bool skip_system = got && kind == taskbar_tip_math::TargetKind::SystemIcon;
          const bool skip_tray =
              got && kind == taskbar_tip_math::TargetKind::TrayIcon && !tray_icons;
          // 命中不到按钮、但光标停在通知区那一带（3.20.10）：系统图标区没有可描述的用户
          // 进程，卡片必须收起，不能沿用上一拍。见 cursor_over_notification_area。
          const bool drop_stale = !got && cursor_over_notification_area(pt);
          if (trace) {
            std::string line = trace_stamp() + " pt=(" + std::to_string(pt.x) + "," +
                               std::to_string(pt.y) + ") ";
            if (!got) {
              // 命中不到 Button：把光标下那个元素原样写出来（类型 / 类名 / 名字 / id / 祖先链），
              // 「面板里的图标不是 Button」这类结论就是从这里读出来的。
              line += "hit=0（向上 6 层都找不到 Button） " + trace_point(automation, pt);
              if (drop_stale) line += " -> 收起（通知区：这一带没有按钮可指）";
            } else {
              line += "hit=1 name='" + to_utf8(hit.name) + "' cls='" + to_utf8(hit.class_name) +
                      "' id='" + to_utf8(hit.automation_id) + "' tray=" +
                      (hit.in_tray_area ? "1" : "0") + " menu=" + (hit.in_menu ? "1" : "0") +
                      " rect=" + trace_rect(hit.rect) + " kind=" + kind_name(kind);
              // 多行 tooltip 与标题不同时把原文也写出来：分类看的是原文，判断「为什么这张
              // 卡片没被认成系统图标」必须看得到第二行（3.20.11 的 DSJ / Internet 访问）。
              if (hit.tooltip != hit.name) {
                line += " tt='" + to_utf8(hit.tooltip) + "'";
              }
              if (skip_menu) {
                line += " -> 跳过（右键菜单 / 跳转列表）";
              } else if (skip_system) {
                line += " -> 跳过（系统图标）";
              } else if (skip_tray) {
                line += " -> 跳过（托盘图标开关未开）";
              } else {
                line += " -> 弹提示";
              }
            }
            trace_write(line);
          }
          if (!got) {
            // 没命中到按钮（光标在任务栏空白处、UIA 偶发失败）：保留上一拍的结果 ——
            // UIA 失败是偶发的，据此收掉提示会让卡片在应用按钮上闪。
            //
            // 例外是**通知区那一带**（3.20.10）：Win10 的网络 / 音量 / 电源不是 Button，
            // 那里永远命中不到东西，沿用上一拍就等于卡片赖在通知区不走。此时把命中作废；
            // 不动 last_hit_pt，节流照旧，免得光标停在原地时每拍都问一次 UIA。
            if (drop_stale) {
              std::lock_guard<std::mutex> lock(g_hit_mutex);
              g_hit.valid = false;
              g_hit.name.clear();
            }
          } else if (skip_menu) {
            // 光标已经进到按住右键弹出的那个菜单里了（Win11 的跳转列表条目在 UIA 里就是
            // Button）：卡片必须收起，否则它（TOPMOST）会盖住菜单。
            right_latch = true;         // 顺手把闩拉上：菜单关掉前别再弹
            right_latch_pt = pt;
            std::lock_guard<std::mutex> lock(g_hit_mutex);
            g_hit.valid = false;
            g_hit.name.clear();
          } else if (skip_system || skip_tray) {
            // 不该弹的两类，一起收掉上一拍的提示：
            //   · 系统图标（显示隐藏的图标 / 开始 / 搜索 / 网络 / 音量 / 时钟…）：没有对应的
            //     用户进程，弹出来只会是一张「未采集到该程序的占用」的空卡片，还挡住任务栏预览；
            //   · 通知区第三方托盘图标 —— 开关（trayIconTipEnabled）没开时同理（3.20.6）。
            std::lock_guard<std::mutex> lock(g_hit_mutex);
            g_hit.valid = false;
            g_hit.name.clear();
          } else {
            std::lock_guard<std::mutex> lock(g_hit_mutex);
            g_hit.valid = true;
            g_hit.name = hit.name;
            g_hit.button = hit.rect;
            g_hit.has_panel = hit.in_overflow_panel;
            g_hit.panel = hit.panel;
            g_hit.at = pt;
            g_hit.at_ms = now;
          }
        }
      }
    }

    if (g_wake) {
      WaitForSingleObject(g_wake, kPollMs);
    } else {
      Sleep(kPollMs);
    }
  }

  if (automation) automation->Release();
  if (SUCCEEDED(com)) CoUninitialize();
}

// ── 提示窗 ──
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

std::string build_detail_line(uint32_t pid) {
  metrics_math::ProcessUsage usage;
  if (!metrics_host::find_process(pid, usage)) {
    // 匹配不上就如实说，不拿别人的数字充数，也不显示一排 0
    return "未采集到该程序的占用（可能不在采样范围内）";
  }
  return "CPU " + metrics_math::format_percent(usage.cpu_pct) + "    内存 " +
         metrics_math::format_memory(usage.mem_mb) + "    显卡 " +
         metrics_math::format_percent(usage.gpu_pct);
}

void render_to_dc(HWND hwnd, HDC hdc, int W, int H) {
  if (W <= 0 || H <= 0 || hdc == nullptr) return;
  dpi::refresh(hwnd);

  const bool need_rebuild = !g.mem_dc || W > g.mem_w || H > g.mem_h;
  if (need_rebuild) {
    release_backbuffer();
    g.mem_dc = CreateCompatibleDC(hdc);
    if (g.mem_dc) g.mem_bmp = CreateCompatibleBitmap(hdc, W, H);
    if (!g.mem_dc || !g.mem_bmp) {
      release_backbuffer();
      return;
    }
    g.mem_bmp_old = static_cast<HBITMAP>(SelectObject(g.mem_dc, g.mem_bmp));
    g.mem_w = W;
    g.mem_h = H;
  }

  {
    const Palette& p = current_palette();
    const float s = dpi::scale();
    Gdiplus::Graphics gfx(g.mem_dc);
    gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    if (s >= 1.5f) {
      gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    } else {
      gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    }
    gfx.Clear(Gdiplus::Color(0, 0, 0, 0));
    gfx.ScaleTransform(s, s);

    const float lw = static_cast<float>(W) / s;
    const float lh = static_cast<float>(H) / s;
    draw_card(&gfx, RectF(0.5f, 0.5f, lw - 1.0f, lh - 1.0f), kRadius);

    // 左侧一条 accent 竖条：与主界面的卡片区分开，一眼看出这是「占用提示」而不是别的浮层。
    // 高度与标题行齐平（两行同字号后，竖条跟着标题走，读起来是「一块标题」）。
    fill_rounded_safe(&gfx, RectF(kPad, kPad, kAccentW, kTitleH), p.accent, 1.5f);

    const float text_x = kPad + kAccentW + kAccentGap;
    const float text_w = lw - text_x - kPad;
    // 标题与参数行**同字号**，靠粗体（font 7）区分层级。3.20.4 之前标题是 20 号等宽粗体，
    // 比参数行几乎大一倍，把卡片撑到 76px 高 —— 而任务栏预览浮层就在同一片区域，于是
    // 悬停任务栏时卡片正好盖住预览（用户报的就是这个）。同字号 + 紧凑内边距后卡片降到 50px，
    // 又贴着任务栏放，占用的是预览最不碍事的那一条。
    //
    // 截断与绘制必须同字号（都用 7）：量与画不同源时，截断判定「放得下」而实际画出去会越界。
    draw_text(&gfx, ellipsize(collapse_whitespace(to_utf8(g.name)), 7, text_w), text_x, kPad, 7,
              p.text_primary, true, kTitleH);

    const std::string line = build_detail_line(g.pid);
    draw_text(&gfx, ellipsize(line, 5, text_w), text_x, kPad + kTitleH + kLineGap, 5,
              g.pid == 0 ? p.text_tertiary : p.text_secondary, true, kDetailH);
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

void ensure_window() {
  if (g.hwnd) return;
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
    switch (msg) {
      case WM_ERASEBKGND:
        return 1;
      case WM_PRINTCLIENT: {
        // 与悬浮条同一处理：分层窗口 BitBlt 抓不到，要能被 PrintWindow 采集才可验收。
        RECT rc;
        GetClientRect(hwnd, &rc);
        render_to_dc(hwnd, reinterpret_cast<HDC>(wParam), rc.right - rc.left, rc.bottom - rc.top);
        return 0;
      }
      case WM_PAINT:
        paint(hwnd);
        return 0;
      case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // 绝不抢焦点：它只是个提示
      case WM_NCDESTROY:
        g.hwnd = nullptr;
        return 0;
      default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
  };
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = kClass;
  wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

  // WS_EX_TRANSPARENT 点击穿透：它盖在任务栏按钮上方，绝不能吃掉用户点任务栏的那一下。
  g.hwnd = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
      kClass, L"hibernate-ctl 占用提示", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance,
      nullptr);
}

void hide() {
  g.same_name = false;
  if (!g.visible) return;
  g.visible = false;
  if (g.hwnd) ShowWindow(g.hwnd, SW_HIDE);
}

// 把提示框摆到按钮正上方并夹进工作区（按钮贴屏幕顶边时改为压到按钮下方：
// 任务栏可以在上/左/右，不能假定「按钮上方总有空间」）。
//
// panel 非空 = 光标下那个图标在「显示隐藏的图标」的展开面板里：那种情况下「上方」是面板的
// 其它格子，卡片摆过去正好盖住用户正在看的东西。改为摆到**面板左侧**、与面板顶边齐平
// （面板挨着屏幕右下角，左侧一定放得下；真放不下时下面的夹取会把它收回工作区内）。
void place(const RECT& button, int win_w, int win_h, const RECT* panel) {
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  int x = 0;
  int y = 0;
  if (panel != nullptr) {
    x = panel->left - win_w - dpi::to_physical(kGapAbove);
    y = panel->top;
  } else {
    x = button.left + ((button.right - button.left) - win_w) / 2;
    y = button.top - win_h - dpi::to_physical(kGapAbove);
    if (y < work.top) {
      y = button.bottom + dpi::to_physical(kGapAbove);
    }
  }
  const int min_x = work.left + dpi::to_physical(4.0f);
  const int max_x = work.right - win_w - dpi::to_physical(4.0f);
  if (x < min_x) x = min_x;
  if (x > max_x) x = max_x;
  // 纵向只在「贴着面板摆」这一路夹：那条路径的 y 直接取面板顶边，而面板可能高过工作区顶边。
  // 按钮那一路保持原样（3.20.4 逐像素验收过：底边与任务栏严丝合缝），不在这里顺手改它。
  if (panel != nullptr) {
    const int min_y = work.top + dpi::to_physical(4.0f);
    const int max_y = work.bottom - win_h - dpi::to_physical(4.0f);
    if (y < min_y) y = min_y;
    if (y > max_y) y = max_y;
  }
  SetWindowPos(g.hwnd, HWND_TOPMOST, x, y, win_w, win_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void show_for(const std::wstring& name, const RECT& button, uint32_t pid, const RECT* panel) {
  ensure_window();
  if (!g.hwnd) return;
  const bool changed = g.name != name || g.pid != pid;
  g.name = name;
  g.pid = pid;
  dpi::refresh(g.hwnd);
  const int win_w = dpi::to_physical(kTipW);
  const int win_h = dpi::to_physical(kTipH);
  if (!g.visible) {
    SetLayeredWindowAttributes(g.hwnd, 0, 255, LWA_ALPHA);
    g.visible = true;
  }
  place(button, win_w, win_h, panel);
  apply_region(g.hwnd, win_w, win_h);
  // 每次都重画：数值每秒在变，而「同一个应用名字没变」并不代表数字没变。
  // 这一个矩形只有 kTipW × kTipH（306×50），代价可以忽略。
  (void)changed;
  InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 干跑（--debug-tip）用的假按钮矩形：屏幕底部居中、贴住任务栏顶边的一条，模拟真实任务栏
// 按钮所在的位置（Win11 的按钮从任务栏顶边往下约 2px 起、高约 40px）。
//
// 为什么非要「贴住」：假矩形一旦悬在工作区底边上方（3.20.4 之前是上方 40px），截图里卡片
// 就永远离任务栏一大截，「卡片贴不贴任务栏 / 会不会挡住任务栏预览」这个观感问题在干跑里
// 根本看不出来 —— 而被它挡住的正是用户报的那条缺陷。真按钮位置随任务栏设置而变，所以这里
// 只按最常见的「底部任务栏」建模；任务栏在顶部时 place() 会自己翻到下方。
RECT fake_button_rect() {
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  RECT fake{};
  fake.left = work.left + (work.right - work.left) / 2 - 80;
  fake.right = fake.left + 160;
  fake.top = work.bottom + 2;
  fake.bottom = fake.top + 40;
  return fake;
}

}  // namespace

void set_enabled(bool enabled) {
  if (g_forced_name.empty() == false) return;  // 干跑期间由调试开关独占（同悬浮条的约定）
  // 追踪期间不许被配置关掉：--debug-uia-trace 的前提就是检测线程在跑，而 UI 线程每拍都会
  // 按配置调一次 set_enabled(false)——不挡住它，用户刚把鼠标挪过去线程就已经停了。
  if (!enabled && g_trace.load(std::memory_order_relaxed)) return;
  if (enabled == g_running.load(std::memory_order_relaxed)) return;
  if (!enabled) {
    g_stop.store(true, std::memory_order_relaxed);
    if (g_wake) SetEvent(g_wake);
    if (g_thread.joinable()) g_thread.join();
    g_running.store(false, std::memory_order_relaxed);
    g_stop.store(false, std::memory_order_relaxed);
    hide();
    if (g.hwnd) {
      DestroyWindow(g.hwnd);
      g.hwnd = nullptr;
    }
    release_backbuffer();
    g.region_w = 0;
    g.region_h = 0;
    {
      std::lock_guard<std::mutex> lock(g_hit_mutex);
      g_hit.valid = false;
    }
    return;
  }
  if (!g_wake) g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_stop.store(false, std::memory_order_relaxed);
  g_running.store(true, std::memory_order_relaxed);
  g_thread = std::thread(worker_main);
}

bool enabled() { return g_running.load(std::memory_order_relaxed); }

// 通知区第三方托盘图标是否也弹占用。只写原子量：检测线程每个 UIA 命中都会读它，
// 因此切换立即生效，不需要重建线程或窗口。
void set_tray_icons_enabled(bool enabled) {
  g_tray_enabled.store(enabled, std::memory_order_relaxed);
}

bool tray_icons_enabled() { return g_tray_enabled.load(std::memory_order_relaxed); }

void set_debug_trace(bool enabled) {
  g_trace.store(enabled, std::memory_order_relaxed);
  if (!enabled) return;
  // 打开追踪就顺手把检测线程拉起来：它是「配置里开关关着」时唯一还能拿到数据的路，
  // 而 set_enabled 里已经挡掉了追踪期间被配置关掉的情形（见那里的注释）。
  set_enabled(true);
  trace_write(trace_stamp() + " --debug-uia-trace 已开启：日志写到 " +
              to_utf8(config_store::app_data_dir()) + "\\uia_trace.log");
}

void set_debug_forced(const std::string& app_name) {
  {
    std::lock_guard<std::mutex> lock(g_forced_mutex);
    g_forced_name = to_wide(app_name);
  }
  if (app_name.empty()) return;
  {
    std::lock_guard<std::mutex> lock(g_hit_mutex);
    g_hit.valid = true;
    g_hit.name = to_wide(app_name);
    g_hit.button = fake_button_rect();
    g_hit.at_ms = power::now_epoch_ms();
  }
}

void tick() {
  std::wstring forced;
  {
    std::lock_guard<std::mutex> lock(g_forced_mutex);
    forced = g_forced_name;
  }

  Hit hit;
  {
    std::lock_guard<std::mutex> lock(g_hit_mutex);
    hit = g_hit;
  }

  if (!forced.empty()) {
    // 干跑用假按钮矩形，没有面板可言 → panel 传 nullptr（走原来的「正上方」落位）。
    show_for(forced, fake_button_rect(), match_pid(to_utf8(forced)), nullptr);
    return;
  }

  if (!hit.valid || hit.name.empty()) {
    hide();
    return;
  }
  const std::string name_utf8 = to_utf8(hit.name);
  const uint32_t pid = match_pid(name_utf8);
  // 只在**目标变了**的时候记一行：UI 线程每拍都会调到这儿，按拍记会把日志刷满。
  const bool changed = g.name != hit.name || g.pid != pid;
  if (changed && g_trace.load(std::memory_order_relaxed)) {
    // UI 线程这一侧只补一件事：名字**能不能映射到进程**、映射到了谁。检测线程不能问它
    // （metrics_host::snapshot 明确要求只在 UI 线程调），而这条正是「卡片上会不会写
    // 未采集到该程序的占用」的分水岭 —— 查面板 / 托盘图标那类目标时最需要它。
    metrics_math::ProcessUsage usage;
    const bool found = pid != 0 && metrics_host::find_process(pid, usage);
    trace_write(trace_stamp() + " 弹卡片 name='" + name_utf8 + "' pid=" +
                (pid == 0 ? std::string("-") : std::to_string(pid)) +
                (found ? (" 进程='" + usage.name + "' cpu=" + metrics_math::format_percent(usage.cpu_pct) +
                          " mem=" + metrics_math::format_memory(usage.mem_mb))
                       : std::string(" 未映射到进程（卡片会写「未采集到该程序的占用」）")));
  }
  show_for(hit.name, hit.button, pid, hit.has_panel ? &hit.panel : nullptr);
}

void teardown() {
  // 先落追踪标志再停线程：set_enabled 里那道「追踪期间不许被关掉」的闸是给 UI 线程每拍的
  // 配置同步准备的，退出路径必须真停得下来（检测线程不能活过字体缓存与 GDI+ 反初始化）。
  g_trace.store(false, std::memory_order_relaxed);
  set_enabled(false);
  {
    std::lock_guard<std::mutex> lock(g_forced_mutex);
    g_forced_name.clear();
  }
  if (g_wake) {
    CloseHandle(g_wake);
    g_wake = nullptr;
  }
}

}  // namespace taskbar_tip
}  // namespace gui
