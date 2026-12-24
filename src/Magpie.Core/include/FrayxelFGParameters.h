#pragma once
#include <cstdint>
#include <limits>
#include <string_view>
#include <type_traits>

namespace Magpie {

inline constexpr std::string_view FRAYXEL_FG_EFFECT_NAME = "FrayxelFG\\Frayxel_FrameGeneration";
inline constexpr std::wstring_view FRAYXEL_FG_EFFECT_NAME_W = L"FrayxelFG\\Frayxel_FrameGeneration";

inline constexpr uint32_t FRAYXEL_FG_MIN_MULTIPLIER = 2;
inline constexpr uint32_t FRAYXEL_FG_MAX_MULTIPLIER = 4;
inline constexpr uint32_t FRAYXEL_FG_DEFAULT_MULTIPLIER = 2;

inline constexpr uint32_t FRAYXEL_FG_MIN_REFRESH_RATIO = 50;
inline constexpr uint32_t FRAYXEL_FG_MAX_REFRESH_RATIO = 100;
inline constexpr uint32_t FRAYXEL_FG_DEFAULT_REFRESH_RATIO = 100;

inline constexpr uint32_t FRAYXEL_FG_MIN_ADAPTIVE_TARGET_FPS = 30;
inline constexpr uint32_t FRAYXEL_FG_MAX_ADAPTIVE_TARGET_FPS = 360;
inline constexpr uint32_t FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_FPS = 120;

inline constexpr uint32_t FRAYXEL_FG_MAX_ADAPTIVE_PHASES = 5;

enum class FrayxelGenerationMode : uint32_t {
	Fixed = 0,
	Adaptive = 1
};

inline constexpr FrayxelGenerationMode FRAYXEL_FG_DEFAULT_GENERATION_MODE =
	FrayxelGenerationMode::Fixed;

enum class FrayxelAdaptiveTargetSource : uint32_t {
	DisplayRefreshRatio = 0,
	CustomFps = 1
};

inline constexpr FrayxelAdaptiveTargetSource FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_SOURCE =
	FrayxelAdaptiveTargetSource::DisplayRefreshRatio;

enum class FrayxelQualityPreset : uint32_t {
	Standard = 0,
	Balanced = 1,
	Performance = 2
};

inline constexpr FrayxelQualityPreset FRAYXEL_FG_DEFAULT_QUALITY_PRESET = FrayxelQualityPreset::Balanced;

struct FrayxelPresetCapabilities {
	bool fullResFlow = true;
	bool fullPrecisionLuma = false;
	bool occlusionEdgeGuard = true;
	bool coloredHudProtection = true;
	bool guardedPan = true;

	constexpr bool operator==(const FrayxelPresetCapabilities&) const noexcept = default;
};

constexpr FrayxelPresetCapabilities GetFrayxelPresetCapabilities(FrayxelQualityPreset preset) noexcept {
	switch (preset) {
	case FrayxelQualityPreset::Standard:
		return { true, true, true, true, true };
	case FrayxelQualityPreset::Performance:
		return { false, false, false, false, false };
	case FrayxelQualityPreset::Balanced:
	default:
		return { true, false, true, true, true };
	}
}

constexpr FrayxelGenerationMode NormalizeFrayxelGenerationMode(FrayxelGenerationMode mode) noexcept {
	switch (mode) {
	case FrayxelGenerationMode::Fixed:
	case FrayxelGenerationMode::Adaptive:
		return mode;
	default:
		return FRAYXEL_FG_DEFAULT_GENERATION_MODE;
	}
}

template<typename T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
constexpr FrayxelGenerationMode NormalizeFrayxelGenerationMode(T value) noexcept {
	if constexpr (std::is_floating_point_v<T>) {
		if (!(value == value) || value < static_cast<T>(0) || value > static_cast<T>(1)) {
			return FRAYXEL_FG_DEFAULT_GENERATION_MODE;
		}
		const auto integer = static_cast<uint32_t>(value);
		if (static_cast<T>(integer) != value) {
			return FRAYXEL_FG_DEFAULT_GENERATION_MODE;
		}
		return NormalizeFrayxelGenerationMode(static_cast<FrayxelGenerationMode>(integer));
	} else {
		if constexpr (std::is_signed_v<T>) {
			if (value < static_cast<T>(0)) {
				return FRAYXEL_FG_DEFAULT_GENERATION_MODE;
			}
		}
		if (value > static_cast<T>(1)) {
			return FRAYXEL_FG_DEFAULT_GENERATION_MODE;
		}
		return NormalizeFrayxelGenerationMode(static_cast<FrayxelGenerationMode>(value));
	}
}

constexpr FrayxelAdaptiveTargetSource NormalizeFrayxelAdaptiveTargetSource(FrayxelAdaptiveTargetSource source) noexcept {
	switch (source) {
	case FrayxelAdaptiveTargetSource::DisplayRefreshRatio:
	case FrayxelAdaptiveTargetSource::CustomFps:
		return source;
	default:
		return FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_SOURCE;
	}
}

template<typename T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
constexpr FrayxelAdaptiveTargetSource NormalizeFrayxelAdaptiveTargetSource(T value) noexcept {
	if constexpr (std::is_floating_point_v<T>) {
		if (!(value == value) || value < static_cast<T>(0) || value > static_cast<T>(1)) {
			return FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_SOURCE;
		}
		const auto integer = static_cast<uint32_t>(value);
		if (static_cast<T>(integer) != value) {
			return FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_SOURCE;
		}
		return NormalizeFrayxelAdaptiveTargetSource(static_cast<FrayxelAdaptiveTargetSource>(integer));
	} else {
		if constexpr (std::is_signed_v<T>) {
			if (value < static_cast<T>(0)) {
				return FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_SOURCE;
			}
		}
		if (value > static_cast<T>(1)) {
			return FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_SOURCE;
		}
		return NormalizeFrayxelAdaptiveTargetSource(static_cast<FrayxelAdaptiveTargetSource>(value));
	}
}

constexpr FrayxelQualityPreset NormalizeFrayxelQualityPreset(FrayxelQualityPreset preset) noexcept {
	switch (preset) {
	case FrayxelQualityPreset::Standard:
	case FrayxelQualityPreset::Balanced:
	case FrayxelQualityPreset::Performance:
		return preset;
	default:
		return FRAYXEL_FG_DEFAULT_QUALITY_PRESET;
	}
}

template<typename T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
constexpr FrayxelQualityPreset NormalizeFrayxelQualityPreset(T value) noexcept {
	if constexpr (std::is_floating_point_v<T>) {
		if (!(value == value) || value < static_cast<T>(0) || value > static_cast<T>(2)) {
			return FRAYXEL_FG_DEFAULT_QUALITY_PRESET;
		}
		const auto integer = static_cast<uint32_t>(value);
		if (static_cast<T>(integer) != value) {
			return FRAYXEL_FG_DEFAULT_QUALITY_PRESET;
		}
		return NormalizeFrayxelQualityPreset(static_cast<FrayxelQualityPreset>(integer));
	} else {
		if constexpr (std::is_signed_v<T>) {
			if (value < static_cast<T>(0)) {
				return FRAYXEL_FG_DEFAULT_QUALITY_PRESET;
			}
		}
		if (value > static_cast<T>(2)) {
			return FRAYXEL_FG_DEFAULT_QUALITY_PRESET;
		}
		return NormalizeFrayxelQualityPreset(static_cast<FrayxelQualityPreset>(value));
	}
}

namespace detail {

template<typename T>
constexpr uint32_t NormalizeClampedUint(T value, uint32_t minValue, uint32_t maxValue, uint32_t defaultValue) noexcept {
	if constexpr (std::is_floating_point_v<T>) {
		if (!(value == value) ||
			value == std::numeric_limits<T>::infinity() ||
			value == -std::numeric_limits<T>::infinity()) {
			return defaultValue;
		}
		if (value <= static_cast<T>(minValue)) {
			return minValue;
		}
		if (value >= static_cast<T>(maxValue)) {
			return maxValue;
		}
		const auto rounded = static_cast<uint32_t>(value + static_cast<T>(0.5));
		return rounded < minValue ? minValue : (rounded > maxValue ? maxValue : rounded);
	} else {
		if (value <= static_cast<T>(minValue)) {
			return minValue;
		}
		if (value >= static_cast<T>(maxValue)) {
			return maxValue;
		}
		return static_cast<uint32_t>(value);
	}
}

} // namespace detail

template<typename T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
constexpr uint32_t NormalizeFrayxelMultiplier(T value) noexcept {
	return detail::NormalizeClampedUint(
		value, FRAYXEL_FG_MIN_MULTIPLIER, FRAYXEL_FG_MAX_MULTIPLIER, FRAYXEL_FG_DEFAULT_MULTIPLIER);
}

template<typename T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
constexpr uint32_t NormalizeFrayxelRefreshRatio(T value) noexcept {
	return detail::NormalizeClampedUint(
		value, FRAYXEL_FG_MIN_REFRESH_RATIO, FRAYXEL_FG_MAX_REFRESH_RATIO, FRAYXEL_FG_DEFAULT_REFRESH_RATIO);
}

template<typename T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
constexpr uint32_t NormalizeFrayxelAdaptiveTargetFps(T value) noexcept {
	return detail::NormalizeClampedUint(
		value, FRAYXEL_FG_MIN_ADAPTIVE_TARGET_FPS, FRAYXEL_FG_MAX_ADAPTIVE_TARGET_FPS, FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_FPS);
}

constexpr double ComputeFrayxelAdaptiveTargetFps(
	FrayxelAdaptiveTargetSource source,
	uint32_t ratioPercent,
	uint32_t customFps,
	double displayHz
) noexcept {
	const auto normalizedSource = NormalizeFrayxelAdaptiveTargetSource(source);
	if (normalizedSource == FrayxelAdaptiveTargetSource::CustomFps) {
		return static_cast<double>(NormalizeFrayxelAdaptiveTargetFps(customFps));
	}
	const double sanitizedDisplayHz =
		(displayHz == displayHz && displayHz >= 10.0 && displayHz <= 1000.0) ? displayHz : 60.0;
	const uint32_t ratio = NormalizeFrayxelRefreshRatio(ratioPercent);
	const double target = sanitizedDisplayHz * (static_cast<double>(ratio) / 100.0);
	return target < 10.0 ? 10.0 : (target > 1000.0 ? 1000.0 : target);
}

constexpr const char* FrayxelGenerationModeName(FrayxelGenerationMode mode) noexcept {
	return NormalizeFrayxelGenerationMode(mode) == FrayxelGenerationMode::Adaptive ? "Adaptive" : "Fixed";
}

constexpr const char* FrayxelAdaptiveTargetSourceName(FrayxelAdaptiveTargetSource source) noexcept {
	return NormalizeFrayxelAdaptiveTargetSource(source) == FrayxelAdaptiveTargetSource::CustomFps
		? "CustomFps"
		: "DisplayRefreshRatio";
}

constexpr const char* FrayxelQualityPresetName(FrayxelQualityPreset preset) noexcept {
	switch (NormalizeFrayxelQualityPreset(preset)) {
	case FrayxelQualityPreset::Standard:
		return "Standard";
	case FrayxelQualityPreset::Performance:
		return "Performance";
	case FrayxelQualityPreset::Balanced:
	default:
		return "Balanced";
	}
}

struct FrayxelFrameGenerationSettings {
	uint32_t multiplier = FRAYXEL_FG_DEFAULT_MULTIPLIER;
	FrayxelQualityPreset qualityPreset = FRAYXEL_FG_DEFAULT_QUALITY_PRESET;
	FrayxelGenerationMode generationMode = FRAYXEL_FG_DEFAULT_GENERATION_MODE;
	FrayxelAdaptiveTargetSource adaptiveTargetSource = FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_SOURCE;
	uint32_t adaptiveRefreshRatio = FRAYXEL_FG_DEFAULT_REFRESH_RATIO;
	uint32_t adaptiveTargetFps = FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_FPS;

	constexpr bool IsAdaptive() const noexcept {
		return NormalizeFrayxelGenerationMode(generationMode) == FrayxelGenerationMode::Adaptive;
	}

	constexpr double ResolveAdaptiveTargetFps(double displayHz) const noexcept {
		return ComputeFrayxelAdaptiveTargetFps(
			adaptiveTargetSource, adaptiveRefreshRatio, adaptiveTargetFps, displayHz);
	}

	constexpr bool operator==(const FrayxelFrameGenerationSettings&) const noexcept = default;
};

} // namespace Magpie
