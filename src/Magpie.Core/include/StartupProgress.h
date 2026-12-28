#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace Magpie {

enum class StartupReason : uint8_t {
	InitialStart,
	ParameterRestart,
	SwitchEffectGroup,
	SwitchRollback,
	ToggleWindowedMode,
	SourceReposition
};

enum class StartupStage : uint8_t {
	ParameterRestart,
	SwitchEffectGroup,
	SwitchRollback,
	ToggleWindowedMode,
	SourceReposition,
	GraphicsInit,
	XeSSFG,
	FSR3FG,
	NvidiaRuntime,
	CaptureInit,
	ShaderCompile,
	DLSSNR,
	DLSSSR,
	XeSSSR,
	FSRUpscaler,
	FSR4Upscaler,
	NvidiaVfx,
	DLSSFG,
	NvidiaVfxFG,
	FrayxelFG,
	AmdOpticalFlow,
	NvidiaOpticalFlow,
	LaminarOpticalFlow,
	OverlayFonts,
	FirstFrameWarmup,
	Completed,
	Cancelled,
	COUNT
};

struct StartupProgressEvent {
	uint64_t sessionId = 0;
	StartupStage stage = StartupStage::GraphicsInit;
	uint32_t step = 0;
	uint32_t total = 0;
	bool active = true;
	uintptr_t targetHwnd = 0;
	std::wstring completionNotice;
};

inline StartupStage ClassifyNativeEffectStartupStage(std::string_view effectName) noexcept {
	if (effectName == "DLSSNR\\DLSSNR_AI_Filter") {
		return StartupStage::DLSSNR;
	}
	if (effectName.starts_with("DLSS\\")) {
		return StartupStage::DLSSSR;
	}
	if (effectName.starts_with("XeSS\\")) {
		return StartupStage::XeSSSR;
	}
	if (effectName.starts_with("FSR4\\")) {
		return StartupStage::FSR4Upscaler;
	}
	if (effectName.starts_with("FSR2\\") || effectName.starts_with("FSR3\\")) {
		return StartupStage::FSRUpscaler;
	}
	if (effectName == "NvidiaVFX\\VFG" || effectName == "NvidiaVFX\\VFX_VFG" || effectName == "NvidiaVFX\\FrameGen") {
		return StartupStage::COUNT;
	}
	if (effectName.starts_with("NvidiaVFX\\") || effectName.starts_with("RTXVideo\\")) {
		return StartupStage::NvidiaVfx;
	}
	return StartupStage::COUNT;
}

inline bool EffectRequiresNvidiaRuntimeStartup(std::string_view effectName) noexcept {
	return effectName.starts_with("DLSS") ||
		effectName.starts_with("RTXVideo\\") ||
		effectName.starts_with("NvidiaVFX\\");
}

} // namespace Magpie
