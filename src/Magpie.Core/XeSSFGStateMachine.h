#pragma once
#include <algorithm>
#include <cstdint>

namespace Magpie {

enum class XeSSFGState : uint8_t {
	ActiveFG,
	IdlePassthrough,
	DegradedPassthrough,
	FatalDeviceLost
};

enum class XeSSFGStallAction : uint8_t {
	DeferSkip,
	RetryKeepWaiting,
	WarnAndRetry,
	EscalateWatchdogFatal
};

struct XeSSFGFrameInput {
	bool explicitIdleFrame = false;
	bool sourceResetRequested = false;
	double gapSinceLastContentMs = 0.0;
	bool geometryOrResizeReset = false;
};

struct XeSSFGFramePlan {
	bool shouldRunFG = false;
	bool transitionToIdle = false;
	bool transitionToActive = false;
	bool resetHistory = false;
	bool skipTimingAndTagging = true;
};

// Pure state machine and fault-escalation policy for XeSS-FG presentation.
// No Win32/D3D/SDK dependencies so every edge case can be unit-tested offline.
//
// Policy contract (Option A):
// - No low-FPS auto-disengage hysteresis: steady 15-20 FPS heavy workloads
//   (e.g., DLSSNR + optical flow) remain cleanly in ActiveFG.
// - A single cadence/loading gap >= 500 ms triggers resetHistory = true on the
//   resuming content frame without toggling FG or draining the GPU queue.
// - Only explicit BeginIdleFrame (when user enables minFrameRate > 0) enters
//   IdlePassthrough, and idle transition timeouts defer instead of failing.
class XeSSFGStateMachine {
public:
	static constexpr double RESET_GAP_MS = 500.0;
	static constexpr uint32_t CONSECUTIVE_SDK_FAILURES_TO_DEGRADE = 3;
	static constexpr uint64_t BACKPRESSURE_WARN_MS = 2000;
	static constexpr uint64_t BACKPRESSURE_WARN_INTERVAL_MS = 5000;
	static constexpr uint64_t UNRECOVERABLE_WATCHDOG_MS = 20000;

	XeSSFGState State() const noexcept { return _state; }
	bool IsFatal() const noexcept { return _state == XeSSFGState::FatalDeviceLost; }
	bool IsFrameGenActive() const noexcept { return _state == XeSSFGState::ActiveFG; }
	uint32_t ConsecutiveSdkFailures() const noexcept { return _consecutiveSdkFailures; }

	XeSSFGFramePlan PlanFrame(const XeSSFGFrameInput& in) const noexcept {
		XeSSFGFramePlan plan{};
		if (_state == XeSSFGState::FatalDeviceLost) {
			return plan;
		}
		if (_state == XeSSFGState::DegradedPassthrough) {
			plan.shouldRunFG = false;
			plan.skipTimingAndTagging = true;
			return plan;
		}

		if (in.explicitIdleFrame) {
			plan.shouldRunFG = false;
			plan.transitionToIdle = (_state == XeSSFGState::ActiveFG);
			plan.skipTimingAndTagging = true;
			return plan;
		}

		plan.shouldRunFG = true;
		plan.transitionToActive = (_state == XeSSFGState::IdlePassthrough);
		plan.skipTimingAndTagging = false;
		plan.resetHistory = _pendingReset ||
			in.sourceResetRequested ||
			in.geometryOrResizeReset ||
			plan.transitionToActive ||
			(in.gapSinceLastContentMs >= RESET_GAP_MS);
		return plan;
	}

	void CommitIdleTransition(bool enteredIdle) noexcept {
		if (_state == XeSSFGState::FatalDeviceLost || _state == XeSSFGState::DegradedPassthrough) {
			return;
		}
		if (enteredIdle) {
			_state = XeSSFGState::IdlePassthrough;
		} else {
			_state = XeSSFGState::ActiveFG;
			_pendingReset = true;
		}
	}

	void OnFrameTagged(bool tagSucceeded) noexcept {
		if (tagSucceeded) {
			_pendingReset = false;
		} else {
			_pendingReset = true;
		}
	}

	void RequestHistoryReset() noexcept {
		_pendingReset = true;
	}

	// Returns true on the exact transition into DegradedPassthrough.
	bool OnSdkPresentStatus(bool succeeded) noexcept {
		if (_state != XeSSFGState::ActiveFG) {
			return false;
		}
		if (succeeded) {
			_consecutiveSdkFailures = 0;
			return false;
		}
		_pendingReset = true;
		++_consecutiveSdkFailures;
		if (_consecutiveSdkFailures >= CONSECUTIVE_SDK_FAILURES_TO_DEGRADE) {
			_state = XeSSFGState::DegradedPassthrough;
			return true;
		}
		return false;
	}

	void OnProgressObserved(uint64_t progressToken) noexcept {
		_lastProgressToken = progressToken;
		_stallActive = false;
		_stallStartMs = 0;
		_lastWarnMs = 0;
	}

	XeSSFGStallAction OnFenceWaitTimeout(
		uint64_t nowMs,
		uint64_t observedProgressToken,
		bool isIdleTransition
	) noexcept {
		if (isIdleTransition) {
			return XeSSFGStallAction::DeferSkip;
		}
		if (!_stallActive || observedProgressToken != _lastProgressToken) {
			_stallActive = true;
			_stallStartMs = nowMs;
			_lastProgressToken = observedProgressToken;
			_lastWarnMs = 0;
			return XeSSFGStallAction::RetryKeepWaiting;
		}
		const uint64_t stalledMs = nowMs >= _stallStartMs ? (nowMs - _stallStartMs) : 0;
		if (stalledMs >= UNRECOVERABLE_WATCHDOG_MS) {
			_state = XeSSFGState::FatalDeviceLost;
			return XeSSFGStallAction::EscalateWatchdogFatal;
		}
		if (stalledMs >= BACKPRESSURE_WARN_MS &&
			(_lastWarnMs == 0 || (nowMs >= _lastWarnMs && nowMs - _lastWarnMs >= BACKPRESSURE_WARN_INTERVAL_MS))) {
			_lastWarnMs = nowMs;
			return XeSSFGStallAction::WarnAndRetry;
		}
		return XeSSFGStallAction::RetryKeepWaiting;
	}

	void OnDeviceLost() noexcept {
		_state = XeSSFGState::FatalDeviceLost;
	}

	void OnResizeSucceeded() noexcept {
		_stallActive = false;
		_stallStartMs = 0;
		_lastWarnMs = 0;
		if (_state == XeSSFGState::FatalDeviceLost) {
			return;
		}
		_state = XeSSFGState::ActiveFG;
		_consecutiveSdkFailures = 0;
		_pendingReset = true;
	}

private:
	XeSSFGState _state = XeSSFGState::ActiveFG;
	uint32_t _consecutiveSdkFailures = 0;
	bool _pendingReset = true;
	bool _stallActive = false;
	uint64_t _stallStartMs = 0;
	uint64_t _lastWarnMs = 0;
	uint64_t _lastProgressToken = 0;
};

}
