# Magpie Experimental v0.7.2

本版是继 v0.7.1 之后的跨厂商能力与基础体验重大更新，首次引入自研跨厂商光流引擎**「层流 OF」（[Project Laminar](https://github.com/SAOG0721/Laminar) v0.5.0）**与跨厂商开源补帧 **`FrayxelFG`（v0.8.3）及自适应目标帧率调度**，新增 **AMD RDNA3 / 3.5 / 4 显卡 DLSS NR 实验性适配**与防崩溃加固，重构 **AMD / Intel GPU 占用率与功耗监测并统一瓦特（`W`）主显示**，同时融合优化启动加载卡片与「缩放已开始」提示，并升级默认 GPU 优先级与多项稳定性修复。

## 功能更新

### 自研跨厂商光流「层流 OF」（Project Laminar v0.5.0）

- **纯 D3D11 SM 5.0 跨厂商计算光流**：基于独立开源的 [Project Laminar](https://github.com/SAOG0721/Laminar)（MPL-2.0），无需 NVIDIA 硬件光流引擎，**NVIDIA / AMD / Intel 显卡通用**。新增两套光流求解器选项，全面覆盖 **11 个**光流消费效果器（`DLSS SR`、`DLSS FG`、`DLSS NR`、`FSR 2/3/4`、`FSR 3 FG`、`XeSS SR`、`XeSS FG` 及运动向量／置信度诊断效果器）：
  - **`层流 OF DIS++ (自研)`**：主打综合速度与质量均衡；
  - **`层流 OF CPM-LK (自研)`**：侧重高速大位移与锐利边缘追踪；
  - 统一提供 **`性能 / 均衡 / 质量`** 三档质量（默认 `质量`），修改光流方式或质量后重启缩放生效。
- **精简 AMD 光流档位**：移除此前体验不佳的 AMD 光流「高质量」后处理细化选项，AMD 光流收敛为 **`性能 / 质量`** 两档；旧配置中曾选用的「高质量」会自动迁移至「质量」，无需手动修改配置文件。

### 全新 `FrayxelFG`（v0.8.3）跨厂商补帧与自适应插帧调度

- **跨厂商纯计算着色器双向光流补帧**：集成 MIT 协议上游 [Frayxel-Frame-Generation](https://github.com/shiquc/Frayxel-Frame-Generation) **v0.8.3**，任意支持 D3D11 SM 5.0 的 **NVIDIA / AMD / Intel** 显卡均可使用，无需 Tensor Core、外部光流或额外模型文件；原生支持 **SDR** 与 **HDR**（线性 scRGB `R16G16B16A16_FLOAT`），内置 GPU 场景切换检测，原生继承 Magpie 的同步模式、VRR、硬件／软件光标、浮窗对比与失败自动回退真实帧（`MP-032` / `MP-036`）。
- **双补帧模式（固定倍率 + 自适应目标帧率）**：
  - **固定倍率**：支持 **`2× / 3× / 4×`**（默认 `2×`），适合源帧率稳定锁帧的场景（修改模式或倍率需重启缩放）；
  - **自适应目标帧率（Adaptive FG）**：面向帧率波动较大的游戏，内容帧率可保持**跟随源窗口**，由连续相位时间网格调度器动态生成 **`0–5`** 个中间帧；源帧率达到目标时自动平滑直通（带 `98% / 94%` 滞回与零预热历史保持）。支持两种目标来源（均**实时生效**）：
    - **按显示器刷新率比例**（`50%–100%`，默认 `100%`；**G-Sync / FreeSync / VRR 用户建议设为 `90%–95%`**，留出刷新率余量以避免触顶引入 VSync 延迟）；
    - **自定义目标帧率**（`30–360 FPS`，默认 `120 FPS`；非撕裂同步模式下自动贴合显示器刷新率上限）。
- **三档质量预设与能力状态面板**：提供 **`标准`**、**`均衡`（默认推荐）**、**`性能`** 三档预设，效果参数页与实时浮窗同步展示全分辨率光流、FP16 细层亮度、遮挡边缘保护、彩色 HUD 保护与大范围平移保护 5 项只读能力状态；三档均支持原生 HDR（SDR 下均衡与性能档采用精简细层亮度提速，HDR 下自动切换完整 FP16 亮度）。详见 [FrayxelFG 说明](experimental/effects/FRAYXELFG.md)。

### AMD RDNA3 / 3.5 / 4 显卡 DLSS NR 实验性适配与稳定性修复

- **外置无权重 AMD DLSS NR Preview 运行时**：主发布包在 `dlssnr-amd\` 目录内置基于 MIT 协议的 AMD DLSSNR Preview 运行时，支持 **AMD RDNA4** 及实验性 **RDNA3 / 3.5** 显卡（对 NVIDIA 显卡零加载、零影响；RDNA2 及更早架构暂不支持）。
  - **使用方式**：在配置页**「性能 → 渲染显卡」**中选中 AMD 显卡，并将 DLSSNR 的光流方式设为 **层流 OF**、**AMD 光流** 或 **无**；
  - **首次运行自动提取权重**：首次在 AMD 显卡启用 DLSSNR 时，自动从随包附带的 `nvngx_dlssnr.dll` 中校验并提取 `CC_SMALL_FP8.bin`（约 108.6 MiB）至可写缓存目录 `%LOCALAPPDATA%\Magpie\dlssnr-amd\models\`，无需额外下载大文件，也不要求程序目录可写。
- **停止缩放 / 窗口改尺寸防崩溃加固**：针对外部 AMD 运行时在进程级 D3D12 COM 虚表挂载钩子且不卸载的问题，在进程内安全钉固该运行时 DLL，根治停止缩放或窗口改尺寸重建时卸载模块引发的闪退；同步更新 20 种语言的渲染显卡错误诊断指引与 [DLSSNR 状态与恢复](DLSSNR-TROUBLESHOOTING.md)。

### AMD / Intel GPU 占用率与功耗监测修复与瓦特主显示

- **根治 A/I 卡遥测异常**：修复旧版 WDDM `D3DKMT` 统计在 AMD / Intel 显卡上导致 GPU 占用率恒为 `0%`、以及功耗错将 TDP 百分比当作瓦特显示的问题。
- **新增原生用户态多厂商遥测后端**：
  - **AMD ADLX**：动态调用驱动自带 `amdadlx64.dll`（需 AMD Adrenalin `>= 22.5.1`）读取真实 GPU 占用、温度与功耗；
  - **Intel IGCL**：动态调用驱动自带 `ControlLib.dll` 支持 Intel Arc 独显与新款核显的原生遥测；
  - **NVIDIA NVML 精确匹配**：升级为 **PCI BDF** 精确匹配渲染显卡，避免多卡环境下设备错配。
- **功耗统一为主显示瓦特（`W`）**：性能分析器（Profiler）、精简 HUD 与顶栏 GPU 指示胶囊统一主显示真实瓦特（`< 10W` 保留一位小数），已知功耗上限时同步展示进度条警示色并在悬停提示中显示 `当前瓦特 / 功耗上限 (%)`。

### 启动加载卡片与「缩放已开始」提示融合优化

- **阶段门控延迟显示与单卡片原地融合**：引入阶段门控延迟显示策略（常规重阶段 `350ms`、呈现兜底 `1200ms`），轻量效果快启零闪烁；耗时初始化完成后，加载卡片原地平滑变形过渡为**「缩放已开始」**提示，消除两条独立浮窗叠放或跳动（同时保留会话内参数重启提示）。
- **捕获排除与新阶段提示**：为启动加载／开始提示浮窗补齐 Windows 10 20H1+ 的 `WDA_EXCLUDEFROMCAPTURE` 属性，避免被屏幕捕获意外录进画面；补齐**层流 OF**与 **FrayxelFG** 启动阶段进度文案。

### 其他调度与稳定性修复

- **GPU 优先级默认升级为「实时（推荐）」**：新配置默认启用 **`实时（推荐）`** GPU 优先级（管理员权限不足时自动回落至 `高`），已有配置中仍为 `高` 的方案自动升级至 `实时`（手动设为 `正常` 的保持不变），缓解高负载游戏抢占 GPU 导致的缩放／补帧掉帧。
- **软件补帧帧队列与非 NVIDIA 设备初始化优化**：将低延迟默认帧队列策略扩展覆盖至所有软件补帧后端（含 `FrayxelFG`），非 NVIDIA 渲染显卡跳过不必要的 CUDA / sm86 代理准备。
- **主窗口位置与尺寸持久化修复**：修复主窗口在初始化定位尚未完成或关闭销毁前 `WS_VISIBLE` 已清除时误覆写已保存窗口位置与尺寸的问题。
- **光流初始化错误诊断映射修复（MP-014 精确分流）**：重构 Frame Guidance 初始化失败分类逻辑，修复光流设为「无」但零资源初始化失败、或缺少对应光流提供器时报错归类不准确的问题。

更多搭配说明见 [内置效果说明](Built-in%20effects.md#当前分支组合与内置效果说明)、[帧同步指南](FRAME_SYNC_GUIDE.md)、[FrayxelFG 说明](experimental/effects/FRAYXELFG.md) 与 [DLSSNR 状态与恢复](DLSSNR-TROUBLESHOOTING.md)；上一版变更见 [v0.7.1 更新说明](RELEASE_NOTES_v0.7.1-experimental.md)。

## 安装、升级与回退

首次安装与升级均使用完整主包 **`Magpie-Experimental-x64.zip`**。先备份设置并从系统托盘完全退出旧版，将压缩包完整解压到**新目录**后运行 `Magpie.exe`（请勿在压缩包内直接运行或仅覆盖单个 EXE）。

保留旧版目录和设置备份即可随时回退：完全退出当前版本，恢复设置备份后从旧目录启动。

## 附件用途

| 文件 | 用途 |
| --- | --- |
| `Magpie-Experimental-x64.zip` | 完整独立安装包，内置 310.9.16 兼容版 DLSSNR（支持 RTX 20–50 系列）、无权重 AMD DLSSNR Preview 运行时（`dlssnr-amd\`）、`FrayxelFG` v0.8.3 与层流 OF v0.5.0。 |
| `NGX_OTA_Switch.bat` | 可选的 NVIDIA NGX OTA 更新排错工具，需要管理员权限，`Restore default` 可还原默认。常规安装无需运行。 |

## 致谢

- 感谢 [shiquc/Frayxel-Frame-Generation](https://github.com/shiquc/Frayxel-Frame-Generation) 开源提供高质量跨厂商计算着色器补帧引擎，使 Magpie 得以零修改集成 `FrayxelFG` v0.8.3。
- 感谢社区内测用户在 v0.7.2 测试阶段提供的 AMD RDNA3/4 DLSS NR 实机验证、层流光流画质对比以及 AMD / Intel 显卡遥测与自适应补帧反馈。

---

# Magpie Experimental v0.7.2 User Guide

This major cross-vendor and usability update after v0.7.1 debuts our in-house cross-vendor optical flow engine **Laminar OF ([Project Laminar](https://github.com/SAOG0721/Laminar) v0.5.0)**, cross-vendor **`FrayxelFG` (v0.8.3)** with **Adaptive Target-FPS Frame Generation**, experimental **AMD RDNA3 / 3.5 / 4 DLSS NR** support with crash hardening, rebuilt **AMD / Intel GPU usage & power telemetry with primary Watt (`W`) readout**, a unified phase-gated startup/started notification card, and key scheduling and reliability fixes.

## Feature updates

### In-house cross-vendor optical flow: Laminar OF (Project Laminar v0.5.0)

- **Pure D3D11 SM 5.0 cross-vendor compute optical flow**: Powered by our open-source [Project Laminar](https://github.com/SAOG0721/Laminar) (MPL-2.0), working across **NVIDIA, AMD, and Intel** GPUs without proprietary optical-flow hardware. Adds two solver choices across all **11** optical-flow consumers (`DLSS SR`, `DLSS FG`, `DLSS NR`, `FSR 2/3/4`, `FSR 3 FG`, `XeSS SR`, `XeSS FG`, and the motion/confidence diagnostic effects):
  - **`Laminar OF DIS++ (In-house)`**: Balanced all-round speed and accuracy;
  - **`Laminar OF CPM-LK (In-house)`**: Tailored for fast large-displacement motion and crisp edges;
  - Offers **`Performance / Balanced / Quality`** tiers (default: `Quality`). Changing optical-flow method or quality requires restarting scaling.
- **Streamlined AMD Optical Flow tiers**: Removed the underperforming AMD Optical Flow **Higher Quality** refinement tier so AMDOF now offers **`Performance / Quality`**; existing configs using **Higher Quality** migrate automatically to **Quality**.

### New `FrayxelFG` (v0.8.3) cross-vendor Frame Generation & Adaptive FG

- **Vendor-agnostic D3D11 compute bidirectional-flow FG**: Integrates MIT-licensed upstream [Frayxel-Frame-Generation](https://github.com/shiquc/Frayxel-Frame-Generation) **v0.8.3**, running on any D3D11 SM 5.0 **NVIDIA, AMD, or Intel** GPU with no Tensor Cores, external optical flow, or external model files. Natively supports both **SDR** and **HDR** (linear scRGB `R16G16B16A16_FLOAT`), includes GPU scene-cut detection, and inherits Magpie's sync modes, VRR, hardware/software cursor, overlay comparison, and graceful fallback to real frames (`MP-032` / `MP-036`).
- **Dual modes (Fixed multiplier + Adaptive target FPS)**:
  - **Fixed multiplier**: **`2× / 3× / 4×`** (default `2×`) for stably capped games (changing mode or multiplier requires restarting scaling);
  - **Adaptive target FPS**: Designed for games with fluctuating frame rates—leave Content rate on **Follow source** while the continuous phase-grid scheduler dynamically inserts **`0–5`** intermediate frames and passes through smoothly when the source meets the target (`98% / 94%` hysteresis with zero-warmup history retention). Supports two live-applied target sources:
    - **Display refresh rate ratio** (`50%–100%`, default `100%`; **90%–95% recommended for G-Sync / FreeSync / VRR** to stay beneath the refresh ceiling and avoid VSync latency);
    - **Custom target FPS** (`30–360 FPS`, default `120 FPS`; automatically clamped to monitor refresh under non-tearing sync modes).
- **Three quality presets & live capability matrix**: Choose **`Standard`**, **`Balanced` (Recommended default)**, or **`Performance`**, with a read-only 5-capability breakdown (full-res flow, FP16 fine luma, occlusion-edge guard, colored HUD protection, and wide-motion pan guard) shown in Profiles and the live overlay. All three presets support native HDR (Balanced/Performance use compact fine luma in SDR for higher speed and switch automatically to full FP16 luma in HDR). See [FRAYXELFG.md](experimental/effects/FRAYXELFG.md).

### Experimental AMD RDNA3 / 3.5 / 4 DLSS NR support & crash hardening

- **Zero-weight external AMD DLSS NR Preview runtime**: Bundles the MIT-licensed AMD DLSSNR Preview runtime under `dlssnr-amd\`, targeting **AMD RDNA4** and experimental **RDNA3 / 3.5** GPUs (never loaded on NVIDIA GPUs; RDNA2 and older are not supported).
  - **Setup**: Select your AMD GPU under **Performance → Rendering GPU**, and set DLSSNR optical flow to **Laminar OF**, **AMD Optical Flow**, or **None**;
  - **Automatic first-run weight extraction**: On first use on AMD GPUs, Magpie validates and extracts `CC_SMALL_FP8.bin` (~108.6 MiB) from the bundled `nvngx_dlssnr.dll` into `%LOCALAPPDATA%\Magpie\dlssnr-amd\models\`, avoiding duplicate downloads and keeping the program directory read-only safe.
- **Stop-scaling & resize crash fix**: Permanently pins the external AMD runtime DLL in-process (`GET_MODULE_HANDLE_EX_FLAG_PIN`) because it hooks process-wide D3D12 COM vtables without unhooking on shutdown, eliminating crashes when stopping scaling or resizing windows. Updated rendering-GPU error guidance across all 20 languages and [DLSSNR-TROUBLESHOOTING.md](DLSSNR-TROUBLESHOOTING.md).

### AMD / Intel GPU usage & power telemetry fix + primary Watt display

- **Fixes zero-usage & mislabeled power bugs**: Eliminates the legacy WDDM `D3DKMT` bugs that caused AMD and Intel GPUs to report `0%` usage or misdisplay TDP percentage as Watts.
- **Native user-mode vendor telemetry backends**:
  - **AMD ADLX**: Dynamically loads the driver's `amdadlx64.dll` (requires AMD Adrenalin `>= 22.5.1`) for real GPU usage, temperature, and power;
  - **Intel IGCL**: Dynamically loads `ControlLib.dll` for native telemetry on Intel Arc discrete and newer integrated GPUs;
  - **NVIDIA NVML PCI BDF matching**: Upgrades NVML device matching to exact **PCI BDF** matching to prevent multi-GPU mismatches.
- **Primary Watt (`W`) readout everywhere**: The Profiler, Compact HUD, and top toolbar GPU pill now display real power draw in **Watts (`W`)** as the primary value (1 decimal below `10W`), with limit-aware bar warning colors and `W / Limit (%)` hover tooltips when power limits are available.

### Unified phase-gated startup card & "Scaling started" handoff

- **Phase-gated delayed reveal & in-place card morph**: Delays showing the startup loading card (`350ms` for standard heavy stages, `1200ms` presentation stall fallback) so fast starts show zero flicker; on slower loads, the loading card morphs seamlessly in place into the **"Scaling started"** notice instead of stacking two separate popups (while preserving in-session parameter-restart notices).
- **Capture exclusion & new stage copy**: Applies `WDA_EXCLUDEFROMCAPTURE` (Windows 10 20H1+) so the loading/started card is excluded from screen capture, and adds startup progress copy for **Laminar OF** and **FrayxelFG**.

### Additional scheduling & reliability fixes

- **Default GPU priority upgraded to "Realtime (Recommended)"**: New profiles default to **`Realtime (Recommended)`** (falling back automatically to `High` without administrator privileges), and existing profiles set to `High` migrate automatically to `Realtime` (profiles explicitly set to `Normal` remain unchanged), reducing scaling/FG drops under heavy GPU load.
- **Software-FG frame queue & non-NVIDIA init**: Extends `AdaptivePresenter`'s low-latency default frame queue rule to all software frame-generation backends (including `FrayxelFG`) and skips unnecessary CUDA/sm86 preparation on non-NVIDIA adapters.
- **Main window placement persistence**: Prevents premature placement writes before `MainWindow` completes initialization or during `WM_DESTROY` after `WS_VISIBLE` is cleared.
- **Optical-flow error mapping fix (MP-014)**: Refactored Frame Guidance initialization failure mapping so zero-resource failures (when optical flow is `None`) and missing-provider errors report accurately.

For setup details see [Built-in effects.md](Built-in%20effects.md#current-branch-setup), [FRAME_SYNC_GUIDE.md](FRAME_SYNC_GUIDE.md), [FRAYXELFG.md](experimental/effects/FRAYXELFG.md), and [DLSSNR-TROUBLESHOOTING.md](DLSSNR-TROUBLESHOOTING.md); for previous changes see the [v0.7.1 release notes](RELEASE_NOTES_v0.7.1-experimental.md).

## Installation, upgrades and rollback

Use the full **`Magpie-Experimental-x64.zip`** package for fresh installs and upgrades. Back up your settings, fully exit the previous version from the system tray, extract the entire ZIP into a **new folder**, and run `Magpie.exe` (do not run directly from inside the archive or overwrite only the executable).

Keep your previous program folder and settings backup to roll back at any time: fully exit this version, restore your backup settings, and launch from the older folder.

## Assets

| File | Purpose |
| --- | --- |
| `Magpie-Experimental-x64.zip` | Complete standalone package bundling the 310.9.16 compatibility DLSSNR (RTX 20–50 series), zero-weight AMD DLSSNR Preview runtime (`dlssnr-amd\`), `FrayxelFG` v0.8.3, and Laminar OF v0.5.0. |
| `NGX_OTA_Switch.bat` | Optional NVIDIA NGX OTA troubleshooting script requiring administrator privileges (`Restore default` restores defaults). Not needed for normal installation. |

## Acknowledgments

- Thanks to [shiquc/Frayxel-Frame-Generation](https://github.com/shiquc/Frayxel-Frame-Generation) for open-sourcing a high-quality cross-vendor compute-shader frame-generation engine, enabling clean upstream integration of `FrayxelFG` v0.8.3.
- Thanks to community testers for providing real-hardware AMD RDNA3/4 DLSS NR testing, Laminar OF quality comparisons, AMD/Intel GPU telemetry verification, and Adaptive FG feedback during v0.7.2 testing.
