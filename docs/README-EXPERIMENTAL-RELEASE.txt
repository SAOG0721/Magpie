Magpie Experimental v0.7.2 x64

安装或升级
备份设置并从托盘完全退出旧版 Magpie，将完整 Magpie-Experimental-x64.zip 解压到新目录，再运行 Magpie.exe。
普通配置：%LOCALAPPDATA%\Magpie\config\v4e\config.json。
便携配置：程序目录内的 config\v4e\config.json。
保留旧程序目录与升级前的设置备份。回退前完全退出当前版本，恢复原设置后从旧版目录运行。

使用要点
新增自研跨厂商光流「层流 OF」（Project Laminar v0.5.0，https://github.com/SAOG0721/Laminar ，纯 D3D11 SM 5.0，NVIDIA / AMD / Intel 通用），提供「层流 OF DIS++ (自研)」与「层流 OF CPM-LK (自研)」及性能／均衡／质量三档，覆盖全量 11 个光流消费效果器；同时移除 AMD 光流「高质量」选项（旧配置自动迁移至「质量」）。
新增跨厂商开源补帧 FrayxelFG（v0.8.3，原生支持 SDR 与 HDR），提供固定倍率（2× / 3× / 4×）与自适应目标帧率（动态生成 0–5 帧，支持按显示器刷新率 50%–100% 比例或 30–360 FPS 自定义目标，VRR 用户建议 90%–95%）及标准／均衡／性能三档预设。
新增 AMD RDNA3 / 3.5 / 4 显卡 DLSS NR 实验性适配：主包在 dlssnr-amd\ 内置无权重预览运行时，在「性能 → 渲染显卡」选中 AMD 显卡并搭配层流 OF / AMD 光流 / 无即可使用（首次运行自动从 nvngx_dlssnr.dll 提取权重到 %LOCALAPPDATA%\Magpie\dlssnr-amd\models\），并已通过进程钉固修复停止缩放／改尺寸崩溃。
重构多厂商 GPU 遥测：新增 AMD ADLX（需 Adrenalin >= 22.5.1）与 Intel IGCL 原生后端，NVML 升级 PCI BDF 精确匹配，修复 A/I 卡占用恒为 0% 与功耗错标；性能分析器、精简 HUD 与顶栏统一为主显示真实瓦特（W）。
启动加载动画与「缩放已开始」提示融合为阶段门控单卡片（快启零闪烁、慢启原地无缝过渡，支持 WDA_EXCLUDEFROMCAPTURE 捕获排除）；新旧配置默认 GPU 优先级统一升级为「实时（推荐）」（权限不足时自动回落至高）。
全局设置与 RTSS 接管统一在「设置」页管理。更改结构类效果参数或需重开的捕获／同步／缓冲设置后请重新开始缩放。

完整更新、适用条件与限制见 RELEASE-NOTES.md；刷新与同步设置见 FRAME_SYNC_GUIDE.md；FrayxelFG 详情见 FRAYXELFG.md；DLSSNR 排查见 DLSSNR-TROUBLESHOOTING.md。
主包内置 310.9.16 兼容版 DLSSNR（适用于 RTX 20–50 系列）、dlssnr-amd\ 预览运行时、FrayxelFG v0.8.3 与层流 OF v0.5.0。NGX_OTA_Switch.bat 为可选管理员排错工具，常规安装无需运行。
保留 LICENSE-Magpie.txt、THIRD-PARTY-NOTICES.md、组件许可证及 build-manifest.json。

English

Install or upgrade
Back up settings and fully exit the previous Magpie version from the tray. Extract the complete Magpie-Experimental-x64.zip into a new folder, then run Magpie.exe.
Normal settings: %LOCALAPPDATA%\Magpie\config\v4e\config.json.
Portable settings: config\v4e\config.json under the program folder.
Keep the previous program folder and a pre-upgrade settings backup. Before rolling back, fully exit the current version, restore the previous settings, and run Magpie from the older folder.

Essentials
Introduces our in-house cross-vendor optical flow engine Laminar OF (Project Laminar v0.5.0, https://github.com/SAOG0721/Laminar, pure D3D11 SM 5.0 for NVIDIA / AMD / Intel), offering Laminar OF DIS++ (In-house) and Laminar OF CPM-LK (In-house) with Performance / Balanced / Quality tiers across all 11 optical-flow effects; removes the legacy AMD Optical Flow Higher Quality tier (migrating existing configs to Quality).
Adds cross-vendor FrayxelFG (v0.8.3, native SDR & HDR) with Fixed multiplier (2x / 3x / 4x) and Adaptive target FPS (0-5 dynamic intermediate frames via 50%-100% display refresh ratio—90%-95% recommended for VRR—or 30-360 custom FPS) plus Standard / Balanced / Performance presets.
Adds experimental AMD RDNA3 / 3.5 / 4 DLSS NR support via the zero-weight preview runtime bundled under dlssnr-amd\: select your AMD GPU under Performance -> Rendering GPU with Laminar OF, AMD Optical Flow, or None (first run automatically extracts weights from nvngx_dlssnr.dll to %LOCALAPPDATA%\Magpie\dlssnr-amd\models\), with in-process DLL pinning to prevent stop-scaling/resize crashes.
Rebuilds GPU telemetry with native AMD ADLX (Adrenalin >= 22.5.1) and Intel IGCL backends plus NVML PCI BDF matching, fixing 0% usage and mislabeled power on AMD/Intel GPUs; Profiler, Compact HUD, and the toolbar pill now display real power in Watts (W) as the primary readout.
Unifies the startup loading overlay and "Scaling started" notice into a phase-gated morphing card (zero flicker on fast starts, smooth in-place handoff on slow loads, with WDA_EXCLUDEFROMCAPTURE); upgrades default GPU priority to Realtime (Recommended) (auto-falling back to High without admin privileges).
Global options and RTSS management live under Settings. Restart scaling after changing structural effect parameters or capture/sync/buffer options that require a session restart.

See RELEASE-NOTES.md for complete changes, requirements, and limitations, FRAME_SYNC_GUIDE.md for refresh and sync controls, FRAYXELFG.md for FrayxelFG details, and DLSSNR-TROUBLESHOOTING.md for DLSSNR recovery.
The main package bundles the 310.9.16 compatibility DLSSNR (RTX 20-50 series), dlssnr-amd\ preview runtime, FrayxelFG v0.8.3, and Laminar OF v0.5.0. NGX_OTA_Switch.bat is an optional administrator troubleshooting tool, unnecessary for normal installation.
Retain LICENSE-Magpie.txt, THIRD-PARTY-NOTICES.md, component licenses, and build-manifest.json.
