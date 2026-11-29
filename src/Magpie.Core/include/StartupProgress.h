#pragma once
#include <cstdint>
#include <string_view>

namespace Magpie {

enum class StartupStage : uint8_t {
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
	AmdOpticalFlow,
	NvidiaOpticalFlow,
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
};

inline StartupStage ClassifyNativeEffectStartupStage(std::string_view effectName) noexcept {
	if (effectName == "DLSSNR\\DLSSNR_AI_Filter") {
		return StartupStage::DLSSNR;
	}
	if (effectName == "DLSS\\DLSS_SR") {
		return StartupStage::DLSSSR;
	}
	if (effectName == "XeSS\\XeSS_SR") {
		return StartupStage::XeSSSR;
	}
	if (effectName == "FSR4\\FSR4_SR") {
		return StartupStage::FSR4Upscaler;
	}
	if (effectName == "FSR2\\FSR2_SR" || effectName == "FSR3\\FSR3_SR") {
		return StartupStage::FSRUpscaler;
	}
	if (effectName == "NvidiaVFX\\VFX_VFG" || effectName == "NvidiaVFX\\FrameGen") {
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
