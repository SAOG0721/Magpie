#pragma once
#include <chrono>
#include <cmath>
#include <algorithm>
#include <optional>

namespace Magpie {

// Frontend-owned. The backend never manufactures capture input to satisfy this
// deadline. Failed attempts are paced too; messages/new content can interrupt.
// Proxy FG presenters may configure a longer stationary enter delay (e.g. 2 s)
// plus a 2-frame resume confirmation window (e.g. 500 ms) so isolated static
// pulses render immediately in passthrough without flapping SDK FG state.
class IdlePresentationClock {
public:
	using Clock = std::chrono::steady_clock;
	void SetRate(double rate) noexcept {
		_interval = std::isfinite(rate) && rate > 0 ?
			std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / rate)) :
			Clock::duration::zero();
	}
	void SetEnterDelay(Clock::duration delay) noexcept {
		_enterDelay = delay > Clock::duration::zero() ? delay : Clock::duration::zero();
	}
	void SetResumeConfirmWindow(Clock::duration window) noexcept {
		_resumeConfirmWindow = window > Clock::duration::zero() ? window : Clock::duration::zero();
	}
	bool IsIdle() const noexcept { return _idle; }
	bool ShouldPresentContentAsPassthrough(Clock::time_point now) const noexcept {
		if (!_idle || _resumeConfirmWindow <= Clock::duration::zero()) {
			return false;
		}
		if (_hasPendingResumeFrame && now >= _pendingResumeTime &&
			now - _pendingResumeTime <= _resumeConfirmWindow) {
			return false;
		}
		return true;
	}
	void Presented(Clock::time_point now, bool content, bool passthroughContent = false) noexcept {
		if (_idle && !content && _interval > Clock::duration::zero() &&
			now >= _last + _interval && now - _last < _interval * 2) {
			_last += _interval;
		} else {
			_last = now;
		}
		_started = true;
		if (content && !passthroughContent) {
			_lastContent = now;
			_idle = false;
			_hasPendingResumeFrame = false;
		} else if (content && passthroughContent) {
			_hasPendingResumeFrame = true;
			_pendingResumeTime = now;
		}
	}
	void Attempted(Clock::time_point now) noexcept { _last = now; _idle = true; }
	std::optional<Clock::duration> Remaining(Clock::time_point now) const noexcept {
		if (!_started || _interval <= Clock::duration::zero()) return std::nullopt;
		// A 24/30 FPS stream has ordinary gaps longer than a 60 Hz redraw
		// interval. Do not disable/re-enable proxy FG between every input.
		const auto due = _idle ? _last + _interval :
			std::max(_last + _interval, _lastContent + _enterDelay);
		return std::max(Clock::duration::zero(), due - now);
	}
	void Reset() noexcept {
		_started = _idle = _hasPendingResumeFrame = false;
		_pendingResumeTime = {};
	}
private:
	Clock::duration _interval{};
	Clock::duration _enterDelay{ std::chrono::milliseconds(500) };
	Clock::duration _resumeConfirmWindow{};
	Clock::time_point _last{};
	Clock::time_point _lastContent{};
	Clock::time_point _pendingResumeTime{};
	bool _started = false, _idle = false, _hasPendingResumeFrame = false;
};

}
