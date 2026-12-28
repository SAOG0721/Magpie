#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>
#include "StartupProgressModel.h"

int main() {
	using namespace Magpie;

	const std::wstring kStartedNotice = L"Scaling started. Press the scaling shortcut again to stop.";

	// 1. Native effect classification
	assert(ClassifyNativeEffectStartupStage("DLSSNR\\DLSSNR_AI_Filter") == StartupStage::DLSSNR);
	assert(ClassifyNativeEffectStartupStage("DLSS\\DLSS_SR") == StartupStage::DLSSSR);
	assert(ClassifyNativeEffectStartupStage("XeSS\\XeSS_SR") == StartupStage::XeSSSR);
	assert(ClassifyNativeEffectStartupStage("FSR2\\FSR2_SR") == StartupStage::FSRUpscaler);
	assert(ClassifyNativeEffectStartupStage("FSR3\\FSR3_SR") == StartupStage::FSRUpscaler);
	assert(ClassifyNativeEffectStartupStage("FSR4\\FSR4_SR") == StartupStage::FSR4Upscaler);
	assert(ClassifyNativeEffectStartupStage("NvidiaVFX\\VSR") == StartupStage::NvidiaVfx);
	assert(ClassifyNativeEffectStartupStage("RTXVideo\\RTXVideo_HDR") == StartupStage::NvidiaVfx);
	assert(ClassifyNativeEffectStartupStage("NvidiaVFX\\VFG") == StartupStage::COUNT);
	assert(ClassifyNativeEffectStartupStage("NvidiaVFX\\VFX_VFG") == StartupStage::COUNT);
	assert(ClassifyNativeEffectStartupStage("Anime4K\\Anime4K_Upscale_CNN_M_x2") == StartupStage::COUNT);

	// 2. Plan construction & monotonic [0, 0.98] partitioning (including LaminarOpticalFlow)
	{
		const std::vector<StartupEffectPlanInput> dlssNrChain{
			{ "DLSSNR\\DLSSNR_AI_Filter", true, false },
			{ "DLSSFG\\DLSS_FrameGeneration", true, false }
		};
		const StartupProgressPlan plan = StartupProgressPlan::Build(dlssNrChain);
		assert(plan.spans.size() == 8);
		assert(plan.spans[0].stage == StartupStage::GraphicsInit);
		assert(plan.spans[1].stage == StartupStage::NvidiaRuntime);
		assert(plan.spans[2].stage == StartupStage::CaptureInit);
		assert(plan.spans[3].stage == StartupStage::ShaderCompile);
		assert(plan.spans[4].stage == StartupStage::DLSSNR);
		assert(plan.spans[5].stage == StartupStage::DLSSFG);
		assert(plan.spans[6].stage == StartupStage::AmdOpticalFlow);
		assert(plan.spans[7].stage == StartupStage::FirstFrameWarmup);
		assert(std::abs(plan.spans.front().start - 0.0f) < 1e-5f);
		assert(std::abs(plan.spans.back().end - StartupProgressPlan::MAX_PRE_COMPLETE_PROGRESS) < 1e-5f);
		for (size_t i = 0; i < plan.spans.size(); ++i) {
			assert(plan.spans[i].end > plan.spans[i].start);
			if (i > 0) assert(std::abs(plan.spans[i].start - plan.spans[i - 1].end) < 1e-5f);
		}
		const float dlssNrSpan = plan.spans[4].end - plan.spans[4].start;
		const float captureSpan = plan.spans[2].end - plan.spans[2].start;
		assert(dlssNrSpan > captureSpan * 4.0f);
	}

	{
		const std::vector<StartupEffectPlanInput> xessChain{
			{ "Lanczos", false, false },
			{ "XeSSFG\\XeSS_FrameGeneration", false, true }
		};
		const StartupProgressPlan plan = StartupProgressPlan::Build(xessChain);
		assert(plan.spans[0].stage == StartupStage::GraphicsInit);
		assert(plan.spans[1].stage == StartupStage::XeSSFG);
		assert(plan.spans[2].stage == StartupStage::CaptureInit);
		assert(plan.spans[3].stage == StartupStage::ShaderCompile);
		assert(plan.spans[4].stage == StartupStage::NvidiaOpticalFlow);
		assert(plan.spans[5].stage == StartupStage::FirstFrameWarmup);
	}

	{
		const std::vector<StartupEffectPlanInput> fsr3AndVfxChain{
			{ "FSR3FG\\FSR3_FrameGeneration", true, false },
			{ "NvidiaVFX\\VFG", false, false }
		};
		const StartupProgressPlan plan = StartupProgressPlan::Build(fsr3AndVfxChain);
		assert(plan.spans[0].stage == StartupStage::GraphicsInit);
		assert(plan.spans[1].stage == StartupStage::FSR3FG);
		assert(plan.spans[2].stage == StartupStage::NvidiaRuntime);
		assert(plan.spans[3].stage == StartupStage::CaptureInit);
		assert(plan.spans[4].stage == StartupStage::ShaderCompile);
		assert(plan.spans[5].stage == StartupStage::NvidiaVfxFG);
		assert(plan.spans[6].stage == StartupStage::AmdOpticalFlow);
		assert(plan.spans[7].stage == StartupStage::FirstFrameWarmup);
	}

	// 2a. Laminar Optical Flow stage planning, weight, keys, and precedence
	{
		const std::vector<StartupEffectPlanInput> laminarChain{
			{ "FrayxelFG\\Frayxel_FrameGeneration", false, false, true }
		};
		const StartupProgressPlan plan = StartupProgressPlan::Build(laminarChain);
		assert(plan.spans.size() == 6);
		assert(plan.spans[0].stage == StartupStage::GraphicsInit);
		assert(plan.spans[1].stage == StartupStage::CaptureInit);
		assert(plan.spans[2].stage == StartupStage::ShaderCompile);
		assert(plan.spans[3].stage == StartupStage::FrayxelFG);
		assert(plan.spans[4].stage == StartupStage::LaminarOpticalFlow);
		assert(plan.spans[5].stage == StartupStage::FirstFrameWarmup);
		assert(StartupStageWeight(StartupStage::LaminarOpticalFlow) == StartupStageWeight(StartupStage::AmdOpticalFlow));
		assert(StartupStageResourceKey(StartupStage::LaminarOpticalFlow, 0) == L"Loading_LaminarOpticalFlow_0");
		assert(StartupStageResourceKey(StartupStage::LaminarOpticalFlow, 2) == L"Loading_LaminarOpticalFlow_2");
		assert(StartupStageResourceKey(StartupStage::LaminarOpticalFlow, 3) == L"Loading_LaminarOpticalFlow_0");

		// Precedence: NvidiaOF > AmdOF > LaminarOF (matching Renderer.cpp)
		const std::vector<StartupEffectPlanInput> mixedAmdLaminar{
			{ "Lanczos", true, false, true }
		};
		const StartupProgressPlan planAmd = StartupProgressPlan::Build(mixedAmdLaminar);
		bool hasAmd = false;
		bool hasLaminar = false;
		for (const auto& s : planAmd.spans) {
			if (s.stage == StartupStage::AmdOpticalFlow) hasAmd = true;
			if (s.stage == StartupStage::LaminarOpticalFlow) hasLaminar = true;
		}
		assert(hasAmd && !hasLaminar);
	}

	// 2b. Restart / switch / toggle / reposition opening stages AND preserving completion notice
	{
		const std::vector<StartupEffectPlanInput> basic{ { "Lanczos", false, false } };
		const struct {
			StartupReason reason;
			StartupStage expectedOpening;
			const wchar_t* expectedKey0;
		} cases[] = {
			{ StartupReason::ParameterRestart, StartupStage::ParameterRestart, L"Loading_ParameterRestart_0" },
			{ StartupReason::SwitchEffectGroup, StartupStage::SwitchEffectGroup, L"Loading_SwitchEffectGroup_0" },
			{ StartupReason::SwitchRollback, StartupStage::SwitchRollback, L"Loading_SwitchRollback_0" },
			{ StartupReason::ToggleWindowedMode, StartupStage::ToggleWindowedMode, L"Loading_ToggleWindowedMode_0" },
			{ StartupReason::SourceReposition, StartupStage::SourceReposition, L"Loading_SourceReposition_0" },
		};
		for (const auto& c : cases) {
			const StartupProgressPlan plan = StartupProgressPlan::Build(basic, c.reason);
			assert(plan.spans.size() == 5);
			assert(plan.spans[0].stage == c.expectedOpening);
			assert(plan.spans[1].stage == StartupStage::GraphicsInit);
			assert(plan.spans.back().stage == StartupStage::FirstFrameWarmup);
			assert(std::abs(plan.spans.front().start - 0.0f) < 1e-5f);
			assert(std::abs(plan.spans.back().end - StartupProgressPlan::MAX_PRE_COMPLETE_PROGRESS) < 1e-5f);
			assert(StartupStageResourceKey(c.expectedOpening, 0) == c.expectedKey0);

			// Fast in-session restart MUST still show ShowingNotice when completionNotice is provided
			StartupProgressController ctrl;
			ctrl.Begin(99, plan);
			assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
			assert(ctrl.CurrentStage() == c.expectedOpening);
			assert(ctrl.OnEvent({ 99, StartupStage::GraphicsInit, 0, 0, true }));
			assert(ctrl.CurrentStage() == StartupStage::GraphicsInit);
			ctrl.Tick(0.10f);
			assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
			assert(ctrl.OnEvent({ 99, StartupStage::Completed, 0, 0, false, 0x1234, kStartedNotice }));
			assert(ctrl.Phase() == StartupOverlayPhase::ShowingNotice);
			assert(ctrl.NoticeText() == kStartedNotice);
			assert(ctrl.ProgressBarOpacity() == 0.0f);
		}
	}

	// 3. IsNearPresentStage edge cases (including all 12 heavy stages)
	{
		const StartupProgressPlan pureHlsl = StartupProgressPlan::Build(std::vector<StartupEffectPlanInput>{
			{ "Lanczos", false, false, false }
		});
		assert(IsNearPresentStage(StartupStage::FirstFrameWarmup, 0, 0, pureHlsl));
		assert(IsNearPresentStage(StartupStage::OverlayFonts, 0, 0, pureHlsl));
		assert(IsNearPresentStage(StartupStage::ShaderCompile, 1, 1, pureHlsl));
		assert(IsNearPresentStage(StartupStage::ShaderCompile, 3, 2, pureHlsl));
		assert(!IsNearPresentStage(StartupStage::ShaderCompile, 0, 0, pureHlsl));
		assert(!IsNearPresentStage(StartupStage::ShaderCompile, 1, 2, pureHlsl));
		assert(!IsNearPresentStage(StartupStage::GraphicsInit, 0, 0, pureHlsl));
		assert(!IsNearPresentStage(StartupStage::CaptureInit, 0, 0, pureHlsl));

		// Every single heavy stage in plan must cause ShaderCompile(N/N) to return false,
		// while FirstFrameWarmup / OverlayFonts still return true.
		const StartupStage heavyStages[] = {
			StartupStage::DLSSNR,
			StartupStage::DLSSSR,
			StartupStage::XeSSSR,
			StartupStage::FSRUpscaler,
			StartupStage::FSR4Upscaler,
			StartupStage::NvidiaVfx,
			StartupStage::DLSSFG,
			StartupStage::NvidiaVfxFG,
			StartupStage::FrayxelFG,
			StartupStage::AmdOpticalFlow,
			StartupStage::NvidiaOpticalFlow,
			StartupStage::LaminarOpticalFlow
		};
		for (StartupStage heavy : heavyStages) {
			StartupProgressPlan heavyPlan;
			heavyPlan.spans.push_back({ StartupStage::GraphicsInit, 0.0f, 0.2f });
			heavyPlan.spans.push_back({ StartupStage::ShaderCompile, 0.2f, 0.5f });
			heavyPlan.spans.push_back({ heavy, 0.5f, 0.85f });
			heavyPlan.spans.push_back({ StartupStage::FirstFrameWarmup, 0.85f, 0.98f });
			assert(!IsNearPresentStage(StartupStage::ShaderCompile, 2, 2, heavyPlan));
			assert(IsNearPresentStage(StartupStage::FirstFrameWarmup, 0, 0, heavyPlan));
			assert(IsNearPresentStage(StartupStage::OverlayFonts, 0, 0, heavyPlan));
		}
	}

	// 4. Fast start (<350ms): stays HiddenPending -> Completed -> direct ShowingNotice (no progress bar)
	{
		const std::vector<StartupEffectPlanInput> fastChain{
			{ "Lanczos", false, false, false }
		};
		StartupProgressController ctrl;
		ctrl.Begin(10, StartupProgressPlan::Build(fastChain));
		assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
		assert(!ctrl.IsVisible());
		assert(ctrl.CardOpacity() == 0.0f);

		// 200ms elapsed (< 350ms) across CaptureInit and ShaderCompile -> still hidden!
		ctrl.OnEvent({ 10, StartupStage::CaptureInit, 0, 0, true });
		for (int i = 0; i < 6; ++i) ctrl.Tick(0.016f);
		ctrl.OnEvent({ 10, StartupStage::ShaderCompile, 1, 1, true });
		for (int i = 0; i < 6; ++i) ctrl.Tick(0.016f);
		assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
		assert(!ctrl.IsVisible());
		assert(ctrl.CardOpacity() == 0.0f);

		// Completed with notice -> directly enters ShowingNotice without progress bar
		assert(ctrl.OnEvent({ 10, StartupStage::Completed, 0, 0, false, 0xBEEF, kStartedNotice }));
		assert(ctrl.Phase() == StartupOverlayPhase::ShowingNotice);
		assert(ctrl.IsVisible());
		assert(ctrl.ProgressBarOpacity() == 0.0f);
		assert(ctrl.NoticeBlend() == 1.0f);
		assert(ctrl.NoticeText() == kStartedNotice);

		// Smooth fade-in over FADE_IN_SEC (0.14s)
		float prevOpacity = ctrl.CardOpacity();
		for (int i = 0; i < 10; ++i) {
			ctrl.Tick(0.016f);
			assert(ctrl.CardOpacity() >= prevOpacity - 1e-6f);
			assert(ctrl.ProgressBarOpacity() == 0.0f);
			prevOpacity = ctrl.CardOpacity();
		}
		assert(std::abs(ctrl.CardOpacity() - 1.0f) < 1e-4f);
		assert(ctrl.Phase() == StartupOverlayPhase::ShowingNotice);

		// Dwell for ~1.9s -> still full opacity
		for (int i = 0; i < 19; ++i) ctrl.Tick(0.10f);
		assert(ctrl.Phase() == StartupOverlayPhase::ShowingNotice);
		assert(std::abs(ctrl.CardOpacity() - 1.0f) < 1e-4f);

		// Cross 2.0s dwell -> smooth fade-out -> Finished
		ctrl.Tick(0.10f); // reaches 2.0s
		ctrl.Tick(0.05f); // 50ms into fade-out
		assert(ctrl.Phase() == StartupOverlayPhase::ShowingNotice);
		assert(ctrl.CardOpacity() > 0.0f && ctrl.CardOpacity() < 1.0f);
		for (int i = 0; i < 5; ++i) ctrl.Tick(0.05f);
		assert(ctrl.Phase() == StartupOverlayPhase::Finished);
		assert(ctrl.IsFinished() && !ctrl.IsActive() && !ctrl.IsVisible());
		assert(ctrl.CardOpacity() == 0.0f);
	}

	// 4b. Fast start (<350ms) WITHOUT notice -> finishes immediately without ever showing
	{
		StartupProgressController ctrl;
		ctrl.Begin(11, StartupProgressPlan::Build({}));
		ctrl.Tick(0.10f);
		assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
		assert(ctrl.OnEvent({ 11, StartupStage::Completed, 0, 0, false }));
		assert(ctrl.Phase() == StartupOverlayPhase::Finished);
		assert(!ctrl.IsVisible() && ctrl.CardOpacity() == 0.0f);
	}

	// 5. Borderline near-present suppression (>350ms but <1200ms) & >=1200ms stall fallback reveal
	{
		const std::vector<StartupEffectPlanInput> pureHlsl{
			{ "Lanczos", false, false, false }
		};

		// Case A: FirstFrameWarmup entered at 200ms -> suppressed at 500ms, 900ms, 1150ms -> revealed at >=1200ms
		{
			StartupProgressController ctrl;
			ctrl.Begin(20, StartupProgressPlan::Build(pureHlsl));
			ctrl.Tick(0.10f);
			ctrl.Tick(0.10f);
			assert(ctrl.OnEvent({ 20, StartupStage::FirstFrameWarmup, 0, 0, true }));
			for (int i = 0; i < 9; ++i) ctrl.Tick(0.10f); // total 1.10s
			assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
			assert(!ctrl.IsVisible());

			ctrl.Tick(0.05f); // 1.15s
			assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);

			ctrl.Tick(0.06f); // 1.21s >= 1.20s stall fallback!
			assert(ctrl.Phase() == StartupOverlayPhase::RevealedLoading);
			assert(ctrl.IsVisible());
			assert(ctrl.CardOpacity() > 0.0f && ctrl.CardOpacity() < 1.0f);
		}

		// Case B: OverlayFonts entered at 250ms -> suppressed past 350ms -> fast-finish into ShowingNotice at 600ms
		{
			StartupProgressController ctrl;
			ctrl.Begin(21, StartupProgressPlan::Build(pureHlsl));
			ctrl.Tick(0.10f);
			ctrl.Tick(0.10f);
			ctrl.Tick(0.05f);
			assert(ctrl.OnEvent({ 21, StartupStage::OverlayFonts, 0, 0, true }));
			for (int i = 0; i < 4; ++i) ctrl.Tick(0.10f); // total 0.65s
			assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
			assert(ctrl.OnEvent({ 21, StartupStage::Completed, 0, 0, false, 0x100, kStartedNotice }));
			assert(ctrl.Phase() == StartupOverlayPhase::ShowingNotice);
			assert(ctrl.ProgressBarOpacity() == 0.0f);
		}

		// Case C: Pure HLSL ShaderCompile(2/2) completed at 200ms -> suppressed at 500ms
		{
			StartupProgressController ctrl;
			ctrl.Begin(22, StartupProgressPlan::Build(pureHlsl));
			ctrl.OnEvent({ 22, StartupStage::ShaderCompile, 2, 2, true });
			for (int i = 0; i < 5; ++i) ctrl.Tick(0.10f); // 0.50s
			assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
		}

		// Case D: Heavy chain (with LaminarOpticalFlow) at ShaderCompile(2/2) -> NOT near-present -> reveals at 350ms!
		{
			const std::vector<StartupEffectPlanInput> laminarChain{
				{ "Lanczos", false, false, true }
			};
			StartupProgressController ctrl;
			ctrl.Begin(23, StartupProgressPlan::Build(laminarChain));
			ctrl.OnEvent({ 23, StartupStage::ShaderCompile, 2, 2, true });
			for (int i = 0; i < 3; ++i) ctrl.Tick(0.10f); // 0.30s
			assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
			ctrl.Tick(0.06f); // 0.36s >= 0.35s
			assert(ctrl.Phase() == StartupOverlayPhase::RevealedLoading);
			assert(ctrl.IsVisible());
		}
	}

	// 6. Heavy stage reveal + 30ms completion: smooth morph with strictly monotonic opacity (NO jump/pop!)
	{
		const std::vector<StartupEffectPlanInput> chain{
			{ "DLSSNR\\DLSSNR_AI_Filter", true, false }
		};
		StartupProgressController ctrl;
		ctrl.Begin(30, StartupProgressPlan::Build(chain));
		ctrl.OnEvent({ 30, StartupStage::DLSSNR, 1, 1, true });

		// Reach reveal at 350ms + ~30ms into fade-in (still mid-fade!)
		for (int i = 0; i < 24; ++i) ctrl.Tick(0.016f); // 384ms -> ~34ms into fade-in
		assert(ctrl.Phase() == StartupOverlayPhase::RevealedLoading);
		const float opacityAtComplete = ctrl.CardOpacity();
		assert(opacityAtComplete > 0.1f && opacityAtComplete < 0.85f);

		// Complete mid-fade with notice! Opacity MUST NOT snap to 1.0!
		assert(ctrl.OnEvent({ 30, StartupStage::Completed, 0, 0, false, 0xCAFE, kStartedNotice }));
		assert(ctrl.Phase() == StartupOverlayPhase::MorphingToNotice);
		assert(std::abs(ctrl.CardOpacity() - opacityAtComplete) < 1e-6f);

		float prevOpacity = opacityAtComplete;
		float prevProgress = ctrl.DisplayedProgress();
		float prevBarOpacity = ctrl.ProgressBarOpacity();
		bool sawPartialBarDissolve = false;
		for (int i = 0; i < 20; ++i) {
			ctrl.Tick(0.016f);
			const float op = ctrl.CardOpacity();
			assert(op >= prevOpacity - 1e-6f);
			// No sudden jump > 0.30 in a single 16ms frame
			assert((op - prevOpacity) < 0.30f);
			assert(ctrl.DisplayedProgress() >= prevProgress - 1e-6f);
			assert(ctrl.ProgressBarOpacity() <= prevBarOpacity + 1e-6f);
			if (ctrl.ProgressBarOpacity() > 0.05f && ctrl.ProgressBarOpacity() < 0.95f) {
				sawPartialBarDissolve = true;
			}
			prevOpacity = op;
			prevProgress = ctrl.DisplayedProgress();
			prevBarOpacity = ctrl.ProgressBarOpacity();
			if (ctrl.Phase() == StartupOverlayPhase::ShowingNotice) {
				break;
			}
		}
		assert(sawPartialBarDissolve);
		assert(ctrl.Phase() == StartupOverlayPhase::ShowingNotice);
		assert(std::abs(ctrl.CardOpacity() - 1.0f) < 1e-4f);
		assert(std::abs(ctrl.DisplayedProgress() - 1.0f) < 1e-4f);
		assert(ctrl.ProgressBarOpacity() == 0.0f);
		assert(ctrl.NoticeBlend() == 1.0f);
	}

	// 6b. Mid-fade completion WITHOUT notice (Completing): NO opacity snap to 1.0!
	{
		const std::vector<StartupEffectPlanInput> chain{
			{ "DLSSNR\\DLSSNR_AI_Filter", true, false }
		};
		StartupProgressController ctrl;
		ctrl.Begin(31, StartupProgressPlan::Build(chain));
		ctrl.OnEvent({ 31, StartupStage::DLSSNR, 1, 1, true });
		for (int i = 0; i < 23; ++i) ctrl.Tick(0.016f); // 368ms -> ~18ms into fade-in
		assert(ctrl.Phase() == StartupOverlayPhase::RevealedLoading);
		const float opBefore = ctrl.CardOpacity();
		assert(opBefore > 0.05f && opBefore < 0.65f);

		assert(ctrl.OnEvent({ 31, StartupStage::Completed, 0, 0, false }));
		assert(ctrl.Phase() == StartupOverlayPhase::Completing);
		assert(std::abs(ctrl.CardOpacity() - opBefore) < 1e-6f);

		ctrl.Tick(0.016f);
		assert(ctrl.CardOpacity() >= opBefore - 1e-6f);
		assert(ctrl.CardOpacity() < 0.85f); // Did NOT snap to 1.0!

		for (int i = 0; i < 30; ++i) ctrl.Tick(0.016f);
		assert(ctrl.IsFinished() && ctrl.CardOpacity() == 0.0f);
	}

	// 7. Full heavy load session: reveal, monotonic progress, creep, rotation, dynamic OverlayFonts, morph & finish
	{
		const std::vector<StartupEffectPlanInput> chain{
			{ "DLSSNR\\DLSSNR_AI_Filter", true, false }
		};
		StartupProgressController ctrl;
		ctrl.Begin(42, StartupProgressPlan::Build(chain));
		assert(ctrl.IsActive() && !ctrl.IsFinished());
		assert(ctrl.CurrentStage() == StartupStage::GraphicsInit);
		assert(ctrl.DisplayedProgress() > 0.0f);

		// Advance past 350ms + 140ms fade-in
		for (int i = 0; i < 35; ++i) ctrl.Tick(0.016f); // 560ms
		assert(ctrl.Phase() == StartupOverlayPhase::RevealedLoading);
		assert(std::abs(ctrl.CardOpacity() - 1.0f) < 1e-4f);
		assert(std::abs(ctrl.CardOffsetYDip()) < 1e-4f);

		// Stale sessionId must be ignored
		assert(!ctrl.OnEvent({ 41, StartupStage::Cancelled, 0, 0, false }));
		assert(ctrl.IsActive());

		// Shader compile sub-progress advances monotonically
		assert(ctrl.OnEvent({ 42, StartupStage::ShaderCompile, 0, 4, true }));
		assert(ctrl.CurrentStage() == StartupStage::ShaderCompile);
		ctrl.Tick(0.05f);
		const float pShader0 = ctrl.DisplayedProgress();
		assert(ctrl.OnEvent({ 42, StartupStage::ShaderCompile, 4, 4, true }));
		for (int i = 0; i < 10; ++i) ctrl.Tick(0.05f);
		const float pShader4 = ctrl.DisplayedProgress();
		assert(pShader4 > pShader0);

		// Enter DLSS NR: black-box creep moves forward smoothly over 4 seconds and rotates without immediate repeats
		assert(ctrl.OnEvent({ 42, StartupStage::DLSSNR, 1, 1, true }));
		assert(ctrl.CurrentStage() == StartupStage::DLSSNR);
		assert(ctrl.MessageIndex() < StartupStageMessageCount(StartupStage::DLSSNR));
		assert(ctrl.HasPreviousMessage());
		const float pDlssStart = ctrl.DisplayedProgress();

		uint32_t prevMsgIdx = ctrl.MessageIndex();
		uint32_t rotations = 0;
		float prevP = pDlssStart;
		for (int i = 0; i < 260; ++i) { // ~4.16 seconds
			ctrl.Tick(0.016f);
			const float curP = ctrl.DisplayedProgress();
			assert(curP >= prevP - 1e-6f);
			assert(curP <= StartupProgressPlan::MAX_PRE_COMPLETE_PROGRESS + 1e-5f);
			prevP = curP;
			const uint32_t curMsgIdx = ctrl.MessageIndex();
			assert(curMsgIdx < StartupStageMessageCount(StartupStage::DLSSNR));
			if (curMsgIdx != prevMsgIdx) {
				assert(ctrl.PreviousMessageIndex() == prevMsgIdx);
				prevMsgIdx = curMsgIdx;
				++rotations;
			}
		}
		assert(prevP > pDlssStart + 0.10f);
		assert(rotations >= 2);

		// Dynamic unscheduled OverlayFonts stage keeps progress monotonic
		const float pBeforeFonts = ctrl.DisplayedProgress();
		assert(ctrl.OnEvent({ 42, StartupStage::OverlayFonts, 0, 0, true }));
		ctrl.Tick(0.05f);
		assert(ctrl.CurrentStage() == StartupStage::OverlayFonts);
		assert(ctrl.DisplayedProgress() >= pBeforeFonts - 1e-6f);

		// Completion without notice zips to 100% and fades out cleanly
		assert(ctrl.OnEvent({ 42, StartupStage::Completed, 0, 0, false }));
		assert(ctrl.IsCompleting());
		for (int i = 0; i < 6; ++i) ctrl.Tick(0.016f);
		assert(std::abs(ctrl.DisplayedProgress() - 1.0f) < 1e-4f);
		for (int i = 0; i < 25; ++i) ctrl.Tick(0.016f);
		assert(ctrl.IsFinished() && !ctrl.IsActive());
		assert(ctrl.CardOpacity() == 0.0f);
	}

	// 8. Immediate cancellation hides without fade linger in ALL active phases
	{
		// Cancel in HiddenPending
		{
			StartupProgressController ctrl;
			ctrl.Begin(7, StartupProgressPlan::Build({}));
			ctrl.Tick(0.05f);
			assert(ctrl.Phase() == StartupOverlayPhase::HiddenPending);
			assert(ctrl.OnEvent({ 7, StartupStage::Cancelled, 0, 0, false }));
			assert(ctrl.IsFinished() && !ctrl.IsActive() && !ctrl.IsVisible() && ctrl.CardOpacity() == 0.0f);
		}
		// Cancel in RevealedLoading
		{
			StartupProgressController ctrl;
			ctrl.Begin(8, StartupProgressPlan::Build({}));
			for (int i = 0; i < 30; ++i) ctrl.Tick(0.016f);
			assert(ctrl.Phase() == StartupOverlayPhase::RevealedLoading);
			assert(ctrl.OnEvent({ 8, StartupStage::Cancelled, 0, 0, false }));
			assert(ctrl.IsFinished() && !ctrl.IsActive() && !ctrl.IsVisible() && ctrl.CardOpacity() == 0.0f);
		}
		// Cancel in ShowingNotice (e.g. user presses stop shortcut while notice is still on screen)
		{
			StartupProgressController ctrl;
			ctrl.Begin(9, StartupProgressPlan::Build({}));
			ctrl.Tick(0.05f);
			assert(ctrl.OnEvent({ 9, StartupStage::Completed, 0, 0, false, 0x999, kStartedNotice }));
			ctrl.Tick(0.10f);
			assert(ctrl.Phase() == StartupOverlayPhase::ShowingNotice);
			assert(ctrl.OnEvent({ 9, StartupStage::Cancelled, 0, 0, false }));
			assert(ctrl.IsFinished() && !ctrl.IsActive() && !ctrl.IsVisible() && ctrl.CardOpacity() == 0.0f);
		}
	}

	// 9. Placement math: horizontally centered, vertically at 3/4 height (including negative multi-monitor coords)
	{
		const RECT primary{ 0, 0, 1920, 1080 };
		const POINT pt1 = ComputeOverlayPlacement(primary, 500, 94, 16);
		assert(pt1.x == (1920 - 500) / 2);
		assert(pt1.y == (1080 * 3) / 4 - 94 / 2);

		const RECT leftMonitor{ -2560, -200, 0, 1240 };
		const POINT pt2 = ComputeOverlayPlacement(leftMonitor, 500, 94, 16);
		assert(pt2.x == -2560 + (2560 - 500) / 2);
		assert(pt2.y == -200 + (1440 * 3) / 4 - 94 / 2);

		const RECT tiny{ 100, 100, 500, 220 };
		const POINT pt3 = ComputeOverlayPlacement(tiny, 500, 94, 16);
		assert(pt3.x == 116);
		assert(pt3.y == 116);
	}

	// 10. Resource key formatting, >=3 variants per active stage, and multi-seed randomization coverage
	for (uint32_t s = 0; s < static_cast<uint32_t>(StartupStage::COUNT); ++s) {
		const StartupStage stage = static_cast<StartupStage>(s);
		if (stage == StartupStage::Completed || stage == StartupStage::Cancelled) {
			continue;
		}
		assert(StartupStageMessageCount(stage) >= 3u);
	}
	assert(StartupStageResourceKey(StartupStage::DLSSNR, 0) == L"Loading_DLSSNR_0");
	assert(StartupStageResourceKey(StartupStage::DLSSNR, 5) == L"Loading_DLSSNR_5");
	assert(StartupStageResourceKey(StartupStage::DLSSNR, 6) == L"Loading_DLSSNR_0");
	assert(StartupStageResourceKey(StartupStage::ShaderCompile, 4) == L"Loading_ShaderCompile_4");
	assert(StartupStageResourceKey(StartupStage::ShaderCompile, 5) == L"Loading_ShaderCompile_0");
	assert(StartupFallbackResourceKey(StartupStage::SwitchEffectGroup, 0) == L"Loading_SwitchEffectGroupFallback_0");
	assert(StartupFallbackResourceKey(StartupStage::SwitchEffectGroup, 2) == L"Loading_SwitchEffectGroupFallback_2");
	assert(StartupFallbackResourceKey(StartupStage::SwitchEffectGroup, 3) == L"Loading_SwitchEffectGroupFallback_0");
	assert(StartupFallbackResourceKey(StartupStage::SwitchRollback, 1) == L"Loading_SwitchRollbackFallback_1");
	assert(StartupFallbackResourceKey(StartupStage::SwitchRollback, 3) == L"Loading_SwitchRollbackFallback_0");

	{
		const std::vector<StartupEffectPlanInput> dlssNrChain{
			{ "DLSSNR\\DLSSNR_AI_Filter", true, false }
		};
		const StartupProgressPlan plan = StartupProgressPlan::Build(dlssNrChain);
		uint32_t seenGraphicsMask = 0;
		uint32_t seenCaptureMask = 0;
		uint32_t seenDlssNrMask = 0;
		for (uint64_t seed = 1; seed <= 96; ++seed) {
			StartupProgressController ctrl;
			ctrl.Begin(seed, plan, seed);
			seenGraphicsMask |= (1u << ctrl.MessageIndex());
			assert(ctrl.OnEvent({ seed, StartupStage::CaptureInit, 0, 0, true }));
			seenCaptureMask |= (1u << ctrl.MessageIndex());
			assert(ctrl.OnEvent({ seed, StartupStage::DLSSNR, 1, 1, true }));
			seenDlssNrMask |= (1u << ctrl.MessageIndex());
		}
		assert(seenGraphicsMask == ((1u << StartupStageMessageCount(StartupStage::GraphicsInit)) - 1u));
		assert(seenCaptureMask == ((1u << StartupStageMessageCount(StartupStage::CaptureInit)) - 1u));
		assert(seenDlssNrMask == ((1u << StartupStageMessageCount(StartupStage::DLSSNR)) - 1u));
	}

	std::cout << "All startup progress model, phase-gating, morphing, Laminar OF, cancellation and placement tests passed.\n";
	return 0;
}
