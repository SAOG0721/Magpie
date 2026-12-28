<div align="center">

<img src="./src/Magpie/Icons/SVG/Magpie%20Icon%20Full%20Enabled.svg" width="128" height="128" alt="Magpie Experimental">

# Magpie Experimental

### Real-time Windows Window & Display Scaling, AI Enhancement & Frame Generation

**Super Resolution · DLSSNR · OKLab Color Grading · RTX Video · Frame Generation · Frame Sync**

<br>

[![FrameGen](https://img.shields.io/badge/FrameGen-%231-brightgreen?style=for-the-badge&logo=github)](https://github.com/topics/frame-generation)
[![HLSL Rank](https://img.shields.io/badge/HLSL_Rank-%233_Worldwide-blue?style=for-the-badge)](https://gitranks.com/repos/language/HLSL/1)
[![GitTrend](https://img.shields.io/badge/GitTrend-Top_100-orange?style=for-the-badge)](https://gittrend.io/repo/SAOG0721/Magpie)
[![Total Downloads](https://img.shields.io/github/downloads/SAOG0721/Magpie/total?style=for-the-badge&logo=github&label=Downloads)](https://github.com/SAOG0721/Magpie/releases)

[![Latest Release](https://img.shields.io/github/v/tag/SAOG0721/Magpie?sort=date&style=for-the-badge&logo=github&label=Release)](https://github.com/SAOG0721/Magpie/releases)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D6?style=for-the-badge&logo=windows)](https://github.com/SAOG0721/Magpie/releases)
[![License](https://img.shields.io/github/license/SAOG0721/Magpie?style=for-the-badge&label=License)](LICENSE)

<br>

**Current release: [⬇ Download v0.7.2](https://github.com/SAOG0721/Magpie/releases/tag/v0.7.2-experimental)**
&nbsp;·&nbsp;
[**🇨🇳 简体中文**](./README_ZH.md)
&nbsp;·&nbsp;
[**📖 Built-in Effects**](docs/Built-in%20effects.md#current-branch-setup)
&nbsp;·&nbsp;
[**⚡ Frame Sync Guide**](docs/FRAME_SYNC_GUIDE.md)
&nbsp;·&nbsp;
[**🐛 Issues**](https://github.com/SAOG0721/Magpie/issues)

</div>

<!-- Optional visual showcase: replace with a screenshot of Magpie Experimental (main UI, live parameter overlay, or split comparison)
<p align="center">
  <img src="./img/experimental-showcase.png" width="960" alt="Magpie Experimental Showcase">
</p>
-->

---

**Magpie Experimental** is an unofficial fork of [Blinue/Magpie](https://github.com/Blinue/Magpie) for Windows. Built on Magpie's window- and display-capture and effect pipeline, it brings experimental **DLSS, XeSS, FSR, RTX Video, DLSSNR, OKLab color grading, frame generation, and frame-pacing controls** to games, video players, and desktop screens—without requiring native integration from the source application.

> [!NOTE]
> This is **not** an official Magpie release. Please report experimental-fork issues and discussions in [this repository](https://github.com/SAOG0721/Magpie/issues).

## Latest Update · v0.7.2

- **In-house cross-vendor optical flow ([Project Laminar](https://github.com/SAOG0721/Laminar) / Laminar OF v0.5.0)**: Pure D3D11 SM 5.0 compute optical flow working across **NVIDIA, AMD, and Intel** GPUs, adding **`Laminar OF DIS++ (In-house)`** and **`Laminar OF CPM-LK (In-house)`** with `Performance / Balanced / Quality` tiers across all **11** optical-flow effects; removes the legacy AMDOF **Higher Quality** tier (migrating existing configs to **Quality**).
- **New `FrayxelFG` (v0.8.3) & Adaptive Target-FPS FG**: Cross-vendor D3D11 compute bidirectional-flow frame generation with native **SDR & HDR**, **Fixed (`2×–4×`)** and **Adaptive Target FPS** (`0–5` dynamic intermediate frames, display-refresh ratio `50%–100%` or custom `30–360 FPS`), and `Standard / Balanced / Performance` presets.
- **Experimental AMD RDNA3 / 3.5 / 4 DLSS NR & crash hardening**: Bundles the zero-weight AMD DLSSNR Preview runtime (`dlssnr-amd\`, auto-extracting `CC_SMALL_FP8.bin` on first run) with in-process DLL pinning to eliminate stop-scaling/resize crashes and updated 20-language GPU guidance.
- **AMD / Intel GPU telemetry & unified startup UX**: Fixes `0%` usage and mislabeled TDP power on AMD/Intel GPUs by adding native **AMD ADLX** and **Intel IGCL** backends plus NVML **PCI BDF** matching, switching Profiler / Compact HUD / toolbar power readouts to **Watts (`W`)**, and unifying the phase-gated startup loading card with the "Scaling started" notice alongside Realtime default GPU priority and window-placement / MP-014 fixes.

👉 [Read the full v0.7.2 release notes (EN / 中文)](docs/RELEASE_NOTES_v0.7.2-experimental.md)

## Main Features

### Effects & Hardware Overview

| Category | Effects / Capabilities | Purpose | Hardware Notes |
| --- | --- | --- | --- |
| Spatial upscaling & sharpening | Lanczos, FSR, CAS, and MagpieFX shaders | Enlarge window content and adjust clarity and detail | Any DirectX 11 GPU |
| Color grading | **OKLab Image Adjustment** (curves, wheels, 8-color mixer, `.cube` LUT, local contrast, dehaze, masks) | Same-resolution color grading with live editing and presets | Any DirectX 11 GPU |
| Temporal super resolution *(experimental)* | DLSS SR, FSR 2/3/4, XeSS SR (with cross-vendor **[Laminar OF](https://github.com/SAOG0721/Laminar)**, AMDOF, or NVOF) | Reconstruct higher-resolution frames using captured images and estimated motion | Depends on backend (DLSS requires NVIDIA RTX; Laminar OF works on any D3D11 GPU) |
| AI image enhancement | **DLSSNR** (model presets, adaptive/manual scale, every/alternating frames, multi-pass, native HDR) | AI tone, structure, shadow, reflection, glow, and residual/detail control | NVIDIA RTX (bundles 310.9.16 compatibility runtime for RTX 20–50 series); experimental **AMD RDNA3/3.5/4** preview runtime bundled in `dlssnr-amd\` |
| Video enhancement | **RTX Video** (VSR, Denoise, Deblur, TrueHDR) | Video super resolution, denoising, and SDR-to-HDR conversion (up to 4000 nits) | NVIDIA RTX (TrueHDR requires Windows HDR) |
| Frame generation | **FrayxelFG (Fixed & Adaptive FG), DLSSFG, XeSSFG, FSR3FG, NVIDIA VFG** | Generate intermediate frames between real frames for smoother motion | Depends on backend & GPU (**FrayxelFG** runs on any D3D11 GPU; VFG requires Ada/Blackwell) |

Availability depends on GPU architecture, driver version, bundled runtimes, and effect combinations. See the [Built-in Effects Guide](docs/Built-in%20effects.md#current-branch-setup) and each build's [Release Notes](https://github.com/SAOG0721/Magpie/releases) for detailed requirements.

### Workflow, Live Tuning & Frame Sync

- **Capture Sources & Effect Groups**: Pick, preview, and scale specific **windows** or **entire displays** (including same-display overlay) right from Home, or use **Select control or region** (default `Alt+Shift+X`) to snap to player/web video areas; includes 9 ready-to-use presets and one-click **Auto-wrap with HDR compatibility layers** when Windows HDR is active.
- **Live Parameter Overlay & Group Switching**: Tune parameters while viewing output with automatic saving, **switch effect groups live** from the overlay header, adjust opacity, and zoom via **Ctrl + Mouse Wheel** (50%–200%); 3D Game Mode supports summoning and dismissing the toolbar by shortcut.
- **Comparison & Performance Profiler**: Win11 Fluent toolbar with original/processed comparison, screenshots (auto-copied to clipboard), and live GPU usage/wattage pill; redesigned Profiler integrates **NVML / AMD ADLX / Intel IGCL** telemetry to show GPU usage, real power (`W`), temperature, frame-budget usage, per-pass + optical-flow timings, Compact HUD, click-through lock, and separate real-content vs. generated FPS.
- **Frame Rate, Sync & Rendering Performance**: Supports **Front Edge, Async, and NVIDIA Reflex** pacing, **4 Sync modes** (Fast sync / VSync / Allow tearing / VRR), **Target frame queue**, **Dual-slot / Single-slot** frame transfer buffering, GPU/CPU priority, cursor refresh policies, and global **RTSS** management with per-profile rate sync. See the [Frame Sync Guide](docs/FRAME_SYNC_GUIDE.md).

## Processing Pipeline

```mermaid
flowchart LR
    A["Target Window / Display"] --> B["Screen & Window Capture (WGC / DWM / DDA)"]
    B --> C["Frame Rate & Sync (Front Edge / Async / Reflex)"]
    C --> D["Effect Group (Upscaling / DLSSNR / OKLab / HDR)"]
    D --> E["Optional Frame Generation (FrayxelFG / DLSSFG / XeSSFG / FSR3FG / VFG)"]
    E --> F["Fullscreen or Windowed Output (Optional VRR)"]
```

*Note: Frame generation runs after image processing (except admitted post-stage entries after `TrueHDR` in VFX HDR chains).*

## Download, Install & Upgrade

> [!IMPORTANT]
> Download the release package **`Magpie-Experimental-x64.zip`** from [GitHub Releases](https://github.com/SAOG0721/Magpie/releases). GitHub's automatically generated `Source code` archives are for development and cannot be run directly.

1. Open [GitHub Releases](https://github.com/SAOG0721/Magpie/releases), check the notes for the latest build, and download **`Magpie-Experimental-x64.zip`**.
2. Fully exit any running Magpie instance from the system tray and extract the complete package into a **new folder**.
3. Run `Magpie.exe`, choose an effect group, and start scaling directly from Home's **Capture Source** picker, **Select control or region** (`Alt+Shift+X`), or via the scaling shortcut.

### Release Assets

| Asset | Purpose |
| --- | --- |
| `Magpie-Experimental-x64.zip` | Complete standalone package (bundles 310.9.16 compatibility DLSSNR for RTX 20–50 series, zero-weight AMD DLSSNR Preview runtime, `FrayxelFG` v0.8.3, and Laminar OF v0.5.0). |
| `NGX_OTA_Switch.bat` | Optional NVIDIA NGX OTA update toggle (requires Administrator privileges). Not needed for normal installation. |

**Upgrading & rollback:** Back up any settings and screenshots you want to keep outside the program directory before upgrading, and keep your previous folder if you may need to roll back.

## Usage Notes & Compatibility

- **System requirements**: Windows x64 and a DirectX 11-capable GPU; individual AI and frame-generation backends have higher GPU/driver requirements.
- **Not native in-game integration**: Magpie processes captured window or display images without access to a game engine's native motion vectors, depth buffer, exposure, or separated UI. Estimated optical flow assists some effects, but results are not equivalent to native in-game DLSS/FSR/XeSS.
- **UI & temporal artifacts**: Image processing can affect text and HUD elements along with the scene, and temporal effects may introduce ghosting or trails. Use **Comparison** to evaluate each effect on your content.
- **Frame generation limits**: Use only one frame-generation effect per group and avoid stacking it with other frame generators. Generated FPS is not the game's real rendering rate and does not proportionally reduce input latency.

## Reporting Issues

Start with the step-by-step recovery guidance, technical details, or **Restart Magpie** action in Home's **recent-issue card**, or open the log directory. When filing an [issue](https://github.com/SAOG0721/Magpie/issues), please include:

- Application version, GPU model, and driver version
- Effect group and key parameter / refresh settings
- Input and output resolution
- Reproduction steps and relevant log files

For DLSSNR recovery steps see [DLSSNR Troubleshooting](docs/DLSSNR-TROUBLESHOOTING.md); for general Magpie usage questions see the [FAQ](docs/FAQ%20(EN).md) or the [upstream Magpie FAQ](https://github.com/Blinue/Magpie/wiki/FAQ).

## Development & Documentation

This repository contains the Magpie application, MagpieFX shaders, and experimental native effect backends. Optional proprietary backends are disabled by default in source builds and require separately supplied SDKs configured in the untracked `src/BuildOptions.props.user` file.

| Document | Description |
| --- | --- |
| [Built-in Effects Guide](docs/Built-in%20effects.md#current-branch-setup) | Frame-generation chains, HDR conversion, and shared settings |
| [Frame Sync Guide](docs/FRAME_SYNC_GUIDE.md) | Pacing modes, cursor refresh, RTSS integration, and VRR |
| [Third-Party & Redistribution](docs/THIRD_PARTY_AND_REDISTRIBUTION.md) | Dependencies, licenses, and build boundaries |
| [Experimental Docs](docs/experimental/README.md) | Feature designs, baselines, and development records |
| [Build & Packaging Script](scripts/Build-Release.ps1) | Release build and packaging automation |
| [MagpieFX Format](<docs/MagpieFX (EN).md>) | Writing custom MagpieFX effects |

## Related Projects & Ecosystem

- **Upstream**: [Blinue/Magpie](https://github.com/Blinue/Magpie) — the official Magpie window-scaling tool that this experimental fork builds upon.
- **Community Ecosystem**: [Veyra (Likely7/Veyra-NRVideo)](https://github.com/Likely7/Veyra-NRVideo) and its community derivatives — dedicated Windows video-player, capture-card, and console/PC streaming enhancement tools exploring similar real-time GPU technologies (DLSSNR, super resolution, HDR, and frame generation) for media and capture workflows.

## Contributions & Acknowledgments

Built on [Blinue/Magpie](https://github.com/Blinue/Magpie) and its contributors' work. Thanks to everyone contributing code, translations, ideas, and testing feedback:

- [HexBen123](https://github.com/HexBen123): Early depth-estimation performance optimization, TensorRT integration guidance, and the [DLSSNR parameter-localization proposal](https://github.com/SAOG0721/Magpie/pull/16).
- [Kristijan1001](https://github.com/Kristijan1001): [Reference implementation for editing effect parameters while scaling](https://github.com/SAOG0721/Magpie/pull/4), which informed the live parameter panel.
- [LCPD15](https://github.com/LCPD15): [1.0× windowed-scaling fix](https://github.com/SAOG0721/Magpie/pull/3) for displaying same-resolution effects at source size.
- [TurnX-alt](https://github.com/TurnX-alt): [Build, UI, and repository consistency improvements](https://github.com/SAOG0721/Magpie/pull/23), including ClangCL build fixes without optional SDKs and consistency checks.
- [konodiodaaaaa1](https://github.com/konodiodaaaaa1): [HDR support and compatibility work](https://github.com/SAOG0721/Magpie/pull/24).
- [Len-huan](https://github.com/Len-huan): DLSSNR weight-preset suggestions and analysis in [issue #73](https://github.com/SAOG0721/Magpie/issues/73).
- [yejincheng420](https://github.com/yejincheng420): Foundational alternating-frame processing idea shared in their [Magpie fork](https://github.com/yejincheng420/Magpie/tree/turing-ampere).
- [elefterian](https://github.com/elefterian): Open-source AMD optical-flow motion refinement patch in [Veyra issue #391](https://github.com/Likely7/Veyra-NRVideo/issues/391#issuecomment-7229480680), which powered Magpie's earlier AMD Optical Flow **Higher Quality** tier.
- [shiquc/Frayxel-Frame-Generation](https://github.com/shiquc/Frayxel-Frame-Generation): Open-source MIT cross-vendor compute-shader frame-generation engine powering `FrayxelFG`.
- **汝家池塘多佩奇**: Contributed the XeSS FG frame-pacing fix.

Contributions via Issues and Pull Requests are welcome. See [Contributors](https://github.com/SAOG0721/Magpie/graphs/contributors) for the full contribution history.

## Star History

<p align="center">
  <a href="https://gittrend.io/repo/SAOG0721/Magpie">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://gittrend.io/api/badge/chart/SAOG0721/Magpie.svg?theme=dark" />
      <source media="(prefers-color-scheme: light)" srcset="https://gittrend.io/api/badge/chart/SAOG0721/Magpie.svg" />
      <img alt="Star History Chart" src="https://gittrend.io/api/badge/chart/SAOG0721/Magpie.svg" width="800" />
    </picture>
  </a>
</p>

## License

Magpie-derived source code is licensed under [GPLv3](LICENSE). Third-party SDKs, models, and runtimes are governed by their own licenses; see [Third-Party and Redistribution Notes](docs/THIRD_PARTY_AND_REDISTRIBUTION.md).
