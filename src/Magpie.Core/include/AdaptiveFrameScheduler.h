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
	// Current frontend FIFO queue depth before scheduling this pair.
	uint32_t pendingQueueDepth = 0;
	// Time spent blocked on downstream FG queue/ring backpressure prior to this capture.
	double downstreamWaitSec = 0.0;
	// True when the capture source already had newer frames queued behind a stall.
	bool captureQueued = false;
	// Mean inter-frame interval measured directly across drained queued frames (0 if unavailable).
	double queuedSourceIntervalSec = 0.0;
	// Optional intentional base-rate period floor (e.g. 1 / FrameSync targetBaseFPS; 0 if unlimited).
	double baseIntervalFloorSec = 0.0;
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

		const double downstreamWaitSec = (std::isfinite(obs.downstreamWaitSec) && obs.downstreamWaitSec > 0.0)
			? obs.downstreamWaitSec : 0.0;
		const double queuedIntervalSec = (std::isfinite(obs.queuedSourceIntervalSec) && obs.queuedSourceIntervalSec > 0.0)
			? obs.queuedSourceIntervalSec : 0.0;
		const double baseFloorSec = (std::isfinite(obs.baseIntervalFloorSec) && obs.baseIntervalFloorSec > 0.0)
			? obs.baseIntervalFloorSec : 0.0;
		const bool wasBackpressured = downstreamWaitSec > 0.0005 || obs.captureQueued;

		// Isolate source cadence from downstream FG queue backpressure so a single
		// startup/hitch stall cannot create a self-sustaining capture-collapse fixed point
		// (T_drain = N / F_target -> rawIntervalSec = T_drain -> N_next = N).
		double effectiveDeltaSec = 0.0;
		if (!wasBackpressured) {
			// Clean unblocked capture: clamp hitch span before folding into EMA so a
			// single stall does not drag cadence down or queue an excessive burst.
			const double hitchClampSec = _hasSourceInterval
				? std::max(HITCH_CLAMP_MULTIPLIER * _smoothedSourceIntervalSec, MIN_HITCH_CLAMP_SECONDS)
				: MIN_HITCH_CLAMP_SECONDS;
			effectiveDeltaSec = std::clamp(obs.rawIntervalSec, 0.0005, hitchClampSec);
			_UpdateCadenceEma(effectiveDeltaSec);
		} else if (queuedIntervalSec > 0.0) {
			// WGC drained multiple queued frames during the stall; their direct spacing
			// reveals the true unthrottled source cadence (bounded below by any active capture cap).
			effectiveDeltaSec = std::clamp(
				std::max(queuedIntervalSec, baseFloorSec), 0.0005, MIN_HITCH_CLAMP_SECONDS);
			_UpdateCadenceEma(effectiveDeltaSec);
		} else if (_hasSourceInterval) {
			// Single-frame dequeue or non-WGC capture after downstream queue wait:
			// never subtract wall-clock wait from source timestamps (clock-domain mismatch)
			// and never let backpressure drag EMA slower. Because rawIntervalSec is an
			// upper bound on true source period, any rawIntervalSec faster than EMA is
			// genuine recovery (e.g. exiting a startup hitch) and may pull EMA faster.
			const double clampedRaw = std::clamp(
				std::max(obs.rawIntervalSec, baseFloorSec), 0.0005, MIN_HITCH_CLAMP_SECONDS);
			if (clampedRaw < _smoothedSourceIntervalSec) {
				_UpdateCadenceEma(clampedRaw);
			}
			effectiveDeltaSec = std::min(clampedRaw, _smoothedSourceIntervalSec);
		} else {
			// First interval after reset while already backpressured (no prior EMA yet):
			// prefer explicit base cap floor or target period over stall-inflated raw delta.
			const double fallbackSec = baseFloorSec > 0.0 ? baseFloorSec : targetPeriodSec;
			effectiveDeltaSec = std::clamp(
				std::min(obs.rawIntervalSec, fallbackSec), 0.0005, MIN_HITCH_CLAMP_SECONDS);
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

		const uint32_t queueExcess = obs.pendingQueueDepth > 1u
			? (obs.pendingQueueDepth - 1u) : 0u;

		// Uniformly fill (and optionally shed) phases on 6x overflow or FIFO backlog
		// (pending >= 2). In healthy steady state (pending <= 1, no overflow), the
		// continuous grid below runs untouched.
		if (overflowedMaxPhases || (queueExcess > 0u && interiorCount > 0u)) {
			const uint32_t basePhases = overflowedMaxPhases ? MAX_PHASES_PER_PAIR : interiorCount;
			const uint32_t reducedPhases = basePhases > queueExcess
				? (basePhases - queueExcess)
				: 0u;
			plan.phaseCount = reducedPhases;
			for (uint32_t i = 0; i < reducedPhases; ++i) {
				plan.times[i] = static_cast<float>(i + 1u) / static_cast<float>(reducedPhases + 1u);
			}
			plan.emitRealCurrent = true;
			plan.updateHistoryOnly = (reducedPhases == 0u);
			// Spread intervals across a slow hitch only when the FIFO is empty; while
			// queued frames exist, keep draining at full target cadence.
			plan.presentInterval = (overflowedMaxPhases && obs.pendingQueueDepth == 0u)
				? SecondsToNs(effectiveDeltaSec / static_cast<double>(MAX_PHASES_PER_PAIR + 1u))
				: SecondsToNs(targetPeriodSec);
			_nextTickOffsetSec = targetPeriodSec;
			_emittedRealLastPair = true;
			return plan;
		}
		if (queueExcess > 0u && emitReal && obs.pendingQueueDepth >= 4u && effectiveDeltaSec < targetPeriodSec) {
			// Fast source (> targetFps) draining deep backlog before passthrough engages:
			// omit this real emission rather than refilling the backed-up FIFO.
			plan.phaseCount = 0u;
			plan.emitRealCurrent = false;
			plan.updateHistoryOnly = true;
			plan.presentInterval = SecondsToNs(targetPeriodSec);
			_nextTickOffsetSec = targetPeriodSec;
			_emittedRealLastPair = false;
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
	void _UpdateCadenceEma(double sampleSec) noexcept {
		if (_hasSourceInterval) {
			_smoothedSourceIntervalSec += (sampleSec - _smoothedSourceIntervalSec) * CADENCE_EMA_ALPHA;
		} else {
			_smoothedSourceIntervalSec = sampleSec;
			_hasSourceInterval = true;
		}
	}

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
