#pragma once
#include "FrayxelFGParameters.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace Magpie {

struct AdaptiveFrameObservation {
	// Measured source pair duration in seconds (<= 0 on first frame or unknown).
	double rawIntervalSec = 0.0;
	// Requested adaptive target output FPS (from ComputeFrayxelAdaptiveTargetFps).
	double targetFps = 120.0;
	// Active output monitor refresh rate in Hz.
	double displayHz = 60.0;
	// True when DXGI tearing / VRR is active; false clamps target <= displayHz.
	bool allowTearingOrVrr = false;
	// True on warmup, capture sequence reset, focus loss, or resize discontinuity.
	bool forceReset = false;
};

struct AdaptivePhasePlan {
	uint32_t phaseCount = 0;
	std::array<float, FRAYXEL_FG_MAX_ADAPTIVE_PHASES> times{};
	bool emitRealCurrent = true;
	bool passthrough = false;
	bool resetHistory = false;
	bool updateHistoryOnly = false;
	double effectiveTargetFps = 60.0;
	std::chrono::nanoseconds presentInterval{ 16'666'667 };
};

// Pure, D3D11-free continuous phase-grid scheduler for Path A Adaptive Target-FPS FG.
// Converts variable source frame intervals into strictly increasing interior phases
// in (0, 1) aligned to the target output period, with endpoint snapping, passthrough
// hysteresis, hitch clamping, and non-tearing display refresh clamping.
class AdaptiveFrameScheduler {
public:
	static constexpr double ENDPOINT_SNAP_LOW = 0.06;
	static constexpr double ENDPOINT_SNAP_HIGH = 0.94;
	static constexpr double PASSTHROUGH_ENTER_RATIO = 0.98;
	static constexpr double PASSTHROUGH_EXIT_RATIO = 0.94;
	static constexpr double PAUSE_RESET_SECONDS = 0.250;
	static constexpr double MIN_HITCH_CLAMP_SECONDS = 0.050;
	static constexpr double HITCH_CLAMP_MULTIPLIER = 2.5;
	static constexpr double CADENCE_EMA_ALPHA = 0.20;
	static constexpr uint32_t MAX_PHASES_PER_PAIR = FRAYXEL_FG_MAX_ADAPTIVE_PHASES;

	void Reset() noexcept {
		*this = {};
	}

	void ResetPhasePreservingCadence() noexcept {
		_hasNextTick = false;
		_nextTickOffsetSec = 0.0;
		_emittedRealLastPair = true;
	}

	bool IsPassthroughActive() const noexcept {
		return _passthroughActive;
	}

	double SmoothedSourceIntervalSec() const noexcept {
		return _smoothedSourceIntervalSec;
	}

	AdaptivePhasePlan PlanNextPair(const AdaptiveFrameObservation& obs) noexcept {
		AdaptivePhasePlan plan{};

		const double displayHz = SanitizeRate(obs.displayHz, 60.0);
		const double requestedTarget = SanitizeRate(obs.targetFps, displayHz);
		const double effectiveTarget = obs.allowTearingOrVrr
			? requestedTarget
			: std::min(requestedTarget, displayHz);
		const double targetPeriodSec = 1.0 / effectiveTarget;
		plan.effectiveTargetFps = effectiveTarget;
		plan.presentInterval = SecondsToNs(targetPeriodSec);

		const bool invalidOrPause = obs.forceReset ||
			!std::isfinite(obs.rawIntervalSec) ||
			obs.rawIntervalSec <= 0.0 ||
			obs.rawIntervalSec >= PAUSE_RESET_SECONDS;
		if (invalidOrPause) {
			_smoothedSourceIntervalSec = 0.0;
			_hasSourceInterval = false;
			_passthroughActive = false;
			_hasNextTick = true;
			_nextTickOffsetSec = targetPeriodSec;
			_emittedRealLastPair = true;

			plan.phaseCount = 0;
			plan.emitRealCurrent = true;
			plan.passthrough = false;
			plan.resetHistory = true;
			plan.updateHistoryOnly = true;
			return plan;
		}

		// Clamp hitch span before folding into EMA so a single stall does not
		// drag cadence down or queue an excessive burst.
		const double hitchClampSec = _hasSourceInterval
			? std::max(HITCH_CLAMP_MULTIPLIER * _smoothedSourceIntervalSec, MIN_HITCH_CLAMP_SECONDS)
			: MIN_HITCH_CLAMP_SECONDS;
		const double effectiveDeltaSec = std::clamp(obs.rawIntervalSec, 0.0005, hitchClampSec);

		if (_hasSourceInterval) {
			_smoothedSourceIntervalSec += (effectiveDeltaSec - _smoothedSourceIntervalSec) * CADENCE_EMA_ALPHA;
		} else {
			_smoothedSourceIntervalSec = effectiveDeltaSec;
			_hasSourceInterval = true;
		}

		const double smoothedSourceFps = 1.0 / std::max(_smoothedSourceIntervalSec, 1e-4);
		if (!_passthroughActive) {
			if (smoothedSourceFps >= effectiveTarget * PASSTHROUGH_ENTER_RATIO) {
				_passthroughActive = true;
			}
		} else {
			if (smoothedSourceFps < effectiveTarget * PASSTHROUGH_EXIT_RATIO) {
				_passthroughActive = false;
				// Re-anchor grid cleanly from the previously displayed real frame.
				_hasNextTick = true;
				_nextTickOffsetSec = targetPeriodSec;
				_emittedRealLastPair = true;
			}
		}

		if (_passthroughActive) {
			_hasNextTick = true;
			_nextTickOffsetSec = targetPeriodSec;
			_emittedRealLastPair = true;

			plan.phaseCount = 0;
			plan.emitRealCurrent = true;
			plan.passthrough = true;
			plan.resetHistory = false;
			plan.updateHistoryOnly = true;
			plan.presentInterval = std::chrono::nanoseconds::zero();
			return plan;
		}

		if (!_hasNextTick || _nextTickOffsetSec <= 0.0) {
			_nextTickOffsetSec = targetPeriodSec;
			_hasNextTick = true;
		}

		// Walk the continuous output grid across (0, effectiveDeltaSec].
		// Any tick landing within +/-6% of B snaps to exact real frame B.
		const double tailSnapStart = effectiveDeltaSec * ENDPOINT_SNAP_HIGH;
		const double tailSnapEnd = effectiveDeltaSec * (1.0 + ENDPOINT_SNAP_LOW);

		double u = _nextTickOffsetSec;
		uint32_t interiorCount = 0;
		bool overflowedMaxPhases = false;
		bool emitReal = false;
		float lastPhase = 0.0f;

		while (u <= tailSnapEnd + 1e-9) {
			const double t = u / effectiveDeltaSec;
			if (u >= tailSnapStart - 1e-9) {
				emitReal = true;
				u += targetPeriodSec;
				break;
			}
			if (t <= ENDPOINT_SNAP_LOW) {
				if (_emittedRealLastPair) {
					// Real frame A was already displayed at t=0; skip near-duplicate.
					u += targetPeriodSec;
					continue;
				}
				// Frame A was not directly displayed (sudden slowdown after an interior tick);
				// clamp slightly above the lower snap threshold to keep strictly increasing phase.
				const float clamped = static_cast<float>(ENDPOINT_SNAP_LOW + 0.001);
				if (interiorCount < MAX_PHASES_PER_PAIR) {
					if (clamped > lastPhase && clamped < 1.0f) {
						plan.times[interiorCount++] = clamped;
						lastPhase = clamped;
					}
				} else {
					overflowedMaxPhases = true;
				}
				u += targetPeriodSec;
				continue;
			}

			if (interiorCount < MAX_PHASES_PER_PAIR) {
				const float tf = static_cast<float>(t);
				if (tf > lastPhase && tf < 1.0f) {
					plan.times[interiorCount++] = tf;
					lastPhase = tf;
				}
			} else {
				overflowedMaxPhases = true;
			}
			u += targetPeriodSec;
		}

		if (overflowedMaxPhases) {
			// Cap at 5 evenly spaced phases + real B (6x ceiling) and spread their
			// presentation intervals evenly across the slow frame to prevent a tail freeze.
			plan.phaseCount = MAX_PHASES_PER_PAIR;
			for (uint32_t i = 0; i < MAX_PHASES_PER_PAIR; ++i) {
				plan.times[i] = static_cast<float>(i + 1u) / static_cast<float>(MAX_PHASES_PER_PAIR + 1u);
			}
			plan.emitRealCurrent = true;
			plan.updateHistoryOnly = false;
			plan.presentInterval = SecondsToNs(effectiveDeltaSec / static_cast<double>(MAX_PHASES_PER_PAIR + 1u));
			_nextTickOffsetSec = targetPeriodSec;
			_emittedRealLastPair = true;
			return plan;
		}

		// Carry remaining offset into the next pair; keep strictly positive.
		_nextTickOffsetSec = std::max(u - effectiveDeltaSec, 1e-6);
		if (_nextTickOffsetSec > targetPeriodSec) {
			_nextTickOffsetSec = targetPeriodSec;
		}

		plan.phaseCount = interiorCount;
		plan.emitRealCurrent = emitReal;
		plan.updateHistoryOnly = (interiorCount == 0u);
		_emittedRealLastPair = emitReal;
		return plan;
	}

private:
	static double SanitizeRate(double hz, double fallback) noexcept {
		return (std::isfinite(hz) && hz >= 10.0 && hz <= 1000.0) ? hz : fallback;
	}

	static std::chrono::nanoseconds SecondsToNs(double seconds) noexcept {
		if (!std::isfinite(seconds) || seconds <= 0.0) {
			return std::chrono::nanoseconds::zero();
		}
		return std::chrono::nanoseconds(static_cast<int64_t>(seconds * 1'000'000'000.0 + 0.5));
	}

	double _smoothedSourceIntervalSec = 0.0;
	double _nextTickOffsetSec = 0.0;
	bool _hasSourceInterval = false;
	bool _hasNextTick = false;
	bool _passthroughActive = false;
	bool _emittedRealLastPair = true;
};

struct PresentedFrameCountDecision {
	bool shouldRecord = false;
	bool countRealFrame = false;
};

// Filters presented content slots for PresentationFrameRate so that:
// - Duplicate non-generated submissions for the same capture frameId are suppressed.
// - In non-Adaptive modes, real FPS is counted once on the non-generated frame for each frameId.
// - In Adaptive FG mode (where real frame B may be omitted or snapped after generated frames),
//   every newly presented generated or real content slot counts toward total FPS while real FPS
//   is counted at most once per unique capture frameId (on whichever presented slot arrives first).
class PresentedFrameCountFilter {
public:
	constexpr void Reset() noexcept {
		_lastCountedRealFrameId = 0;
		_lastCountedNonGeneratedFrameId = 0;
	}

	constexpr bool ShouldRecord(uint64_t captureFrameId, bool generatedFrame) const noexcept {
		if (captureFrameId == 0) {
			return false;
		}
		return generatedFrame || captureFrameId != _lastCountedNonGeneratedFrameId;
	}

	constexpr PresentedFrameCountDecision Record(
		uint64_t captureFrameId,
		bool generatedFrame,
		bool adaptiveMode,
		bool presented
	) noexcept {
		if (!ShouldRecord(captureFrameId, generatedFrame)) {
			return {};
		}
		const bool newNonGeneratedFrame = !generatedFrame &&
			captureFrameId != _lastCountedNonGeneratedFrameId;
		const bool countRealFrame = adaptiveMode
			? (captureFrameId != _lastCountedRealFrameId && presented)
			: (!generatedFrame && presented);
		if (countRealFrame) {
			_lastCountedRealFrameId = captureFrameId;
		}
		if (newNonGeneratedFrame && presented) {
			_lastCountedNonGeneratedFrameId = captureFrameId;
		}
		return { true, countRealFrame };
	}

private:
	uint64_t _lastCountedRealFrameId = 0;
	uint64_t _lastCountedNonGeneratedFrameId = 0;
};

} // namespace Magpie
