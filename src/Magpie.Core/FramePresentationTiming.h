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

// Limit repeats of the last content image, not delivery of new content. Every
// successful shared-layer content frame also carries the current overlay.
class OverlayPresentationClock {
public:
	using Clock = std::chrono::steady_clock;
	void SetRefreshRate(double refreshRate) noexcept {
		if (!(refreshRate >= 10.0 && refreshRate <= 1000.0)) refreshRate = 60.0;
		_interval = std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::duration<double>(1.0 / refreshRate));
	}
	bool IsDue(Clock::time_point now, bool immediate) const noexcept {
		return immediate || !_started || now - _last >= _interval;
	}
	void Presented(Clock::time_point now) noexcept { _last = now; _started = true; }
	std::chrono::nanoseconds PollInterval() const noexcept {
		return std::min(_interval, std::chrono::nanoseconds(std::chrono::milliseconds(8)));
	}
	std::chrono::nanoseconds Interval() const noexcept { return _interval; }
private:
	Clock::time_point _last{};
	std::chrono::nanoseconds _interval{ 16'666'666 };
	bool _started = false;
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

// Adaptive Follow-Source pacer for GPU-saturated workloads. Remains dormant on
// steady/capped sources, engages automatically on high-frequency oscillation,
// tracks sustainable equilibrium via fast-attack / gentle-probe control, and
// disengages cleanly without bang-bang flapping once the source steadies.
class FollowSourcePacer {
public:
	using Clock = std::chrono::steady_clock;

	enum class StateChange { None, Engaged, Disengaged };

	struct Observation {
		Clock::time_point now{};
		int64_t sourceTimestamp100ns = 0;
		bool hadImmediateFrame = false;
		bool captureQueued = false;
		double gpuBurstMs = 0.0;
	};

	struct Diagnostics {
		double targetMs = 0.0;
		double p50Ms = 0.0;
		double p90Ms = 0.0;
		double spreadMs = 0.0;
		double gpuBurstMs = 0.0;
		uint32_t queuedFrames = 0;
		uint32_t lateFrames = 0;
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
			if (_engaged) {
				_nextDue = obs.now + _targetInterval;
			}
			return StateChange::None;
		}

		// Long pause or scene transition: re-anchor cleanly without corrupting window.
		if (rawGap > kMaxValidGap) {
			if (_engaged) {
				_nextDue = obs.now + _targetInterval;
				_cleanProbeStreaks = 0;
				_smoothSince = {};
			}
			_ResetWindow();
			return StateChange::None;
		}

		if (_engaged) {
			_AdvanceEngagedClock(obs);
		}

		_intervals[_sampleCount] = rawGap;
		if (obs.sourceTimestamp100ns > prevSourceTs && prevSourceTs > 0) {
			const auto tsGap = std::chrono::nanoseconds((obs.sourceTimestamp100ns - prevSourceTs) * 100);
			if (tsGap > std::chrono::nanoseconds::zero() && tsGap <= kMaxValidGap) {
				_sourceIntervals[_sourceSampleCount++] = tsGap;
			}
		}
		if (_engaged && obs.hadImmediateFrame) {
			++_heldFrames;
		}
		if (obs.captureQueued) {
			++_queuedFrames;
		}
		++_sampleCount;

		const size_t activeWindowSize = _engaged ? kControlWindowSize : kEngageWindowSize;
		if (_sampleCount < activeWindowSize) {
			return StateChange::None;
		}

		const StateChange change = _engaged
			? _EvaluateControlWindow(obs.now)
			: _EvaluateEngageWindow(obs.now);
		_ResetWindow();
		return change;
	}

	bool IsEngaged() const noexcept { return _engaged; }

	std::chrono::nanoseconds TargetInterval() const noexcept {
		return _engaged ? _targetInterval : std::chrono::nanoseconds::zero();
	}

	Clock::time_point NextDue(Clock::time_point now) const noexcept {
		return _engaged ? _nextDue : now;
	}

	Diagnostics LastDiagnostics() const noexcept { return _diagnostics; }

	void Reset() noexcept { *this = {}; }

private:
	static constexpr size_t kEngageWindowSize = 24;
	static constexpr size_t kControlWindowSize = 12;
	static constexpr size_t kTrimCount = 3; // 15% each side on 24 samples
	static constexpr auto kMinInterval = std::chrono::nanoseconds(1'000'000);   // 1.0 ms
	static constexpr auto kMaxTargetInterval = std::chrono::nanoseconds(50'000'000); // 50.0 ms (20 FPS)
	static constexpr auto kMaxValidGap = std::chrono::nanoseconds(120'000'000); // 120 ms
	static constexpr auto kDisengageP50 = std::chrono::nanoseconds(55'000'000); // ~18 FPS
	static constexpr auto kDisengageHoldDuration = std::chrono::seconds(2);

	static double ToMs(std::chrono::nanoseconds ns) noexcept {
		return static_cast<double>(ns.count()) / 1'000'000.0;
	}

	static std::chrono::nanoseconds FromMs(double ms) noexcept {
		return std::chrono::nanoseconds(static_cast<int64_t>(ms * 1'000'000.0 + 0.5));
	}

	std::chrono::nanoseconds _FloorInterval() const noexcept {
		const double burstFloorMs = _lastGpuBurstMs > 0.5 ? (_lastGpuBurstMs * 1.02) : 1.0;
		return std::clamp(FromMs(burstFloorMs), kMinInterval, kMaxTargetInterval);
	}

	void _ResetWindow() noexcept {
		_sampleCount = 0;
		_sourceSampleCount = 0;
		_heldFrames = 0;
		_queuedFrames = 0;
		_lateFrames = 0;
	}

	// Never ratchet _targetInterval on a single outlier frame; only advance
	// phase cleanly without 0.75x catch-up pips and count misses for the 12-frame regulator.
	void _AdvanceEngagedClock(const Observation& obs) noexcept {
		const auto lateness = std::chrono::duration_cast<std::chrono::nanoseconds>(obs.now - _nextDue);
		if (!obs.hadImmediateFrame && lateness > std::chrono::milliseconds(1)) {
			++_lateFrames;
		}
		if (lateness > std::chrono::microseconds(1500)) {
			_nextDue = obs.now + _targetInterval;
		} else {
			_nextDue = std::max(_nextDue + _targetInterval, obs.now + _targetInterval * 95 / 100);
		}
	}

	StateChange _EvaluateEngageWindow(Clock::time_point now) noexcept {
		auto sorted = _intervals;
		std::sort(sorted.begin(), sorted.begin() + kEngageWindowSize);
		const auto p10 = sorted[kEngageWindowSize / 10];
		const auto p50 = (sorted[kEngageWindowSize / 2 - 1] + sorted[kEngageWindowSize / 2]) / 2;
		const auto p90 = sorted[(kEngageWindowSize * 9) / 10];
		const double p10Ms = ToMs(p10);
		const double p50Ms = ToMs(p50);
		const double p90Ms = ToMs(p90);
		const double spreadMs = p90Ms - p10Ms;
		const double jitterRatio = p50Ms > 0.5 ? (p90Ms / p50Ms) : 1.0;

		std::chrono::nanoseconds trimmedSum{};
		for (size_t i = kTrimCount; i < kEngageWindowSize - kTrimCount; ++i) {
			trimmedSum += sorted[i];
		}
		const double trimmedMeanMs = ToMs(trimmedSum) / static_cast<double>(kEngageWindowSize - 2 * kTrimCount);
		const double relativeSpread = trimmedMeanMs > 0.5 ? (spreadMs / trimmedMeanMs) : 0.0;

		_diagnostics.p50Ms = p50Ms;
		_diagnostics.p90Ms = p90Ms;
		_diagnostics.spreadMs = spreadMs;
		_diagnostics.gpuBurstMs = _lastGpuBurstMs;
		_diagnostics.queuedFrames = _queuedFrames;
		_diagnostics.lateFrames = _lateFrames;

		if (spreadMs >= 2.0 && (jitterRatio >= 1.16 || relativeSpread >= 0.22) &&
			p50 >= kMinInterval && p50 <= kMaxTargetInterval) {
			const auto floorInterval = _FloorInterval();
			const double seedBaseMs = std::min(p50Ms * 1.03, trimmedMeanMs * 1.02);
			const double seededMs = std::clamp(seedBaseMs, ToMs(floorInterval), p90Ms);
			_targetInterval = std::clamp(FromMs(seededMs), floorInterval, kMaxTargetInterval);
			_nextDue = now + _targetInterval;
			_engaged = true;
			_cleanProbeStreaks = 0;
			_smoothSince = {};
			_diagnostics.targetMs = ToMs(_targetInterval);
			return StateChange::Engaged;
		}
		return StateChange::None;
	}

	StateChange _EvaluateControlWindow(Clock::time_point now) noexcept {
		auto sorted = _intervals;
		std::sort(sorted.begin(), sorted.begin() + kControlWindowSize);
		const auto p10 = sorted[kControlWindowSize / 10];
		const auto p50 = (sorted[kControlWindowSize / 2 - 1] + sorted[kControlWindowSize / 2]) / 2;
		const auto p90 = sorted[(kControlWindowSize * 9) / 10];
		const double p10Ms = ToMs(p10);
		const double p50Ms = ToMs(p50);
		const double p90Ms = ToMs(p90);
		const double spreadMs = p90Ms - p10Ms;
		const double jitterRatio = p50Ms > 0.5 ? (p90Ms / p50Ms) : 1.0;

		bool sourceSmooth = spreadMs < 1.0 && jitterRatio < 1.06;
		if (_sourceSampleCount >= 6) {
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

		const auto floorInterval = _FloorInterval();
		const double currentMs = ToMs(_targetInterval);

		// Smooth proportional control without bang-bang hunting:
		if (_queuedFrames >= 6) {
			// Case 1: True 2x runaway -> fast step down (-8%).
			const auto step = std::max(
				std::chrono::nanoseconds(300'000),
				FromMs(currentMs * 0.08));
			_targetInterval = std::max(floorInterval, _targetInterval - step);
			_cleanProbeStreaks = 0;
			_smoothSince = {};
		} else if (_queuedFrames >= 2 && _lateFrames <= 1) {
			// Case 2: Mild game surplus -> gentle step down (-2.5%).
			const auto step = std::max(
				std::chrono::nanoseconds(200'000),
				FromMs(currentMs * 0.025));
			_targetInterval = std::max(floorInterval, _targetInterval - step);
			_cleanProbeStreaks = 0;
			_smoothSince = {};
		} else if (_queuedFrames == 1 && _lateFrames == 0 && _heldFrames >= 10) {
			// Case 3: Tiny 1:1 surplus -> gently tighten (-1.5%) to close FPS gap.
			const auto step = std::max(
				std::chrono::nanoseconds(150'000),
				FromMs(currentMs * 0.015));
			_targetInterval = std::max(floorInterval, _targetInterval - step);
			_cleanProbeStreaks = 0;
			_smoothSince = {};
		} else if (_lateFrames >= 4 && _lateFrames > _queuedFrames * 2) {
			// Case 4: Genuine slowdown (not blocked by a stray queued frame) -> smooth relax, capped +4%.
			const double desiredMs = p50Ms * (sourceSmooth ? 1.0 : 1.015);
			if (desiredMs > currentMs) {
				const double deltaMs = std::min((desiredMs - currentMs) * 0.30, currentMs * 0.04);
				_targetInterval = std::clamp(FromMs(currentMs + deltaMs), floorInterval, kMaxTargetInterval);
			}
			_cleanProbeStreaks = 0;
		} else if (_lateFrames == 0 && _heldFrames >= 10) {
			// Case 5: Clean headroom -> gently probe faster (-1.5% / -3% / -5%).
			++_cleanProbeStreaks;
			const double stepPct = _cleanProbeStreaks == 1 ? 0.015 :
				(_cleanProbeStreaks == 2 ? 0.03 : 0.05);
			const auto step = std::max(
				std::chrono::nanoseconds(150'000),
				FromMs(currentMs * stepPct));
			if (_targetInterval > floorInterval) {
				_targetInterval = std::max(floorInterval, _targetInterval - step);
			}
		} else {
			_cleanProbeStreaks = 0;
		}

		_diagnostics.targetMs = ToMs(_targetInterval);
		_diagnostics.p50Ms = p50Ms;
		_diagnostics.p90Ms = p90Ms;
		_diagnostics.spreadMs = spreadMs;
		_diagnostics.gpuBurstMs = _lastGpuBurstMs;
		_diagnostics.queuedFrames = _queuedFrames;
		_diagnostics.lateFrames = _lateFrames;

		// Disengage with anti-flapping guards.
		const double holdFraction = static_cast<double>(_heldFrames) / static_cast<double>(kControlWindowSize);
		const bool lowFps = p50 > kDisengageP50;
		const bool canDisengage = lowFps || (holdFraction < 0.15 && _queuedFrames == 0 && sourceSmooth);
		if (canDisengage) {
			if (_smoothSince == Clock::time_point{}) {
				_smoothSince = now;
			} else if (lowFps || (now - _smoothSince >= kDisengageHoldDuration)) {
				_engaged = false;
				_targetInterval = {};
				_nextDue = {};
				_cleanProbeStreaks = 0;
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
	uint32_t _heldFrames = 0;
	uint32_t _queuedFrames = 0;
	uint32_t _lateFrames = 0;
	Clock::time_point _lastAcceptTime{};
	int64_t _lastSourceTimestamp100ns = 0;
	bool _engaged = false;
	std::chrono::nanoseconds _targetInterval{};
	Clock::time_point _nextDue{};
	uint32_t _cleanProbeStreaks = 0;
	Clock::time_point _smoothSince{};
	double _lastGpuBurstMs = 0.0;
	Diagnostics _diagnostics{};
};

}
