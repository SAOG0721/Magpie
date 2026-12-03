#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>

namespace Magpie {

// Frontend-owned policy governing IdlePassthrough <-> ActiveFG admission and
// standalone overlay/cursor refresh eligibility for single-swapchain native-UI
// frame generation presenters (e.g. XeSS-FG Direction 3).
//
// Design contract:
// - Starts in IdlePassthrough so static/sparse windows keep full display-Hz
//   cursor & overlay responsiveness with zero initial lockout.
// - Entering ActiveFG from IdlePassthrough requires sustained consecutive fresh
//   content frames (ACTIVE_ENTRY_CONSECUTIVE_FRAMES with gaps <= ACTIVE_ENTRY_MAX_GAP_MS)
//   so single-frame hovers, blinking carets, and 1-10 FPS UI redraws never
//   trigger ActiveFG thrashing or 500 ms cursor freezes.
// - While in ActiveFG, active cursor/overlay demand falls back to IdlePassthrough
//   using a cadence-adaptive threshold (clamp(2.2 * smoothedMs, 75ms, 180ms))
//   rather than a rigid 500 ms lock, preserving steady 15-120 FPS workloads
//   while recovering cursor responsiveness within ~75-147 ms when content pauses.
// - Urgent overlay interactions (clicks, toolbar/slider drags, pending actions)
//   bypass long lockouts and keep <60 FPS sources in IdlePassthrough while active.
class NativeUiIdlePolicy {
public:
	using Clock = std::chrono::steady_clock;
	using Duration = std::chrono::nanoseconds;

	static constexpr uint32_t ACTIVE_ENTRY_CONSECUTIVE_FRAMES = 3;
	static constexpr double ACTIVE_ENTRY_MAX_GAP_MS = 85.0;
	static constexpr double SMOOTH_MIN_GAP_MS = 2.0;
	static constexpr double SMOOTH_MAX_GAP_MS = 120.0;
	static constexpr double SMOOTH_ALPHA = 0.25;
	static constexpr double UI_DEMAND_GAP_MULTIPLIER = 2.2;
	static constexpr double UI_DEMAND_DEFAULT_MS = 85.0;
	static constexpr double UI_DEMAND_MIN_IDLE_MS = 75.0;
	static constexpr double UI_DEMAND_MAX_IDLE_MS = 180.0;
	static constexpr double PASSIVE_IDLE_MS = 500.0;
	static constexpr double HIGH_FPS_SMOOTH_THRESHOLD_MS = 18.0;
	static constexpr double URGENT_OVERLAY_GRACE_MS = 16.0;
	static constexpr double URGENT_OVERLAY_HOLD_MS = 200.0;

	void Reset() noexcept {
		*this = {};
	}

	bool IsInActiveFg() const noexcept {
		return _inActiveFg;
	}

	double SmoothedIntervalMs() const noexcept {
		return _hasSmoothedInterval ? _smoothedIntervalMs : 0.0;
	}

	// Read-only decision before BeginFrame/BeginIdleFrame. Only commit via
	// ObserveContentSubmitted / OnIdleSubmitted after submission succeeds.
	bool PeekShouldRunActiveFgForContent(
		Clock::time_point now,
		bool urgentOverlayActive
	) const noexcept {
		const double gapMs = _hasLastContent
			? std::chrono::duration<double, std::milli>(now - _lastFreshContent).count()
			: 0.0;
		const bool hasHighFpsSource = _hasSmoothedInterval &&
			_smoothedIntervalMs <= HIGH_FPS_SMOOTH_THRESHOLD_MS;

		if (urgentOverlayActive && !hasHighFpsSource) {
			return false;
		}
		if (!_inActiveFg && _hasLastUrgentOverlay && !hasHighFpsSource) {
			const double sinceUrgentMs = std::chrono::duration<double, std::milli>(
				now - _lastUrgentOverlay).count();
			if (sinceUrgentMs < URGENT_OVERLAY_HOLD_MS) {
				return false;
			}
		}
		if (_inActiveFg) {
			return true;
		}
		const uint32_t nextConsecutive = (_hasLastContent && gapMs >= 0.0 && gapMs <= ACTIVE_ENTRY_MAX_GAP_MS)
			? (_consecutiveRapidFrames + 1u)
			: 1u;
		return nextConsecutive >= ACTIVE_ENTRY_CONSECUTIVE_FRAMES;
	}

	void ObserveContentSubmitted(
		Clock::time_point now,
		bool ranActiveFg,
		bool urgentOverlayActive
	) noexcept {
		const double gapMs = _hasLastContent
			? std::chrono::duration<double, std::milli>(now - _lastFreshContent).count()
			: 0.0;
		if (_hasLastContent && gapMs >= SMOOTH_MIN_GAP_MS && gapMs <= SMOOTH_MAX_GAP_MS) {
			_smoothedIntervalMs = _hasSmoothedInterval
				? (_smoothedIntervalMs * (1.0 - SMOOTH_ALPHA) + gapMs * SMOOTH_ALPHA)
				: gapMs;
			_hasSmoothedInterval = true;
		}
		if (urgentOverlayActive) {
			_lastUrgentOverlay = now;
			_hasLastUrgentOverlay = true;
		}
		if (ranActiveFg) {
			_inActiveFg = true;
			_consecutiveRapidFrames = ACTIVE_ENTRY_CONSECUTIVE_FRAMES;
		} else {
			_inActiveFg = false;
			const bool hasHighFpsSource = _hasSmoothedInterval &&
				_smoothedIntervalMs <= HIGH_FPS_SMOOTH_THRESHOLD_MS;
			if (urgentOverlayActive && !hasHighFpsSource) {
				_consecutiveRapidFrames = 0;
			} else if (_hasLastContent && gapMs >= 0.0 && gapMs <= ACTIVE_ENTRY_MAX_GAP_MS) {
				_consecutiveRapidFrames = std::min(_consecutiveRapidFrames + 1u, ACTIVE_ENTRY_CONSECUTIVE_FRAMES);
			} else {
				_consecutiveRapidFrames = 1u;
			}
		}
		_lastFreshContent = now;
		_hasLastContent = true;
	}

	void OnIdleSubmitted(Clock::time_point now, bool urgentOverlayActive = false) noexcept {
		if (_inActiveFg) {
			_inActiveFg = false;
			_consecutiveRapidFrames = 0;
		}
		if (urgentOverlayActive) {
			_lastUrgentOverlay = now;
			_hasLastUrgentOverlay = true;
		}
	}

	void NoteUrgentOverlay(Clock::time_point now) noexcept {
		_lastUrgentOverlay = now;
		_hasLastUrgentOverlay = true;
	}

	Duration TimeUntilStandaloneOverlay(
		Clock::time_point now,
		bool hasUiDemand,
		bool urgentOverlayActive
	) const noexcept {
		if (!_inActiveFg || !_hasLastContent) {
			return Duration::zero();
		}
		const double elapsedMs = std::chrono::duration<double, std::milli>(
			now - _lastFreshContent).count();
		if (urgentOverlayActive) {
			const bool hasHighFpsSource = _hasSmoothedInterval &&
				_smoothedIntervalMs <= HIGH_FPS_SMOOTH_THRESHOLD_MS;
			if (!hasHighFpsSource || elapsedMs >= URGENT_OVERLAY_GRACE_MS) {
				return Duration::zero();
			}
			return _MsToDuration(URGENT_OVERLAY_GRACE_MS - std::max(0.0, elapsedMs));
		}
		const double thresholdMs = hasUiDemand
			? (_hasSmoothedInterval
				? std::clamp(_smoothedIntervalMs * UI_DEMAND_GAP_MULTIPLIER,
					UI_DEMAND_MIN_IDLE_MS, UI_DEMAND_MAX_IDLE_MS)
				: UI_DEMAND_DEFAULT_MS)
			: PASSIVE_IDLE_MS;
		if (elapsedMs >= thresholdMs) {
			return Duration::zero();
		}
		return _MsToDuration(thresholdMs - std::max(0.0, elapsedMs));
	}

	bool CanRenderStandaloneOverlay(
		Clock::time_point now,
		bool hasUiDemand,
		bool urgentOverlayActive
	) const noexcept {
		return TimeUntilStandaloneOverlay(now, hasUiDemand, urgentOverlayActive) <= Duration::zero();
	}

private:
	static Duration _MsToDuration(double ms) noexcept {
		if (ms <= 0.0) {
			return Duration::zero();
		}
		return std::chrono::duration_cast<Duration>(std::chrono::duration<double, std::milli>(ms));
	}

	Clock::time_point _lastFreshContent{};
	Clock::time_point _lastUrgentOverlay{};
	double _smoothedIntervalMs = 0.0;
	uint32_t _consecutiveRapidFrames = 0;
	bool _hasLastContent = false;
	bool _hasLastUrgentOverlay = false;
	bool _hasSmoothedInterval = false;
	bool _inActiveFg = false;
};

}
