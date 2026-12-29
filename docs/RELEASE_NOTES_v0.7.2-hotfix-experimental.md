# Magpie Experimental v0.7.2 Hotfix

本版为 **[v0.7.2-experimental](https://github.com/SAOG0721/Magpie/releases/tag/v0.7.2-experimental)** 的定向热修版本，**无新增功能**，仅修复 `FrayxelFG` 自适应补帧模式下的捕获帧率异常；其余全部功能、光流与运行环境均与 v0.7.2 保持一致。

## 修复内容

- **修复 `FrayxelFG` 自适应补帧模式捕获帧率锁死 / 掉帧问题**：
  - 修复启动瞬间或偶发卡顿后，自适应模式过紧的后端队列门限与未隔离队列背压的时间戳估算形成自锁正反馈，导致高帧率源无法正常直通、或真实捕获帧率被长期压低至输出帧率的 `1/3`～`1/6` 的问题；
  - 新增 WGC 队列真实源帧间隔直测（自动遵循帧同步与帧率限制下限），配合队列深度比例减相与放宽自适应队列门限，在恢复稳定捕获帧率的同时显著降低补帧排队延迟；
  - 补齐非新帧重绘路径下自适应呈帧间隔的守卫逻辑，并补充闭环回归测试。

## 下载与更新方式

本次提供两个分发包（SHA256 校验和见随附 `SHA256SUMS.txt`）：

1. **最小覆盖更新包（`Magpie-Experimental-x64-072-hotfix-patch.zip`）**：仅包含相对 `v0.7.2-experimental` 变动的文件（约 3–4 MB）。**适用于已安装 `v0.7.2-experimental` 的用户**：先从系统托盘完全退出 Magpie，将压缩包直接解压覆盖至现有 `Magpie-Experimental-x64` 目录（与 `Magpie.exe` 同级）即可，覆盖后与热修完整包逐文件完全一致。
2. **完整包（`Magpie-Experimental-x64-072-hotfix.zip`）**：包含全部运行时与效果文件，适用于首次安装或从 `v0.7.1` 及更早版本升级的用户。完全退出旧版后解压到新目录运行 `Magpie.exe`。

---

# Magpie Experimental v0.7.2 Hotfix

This is a targeted hotfix for **[v0.7.2-experimental](https://github.com/SAOG0721/Magpie/releases/tag/v0.7.2-experimental)**. There are **no new features**—only a fix for the `FrayxelFG` Adaptive Frame Generation capture-FPS collapse. All other features, optical flow components, and runtimes remain identical to v0.7.2.

## What's Fixed

- **Fixed `FrayxelFG` Adaptive Frame Generation capture FPS collapse / lockup**:
  - Eliminated a positive-feedback lockup after startup or transient hitches where a tight adaptive queue cap combined with backpressure-coupled cadence estimation prevented high-FPS sources from passing through or locked real capture FPS down to `1/3`–`1/6` of the target output rate;
  - Added direct WGC queued source-interval measurement (respecting frame-sync and frame-rate-cap floors), proportional queue-depth phase shedding, and full adaptive ring depth to keep capture FPS steady with lower queuing latency;
  - Added the missing adaptive present-interval guard on non-new-frame redraws and closed-loop regression tests.

## Download & Install

Two packages are provided (see `SHA256SUMS.txt` for SHA256 digests):

1. **Minimal overwrite patch (`Magpie-Experimental-x64-072-hotfix-patch.zip`)**: Contains only the files changed since `v0.7.2-experimental` (~3–4 MB). **For existing `v0.7.2-experimental` users**: exit Magpie completely from the system tray and extract directly into your existing `Magpie-Experimental-x64` folder (alongside `Magpie.exe`). The resulting directory is byte-for-byte identical to the full hotfix package.
2. **Full package (`Magpie-Experimental-x64-072-hotfix.zip`)**: Complete standalone bundle for fresh installs or upgrades from `v0.7.1` and earlier. Exit any running instance and extract to a new folder before running `Magpie.exe`.
