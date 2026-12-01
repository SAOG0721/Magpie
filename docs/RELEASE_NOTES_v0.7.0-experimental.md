# Magpie Experimental v0.7.0

本版是继 v0.6.14 之后的大版本更新，全面重构了捕获工作流、界面信息架构、缩放内工具栏、实时参数面板与性能分析器，新增整块显示器捕获、AMD 光流「高质量」档位、全功能原生 HDR DLSS NR 及 20+ 款原生 HDR 滤镜，并完成面向重负载 AI 效果、补帧与 VRR 的全链路性能优化和多项关键兼容性修复。

## 功能更新

### 捕获工作流、界面重构与用户引导

- **主页「选择捕获源」中心（支持指定窗口与整块显示器捕获）**：
  - 无需切回目标窗口抢按快捷键，可直接在主页搜索、预览并一键启用或停止指定**窗口**或**显示器**的效果组，启动前自动预检最小化、3D 游戏模式 / Desktop Duplication 窗口化限制、HDR 链路拓扑与多补帧冲突并提示原因。
  - **新增显示器捕获**：支持将指定显示器捕获输出到另一块显示器，或在 Windows 10 20H1 及更新系统上启用「原屏覆盖」（自动排除 Magpie 输出窗口），提供「标识显示器」编号叠层，并独立记忆所选显示器、输出目标与效果组。
  - 窗口捕获与倒计时启动均支持直接选择**全屏**或**窗口化**模式并自动记忆上次选择。
- **主页、配置页与设置页职责重组**：
  - 全局选项统一归入**「设置」**页（含新增「外部工具」分区的 RTSS 全局状态与 Magpie 自身不限帧配置、「高级」选项等）；按应用生效的窗口行为（允许缩放最大化或全屏窗口、模拟独占全屏、切屏时自动停用效果组）、显示、光标、性能与帧同步统一归入**「默认配置 / 应用配置」**，旧配置自动迁移。
  - 配置页效果组下拉框旁新增跳转按钮，可一键定位并展开当前效果组。
- **9 组场景化默认预设与新版效果器选择器**：
  - 全新安装或重置效果组时，提供按场景与适用显卡标注的 **9 组默认预设**（默认选中全显卡通用的「视频超分（通用）」，涵盖 RTX 20–50 视频 / 2D / Gal 超分、CuNNy2 2D 游戏、番剧去色带降噪、XeSS 补帧、RTX 40–50 VFG 补帧、DLSS 5、复古 CRT 与 OKLab 实时调色）。
  - 重构添加效果器弹窗与效果组拖拽排序：新增**「添加后保持打开」**便于连续组装，直观展示 **`推荐` / `已添加` / `冲突` / `原生 HDR` / `仅 SDR`** 徽章，补全全部内置效果与参数悬停的简中、繁中、英文三语说明，并提供单项与整组一键恢复默认。
- **真实阶段加载提示与三段式报错引导**：
  - 启动效果组、修改需重启参数、运行期切换效果组或切换窗口/全屏模式时，屏幕显示真实管线初始化进度叠层（捕获通道建立、着色器编译计数、光流与 AI 模型预热等）。
  - 全量报错升级为**「问题结论 + 分步操作指引 + 可折叠技术细节」**三段式引导，支持一键跳转相关配置、效果组、程序目录，或在 NGX 触发保护禁用时直接点击**「重启 Magpie」**。

### 缩放内工具栏、实时调参与性能分析器

- **Win11 Fluent 居中悬浮工具栏与 3D 游戏模式支持**：
  - 全新圆角半透明工具栏，新增色标化 **GPU 占用率胶囊**与**原图对比（喜鹊蓝高亮）**标识；自动隐藏时收拢为轻量化半透明圆角呼吸条。
  - **3D 游戏模式工具栏交互重写**：开启 3D 游戏模式不再禁用工具栏——禁用边缘悬停以防误触锁鼠，支持通过快捷键唤出和退出工具栏并接管虚拟光标操作。
- **运行期实时切换效果组与专属参数面板**：
  - 在实时参数面板顶部即可预览各组效果链并**无缝切换其他效果组**（目标效果组启动失败时自动安全回退原效果组）；支持调节面板背景**透明度**（HDR 模式下自动锁定不透明度保障文字清晰）。
  - 重构 **DLSS NR**（分栏管线配置 / 细节 / 残差 / 多层 Pass 切换，修改结构项时醒目提示「应用并重新启用效果组」）与 **OKLab**（左侧四大分区导航栏、色轮 / 曲线 / 八色通道编辑、精确曲线节点坐标开关、画面点击取色横幅、A/B 槽对比）实时面板。
  - **帧率与刷新及 RTSS 联动优化**：空闲重绘与光标策略整合为简洁的单卡内联控件；内容帧率设为「跟随源」时自动禁用并置灰「RTSS 同步内容帧率」并给出中性说明；支持 MSI 与 Unwinder（Alexey Nicolaychuk）双数字签名校验提权启动 RTSS，并修复停止缩放时的 RTSS 配置恢复竞态。
- **新版性能分析器（Profiler）与满载余量提示**：
  - 新增 **GPU 使用率、功耗与温度**实时遥测、**帧预算占用百分比条**、各效果 Pass 与**独立光流估算耗时色段条**（悬停联动高亮），并区分展示真实内容帧率与补帧输出帧率。
  - 支持**精简 HUD 模式**（可选显示显卡状态）、界面缩放与**鼠标穿透锁定**（右键工具栏性能按钮或点锁图标开启，再次单击工具栏按钮解锁）。
  - 当显卡接近满载且游戏未锁帧抢占 Magpie 算力时，提供温和的**高负载性能余量提示**（支持「不再提示」或开关关闭）。

### 效果器、光流与原生 HDR 管线

- **新增 AMD 光流「高质量」档位**：
  - 在「性能」「质量」基础上新增第三档**「高质量」**（引入相位相关金字塔与仿射平面运动细化），显著减轻建筑立面、规则栅格等场景在光流估计下的 8×8 块状阶梯感与几何扭曲；全效果器统一 NVIDIA 光流 5 档质量命名。
- **全功能原生 HDR DLSS NR、20+ 款原生 HDR 滤镜与一键包裹**：
  - **DLSS NR 全功能原生 HDR**：自适应 / 手动输入分辨率（`25%–100%`，步进 `1%`）、残差细节控制、Multi Pass（`1–3`）与时域抗闪烁现已在 HDR 链路完整可用，解除此前仅限 SDR 的限制。
  - **20+ 款内置着色器与 FSR3 FG 支持原生 HDR**：`Lanczos`、`Jinc`、`CAS` / `CAS_Scaling`、`FSR_EASU` / `FSR_RCAS`、`AdaptiveSharpen`、`FineSharp`、`LCAS`、`LumaSharpen`、`Deband`、`SGSR`、`SSimDownscaler`、`ImageAdjustment`、`MMPX` / `Pixellate` / `SharpBilinear`、`FXAA` / `MLAA` / `SMAA` 全系及非 CNN 类 `Anime4K` 降噪/细化滤镜现均原生处理 HDR 浮点信号；`FSR3 FG` 同样支持原生 HDR 链路。
  - **HDR 智能引导与实时调参**：开启 Windows HDR 且效果组含「仅 SDR」效果时，界面提示并提供**「自动包裹 HDR 兼容层」**一键在其前后插入配对的 `HDR → SDR` 与 `SDR → HDR`；两款转换组件均支持**实时调参**（含 `HDR → SDR` 观感映射曝光 / 高光压缩，以及 `SDR → HDR` 一键匹配当前屏幕 SDR 白点亮度）；**Nvidia VFX TrueHDR** 峰值亮度上限由 `2000` 扩展至 **`4000` 尼特**（`400–4000`，步进 `1`，实时生效）。
- **DLSS NR、XeSS FG 与 DLSS FG 体验调优**：
  - **DLSS NR 开箱即用默认参数**：新建或使用默认预设时默认采用 `CC Small FP8`、自适应分辨率、AMD 光流（质量）+ 光流累积抗闪烁、自动遮罩与 UI 修正及预设保护参数；修改模型、处理模式、处理次数、抗闪烁、输入分辨率或光流后需重新开始缩放生效。
  - **XeSS FG 帧节奏修复与默认调整**：重构输入帧周期估算（采用对称截尾均值消除非整除帧率如 40 FPS @ 120 Hz 或 3:2 pulldown 的双峰抖动与偶发尖峰污染），并改进提交前 GPU 就绪同步，修复 **2× / 3× / 4×** 补帧（尤其是串联 **DLSS NR + XeSS FG** 高负载场景）下的输出帧间隔抖动与背压卡顿；新建 XeSS FG 默认光流调整为**「无」**（使用内置运动估计，可按需切回 AMD / NVIDIA 光流）。
  - **DLSS FG**：固定启用 Preset C 光流配置，提升运动画面稳定性。

### 性能优化与关键修复

- **全链路渲染、跟随源与重负载效果提速**：
  - 打通 WGC 捕获、HLSL 着色器与四大补帧器（XeSS FG / FSR3 FG / DLSS FG / VFG）的 GPU Fence 有序发布与多槽环形缓冲，消除跨 API 同步阻塞；按角色实施分级 GPU 队列优先级（补帧呈现队列 `GLOBAL_REALTIME`、AI / 光流计算队列 `HIGH`），减轻满载游戏抢占导致的掉帧。
  - 深度优化 **NVIDIA VFX（`RTXVideo_VSR` / `Upscale` / `VFG`）** 异步 CUDA 交接、原生 BGRA 与批量常量更新，以及 **DLSS NR** 各子模式、光流互操作与 FP16 分离式 `Lanczos` / LDS `AdaptiveSharpen` 着色器；工具栏自动隐藏且未开启浮窗时彻底跳过后台 GPU 遥测、空 ImGui 绘制与高频窗口枚举，空闲前端 CPU 开销降低超过 90%。
  - *实测参考（RTX 5070 Ti · 2560×1440 · Windows 11 · 300 Hz G-Sync · 跟随源 · 满载游戏场景，实际表现因显卡、驱动、分辨率与场景而异）*：`RTXVideo VSR` 综合帧率提升约 **10%**；`DLSS NR` / `XeSS FG 4×` / `VSR` 等重负载组合的 **1% Low** 帧率提升约 **15%–37%**；开启 VRR 时非插帧路径的真实捕获帧率恢复约 **17%–29%**。
- **VRR（可变刷新率）黑屏与捕获饥饿修复**：
  - 修复开启 VRR 时自动改用 `DwmSharedSurface` 导致 DX12 / Flip-Model 游戏黑屏的问题（保持 `Graphics Capture` 捕获），并在「非插帧 + 跟随源 + WGC + 硬件 VRR」路径加入智能 `5 ms` 捕获桥接刷新，消除高刷 G-Sync 显示器在翻转率低于 ~200 Hz 时的周期性 35–43 ms WGC 捕获卡顿。
- **多屏 / 未遮挡全屏切屏不冻结**：
  - 移除全屏缩放失焦时无条件后台挂起的逻辑，多显示器或未遮挡场景下 Alt+Tab 不再冻结画面（需要切屏暂停时仍可在配置页开启「切屏时自动停用效果组」）。
- **修复 GTX 1080 Ti（Pascal）等显卡启用 FSR 3 / XeSS / XeSS FG 时崩溃**（[issue #69](https://github.com/SAOG0721/Magpie/issues/69)）：
  - 修复各 D3D12 超分与补帧后端初始化时 `ClearUnorderedAccessViewFloat` 误用 `SHADER_VISIBLE` 描述符堆 CPU 句柄导致的驱动崩溃。
- **修复 Windows 标准（非管理员）账户启动时循环弹出 UAC 的问题**（[issue #84](https://github.com/SAOG0721/Magpie/issues/84)）：
  - 当当前登录用户令牌无法在同账户下提权时不再自动强制请求管理员提权，避免跨账户配置隔离和关闭开关后反复弹窗。
- **修复显示器捕获模式下的卡顿**：
  - 消除显示器捕获路径中的光标更新、VRR、置顶维护、命中测试与显示配置变更卡顿。

更多效果组合与帧同步说明见 [内置效果说明](Built-in%20effects.md#当前分支组合与内置效果说明)、[帧同步指南](FRAME_SYNC_GUIDE.md) 及 [DLSSNR 状态与恢复](DLSSNR-TROUBLESHOOTING.md)；历史变更见 [v0.6.14 更新说明](RELEASE_NOTES_v0.6.14-experimental.md)。

## 安装、升级与回退

首次安装与升级均使用完整主包 **`Magpie-Experimental-x64.zip`**。先备份设置并从系统托盘完全退出旧版，将压缩包完整解压到**新目录**后运行 `Magpie.exe`（请勿在压缩包内直接运行或仅覆盖单个 EXE）。

保留旧版目录和设置备份即可随时回退：完全退出当前版本，恢复设置备份后从旧目录启动。

## 附件用途

| 文件 | 用途 |
| --- | --- |
| `Magpie-Experimental-x64.zip` | 完整独立安装包，内置 310.9.16 兼容版 DLSSNR（适用于 RTX 20–50 系列）。自本版起不再另行提供 `DLSSNR-DLL-Options.zip`。 |
| `NGX_OTA_Switch.bat` | 可选的 NVIDIA NGX OTA 更新排错工具，需要管理员权限，`Restore default` 可还原默认。常规安装无需运行。 |

## 致谢

- 感谢 [elefterian](https://github.com/elefterian) 在 [Veyra issue #391](https://github.com/Likely7/Veyra-NRVideo/issues/391#issuecomment-7229480680) 中开源分享的 AMD 光流相位相关金字塔与仿射平面运动细化方案（GPL-3.0），本版 AMD 光流「高质量」档位基于该方案移植适配。
- 感谢社区成员 **汝家池塘多佩奇** 提交 XeSS FG 输入周期与多倍率插帧节奏修复方案。
- 感谢 [FranTesla](https://github.com/FranTesla) 在 [issue #69](https://github.com/SAOG0721/Magpie/issues/69) 中提供日志，协助定位并修复 GTX 1080 Ti（Pascal）运行 FSR 3 / XeSS / XeSS FG 时的 D3D12 描述符堆崩溃问题。
- 感谢 [g0gOg0](https://github.com/g0gOg0) 在 [issue #84](https://github.com/SAOG0721/Magpie/issues/84) 中反馈非管理员标准账户循环触发 UAC 的问题并分享临时规避思路。

---

# Magpie Experimental v0.7.0 User Guide

This major update after v0.6.14 redesigns the capture workflow, UI hierarchy, in-scaling toolbar, live parameter overlay, and profiler; adds full-display capture, the AMD Optical Flow **Higher Quality** tier, full native HDR DLSS NR, and 20+ native HDR shaders; and delivers end-to-end performance improvements and key compatibility fixes across AI effects, frame generation, and VRR.

## Feature updates

### Capture workflow, UI redesign, and user guidance

- **Home "Capture source" picker (Windows & Displays)**:
  - Search, preview, and directly start or stop scaling for any **window** or **entire display** from Home without switching focus to press a hotkey. Upfront preflight checks warn before launch if a source is minimized, blocked in windowed mode by 3D Game Mode / Desktop Duplication, has an invalid HDR chain, or contains conflicting frame generators.
  - **New display capture**: Capture a full display to another monitor, or use **Same-display overlay** on Windows 10 20H1+ (automatically excluding Magpie's output window from capture), with **Identify displays** on-screen numbers and independent remembered source, output monitor, and effect group.
  - Both direct window capture and the countdown timer allow choosing **Fullscreen** or **Windowed** launch mode and remember the last window launch mode.
- **Reorganized Home, Profile, and Settings scopes**:
  - Global application preferences are consolidated under **Settings** (including the new **External tools** section for global RTSS status and Magpie's unlimited-FPS rule, plus **Advanced** options); per-app window behavior (**Allow scaling maximized or fullscreen windows**, **Simulate exclusive fullscreen**, **Auto-stop effect group on task switch**), display, cursor, performance, and frame refresh are unified under **Default / App Profiles** with automatic migration.
  - Added a quick-jump button beside the profile's effect-group selector to locate and expand the active group directly.
- **9 scenario-based default presets & redesigned Effect Picker**:
  - Fresh installations and effect-group resets ship with **9 hardware-labeled presets** (defaulting to the universal **Video Upscaling (Universal)** preset, alongside RTX 20–50 Video/2D/Gal VSR, CuNNy2 2D Games, Anime Deband & Denoise, XeSS FG, RTX 40–50 VFG, DLSS 5, Retro CRT, and OKLab).
  - Overhauled Effect Picker and drag-and-drop reordering: adds **Keep open after adding**, clear **`Recommended` / `Added` / `Conflict` / `Native HDR` / `SDR Only`** badges, completed Simplified Chinese / Traditional Chinese / English catalog descriptions and parameter hover tips, plus single-item and full-effect reset buttons.
- **Real-stage loading overlay & 3-part error guidance**:
  - Displays real pipeline initialization progress during startup, parameter restarts, live effect-group switches, and fullscreen/windowed transitions (capture setup, shader compilation progress, optical flow / AI warmup).
  - Rewrote error diagnostics into **Summary + Numbered recovery steps + Collapsible technical details**, with quick actions to open the affected profile, effect group, or program folder, or click **Restart Magpie** directly to clear NGX protection states.

### In-scaling toolbar, live parameter overlay, and profiler

- **Win11 Fluent floating toolbar & 3D Game Mode support**:
  - Redesigned centered translucent Fluent toolbar featuring a color-coded **GPU usage pill** and Magpie-blue **Comparison** indicator; collapses into a translucent rounded peek capsule when auto-hidden.
  - **Overhauled 3D Game Mode toolbar**: Enabling 3D Game Mode no longer disables the toolbar—edge-hover activation is disabled to avoid breaking mouse lock, while shortcuts summon and dismiss the toolbar with virtual cursor interaction.
- **Live effect-group switching & specialized parameter editors**:
  - Preview effect chains and **switch effect groups live while scaling** from the parameter overlay header (automatically rolling back if the target group fails to initialize); added adjustable overlay **opacity** (locked in HDR for readability).
  - Redesigned live **DLSS NR** editor (tabbed Pipeline / Detail / Residual / Multi-Pass switcher with an **Apply and restart** banner for structural changes) and **OKLab** editor (4-category left rail, color wheels/curves/8-color channels, exact curve-node coordinates toggle, screen color-picker mode banner, A/B slot comparison).
  - **Streamlined Frame Rate & Refresh and RTSS integration**: Combined idle redraw and cursor refresh into compact single-card inline FPS controls; automatically disables and grays out **RTSS sync content rate** with a neutral notice when Content rate is set to **Follow source**; added dual-signer (MSI / Unwinder) verification for elevated RTSS launch and fixed RTSS profile restoration races on stop.
- **Redesigned Profiler & GPU headroom hints**:
  - Added live **GPU usage, power, and temperature** telemetry, a **frame-budget usage bar**, per-pass + **dedicated optical-flow GPU timing color segments** (with hover highlight), and separate real-content vs. generated FPS readouts.
  - Supports **Compact HUD** mode (with optional GPU telemetry), UI zoom, and **Click-through lock** (right-click the toolbar Profiler button or click the lock icon so clicks pass through to the game; click the toolbar Profiler button again to unlock).
  - Adds dismissible **GPU headroom hints** when an uncapped game saturates the GPU and starves Magpie.

### Effects, optical flow, and native HDR pipeline

- **New AMD Optical Flow "Higher Quality" tier**:
  - Added a third **Higher Quality** tier above Performance and Quality (adapted from Veyra's phase-correlation pyramid and affine-plane motion refinement), substantially reducing 8×8 block stepping and geometric warping on architectural facades and regular textures; unified 5-tier NVIDIA Optical Flow quality labels across all effects.
- **Full native HDR DLSS NR, 20+ native HDR shaders, and one-click HDR wrapping**:
  - **Full native HDR DLSS NR**: Adaptive/manual input scale (`25%–100%`, step `1%`), residual/detail controls, Multi-Pass (`1–3`), and temporal anti-flicker now work natively in HDR as well as SDR.
  - **20+ native HDR shaders & FSR3 FG**: `Lanczos`, `Jinc`, `CAS` / `CAS_Scaling`, `FSR_EASU` / `FSR_RCAS`, `AdaptiveSharpen`, `FineSharp`, `LCAS`, `LumaSharpen`, `Deband`, `SGSR`, `SSimDownscaler`, `ImageAdjustment`, `MMPX` / `Pixellate` / `SharpBilinear`, `FXAA` / `MLAA` / `SMAA`, and non-CNN `Anime4K` denoise/thinning shaders now process HDR natively without SDR fallback; `FSR3 FG` also supports native HDR chains.
  - **HDR guidance & live tone mapping**: When Windows HDR is active and an effect group contains SDR-only filters, Magpie warns and offers one-click **Auto-wrap with HDR compatibility layers** (`HDR → SDR` + `SDR → HDR`); both converters now apply parameters **live** (including `HDR → SDR` display tone-map exposure/shoulder and `SDR → HDR` one-click **Match current display SDR white**); **Nvidia VFX TrueHDR** peak brightness range expands from `2000` to **`4000` nits** (`400–4000`, step `1`, live).
- **DLSS NR, XeSS FG, and DLSS FG tuning**:
  - **Out-of-the-box DLSS NR defaults**: New entries and the default preset start with `CC Small FP8`, Adaptive resolution, AMD Optical Flow (`Quality`) + Optical-flow accumulation anti-flicker, Auto Mask, UI Correction, and balanced detail/protection weights. Structural settings (model, processing mode, pass count, anti-flicker, resolution mode, and optical flow) still take effect after restarting scaling.
  - **XeSS FG frame-pacing fix & default**: Rebuilt input-period estimation with a symmetric trimmed mean and pre-present GPU readiness synchronization, eliminating output frame-time jitter and backpressure latches on non-divisor cadences (e.g., 40 FPS @ 120 Hz or 3:2 pulldown) and heavy **DLSS NR + XeSS FG (2×/3×/4×)** chains; new XeSS FG entries default Optical Flow to **None** (built-in motion estimation; switchable to AMD or NVIDIA optical flow).
  - **DLSS FG**: Enforces Preset C optical flow for more stable frame interpolation.

### Performance updates and bug fixes

- **End-to-end pipeline, Follow-Source, and heavy-effect optimizations**:
  - Implemented GPU-ordered fence publication and multi-slot ring buffers across WGC capture, HLSL shaders, and all four frame generators (XeSS FG / FSR3 FG / DLSS FG / VFG), paired with role-differentiated GPU queue priorities (`GLOBAL_REALTIME` for FG presentation, `HIGH` for AI/optical-flow compute) to resist GPU starvation under heavy games.
  - Optimized **NVIDIA VFX (`RTXVideo_VSR`, `Upscale`, `VFG`)** with async CUDA handoff, native BGRA, and batched updates; cut redundant copies and stalls across **DLSS NR** sub-modes, optical-flow interop, and FP16 separable `Lanczos` / LDS `AdaptiveSharpen` shaders; and bypassed background GPU telemetry, empty ImGui draws, and high-frequency window enumeration whenever the toolbar auto-hides (>90% lower idle frontend CPU overhead).
  - *Reference benchmark (RTX 5070 Ti, 2560×1440, Windows 11, 300 Hz G-Sync, Follow Source, GPU-bound game workload; actual results vary by GPU, driver, resolution, and scene)*: `RTXVideo VSR` throughput improved by ~**10%**, **1% Low** FPS across heavy `DLSS NR` / `XeSS FG 4×` / `VSR` chains improved by ~**15%–37%**, and VRR-enabled non-FG real captured FPS recovered by ~**17%–29%**.
- **VRR black screen & capture starvation fixes**:
  - Kept `Graphics Capture` selected under VRR instead of forcing `DwmSharedSurface`, fixing black screens on DX12/flip-model games; added an adaptive `5 ms` Follow-Source VRR capture-bridge refresh under hardware G-Sync to eliminate periodic 35–43 ms WGC capture stalls below ~200 Hz.
- **No Alt+Tab freeze on multi-monitor / unoccluded scaling**:
  - Removed unconditional fullscreen background suspend on focus loss (the opt-in **Auto-stop effect group on task switch** option remains available per profile).
- **Fixed FSR 3 / XeSS SR / XeSS FG D3D12 crash on GTX 1080 Ti (Pascal)** ([issue #69](https://github.com/SAOG0721/Magpie/issues/69)):
  - Fixed a `ClearUnorderedAccessViewFloat` descriptor-heap violation during D3D12 upscaler and frame-generator initialization that crashed Pascal-era drivers.
- **Fixed standard (non-admin) Windows account UAC elevation loop** ([issue #84](https://github.com/SAOG0721/Magpie/issues/84)):
  - Detects when the current Windows user token cannot self-elevate within the same account and skips automatic admin startup elevation, preventing repeated UAC prompts and cross-account config isolation.
- **Fixed monitor-capture stuttering**:
  - Eliminated stutter across monitor-capture cursor updates, VRR, topmost maintenance, hit-testing, and display configuration paths.

For effect-chaining and pacing guides see [Built-in effects.md](Built-in%20effects.md#current-branch-setup), [FRAME_SYNC_GUIDE.md](FRAME_SYNC_GUIDE.md), and [DLSSNR-TROUBLESHOOTING.md](DLSSNR-TROUBLESHOOTING.md); for prior changes see the [v0.6.14 release notes](RELEASE_NOTES_v0.6.14-experimental.md).

## Installation, upgrades and rollback

Use the full **`Magpie-Experimental-x64.zip`** package for fresh installs and upgrades. Back up your settings, fully exit the previous version from the system tray, extract the entire ZIP into a **new folder**, and run `Magpie.exe` (do not run directly from inside the archive or overwrite only the executable).

Keep your previous program folder and settings backup to roll back at any time: fully exit this version, restore your backup settings, and launch from the older folder.

## Assets

| File | Purpose |
| --- | --- |
| `Magpie-Experimental-x64.zip` | Complete standalone package bundling the 310.9.16 compatibility DLSSNR (for RTX 20–50 series). Starting with this release, `DLSSNR-DLL-Options.zip` is no longer distributed separately. |
| `NGX_OTA_Switch.bat` | Optional NVIDIA NGX OTA troubleshooting script requiring administrator privileges (`Restore default` restores defaults). Not needed for normal installation. |

## Acknowledgments

- Thanks to [elefterian](https://github.com/elefterian) for the open-source AMD optical-flow phase-correlation pyramid and affine motion-plane refinement patch (GPL-3.0) in [Veyra issue #391](https://github.com/Likely7/Veyra-NRVideo/issues/391#issuecomment-7229480680), adapted for Magpie's new AMD Optical Flow **Higher Quality** tier.
- Thanks to community contributor **汝家池塘多佩奇** for contributing the XeSS FG input-period and multi-frame pacing fix.
- Thanks to [FranTesla](https://github.com/FranTesla) for reporting and providing logs in [issue #69](https://github.com/SAOG0721/Magpie/issues/69) to pinpoint the GTX 1080 Ti (Pascal) D3D12 descriptor-heap crash across FSR 3, XeSS, and XeSS FG.
- Thanks to [g0gOg0](https://github.com/g0gOg0) for reporting the standard Windows user UAC elevation loop and config isolation issue in [issue #84](https://github.com/SAOG0721/Magpie/issues/84) and sharing a workaround.
