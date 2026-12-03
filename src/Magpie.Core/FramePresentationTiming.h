#pragma once
#include "FrameUpdateReason.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

namespace Magpie {

// Owned by one FIFO notification, including across retries. These are wall
// intervals between attempts (which may service input), not GPU durations.
struct PresentationJobTiming {
	using Clock = std::chrono::steady_clock;
	enum class Wait { None, Deadline, Capacity, Resource };
	Clock::time_point enqueued = Clock::now();
	Clock::time_point retryStarted{};
	Wait waiting = Wait::None;
	std::chrono::nanoseconds deadline{}, capacity{}, resource{}, cpu{};
	std::chrono::nanoseconds beginFrame{}, draw{}, endFrame{};
	uint32_t attempts = 0;
	void Resume(Clock::time_point now) noexcept {
		const auto elapsed = std::max(now - retryStarted, Clock::duration::zero());
		switch (waiting) {
		case Wait::Deadline: deadline += elapsed; break;
		case Wait::Capacity: capacity += elapsed; break;
		case Wait::Resource: resource += elapsed; break;
		default: break;
		}
		waiting = Wait::None;
	}
	void Retry(Wait reason, Clock::time_point now) noexcept {
		Resume(now);
		waiting = reason;
		retryStarted = now;
	}
};

// One deadline per submitted image/input. Small lateness can correct phase,
// but never admits a new frame less than 75% of a period after the previous
// one. Long stalls re-anchor instead of accumulating catch-up submissions.
class FrontEdgeSyncClock {
public:
	using Clock = std::chrono::steady_clock;
	void SetInterval(std::chrono::nanoseconds interval) noexcept {
		interval = std::max(interval, std::chrono::nanoseconds(1));
		if (_interval != interval) { _interval = interval; Reset(); }
	}
	void SetIntervalPreservingPhase(std::chrono::nanoseconds interval) noexcept {
		interval = std::max(interval, std::chrono::nanoseconds(1));
		if (_started && _interval != interval) {
			_next += interval - _interval;
		}
		_interval = interval;
	}
	Clock::time_point Due(Clock::time_point now) const noexcept {
		return _started ? _next : now;
	}
	void Submitted(Clock::time_point now) noexcept {
		const auto due = Due(now);
		_next = now > due + _interval ? now + _interval :
			std::max(due + _interval, now + _interval * 3 / 4);
		_started = true;
	}
	void Reset() noexcept { _started = false; _next = {}; }
private:
	std::chrono::nanoseconds _interval{16'666'667};
	Clock::time_point _next{};
	bool _started = false;
};

// Unified frontend presentation policy for UI controls and software cursor:
// - Piggyback first: every content frame carries fresh UI/cursor at content rate
//   (60..240+ Hz) with zero extra standalone Presents.
// - 60 Hz floor: when content is < 60 FPS (0..59 FPS) and UI/cursor has pending
//   visual changes, standalone redraws fill gaps at min(displayRate, 60 Hz)
//   (16.667 ms) with phase-anchoring.
// - Anti-jitter first-fallback grace (18.5 ms): right after a content frame,
//   wait max(floorInterval, 18.5 ms) before firing the first standalone redraw
//   so steady 60.0 FPS sources (with ~16-18 ms WGC/DWM jitter) never trigger
//   spurious double-presents or VRR spikes.
// - Immediate edges (clicks, wheel, keys, cursor visibility transitions, resize)
//   bypass the floor clock immediately.
class OverlayPresentationClock {
public:
	using Clock = std::chrono::steady_clock;
	using Duration = std::chrono::nanoseconds;
	static constexpr double FLOOR_HZ = 60.0;
	static constexpr Duration CONTENT_PIGGYBACK_GRACE = std::chrono::microseconds(18500);

	void SetRefreshRate(double refreshRate) noexcept {
		if (!(refreshRate >= 10.0 && refreshRate <= 1000.0)) refreshRate = 60.0;
		_displayInterval = std::chrono::duration_cast<Duration>(
			std::chrono::duration<double>(1.0 / refreshRate));
		const double floorRate = std::min(refreshRate, FLOOR_HZ);
		_floorInterval = std::chrono::duration_cast<Duration>(
			std::chrono::duration<double>(1.0 / floorRate));
		_piggybackGrace = std::max(_floorInterval, CONTENT_PIGGYBACK_GRACE);
	}
	void Reset() noexcept {
		_last = {};
		_started = false;
		_inStandaloneFloor = false;
	}
	void ContentPresented(Clock::time_point now) noexcept {
		_last = now;
		_started = true;
		_inStandaloneFloor = false;
	}
	void Presented(Clock::time_point now) noexcept {
		if (_started && _inStandaloneFloor && _floorInterval > Duration::zero() &&
			now >= _last + _floorInterval && now - _last < _floorInterval * 2) {
			_last += _floorInterval;
		} else {
			_last = now;
		}
		_started = true;
		_inStandaloneFloor = true;
	}
	Duration CurrentInterval() const noexcept {
		return _inStandaloneFloor ? _floorInterval : _piggybackGrace;
	}
	bool IsDue(Clock::time_point now, bool immediate) const noexcept {
		return immediate || !_started || now - _last >= CurrentInterval();
	}
	Duration Remaining(Clock::time_point now) const noexcept {
		if (!_started || CurrentInterval() <= Duration::zero()) {
			return Duration::zero();
		}
		const auto due = _last + CurrentInterval();
		return now >= due ? Duration::zero() : std::chrono::duration_cast<Duration>(due - now);
	}
	bool InStandaloneFloor() const noexcept { return _inStandaloneFloor; }
	// Decoupled CPU detection poll interval stays prompt (<= 4 ms) while the
	// GPU standalone presentation floor remains 60 Hz.
	Duration PollInterval() const noexcept {
		return std::min(_floorInterval, Duration(std::chrono::milliseconds(4)));
	}
	Duration Interval() const noexcept { return _floorInterval; }
	Duration DisplayInterval() const noexcept { return _displayInterval; }
private:
	Clock::time_point _last{};
	Duration _displayInterval{ 16'666'666 };
	Duration _floorInterval{ 16'666'666 };
	Duration _piggybackGrace{ 18'500'000 };
	bool _started = false;
	bool _inStandaloneFloor = false;
};

// Estimate pacing without feeding downstream queue waits back into the next
// interval. Those waits are consequences of presentation, not source cadence.
class CaptureFrameCadence {
public:
	using Clock = std::chrono::steady_clock;
	bool Observe(Clock::time_point now,
		Clock::duration downstreamWait = Clock::duration::zero()) noexcept {
		const auto elapsed = now - _last;
		_lastDownstreamWait = std::clamp(downstreamWait, Clock::duration::zero(),
			std::max(elapsed, Clock::duration::zero()));
		const bool interrupted = _started && elapsed >= std::chrono::milliseconds(500);
		const auto sourceElapsed = elapsed - _lastDownstreamWait;
		if (_started && !interrupted && sourceElapsed > Clock::duration::zero()) {
			const double seconds = std::chrono::duration<double>(sourceElapsed).count();
			_seconds = _hasSequenceEstimate ? _seconds + (seconds - _seconds) * 0.2 : seconds;
			_hasSequenceEstimate = true;
		} else if (interrupted) {
			// Keep the last healthy interval as a fallback, but do not blend the
			// first new pair with the previous sequence's samples.
			_hasSequenceEstimate = false;
		}
		_started = true;
		_last = now;
		return interrupted;
	}
	Clock::duration LastDownstreamWait() const noexcept { return _lastDownstreamWait; }
	std::chrono::nanoseconds Interval(uint32_t multiplier, double baseLimit) const noexcept {
		const double minimum = baseLimit > 0 ? 1.0 / baseLimit : 0.0;
		const double seconds = std::max(_seconds > 0 ? _seconds : 1.0 / 60.0, minimum);
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::duration<double>(seconds / std::max(multiplier, 1u)));
	}
	void Reset() noexcept { *this = {}; }
	void RestartSequence() noexcept {
		_started = false;
		_hasSequenceEstimate = false;
		_lastDownstreamWait = {};
	}
private:
	Clock::time_point _last{};
	Clock::duration _lastDownstreamWait{};
	double _seconds = 0;
	bool _started = false;
	bool _hasSequenceEstimate = false;
};

// An output target describes our capacity, not when the source will capture
// again. Learn from native capture timestamps, retain a recent slow/jitter
// envelope, and wait through two source periods before a final quality redraw.
class CaptureIdleClock {
public:
	using Clock = std::chrono::steady_clock;
	void Observe(int64_t timestamp100ns, Clock::time_point now) noexcept {
		if (timestamp100ns > _timestamp100ns && _timestamp100ns > 0) {
			const auto interval = std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>(timestamp100ns - _timestamp100ns));
			// A resumed static source must not teach the detector its idle gap.
			if (interval <= std::chrono::seconds(2) &&
				(_samples < 2 || interval <= std::chrono::milliseconds(250) || interval < IdleInterval())) {
				_intervals[_next++ % _intervals.size()] = interval;
				_samples = std::min(_samples + 1, _intervals.size());
			}
		}
		_timestamp100ns = timestamp100ns;
		_last = now;
		_started = true;
	}
	std::chrono::nanoseconds Remaining(Clock::time_point now) const noexcept {
		if (!_started) return std::chrono::milliseconds(250);
		return std::max(std::chrono::nanoseconds::zero(),
			std::chrono::duration_cast<std::chrono::nanoseconds>(_last - now) + IdleInterval());
	}
	void Reset() noexcept { *this = {}; }
	std::chrono::nanoseconds IdleInterval() const noexcept {
		if (_samples < 2) return std::chrono::milliseconds(250);
		auto minimum = _intervals[0], maximum = minimum;
		for (size_t i = 1; i < _samples; ++i) {
			minimum = std::min(minimum, _intervals[i]);
			maximum = std::max(maximum, _intervals[i]);
		}
		return maximum * 2 + std::max(maximum - minimum,
			std::chrono::nanoseconds(std::chrono::milliseconds(1)));
	}
private:
	std::array<std::chrono::nanoseconds, 12> _intervals{};
	size_t _samples = 0, _next = 0;
	int64_t _timestamp100ns = 0;
	Clock::time_point _last{};
	bool _started = false;
};

// Bounded frontend samples of successful Present calls. These are submission
// intervals, not physical scanout timestamps or GPU execution durations.
struct OutputCadenceSnapshot {
	std::array<uint32_t, 5> counts{};
	double captureRate = 0;
	double p50Ms = 0, p95Ms = 0, p99Ms = 0, maximumMs = 0, outputMaximumMs = 0;
};
class OutputCadenceStatistics {
public:
	using Clock = std::chrono::steady_clock;
	std::optional<OutputCadenceSnapshot> Submitted(FrameUpdateReason reason, Clock::time_point now) noexcept {
		++_counts[static_cast<size_t>(reason)];
		if (_lastOutput != Clock::time_point{})
			_outputMaximum = std::max(_outputMaximum, now - _lastOutput);
		_lastOutput = now;
		if (reason != FrameUpdateReason::NewCapture) return {};
		if (_lastCapture != Clock::time_point{}) {
			_intervals[_samples++] = now - _lastCapture;
		}
		_lastCapture = now;
		if (_samples < _intervals.size()) return {};
		std::sort(_intervals.begin(), _intervals.end());
		OutputCadenceSnapshot result;
		result.counts = _counts;
		Clock::duration total{};
		for (auto interval : _intervals) total += interval;
		result.captureRate = std::chrono::duration<double>(total).count() > 0 ?
			double(_samples) / std::chrono::duration<double>(total).count() : 0;
		const auto milliseconds = [](auto value) { return std::chrono::duration<double, std::milli>(value).count(); };
		result.p50Ms = milliseconds(_intervals[_samples / 2]);
		result.p95Ms = milliseconds(_intervals[(_samples * 95 + 99) / 100 - 1]);
		result.p99Ms = milliseconds(_intervals[(_samples * 99 + 99) / 100 - 1]);
		result.maximumMs = milliseconds(_intervals.back());
		result.outputMaximumMs = milliseconds(_outputMaximum);
		_samples = 0; _counts = {}; _outputMaximum = {};
		return result;
	}
private:
	std::array<Clock::duration, 120> _intervals{};
	std::array<uint32_t, 5> _counts{};
	size_t _samples = 0;
	Clock::time_point _lastCapture{}, _lastOutput{};
	Clock::duration _outputMaximum{};
};

// No catch-up burst after a long stall. The frontend polls this deadline while
// continuing to service input; capacity waits remain owned by the presenter.
class FramePresentationClock {
public:
	using Clock = std::chrono::steady_clock;
	Clock::time_point Due(Clock::time_point now, std::chrono::nanoseconds interval) const noexcept {
		return _started ? _last + interval : now;
	}
	void Presented(Clock::time_point now, Clock::time_point due,
		std::chrono::nanoseconds interval) noexcept {
		_last = interval.count() > 0 && now <= due + interval ? due : now;
		_started = true;
	}
	void Reset() noexcept { *this = {}; }
private:
	Clock::time_point _last{};
	bool _started = false;
};

// Non-blocking Follow-Source cadence estimator for frontend one-way presentation
// de-quantization and smoothing. Remains dormant on steady/capped sources,
// engages on GPU-preemption oscillation or DWM/WGC quantization staircases,
// tracks sustainable inlier-mean cadence without blocking backend GPU submission,
// and disengages cleanly once the source steadies.
class FollowSourcePacer {
public:
	using Clock = std::chrono::steady_clock;

	enum class StateChange { None, Engaged, Disengaged };

	struct Observation {
		Clock::time_point now{};
		int64_t sourceTimestamp100ns = 0;
		double gpuBurstMs = 0.0;
	};

	struct Diagnostics {
		double targetMs = 0.0;
		double p50Ms = 0.0;
		double p90Ms = 0.0;
		double spreadMs = 0.0;
		double inlierMeanMs = 0.0;
		double gpuBurstMs = 0.0;
	};

	StateChange Observe(const Observation& obs) noexcept {
		if (obs.gpuBurstMs > 0.0 && obs.gpuBurstMs < 250.0) {
			_lastGpuBurstMs = _lastGpuBurstMs > 0.0
				? (_lastGpuBurstMs * 0.75 + obs.gpuBurstMs * 0.25)
				: obs.gpuBurstMs;
		}

		const bool hasPrev = _lastAcceptTime != Clock::time_point{};
		const auto rawGap = hasPrev
			? std::chrono::duration_cast<std::chrono::nanoseconds>(obs.now - _lastAcceptTime)
			: std::chrono::nanoseconds::zero();
		_lastAcceptTime = obs.now;

		const int64_t prevSourceTs = _lastSourceTimestamp100ns;
		if (obs.sourceTimestamp100ns > 0) {
			_lastSourceTimestamp100ns = obs.sourceTimestamp100ns;
		}

		if (!hasPrev || rawGap <= std::chrono::nanoseconds::zero()) {
			return StateChange::None;
		}

		// Long pause or scene transition: reset current window without corrupting target.
		if (rawGap > kMaxValidGap) {
			_smoothSince = {};
			_ResetWindow();
			return StateChange::None;
		}

		_intervals[_sampleCount] = rawGap;
		if (obs.sourceTimestamp100ns > prevSourceTs && prevSourceTs > 0) {
			const auto tsGap = std::chrono::nanoseconds((obs.sourceTimestamp100ns - prevSourceTs) * 100);
			if (tsGap > std::chrono::nanoseconds::zero() && tsGap <= kMaxValidGap) {
				_sourceIntervals[_sourceSampleCount++] = tsGap;
			}
		}
		++_sampleCount;

		const size_t activeWindowSize = _engaged ? kUpdateWindowSize : kEngageWindowSize;
		if (_sampleCount < activeWindowSize) {
			return StateChange::None;
		}

		const StateChange change = _engaged
			? _EvaluateUpdateWindow(obs.now)
			: _EvaluateEngageWindow(obs.now);
		_ResetWindow();
		return change;
	}

	bool IsEngaged() const noexcept { return _engaged; }

	std::chrono::nanoseconds TargetInterval() const noexcept {
		return _engaged ? _targetInterval : std::chrono::nanoseconds::zero();
	}

	Diagnostics LastDiagnostics() const noexcept { return _diagnostics; }

	void Reset() noexcept { *this = {}; }

private:
	static constexpr size_t kEngageWindowSize = 24;
	static constexpr size_t kUpdateWindowSize = 12;
	static constexpr auto kMinInterval = std::chrono::nanoseconds(1'000'000);       // 1.0 ms
	static constexpr auto kMaxTargetInterval = std::chrono::nanoseconds(50'000'000); // 50.0 ms (20 FPS)
	static constexpr auto kMaxValidGap = std::chrono::nanoseconds(120'000'000);      // 120 ms
	static constexpr auto kDisengageP50 = std::chrono::nanoseconds(55'000'000);      // ~18 FPS
	static constexpr auto kDisengageHoldDuration = std::chrono::seconds(2);

	struct WindowStats {
		std::chrono::nanoseconds p50{};
		double p50Ms = 0.0;
		double p90Ms = 0.0;
		double spreadMs = 0.0;
		double jitterRatio = 1.0;
		double inlierMeanMs = 0.0;
		double relativeSpread = 0.0;
	};

	static double ToMs(std::chrono::nanoseconds ns) noexcept {
		return static_cast<double>(ns.count()) / 1'000'000.0;
	}

	static std::chrono::nanoseconds FromMs(double ms) noexcept {
		return std::chrono::nanoseconds(static_cast<int64_t>(ms * 1'000'000.0 + 0.5));
	}

	void _ResetWindow() noexcept {
		_sampleCount = 0;
		_sourceSampleCount = 0;
	}

	WindowStats _ComputeWindowStats(size_t count) const noexcept {
		auto sorted = _intervals;
		std::sort(sorted.begin(), sorted.begin() + count);
		const auto p10 = sorted[count / 10];
		const auto p50 = (sorted[count / 2 - 1] + sorted[count / 2]) / 2;
		const auto p90 = sorted[(count * 9) / 10];
		const double p10Ms = ToMs(p10);
		const double p50Ms = ToMs(p50);
		const double p90Ms = ToMs(p90);
		const double spreadMs = p90Ms - p10Ms;
		const double jitterRatio = p50Ms > 0.5 ? (p90Ms / p50Ms) : 1.0;

		const double maxInlierMs = p50Ms * 2.5;
		double inlierSumMs = 0.0;
		size_t inlierCount = 0;
		for (size_t i = 0; i < count; ++i) {
			if (sorted[i] >= kMinInterval) {
				const double ms = ToMs(sorted[i]);
				if (ms <= maxInlierMs) {
					inlierSumMs += ms;
					++inlierCount;
				}
			}
		}
		const double inlierMeanMs = inlierCount > 0 ? (inlierSumMs / static_cast<double>(inlierCount)) : p50Ms;
		const double relativeSpread = inlierMeanMs > 0.5 ? (spreadMs / inlierMeanMs) : 0.0;

		return {
			.p50 = p50,
			.p50Ms = p50Ms,
			.p90Ms = p90Ms,
			.spreadMs = spreadMs,
			.jitterRatio = jitterRatio,
			.inlierMeanMs = inlierMeanMs,
			.relativeSpread = relativeSpread
		};
	}

	StateChange _EvaluateEngageWindow(Clock::time_point /*now*/) noexcept {
		const WindowStats stats = _ComputeWindowStats(kEngageWindowSize);

		_diagnostics.p50Ms = stats.p50Ms;
		_diagnostics.p90Ms = stats.p90Ms;
		_diagnostics.spreadMs = stats.spreadMs;
		_diagnostics.inlierMeanMs = stats.inlierMeanMs;
		_diagnostics.gpuBurstMs = _lastGpuBurstMs;

		if (stats.spreadMs >= 2.0 && (stats.jitterRatio >= 1.15 || stats.relativeSpread >= 0.20) &&
			stats.p50 >= kMinInterval && stats.p50 <= kMaxTargetInterval) {
			_targetInterval = std::clamp(FromMs(stats.inlierMeanMs), kMinInterval, kMaxTargetInterval);
			_engaged = true;
			_smoothSince = {};
			_diagnostics.targetMs = ToMs(_targetInterval);
			return StateChange::Engaged;
		}
		return StateChange::None;
	}

	StateChange _EvaluateUpdateWindow(Clock::time_point now) noexcept {
		const WindowStats stats = _ComputeWindowStats(kUpdateWindowSize);

		bool sourceSmooth = stats.spreadMs < 1.0 && stats.jitterRatio < 1.06;
		if (sourceSmooth && _sourceSampleCount >= 6) {
			auto tsSorted = _sourceIntervals;
			std::sort(tsSorted.begin(), tsSorted.begin() + _sourceSampleCount);
			const double tsP10Ms = ToMs(tsSorted[_sourceSampleCount / 10]);
			const double tsP50Ms = (_sourceSampleCount % 2 == 0)
				? ToMs((tsSorted[_sourceSampleCount / 2 - 1] + tsSorted[_sourceSampleCount / 2]) / 2)
				: ToMs(tsSorted[_sourceSampleCount / 2]);
			const double tsP90Ms = ToMs(tsSorted[(_sourceSampleCount * 9) / 10]);
			const double tsSpreadMs = tsP90Ms - tsP10Ms;
			const double tsRatio = tsP50Ms > 0.5 ? (tsP90Ms / tsP50Ms) : 1.0;
			sourceSmooth = tsSpreadMs < 1.0 && tsRatio < 1.06;
		}

		const double currentMs = ToMs(_targetInterval);
		const bool regimeShift = stats.inlierMeanMs < currentMs * 0.80 || stats.inlierMeanMs > currentMs * 1.25;
		const double alpha = regimeShift ? 0.60 : 0.30;
		const double nextMs = currentMs * (1.0 - alpha) + stats.inlierMeanMs * alpha;
		_targetInterval = std::clamp(FromMs(nextMs), kMinInterval, kMaxTargetInterval);

		_diagnostics.targetMs = ToMs(_targetInterval);
		_diagnostics.p50Ms = stats.p50Ms;
		_diagnostics.p90Ms = stats.p90Ms;
		_diagnostics.spreadMs = stats.spreadMs;
		_diagnostics.inlierMeanMs = stats.inlierMeanMs;
		_diagnostics.gpuBurstMs = _lastGpuBurstMs;

		const bool lowFps = stats.p50 > kDisengageP50;
		if (lowFps) {
			_engaged = false;
			_targetInterval = {};
			_smoothSince = {};
			_diagnostics.targetMs = 0.0;
			return StateChange::Disengaged;
		}

		if (sourceSmooth) {
			if (_smoothSince == Clock::time_point{}) {
				_smoothSince = now;
			} else if (now - _smoothSince >= kDisengageHoldDuration) {
				_engaged = false;
				_targetInterval = {};
				_smoothSince = {};
				_diagnostics.targetMs = 0.0;
				return StateChange::Disengaged;
			}
		} else {
			_smoothSince = {};
		}

		return StateChange::None;
	}

	std::array<std::chrono::nanoseconds, kEngageWindowSize> _intervals{};
	std::array<std::chrono::nanoseconds, kEngageWindowSize> _sourceIntervals{};
	size_t _sampleCount = 0;
	size_t _sourceSampleCount = 0;
	Clock::time_point _lastAcceptTime{};
	int64_t _lastSourceTimestamp100ns = 0;
	bool _engaged = false;
	std::chrono::nanoseconds _targetInterval{};
	Clock::time_point _smoothSince{};
	double _lastGpuBurstMs = 0.0;
	Diagnostics _diagnostics{};
};

}
