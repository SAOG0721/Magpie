# Frame Rate & Refresh Guide / 帧率与刷新使用指南

🌍 **English** | [简体中文](#简体中文)

---

## Quick Start (Recommended Setups)

If you just want smooth results without digging into every toggle, start with **Simple** mode and pick the scenario closest to yours:

- **Gaming without Frame Generation**: Set **Content rate** to **Follow source** (or **Custom** matching your game's frame-rate cap, e.g. `60 FPS`).
- **Gaming with Frame Generation (e.g. 2× FG on a 120 Hz monitor)**: Set **Content rate** to your **base real frame rate** (e.g. **Custom `60 FPS`**, *not* `120 FPS`), and cap the game to the same `60 FPS` (in-game limiter or Magpie's built-in **RTSS** sync). Frame generation multiplies the base rate automatically.
- **Gaming with FrayxelFG Adaptive Target FPS (v0.8.3+)**: For games with fluctuating frame rates, leave **Content rate** on **Follow source** and switch Frayxel's **Generation Mode** to **Adaptive target FPS**. Keep **Refresh Rate Ratio** at `100%` on fixed-Hz monitors, or set **90%–95%** with **G-Sync / FreeSync / VRR** so output stays below the refresh ceiling and avoids VSync latency.
- **Video playback (24 / 30 / 60 FPS)**: Use **Follow source** and keep **Static-picture redraw** on (`30 FPS`). Normal 24/30 FPS video will not falsely trigger idle mode.

> [!NOTE]
> Most changes under **Frame rate & refresh** save automatically and take effect after you **restart scaling** (or click **Save and restart** in the live parameter overlay).

---

## Simple vs. Advanced Mode

- **Where settings are stored**: The Default profile and each application profile save their own refresh settings. New profiles copy the Default profile (or your chosen template) and then evolve independently. Global RTSS status and Magpie's unlimited-FPS rule are managed under **Settings → External tools**.
- **Simple mode (default)**: Shows the essential controls (**Content rate**, **VRR**, and optional **RTSS sync content rate**). Under the hood, it uses **Front Edge** pacing and keeps idle redraw and cursor refresh automatic unless customized.
- **Advanced mode**: Unlocks **Pacing method**, **Cursor refresh** & **Static-picture redraw** inline controls, and **General duplicate detection**. Switching back to Simple hides those options without erasing your saved Advanced preferences.
- **Resetting defaults**: Reset restores **Follow source** content rate, **Dynamic** duplicate detection, and **Front Edge** pacing while preserving other profiles.

### All Settings & Defaults

| Setting | Options & Default | What It Controls |
| --- | --- | --- |
| **Content rate** | `Follow source window` *(reset default)* / `Fixed frame rate` | Sets Magpie's base processing rate for new frames (`15–360 FPS`, integer, step `1`). |
| **Sync mode** | `Fast sync (Uncapped · Recommended)` *(default)* / `VSync (Lock to refresh rate)` / `Sync off (Allow tearing)` / `Variable refresh rate (G-Sync / FreeSync)` | Controls how presented frames synchronize with display refresh (replaces the legacy VRR toggle; existing settings migrate automatically). |
| **Target frame queue** | `Auto (Recommended)` *(default)* / `1 (Lowest latency)` / `2 (Balanced)` / `3 (High FPS priority)` | Balances input latency against frame-rate stability under load. |
| **Frame transfer buffer** *(Rendering & Performance)* | `Dual-slot swap (Recommended)` *(default)* / `Single-slot direct (Low VRAM / Compatible)` | Controls shared frame buffering between rendering and presentation; Single-slot improves compatibility with external driver frame generators (e.g. NVIDIA Smooth Motion). |
| **GPU / CPU priority** *(Rendering & Performance)* | GPU: `Normal` / `High` / `Realtime (Recommended)` *(default; auto-falls back to High without admin)*<br>CPU: `Normal` *(default)* / `Above normal` / `High` | Prioritizes Magpie rendering and scheduling during active scaling and restores automatically on exit. |
| **Static-picture redraw** | `Off` / `Custom` *(inline FPS control)* | Periodically re-presents the cached image when the source window stops updating (`15–360 FPS`). |
| **Pacing** *(Advanced)* | `Front Edge` *(default)* / `Async` / `NVIDIA Reflex` | How Magpie times frame capture and submission when using a fixed target rate. |
| **Cursor refresh** *(Advanced)* | `Response first` / `Original frames only` / `Prefer original frames with supplementation` | Inline control for how smoothly Magpie updates the system cursor independently of game/video frames. |
| **General duplicate detection** *(Advanced)* | `Never` / `Dynamic` *(default)* / `Always` | Shared duplicate-frame filter used across all five frame generators (DLSSFG, XeSSFG, FSR3FG, VFG, FrayxelFG) and normal paths. |
| **RTSS management** | Global status under **Settings → External tools** + per-profile **RTSS sync content rate** | Automatically configures RivaTuner Statistics Server (RTSS) to cap the source app to your fixed Content rate. |

---

## How Pacing Works (and Which One to Pick)

When **Content rate** is set to **Follow source**, Magpie processes every new captured frame as it arrives. When set to **Custom**, Magpie paces its **base content rate** to that target (your frame-generation multiplier does **not** change this base limit).

If your source app, capture pipeline, or heavy effects cannot reach the target, the actual frame rate will naturally be lower.

- **Front Edge *(Default — smoothest frame times)***: Aligns frames right before submission for even pacing. Because it waits to hit the timing grid, it can add a bit of latency.
- **Async *(Lower wait, less strict grid)***: Limits how often Magpie starts processing a new frame before capture, without trying to "catch up" to missed intervals. Good if Front Edge feels sluggish.
- **NVIDIA Reflex**: Lets the NVIDIA driver pace the base target on supported paths. If Reflex cannot run on the current path, Magpie falls back or stops safely.
- **XeSS (XeLL)**: When using XeSS with XeLL active, XeLL handles base pacing on its own without stacking another limiter on top.

---

## Capping the Source App & RTSS Integration

For smooth frame pacing—especially with **Frame Generation**—the source game should not run wildly faster than Magpie's base content rate. You can cap the game in its own settings, or let Magpie manage **RTSS** for you:

- **Global management (`Settings → External tools`)**: Manages RTSS detection, MSI / Unwinder dual-signer verification for elevated launch, and Magpie's own unlimited-FPS RTSS profile.
- **Per-profile sync (`RTSS sync content rate`)**: Writes your fixed **Content rate** (`15–360 FPS`) to RTSS for the target app. When **Content rate** is set to **Follow source**, **RTSS sync content rate** is automatically disabled and grayed out (no cap is applied to the target app).
- **Cleanup on exit**: When scaling stops normally, Magpie restores your previous RTSS limit safely. If the app crashes or is force-killed, restoration cannot be guaranteed.
- The **"Written"** indicator only confirms that the RTSS config file was updated and verified—it does not guarantee the game obeyed RTSS. **Recheck** is read-only; **Retry** applies to the current session.
- If Magpie asks you to start RTSS or MSI Afterburner manually (for example, if UAC elevation was declined or the install folder is not protected), open it from its installation directory and select **Recheck**.

---

## Cursor Refresh, Static Pictures & Frame Generation

### System Cursor vs. In-Game Cursor
**Cursor refresh** controls the Windows system cursor that Magpie renders on top of the output. If a game draws its own cursor directly into the game image, that cursor moves at the game's content rate. Cursor supplementation is a minimum target (limited by your display refresh rate) and does not waste GPU work when the mouse isn't moving.

### Static-Picture Redraw & Idle Behavior
When the source window has no new frames (such as a paused video or static menu):
- **Normal paths (no FG)**: Follow Magpie's standard cached-redraw rules.
- **Frame Generation paths (DLSSFG / XeSSFG / FSR3FG / VFG / FrayxelFG)**: After roughly **0.5 seconds** with no new content, Magpie refreshes the completed cached frame at the redraw rate **without** re-running effects or optical flow. This 0.5 s delay prevents normal 24/30 FPS video from being mistaken for an idle screen. As soon as new content resumes, FG history resets cleanly.
- If **Static-picture redraw** is turned **Off**, Magpie simply holds the last frame until new content arrives.
- Effective redraw rate is capped by your content rate and display refresh rate, and is **not** multiplied by FG.

### Reading the Profiler & Toolbar Metrics
- **`R/s`**: Counts cached static-picture redraws separately from real new frames.
- **`FSR3 Submitted`**: Counts frames successfully submitted to FSR3 FG; it is not necessarily equal to physical monitor FPS or unique interpolated frames.
- **Duplicate detection**: Shared across DLSSFG, XeSSFG, FSR3FG, VFG, and FrayxelFG in Advanced mode.
- **GPU headroom hints**: When an uncapped game saturates the GPU and starves Magpie, the overlay can display a dismissible hint recommending an in-game, driver, or RTSS frame cap.

---

## Sync Mode & Experimental VRR

**Sync mode** defaults to **Fast sync (Uncapped · Recommended)** (`Present(0, 0)`), presenting the latest completed frame without tearing or capping to display refresh. Select **VSync (Lock to refresh rate)** for strict refresh-rate lock, **Sync off (Allow tearing)** for lowest latency, or **Variable refresh rate (G-Sync / FreeSync)** on VRR-capable displays (existing legacy VRR settings migrate automatically).

- **Graphics Capture kept under VRR (v0.7.0+)**: Magpie keeps **Graphics Capture** selected when VRR is enabled (no forced switch to `DwmSharedSurface`), avoiding black screens on DX12/flip-model games.
- **Follow-Source VRR capture bridge (v0.7.0+)**: On non-FG **WGC + Follow Source + hardware VRR** paths, Magpie uses an adaptive `5 ms` lightweight capture-bridge refresh (bounded by static idle timeout) to prevent periodic 35–43 ms WGC capture starvation when flip cadence drops below ~200 Hz, while preserving physical G-Sync / VRR.
- On supported **WGC + DLSSNR + Front Edge + VRR (no FG)** paths, Magpie can also resubmit the most recently completed frame to smooth out brief gaps (~2 frame periods without new content, stopping after ~250 ms) without re-running DLSSNR.
- **How to verify**: A toggled switch or successful present does not prove physical VRR is active—check your monitor's built-in refresh-rate OSD or frame-interval graph.

---

## Troubleshooting Checklist

1. **Start simple**: Switch to **Simple** mode with a minimal effect group (no FG, no VRR, no RTSS) to confirm clean baseline capture and output.
2. **Add one feature at a time**: Enable RTSS, VRR, or Frame Generation one by one so you can immediately spot what introduced stutter or latency.
3. **Keep comparisons fair**: Always compare using the same in-game FPS cap, scene, and effect parameters.
4. **Collect diagnostics**: If you hit an issue, disable the suspected option to confirm, then include your logs, capture method, GPU driver version, and reproduction steps when filing an issue.

---

<a id="简体中文"></a>

# 帧率与刷新使用指南（简体中文）

[English](#frame-rate--refresh-guide--帧率与刷新使用指南) | **简体中文**

---

## 快速上手（推荐配置）

如果你不想研究每个选项，直接保持默认的**简单模式**，按场景选即可：

- **玩游戏（不开补帧）**：将**内容帧率**设为**跟随源**，或设为**自定义**并与游戏内限帧保持一致（例如 `60 FPS`）。
- **玩游戏（开补帧，例如 120 Hz 显示器开 2× 补帧）**：将**内容帧率**设为**基础真实帧率**（例如自定义 **`60 FPS`**，**不要**填 `120 FPS`），同时在游戏内或用 Magpie 的 **RTSS 联动**把游戏也限在 `60 FPS`。补帧倍率会自动乘在基础帧率上。
- **玩游戏（使用 FrayxelFG 自适应目标帧率，v0.8.3+）**：若游戏帧率波动较大，可将**内容帧率**保持**跟随源**，并在 Frayxel 参数中切换为**自适应目标帧率**。普通固定刷新率屏幕保持 **100%** 刷新率比例即可；搭配 **G-Sync / FreeSync / VRR** 时建议设为 **90%–95%**，留出余量以避免触顶引入 VSync 延迟。
- **看视频（24 / 30 / 60 FPS）**：用**跟随源**，保持**静态画面重绘**开启（`30 FPS`）。正常的 24/30 FPS 视频不会被误判成静止画面。

> [!NOTE]
> **帧率与刷新**中的大多数修改会自动保存，并在**重新开始缩放**后生效（运行期间可在参数浮窗点**保存并重启**）。

---

## 简单模式 vs 高级模式

- **配置保存位置**：默认配置和每个应用配置各自独立保存刷新设置。新建应用配置时会复制默认配置（或所选模板），之后互不影响。RTSS 全局状态与 Magpie 自身不限帧配置统一在**「设置 → 外部工具」**管理。
- **简单模式（默认）**：展示核心控制项（**内容帧率**、**VRR** 与可选的**RTSS 同步内容帧率**）。底层使用 **Front Edge** 节奏，空闲重绘与光标刷新保持自动策略。
- **高级模式**：展开**节奏方式**、**光标刷新与静态画面重绘**内联控件及**通用重复检测**。切回简单模式时不会清空你之前在高级模式里调好的偏好。
- **恢复默认**：恢复刷新默认设置（**跟随源窗口帧率**、**动态**重复帧检测、**Front Edge** 节奏），不影响其他应用配置。

### 全部选项与默认值速查

| 选项 | 可选值与说明 | 作用说明 |
| --- | --- | --- |
| **内容帧率** | `跟随源窗口` *（恢复默认）* / `固定帧率` | 控制 Magpie 处理新内容的基础目标帧率（`15–360 FPS`，整数，步进 `1`）。 |
| **同步模式** | `快速同步（不锁帧 · 推荐）` *（默认）* / `垂直同步（锁定刷新率）` / `关闭同步（允许撕裂）` / `可变刷新率（G-Sync / FreeSync）` | 控制画面上屏与显示器刷新的同步方式（替代原 VRR 开关，旧配置自动迁移）。 |
| **目标帧队列** | `自动（推荐）` *（默认）* / `1（最低延迟）` / `2（均衡）` / `3（高帧率优先）` | 平衡操作延迟与高负载下的帧率稳定性。 |
| **帧传输缓冲** *（渲染与性能）* | `双槽轮换（推荐）` *（默认）* / `单槽直通（省显存 / 兼容）` | 控制渲染与显示之间的帧缓冲方式；单槽直通可省显存并提升外部驱动补帧（如 NVIDIA Smooth Motion）兼容性。 |
| **GPU / CPU 优先级** *（渲染与性能）* | GPU：`正常` / `高` / `实时（推荐）` *（默认；无管理员权限时自动回落至高）*<br>CPU：`正常` *（默认）* / `高于正常` / `高` | 缩放期间优先保障 Magpie 渲染与调度，停止缩放后自动恢复默认。 |
| **静态画面重绘** | `关闭` / `自定义` *（单卡内联 FPS）* | 画面长时间没变化时，按该频率重新提交缓存画面（`15–360 FPS`）。 |
| **节奏方式** *（高级）* | `Front Edge` *（默认）* / `Async` / `NVIDIA Reflex` | 控制指定固定目标帧率时 Magpie 取帧与提交画面的时机策略。 |
| **光标刷新** *（高级）* | `响应优先` / `仅随原始内容帧` / `原始帧优先并补充` | 单卡内联控件，控制 Magpie 绘制的系统鼠标光标刷新流畅度。 |
| **通用重复检测** *（高级）* | `从不` / `动态` *（默认）* / `总是` | 五种补帧后端（DLSSFG / XeSSFG / FSR3FG / VFG / FrayxelFG）及常规路径共用的重复帧过滤。 |
| **RTSS 接管** | 全局在**「设置 → 外部工具」**管理 + 配置页**「RTSS 同步内容帧率」** | 自动通过 RivaTuner Statistics Server（RTSS）将目标应用限帧同步为固定内容帧率。 |

---

## 三种节奏方式怎么选？

- 设为**跟随源**时，源程序来一帧新画面，Magpie 就处理一帧。
- 设为**自定义**时，Magpie 按设定的**基础内容帧率**控制节奏（补帧倍率不会改变这个基础目标）。如果游戏本身、捕获或重负载效果器跑不到目标帧率，实际帧率自然会更低。

各节奏方式的特点：

- **Front Edge *（默认，帧间隔最稳）***：在画面提交前对齐时间网格，节奏最均匀，但等待对齐可能会略微增加延迟。
- **Async *（等待更少）***：在取帧前控制处理启动间隔，不追赶过期的时间网格。如果觉得 Front Edge 有点粘手可以试试它。
- **NVIDIA Reflex**：在支持的路径上交由 NVIDIA 驱动控制基础节奏；不支持或失败时会自动安全回退或停止。
- **XeSS（XeLL）**：使用带 XeLL 的 XeSS 路径时，由 XeLL 自行限帧，不会再叠加一套基础限帧器。

---

## 源程序限帧与 RTSS 联动

想要画面顺滑（尤其是**开补帧**时），源程序的帧率最好不要大幅高于 Magpie 的基础内容帧率。你可以直接在游戏里限帧，也可以开启 Magpie 的 **RTSS 接管**：

- **全局管理（设置 → 外部工具）**：管理 RTSS 检测、MSI / Unwinder（Alexey Nicolaychuk）双数字签名校验自动提权启动，以及确保 Magpie 自身在 RTSS 中不限帧。
- **配置页同步限帧（RTSS 同步内容帧率）**：将当前配置明确设定的**内容帧率**（`15–360 FPS`）写入 RTSS 限制目标程序；当内容帧率为**「跟随源」**时，该开关会自动禁用并置灰，不会通过 RTSS 限制目标程序。
- **退出恢复**：正常停止缩放时会安全恢复你原来的 RTSS 限帧（0.7.0 已修复停止时的清理竞态）；如果程序崩溃或被强制结束，无法保证恢复。
- 状态显示**“已写入”**仅代表 RTSS 配置文件写入并通过核验，不代表游戏一定服从 RTSS。**重新检测**只读状态，**重试**仅针对当前会话。
- 如果 Magpie 提示未能自动启动 RTSS 或 MSI Afterburner（例如 UAC 授权未通过或安装目录不受系统保护），请从安装目录手动启动后点**重新检测**。

---

## 光标、静态画面与补帧细节

### 系统光标 vs 游戏内光标
**光标刷新**只作用于 Magpie 叠加发布的 Windows 系统光标；如果游戏把准星或鼠标直接画进了游戏画面里，它属于内容的一部分，随游戏帧率刷新。光标补充率只是最低目标（受显示器刷新率限制），鼠标静止时不会做无意义的空刷。

### 静态画面重绘与空闲逻辑
当源窗口没有新画面变化（比如暂停视频或静止菜单）时：
- **无补帧路径**：沿用常规缓存重绘规则。
- **补帧路径（DLSSFG / XeSSFG / FSR3FG / VFG / FrayxelFG）**：连续约 **0.5 秒**没有新内容后，才开始按重绘率刷新已完成缓存，**不会**重跑效果器或光流。这个 0.5 秒缓冲专门用来避免把正常的 24/30 FPS 视频误判为空闲；一旦新内容恢复，补帧历史会自动重置。
- 如果关闭**静态画面重绘**，Magpie 会保持最后一帧不动，直到有新画面到达。
- 实际重绘率受内容帧率和显示刷新率限制，**不会**乘以补帧倍率。

### 工具栏与性能分析器指标
- **`R/s`**：单独统计静态缓存重绘的提交次数，不混入真实新内容帧率。
- **`FSR3 Submitted`**：表示成功提交给 FSR3 补帧的次数，不能直接等同于显示器物理刷新帧率或有效插值帧数。
- **通用重复检测**：在高级模式下由五类补帧共用（旧版效果器内的独立重复检测选项已迁移合并）。
- **高负载性能提示**：当游戏未锁帧导致显卡接近满载并抢占 Magpie 性能时，覆盖层会给出可关闭或「不再提示」的锁帧余量建议。

---

## 同步模式与实验性 VRR

**同步模式**默认为**快速同步（不锁帧 · 推荐）**，无撕裂地呈递最新完成的画面且不锁死刷新率；也可按需切换**垂直同步（锁定刷新率）**、**关闭同步（允许撕裂）**或**可变刷新率（G-Sync / FreeSync）**（旧版 VRR 开关设置会自动迁移）。

- **保持 Graphics Capture（v0.7.0+）**：开启 VRR 时继续保持 **Graphics Capture**（不再自动切到 `DwmSharedSurface`），避免 DX12 / Flip-Model 游戏黑屏。
- **跟随源 VRR 捕获桥接（v0.7.0+）**：在「非插帧 + 跟随源 + WGC + 硬件 VRR」路径上，内置自适应 `5 ms` 轻量捕获桥接刷新（受 250 ms 静态空闲超时约束），在保留真实硬件 G-Sync 的同时消除翻转率低于 ~200 Hz 时的周期性 35–43 ms WGC 捕获掉帧卡顿。
- 在受支持的 **WGC + DLSSNR + Front Edge + VRR（无补帧）**路径上，如果连续约两个目标帧周期没有新内容提交，Magpie 仍会按目标节奏补交最近完成的画面（不重跑 DLSSNR，连续约 250 ms 无新内容后停止），用于平滑短暂空档。
- **如何确认真正生效**：软件开关打开或提交成功并不能证明显示器物理 VRR 正在工作，请通过显示器自带的实时刷新率 OSD 或帧间隔曲线确认。

---

## 问题排查步骤

1. **回到基线**：先切回**简单模式**，只保留最简单的效果链（关掉补帧、VRR 和 RTSS），确认基础捕获和画面正常。
2. **逐项叠加**：再依次单独开启 RTSS、VRR 或补帧，方便第一时间定位引起卡顿或延迟的选项。
3. **控制变量**：对比效果时，保持相同的游戏限帧、场景和效果参数。
4. **保留日志**：遇到问题先关闭对应选项复核，反馈时附上日志文件、捕获方式、显卡驱动版本与复现步骤。
