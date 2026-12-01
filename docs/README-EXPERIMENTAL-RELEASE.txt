Magpie Experimental v0.7.0 x64

安装或升级
备份设置并从托盘完全退出旧版 Magpie，将完整 Magpie-Experimental-x64.zip 解压到新目录，再运行 Magpie.exe。
普通配置：%LOCALAPPDATA%\Magpie\config\v4e\config.json。
便携配置：程序目录内的 config\v4e\config.json。
保留旧程序目录与升级前的设置备份。回退前完全退出当前版本，恢复原设置后从旧版目录运行。

使用要点
主页新增「选择捕获源」中心，可直接搜索、预览并一键启用指定窗口或整块显示器捕获（Windows 10 20H1+ 支持原屏覆盖）；倒计时与窗口捕获均支持选择全屏或窗口化模式。
缩放期间可在实时参数面板顶部直接切换效果组，支持调节面板透明度与按 Ctrl＋滚轮缩放（50%–200%）；性能分析器新增 GPU 使用率／功耗／温度、帧预算条、光流耗时色段、精简 HUD 与鼠标穿透锁定。
3D 游戏模式支持通过快捷键唤出和退出工具栏（禁用边缘悬停防误触）。
新增 AMD 光流「高质量」档位；DLSSNR 现已支持全功能原生 HDR，20+ 款常用着色器与 FSR3 FG 支持原生 HDR，开启 Windows HDR 时效果组页支持一键「自动包裹 HDR 兼容层」。
TrueHDR 峰值亮度上限扩展至 4000 尼特；新建 XeSS FG 默认光流为「无」（可按需切回 AMD／NVIDIA 光流）。
全局设置与 RTSS 接管统一在「设置」页管理；VRR 默认关闭，保持 Graphics Capture 并内置跟随源智能捕获桥接。更改结构类效果参数或捕获／帧同步／VRR 设置后需重新开始缩放。

完整更新、适用条件与限制见 RELEASE-NOTES.md；刷新设置见 FRAME_SYNC_GUIDE.md。
主包内置 310.9.16 兼容版 DLSSNR（适用于 RTX 20–50 系列），本版起不再另行提供 DLSSNR-DLL-Options.zip。NGX_OTA_Switch.bat 为可选管理员排错工具，常规安装无需运行。
保留 LICENSE-Magpie.txt、THIRD-PARTY-NOTICES.md、组件许可证及 build-manifest.json。

English

Install or upgrade
Back up settings and fully exit the previous Magpie version from the tray. Extract the complete Magpie-Experimental-x64.zip into a new folder, then run Magpie.exe.
Normal settings: %LOCALAPPDATA%\Magpie\config\v4e\config.json.
Portable settings: config\v4e\config.json under the program folder.
Keep the previous program folder and a pre-upgrade settings backup. Before rolling back, fully exit the current version, restore the previous settings, and run Magpie from the older folder.

Essentials
Home includes a Capture Source picker to search, preview, and start scaling for a specific window or full display (Windows 10 20H1+ supports Same-display overlay); both window capture and the countdown timer let you choose Fullscreen or Windowed mode.
Switch effect groups live from the parameter overlay header while scaling, adjust overlay opacity, or hold Ctrl and scroll to zoom (50%–200%). The Profiler adds GPU usage/power/temperature telemetry, a frame-budget bar, optical-flow timing segments, Compact HUD, and click-through lock.
3D Game Mode supports summoning and dismissing the overlay toolbar via shortcut while disabling edge-hover activation.
Adds the AMD Optical Flow Higher Quality tier, full native HDR DLSSNR, 20+ native HDR shaders plus FSR3 FG HDR, and one-click Auto-wrap with HDR compatibility layers when Windows HDR is enabled.
Nvidia VFX TrueHDR peak brightness extends up to 4000 nits; new XeSS FG entries default Optical Flow to None (switchable to AMD or NVIDIA optical flow).
Global options and RTSS management live under Settings; VRR defaults to Off, stays on Graphics Capture, and includes Follow-Source VRR capture-bridge refresh. Restart scaling after changing structural effect parameters or capture, frame-sync, or VRR settings.

See RELEASE-NOTES.md for complete changes, requirements, and limitations, and FRAME_SYNC_GUIDE.md for refresh controls.
The main package bundles the 310.9.16 compatibility DLSSNR (for RTX 20–50 series); DLSSNR-DLL-Options.zip is no longer distributed separately. NGX_OTA_Switch.bat is an optional administrator troubleshooting tool, unnecessary for normal installation.
Retain LICENSE-Magpie.txt, THIRD-PARTY-NOTICES.md, component licenses, and build-manifest.json.
