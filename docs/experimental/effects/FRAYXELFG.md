# Frayxel FrameGeneration

状态：基于上游 [shiquc/Frayxel-Frame-Generation](https://github.com/shiquc/Frayxel-Frame-Generation) **v0.8.3**（`FXRT_ABI_V2`，原生 `/MT` 静态 CRT，MIT 许可证）的跨厂商纯计算着色器双向光流补帧后端。零算法/ABI 魔改，动态加载 `frayxel_gpu.dll`，无外部模型或着色器磁盘文件，并支持 `fxPrepareD3D11` 预热、`FXRT_SKIP_TIMING` 按需计时与非阻塞异步场景切换遥测。

## 使用范围与特性

- **效果 ID**：`FrayxelFG\Frayxel_FrameGeneration`。一条效果链只允许放置一个补帧效果器。
- **硬件与 API 要求**：跨厂商支持任意支持 D3D11（Feature Level 11_0 / Shader Model 5.0）的 NVIDIA / AMD / Intel 显卡，无需 Tensor Core、无需外部 AMDOF/NVOF 光流、无需额外神经网络权重。
- **双补帧模式**：
  - **固定倍率（`Fixed multiplier`）**：固定 **2× / 3× / 4×**（默认 `2×`），适合源帧率稳定锁帧的场景（修改模式/倍率需重启缩放）。
  - **自适应目标帧率（`Adaptive target FPS`）**：根据源帧率实时波动通过连续相位时间网格动态插入 **0–5** 个中间帧（`fxSubmitPhasesD3D11`），当源帧率达到目标时自动平滑直通（带 `98% / 94%` 滞回与零预热历史保持）。支持两种目标来源（均**实时生效**）：
    - **按显示器刷新率比例（`50%–100%`，默认 `100%`）**：固定刷新率显示器建议保持 `100%`；**G-Sync / FreeSync / VRR 用户建议设为 `90%–95%`**，留出刷新率余量以避免触顶引入 VSync 延迟。
    - **自定义帧率（`30–360 FPS`，默认 `120 FPS`）**：在非撕裂同步模式下自动贴合显示器刷新率上限。
- **色彩与 HDR 支持**：原生支持 **SDR**（`RGBA8` / `BGRA8` 输入 → `RGBA8` 输出）以及 **HDR**（线性 scRGB `R16G16B16A16_FLOAT`）。
- **呈现与同步**：走 Magpie 后端软件补帧管线（共享纹理有界环形队列 + `AdaptivePresenter`），原生继承 Magpie 的 **VRR / 垂直同步 / 允许撕裂 / DirectFlip / 独立硬件或软件光标 / ImGui 浮窗 / 原图对比 / 失败后自动降级真实帧**。

## 三档质量预设与能力矩阵

在效果参数面板与实时浮窗中，预设以三段选项卡展示（默认推荐 **均衡 / Balanced**），下方同步列出只读 5 项能力状态：

| 能力项 | 标准 (`Standard` · 5 ✓) | 均衡 (`Balanced` · 推荐 · 4 ✓ 1 ✕) | 性能 (`Performance` · 0 ✓ 5 ✕) |
| --- | :---: | :---: | :---: |
| 全分辨率光流 | ✓ 全分辨率 | ✓ 全分辨率 | ✕ 半分辨率 |
| FP16 高精度细层亮度 | ✓ 全程 FP16 | ✕ SDR 精简 | ✕ SDR 精简 |
| 遮挡边缘保护 | ✓ 开启 | ✓ 开启 | ✕ 关闭 |
| 彩色 HUD 保护 | ✓ 开启 | ✓ 开启 | ✕ 关闭 |
| 大范围平移保护 | ✓ 自动 | ✓ 自动 | ✕ 关闭 |

> [!NOTE]
> **基础遮挡修复**与**白色 HUD 保护**在三档预设下始终开启；三档均支持 **HDR**（线性 scRGB FP16）——均衡与性能档在 HDR 下均自动使用完整 FP16 亮度（均衡档在 HDR 下与标准档等价），在 SDR 下则通过 `R8G8` 细层亮度分别提速约 17% / 62%。半透明、深色或持续移动的游戏 HUD 仍可能存在轻微伪影；GPU 内置场景切换检测（无 CPU 回读）在镜切时自动保持邻近真实帧以减少撕裂鬼影。

## 帧率同步、通用重复检测与空闲重绘

- **固定倍率模式**：建议将配置文件中的**内容帧率**设为游戏的**基础真实帧率**（例如 120 Hz 屏幕开 2× 补帧时设为 `60 FPS`，并配合游戏内限帧或 RTSS 同步），详见 [帧率与刷新使用指南](../../FRAME_SYNC_GUIDE.md)。
- **自适应目标帧率模式**：适合帧率波动较大的游戏，**内容帧率**可保持**跟随源窗口**；开启 G-Sync / FreeSync / VRR 时建议将**刷新率比例**设为 **90%–95%**，防止输出帧率触及显示器刷新率上限触发 VSync 延迟。
- 重复帧检测统一使用高级模式中的**通用重复检测**。
- 空闲持续重绘遵循约 0.5 秒阈值规则：无新画面时按重绘率提交缓存帧，不重跑补帧；新画面恢复或源捕获序列变化时自动调用 `reset()` 清空光流历史。

## 错误排查与回退

- 缺少 `frayxel_gpu.dll` 或初始化失败会返回 `MP-032`（`FrameGenerationInitFailed`），并在日志中记录 Frayxel 运行库的 `lastError()` 详情。
- 运行中若连续失败，Magpie 会重置历史、尝试重建并在必要时退回真实帧输出（`MP-036`），不强制闪退。

---

## English Summary

**Frayxel FrameGeneration** (`FrayxelFG\Frayxel_FrameGeneration`) integrates upstream [shiquc/Frayxel-Frame-Generation](https://github.com/shiquc/Frayxel-Frame-Generation) **v0.8.3** (`FXRT_ABI_V2`, native `/MT` static CRT, MIT license) with zero algorithm or ABI fork, including `fxPrepareD3D11` pre-warming, `FXRT_SKIP_TIMING`, and non-blocking async scene-cut telemetry.

- **Vendor-agnostic D3D11 compute shaders**: Runs on any D3D11 Feature Level 11_0 GPU (NVIDIA, AMD, Intel) via dynamically loaded `frayxel_gpu.dll` with zero external model files or external optical-flow dependency.
- **Fixed & Adaptive Modes + Color**: Supports **Fixed multiplier** (**2x / 3x / 4x**) and **Adaptive target FPS** (**50%–100%** of display refresh rate—**90%–95%** recommended for G-Sync / FreeSync / VRR to stay under the refresh ceiling—or **30–360** custom FPS, dynamically generating 0–5 intermediate frames with clean passthrough when source meets target) in both **SDR** (`RGBA8` / `BGRA8` → `RGBA8`) and native **HDR** (linear scRGB `R16G16B16A16_FLOAT`).
- **Presets (monotonic 5 ✓ → 4 ✓ 1 ✕ → 0 ✓ 5 ✕)**: **Standard** (full-res flow + full FP16 fine luma + all guards), **Balanced (Recommended default)** (full-res flow + all guards; uses compact `R8G8` fine luma in SDR for ~17% speedup, and automatically uses full FP16 luma in HDR—matching Standard in HDR), and **Performance** (half-res flow + compact SDR luma, ~62% faster in SDR, auto-FP16 in HDR; disables extra occlusion-edge, colored-HUD, and wide-motion pan passes). Base occlusion repair and white HUD protection stay active in all presets, and all three presets support HDR.
- **Presentation & Fallback**: Runs on Magpie's backend software-FG pipeline, inheriting VRR, VSync, DirectFlip, ImGui overlay, cursor rendering, and graceful fallback to real frames (`MP-032` / `MP-036`) automatically.
