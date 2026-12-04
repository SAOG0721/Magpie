# Magpie Experimental v0.7.1

本版是继 v0.7.0 之后的体验与画质打磨更新，新增微信截图式「框选控件或区域」捕获、配置页「渲染与性能」同步与队列控制、全下拉框悬停对比卡片、截图自动复制剪贴板，并重做 DLSS NR 原生 HDR 色彩链路与多项兼容性修复。

## 功能更新

### 框选捕获与日常交互

- **「框选控件或区域」缩放（默认 `Alt+Shift+X`）**：主页激活卡片、系统托盘菜单与全局快捷键新增实时透明遮罩选区功能。鼠标悬停可自动吸附窗口内子控件与网页视频区域（例如固定 `100%` 比例的 PotPlayer 视频区、B 站 / YouTube 播放器，支持滚轮或 `Tab` 切换父子层级，避免播放器先全屏再开 VSR 导致超分效果减弱），也支持自由拖拽框选、边缘控制点与方向键微调；锁定后可在浮动确认条直接切换**效果组**与**全屏 / 窗口**模式启动缩放。
- **自定义裁剪「从屏幕选取」**：配置页「源窗口 → 自定义裁剪」新增**「从屏幕选取」**按钮，框选确认后自动换算并填入 `左 / 上 / 右 / 下` 像素裁剪值保存，方便常用播放器后续直接按普通快捷键启用。
- **全下拉框悬停对比卡片**：配置页全部下拉框与缩放内实时面板下拉框，现在**无需点开菜单，鼠标悬停即可直接弹出全选项对比卡片**（自动标记当前生效项，方便横向对比各档位区别），同时精简了配置页各项说明文案。
- **截图自动复制剪贴板**：点击工具栏截图按钮或按截图快捷键后，除保存 PNG 文件外，自动将**处理后画面**复制到系统剪贴板（点完即可直接粘贴发送）；修复双槽缓冲下连续第二次截图失效及 GDI 捕获输入图透明的问题。

### 渲染、帧同步与实时调参

- **新增「渲染与性能」分区与同步控制**：
  - **同步模式**（4 档，替代原 VRR 开关，旧配置自动保留迁移）：提供 `快速同步（不锁帧 · 推荐）`、`垂直同步（锁定刷新率）`、`关闭同步（允许撕裂）` 与 `可变刷新率（G-Sync / FreeSync）`。
  - **目标帧队列**：新增 `自动（推荐）` / `1（最低延迟）` / `2（均衡）` / `3（高帧率优先）`，灵活平衡操作响应与重负载帧率稳定性。
  - **帧传输缓冲**：新增 `双槽轮换（推荐）` 与 `单槽直通（省显存 / 兼容）`，兼顾低等待高帧率与 NVIDIA Smooth Motion 等外部驱动插帧兼容性。
  - **GPU / CPU 优先级**：支持按配置调节 **GPU 优先级**（`正常` / `高（推荐）` / `实时`）与缩放期间的 **CPU 优先级**（`正常` / `高于正常` / `高`），停止缩放后自动恢复默认。
- **缩放内「帧率与性能」实时调节**：实时参数面板整合「帧率与同步」「性能与调度」选项，内容帧率、快速同步与垂直同步切换、目标帧队列、重复帧检测、RTSS 联动限帧及 GPU / CPU 优先级均支持缩放期间**即时生效**；需重开生效的选项点击应用重启后自动保留面板位置与当前页签。

### HDR 画质优化

- **DLSS NR 与 DLSS 原生 HDR 画质升级**：重做 **DLSS NR** 在系统 HDR 下的色彩与亮度映射链路，消除天空、灯光等大面积渐变区域的高光断层、色块与偏色，完整保留广色域与高光层次（覆盖 100%、自适应分辨率、多层处理与隔帧路径）；同步优化 **DLSS SR**、**DLSS FG** 及 AMD / NVIDIA 光流在 HDR 下的表现。

### 兼容性与问题修复

- **RTSS + 补帧工具栏兼容**：修复开启 RTSS 时搭配 `XeSS FG` / `FSR3 FG` 与悬浮工具栏可能引发的冲突与闪退，并增强 `XeSS FG` 在极端负载下的卡顿自恢复能力。
- **`Print Screen` 与系统截图工具兼容**：修复缩放期间按下 `Print Screen` 键导致程序闪退的问题，并避免呼出 Windows 截图选区界面时误触发切屏自动停止缩放。
- **日常流畅度与稳定性修复**：
  - 优化画面由静止恢复运动时的光标响应，消除跨刷新率切换时的光标顿挫；
  - 修复 `VSR + VFG + TrueHDR` 组合在静止重绘、截图或调整窗口大小时的黑屏与超时问题；
  - 修复 Windows 11 24H2 及更新系统上拖拽调整 Magpie 主窗口大小时右侧出现未刷新暗色区域的问题；
  - 修复部分显卡驱动下启用 DLSS NR 提示光流初始化失败的问题（[issue #85](https://github.com/SAOG0721/Magpie/issues/85)）；
  - 修复部分场景下界面提示框与输入框右键菜单触发闪退的问题（[issue #86](https://github.com/SAOG0721/Magpie/issues/86)）。

更多搭配说明见 [内置效果说明](Built-in%20effects.md#当前分支组合与内置效果说明)、[帧同步指南](FRAME_SYNC_GUIDE.md) 与 [DLSSNR 状态与恢复](DLSSNR-TROUBLESHOOTING.md)；上一版变更见 [v0.7.0 更新说明](RELEASE_NOTES_v0.7.0-experimental.md)。

## 安装、升级与回退

首次安装与升级均使用完整主包 **`Magpie-Experimental-x64.zip`**。先备份设置并从系统托盘完全退出旧版，将压缩包完整解压到**新目录**后运行 `Magpie.exe`（请勿在压缩包内直接运行或仅覆盖单个 EXE）。

保留旧版目录和设置备份即可随时回退：完全退出当前版本，恢复设置备份后从旧目录启动。

## 附件用途

| 文件 | 用途 |
| --- | --- |
| `Magpie-Experimental-x64.zip` | 完整独立安装包，内置 310.9.16 兼容版 DLSSNR（适用于 RTX 20–50 系列）。 |
| `NGX_OTA_Switch.bat` | 可选的 NVIDIA NGX OTA 更新排错工具，需要管理员权限，`Restore default` 可还原默认。常规安装无需运行。 |

## 致谢

- 感谢 [Jackthepotatoes](https://github.com/Jackthepotatoes) 在 [issue #85](https://github.com/SAOG0721/Magpie/issues/85) 中提供详细复现日志与根因定位，协助修复部分驱动下光流引导纹理初始化失败的问题。
- 感谢 [459433771-spec](https://github.com/459433771-spec) 在 [issue #86](https://github.com/SAOG0721/Magpie/issues/86) 中反馈并提供线索，协助修复界面提示框生命周期引发的闪退问题。
- 感谢社区用户在内测期间提供的 DLSS NR 原生 HDR 实景排查报告与双槽帧传输性能反馈。

---

# Magpie Experimental v0.7.1 User Guide

This refinement update after v0.7.0 introduces WeChat-style **Select control or region** capture, a new **Rendering & Performance** profile section with sync and queue controls, hover comparison cards for all dropdowns, automatic clipboard copying for screenshots, a reworked DLSS NR native HDR color pipeline, and broad compatibility fixes.

## Feature updates

### Region picker and everyday usability

- **"Select control or region" scaling (default `Alt+Shift+X`)**: Adds a live transparent selection overlay accessible from Home, the system tray, and a global shortcut. Hover to snap automatically to child controls or web video players (such as PotPlayer at `100%` scale or Bilibili / YouTube players; use the mouse wheel or `Tab` to switch hierarchy levels—avoiding the quality loss from fullscreening a player before VSR), or drag freely and fine-tune with edge handles and arrow keys. After locking, choose the **effect group** and **Fullscreen / Windowed** mode right on the floating confirmation bar.
- **"Pick from screen" for custom cropping**: Adds a **Pick from screen** button under **Profile → Source Window → Custom cropping** that converts your selection directly into saved `Left / Top / Right / Bottom` pixel insets for regular hotkey use.
- **Hover comparison cards on dropdowns**: Hovering over any closed dropdown in **Profiles** or the live parameter overlay now opens a **side-by-side comparison card** for all options (highlighting the active choice) without needing to open the menu first, alongside cleaner, shorter profile descriptions.
- **Auto-copy screenshots to clipboard**: Clicking the toolbar screenshot button or pressing the screenshot shortcut now saves the PNG and automatically copies the **processed output** to the Windows clipboard for instant pasting; also fixes consecutive second screenshots under dual-slot buffering and transparent input PNGs under GDI capture.

### Rendering, sync, and live tuning

- **New "Rendering & Performance" section and sync controls**:
  - **Sync mode** (4 options replacing the legacy VRR toggle, migrating existing settings automatically): **Fast sync (Uncapped · Recommended)**, **VSync (Lock to refresh rate)**, **Sync off (Allow tearing)**, and **Variable refresh rate (G-Sync / FreeSync)**.
  - **Target frame queue**: Choose **Auto (Recommended)**, **1 (Lowest latency)**, **2 (Balanced)**, or **3 (High FPS priority)** to trade off responsiveness against frame-rate smoothness under heavy load.
  - **Frame transfer buffer**: Switch between **Dual-slot swap (Recommended)** for lower wait and higher throughput and **Single-slot direct (Low VRAM / Compatible)** for better compatibility with external driver frame generators such as NVIDIA Smooth Motion.
  - **GPU & CPU priority**: Configure per-profile **GPU priority** (**Normal** / **High (Recommended)** / **Realtime**) and active-scaling **CPU priority** (**Normal** / **Above normal** / **High**), restoring automatically when scaling stops.
- **Live "Frame Rate & Performance" controls**: Reorganizes the live overlay tab into **Frame Rate & Sync** and **Performance & Scheduling**. Content rate, Fast sync ↔ VSync switching, target frame queue, duplicate detection, RTSS rate sync, and GPU/CPU priority apply **live** without stopping scaling; options requiring a restart now preserve overlay position and active tab after restarting.

### HDR quality improvements

- **Improved native HDR quality for DLSS NR and DLSS**: Reworked the **DLSS NR** native HDR color and luminance pipeline to eliminate highlight banding, color blocks, and color shifts on skies, lights, and smooth gradients while preserving wide-gamut colors and highlight detail across 100%, adaptive resolution, Multi-Pass, and alternating-frame modes; also improved HDR handling for **DLSS SR**, **DLSS FG**, and AMD / NVIDIA optical flow.

### Compatibility and bug fixes

- **RTSS + Frame Generation overlay compatibility**: Resolved crashes and conflicts when using RTSS alongside `XeSS FG` / `FSR3 FG` and the floating toolbar, and improved `XeSS FG` stall recovery under extreme load.
- **`Print Screen` and Windows Snipping Tool fixes**: Fixed crashes when pressing `Print Screen` while scaling, and prevented Windows Snipping Tool selection overlays from accidentally stopping scaling when auto-stop on task switch is enabled.
- **Everyday smoothness and crash fixes**:
  - Improved cursor responsiveness when waking from static frames, eliminating cursor stutter across refresh transitions;
  - Fixed black screens and resize timeouts on `VSR + VFG + TrueHDR` chains during static redraws, screenshots, or window resizes;
  - Fixed unrefreshed dark bands on the right side of the Magpie main window when dragging to resize on Windows 11 24H2 and newer;
  - Fixed optical-flow guidance initialization errors when starting DLSS NR on certain GPU drivers ([issue #85](https://github.com/SAOG0721/Magpie/issues/85));
  - Fixed UI crashes triggered by tooltip lifecycles and text-box context menus ([issue #86](https://github.com/SAOG0721/Magpie/issues/86)).

For setup details see [Built-in effects.md](Built-in%20effects.md#current-branch-setup), [FRAME_SYNC_GUIDE.md](FRAME_SYNC_GUIDE.md), and [DLSSNR-TROUBLESHOOTING.md](DLSSNR-TROUBLESHOOTING.md); for previous changes see the [v0.7.0 release notes](RELEASE_NOTES_v0.7.0-experimental.md).

## Installation, upgrades and rollback

Use the full **`Magpie-Experimental-x64.zip`** package for fresh installs and upgrades. Back up your settings, fully exit the previous version from the system tray, extract the entire ZIP into a **new folder**, and run `Magpie.exe` (do not run directly from inside the archive or overwrite only the executable).

Keep your previous program folder and settings backup to roll back at any time: fully exit this version, restore your backup settings, and launch from the older folder.

## Assets

| File | Purpose |
| --- | --- |
| `Magpie-Experimental-x64.zip` | Complete standalone package bundling the 310.9.16 compatibility DLSSNR (for RTX 20–50 series). |
| `NGX_OTA_Switch.bat` | Optional NVIDIA NGX OTA troubleshooting script requiring administrator privileges (`Restore default` restores defaults). Not needed for normal installation. |

## Acknowledgments

- Thanks to [Jackthepotatoes](https://github.com/Jackthepotatoes) for reporting and diagnosing the optical-flow guidance texture UAV failure in [issue #85](https://github.com/SAOG0721/Magpie/issues/85).
- Thanks to [459433771-spec](https://github.com/459433771-spec) for reporting and providing crash clues for the XAML tooltip lifecycle crash in [issue #86](https://github.com/SAOG0721/Magpie/issues/86).
- Thanks to community testers for sharing DLSS NR native HDR investigation reports and dual-slot frame-transfer performance feedback during beta testing.
