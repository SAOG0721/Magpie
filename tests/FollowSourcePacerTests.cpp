#include "FramePresentationTiming.h"
#include <cassert>
#include <chrono>
#include <cmath>
#include <iostream>

using namespace Magpie;
using namespace std::chrono_literals;

static double ToMs(std::chrono::nanoseconds ns) noexcept {
	return static_cast<double>(ns.count()) / 1'000'000.0;
}

static void TestSetIntervalPreservingPhase() {
	FrontEdgeSyncClock clock;
	auto now = FrontEdgeSyncClock::Clock::time_point(1s);
	clock.SetInterval(std::chrono::nanoseconds(10'000'000)); // 10 ms
	clock.Submitted(now);
	assert(clock.Due(now) == now + 10ms);

	// Adjusting interval slightly preserves phase instead of resetting _started.
	clock.SetIntervalPreservingPhase(std::chrono::nanoseconds(10'500'000)); // 10.5 ms
	assert(clock.Due(now) == now + std::chrono::microseconds(10'500));

	clock.SetIntervalPreservingPhase(std::chrono::nanoseconds(9'800'000)); // 9.8 ms
	assert(clock.Due(now) == now + std::chrono::microseconds(9'800));
}

static void TestSmoothLockedSourceNeverEngages() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 120; ++i) {
		const auto step = std::chrono::microseconds(16'667 + ((i % 3) - 1) * 80);
		now += step;
		ts100ns += step.count() * 10;
		const auto change = pacer.Observe({ now, ts100ns, 4.0 });
		assert(change == FollowSourcePacer::StateChange::None);
		assert(!pacer.IsEngaged());
		assert(pacer.TargetInterval().count() == 0);
	}
}

static void TestBimodalOscillationEngagesAtInlierMean() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	bool engaged = false;
	for (int i = 0; i < 30; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'670)
			: std::chrono::microseconds(13'330);
		now += step;
		ts100ns += step.count() * 10;
		const auto change = pacer.Observe({ now, ts100ns, 5.3 });
		if (change == FollowSourcePacer::StateChange::Engaged) {
			engaged = true;
			break;
		}
	}
	assert(engaged && pacer.IsEngaged());
	const double targetMs = ToMs(pacer.TargetInterval());
	assert(targetMs >= 9.6 && targetMs <= 10.4);
}

static void Test300HzQuantizedStaircaseTracksTrueMean() {
	// Mimics DLSS-NR 640x360 at ~183 FPS (5.46 ms true mean) on a 300 Hz (3.333 ms) DWM/WGC clock:
	// ~64% of intervals are 6.67 ms and ~36% are 3.33 ms (p50 = 6.67 ms, true mean ~5.46 ms).
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 120; ++i) {
		const bool shortTick = (i % 11 == 0 || i % 11 == 3 || i % 11 == 6 || i % 11 == 9);
		const auto step = shortTick
			? std::chrono::microseconds(3'333)
			: std::chrono::microseconds(6'667);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 1.5 });
	}
	assert(pacer.IsEngaged());
	const double targetMs = ToMs(pacer.TargetInterval());
	// Must track the true inlier mean (~5.45 ms), NOT the 6.67 ms p50!
	assert(targetMs >= 5.15 && targetMs <= 5.85);
}

static void TestStartupTransientSpikeRecoversFast() {
	// Mimics Run #11: transient ~30 ms startup stutter followed by 11.6 ms VSR steady load.
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(24'000)
			: std::chrono::microseconds(36'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 29.0 });
	}
	assert(pacer.IsEngaged());
	assert(ToMs(pacer.TargetInterval()) >= 28.0);

	// Load recovers immediately to 11.6 ms (with mild 300 Hz quantization):
	// target must converge below 13.0 ms within 36 frames (3 update windows).
	for (int i = 0; i < 36; ++i) {
		const auto step = (i % 3 == 0)
			? std::chrono::microseconds(13'333)
			: std::chrono::microseconds(10'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 6.8 });
	}
	const double recoveredMs = ToMs(pacer.TargetInterval());
	assert(recoveredMs < 13.0 && recoveredMs > 10.0);
}

static void TestSingleOutlierIgnoredWithoutRatchet() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'800)
			: std::chrono::microseconds(15'400);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 6.8 });
	}
	assert(pacer.IsEngaged());

	// Inject 1 heavy 32 ms outlier (> 2.5 * p50) per 12-frame window alongside 11.0 ms frames:
	// inlier mean must ignore the outlier and never ratchet targetMs past 12.0 ms.
	for (int i = 0; i < 120; ++i) {
		const bool spike = (i % 12 == 5);
		const auto step = spike
			? std::chrono::microseconds(32'000)
			: std::chrono::microseconds(11'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 6.8 });
	}
	assert(ToMs(pacer.TargetInterval()) <= 12.0);
}

static void TestRegimeShiftAdaptsQuickly() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(7'000)
			: std::chrono::microseconds(14'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 5.3 });
	}
	assert(pacer.IsEngaged());
	assert(ToMs(pacer.TargetInterval()) >= 9.5 && ToMs(pacer.TargetInterval()) <= 11.5);

	// Shift to lighter DLSS tier (~5.4 ms quantized): converges quickly within 36 frames.
	for (int i = 0; i < 36; ++i) {
		const auto step = (i % 3 == 0)
			? std::chrono::microseconds(3'333)
			: std::chrono::microseconds(6'667);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 1.5 });
	}
	assert(ToMs(pacer.TargetInterval()) >= 5.0 && ToMs(pacer.TargetInterval()) <= 6.5);

	// Shift to heavier scene (~14.5 ms): adapts upward cleanly within 36 frames.
	for (int i = 0; i < 36; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(12'500)
			: std::chrono::microseconds(16'500);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 6.8 });
	}
	assert(ToMs(pacer.TargetInterval()) >= 13.5 && ToMs(pacer.TargetInterval()) <= 15.5);
}

static void TestCleanDisengageOnSteadySourceAndLowFps() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'200)
			: std::chrono::microseconds(15'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 4.0 });
	}
	assert(pacer.IsEngaged());

	// Switch to a steady 60 FPS capped game (16.67 ms): disengages cleanly after >= 2 s.
	bool disengaged = false;
	for (int i = 0; i < 200; ++i) {
		now += std::chrono::microseconds(16'667);
		ts100ns += 166'670;
		const auto change = pacer.Observe({ now, ts100ns, 4.0 });
		if (change == FollowSourcePacer::StateChange::Disengaged) {
			disengaged = true;
			break;
		}
	}
	assert(disengaged && !pacer.IsEngaged());
	assert(pacer.TargetInterval().count() == 0);

	// Re-engage, then drop below ~18 FPS (60 ms): must disengage immediately on next window.
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'200)
			: std::chrono::microseconds(15'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 4.0 });
	}
	assert(pacer.IsEngaged());
	bool lowFpsDisengaged = false;
	for (int i = 0; i < 12; ++i) {
		now += std::chrono::microseconds(60'000);
		ts100ns += 600'000;
		if (pacer.Observe({ now, ts100ns, 4.0 }) == FollowSourcePacer::StateChange::Disengaged) {
			lowFpsDisengaged = true;
			break;
		}
	}
	assert(lowFpsDisengaged && !pacer.IsEngaged());
}

static void TestLongPausePreservesTarget() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'200)
			: std::chrono::microseconds(15'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, 5.0 });
	}
	assert(pacer.IsEngaged());
	const auto targetBefore = pacer.TargetInterval();

	// 500 ms pause: resets current window without corrupting _targetInterval.
	now += 500ms;
	ts100ns += 5'000'000;
	pacer.Observe({ now, ts100ns, 5.0 });
	assert(pacer.IsEngaged());
	assert(pacer.TargetInterval() == targetBefore);
}

int main() {
	TestSetIntervalPreservingPhase();
	TestSmoothLockedSourceNeverEngages();
	TestBimodalOscillationEngagesAtInlierMean();
	Test300HzQuantizedStaircaseTracksTrueMean();
	TestStartupTransientSpikeRecoversFast();
	TestSingleOutlierIgnoredWithoutRatchet();
	TestRegimeShiftAdaptsQuickly();
	TestCleanDisengageOnSteadySourceAndLowFps();
	TestLongPausePreservesTarget();
	std::cout << "FollowSourcePacerTests PASS\n";
	return 0;
}
