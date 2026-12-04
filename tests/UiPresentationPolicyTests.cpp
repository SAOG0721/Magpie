#include "../src/Magpie.Core/FramePresentationTiming.h"
#include <cstdlib>
#include <iostream>

using namespace Magpie;
using namespace std::chrono_literals;
using Clock = OverlayPresentationClock::Clock;

static int checks = 0;
static void Check(bool condition, const char* message) {
	++checks;
	if (!condition) {
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

int main() {
	const Clock::time_point t0{ 10s };

	// 1. 0 FPS static on 300 Hz display: first move immediate, then phase-anchored 60.0 Hz (NOT 300 Hz).
	{
		OverlayPresentationClock c;
		c.SetRefreshRate(300.0);
		Check(c.DisplayInterval() < 4ms, "300 Hz display interval preserved");
		Check(c.Interval() >= 16ms && c.Interval() <= 17ms, "Floor interval is 60 Hz on 300 Hz display");
		Check(c.PollInterval() == 4ms, "CPU poll decoupled to 4 ms");
		Check(c.IsDue(t0, false), "First presentation before start is immediate");

		c.Presented(t0);
		Check(c.InStandaloneFloor(), "Standalone presentation enters floor mode");
		Check(!c.IsDue(t0 + 4ms, false), "300 Hz over-refresh suppressed at 4 ms");
		Check(!c.IsDue(t0 + 16ms, false), "Not due before 16.667 ms floor");
		Check(c.IsDue(t0 + 17ms, false), "Due at 60 Hz floor (17 ms)");

		// Slight 0.8 ms late wake at +17.5 ms: phase-anchored next deadline at 2 * 16.667 ms = 33.333 ms.
		c.Presented(t0 + 17500us);
		Check(!c.IsDue(t0 + 33ms, false), "Phase-anchored second standalone not early");
		Check(c.IsDue(t0 + 33400us, false), "Phase-anchored second standalone fires without drift");
		Check(c.Remaining(t0 + 33400us) == 0ns, "Overdue remaining returns 0ns");
	}

	// 2. Steady 60.0 FPS with normal WGC/DWM jitter (15.5..18.2 ms): ZERO spurious standalone redraws!
	{
		OverlayPresentationClock c;
		c.SetRefreshRate(300.0);
		Clock::time_point cur = t0;
		c.ContentPresented(cur);
		Check(!c.InStandaloneFloor(), "Content presentation exits standalone floor");
		const int jitterUs[] = { 16200, 17400, 15800, 18100, 16600, 17900, 16000, 18200 };
		for (int dt : jitterUs) {
			cur += std::chrono::microseconds(dt);
			Check(!c.IsDue(cur, false), "Steady 60 FPS with <=18.2 ms jitter must not fire spurious standalone");
			c.ContentPresented(cur);
		}
	}

	// 3. Steady 90 / 120 / 165 FPS: ZERO standalone redraws (100% piggyback on content).
	for (int fps : { 90, 120, 165 }) {
		OverlayPresentationClock c;
		c.SetRefreshRate(300.0);
		Clock::time_point cur = t0;
		c.ContentPresented(cur);
		const auto step = std::chrono::microseconds(1'000'000 / fps);
		for (int i = 0; i < 60; ++i) {
			cur += step;
			Check(!c.IsDue(cur, false), "High FPS source must never trigger standalone redraws");
			c.ContentPresented(cur);
		}
	}

	// 4. < 60 FPS sources (24 / 30 / 45 FPS): crosses 18.5 ms grace and sustains >= 60 Hz!
	{
		OverlayPresentationClock c;
		c.SetRefreshRate(240.0);
		// 30 FPS (33.333 ms): content at 0 ms, standalone at 18.5 ms, content at 33.333 ms -> 60 Hz effective.
		c.ContentPresented(t0);
		Check(!c.IsDue(t0 + 18ms, false), "Within 18.5 ms grace");
		Check(c.IsDue(t0 + 18500us, false), "30 FPS gap triggers standalone at 18.5 ms");
		c.Presented(t0 + 18500us);
		Check(c.InStandaloneFloor(), "Fallback entered 60 Hz standalone floor");
		// 24 FPS (41.667 ms): second standalone fires at 18.5 + 16.667 = 35.167 ms (< 41.667 ms).
		Check(!c.IsDue(t0 + 35ms, false), "Second standalone paced at 16.667 ms");
		Check(c.IsDue(t0 + 35200us, false), "24 FPS gets second standalone before 41.67 ms content");
	}

	// 5. < 60 Hz panel (48 Hz): gracefully caps floor to display rate (20.833 ms).
	{
		OverlayPresentationClock c;
		c.SetRefreshRate(48.0);
		c.ContentPresented(t0);
		Check(!c.IsDue(t0 + 20ms, false), "48 Hz display does not exceed panel rate");
		Check(c.IsDue(t0 + 21ms, false), "48 Hz display fires at panel interval");
	}

	// 6. Immediate actions (clicks/wheel/keys/cursor transitions) always bypass grace/floor.
	{
		OverlayPresentationClock c;
		c.SetRefreshRate(300.0);
		c.ContentPresented(t0);
		Check(c.IsDue(t0 + 1ms, true), "Immediate action must bypass piggyback grace");
		c.Presented(t0 + 1ms);
		Check(c.IsDue(t0 + 2ms, true), "Immediate action must bypass standalone floor");
	}

	std::cout << "UiPresentationPolicyTests: " << checks << " checks passed\n";
	return 0;
}
