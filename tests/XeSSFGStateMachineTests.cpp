#include "XeSSFGStateMachine.h"
#include <cstdio>
#include <stdexcept>

static void Require(bool cond, const char* msg) {
	if (!cond) throw std::runtime_error(msg);
}

int main() try {
	using namespace Magpie;

	// 1. Steady 15-20 FPS heavy workload (e.g. DLSSNR + AMD OF + XeSS FG 2x: 58-78ms)
	// MUST stay cleanly in ActiveFG without idle oscillation or spurious history reset.
	{
		XeSSFGStateMachine sm;
		Require(sm.State() == XeSSFGState::ActiveFG, "Initial state must be ActiveFG");
		const auto first = sm.PlanFrame({ .explicitIdleFrame = false, .gapSinceLastContentMs = 0.0 });
		Require(first.shouldRunFG && first.resetHistory && !first.transitionToIdle, "First frame runs FG with reset");
		sm.OnFrameTagged(true);

		for (int i = 0; i < 200; ++i) {
			const double gapMs = (i % 3 == 0) ? 78.0 : ((i % 3 == 1) ? 64.0 : 58.5);
			const auto plan = sm.PlanFrame({ .explicitIdleFrame = false, .gapSinceLastContentMs = gapMs });
			Require(plan.shouldRunFG && !plan.transitionToIdle && !plan.transitionToActive && !plan.resetHistory,
				"15-20 FPS workload must stay in ActiveFG without reset or idle flapping");
			sm.OnFrameTagged(true);
		}
	}

	// 2. Loading screen / pause gap >= 500ms with minFrameRate == 0:
	// Resuming frame gets resetHistory = true WITHOUT toggling FG or draining.
	{
		XeSSFGStateMachine sm;
		(void)sm.PlanFrame({});
		sm.OnFrameTagged(true);

		const auto resume = sm.PlanFrame({ .explicitIdleFrame = false, .gapSinceLastContentMs = 2400.0 });
		Require(resume.shouldRunFG && !resume.transitionToIdle && !resume.transitionToActive && resume.resetHistory,
			"Gap >= 500ms must set resetHistory without idle toggle");
		sm.OnFrameTagged(true);

		const auto next = sm.PlanFrame({ .explicitIdleFrame = false, .gapSinceLastContentMs = 58.0 });
		Require(next.shouldRunFG && !next.resetHistory, "Normal frame after reset must clear resetHistory");
	}

	// 3. Explicit BeginIdleFrame (minFrameRate > 0) transitions cleanly and defers if GPU is busy.
	{
		XeSSFGStateMachine sm;
		(void)sm.PlanFrame({});
		sm.OnFrameTagged(true);

		const auto enter = sm.PlanFrame({ .explicitIdleFrame = true, .gapSinceLastContentMs = 600.0 });
		Require(!enter.shouldRunFG && enter.transitionToIdle && enter.skipTimingAndTagging,
			"Explicit idle frame must request ActiveFG -> IdlePassthrough");

		// Simulate GPU busy during idle transition: MUST defer, never fatal!
		const auto stallAction = sm.OnFenceWaitTimeout(1000, 42, /*isIdleTransition=*/true);
		Require(stallAction == XeSSFGStallAction::DeferSkip && !sm.IsFatal(),
			"Idle transition timeout must defer without failing session");
		Require(sm.State() == XeSSFGState::ActiveFG, "Deferred transition must not mutate state");

		// Commit transition once drained
		sm.CommitIdleTransition(true);
		Require(sm.State() == XeSSFGState::IdlePassthrough, "State must enter IdlePassthrough");

		const auto steadyIdle = sm.PlanFrame({ .explicitIdleFrame = true });
		Require(!steadyIdle.shouldRunFG && !steadyIdle.transitionToIdle && steadyIdle.skipTimingAndTagging,
			"Subsequent idle frames must not re-trigger transition");

		const auto leave = sm.PlanFrame({ .explicitIdleFrame = false, .gapSinceLastContentMs = 30.0 });
		Require(leave.shouldRunFG && leave.transitionToActive && leave.resetHistory,
			"Fresh content must transition IdlePassthrough -> ActiveFG with resetHistory");
		sm.CommitIdleTransition(false);
		Require(sm.State() == XeSSFGState::ActiveFG, "State must return to ActiveFG");
	}

	// 4. Transient GPU backpressure (healthy device): warns at 2s, resets on progress,
	// only escalates at 20s zero-progress watchdog.
	{
		XeSSFGStateMachine sm;
		Require(sm.OnFenceWaitTimeout(1000, 100, false) == XeSSFGStallAction::RetryKeepWaiting, "Initial timeout retries");
		Require(sm.OnFenceWaitTimeout(2500, 100, false) == XeSSFGStallAction::RetryKeepWaiting, "<2s stays silent retry");
		Require(sm.OnFenceWaitTimeout(3100, 100, false) == XeSSFGStallAction::WarnAndRetry, ">=2s emits rate-limited warn");
		Require(sm.OnFenceWaitTimeout(5000, 100, false) == XeSSFGStallAction::RetryKeepWaiting, "Warn is rate-limited to 5s");
		Require(sm.OnFenceWaitTimeout(8200, 100, false) == XeSSFGStallAction::WarnAndRetry, "Second warn after 5s");

		// Forward GPU progress resets watchdog!
		Require(sm.OnFenceWaitTimeout(19000, 101, false) == XeSSFGStallAction::RetryKeepWaiting,
			"Progress token advance must reset stall timer");
		Require(!sm.IsFatal(), "Advancing GPU must never trigger watchdog");

		// Now freeze completely for >= 20s -> watchdog escalates once
		Require(sm.OnFenceWaitTimeout(39000, 101, false) == XeSSFGStallAction::EscalateWatchdogFatal,
			"20s zero progress must escalate to watchdog fatal");
		Require(sm.IsFatal() && sm.State() == XeSSFGState::FatalDeviceLost, "Watchdog must latch fatal");
	}

	// 5. 3 consecutive SDK failures degrade to DegradedPassthrough (non-fatal) and OnResize recovers.
	{
		XeSSFGStateMachine sm;
		Require(!sm.OnSdkPresentStatus(false), "1st SDK error does not degrade");
		Require(!sm.OnSdkPresentStatus(false), "2nd SDK error does not degrade");
		Require(sm.OnSdkPresentStatus(true) == false && sm.ConsecutiveSdkFailures() == 0, "Success resets counter");
		Require(!sm.OnSdkPresentStatus(false) && !sm.OnSdkPresentStatus(false) && sm.OnSdkPresentStatus(false),
			"3 consecutive SDK errors must degrade");
		Require(sm.State() == XeSSFGState::DegradedPassthrough && !sm.IsFatal(),
			"DegradedPassthrough must remain non-fatal");
		const auto degPlan = sm.PlanFrame({ .explicitIdleFrame = false });
		Require(!degPlan.shouldRunFG && degPlan.skipTimingAndTagging, "Degraded skips FG");

		sm.OnResizeSucceeded();
		Require(sm.State() == XeSSFGState::ActiveFG && sm.ConsecutiveSdkFailures() == 0,
			"Resize resets degradation and re-arms resetHistory");
		Require(sm.PlanFrame({}).resetHistory, "Post-resize frame must reset history");
	}

	// 6. True device loss is immediately terminal and cannot be cleared by resize.
	{
		XeSSFGStateMachine sm;
		sm.OnDeviceLost();
		Require(sm.IsFatal() && sm.State() == XeSSFGState::FatalDeviceLost, "DeviceLost is terminal");
		sm.OnResizeSucceeded();
		Require(sm.IsFatal(), "Resize cannot clear FatalDeviceLost");
	}

	// 7. Consecutive stationary IdlePassthrough frames (high-Hz native UI / cursor redraws)
	// require zero drain / zero FG toggle, and resuming on fresh content re-enables FG cleanly
	// with a history reset.
	{
		XeSSFGStateMachine sm;
		const auto first = sm.PlanFrame({});
		Require(first.shouldRunFG && first.resetHistory, "Initial content frame runs FG");
		sm.OnFrameTagged(true);

		// Enter IdlePassthrough once after >= 500ms stationary.
		const auto enterIdle = sm.PlanFrame({ .explicitIdleFrame = true, .gapSinceLastContentMs = 550.0 });
		Require(!enterIdle.shouldRunFG && enterIdle.transitionToIdle && !enterIdle.transitionToActive &&
			!enterIdle.resetHistory && enterIdle.skipTimingAndTagging,
			"First idle redraw transitions ActiveFG -> IdlePassthrough");
		sm.CommitIdleTransition(true);
		Require(sm.State() == XeSSFGState::IdlePassthrough, "State must be IdlePassthrough");

		// 300 consecutive high-Hz cursor/UI redraws must require zero drain (transitionToIdle == false),
		// zero FG toggle (shouldRunFG == false, transitionToActive == false), and zero history reset.
		for (int i = 0; i < 300; ++i) {
			const auto idleUi = sm.PlanFrame({
				.explicitIdleFrame = true,
				.gapSinceLastContentMs = 550.0 + (i + 1) * 3.33
			});
			Require(!idleUi.shouldRunFG && !idleUi.transitionToIdle && !idleUi.transitionToActive &&
				!idleUi.resetHistory && idleUi.skipTimingAndTagging,
				"Consecutive IdlePassthrough frames must require zero drain and zero FG toggle");
			Require(sm.State() == XeSSFGState::IdlePassthrough, "Must remain in IdlePassthrough");
		}

		// Real content frame arrives -> cleanly transitions back to ActiveFG with resetHistory = true.
		const auto resume = sm.PlanFrame({ .explicitIdleFrame = false, .gapSinceLastContentMs = 16.0 });
		Require(resume.shouldRunFG && resume.transitionToActive && !resume.transitionToIdle &&
			resume.resetHistory && !resume.skipTimingAndTagging,
			"Real content frame must re-enable FG with resetHistory");
		sm.CommitIdleTransition(false);
		sm.OnFrameTagged(true);
		Require(sm.State() == XeSSFGState::ActiveFG, "State must return to ActiveFG");

		// Subsequent normal content frame runs FG without transition or spurious reset.
		const auto steady = sm.PlanFrame({ .explicitIdleFrame = false, .gapSinceLastContentMs = 16.6 });
		Require(steady.shouldRunFG && !steady.transitionToActive && !steady.transitionToIdle &&
			!steady.resetHistory && !steady.skipTimingAndTagging,
			"Post-resume content frame must run steady ActiveFG");
	}

	std::puts("PASS XeSSFGStateMachine: 15-20fps stability, 500ms reset without drain, explicit idle deferral, stationary high-Hz idle passthrough, 20s watchdog, SDK degradation, device loss.");
	return 0;
} catch (const std::exception& e) {
	std::fprintf(stderr, "FAIL XeSSFGStateMachineTests: %s\n", e.what());
	return 1;
}
