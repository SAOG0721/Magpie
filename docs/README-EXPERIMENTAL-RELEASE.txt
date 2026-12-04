Magpie Experimental v0.7.1 x64

安装或升级
备份设置并从托盘完全退出旧版 Magpie，将完整 Magpie-Experimental-x64.zip 解压到新目录，再运行 Magpie.exe。
普通配置：%LOCALAPPDATA%\Magpie\config\v4e\config.json。
便携配置：程序目录内的 config\v4e\config.json。
保留旧程序目录与升级前的设置备份。回退前完全退出当前版本，恢复原设置后从旧版目录运行。

使用要点
主页、系统托盘与全局快捷键（默认 Alt+Shift+X）新增「框选控件或区域」实时透明遮罩选区，支持自动吸附播放器/网页视频控件或自由拖拽框选，并在确认条直接切换效果组与全屏／窗口模式；配置页自定义裁剪支持「从屏幕选取」一键回填。
配置页新增「渲染与性能」分区，整合 4 档同步模式（默认快速同步，旧 VRR 设置自动迁移）、目标帧队列（自动／1／2／3）、帧传输缓冲（双槽轮换／单槽直通）与 GPU／CPU 优先级；全部下拉框支持未点开时鼠标悬停弹出全选项对比卡片。
缩放期间可在实时参数面板顶部切换效果组，或在「帧率与性能」页签实时调整内容帧率、同步模式、目标帧队列、RTSS 联动限帧及优先级；点击截图后默认自动将处理后画面复制到系统剪贴板，且支持缩放期间按 Print Screen 或呼出系统截图工具不闪退。
重做 DLSS NR 原生 HDR 色彩与亮度链路，消除高光断层与偏色并保留广色域细节；同时优化 RTSS 搭配 XeSS FG / FSR3 FG 悬浮工具栏兼容性。
全局设置与 RTSS 接管统一在「设置」页管理。更改结构类效果参数或需重开的捕获／同步／缓冲设置后请重新开始缩放。

完整更新、适用条件与限制见 RELEASE-NOTES.md；刷新与同步设置见 FRAME_SYNC_GUIDE.md。
主包内置 310.9.16 兼容版 DLSSNR（适用于 RTX 20–50 系列）。NGX_OTA_Switch.bat 为可选管理员排错工具，常规安装无需运行。
保留 LICENSE-Magpie.txt、THIRD-PARTY-NOTICES.md、组件许可证及 build-manifest.json。

English

Install or upgrade
Back up settings and fully exit the previous Magpie version from the tray. Extract the complete Magpie-Experimental-x64.zip into a new folder, then run Magpie.exe.
Normal settings: %LOCALAPPDATA%\Magpie\config\v4e\config.json.
Portable settings: config\v4e\config.json under the program folder.
Keep the previous program folder and a pre-upgrade settings backup. Before rolling back, fully exit the current version, restore the previous settings, and run Magpie from the older folder.

Essentials
Home, the system tray, and a global shortcut (default Alt+Shift+X) add "Select control or region" live transparent overlay selection—snap to player/web video controls or drag freely, then pick the effect group and Fullscreen/Windowed mode on the confirmation bar. Profile custom cropping also supports one-click "Pick from screen".
Profiles add a "Rendering & Performance" section with 4 Sync modes (Fast sync default; legacy VRR migrates automatically), Target frame queue (Auto / 1 / 2 / 3), Frame transfer buffer (Dual-slot swap / Single-slot direct), and GPU/CPU priority. Hovering any closed dropdown shows a full option comparison card.
While scaling, switch effect groups from the parameter overlay header or tune content rate, sync mode, frame queue, RTSS rate sync, and priorities live under Frame Rate & Performance. Taking a screenshot automatically copies the processed output to the clipboard, and Print Screen / Windows Snipping Tool no longer crashes or accidentally stops scaling.
Reworked DLSS NR native HDR color/luminance processing to eliminate highlight banding and color shifts while preserving wide-gamut detail, and fixed RTSS + XeSS FG / FSR3 FG floating toolbar compatibility.
Global options and RTSS management live under Settings. Restart scaling after changing structural effect parameters or capture/sync/buffer options that require a session restart.

See RELEASE-NOTES.md for complete changes, requirements, and limitations, and FRAME_SYNC_GUIDE.md for refresh and sync controls.
The main package bundles the 310.9.16 compatibility DLSSNR (for RTX 20–50 series). NGX_OTA_Switch.bat is an optional administrator troubleshooting tool, unnecessary for normal installation.
Retain LICENSE-Magpie.txt, THIRD-PARTY-NOTICES.md, component licenses, and build-manifest.json.
