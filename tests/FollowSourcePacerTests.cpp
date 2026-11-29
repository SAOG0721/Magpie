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
		const auto change = pacer.Observe({ now, ts100ns, false, false, 4.0 });
		assert(change == FollowSourcePacer::StateChange::None);
		assert(!pacer.IsEngaged());
		assert(pacer.TargetInterval().count() == 0);
	}
}

static void TestRollercoasterEngagesAndStabilizes() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	bool engaged = false;
	for (int i = 0; i < 30; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'200)
			: std::chrono::microseconds(15'000);
		now += step;
		ts100ns += step.count() * 10;
		const auto change = pacer.Observe({ now, ts100ns, false, i % 2 == 0, 6.0 });
		if (change == FollowSourcePacer::StateChange::Engaged) {
			engaged = true;
			break;
		}
	}
	assert(engaged && pacer.IsEngaged());
	const double targetMs = ToMs(pacer.TargetInterval());
	assert(targetMs >= 10.5 && targetMs <= 11.6);

	// Anti-flapping: while pacer actively holds frames (hadImmediateFrame = true),
	// it stays engaged even though paced intervals are very smooth.
	for (int i = 0; i < 260; ++i) {
		const auto due = pacer.NextDue(now);
		now = due;
		ts100ns += std::chrono::duration_cast<std::chrono::nanoseconds>(pacer.TargetInterval()).count() / 100;
		const auto change = pacer.Observe({ now, ts100ns, true, false, 6.0 });
		assert(change != FollowSourcePacer::StateChange::Disengaged);
		assert(pacer.IsEngaged());
	}
	// Probing must never drop below gpuBurstMs * 1.02 (~6.12 ms).
	assert(ToMs(pacer.TargetInterval()) >= 6.0 * 1.01);
}

static void TestHeavyAttackAndLightProbe() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'200)
			: std::chrono::microseconds(15'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, false, true, 4.0 });
	}
	assert(pacer.IsEngaged());
	const double initialMs = ToMs(pacer.TargetInterval());

	// Scene gets heavier (~14.5 ms): adapts upward smoothly via 12-frame P50 windows (capped +4%/window).
	for (int i = 0; i < 96; ++i) {
		now += std::chrono::microseconds(14'500);
		ts100ns += 145'000;
		pacer.Observe({ now, ts100ns, false, false, 4.0 });
	}
	const double heavyMs = ToMs(pacer.TargetInterval());
	assert(heavyMs > initialMs + 2.5);
	assert(heavyMs >= 13.5 && heavyMs <= 15.2);

	// Scene gets lighter (frames ready immediately at deadline, GPU burst 4.0 ms):
	// headroom probing smoothly speeds back down within ~1.6s (~156 frames).
	for (int i = 0; i < 156; ++i) {
		const auto due = pacer.NextDue(now);
		now = due;
		ts100ns += std::chrono::duration_cast<std::chrono::nanoseconds>(pacer.TargetInterval()).count() / 100;
		pacer.Observe({ now, ts100ns, true, false, 4.0 });
	}
	const double lightMs = ToMs(pacer.TargetInterval());
	assert(lightMs < 9.0);
	assert(lightMs >= 4.0 * 1.01);
}

static void TestSingleOutlierDoesNotRatchet() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'800)
			: std::chrono::microseconds(15'400);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, false, i % 2 == 0, 6.8 });
	}
	assert(pacer.IsEngaged());

	// Inject 1-2 heavy 22 ms spikes per 12-frame window alongside steady 11.2 ms frames:
	// P50 regulator must NOT ratchet targetInterval up to 15-16 ms!
	for (int i = 0; i < 120; ++i) {
		const bool spike = (i % 12 == 5);
		const auto step = spike ? std::chrono::microseconds(22'000) : std::chrono::microseconds(11'200);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, !spike, false, 6.8 });
	}
	const double targetMs = ToMs(pacer.TargetInterval());
	assert(targetMs <= 12.2);
}

static void TestAnti2xGameRunawayRecovery() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'800)
			: std::chrono::microseconds(15'400);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, false, i % 2 == 0, 6.8 });
	}
	assert(pacer.IsEngaged());

	// Push target up to ~15.0 ms via genuinely heavy scene.
	for (int i = 0; i < 96; ++i) {
		now += std::chrono::microseconds(15'800);
		ts100ns += 158'000;
		pacer.Observe({ now, ts100ns, false, false, 6.8 });
	}
	assert(ToMs(pacer.TargetInterval()) >= 14.2);

	// Now game runs 2x (captureQueued = true): regulator must snap rapidly back < 11.8 ms within 60 frames.
	for (int i = 0; i < 60; ++i) {
		const auto due = pacer.NextDue(now);
		now = due;
		ts100ns += std::chrono::duration_cast<std::chrono::nanoseconds>(pacer.TargetInterval()).count() / 100;
		pacer.Observe({ now, ts100ns, true, true, 6.8 });
	}
	assert(ToMs(pacer.TargetInterval()) <= 11.8);
	assert(ToMs(pacer.TargetInterval()) >= 6.8 * 1.01);
}

static void TestCleanDisengageOnSteadyLockedSource() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'200)
			: std::chrono::microseconds(15'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, false, true, 4.0 });
	}
	assert(pacer.IsEngaged());

	// Switch to a steady 60 FPS capped game (16.67 ms, never queued, never held).
	bool disengaged = false;
	for (int i = 0; i < 200; ++i) {
		now += std::chrono::microseconds(16'667);
		ts100ns += 166'670;
		const auto change = pacer.Observe({ now, ts100ns, false, false, 4.0 });
		if (change == FollowSourcePacer::StateChange::Disengaged) {
			disengaged = true;
			break;
		}
	}
	assert(disengaged && !pacer.IsEngaged());
	assert(pacer.TargetInterval().count() == 0);
}

static void TestPauseReanchorsWithoutCatchUpBurst() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'200)
			: std::chrono::microseconds(15'000);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, false, true, 5.0 });
	}
	assert(pacer.IsEngaged());
	const auto targetBefore = pacer.TargetInterval();

	// 500 ms pause: must re-anchor cleanly to now + targetInterval, no burst.
	now += 500ms;
	ts100ns += 5'000'000;
	pacer.Observe({ now, ts100ns, false, false, 5.0 });
	assert(pacer.IsEngaged());
	assert(pacer.TargetInterval() == targetBefore);
	assert(pacer.NextDue(now) == now + targetBefore);
}

static void TestNoCatchUpPipAndMixedLateQueued() {
	FollowSourcePacer pacer;
	auto now = FollowSourcePacer::Clock::time_point(1s);
	int64_t ts100ns = 10'000'000;
	for (int i = 0; i < 25; ++i) {
		const auto step = (i % 2 == 0)
			? std::chrono::microseconds(6'200)
			: std::chrono::microseconds(14'800);
		now += step;
		ts100ns += step.count() * 10;
		pacer.Observe({ now, ts100ns, false, i % 2 == 0, 5.3 });
	}
	assert(pacer.IsEngaged());
	const auto target = pacer.TargetInterval();

	// Late frame (+3 ms): NextDue must NOT dip to 0.75x (must be >= 0.95x).
	now = pacer.NextDue(now) + 3ms;
	ts100ns += 140'000;
	pacer.Observe({ now, ts100ns, false, false, 5.3 });
	assert(pacer.NextDue(now) >= now + target * 95 / 100);

	// L2502 regression: late=6/12 with 1 stray queued frame must still relax upward.
	const double beforeMs = ToMs(pacer.TargetInterval());
	for (int w = 0; w < 2; ++w) {
		for (int i = 0; i < 12; ++i) {
			const auto step = std::chrono::microseconds(13'500);
			now += step;
			ts100ns += step.count() * 10;
			pacer.Observe({ now, ts100ns, false, i == 0, 5.3 });
		}
	}
	assert(ToMs(pacer.TargetInterval()) > beforeMs + 0.3);

	// Case 3: queued=1/12 with late=0/12 and held>=10 gently steps faster.
	const double afterRelaxMs = ToMs(pacer.TargetInterval());
	for (int i = 0; i < 24; ++i) {
		now = pacer.NextDue(now);
		ts100ns += std::chrono::duration_cast<std::chrono::nanoseconds>(pacer.TargetInterval()).count() / 100;
		pacer.Observe({ now, ts100ns, true, (i % 12) == 0, 5.3 });
	}
	assert(ToMs(pacer.TargetInterval()) < afterRelaxMs);
}

int main() {
	TestSetIntervalPreservingPhase();
	TestSmoothLockedSourceNeverEngages();
	TestRollercoasterEngagesAndStabilizes();
	TestHeavyAttackAndLightProbe();
	TestSingleOutlierDoesNotRatchet();
	TestAnti2xGameRunawayRecovery();
	TestNoCatchUpPipAndMixedLateQueued();
	TestCleanDisengageOnSteadyLockedSource();
	TestPauseReanchorsWithoutCatchUpBurst();
	std::cout << "PASS: FollowSourcePacer & FrontEdgeSyncClock::SetIntervalPreservingPhase\n";
	return 0;
}
