# WinUI 3 设置试验

Windows 10 版本 1809 或更高版本，x64，.NET 8 SDK。使用 Windows App SDK 1.6，自包含、非 MSIX 打包。Windows 11 支持时使用 Mica，否则使用系统回退效果。

在 Windows 上从本目录执行：

```powershell
dotnet publish DormouseSettings.csproj -c Release -r win-x64 -p:Platform=x64
```

本项目是独立试验，宿主启动入口约定在 `hibernate-ctl.exe` 同目录查找发布后的 `DormouseSettings.exe`；自包含发布输出中的依赖也必须一并部署。必须由支持下述协议的正在运行的睡鼠管家启动；直接运行只显示连接失败，不会读取或修改配置文件。尚未在 Windows 构建或运行验证。

## 桥接协议

宿主为每次启动创建仅授权当前用户访问的随机命名管道，启动本程序并传入唯一参数 `--pipe=\\.\pipe\DormouseSettings-<随机令牌>`。客户端保持一条连接，串行发送 UTF-8、换行结束的 JSON 请求并等待一行响应。必须验证连接客户端身份及管道权限，所有设置读取和操作应在宿主拥有状态的线程执行。

请求为 `{"op":"get_state"}` 或 `{"op":"set_autostart","value":true}`。操作为 `get_state`、`set_autostart`、`set_minimize_to_tray`、`set_remind`、`set_remind_lead`、`set_theme`、`set_poll_interval`、`open_legacy_settings`、`open_program_config`、`check_update`；设置操作的 `value` 分别为布尔值、整数或 `light` / `dark` / `system`。提醒提前量为 0 或 5–600 秒，轮询间隔为 10–2147483647 秒（实际等待时间由宿主限制）。成功响应包括完整当前状态：

```json
{"ok":true,"state":{"autostart":false,"minimize_to_tray":true,"remind":true,"remind_lead":60,"theme":"system","poll_interval":30}}
```

失败响应为 `{"ok":false,"error":"原因"}`。宿主必须通过现有行为应用并持久化设置，而不是只修改 UI 快照；请求出错不得导致流失去同步。连接丢失时控件禁用，用户可重试。

## 当前范围

本试验实现常规开关、提醒提前量、主题、云端轮询、打开软件配置和检查更新。快捷键录制与状态、键鼠禁用、设备配对、更新安装及版本历史尚未移植，需通过「打开原版设置」使用原界面。状态在连接、每次操作后及窗口重新激活时刷新；没有实时推送。宿主桥接、启动入口及发布集成不属于本目录，缺失时本程序不可操作。命名管道协议仍须与宿主实现一起完成 Windows 端验证。
