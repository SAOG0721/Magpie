# DLSSNR 状态与恢复 / DLSSNR recovery

适用于包含“当前 DLSSNR 会话”状态区的 Magpie 版本。本说明位于程序目录，也可从问题详情中的“打开恢复说明”进入。

## 先看状态

- **正在启动**：尚未确认首个成功处理的画面。
- **正在运行**：DLSSNR 已成功处理画面。
- **已跳过**：效果组仍显示画面，DLSSNR 没有参与处理；有画面不代表 DLSSNR 正常。
- **效果组已停止**：整个效果组停止。多层 DLSSNR 失败采用此处理方式。
- **未运行（效果组已关闭）**：没有当前处理任务，不属于报错。
- **HDR 原生支持**：自 v0.7.0 起，DLSSNR 在 HDR 下同样完整支持自适应／手动分辨率、残差细节、Multi Pass 与时域抗闪烁，无需因 HDR 而放弃相关参数。

浮层可打开主页状态与处理步骤。主页“最近一次问题 → 查看详情”采用三段式引导，可以复制诊断、点击“重启 Magpie”、打开日志、程序目录或本说明；当前状态与历史问题分别显示。

## 按检测结果处理

| 检测结果 | 下一步 | 恢复确认 |
| --- | --- | --- |
| 已确认缺少 `nvngx_dlssnr.dll` | 使用详情的“打开程序目录”。完全退出 Magpie，按当前版本运行包说明恢复完整运行文件；不要只从其他应用复制同名 DLL | 重开 Magpie，启用效果组，状态变为“正在运行” |
| 文件加载失败或接口不完整 | 核对诊断中的文件路径、版本及失败操作。将同一版本完整运行包解压到新目录比较，保留原目录和配置 | 新目录启用相同效果后成功运行；仍失败则提供两份诊断 |
| 选中的渲染显卡不是受支持的 NVIDIA 或 AMD RDNA3/3.5/RDNA4 显卡 | 打开本次配置的“渲染显卡”；只有确实存在兼容 NVIDIA RTX 或 AMD RDNA3/3.5/RDNA4 显卡时才改选（AMD 显卡请将光流设为层流 OF、AMD 光流或无），否则打开相关效果组移除 DLSSNR | 重新启用后查看实际选卡和状态 |
| 组合不支持，或要求更新驱动/功能库 | 对照当前版本运行包的兼容说明，核对实际 PCI ID、驱动和 DLL 版本。结果本身不能确定是哪一组件不兼容；没有明确要求时先复制诊断反馈 | 按已确认要求调整后重新打开 Magpie，查看状态 |
| 内存资源不足 | 关闭其他 GPU 高占用程序，降低源分辨率，或在相关效果组中把大于 1 的 Multi Pass 层数降至 1 | 重新启用，确认“正在运行” |
| 访问失败 | 查看操作和路径：文件读取失败检查完整可读文件；NGX 数据写入失败使用当前用户可写的程序目录。设备访问失败不等于文件权限问题 | 重新打开并重试；操作/对象不明确时复制诊断反馈 |
| NGX 已被进程保护禁用 | 直接点击详情中的“重启 Magpie”（或从系统托盘完全退出再重新打开）。仅开关效果组不能解除保护 | 新进程启用后状态变为“正在运行” |
| 其他创建、处理或尺寸重建失败 | 核对本版本运行包说明后重新启用一次；再次失败就复制诊断及日志。可暂时移除 DLSSNR 使用其他效果 | 只以实际运行状态确认，不以有画面或参数可调确认 |

“打开相关效果组”会尝试展开对应组并定位效果；若组名、效果顺序已改变或出现重名，页面会说明情况并保留列表供手动查找。不会修改另一组配置。

## 反馈所需信息

复制问题详情，并附 `logs` 中对应时间的日志。详情包含会话代次、效果序号、阶段/操作、带类型的原始码、实际渲染 GPU/PCI ID、驱动和 DLL 路径/文件版本。写明是否单层、是否 HDR、是否在改变窗口尺寸后失败。不要仅提供“以前有画面”，这不能证明以前 DLSSNR 参与过处理。

当前实现没有可靠的逐 DLL 最低驱动和完整 GPU 支持矩阵，因此不会自动断言某个 NVIDIA 型号或某个驱动版本一定支持。不要将旧指南的 `615+` 或系列/DLL 对照当作本构建的判定规则。

## VRR 开启后帧率降低

先确认比较时实际 VRR 状态一致：切换到其他应用可能使实际 VRR 停用，不能只看 Magpie 的开关。捕获交付不足时，降低 NR 更新频率未必能恢复新画面的帧率。

自 v0.7.0 起，开启 VRR 时默认保持 `Graphics Capture`（不再自动切到 `DwmSharedSurface` 导致 DX12 / Flip-Model 游戏黑屏），并在「非插帧 + 跟随源 + WGC + 硬件 VRR」路径内置智能 `5 ms` 捕获桥接刷新以消除周期性 WGC 捕获饥饿。仅在特定旧版 SDR 窗口下确实需要兼容对照时，才可在配置页手动试用 `DwmSharedSurface`（若黑屏或异常请改回 `Graphics Capture`；HDR 捕获始终使用 `Graphics Capture`）。

启用重复帧检测时，v0.6.12+ 会在 DWM 等轮询捕获持续没有新内容后自动降低查重频率，恢复运动时再恢复正常捕获。关闭重复帧检测时，接纳帧率可能包含相同图像，请结合实际画面流畅度与功耗综合比较。

比较时保持 NR 模型、处理比例、抗闪烁和残差参数，使用相同场景和目标帧率。测试工具里的重复呈现次数与新内容帧率分别统计；仅提高重复呈现频率并不表示捕获到了更多新画面。

v0.6.12+ 的 Graphics Capture 在 Windows 25H2 及之后的 VRR 会话中默认请求 0 最小更新间隔，其他会话保留 1 ms。若 0 设置或读回失败，本次缩放会话会自动回退到 1 ms（停止并重新启用后才重新选择）。如遇到 WGC 兼容性回归，可在启动进程前设置环境变量 `MAGPIE_WGC_MIN_UPDATE_INTERVAL_US=1000` 强制旧策略再对比实际 VRR 和日志；该变量只接受 `0` 或 `1000`，并在日志中记录选择与读回结果，不改变 NR 参数。

## 隔帧闪烁与自适应调档

使用 NVIDIA 光流同步隔帧时，如果完整推理帧与复用帧交替出现亮度或细节跳变，可在**性能进阶**把 **NR 更新间隔**从每 3／4 帧缩短到每 2 帧。用相同场景和输入比例切到**逐帧**做对照。更改处理模式或更新间隔后重新开始缩放。

自适应分辨率按有效供帧和交付情况试档，收益不足时会恢复上一档。排查频繁调档时，可切换到手动并固定输入比例，以相同场景比较画面和内容帧率。反馈时附上内容帧率模式（跟随源或固定目标）、捕获方式、当前输入比例及对应日志。

## AMD 显卡 DLSSNR Preview（实验性）

自 v0.7.2 起，主发布包在 `dlssnr-amd\` 目录内置无权重的 AMD DLSSNR Preview 运行时（基于 MIT 协议的 `DLSSNR-AMD`，支持 RDNA4 及实验性 RDNA3/3.5；对 NVIDIA 显卡零加载、零影响）：

- **首次启用自动提取模型**：首次在非 NVIDIA 显卡上启用 DLSSNR 时，Magpie 会调用 `dlssnr-amd\dlssnr_extract_model.exe` 直接从同目录已有的 `nvngx_dlssnr.dll` 中校验并提取 `CC_SMALL_FP8.bin`（约 108.6 MiB）到可写缓存目录 `%LOCALAPPDATA%\Magpie\dlssnr-amd\models\`，无需额外下载大文件，也不要求程序目录可写。
- **光流设置建议**：在 AMD 显卡上请将 DLSSNR 的光流方法设为 **层流 OF**、**AMD 光流** 或 **无 / 不使用**（选择 NVIDIA 光流会提示不兼容）。
- **常见排查**：若提示缺少 `dlssnr-amd\dlssnr_core.dll` 或提取失败，请确认已完整解压主包且 `%LOCALAPPDATA%\Magpie\dlssnr-amd\` 可写、剩余磁盘空间充足；RDNA2/RDNA1/GCN 及更早架构暂不受支持。相关运行时日志位于 `%LOCALAPPDATA%\Magpie\dlssnr-amd\dlssnr-amd.log`。

## English quick steps

The current DLSSNR status is separate from the last diagnostic record. **Skipped** means the group continues without DLSSNR; **stopped** means the whole group stopped. Starting in v0.7.0, DLSSNR supports adaptive/manual scaling, residual controls, Multi Pass, and anti-flicker natively in HDR as well as SDR.

Open the details for the actual GPU/PCI ID, driver, DLL path/version and typed API result. For a missing or incompatible runtime, exit Magpie and restore the complete matching package in a new directory, preserving your original files. For insufficient memory, close other GPU-heavy programs or reduce source resolution/Multi Pass. A protected NGX process can be cleared by clicking **Restart Magpie** (or exiting Magpie from the tray and reopening it). Do not infer a GPU fault from `FeatureNotSupported`, or a driver-only fault from `OutOfDate`.

After the relevant change, enable the group and confirm **DLSSNR is running**. If it fails again, copy diagnostics and the matching logs. The effect-group action locates the recorded target when it still matches, and explains when the target has changed.

For a VRR-related frame-rate drop, compare with actual VRR active in both runs; switching focus to another application may deactivate it. Starting in v0.7.0, Magpie stays on `Graphics Capture` under VRR (preventing DX12/flip-model black screens) and includes an adaptive `5 ms` Follow-Source VRR capture bridge to prevent WGC capture starvation. Only try `DwmSharedSurface` manually for legacy SDR window comparison if needed (switch back to `Graphics Capture` if black-screen occurs; HDR capture always requires `Graphics Capture`). Keep the NR model, resolution, anti-flicker and residual settings identical when comparing.

With duplicate-frame detection enabled, v0.6.12+ reduces polling checks after a polled source such as DWM remains unchanged, then resumes normal capture when motion returns. Without duplicate detection, accepted-frame counts may include identical images; compare the visible motion and power as well. On Windows 25H2+ VRR sessions, Graphics Capture requests a `0` minimum update interval (falling back to `1 ms` if unsupported); set `MAGPIE_WGC_MIN_UPDATE_INTERVAL_US=1000` before launch if you need to test the legacy `1 ms` interval (only `0` and `1000` are accepted; selection and readback are logged, and NR parameters are unaffected).

### Alternating-frame flicker and adaptive resolution

If brightness or detail jumps between full inference and reused frames with NVIDIA Optical Flow and Alternating Frames in SDR, shorten the **NR Update Interval** from every 3 or 4 frames to every 2 under **Performance Advanced Adjustments**. For comparison, switch to **Every Frame** in the same scene and at the same input scale. Restart scaling after changing the processing mode or update interval.

Adaptive resolution tries tiers based on effective source delivery and frame timing. It returns to the previous tier if the trial yields too little benefit. To investigate frequent tier changes, use Manual with a fixed input scale and compare the picture and content rate in the same scene. When reporting, include the content-rate mode (Follow source or fixed target), capture method, input scale, and the corresponding log.

### AMD GPU DLSSNR Preview (experimental)

Starting in v0.7.2, the main package bundles a zero-weight AMD DLSSNR Preview runtime under `dlssnr-amd\` (based on MIT-licensed `DLSSNR-AMD`, targeting RDNA4 and experimental RDNA3/3.5; never loaded on NVIDIA GPUs):

- **Automatic first-run weight extraction**: On first launch on a non-NVIDIA GPU, Magpie runs `dlssnr-amd\dlssnr_extract_model.exe` to verify and extract `CC_SMALL_FP8.bin` (~108.6 MiB) directly from the bundled `nvngx_dlssnr.dll` into `%LOCALAPPDATA%\Magpie\dlssnr-amd\models\`, requiring no duplicate DLL download and keeping the install directory read-only safe.
- **Optical flow**: Select **Laminar Optical Flow**, **AMD Optical Flow**, or **None** on AMD GPUs (NVIDIA Optical Flow is NVIDIA-only).
- **Troubleshooting**: If extraction or initialization fails, verify the full package was extracted intact and `%LOCALAPPDATA%\Magpie\dlssnr-amd\` is writable with sufficient disk space; RDNA2/RDNA1/GCN GPUs are not supported. Runtime logs are written to `%LOCALAPPDATA%\Magpie\dlssnr-amd\dlssnr-amd.log`.
