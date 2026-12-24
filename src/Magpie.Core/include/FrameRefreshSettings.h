#pragma once
#include "FramePacingOptions.h"
#include "CursorRefreshSettings.h"
#include <optional>
#include <type_traits>

namespace Magpie {

// Auto is retained only as a legacy serialized value; do not renumber Custom.
enum class ContentFrameRateMode : uint32_t { Source, Auto, Custom };
enum class CursorRefreshMode : uint32_t { Responsive, OriginalOnly, Supplement };
enum class CursorSupplementMode : uint32_t { Auto, Custom };

enum class RenderSyncMode : uint32_t {
	Default = 0,       // Mailbox Present(0, 0): non-blocking, no tearing
	VSync = 1,         // Present(1, 0) (XeSS-FG auto-falls back to 0 per SDK spec)
	AllowTearing = 2,  // Present(0, ALLOW_TEARING) without G-SYNC foreground hook
	VRR = 3            // Present(0, ALLOW_TEARING) + G-SYNC foreground compat + WGC VRR
};

enum class GpuPriorityMode : uint32_t {
	Normal = 0,
	High = 1,
	Realtime = 2
};

enum class CpuPriorityMode : uint32_t {
	Normal = 0,
	AboveNormal = 1,
	High = 2
};

enum class PublicationBufferMode : uint32_t {
	DualSlot = 0,
	SingleSlot = 1
};

inline RenderSyncMode NormalizeRenderSyncMode(uint32_t value) noexcept {
	return value <= static_cast<uint32_t>(RenderSyncMode::VRR)
		? static_cast<RenderSyncMode>(value)
		: RenderSyncMode::Default;
}

inline uint32_t NormalizeTargetFrameQueue(uint32_t value) noexcept {
	return value <= 3u ? value : 0u;
}

inline GpuPriorityMode NormalizeGpuPriorityMode(uint32_t value) noexcept {
	return value <= static_cast<uint32_t>(GpuPriorityMode::Realtime)
		? static_cast<GpuPriorityMode>(value)
		: GpuPriorityMode::Realtime;
}

inline CpuPriorityMode NormalizeCpuPriorityMode(uint32_t value) noexcept {
	return value <= static_cast<uint32_t>(CpuPriorityMode::High)
		? static_cast<CpuPriorityMode>(value)
		: CpuPriorityMode::Normal;
}

inline PublicationBufferMode NormalizePublicationBufferMode(uint32_t value) noexcept {
	return value <= static_cast<uint32_t>(PublicationBufferMode::SingleSlot)
		? static_cast<PublicationBufferMode>(value)
		: PublicationBufferMode::DualSlot;
}

// Saved per profile. Runtime limits are projections of this single model;
// clamping a runtime value must never overwrite the user's saved target.
struct FrameRefreshSettings {
	static constexpr int MinimumEditedRate = 15;
	static constexpr int MaximumEditedRate = 360;
	static constexpr uint32_t MaximumTargetFrameQueue = 3;
	ContentFrameRateMode contentMode = ContentFrameRateMode::Source;
	float contentRate = 60.0f;
	FrameSyncMode pacing = FrameSyncMode::FrontEdge;
	CursorRefreshMode cursorMode = CursorRefreshMode::Supplement;
	CursorSupplementMode cursorSupplement = CursorSupplementMode::Custom;
	float cursorRate = 120.0f;
	bool idleEnabled = false;
	float idleRate = 30.0f;
	// Explicit per-profile opt-in. Do not migrate the dormant global vrr field.
	bool vrrEnabled = false;
	RenderSyncMode syncMode = RenderSyncMode::Default;
	// 0 = Auto (scene-adaptive), 1..3 = explicit max frame latency / pipeline queue target.
	uint32_t targetFrameQueue = 0;
	// Migration-only constraints. Auto must remain dynamic when an old cap
	// coexists with it. Explicit edits to content/cursor mode release these.
	float legacyContentLimit = 0.0f;
	// -1 means absent; 0 remains Auto for an old filter following disabled sync.
	float legacySourceTarget = -1.0f;
	bool legacyLimiterOnly = false;
	bool legacyResponsiveMinimum = false;
	bool operator==(const FrameRefreshSettings&) const = default;

	void SetSyncMode(RenderSyncMode mode) noexcept {
		syncMode = mode;
		vrrEnabled = (mode == RenderSyncMode::VRR);
	}
	void SetVrrEnabled(bool enabled) noexcept {
		vrrEnabled = enabled;
		if (enabled) {
			syncMode = RenderSyncMode::VRR;
		} else if (syncMode == RenderSyncMode::VRR) {
			syncMode = RenderSyncMode::Default;
		}
	}
	bool IsVrrRequested() const noexcept {
		return syncMode == RenderSyncMode::VRR || vrrEnabled;
	}
	bool AllowsTearing() const noexcept {
		return syncMode == RenderSyncMode::AllowTearing || IsVrrRequested();
	}
	bool IsVSyncRequested() const noexcept {
		return syncMode == RenderSyncMode::VSync;
	}

	static float ValidateRate(double value, float fallback = 60.0f) noexcept {
		return std::isfinite(value) && value >= 1 && value <= 1000 ? float(value) : fallback;
	}
	// Quantize explicit user edits only. Preserve legacy saved values and the
	// fractional targets calculated from display refresh / FG multipliers.
	static float ValidateEditedRate(double value, float fallback = 60.0f) noexcept {
		return std::round(std::clamp(ValidateRate(value, fallback),
			float(MinimumEditedRate), float(MaximumEditedRate)));
	}
	bool IsValid() const noexcept {
		return uint32_t(contentMode) <= uint32_t(ContentFrameRateMode::Custom) &&
			uint32_t(cursorMode) <= uint32_t(CursorRefreshMode::Supplement) &&
			uint32_t(cursorSupplement) <= uint32_t(CursorSupplementMode::Custom) &&
			uint32_t(syncMode) <= uint32_t(RenderSyncMode::VRR) &&
			targetFrameQueue <= MaximumTargetFrameQueue &&
			IsValidFrameSyncMode(pacing) && contentRate == ValidateRate(contentRate, -1) &&
			cursorRate == ValidateRate(cursorRate, -1) && idleRate == ValidateRate(idleRate, -1) &&
			(legacyContentLimit == 0 || legacyContentLimit == ValidateRate(legacyContentLimit, -1)) &&
			(legacySourceTarget == -1 || legacySourceTarget == 0 || legacySourceTarget == ValidateRate(legacySourceTarget, -2)) &&
			(!legacyLimiterOnly || contentMode == ContentFrameRateMode::Custom);
	}
	void ContentEdited() noexcept { legacyContentLimit = 0; legacySourceTarget = -1; legacyLimiterOnly = false; }
	void CursorEdited() noexcept { legacyResponsiveMinimum = false; }
	FrameSyncSettings ContentSync() const noexcept {
		const float rate = legacySourceTarget >= 0 && (contentMode == ContentFrameRateMode::Source || legacyLimiterOnly)
			? legacySourceTarget : contentMode == ContentFrameRateMode::Auto ? 0.0f : contentRate;
		return { contentMode != ContentFrameRateMode::Source && !legacyLimiterOnly, rate, pacing };
	}
	std::optional<float> ContentLimit() const noexcept {
		if (legacyLimiterOnly) return contentRate;
		return legacyContentLimit > 0 ? std::optional<float>(legacyContentLimit) : std::nullopt;
	}
	CursorRefreshSettings Cursor() const noexcept {
		return { cursorMode != CursorRefreshMode::Responsive,
			cursorMode == CursorRefreshMode::Supplement ||
				(cursorMode == CursorRefreshMode::Responsive && legacyResponsiveMinimum),
			cursorRate, cursorSupplement == CursorSupplementMode::Auto };
	}
};

inline FrameRefreshSettings NormalizeContentFrameRate(FrameRefreshSettings settings) noexcept {
	if (settings.contentMode == ContentFrameRateMode::Auto) {
		settings.contentMode = ContentFrameRateMode::Source;
		settings.ContentEdited();
	}
	return settings;
}

inline void NormalizeSyncAndVrr(FrameRefreshSettings& settings) noexcept {
	if (settings.syncMode == RenderSyncMode::VRR) {
		settings.vrrEnabled = true;
	} else if (settings.vrrEnabled && settings.syncMode == RenderSyncMode::Default) {
		settings.syncMode = RenderSyncMode::VRR;
	} else {
		settings.vrrEnabled = false;
	}
}

// Saved fields remain the advanced preferences. Simple mode only projects them
// into runtime values; content, idle and VRR remain shared.
inline FrameRefreshSettings EffectiveFrameRefreshSettings(
	FrameRefreshSettings settings, bool simple) noexcept {
	settings = NormalizeContentFrameRate(settings);
	// Keep vrrEnabled and syncMode mutually consistent when projected.
	NormalizeSyncAndVrr(settings);
	if (settings.targetFrameQueue > FrameRefreshSettings::MaximumTargetFrameQueue) {
		settings.targetFrameQueue = 0;
	}
	if (simple) {
		settings.pacing = FrameSyncMode::FrontEdge;
		settings.cursorMode = CursorRefreshMode::Supplement;
		settings.cursorSupplement = CursorSupplementMode::Custom;
		settings.cursorRate = settings.contentMode == ContentFrameRateMode::Custom ? settings.contentRate : 60.0f;
		settings.ContentEdited();
		settings.CursorEdited();
	}
	return settings;
}

// Transactional field merge for stale runtime panels. Independent edits are
// retained; any conflicting edit rejects the entire refresh transaction.
inline bool MergeFrameRefreshSettings(FrameRefreshSettings& current,
	const FrameRefreshSettings& before, const FrameRefreshSettings& after) noexcept {
	if (!after.IsValid()) return false;
	auto merged = current;
	auto merge = [](auto& result, const auto& oldValue, const auto& newValue) {
		if (newValue == oldValue) return true;
		if (result != oldValue && result != newValue) return false;
		result = newValue;
		return true;
	};
#define MERGE_REFRESH(field) if (!merge(merged.field, before.field, after.field)) return false
	MERGE_REFRESH(contentMode); MERGE_REFRESH(contentRate); MERGE_REFRESH(pacing);
	MERGE_REFRESH(cursorMode); MERGE_REFRESH(cursorSupplement); MERGE_REFRESH(cursorRate);
	MERGE_REFRESH(idleEnabled); MERGE_REFRESH(idleRate);
	MERGE_REFRESH(vrrEnabled);
	MERGE_REFRESH(syncMode);
	MERGE_REFRESH(targetFrameQueue);
	MERGE_REFRESH(legacyContentLimit); MERGE_REFRESH(legacyLimiterOnly); MERGE_REFRESH(legacyResponsiveMinimum);
	MERGE_REFRESH(legacySourceTarget);
#undef MERGE_REFRESH
	if (after.syncMode != before.syncMode) {
		merged.vrrEnabled = (merged.syncMode == RenderSyncMode::VRR);
	} else if (after.vrrEnabled != before.vrrEnabled) {
		merged.SetVrrEnabled(merged.vrrEnabled);
	} else {
		NormalizeSyncAndVrr(merged);
	}
	// Compatibility constraints belong to the content/cursor choice as a group.
	// Do not accept a stale removal while a concurrent edit changed that choice.
	if ((after.legacyContentLimit != before.legacyContentLimit || after.legacyLimiterOnly != before.legacyLimiterOnly ||
		after.legacySourceTarget != before.legacySourceTarget) &&
		((current.contentMode != before.contentMode && current.contentMode != after.contentMode) ||
		 (current.contentRate != before.contentRate && current.contentRate != after.contentRate) ||
		 (current.pacing != before.pacing && current.pacing != after.pacing))) return false;
	if (after.legacyResponsiveMinimum != before.legacyResponsiveMinimum &&
		current.cursorMode != before.cursorMode && current.cursorMode != after.cursorMode) return false;
	if (!merged.IsValid()) return false;
	current = merged;
	return true;
}

template<class Options>
void ApplyFrameRefreshSettings(Options& options, const FrameRefreshSettings& settings, bool simple = false) noexcept {
	options.frameRefresh = settings;
	const auto effective = EffectiveFrameRefreshSettings(settings, simple);
	options.syncMode = effective.syncMode;
	options.isVRREnabled = effective.vrrEnabled;
	options.targetFrameQueue = effective.targetFrameQueue;
	const auto sync = effective.ContentSync();
	options.isFrontEdgeSyncEnabled = sync.enabled;
	options.frontEdgeSyncFrameRate = sync.frameRate;
	options.frameSyncMode = sync.mode;
	options.maxFrameRate = effective.ContentLimit();
	// Idle redraw and cursor refresh are managed automatically by the unified
	// 60 Hz floor / follow-source presentation policy.
	options.minFrameRate = 0.0f;
	options.cursorRefresh = CursorRefreshSettings{
		.preferOriginalFrames = true,
		.minimumRefreshEnabled = true,
		.minimumRefreshRate = 60.0f,
		.automaticRefreshRate = false,
		.allowGeneratedFrames = true
	};
}

}
