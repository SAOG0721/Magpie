# Magpie Experimental v0.7.0

本版是继 v0.6.14 之后的大版本更新，带来更顺手的捕获与界面体验、焕新的悬浮工具栏与性能面板、AMD 光流「高质量」档位、完整的原生 HDR 支持，以及全面的性能优化与问题修复。

## 功能更新

### 界面与易用性

- **主页「选择捕获源」**：不用再切窗口抢按快捷键，在主页即可直接选择**窗口**或**整块显示器**开启缩放（支持同屏覆盖、画面预览与全屏／窗口化选择）。
- **页面布局更清晰**：全局开关与 RTSS 状态统一收入**「设置」**页；窗口、显示、光标与帧同步归入各**应用配置**（旧设置自动保留），并支持一键跳转到当前效果组。
- **9 组开箱即用预设**：内置面向视频、2D / GalGame、番剧、3D 游戏、补帧、复古 CRT 与调色的 **9 组默认预设**，清晰标注适用显卡。
- **更好用的效果选择器与引导**：添加效果器支持连续多选、标注 `推荐` / `原生 HDR` / `仅 SDR` 标签并补全简繁英三语说明；启动与切换效果时显示加载进度，报错提示改为清晰的分步处理建议（支持一键**「重启 Magpie」**）。

### 工具栏、实时调参与性能面板

- **新版悬浮工具栏**：采用更清爽的半透明圆角外观，实时显示 **GPU 占用率**与原图对比状态；**3D 游戏模式**下现在也能用快捷键随时唤出和关闭工具栏。
- **边看边切效果组**：缩放期间可在实时参数面板顶部**直接切换其他效果组**，支持调节面板透明度，并重新整理了 **DLSS NR**、**OKLab** 与帧率刷新面板的排版。
- **新版性能分析器**：新增显卡**使用率、功耗、温度**显示与各效果耗时占比条，区分真实帧率与补帧帧率；支持**精简模式**与**鼠标穿透锁定**（右键工具栏性能按钮开启），并在显卡满载掉帧时给出锁帧提示。

### 效果器、光流与 HDR

- **AMD 光流新增「高质量」档位**：明显减轻建筑边缘、规则网格等画面的块状伪影与扭曲；同时统一了 NVIDIA 光流的 5 档名称。
- **原生 HDR 大幅扩展**：**DLSS NR** 的全套参数（自适应分辨率、残差细节、多层处理、抗闪烁）及 **20 余款常用滤镜**、`FSR3 FG` 现已全部支持原生 HDR。开启 Windows HDR 时，不支持 HDR 的滤镜可一键**「自动包裹 HDR 兼容层」**，`HDR → SDR` / `SDR → HDR` 支持实时调参，**TrueHDR** 峰值亮度上限提升至 **4000 尼特**。
- **DLSS NR / XeSS FG / DLSS FG 调优**：优化新建 DLSS NR 的默认参数开箱即用；修复 **XeSS FG**（尤其搭配 DLSS NR 或多倍插帧时）的画面卡顿与节奏不稳，新建默认光流改为「无」（可随时切回 AMD / NVIDIA 光流）；优化 **DLSS FG** 默认光流稳定性。

### 性能优化与问题修复

- **大幅提速与低空转开销**：全面降低 **NVIDIA VFX（VSR / Upscale / VFG）**、**DLSS NR**、光流及常用缩放锐化滤镜的显卡开销，工具栏自动隐藏时后台零空转（*RTX 5070 Ti · 2560×1440 满载游戏实测参考：`VSR` 帧率提升约 10%，重负载组合 1% Low 提升约 15%–37%，实际因配置而异*）。
- **VRR（可变刷新率）修复**：修复开启 VRR 时部分 DX12 游戏黑屏，以及高刷 G-Sync 屏幕在跟随源模式下的周期性掉帧卡顿（*同环境实测捕获帧率恢复约 17%–29%*）。
- **日常体验与兼容性修复**：
  - 多显示器或未遮挡全屏缩放时，**Alt+Tab 切屏不再冻结画面**（仍可按需开启切屏自动停用）。
  - 修复 GTX 1080 Ti 等显卡开启 FSR 3 / XeSS / XeSS FG 崩溃的问题（[issue #69](https://github.com/SAOG0721/Magpie/issues/69)）。
  - 修复 Windows 非管理员账户启动时反复弹出 UAC 且设置不生效的问题（[issue #84](https://github.com/SAOG0721/Magpie/issues/84)）。
  - 修复显示器捕获卡顿及停止缩放时的 RTSS 恢复问题。

更多搭配说明见 [内置效果说明](Built-in%20effects.md#当前分支组合与内置效果说明)、[帧同步指南](FRAME_SYNC_GUIDE.md) 与 [DLSSNR 状态与恢复](DLSSNR-TROUBLESHOOTING.md)；上一版变更见 [v0.6.14 更新说明](RELEASE_NOTES_v0.6.14-experimental.md)。

## 安装、升级与回退

首次安装与升级均使用完整主包 **`Magpie-Experimental-x64.zip`**。先备份设置并从系统托盘完全退出旧版，将压缩包完整解压到**新目录**后运行 `Magpie.exe`（请勿在压缩包内直接运行或仅覆盖单个 EXE）。

保留旧版目录和设置备份即可随时回退：完全退出当前版本，恢复设置备份后从旧目录启动。

## 附件用途

| 文件 | 用途 |
| --- | --- |
| `Magpie-Experimental-x64.zip` | 完整独立安装包，内置 310.9.16 兼容版 DLSSNR（适用于 RTX 20–50 系列）。自本版起不再另行提供 `DLSSNR-DLL-Options.zip`。 |
| `NGX_OTA_Switch.bat` | 可选的 NVIDIA NGX OTA 更新排错工具，需要管理员权限，`Restore default` 可还原默认。常规安装无需运行。 |

## 致谢

- 感谢 [elefterian](https://github.com/elefterian) 在 [Veyra issue #391](https://github.com/Likely7/Veyra-NRVideo/issues/391#issuecomment-7229480680) 中开源分享的 AMD 光流运动细化方案（GPL-3.0），本版 AMD 光流「高质量」档位基于该方案移植适配。
- 感谢社区成员 **汝家池塘多佩奇** 提交 XeSS FG 帧节奏修复方案。
- 感谢 [FranTesla](https://github.com/FranTesla) 在 [issue #69](https://github.com/SAOG0721/Magpie/issues/69) 中提供日志，协助定位并修复 GTX 1080 Ti 运行 FSR 3 / XeSS / XeSS FG 的崩溃问题。
- 感谢 [g0gOg0](https://github.com/g0gOg0) 在 [issue #84](https://github.com/SAOG0721/Magpie/issues/84) 中反馈非管理员账户循环触发 UAC 的问题并分享临时规避思路。

---

# Magpie Experimental v0.7.0 User Guide

This major update after v0.6.14 brings a smoother capture workflow and cleaner UI layout, a refreshed floating toolbar and profiler, the AMD Optical Flow **Higher Quality** tier, full native HDR support, and broad performance and bug fixes.

## Feature updates

### Interface and usability

- **Home "Capture source" picker**: Pick any **window** or **entire display** right from Home without switching focus to press a hotkey (supports same-display overlay, live preview, and Fullscreen / Windowed launch selection).
- **Cleaner Settings & Profile layout**: Global switches and RTSS status now live under **Settings**, while window, display, cursor, and frame-sync options are grouped under **Default / App Profiles** (existing settings carry over automatically), with a one-click jump to the active effect group.
- **9 ready-to-use presets**: Built-in default presets for Video, 2D / GalGame, Anime, 3D Games, Frame Generation, Retro CRT, and Color Grading, clearly labeled with recommended GPUs.
- **Improved Effect Picker & guidance**: Supports adding multiple effects in one go, shows `Recommended` / `Native HDR` / `SDR Only` badges, and completes Simplified Chinese / Traditional Chinese / English descriptions; adds live loading progress and clearer step-by-step error recovery (including a one-click **Restart Magpie** button).

### Toolbar, live tuning, and profiler

- **Refreshed floating toolbar**: Cleaner translucent rounded look showing live **GPU usage** and Comparison state; **3D Game Mode** now lets you summon and dismiss the toolbar anytime via shortcut.
- **Switch effect groups live**: Switch to another effect group right from the live parameter overlay header without stopping scaling, adjust panel opacity, and enjoy cleaner **DLSS NR**, **OKLab**, and Frame Refresh layouts.
- **Upgraded Profiler**: Adds GPU **usage, power, and temperature** readouts plus per-effect timing bars, separating real FPS from frame-generated FPS; supports **Compact mode**, **Click-through lock** (right-click the toolbar Profiler button), and frame-cap tips when GPU load is maxed out.

### Effects, optical flow, and HDR

- **New AMD Optical Flow "Higher Quality" tier**: Noticeably reduces blocky stepping and warped edges on building facades and regular patterns; also unifies the 5 NVIDIA Optical Flow quality labels.
- **Broad native HDR support**: All **DLSS NR** controls (adaptive resolution, residual detail, Multi-Pass, anti-flicker), **20+ common built-in filters**, and `FSR3 FG` now work natively in HDR. When Windows HDR is on, SDR-only filters can be wrapped in one click via **Auto-wrap with HDR compatibility layers**, `HDR → SDR` / `SDR → HDR` tune **live**, and **TrueHDR** peak brightness goes up to **4000 nits**.
- **DLSS NR / XeSS FG / DLSS FG tuning**: Tuned default parameters for newly added DLSS NR entries to work well out of the box; fixed **XeSS FG** stutter and uneven pacing (especially when paired with DLSS NR or multi-frame generation) and changed its default Optical Flow to **None** (switchable anytime to AMD or NVIDIA optical flow); improved default **DLSS FG** optical-flow stability.

### Performance and bug fixes

- **Faster rendering & near-zero idle cost**: Significantly reduced GPU overhead across **NVIDIA VFX (VSR / Upscale / VFG)**, **DLSS NR**, optical flow, and common scaling/sharpening filters, with zero background polling or empty draws while the toolbar is auto-hidden (*reference on RTX 5070 Ti at 2560×1440 in a GPU-bound game: ~10% higher `VSR` FPS and ~15%–37% higher 1% Low FPS on heavy chains; actual results vary by hardware*).
- **VRR fixes**: Fixed black screens on some DX12 games with VRR enabled, and resolved periodic frame drops on high-refresh G-Sync displays in Follow-Source mode (*~17%–29% higher captured FPS in the same setup*).
- **Everyday experience & compatibility fixes**:
  - **No Alt+Tab freeze** on multi-monitor or unoccluded fullscreen scaling (opt-in auto-stop on task switch remains available).
  - Fixed crashes when starting FSR 3, XeSS, or XeSS FG on GPUs such as GTX 1080 Ti ([issue #69](https://github.com/SAOG0721/Magpie/issues/69)).
  - Fixed repeated UAC prompts and settings not taking effect on standard (non-admin) Windows accounts ([issue #84](https://github.com/SAOG0721/Magpie/issues/84)).
  - Fixed display-capture stutter and RTSS profile restoration when stopping scaling.

For setup details see [Built-in effects.md](Built-in%20effects.md#current-branch-setup), [FRAME_SYNC_GUIDE.md](FRAME_SYNC_GUIDE.md), and [DLSSNR-TROUBLESHOOTING.md](DLSSNR-TROUBLESHOOTING.md); for previous changes see the [v0.6.14 release notes](RELEASE_NOTES_v0.6.14-experimental.md).

## Installation, upgrades and rollback

Use the full **`Magpie-Experimental-x64.zip`** package for fresh installs and upgrades. Back up your settings, fully exit the previous version from the system tray, extract the entire ZIP into a **new folder**, and run `Magpie.exe` (do not run directly from inside the archive or overwrite only the executable).

Keep your previous program folder and settings backup to roll back at any time: fully exit this version, restore your backup settings, and launch from the older folder.

## Assets

| File | Purpose |
| --- | --- |
| `Magpie-Experimental-x64.zip` | Complete standalone package bundling the 310.9.16 compatibility DLSSNR (for RTX 20–50 series). Starting with this release, `DLSSNR-DLL-Options.zip` is no longer distributed separately. |
| `NGX_OTA_Switch.bat` | Optional NVIDIA NGX OTA troubleshooting script requiring administrator privileges (`Restore default` restores defaults). Not needed for normal installation. |

## Acknowledgments

- Thanks to [elefterian](https://github.com/elefterian) for sharing the open-source AMD optical-flow motion refinement patch (GPL-3.0) in [Veyra issue #391](https://github.com/Likely7/Veyra-NRVideo/issues/391#issuecomment-7229480680), adapted for Magpie's AMD Optical Flow **Higher Quality** tier.
- Thanks to community contributor **汝家池塘多佩奇** for contributing the XeSS FG frame-pacing fix.
- Thanks to [FranTesla](https://github.com/FranTesla) for reporting and providing logs in [issue #69](https://github.com/SAOG0721/Magpie/issues/69) to fix the GTX 1080 Ti crash across FSR 3, XeSS, and XeSS FG.
- Thanks to [g0gOg0](https://github.com/g0gOg0) for reporting the standard Windows account UAC loop in [issue #84](https://github.com/SAOG0721/Magpie/issues/84) and sharing a workaround.
