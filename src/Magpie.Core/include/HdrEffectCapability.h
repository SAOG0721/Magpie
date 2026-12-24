#pragma once
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace Magpie {

enum class EffectHdrCapability {
	NativeHdr,
	HdrComponent,
	SdrOnly
};

inline EffectHdrCapability ClassifyEffectHdrCapability(std::string_view name) noexcept {
	if (name == "Color\\HDR_to_SDR" ||
		name == "Color\\SDR_to_HDR" ||
		name == "RTXVideo\\RTXVideo_HDR") {
		return EffectHdrCapability::HdrComponent;
	}

	// Root / scaling / filtering / color / deband
	if (name == "Bicubic" ||
		name == "Bilinear" ||
		name == "Nearest" ||
		name == "Lanczos" ||
		name == "Jinc" ||
		name == "FrameRate_Filter" ||
		name == "Utility\\FrameRate_Filter" ||
		name == "OKLabImageAdjustment" ||
		name == "ImageAdjustment" ||
		name == "SSimDownscaler" ||
		name == "SGSR" ||
		name == "Deband") {
		return EffectHdrCapability::NativeHdr;
	}

	// Pixel Art (linear / exact-equality HDR-safe)
	if (name == "Pixel Art\\SharpBilinear" ||
		name == "Pixel Art\\Pixellate" ||
		name == "Pixel Art\\MMPX") {
		return EffectHdrCapability::NativeHdr;
	}

	// CAS, FSR 1, Sharpen
	if (name == "CAS\\CAS" ||
		name == "CAS\\CAS_Scaling" ||
		name == "FSR\\FSR_EASU" ||
		name == "FSR\\FSR_RCAS" ||
		name == "Sharpen\\LCAS" ||
		name == "Sharpen\\LumaSharpen" ||
		name == "Sharpen\\AdaptiveSharpen" ||
		name == "Sharpen\\FineSharp") {
		return EffectHdrCapability::NativeHdr;
	}

	// Anti-Aliasing
	if (name == "FXAA\\FXAA_Medium" ||
		name == "FXAA\\FXAA_High" ||
		name == "FXAA\\FXAA_Ultra" ||
		name == "MLAA\\MLAA" ||
		name == "SMAA\\SMAA_Low" ||
		name == "SMAA\\SMAA_Medium" ||
		name == "SMAA\\SMAA_High" ||
		name == "SMAA\\SMAA_Ultra" ||
		name == "SMAA\\SMAA_4x_Experimental" ||
		name == "SMAA\\SMAA_4x_NoJitter_Experimental" ||
		name == "SMAA\\SMAA_T2x_Experimental" ||
		name == "SMAA\\SMAA_T2x_NoJitter_Experimental") {
		return EffectHdrCapability::NativeHdr;
	}

	// Non-CNN Anime4K filters
	if (name == "Anime4K\\Anime4K_Denoise_Bilateral_Mean" ||
		name == "Anime4K\\Anime4K_Denoise_Bilateral_Median" ||
		name == "Anime4K\\Anime4K_Denoise_Bilateral_Mode" ||
		name == "Anime4K\\Anime4K_Thin_HQ") {
		return EffectHdrCapability::NativeHdr;
	}

	// Native SR / NR / FG backends
	if (name == "DLSS\\DLSS_SR" ||
		name == "DLSS\\DLSS_ZeroMV" ||
		name == "DLSS\\DLSS_ZeroMV_Jitter" ||
		name == "DLSS\\DLSS_OpticalFlow" ||
		name == "DLSSNR\\DLSSNR_AI_Filter" ||
		name == "FSR2\\FSR2_SR" ||
		name == "FSR3\\FSR3_SR" ||
		name == "FSR4\\FSR4_SR" ||
		name == "XeSS\\XeSS_SR" ||
		name == "NIS\\NIS" ||
		name == "NIS\\NVSharpen" ||
		name == "DLSSFG\\DLSS_FrameGeneration" ||
		name == "XeSSFG\\XeSS_FrameGeneration" ||
		name == "FSR3FG\\FSR3_FrameGeneration" ||
		name == "FrayxelFG\\Frayxel_FrameGeneration") {
		return EffectHdrCapability::NativeHdr;
	}

	return EffectHdrCapability::SdrOnly;
}

inline EffectHdrCapability ClassifyEffectHdrCapability(std::wstring_view name) noexcept {
	// All built-in effect IDs are pure ASCII; non-ASCII IDs are custom user shaders (SdrOnly).
	if (name.empty() || name.size() > 128) {
		return EffectHdrCapability::SdrOnly;
	}
	char ascii[128];
	for (size_t i = 0; i < name.size(); ++i) {
		const wchar_t ch = name[i];
		if (ch > 0x7F) {
			return EffectHdrCapability::SdrOnly;
		}
		ascii[i] = static_cast<char>(ch);
	}
	return ClassifyEffectHdrCapability(std::string_view(ascii, name.size()));
}

template<class Effects>
inline bool AreAllEffectsNativeHdr(const Effects& effects) noexcept {
	if (effects.empty()) {
		return false;
	}
	for (const auto& effect : effects) {
		if (ClassifyEffectHdrCapability(effect.name) != EffectHdrCapability::NativeHdr) {
			return false;
		}
	}
	return true;
}

struct SdrWrapSpan {
	size_t start = 0;
	size_t end = 0;
};

inline std::vector<SdrWrapSpan> ComputeUnwrappedSdrSpans(
	const std::vector<EffectHdrCapability>& caps,
	const std::vector<bool>& inputIsHdr
) {
	std::vector<SdrWrapSpan> spans;
	const size_t n = caps.size() < inputIsHdr.size() ? caps.size() : inputIsHdr.size();
	size_t i = 0;
	while (i < n) {
		if (caps[i] == EffectHdrCapability::SdrOnly && inputIsHdr[i]) {
			const size_t start = i;
			while (i + 1 < n && caps[i + 1] == EffectHdrCapability::SdrOnly && inputIsHdr[i + 1]) {
				++i;
			}
			spans.push_back({ start, i });
		}
		++i;
	}
	return spans;
}

} // namespace Magpie
