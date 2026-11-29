#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>
#include "StartupProgressModel.h"

int main() {
	using namespace Magpie;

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

	// 2. Plan construction & monotonic [0, 0.98] partitioning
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
		// DLSS NR should receive the largest single stage slice in this chain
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

	// 2b. Restart / switch / toggle / reposition opening stages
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
			StartupProgressController ctrl;
			ctrl.Begin(99, plan);
			assert(ctrl.CurrentStage() == c.expectedOpening);
			assert(ctrl.OnEvent({ 99, StartupStage::GraphicsInit, 0, 0, true }));
			assert(ctrl.CurrentStage() == StartupStage::GraphicsInit);
		}
	}

	// 3. Controller: immediate visibility (no delay threshold), monotonic progress, creep, rotation
	{
		const std::vector<StartupEffectPlanInput> chain{
			{ "DLSSNR\\DLSSNR_AI_Filter", true, false }
		};
		StartupProgressController ctrl;
		ctrl.Begin(42, StartupProgressPlan::Build(chain));
		assert(ctrl.IsActive() && !ctrl.IsFinished());
		assert(ctrl.CurrentStage() == StartupStage::GraphicsInit);
		assert(ctrl.DisplayedProgress() > 0.0f);

		// Fade-in finishes within ~110ms
		for (int i = 0; i < 10; ++i) ctrl.Tick(0.016f);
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
		assert(rotations >= 2); // Rotated at least twice in >3.3s

		// Dynamic unscheduled OverlayFonts stage keeps progress monotonic
		const float pBeforeFonts = ctrl.DisplayedProgress();
		assert(ctrl.OnEvent({ 42, StartupStage::OverlayFonts, 0, 0, true }));
		ctrl.Tick(0.05f);
		assert(ctrl.CurrentStage() == StartupStage::OverlayFonts);
		assert(ctrl.DisplayedProgress() >= pBeforeFonts - 1e-6f);

		// Completion zips to 100% and fades out cleanly
		assert(ctrl.OnEvent({ 42, StartupStage::Completed, 0, 0, false }));
		assert(ctrl.IsCompleting());
		for (int i = 0; i < 6; ++i) ctrl.Tick(0.016f); // ~96ms: zipped to 100%
		assert(std::abs(ctrl.DisplayedProgress() - 1.0f) < 1e-4f);
		for (int i = 0; i < 20; ++i) ctrl.Tick(0.016f);
		assert(ctrl.IsFinished() && !ctrl.IsActive());
		assert(ctrl.CardOpacity() == 0.0f);
	}

	// 4. Immediate cancellation hides without fade linger
	{
		StartupProgressController ctrl;
		ctrl.Begin(7, StartupProgressPlan::Build({}));
		ctrl.Tick(0.05f);
		assert(ctrl.IsActive());
		assert(ctrl.OnEvent({ 7, StartupStage::Cancelled, 0, 0, false }));
		assert(ctrl.IsFinished() && !ctrl.IsActive() && ctrl.CardOpacity() == 0.0f);
	}

	// 5. Placement math: horizontally centered, vertically at 3/4 height (including negative multi-monitor coords)
	{
		const RECT primary{ 0, 0, 1920, 1080 };
		const POINT pt1 = ComputeOverlayPlacement(primary, 500, 94, 16);
		assert(pt1.x == (1920 - 500) / 2);          // 710 -> center 960
		assert(pt1.y == (1080 * 3) / 4 - 94 / 2);   // 810 - 47 = 763 -> center 810 (exact 3/4)

		const RECT leftMonitor{ -2560, -200, 0, 1240 }; // 2560x1440 left of primary
		const POINT pt2 = ComputeOverlayPlacement(leftMonitor, 500, 94, 16);
		assert(pt2.x == -2560 + (2560 - 500) / 2);
		assert(pt2.y == -200 + (1440 * 3) / 4 - 94 / 2);

		// Tiny monitor clamps safely within margin
		const RECT tiny{ 100, 100, 500, 220 };
		const POINT pt3 = ComputeOverlayPlacement(tiny, 500, 94, 16);
		assert(pt3.x == 116);
		assert(pt3.y == 116);
	}

	// 6. Resource key formatting, >=3 variants per active stage, and multi-seed randomization coverage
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

	std::cout << "Startup progress model, easing, randomization, rotation, cancellation and 3/4 placement tests passed.\n";
	return 0;
}
