#pragma once
#include <cmath>
#include <cstdint>
#include <optional>

namespace Magpie {

enum class RtssScope : uint32_t { None, Global, Target };
// Custom (0) is retained solely as a legacy serialized enum value for config migration.
enum class RtssRateMode : uint32_t { Custom = 0, ContentSync = 1 };
enum class RtssExitPolicy : uint32_t { KeepChanges, RestoreOriginal };

// Preferences only. External snapshots and process identities belong to a session.
struct RtssSettings {
	RtssScope scope = RtssScope::None;
	RtssRateMode rateMode = RtssRateMode::ContentSync;
	RtssExitPolicy exitPolicy = RtssExitPolicy::RestoreOriginal;
	// Independent simple-mode intent; advanced preferences remain untouched.
	bool simpleContentSync = false;
	bool operator==(const RtssSettings&) const = default;
	bool IsValid() const noexcept {
		return uint32_t(scope) <= uint32_t(RtssScope::Target) &&
			rateMode == RtssRateMode::ContentSync &&
			uint32_t(exitPolicy) <= uint32_t(RtssExitPolicy::RestoreOriginal);
	}
	uint32_t ResolveRate(uint32_t contentRate) const noexcept {
		return (IsValid() && scope != RtssScope::None && rateMode == RtssRateMode::ContentSync && contentRate > 0) ? contentRate : 0;
	}
	std::optional<uint32_t> ResolveRate(bool fixedContent, double effectiveBaseRate) const noexcept {
		if (!IsValid() || scope == RtssScope::None || rateMode != RtssRateMode::ContentSync) return std::nullopt;
		if (!fixedContent || !std::isfinite(effectiveBaseRate) || effectiveBaseRate < 1 || effectiveBaseRate > 1000)
			return std::nullopt;
		return uint32_t(std::round(effectiveBaseRate));
	}
};

inline RtssSettings EffectiveRtssSettings(const RtssSettings& settings, bool /*simpleFrameRefresh*/) noexcept {
	RtssSettings result = settings;
	if (!result.IsValid() || result.scope == RtssScope::None) {
		result.scope = RtssScope::None;
	}
	if (uint32_t(result.exitPolicy) > uint32_t(RtssExitPolicy::RestoreOriginal)) {
		result.exitPolicy = RtssExitPolicy::RestoreOriginal;
	}
	result.rateMode = RtssRateMode::ContentSync;
	return result;
}

}
