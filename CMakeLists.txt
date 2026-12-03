# hibernate-ctl C++ 工程：MSVC /MT 静态链接（首选）+ MinGW 备选。
# 依赖全部 vendored/系统：nlohmann/json 单头 + WinSock2/bcrypt/winhttp/advapi32/powrprof。
cmake_minimum_required(VERSION 3.21)
project(hibernate_ctl CXX)

include(CTest)

option(HIBERNATE_CTL_WINUI_SETTINGS "Enable the experimental external WinUI settings window" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# 云端设备控制端点（可选；留空则构建本地离线版本）。
# 必须用 set(... CACHE STRING ...) 而非 option()：option() 创建的是 BOOL 类型，
# cmake -DHIBERNATE_CTL_SUPABASE_URL=https://... 会被折叠成 ON，端点字符串丢失。
set(HIBERNATE_CTL_SUPABASE_URL "" CACHE STRING
    "Supabase 项目 URL（推荐 https://xxx.supabase.co；也兼容完整 /rest/v1/rpc 基址）；留空构建纯离线版本")
set(HIBERNATE_CTL_SUPABASE_KEY "" CACHE STRING
    "Supabase publishable / anon key（仅可公开的密钥，勿填 service_role）")

# 升级推送：发布记录里 download_url 写成相对路径（"/downloads/hibernate-ctl.exe"）时
# 拼接用的站点 Origin。留空时，更新记录必须提供绝对 HTTPS 地址。
set(HIBERNATE_CTL_SITE_URL "" CACHE STRING
    "可选站点 Origin，用于解析相对 download_url")

# 远控后端（可选插件）：none = 默认纯离线构建（不编译任何云端代码）；
# supabase = 官方 v2 插件（配套 cloud/supabase 迁移与 cloud/web 控制台）。
# 外部 v1 协议后端（如 czblog 旧站适配）由各自仓库实现，契约见 docs/remote-backends.md。
set(HIBERNATE_CTL_REMOTE_BACKEND "none" CACHE STRING
    "远控后端：none（默认，纯离线）或 supabase（官方 v2 插件）")
set_property(CACHE HIBERNATE_CTL_REMOTE_BACKEND PROPERTY STRINGS none supabase)
if(NOT HIBERNATE_CTL_REMOTE_BACKEND STREQUAL "none" AND
   NOT HIBERNATE_CTL_REMOTE_BACKEND STREQUAL "supabase")
  message(FATAL_ERROR "HIBERNATE_CTL_REMOTE_BACKEND 只能是 none 或 supabase：${HIBERNATE_CTL_REMOTE_BACKEND}")
endif()

set(HIBERNATE_CTL_SOURCES
  src/main.cpp
  # 定时亮度计划（3.22.0）：纯逻辑存储（JSON / 下一次到点 / 触发记账）
  src/bright_schedule_store.cpp
  src/cloud_poll_config.cpp
  src/config_store.cpp
  src/crypto.cpp
  src/device_auth.cpp
  src/fingerprint.cpp
  src/http_client.cpp
  src/plan_store.cpp
  src/power.cpp
  src/program_control.cpp
  src/program_store.cpp
  src/scheduler.cpp
  src/timeutil.cpp
  src/toml_lite.cpp
  src/updater.cpp
  src/volume.cpp
  src/display.cpp
  src/sound_lock.cpp
  # 性能监控采集层（CPU/内存/GPU/温度/风扇；GPU 走运行时动态加载的厂商库）
  src/metrics.cpp
  src/metrics_acpi_temp.cpp
  src/metrics_backend_gpu.cpp
  # 截图（3.23.0）：抓屏（GDI 主链路 + DXGI 可选后端）、元素识别、标注绘制、输出与保存。
  # DXGI 后端依赖系统自带的 dxgi.lib / d3d11.lib（不算第三方依赖），失败一律回退 GDI。
  src/screenshot/capture.cpp
  src/screenshot/capture_dxgi.cpp
  src/screenshot/snap.cpp
  src/screenshot/annot.cpp
  src/screenshot/image_io.cpp
  # Win32 GUI
  src/gui/bright_schedule_host.cpp
  src/gui/commands.cpp
  src/gui/display_host.cpp
  src/gui/edit_fields.cpp
  src/gui/hotkey_host.cpp
  # 临时禁用鼠标 / 键盘（3.21.0）：低级输入钩子线程（与 hotkey_host 同一套结构）
  src/gui/input_lock.cpp
  src/gui/overlays.cpp
  src/gui/page_display.cpp
  src/gui/page_home.cpp
  src/gui/page_nav.cpp
  src/gui/page_plan_center.cpp
  src/gui/page_programs.cpp
  src/gui/page_settings.cpp
  # 截图页与覆盖层（3.23.0）
  src/gui/page_screenshot.cpp
  src/gui/screenshot_host.cpp
  src/gui/screenshot_overlay.cpp
  src/gui/pin_window.cpp
  src/gui/page_wake.cpp
  src/gui/plan_host.cpp
  src/gui/program_host.cpp
  src/gui/program_picker.cpp
  src/gui/program_runner.cpp
  src/gui/power_alert.cpp
  src/gui/osd.cpp
  src/gui/idle_watch.cpp
  # 性能监控（3.20.0）：采样宿主 + 页面 + 高温守卫 + 贴底悬浮条
  src/gui/metrics_host.cpp
  src/gui/page_metrics.cpp
  src/gui/thermal_guard.cpp
  src/gui/overlay_taskbar.cpp
  src/gui/taskbar_tip.cpp
  src/gui/quick_panel.cpp
  src/gui/settings_host.cpp
  src/gui/icons.cpp
  src/gui/theme.cpp
  src/gui/tray.cpp
  src/gui/widgets.cpp
  src/gui/window.cpp
  src/gui/dpi.cpp
  src/gui/app_icon.cpp
  src/gui/process_integrity.cpp
)

# 远控实现按后端开关二选一：官方 v2 插件（cloud_link.cpp）或纯离线的空实现（stub）。
if(HIBERNATE_CTL_REMOTE_BACKEND STREQUAL "supabase")
  list(APPEND HIBERNATE_CTL_SOURCES src/gui/cloud_link.cpp)
else()
  list(APPEND HIBERNATE_CTL_SOURCES src/gui/cloud_link_stubs.cpp)
endif()

# ---- PE 资源版本号：单一真源是 src/version.h ---------------------------------
# app.rc 不再手写版本号（历史 bug：手写的 "3.5.0" 没跟着 version.h 走，发布出去的
# 3.7.0 产物在「属性 → 详细信息」里仍显示 3.5.0）。这里从 version.h 解析
# HIBERNATE_CTL_VERSION，configure_file 生成 <build>/app.rc；版本号对不上格式时
# 直接 configure 失败，不再允许静默漂移。
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/src/version.h" HC_VERSION_LINE
     REGEX "^#define[ \t]+HIBERNATE_CTL_VERSION[ \t]+\"")
if(NOT HC_VERSION_LINE)
  message(FATAL_ERROR "无法从 src/version.h 解析 HIBERNATE_CTL_VERSION（app.rc 的资源版本号取自此宏）")
endif()
string(REGEX REPLACE "^#define[ \t]+HIBERNATE_CTL_VERSION[ \t]+\"([^\"]+)\".*$" "\\1"
       HC_VERSION "${HC_VERSION_LINE}")
if(NOT HC_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "src/version.h 的 HIBERNATE_CTL_VERSION 不是 x.y.z 形式：${HC_VERSION_LINE}")
endif()
string(REPLACE "." ";" HC_VERSION_PARTS "${HC_VERSION}")
list(GET HC_VERSION_PARTS 0 HC_VERSION_MAJOR)
list(GET HC_VERSION_PARTS 1 HC_VERSION_MINOR)
list(GET HC_VERSION_PARTS 2 HC_VERSION_PATCH)
set(HC_VERSION_QUAD "${HC_VERSION_MAJOR},${HC_VERSION_MINOR},${HC_VERSION_PATCH},0")
# 模板里用绝对路径引用资源文件：生成的 app.rc 位于构建目录，
# rc.exe / windres 不必依赖包含目录解析。
# 必须用正斜杠：rc.exe 会把字符串里的反斜杠当转义（"\a" 会被吃掉，
# 于是 src\app.ico 变成 srcpp.ico → RC2135 file not found）。
file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/src/resource.h" HC_RC_RESOURCE_H)
file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/src/app.ico" HC_RC_APP_ICO)
configure_file(src/app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/app.rc" @ONLY)
# version.h 一变就重新 configure，否则构建目录里的 app.rc 会停留在旧版本号上。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/version.h")
message(STATUS "app.rc VERSIONINFO <- hibernate-ctl v${HC_VERSION}（源：src/version.h）")

# ---- 版本历史（设置页「关于」块）：单一真源仍是 src/version.h 顶部的注释 ---------------
# 打包 / 配置期解析成一张表，生成 <build>/version_history.h —— 手抄一份进页面迟早漂移
# （app.rc 的版本号就漂过，见上面的注释）。
# 解析规则（与 version.h 的书写约定配套，改书写格式必须同步改这里）：
#   · `// 3.14.2  说明`（`//` + 一个空格 + 版本号 + 空格 + 说明）开启一条记录；
#   · 紧随其后、缩进的 `//        （补充说明…）` 视为该记录的续行，用空格接在同一行；
#   · 第一条记录**之前**的注释（文件头那段说明）一律忽略；
#   · 遇到非注释行（`#pragma once`）立即结束。
# 生成的记录按**倒序**排（第 0 条 = 最新版本）：设置页默认只显示第 0 条，展开后依次往下，
# 页面因此不需要自己反着遍历。
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/version.h" HC_HISTORY_RAW)
# 这里刻意**不用 file(STRINGS)**：它把「无 BOM 的文件」按本地代码页解释再转内部编码，
# 实测（CMake 4.3.1 + 中文注释的 UTF-8 文件）中文整段丢失、一行被拆成一串空行 ——
# 版本历史直接解析不出来，而且不同 CMake 版本表现还不一样（ENCODING 选项是后加的）。
# file(READ) 原样返回字节，自己按 '\n' 切行，行为与 CMake 版本、与源码编码都无关。
set(HC_HISTORY_VERSIONS "")
set(HC_HISTORY_TEXTS "")
set(HC_HISTORY_CUR -1)
set(HC_HISTORY_REST "${HC_HISTORY_RAW}")
while(HC_HISTORY_REST)
  string(FIND "${HC_HISTORY_REST}" "\n" HC_HISTORY_NL)
  if(HC_HISTORY_NL EQUAL -1)
    set(hc_line "${HC_HISTORY_REST}")
    set(HC_HISTORY_REST "")
  else()
    string(SUBSTRING "${HC_HISTORY_REST}" 0 ${HC_HISTORY_NL} hc_line)
    math(EXPR HC_HISTORY_NEXT "${HC_HISTORY_NL} + 1")
    string(SUBSTRING "${HC_HISTORY_REST}" ${HC_HISTORY_NEXT} -1 HC_HISTORY_REST)
  endif()
  string(REPLACE "\r" "" hc_line "${hc_line}")
  if(hc_line MATCHES "^// ([0-9][^ ]*) +(.+)$")
    string(REGEX REPLACE "^// ([0-9][^ ]*) +(.+)$" "\\1" hc_ver "${hc_line}")
    string(REGEX REPLACE "^// ([0-9][^ ]*) +(.+)$" "\\2" hc_text "${hc_line}")
    # 半角分号是 CMake 的列表分隔符，混进来会把一条记录劈成两半（表现为「说明缺一半」）。
    # 中文说明本来就用全角「；」，这里直接拦下来，不静默替换用户文字。
    if(hc_text MATCHES ";")
      message(FATAL_ERROR "version.h 的版本说明不能含半角分号（改用全角「；」）：${hc_line}")
    endif()
    list(APPEND HC_HISTORY_VERSIONS "${hc_ver}")
    list(APPEND HC_HISTORY_TEXTS "${hc_text}")
    list(LENGTH HC_HISTORY_VERSIONS HC_HISTORY_CUR)
    math(EXPR HC_HISTORY_CUR "${HC_HISTORY_CUR} - 1")
  elseif(NOT hc_line MATCHES "^//")
    break()  # 注释段结束（version.h 里紧接着是 #pragma once）
  elseif(NOT HC_HISTORY_CUR EQUAL -1)
    string(REGEX REPLACE "^//[ \t]+(.+)$" "\\1" hc_more "${hc_line}")
    list(GET HC_HISTORY_TEXTS ${HC_HISTORY_CUR} hc_cur_text)
    list(REMOVE_AT HC_HISTORY_TEXTS ${HC_HISTORY_CUR})
    list(INSERT HC_HISTORY_TEXTS ${HC_HISTORY_CUR} "${hc_cur_text}${hc_more}")
  endif()
endwhile()

list(LENGTH HC_HISTORY_VERSIONS HC_HISTORY_N)
if(HC_HISTORY_N LESS 1)
  message(FATAL_ERROR
    "无法从 src/version.h 解析出版本历史（约定：`// 3.14.2  说明`，续行缩进；见 CMakeLists 的解析规则）")
endif()
set(HC_HISTORY_BODY "")
math(EXPR HC_HISTORY_LAST "${HC_HISTORY_N} - 1")
foreach(hc_i RANGE ${HC_HISTORY_LAST})
  math(EXPR hc_j "${HC_HISTORY_LAST} - ${hc_i}")  # 倒序：最新在最前
  list(GET HC_HISTORY_VERSIONS ${hc_j} hc_ver)
  list(GET HC_HISTORY_TEXTS ${hc_j} hc_text)
  string(REPLACE "\\" "\\\\" hc_text "${hc_text}")
  string(REPLACE "\"" "\\\"" hc_text "${hc_text}")
  set(HC_HISTORY_BODY "${HC_HISTORY_BODY}  {\"${hc_ver}\", \"${hc_text}\"},\n")
endforeach()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/version_history.h"
"// 本文件由 CMake 在配置期从 src/version.h 生成，不要手改（改注释后重新 configure 即可）。
#pragma once

namespace version_history {

struct Entry {
  const char* version;  // 版本号
  const char* text;     // 说明（version.h 里的续行已合并为一行）
};

// 倒序：第 0 条是最新版本（设置页「关于」块默认显示它，展开后依次往下）。
inline constexpr Entry kEntries[] = {
${HC_HISTORY_BODY}};

inline constexpr int kEntryCount = ${HC_HISTORY_N};

}  // namespace version_history
")
message(STATUS "version_history.h <- ${HC_HISTORY_N} 条版本记录（源：src/version.h 注释）")

# app.manifest 通过 .manifest 扩展名触发 CMake+MSVC 的 mt.exe 嵌入流程：
# 声明 PerMonitorV2 / PerMonitor DPI 感知，是 4K 高清适配的前提（否则 DWM 拉伸模糊）。
# 非 MSVC（MinGW）忽略该文件，不影响行为。
# app.rc 把 IDI_APP_ICON（图）和 VERSIONINFO 编进 PE 资源；rc.exe（MSVC）和
# windres（MinGW）都会识别 .rc，CMake 默认开启 RC 语言支持，无需额外配置。
add_executable(hibernate_ctl
  ${HIBERNATE_CTL_SOURCES}
  src/app.manifest
  "${CMAKE_CURRENT_BINARY_DIR}/app.rc"
)

if(HIBERNATE_CTL_WINUI_SETTINGS)
  target_sources(hibernate_ctl PRIVATE src/gui/winui_settings.cpp)
  target_compile_definitions(hibernate_ctl PRIVATE HIBERNATE_CTL_WINUI_SETTINGS=1)
endif()

# HIBERNATE_CTL_REMOTE：云控代码是否编译进二进制（none 后端为纯离线构建，
# cloud_link.cpp 不参与编译，stub 提供同名空实现）。
if(HIBERNATE_CTL_REMOTE_BACKEND STREQUAL "supabase")
  target_compile_definitions(hibernate_ctl PRIVATE HIBERNATE_CTL_REMOTE=1)
endif()

# 图标单一真源：assets/app.png -> assets/make_ico.py -> src/app.ico。
# 仅在 PNG 或脚本更新时重生成；找不到 Python+Pillow 时跳过，让预生成的
# src/app.ico 继续工作（克隆/离线场景）。rc.exe 在编译 app.rc 时会读 app.ico，
# 因此 ICO 生成必须早于 rc 步骤 —— 用 add_dependencies 强制排序。
find_package(Python3 COMPONENTS Interpreter QUIET)
# 光是找到解释器不够：make_ico.py 需要 Pillow，缺了会让构建直接失败。
# 先探测 `import PIL`，不通过就跳过生成步骤、沿用已提交的 src/app.ico。
set(HIBERNATE_CTL_HAVE_PILLOW OFF)
if(Python3_Interpreter_FOUND)
  execute_process(
    COMMAND "${Python3_EXECUTABLE}" -c "import PIL"
    RESULT_VARIABLE _hibernate_ctl_pil_rc
    OUTPUT_QUIET ERROR_QUIET)
  if(_hibernate_ctl_pil_rc EQUAL 0)
    set(HIBERNATE_CTL_HAVE_PILLOW ON)
  else()
    message(STATUS "Python3 未安装 Pillow：跳过 app.ico 生成，使用已提交的 src/app.ico")
  endif()
endif()
if(HIBERNATE_CTL_HAVE_PILLOW)
  add_custom_command(
    OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/src/app.ico"
    COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/make_ico.py"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/assets/app.png"
      "${CMAKE_CURRENT_SOURCE_DIR}/assets/make_ico.py"
    COMMENT "Regenerating src/app.ico from assets/app.png"
    VERBATIM)
  add_custom_target(hibernate_ctl_icon DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app.ico")
  add_dependencies(hibernate_ctl hibernate_ctl_icon)
endif()

target_include_directories(hibernate_ctl PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
  # 生成的 version_history.h（设置页「关于」块的版本历史）落在构建目录里
  "${CMAKE_CURRENT_BINARY_DIR}"
)

# version：读 exe 版本资源（GetFileVersionInfoW / VerQueryValueW）必需。
# comdlg32：program_picker 的旧式对话框回退路径；MSVC 默认库里有，显式列出以免
# 换编译器/换链接选项时静默丢失。
# dwmapi：DwmSetWindowAttribute（暗色标题栏）。Vista 起随系统提供，不是第三方依赖。
# psapi：性能监控采集层的 GetProcessMemoryInfo（每进程内存）。Win7 起随系统提供，不是第三方依赖。
# uiautomationcore：悬停任务栏图标的占用提示靠 UI Automation 命中任务栏按钮
# （不是注入 explorer —— 那条路会踩 Win11 缓解措施且 explorer 崩了桌面就没了）。
# 它是系统自带组件，不增加任何分发体积。
# wtsapi32：WTSRegisterSessionNotification（锁屏 / 注销 / 切换用户时自动解除键鼠禁用，3.21.0）。
# 少链它会在链接期才暴露，而漏掉那条通知的后果是「锁屏界面上键鼠动不了」——必须在构建期钉住。
target_link_libraries(hibernate_ctl PRIVATE bcrypt crypt32 winhttp advapi32 powrprof gdiplus user32 shell32 comctl32 ole32 mmdevapi dxva2 wbemuuid oleaut32 version comdlg32 dwmapi psapi uiautomationcore wtsapi32
  # 截图（3.23.0）：DXGI 桌面复制的可选后端。系统自带库，不算第三方依赖；
  # 失败一律回退 GDI，因此这两个库只影响「快一点」而不影响「能不能用」。
  dxgi d3d11)

# 默认构建为 Windows GUI 子系统：双击启动不再弹出控制台黑框。
# 关闭（cmake -DHIBERNATE_CTL_GUI_SUBSYSTEM=OFF）则回退为普通控制台程序（调试 / headless 测试用）。
option(HIBERNATE_CTL_GUI_SUBSYSTEM "Build as a Windows GUI subsystem executable (no console window on launch)" ON)
if(HIBERNATE_CTL_GUI_SUBSYSTEM)
  set_target_properties(hibernate_ctl PROPERTIES WIN32_EXECUTABLE TRUE)
  target_compile_definitions(hibernate_ctl PRIVATE HIBERNATE_CTL_GUI_SUBSYSTEM)
  if(MSVC)
    # WIN32_EXECUTABLE 仅设 /SUBSYSTEM:WINDOWS；显式入口让 CRT 调用 wWinMain（而非默认的 WinMain）。
    target_link_options(hibernate_ctl PRIVATE "/ENTRY:wWinMainCRTStartup")
  else()
    # MinGW：-mwindows 设 windows 子系统，-municode 让 CRT 调用 wWinMain。
    target_link_options(hibernate_ctl PRIVATE "-mwindows" "-municode")
  endif()
endif()

if(MSVC)
  # 静态 CRT 由 CMAKE_MSVC_RUNTIME_LIBRARY 按配置选择。
  target_compile_options(hibernate_ctl PRIVATE /W4 /utf-8 /wd4005)
  target_compile_definitions(hibernate_ctl PRIVATE
    _WIN32_WINNT=0x0A00
    # NTDDI_VERSION 抬到 Win11 GA：屏幕信息要显示 HDR 状态，而对应的
    # DISPLAYCONFIG_ADVANCED_COLOR_INFO 在 wingdi.h 里被
    # `#if (NTDDI_VERSION >= NTDDI_WIN11_GA)` 门控，按 _WIN32_WINNT 推导只到 0x0A000000。
    # 它只决定「哪些 API 被声明」，不抬高可运行的最低版本：查询本身 Win10 1703+ 就有，
    # 真调不到（老系统 / 老驱动 / 无 HDR）时按「不支持 / 未知」降级。
    # /wd4005 消掉 sdkddkver.h 对同一个宏的重复定义告警。
    NTDDI_VERSION=0x0A00000F
    _CRT_SECURE_NO_WARNINGS
    WIN32_LEAN_AND_MEAN
    NOMINMAX
  )
else()
  # MinGW 备选：静态链接 libgcc/libstdc++/winpthread
  target_compile_options(hibernate_ctl PRIVATE -O2 -Wall -Wextra -static)
  target_compile_definitions(hibernate_ctl PRIVATE
    _WIN32_WINNT=0x0A00
    # NTDDI_VERSION 抬到 Win11 GA：屏幕信息要显示 HDR 状态，而对应的
    # DISPLAYCONFIG_ADVANCED_COLOR_INFO 在 wingdi.h 里被
    # `#if (NTDDI_VERSION >= NTDDI_WIN11_GA)` 门控，按 _WIN32_WINNT 推导只到 0x0A000000。
    # 它只决定「哪些 API 被声明」，不抬高可运行的最低版本：查询本身 Win10 1703+ 就有，
    # 真调不到（老系统 / 老驱动 / 无 HDR）时按「不支持 / 未知」降级。
    # /wd4005 消掉 sdkddkver.h 对同一个宏的重复定义告警。
    NTDDI_VERSION=0x0A00000F
    _CRT_SECURE_NO_WARNINGS
    WIN32_LEAN_AND_MEAN
    NOMINMAX
  )
endif()

if(HIBERNATE_CTL_SUPABASE_URL)
  target_compile_definitions(hibernate_ctl PRIVATE
    "HIBERNATE_CTL_SUPABASE_URL=\"${HIBERNATE_CTL_SUPABASE_URL}\"")
endif()
if(HIBERNATE_CTL_SUPABASE_KEY)
  target_compile_definitions(hibernate_ctl PRIVATE
    "HIBERNATE_CTL_SUPABASE_KEY=\"${HIBERNATE_CTL_SUPABASE_KEY}\"")
endif()
if(HIBERNATE_CTL_SITE_URL)
  target_compile_definitions(hibernate_ctl PRIVATE
    "HIBERNATE_CTL_SITE_URL=\"${HIBERNATE_CTL_SITE_URL}\"")
endif()

if(MSVC)
  set_target_properties(hibernate_ctl PROPERTIES RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/bin")
else()
  set_target_properties(hibernate_ctl PROPERTIES RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}")
endif()

# 产物名统一为 hibernate-ctl.exe（含连字符，与发布命名 / build 脚本一致）。
set_target_properties(hibernate_ctl PROPERTIES OUTPUT_NAME "hibernate-ctl")

# ---- 单元测试（Hinnant 日期往返 / 解析 / DC 设备码 / HMAC 向量） ----
add_executable(test_timeutil
  test/test_timeutil.cpp
  src/cloud_poll_config.cpp
  src/timeutil.cpp
  src/crypto.cpp
  src/http_client.cpp
)
target_include_directories(test_timeutil PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
target_link_libraries(test_timeutil PRIVATE bcrypt winhttp)
if(MSVC)
  target_compile_options(test_timeutil PRIVATE /W4 /utf-8)
  target_compile_definitions(test_timeutil PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_timeutil PRIVATE -O2 -Wall -static)
endif()

add_executable(test_program_store
  test/test_program_store.cpp
  src/program_store.cpp
  src/timeutil.cpp
)
target_include_directories(test_program_store PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
if(MSVC)
  target_compile_options(test_program_store PRIVATE /W4 /utf-8)
  target_compile_definitions(test_program_store PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_program_store PRIVATE -O2 -Wall -static)
endif()

add_executable(test_program_control
  test/test_program_control.cpp
  src/program_control.cpp
)
target_include_directories(test_program_control PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
target_link_libraries(test_program_control PRIVATE user32 shell32)
if(MSVC)
  target_compile_options(test_program_control PRIVATE /W4 /utf-8)
  target_compile_definitions(test_program_control PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_program_control PRIVATE -O2 -Wall -static)
endif()

# DPI 缩放纯数学单测：dpi_math.h 不依赖 windows.h，可独立链接。
add_executable(test_dpi_math
  test/test_dpi_math.cpp
)
target_include_directories(test_dpi_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_dpi_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_dpi_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_dpi_math PRIVATE -O2 -Wall -static)
endif()

# 滑块数值换算纯数学单测：slider_math.h 不依赖 windows.h / GDI+，可独立链接。
# 钉死「像素 → 数值」契约（拖拽跳值与越界钳制），避免滑块拖到两端时数值溢出/NaN。
add_executable(test_slider_math
  test/test_slider_math.cpp
)
target_include_directories(test_slider_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_slider_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_slider_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_slider_math PRIVATE -O2 -Wall -static)
endif()

# 悬浮提示落位纯数学单测：tooltip_math.h 不依赖 windows.h / GDI+，可独立链接。
# 钉死「下方优先 → 翻上 → 四面钳制 → 客户区过小时退化到内边距」这条契约：
# 软件控制页行内按钮紧贴卡片右缘，气泡越界/盖住被指控件在截图上很难全覆盖。
add_executable(test_tooltip_math
  test/test_tooltip_math.cpp
)
target_include_directories(test_tooltip_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_tooltip_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_tooltip_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_tooltip_math PRIVATE -O2 -Wall -static)
endif()

# 「选择时刻」面板纯逻辑单测：gui/time_picker_math.h 不依赖 windows.h / GDI+ / widgets.h，
# 可独立链接。钉死「格编号 ↔ 时/分 的翻译（越界拒绝而不是回绕）」「分钟 ±1 的 0..59 环绕」
# 「网格行列数与格子矩形」三条契约 —— 错了的表现是「点 07:00 设成 07:05」「点格子边缘没反应」，
# 只在特定格子上出现，靠手点面板几乎发现不了。
add_executable(test_time_picker_math
  test/test_time_picker_math.cpp
)
target_include_directories(test_time_picker_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_time_picker_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_time_picker_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_time_picker_math PRIVATE -O2 -Wall -static)
endif()

# 输入框（原生 EDIT）摆放几何纯数学单测：edit_math.h 不依赖 windows.h / GDI+，可独立链接。
# 钉死「控件比外框内缩一圈 + 按字体行高垂直居中 + 退化时尺寸非负」这条契约 ——
# 原生子窗口不在 --screenshot 的离屏渲染里，写错了截图看不出来，只能靠断言兜住。
add_executable(test_edit_math
  test/test_edit_math.cpp
)
target_include_directories(test_edit_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_edit_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_edit_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_edit_math PRIVATE -O2 -Wall -static)
endif()

# 升级推送纯函数单测：版本比较 / 发布清单解析 / 下载地址解析。
# updater.cpp 的下载与自替换路径需要真实文件系统与网络，不在此覆盖。
# 链接 http_client 是必须的（updater.cpp 直接调用其两个入口），与 test_timeutil 同款。
add_executable(test_updater
  test/test_updater.cpp
  src/updater.cpp
  src/crypto.cpp
  src/http_client.cpp
)
target_include_directories(test_updater PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
target_link_libraries(test_updater PRIVATE bcrypt winhttp)
if(MSVC)
  target_compile_options(test_updater PRIVATE /W4 /utf-8)
  target_compile_definitions(test_updater PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_updater PRIVATE -O2 -Wall -static)
endif()

# 配置 TOML 编解码单测：只测纯字符串处理（不碰文件系统/注册表），
# 因为「写出去自己读不回来」的症状是用户设置静默丢失，必须在单测里钉死。
add_executable(test_toml_lite
  test/test_toml_lite.cpp
  src/toml_lite.cpp
)
target_include_directories(test_toml_lite PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
if(MSVC)
  target_compile_options(test_toml_lite PRIVATE /W4 /utf-8)
  target_compile_definitions(test_toml_lite PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_toml_lite PRIVATE -O2 -Wall -static)
endif()

# 设备认领状态映射单测：只 include device_auth.h（纯标准库头），无需链接任何 .cpp。
# 钉死「确认认领」按钮的判定：bound_other 与空状态都不能被当成已认领。
add_executable(test_device_claim_status
  test/test_device_claim_status.cpp
)
target_include_directories(test_device_claim_status PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
if(MSVC)
  target_compile_options(test_device_claim_status PRIVATE /W4 /utf-8)
  target_compile_definitions(test_device_claim_status PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_device_claim_status PRIVATE -O2 -Wall -static)
endif()

# 软件选择字段派生纯规则单测：只 include gui/program_picker_rules.h（无 windows.h / 文件系统），
# 无需链接任何 .cpp。钉死「描述 → 产品名 → 文件名」回退链与超长描述的 UTF-8 安全裁剪。
add_executable(test_program_picker
  test/test_program_picker.cpp
)
target_include_directories(test_program_picker PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
if(MSVC)
  target_compile_options(test_program_picker PRIVATE /W4 /utf-8)
  target_compile_definitions(test_program_picker PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_program_picker PRIVATE -O2 -Wall -static)
endif()

# 软件启停播报文案纯映射单测：只 include gui/program_toast_rules.h（仅依赖 gui/theme.h
# 的 Tone 枚举，无 windows.h / GDI+），无需链接任何 .cpp。钉死「超时不得播报成
# 软件已关闭」这条契约 —— 误报假成功正是本次要修的缺陷本体，且这类文案在截图上
# 很难回归，只能靠断言兜住。
add_executable(test_program_toast_rules
  test/test_program_toast_rules.cpp
)
target_include_directories(test_program_toast_rules PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
if(MSVC)
  target_compile_options(test_program_toast_rules PRIVATE /W4 /utf-8)
  target_compile_definitions(test_program_toast_rules PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_program_toast_rules PRIVATE -O2 -Wall -static)
endif()

# 亮度换算纯数学单测：display_math.h 不依赖 windows.h / COM / DDC 句柄，可独立链接。
# 钉死「百分比 ↔ 设备原始档位」的换算（含上限未上报、非 0 下界、0~255 屏的往返一致），
# 这类错误的表现是「能调亮度但调不到位/调不到头」，没有对应硬件时肉眼看不出来。
add_executable(test_display_math
  test/test_display_math.cpp
)
target_include_directories(test_display_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_display_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_display_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_display_math PRIVATE -O2 -Wall -static)
endif()

# 逐屏亮度结果合并单测：只 include display.h（纯逻辑 inline 函数），无需链接任何 .cpp。
# 钉死「单屏亮度结果不得缩短逐屏列表、只有全量刷新才允许整表替换」——
# 退回整表覆盖的表现是多屏面板少一条亮度行、显示页多屏选择器塌陷，单屏机器上看不出来。
# display.h include 了 nlohmann/json 单头，因此第三个 include 目录必须带上 third_party。
add_executable(test_display_merge
  test/test_display_merge.cpp
)
target_include_directories(test_display_merge PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
if(MSVC)
  target_compile_options(test_display_merge PRIVATE /W4 /utf-8)
  target_compile_definitions(test_display_merge PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_display_merge PRIVATE -O2 -Wall -static)
endif()

# 显示与音量页的行布局与行状态单测：gui/display_page_math.h 不依赖 windows.h / GDI+，
# 可独立链接（它 include 了 display.h 与 volume.h，因此 third_party 必须带上）。
# 钉死「行数封顶、卡片高度随数据、行几何不重叠、真值合并保留在途意图、亮度行按 monitor
# index 迁移」这几条契约 —— 错了的表现是滑块抽搐、拖到一半行换人、卡片底部被裁掉半行，
# 在离屏截图上基本看不出来。
add_executable(test_display_page_math
  test/test_display_page_math.cpp
)
target_include_directories(test_display_page_math PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
if(MSVC)
  target_compile_options(test_display_page_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_display_page_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_display_page_math PRIVATE -O2 -Wall -static)
endif()

# EDID 块解析单测（src/edid_math.h，纯逻辑不依赖 windows.h，可独立链接）。
# 钉死「厂商 ID 的跨字节位序、文本描述符里的空格保留、序列号 0 视为没有」——
# 位序写错时型号与厂商会显示成另一台显示器的值，界面上完全看不出异常。
add_executable(test_edid_math
  test/test_edid_math.cpp
)
target_include_directories(test_edid_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_edid_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_edid_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_edid_math PRIVATE -O2 -Wall -static)
endif()

# 屏幕身份信息多来源回退单测（src/monitor_info_math.h，纯逻辑，可独立链接）。
# 钉死「逐字段补齐而非整块替换」——按来源整体切换会把已经拿到的序列号一起丢掉。
add_executable(test_monitor_info_math
  test/test_monitor_info_math.cpp
)
target_include_directories(test_monitor_info_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_monitor_info_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_monitor_info_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_monitor_info_math PRIVATE -O2 -Wall -static)
endif()

# 在途下发意图（乐观值）解锁规则单测：display_intent.h 只依赖 <cstdint>，可独立链接。
# 钉死「松手后显示本地目标值，且只让产生于本次下发之后的结果解除覆盖」——
# 放宽了解锁条件就退回「先跳回旧值再跳新值」的抽搐，收紧了则结果被合并丢弃时滑块
# 永久不跟随设备真值；两种退化都只能在真机手感上发现，只能靠断言兜住。
add_executable(test_display_intent
  test/test_display_intent.cpp
)
target_include_directories(test_display_intent PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_display_intent PRIVATE /W4 /utf-8)
  target_compile_definitions(test_display_intent PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_display_intent PRIVATE -O2 -Wall -static)
endif()

# 快捷面板行布局单测：quick_panel_math.h 不依赖 windows.h / GDI+ / widgets.h。
# 钉死「行数随屏数增长并封顶、高度单调、滑块热区非负且不与屏名/读数重叠」——
# 面板是第二个窗口，几何错误在离屏截图（--screenshot）里根本拍不到，只能靠断言兜住。
add_executable(test_quick_panel_math
  test/test_quick_panel_math.cpp
)
target_include_directories(test_quick_panel_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_quick_panel_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_quick_panel_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_quick_panel_math PRIVATE -O2 -Wall -static)
endif()

# 息屏倒计时判定单测：monitor_off_countdown.h 只依赖标准库。
# 钉死两个「跑一次看起来正常、换台机器就失效」的坑：起倒计时的点击本身不能被当成
# 「用户又操作了」而自我取消（第一拍只建基线），以及 tick 回绕时的新输入识别。
add_executable(test_monitor_off_countdown
  test/test_monitor_off_countdown.cpp
)
target_include_directories(test_monitor_off_countdown PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_monitor_off_countdown PRIVATE /W4 /utf-8)
  target_compile_definitions(test_monitor_off_countdown PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_monitor_off_countdown PRIVATE -O2 -Wall -static)
endif()

# 闲置检测判定单测：gui/idle_watch_math.h 只依赖标准库（含 gui/monitor_off_countdown.h）。
# 钉死四条最易退化的契约：非法 idleAction 必须退「关闭」、探测节流与「在途不重入」、
# powercfg DISPLAY 段解析（None. / 无段头 / 段间不串味）、恢复判据的设备吸附容差。
add_executable(test_idle_watch_math
  test/test_idle_watch_math.cpp
)
target_include_directories(test_idle_watch_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_idle_watch_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_idle_watch_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_idle_watch_math PRIVATE -O2 -Wall -static)
endif()

# 休眠 / 睡眠倒计时判定单测：power_countdown.h 只依赖标准库。
# 钉死「now >= deadline 才 Fire」与「剩余秒数向上取整」两条契约 —— 前者写反就是提前断电
# 或永不执行，后者写错会让刚点开的对话框显示 9 秒（用户会以为倒计时已经在跑）。
add_executable(test_power_countdown
  test/test_power_countdown.cpp
)
target_include_directories(test_power_countdown PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_power_countdown PRIVATE /W4 /utf-8)
  target_compile_definitions(test_power_countdown PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_power_countdown PRIVATE -O2 -Wall -static)
endif()

# 定时唤醒后保持清醒的判定单测：src/wake_keepawake.h 只依赖标准库。
# 钉死三条最易退化的契约：0 = 关闭时到点也绝不启动；窗口一旦启动即冻结结束时刻
# （重复一拍若再 Start，结束时刻会被不断后推，机器永远不睡）；到期必须 Stop，
# 且 Stop 不得依赖「RTC 已触发」（句柄在 due+60s 就被回收，而窗口有 10 分钟 ——
# 依赖它会出现「一直阻止睡眠」的粘滞态）。
add_executable(test_wake_keepawake
  test/test_wake_keepawake.cpp
)
target_include_directories(test_wake_keepawake PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_wake_keepawake PRIVATE /W4 /utf-8)
  target_compile_definitions(test_wake_keepawake PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_wake_keepawake PRIVATE -O2 -Wall -static)
endif()

# 唤醒定时器电源策略单测：src/wake_policy.h 只依赖标准库，可独立链接。
# 钉死「powercfg 输出本地化也要解析对」「读不到不得编造正常」「RTCWAKE 是交流/直流两套值，
# 必须按当前供电方式取值」三条契约 —— 2026-09 的实机故障（AC=2 策略下休眠后不唤醒、
# 以及交流修好而直流仍禁用）正是这三条出错时的表现，且从截图上完全看不出来。
add_executable(test_wake_policy
  test/test_wake_policy.cpp
)
target_include_directories(test_wake_policy PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_wake_policy PRIVATE /W4 /utf-8)
  target_compile_definitions(test_wake_policy PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_wake_policy PRIVATE -O2 -Wall -static)
endif()

# 唤醒定时器「重复日程」单测：src/wake_repeat.h 只依赖标准库，可独立链接。
# 钉死「next_due 严格晚于当前时刻」「每天今天未到取今天/已过取明天」「工作日跳过周六周日、
# 按本地墙钟判星期（时区不同则本地日期不同）」三条契约 —— 错了的表现分别是闹钟卡在
# 「就是现在」永不触发、每天少醒一天、以及替用户设出一个周末的闹钟。
add_executable(test_wake_repeat
  test/test_wake_repeat.cpp
)
target_include_directories(test_wake_repeat PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_wake_repeat PRIVATE /W4 /utf-8)
  target_compile_definitions(test_wake_repeat PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_wake_repeat PRIVATE -O2 -Wall -static)
endif()

# 电源层 Windows 语义单测：set_keep_awake 的幂等 + wake_timer_signaled 的
# 「到期前 false / 到期后保持 triggered」。这两处是「定时唤醒后保持清醒」唯一的触发依据
# 与副作用出口，纯逻辑单测覆盖不到，只能建真实的 waitable timer 跑一遍
# （布防失败时跳过，例如无唤醒权限的虚拟机，与 GUI 侧的提示语义一致）。
add_executable(test_power_win
  test/test_power_win.cpp
  src/power.cpp
)
target_include_directories(test_power_win PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
# user32：LockWorkStation（3.19.0 的闲置锁屏动作）。
target_link_libraries(test_power_win PRIVATE user32)
if(MSVC)
  target_compile_options(test_power_win PRIVATE /W4 /utf-8)
  target_compile_definitions(test_power_win PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_power_win PRIVATE -O2 -Wall -static)
endif()

# 「RTC 到点 → 调度 tick → 保持清醒窗口」端到端单测：真实 waitable timer（1 秒后到期），
# 需要链接 scheduler.cpp（它自己调 power / timeutil）。钉死两条粘合契约：时长为 0 时到点
# 也不启动；判定必须在「回收到期 RTC 句柄」之前，否则窗口永不启动。
add_executable(test_scheduler_keepawake
  test/test_scheduler_keepawake.cpp
  src/scheduler.cpp
  src/power.cpp
  src/timeutil.cpp
)
target_include_directories(test_scheduler_keepawake PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_scheduler_keepawake PRIVATE /W4 /utf-8)
  target_compile_definitions(test_scheduler_keepawake PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_scheduler_keepawake PRIVATE -O2 -Wall -static)
endif()

# 重复日程（每天 / 工作日）续排的端到端单测：真实 waitable timer（1 秒后到期）。
# 钉死三条粘合契约：一次性布防入口必须清空重复日程；续排必须发生在「保持清醒」判定之后
# （否则句柄一换，「闹钟响过」再也查不到，窗口永不启动）；撤销（cancel_wake /
# cancel_schedule）之后绝不能再被自动布防回来。
add_executable(test_scheduler_repeat
  test/test_scheduler_repeat.cpp
  src/scheduler.cpp
  src/power.cpp
  src/timeutil.cpp
)
target_include_directories(test_scheduler_repeat PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_scheduler_repeat PRIVATE /W4 /utf-8)
  target_compile_definitions(test_scheduler_repeat PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_scheduler_repeat PRIVATE -O2 -Wall -static)
endif()

# 计划执行前提醒的判定单测：src/power_remind.h 只依赖标准库。
# 钉死「每个计划只提醒一次」「开关关闭 / 提前量 0 永不提醒」「正好等于提前量的那一毫秒要提醒、
# 多一毫秒不提醒」三条契约 —— 错了的表现分别是通知刷屏、关不掉、以及提醒晚一次心跳。
add_executable(test_power_remind
  test/test_power_remind.cpp
)
target_include_directories(test_power_remind PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_power_remind PRIVATE /W4 /utf-8)
  target_compile_definitions(test_power_remind PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_power_remind PRIVATE -O2 -Wall -static)
endif()

# 计划持久化的纯逻辑单测：src/plan_store.cpp 只依赖标准库 + nlohmann/json，可独立链接
# （不碰文件系统、不 include <windows.h>）。
# 钉死三条契约：JSON 往返不丢字段（重复日程 / 中文标签）、剪枝按「创建与到期取较晚者」、
# 坏值一律回退默认值而**绝不抛异常** —— 分别是「重启后计划变样」「明天要执行的计划被删」
# 「存储文件被手改坏一次就起不来」的表现，都只在真机上、事后才暴露。
add_executable(test_plan_store
  test/test_plan_store.cpp
  src/plan_store.cpp
)
target_include_directories(test_plan_store PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
if(MSVC)
  target_compile_options(test_plan_store PRIVATE /W4 /utf-8)
  target_compile_definitions(test_plan_store PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_plan_store PRIVATE -O2 -Wall -static)
endif()

# 定时亮度计划的纯逻辑单测：src/bright_schedule_store.cpp 只依赖标准库 + nlohmann/json +
# timeutil.cpp，不碰文件系统、不碰显示器，可独立链接。
# 钉死三条契约：JSON 往返不丢重复日程与目标屏、下一次到点严格晚于现在（一次性 / 每天 /
# 工作日 / 每周四条路径）、次数用尽即收链 —— 分别是「重启后计划变样」「设了却不生效」
# 「永远不停的链」的表现，都只在真机上、事后才暴露。
add_executable(test_bright_schedule_store
  test/test_bright_schedule_store.cpp
  src/bright_schedule_store.cpp
  src/timeutil.cpp
)
target_include_directories(test_bright_schedule_store PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
if(MSVC)
  target_compile_options(test_bright_schedule_store PRIVATE /W4 /utf-8)
  target_compile_definitions(test_bright_schedule_store PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_bright_schedule_store PRIVATE -O2 -Wall -static)
endif()

# 计划中心聚合单测：src/plan_center_math.h 只依赖标准库 + 两个数据模型（不 include GUI，也不
# include <windows.h>），链 timeutil.cpp 只是为了「软件计划的创建时间/到期时间」的本地格式化。
# 钉死三条契约：两类来源各自拍平成同一行（来源标记正确 —— 取消动作按它分派）、
# 查不到软件名的规则仍然列出（不丢行）、待执行在前且按到期升序 / 已结束按创建倒序。
add_executable(test_plan_center_math
  test/test_plan_center_math.cpp
  src/timeutil.cpp
)
target_include_directories(test_plan_center_math PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
if(MSVC)
  target_compile_options(test_plan_center_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_plan_center_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_plan_center_math PRIVATE -O2 -Wall -static)
endif()

# 置顶倒计时浮层的几何/文案单测：gui/power_alert_math.h 只依赖标准库。
# 钉死「两种状态按钮数量与文案」「远程来源徽章只给远程指令」「卡片居中偏上并钳制在工作区内」
# 三条契约 —— 浮层是第二个（第三个）顶层窗，几何错了在离屏截图里根本拍不到。
add_executable(test_power_alert_math
  test/test_power_alert_math.cpp
)
target_include_directories(test_power_alert_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_power_alert_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_power_alert_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_power_alert_math PRIVATE -O2 -Wall -static)
endif()

# 热键 OSD 浮层的几何/文案/alpha 单测：gui/osd_math.h 只依赖标准库。
# 钉死「副行有无决定卡片高度」「右下角落点在工作区内」「alpha 保持/淡出/到期三段」
# 三条契约 —— 浮层是第四个顶层窗，几何错了在离屏截图里根本拍不到。
add_executable(test_osd_math
  test/test_osd_math.cpp
)
target_include_directories(test_osd_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_osd_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_osd_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_osd_math PRIVATE -O2 -Wall -static)
endif()

# 主窗口重绘节拍决策单测：gui/paint_cadence.h 只依赖标准库。
# 钉死「隐藏/最小化绝不重绘」「亚秒内容优先级高于一切降频（含后台/隐藏时心跳回活跃档）」
# 「后台可见降 1s 空闲档且秒级页跨秒才重绘」「前台秒级页跨秒重绘但周期保持 200ms」四条契约
# —— 写错的表现分别是后台常驻 ~1% CPU（本次要修的缺陷）、息屏反悔窗口取消检测退化、
# 回前台时倒计时冻结最长 1 秒，均无对应单测就只会被人眼偶尔发现。
add_executable(test_paint_cadence
  test/test_paint_cadence.cpp
)
target_include_directories(test_paint_cadence PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_paint_cadence PRIVATE /W4 /utf-8)
  target_compile_definitions(test_paint_cadence PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_paint_cadence PRIVATE -O2 -Wall -static)
endif()

# FFT / 频段划分纯数学单测：src/fft.h 与 src/sound_lock_math.h 都不依赖 windows.h / GDI+，
# 可独立链接。钉死三条契约：归一化口径（幅度 1.0 的正弦 = 0dBFS，改窗函数必须同步改这里）、
# 三段 bin 区间首尾相接且覆盖到 Nyquist（采样率 44.1k/48k/96k 都要成立，写死 48k 会让
# 96k 设备上的分界整体错一倍）、以及单频能量只落在它所属频段（分错了三段表就一起错）。
add_executable(test_fft_math
  test/test_fft_math.cpp
)
target_include_directories(test_fft_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_fft_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_fft_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_fft_math PRIVATE -O2 -Wall -static)
endif()

# 声音锁纯逻辑单测：src/sound_lock_math.h 不依赖 windows.h / GDI+ / COM，可独立链接。
# 钉死「界面看到的百分比」与「实际压下去的增益」之间的一致性：「0dBFS=100%、-60dBFS=0%」的
# dB 口径、超线 x% 压 0.6x dB 的增益推导、电平「升快降慢」而增益「降快升慢」的包络方向、
# 门限下限 10%（0 会把全系统压成静音）、以及会话基准音量 × 增益的映射与写入节流。
# 这些错了界面照样在动、表照样好看，只能在断言里钉死。
add_executable(test_sound_lock_math
  test/test_sound_lock_math.cpp
)
target_include_directories(test_sound_lock_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_sound_lock_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_sound_lock_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_sound_lock_math PRIVATE -O2 -Wall -static)
endif()

# 全局热键纯逻辑单测：src/gui/hotkey_math.h 不依赖 windows.h / GDI+，可独立链接。
# 钉死四条契约：和弦「格式化 → 解析」必须往返（配置写得出去就一定读得回来）、非法配置串
# 一律 false 而不是退化成相邻动作（否则手改坏配置会静默绑到别的动作上）、滚轮上/下与
# 修饰键的命中判定是**精确匹配**（多按一个 Ctrl 就不该命中）、以及与其它三个动作和
# 软件内置 Ctrl+1..6 / Ctrl+N 的冲突检测。步进「最近档」而非「夹紧」也在此钉死
# （夹紧会让 3 仍是非法档，分段控件就没有任何一格被选中）。
add_executable(test_hotkey_math
  test/test_hotkey_math.cpp
)
target_include_directories(test_hotkey_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_hotkey_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_hotkey_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_hotkey_math PRIVATE -O2 -Wall -static)
endif()

# 进程完整性级别纯逻辑单测：src/gui/process_integrity.h 的 RID → 级别映射与
# 「是否被 UIPI 拦在任务栏之外」判据不依赖 windows.h，可独立链接（.cpp 里查令牌的
# 部分由托盘失败路径在真机覆盖）。这两条判据决定托盘失败文案说的是真因还是猜。
add_executable(test_process_integrity
  test/test_process_integrity.cpp
)
target_include_directories(test_process_integrity PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_process_integrity PRIVATE /W4 /utf-8)
  target_compile_definitions(test_process_integrity PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_process_integrity PRIVATE -O2 -Wall -static)
endif()

# 性能监控纯逻辑单测：src/metrics_math.h 不依赖 windows.h / COM / 厂商 DLL，可独立链接。
# 钉死五条契约：① CPU 口径（GetProcessTimes 差分是「占满一核 = 1.0」，任务管理器的进程
# CPU% 是整机口径，少除一次核数在 8 核机器上会把单核跑满显示成 800%）；② Top-N 确定性
# （值相同时按 pid 兜底，否则列表每拍自己抖；0 号 Idle 进程必须排除）；③ 阈值位掩码与
# 「0 = 关闭」语义（传感器不可用时绝不能凭空越线，否则会凭空触发强制休眠）；④ 越线/恢复
# 各需持续确认 + 冷却（越线即发会让温度抖动瞬间打满邮件额度）；⑤ ACPI 热区温度的可信度
# （恒定 5 分钟不变 = 典型占位值，不得驱动高温守卫）。这些规则错了界面照样在动，只能在断言里钉死。
add_executable(test_metrics_math
  test/test_metrics_math.cpp
)
target_include_directories(test_metrics_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_metrics_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_metrics_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_metrics_math PRIVATE -O2 -Wall -static)
endif()

# 结束进程的安全判据单测：src/metrics_math.h 的 KillTarget / evaluate_kill 同样零依赖，
# 可独立链接。这是本功能**最不能出错**的一块（误杀不可逆），因此逐条钉死：
# 危险进程名单、系统目录的**目录段**匹配（子串判定会误伤 System32Backup 这类目录）、
# 以及判据的**顺序** —— 「打不开」必须优先于「名字不符」，否则每个提权进程都会显示
# 「PID 可能已被复用」，用户会去排查一个不存在的问题（实机截图暴露过这条）。
add_executable(test_metrics_kill_rules
  test/test_metrics_kill_rules.cpp
)
target_include_directories(test_metrics_kill_rules PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_metrics_kill_rules PRIVATE /W4 /utf-8)
  target_compile_definitions(test_metrics_kill_rules PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_metrics_kill_rules PRIVATE -O2 -Wall -static)
endif()

# 高温守卫纯逻辑单测：src/gui/thermal_guard_math.h 只依赖 metrics_math.h，可独立链接。
# 这份状态机错了的后果是「不该睡的时候睡了」或「该睡的时候没睡」，而两者在界面上都只表现为
# 「没反应」或「屏幕突然黑了」。六条契约逐条钉住：门控（关闭 / 不在保持清醒窗口内永不触发）、
# 越线需持续确认（一拍尖峰不算）、到期只触发一次、取消后必须重新确认（点取消不能等于没点）、
# 触发后冷却（否则「醒来 30 秒又睡」成死循环）、剩余秒数向上取整（刚起点显示 30 不是 29）。
add_executable(test_thermal_guard_math
  test/test_thermal_guard_math.cpp
)
target_include_directories(test_thermal_guard_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_thermal_guard_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_thermal_guard_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_thermal_guard_math PRIVATE -O2 -Wall -static)
endif()

# 悬停占用提示的系统图标判据单测：src/gui/taskbar_tip_math.h 不依赖 windows.h / GDI+ / UIA，
# 可独立链接。用例是**本机 Win11 任务栏真实抓取**的名字 / 类名 / AutomationId 三元组。
# 为什么值得单测：判据写宽的代价是「最小化的应用不再弹提示」，而那种失效在界面上完全看不出来
# （用户只会觉得这个功能时灵时不灵）；判据写窄则返回用户报的那张「未采集到该程序的占用」卡片。
add_executable(test_taskbar_tip_math
  test/test_taskbar_tip_math.cpp
)
target_include_directories(test_taskbar_tip_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_taskbar_tip_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_taskbar_tip_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_taskbar_tip_math PRIVATE -O2 -Wall -static)
endif()

# 「临时禁用鼠标 / 键盘」纯逻辑单测：src/gui/input_lock_math.h 只依赖标准库，可独立链接。
# 钉死五条契约：分钟解析**拒绝**越界而不是静默钳制（用户填 240 以为锁 4 小时）、归一化对 0 退
# 默认值（本功能没有 0 分钟档）、剩余时间向上取整（剩 1ms 也要显示 1 秒，否则最后一秒凭空消失）、
# 紧急组合必须三个修饰键**全含**（写成「任一命中」等于没有锁）、状态行优先级（装钩失败必须
# 压过「已禁用」，否则界面会谎称锁着）。这些错误的表现都是「本机失控」或「以为锁了其实没锁」。
add_executable(test_input_lock_math
  test/test_input_lock_math.cpp
)
target_include_directories(test_input_lock_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_input_lock_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_input_lock_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_input_lock_math PRIVATE -O2 -Wall -static)
endif()

# 截图选区 / 覆盖层几何纯逻辑单测（3.23.0）：src/gui/screenshot_math.h 不依赖 windows.h /
# GDI+。钉死三条契约：反向拖拽必须规范化成左上原点（否则宽高为负、手柄全在反方向）、
# 手柄缩放的最小尺寸与虚屏夹紧（缩到 0 或拖出屏幕就再也抓不回来）、方向键微移撞边时
# **不缩框**（缩框会让用户按两下方向键就把选区弄没了）。
add_executable(test_screenshot_math
  test/test_screenshot_math.cpp
)
target_include_directories(test_screenshot_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_screenshot_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_screenshot_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_screenshot_math PRIVATE -O2 -Wall -static)
endif()

# 截图文件名模板单测（3.23.0）：src/gui/screenshot_naming.h 不依赖 windows.h。
# 模板是用户手可见的配置，写错一个字母就是「截图全存成同一个名字」。
add_executable(test_screenshot_naming
  test/test_screenshot_naming.cpp
)
target_include_directories(test_screenshot_naming PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_screenshot_naming PRIVATE /W4 /utf-8)
  target_compile_definitions(test_screenshot_naming PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_screenshot_naming PRIVATE -O2 -Wall -static)
endif()

# 标注编辑纯逻辑单测（3.23.0）：src/gui/annot_math.h 不依赖 windows.h / gdiplus。
# 撤销栈、命中的顶层优先、序号自增、画笔轨迹的点到线段距离都在这里钉死 ——
# 这些语义若混进 GDI+ 绘制函数就再也测不了。
add_executable(test_annot_math
  test/test_annot_math.cpp
)
target_include_directories(test_annot_math PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(test_annot_math PRIVATE /W4 /utf-8)
  target_compile_definitions(test_annot_math PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(test_annot_math PRIVATE -O2 -Wall -static)
endif()

if(BUILD_TESTING)
  add_test(NAME test_timeutil COMMAND test_timeutil)
  add_test(NAME test_screenshot_math COMMAND test_screenshot_math)
  add_test(NAME test_screenshot_naming COMMAND test_screenshot_naming)
  add_test(NAME test_annot_math COMMAND test_annot_math)
  add_test(NAME test_input_lock_math COMMAND test_input_lock_math)
  add_test(NAME test_hotkey_math COMMAND test_hotkey_math)
  add_test(NAME test_process_integrity COMMAND test_process_integrity)
  add_test(NAME test_program_store COMMAND test_program_store)
  add_test(NAME test_plan_store COMMAND test_plan_store)
  add_test(NAME test_bright_schedule_store COMMAND test_bright_schedule_store)
  add_test(NAME test_program_control COMMAND test_program_control)
  add_test(NAME test_dpi_math COMMAND test_dpi_math)
  add_test(NAME test_slider_math COMMAND test_slider_math)
  add_test(NAME test_tooltip_math COMMAND test_tooltip_math)
  add_test(NAME test_time_picker_math COMMAND test_time_picker_math)
  add_test(NAME test_edit_math COMMAND test_edit_math)
  add_test(NAME test_updater COMMAND test_updater)
  add_test(NAME test_toml_lite COMMAND test_toml_lite)
  add_test(NAME test_device_claim_status COMMAND test_device_claim_status)
  add_test(NAME test_program_picker COMMAND test_program_picker)
  add_test(NAME test_program_toast_rules COMMAND test_program_toast_rules)
  add_test(NAME test_display_math COMMAND test_display_math)
  add_test(NAME test_display_merge COMMAND test_display_merge)
  add_test(NAME test_display_intent COMMAND test_display_intent)
  add_test(NAME test_display_page_math COMMAND test_display_page_math)
  add_test(NAME test_edid_math COMMAND test_edid_math)
  add_test(NAME test_monitor_info_math COMMAND test_monitor_info_math)
  add_test(NAME test_quick_panel_math COMMAND test_quick_panel_math)
  add_test(NAME test_monitor_off_countdown COMMAND test_monitor_off_countdown)
  add_test(NAME test_idle_watch_math COMMAND test_idle_watch_math)
  add_test(NAME test_power_countdown COMMAND test_power_countdown)
  add_test(NAME test_wake_keepawake COMMAND test_wake_keepawake)
  add_test(NAME test_wake_policy COMMAND test_wake_policy)
  add_test(NAME test_wake_repeat COMMAND test_wake_repeat)
  add_test(NAME test_plan_center_math COMMAND test_plan_center_math)
  add_test(NAME test_power_win COMMAND test_power_win)
  add_test(NAME test_scheduler_keepawake COMMAND test_scheduler_keepawake)
  add_test(NAME test_scheduler_repeat COMMAND test_scheduler_repeat)
  add_test(NAME test_power_remind COMMAND test_power_remind)
  add_test(NAME test_power_alert_math COMMAND test_power_alert_math)
  add_test(NAME test_paint_cadence COMMAND test_paint_cadence)
  add_test(NAME test_osd_math COMMAND test_osd_math)
  add_test(NAME test_fft_math COMMAND test_fft_math)
  add_test(NAME test_sound_lock_math COMMAND test_sound_lock_math)
  add_test(NAME test_metrics_math COMMAND test_metrics_math)
  add_test(NAME test_metrics_kill_rules COMMAND test_metrics_kill_rules)
  add_test(NAME test_thermal_guard_math COMMAND test_thermal_guard_math)
  add_test(NAME test_taskbar_tip_math COMMAND test_taskbar_tip_math)
endif()
