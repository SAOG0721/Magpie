#include "../src/Magpie.Core/NativeUiIdlePolicy.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>

using namespace Magpie;
using namespace std::chrono;

static void Require(bool cond, const char* msg) {
	if (!cond) {
		throw std::runtime_error(msg);
	}
}

static NativeUiIdlePolicy::Clock::time_point AtMs(double ms) {
	return NativeUiIdlePolicy::Clock::time_point(
		duration_cast<NativeUiIdlePolicy::Clock::duration>(duration<double, std::milli>(ms)));
}

static double ToMs(NativeUiIdlePolicy::Duration d) {
	return duration<double, std::milli>(d).count();
}

int main() {
	// 1. Starts in IdlePassthrough: standalone overlay/cursor allowed immediately at 0 FPS.
	{
		NativeUiIdlePolicy p;
		Require(!p.IsInActiveFg(), "Must start in IdlePassthrough");
		Require(p.CanRenderStandaloneOverlay(AtMs(0), true, false), "Static startup must allow overlay");
		Require(p.TimeUntilStandaloneOverlay(AtMs(0), true, false) == 0ns, "Zero wait on startup");
	}

	// 2. Single hover frame (0 -> 1 FPS) and sparse 5-10 FPS UI redraws stay in IdlePassthrough
	//    with zero 500 ms cursor freeze.
	{
		NativeUiIdlePolicy p;
		const double sparseTimes[] = { 100.0, 220.0, 350.0, 500.0, 950.0, 1500.0 };
		for (double t : sparseTimes) {
			const bool fg = p.PeekShouldRunActiveFgForContent(AtMs(t), false);
			Require(!fg, "Sparse/hover frames (>85 ms gap) must stay in IdlePassthrough");
			p.ObserveContentSubmitted(AtMs(t), fg, false);
			Require(!p.IsInActiveFg(), "Must remain in IdlePassthrough after sparse frame");
			Require(p.CanRenderStandaloneOverlay(AtMs(t + 3.33), true, false),
				"Cursor must stay immediately renderable after sparse frame");
		}
	}

	// 3. Static -> 60 FPS ramp: frames 1 & 2 stay in IdlePassthrough (immediate display + 300 Hz cursor),
	//    frame 3 enters ActiveFG cleanly; steady 60 FPS stays in ActiveFG.
	{
		NativeUiIdlePolicy p;
		Require(!p.PeekShouldRunActiveFgForContent(AtMs(1000.0), false), "Frame 1 stays IdlePassthrough");
		p.ObserveContentSubmitted(AtMs(1000.0), false, false);
		Require(p.CanRenderStandaloneOverlay(AtMs(1003.33), true, false), "300Hz cursor between frame 1 and 2");

		Require(!p.PeekShouldRunActiveFgForContent(AtMs(1016.67), false), "Frame 2 stays IdlePassthrough");
		p.ObserveContentSubmitted(AtMs(1016.67), false, false);
		Require(p.CanRenderStandaloneOverlay(AtMs(1020.0), true, false), "300Hz cursor between frame 2 and 3");

		Require(p.PeekShouldRunActiveFgForContent(AtMs(1033.34), false), "Frame 3 enters ActiveFG");
		p.ObserveContentSubmitted(AtMs(1033.34), true, false);
		Require(p.IsInActiveFg(), "Must be in ActiveFG on frame 3");

		// Steady 60 FPS for 10 frames stays in ActiveFG and does not allow standalone overlay mid-stream
		double t = 1033.34;
		for (int i = 0; i < 10; ++i) {
			t += 16.67;
			Require(!p.CanRenderStandaloneOverlay(AtMs(t - 1.0), true, false),
				"Steady 60 FPS must not falsely drop to IdlePassthrough");
			Require(p.PeekShouldRunActiveFgForContent(AtMs(t), false), "Steady 60 FPS stays in ActiveFG");
			p.ObserveContentSubmitted(AtMs(t), true, false);
		}

		// Pause back to 0 FPS while cursor moves: recovers in 75 ms (not 500 ms!)
		Require(!p.CanRenderStandaloneOverlay(AtMs(t + 50.0), true, false), "Wait <75ms on 60 FPS");
		const double rem = ToMs(p.TimeUntilStandaloneOverlay(AtMs(t + 50.0), true, false));
		Require(rem > 20.0 && rem < 30.0, "Remaining time should be ~25ms at +50ms");
		Require(p.CanRenderStandaloneOverlay(AtMs(t + 76.0), true, false), "Must recover to IdlePassthrough by 76ms");
		// Without UI demand, stays conservative until 500 ms
		Require(!p.CanRenderStandaloneOverlay(AtMs(t + 200.0), false, false), "Passive idle waits 500ms");
		Require(p.CanRenderStandaloneOverlay(AtMs(t + 501.0), false, false), "Passive idle unlocks at 500ms");

		p.OnIdleSubmitted(AtMs(t + 76.0), false);
		Require(!p.IsInActiveFg(), "Idle submit exits ActiveFG");
	}

	// 4. Steady 15 FPS (66.7 ms) and 24 FPS (41.7 ms) enter ActiveFG and NEVER falsely drop out
	{
		for (double periodMs : { 66.7, 41.7, 33.3, 16.7, 8.33 }) {
			NativeUiIdlePolicy p;
			double t = 100.0;
			for (int i = 0; i < 12; ++i) {
				const bool fg = p.PeekShouldRunActiveFgForContent(AtMs(t), false);
				if (i < 2) {
					Require(!fg, "First 2 frames must use entry hysteresis");
				} else {
					Require(fg, "Steady 15-120 FPS must stay in ActiveFG from frame 3");
				}
				p.ObserveContentSubmitted(AtMs(t), fg, false);
				if (i >= 3) {
					// Check right before the next content frame arrives: must NOT falsely drop
					Require(!p.CanRenderStandaloneOverlay(AtMs(t + periodMs - 1.0), true, false),
						"Steady stream must not falsely exit ActiveFG before next frame");
				}
				t += periodMs;
			}
			// After pause: must recover within UI_DEMAND_MAX_IDLE_MS (180 ms)
			Require(p.CanRenderStandaloneOverlay(AtMs(t - periodMs + 181.0), true, false),
				"Must recover within 180ms max when paused with UI demand");
		}
	}

	// 5. Urgent overlay drag/click priority:
	//    - On 30 FPS source: immediately allows IdlePassthrough and holds for 200 ms during drag
	//    - On 60 FPS source: urgent input never waits >16 ms
	{
		NativeUiIdlePolicy p30;
		double t = 100.0;
		for (int i = 0; i < 6; ++i) {
			const bool fg = p30.PeekShouldRunActiveFgForContent(AtMs(t), false);
			p30.ObserveContentSubmitted(AtMs(t), fg, false);
			t += 33.33;
		}
		Require(p30.IsInActiveFg(), "30 FPS must be ActiveFG");
		// User starts dragging toolbar at t - 33.33 + 5 ms
		const double dragT = t - 33.33 + 5.0;
		Require(p30.CanRenderStandaloneOverlay(AtMs(dragT), true, true),
			"Urgent overlay drag on 30 FPS must immediately unlock IdlePassthrough");
		p30.OnIdleSubmitted(AtMs(dragT), true);
		// Next content frame 28 ms later while still dragging / within 200 ms hold stays in IdlePassthrough
		Require(!p30.PeekShouldRunActiveFgForContent(AtMs(dragT + 28.0), true),
			"Active drag on 30 FPS must keep content in IdlePassthrough");
		p30.ObserveContentSubmitted(AtMs(dragT + 28.0), false, true);
		// Release drag -> after 200 ms hold expires, 3 consecutive frames re-enter ActiveFG
		double rt = dragT + 28.0 + 210.0;
		Require(!p30.PeekShouldRunActiveFgForContent(AtMs(rt), false), "Re-entry frame 1");
		p30.ObserveContentSubmitted(AtMs(rt), false, false);
		rt += 33.33;
		Require(!p30.PeekShouldRunActiveFgForContent(AtMs(rt), false), "Re-entry frame 2");
		p30.ObserveContentSubmitted(AtMs(rt), false, false);
		rt += 33.33;
		Require(p30.PeekShouldRunActiveFgForContent(AtMs(rt), false), "Re-entry frame 3 resumes ActiveFG");

		// 60 FPS urgent input grace <= 16 ms
		NativeUiIdlePolicy p60;
		t = 100.0;
		for (int i = 0; i < 6; ++i) {
			const bool fg = p60.PeekShouldRunActiveFgForContent(AtMs(t), false);
			p60.ObserveContentSubmitted(AtMs(t), fg, false);
			t += 16.67;
		}
		const double last60 = t - 16.67;
		const double rem60 = ToMs(p60.TimeUntilStandaloneOverlay(AtMs(last60 + 5.0), true, true));
		Require(rem60 > 9.0 && rem60 <= 11.5, "60 FPS urgent wait must be bounded to 16ms grace");
		Require(p60.CanRenderStandaloneOverlay(AtMs(last60 + 16.5), true, true),
			"60 FPS urgent click must unlock at 16ms if content paused");
	}

	// 6. Reset clears all state
	{
		NativeUiIdlePolicy p;
		p.ObserveContentSubmitted(AtMs(100), true, true);
		p.Reset();
		Require(!p.IsInActiveFg(), "Reset restores IdlePassthrough");
		Require(p.SmoothedIntervalMs() == 0.0, "Reset clears smoothed interval");
		Require(p.CanRenderStandaloneOverlay(AtMs(105), true, false), "Reset allows overlay");
	}

	// 7. Continuous 300Hz idle cursor redraws interleaved between sustained 60 FPS content
	// frames MUST NOT wipe the consecutive rapid-frame counter or block ActiveFG entry.
	{
		NativeUiIdlePolicy p;
		double t = 100.0;
		Require(!p.PeekShouldRunActiveFgForContent(AtMs(t), false), "Interleaved frame 1 stays IdlePassthrough");
		p.ObserveContentSubmitted(AtMs(t), false, false);
		for (int i = 1; i <= 4; ++i) {
			p.OnIdleSubmitted(AtMs(t + i * 3.3), false);
		}
		t += 16.67;
		Require(!p.PeekShouldRunActiveFgForContent(AtMs(t), false), "Interleaved frame 2 stays IdlePassthrough");
		p.ObserveContentSubmitted(AtMs(t), false, false);
		for (int i = 1; i <= 4; ++i) {
			p.OnIdleSubmitted(AtMs(t + i * 3.3), false);
		}
		t += 16.67;
		Require(p.PeekShouldRunActiveFgForContent(AtMs(t), false), "Interleaved frame 3 MUST enter ActiveFG");
		p.ObserveContentSubmitted(AtMs(t), true, false);
		Require(p.IsInActiveFg(), "Policy must now be in ActiveFG");
	}

	std::puts("OK: NativeUiIdlePolicyTests passed");
	return 0;
}
