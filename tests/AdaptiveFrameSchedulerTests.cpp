#include "AdaptiveFrameScheduler.h"
#include "EffectParameterRules.h"
#include "FrayxelFGParameters.h"
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <unordered_map>

using namespace Magpie;

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
	if (!cond) {
		std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
		++g_failures;
	}
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

void TestParameterContractAndVisibility() {
	static_assert(NormalizeFrayxelGenerationMode(0) == FrayxelGenerationMode::Fixed);
	static_assert(NormalizeFrayxelGenerationMode(1) == FrayxelGenerationMode::Adaptive);
	static_assert(NormalizeFrayxelGenerationMode(2) == FrayxelGenerationMode::Fixed);
	static_assert(NormalizeFrayxelGenerationMode(-1) == FrayxelGenerationMode::Fixed);
	static_assert(NormalizeFrayxelAdaptiveTargetSource(0) == FrayxelAdaptiveTargetSource::DisplayRefreshRatio);
	static_assert(NormalizeFrayxelAdaptiveTargetSource(1) == FrayxelAdaptiveTargetSource::CustomFps);
	static_assert(NormalizeFrayxelAdaptiveTargetSource(9) == FrayxelAdaptiveTargetSource::DisplayRefreshRatio);
	static_assert(NormalizeFrayxelRefreshRatio(40) == 50u);
	static_assert(NormalizeFrayxelRefreshRatio(95) == 95u);
	static_assert(NormalizeFrayxelRefreshRatio(120) == 100u);
	static_assert(NormalizeFrayxelAdaptiveTargetFps(10) == 30u);
	static_assert(NormalizeFrayxelAdaptiveTargetFps(144) == 144u);
	static_assert(NormalizeFrayxelAdaptiveTargetFps(500) == 360u);

	CHECK(std::abs(ComputeFrayxelAdaptiveTargetFps(
		FrayxelAdaptiveTargetSource::DisplayRefreshRatio, 95, 120, 144.0) - 136.8) < 1e-6);
	CHECK(std::abs(ComputeFrayxelAdaptiveTargetFps(
		FrayxelAdaptiveTargetSource::DisplayRefreshRatio, 100, 120, 165.0) - 165.0) < 1e-6);
	CHECK(std::abs(ComputeFrayxelAdaptiveTargetFps(
		FrayxelAdaptiveTargetSource::CustomFps, 95, 120, 144.0) - 120.0) < 1e-6);
	CHECK(std::abs(ComputeFrayxelAdaptiveTargetFps(
		FrayxelAdaptiveTargetSource::DisplayRefreshRatio, 100, 120, std::numeric_limits<double>::quiet_NaN()) - 60.0) < 1e-6);

	auto makeGetter = [](std::unordered_map<std::string, float> vals) {
		return [vals = std::move(vals)](std::string_view key, float fallback) noexcept {
			auto it = vals.find(std::string(key));
			return it == vals.end() ? fallback : it->second;
		};
	};

	// Fixed mode: multiplier visible, adaptive* hidden
	auto fixedGet = makeGetter({ {"generationMode", 0.f} });
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "generationMode", fixedGet));
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "multiplier", fixedGet));
	CHECK(!IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveTargetSource", fixedGet));
	CHECK(!IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveRefreshRatio", fixedGet));
	CHECK(!IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveTargetFps", fixedGet));
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "qualityPreset", fixedGet));

	// Adaptive + DisplayRefreshRatio
	auto ratioGet = makeGetter({ {"generationMode", 1.f}, {"adaptiveTargetSource", 0.f} });
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "generationMode", ratioGet));
	CHECK(!IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "multiplier", ratioGet));
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveTargetSource", ratioGet));
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveRefreshRatio", ratioGet));
	CHECK(!IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveTargetFps", ratioGet));
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "qualityPreset", ratioGet));

	// Adaptive + CustomFps
	auto customGet = makeGetter({ {"generationMode", 1.f}, {"adaptiveTargetSource", 1.f} });
	CHECK(!IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "multiplier", customGet));
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveTargetSource", customGet));
	CHECK(!IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveRefreshRatio", customGet));
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "adaptiveTargetFps", customGet));
	CHECK(IsEffectParameterVisible(FRAYXEL_FG_EFFECT_NAME, "qualityPreset", customGet));
}

void TestExactIntegerRatios() {
	// 60 -> 120 FPS (exact 2x)
	{
		AdaptiveFrameScheduler s;
		auto p0 = s.PlanNextPair({ 0.0, 120.0, 120.0, true, false });
		CHECK(p0.resetHistory && p0.phaseCount == 0 && p0.emitRealCurrent);

		for (int i = 0; i < 10; ++i) {
			auto p = s.PlanNextPair({ 1.0 / 60.0, 120.0, 120.0, true, false });
			CHECK(!p.resetHistory && !p.passthrough);
			CHECK(p.phaseCount == 1u);
			CHECK(std::abs(p.times[0] - 0.5f) < 1e-3f);
			CHECK(p.emitRealCurrent);
		}
	}

	// 40 -> 120 FPS (exact 3x)
	{
		AdaptiveFrameScheduler s;
		s.PlanNextPair({ 0.0, 120.0, 120.0, true, false });
		for (int i = 0; i < 10; ++i) {
			auto p = s.PlanNextPair({ 1.0 / 40.0, 120.0, 120.0, true, false });
			CHECK(p.phaseCount == 2u);
			CHECK(std::abs(p.times[0] - (1.0f / 3.0f)) < 1e-3f);
			CHECK(std::abs(p.times[1] - (2.0f / 3.0f)) < 1e-3f);
			CHECK(p.emitRealCurrent);
		}
	}
}

void TestFractionalRatiosAndEndpointSnapping() {
	// 73 FPS -> 120 FPS over 73 source frames (= 1.0 second) must yield ~120 total outputs,
	// strictly increasing phases inside (0.06, 0.94), and zero near-endpoint syntheses.
	AdaptiveFrameScheduler s;
	s.PlanNextPair({ 0.0, 120.0, 144.0, true, false });

	uint32_t totalOutputs = 0;
	uint32_t totalPhases = 0;
	uint32_t totalReals = 0;
	for (int i = 0; i < 73; ++i) {
		auto p = s.PlanNextPair({ 1.0 / 73.0, 120.0, 144.0, true, false });
		CHECK(!p.passthrough && !p.resetHistory);
		CHECK(p.phaseCount <= FRAYXEL_FG_MAX_ADAPTIVE_PHASES);
		for (uint32_t k = 0; k < p.phaseCount; ++k) {
			CHECK(p.times[k] > 0.06f && p.times[k] < 0.94f);
			if (k > 0) CHECK(p.times[k] > p.times[k - 1]);
		}
		totalPhases += p.phaseCount;
		if (p.emitRealCurrent) ++totalReals;
		totalOutputs += p.phaseCount + (p.emitRealCurrent ? 1u : 0u);
	}
	CHECK(totalOutputs >= 118u && totalOutputs <= 122u);
	CHECK(totalPhases > 90u);
	CHECK(totalReals > 0u); // Endpoint snapping catches grid ticks landing near B

	// G-Sync 95% of 144 Hz = 136.8 FPS from 60 FPS over 60 source frames (~137 outputs)
	AdaptiveFrameScheduler gsync;
	gsync.PlanNextPair({ 0.0, 136.8, 144.0, true, false });
	uint32_t gsyncOutputs = 0;
	for (int i = 0; i < 60; ++i) {
		auto p = gsync.PlanNextPair({ 1.0 / 60.0, 136.8, 144.0, true, false });
		gsyncOutputs += p.phaseCount + (p.emitRealCurrent ? 1u : 0u);
	}
	CHECK(gsyncOutputs >= 135u && gsyncOutputs <= 139u);
}

void TestPassthroughHysteresis() {
	AdaptiveFrameScheduler s;
	s.PlanNextPair({ 0.0, 120.0, 144.0, true, false });

	// Feed 120 FPS (100% >= 98%) -> must enter passthrough with updateHistoryOnly=true
	AdaptivePhasePlan p{};
	for (int i = 0; i < 5; ++i) {
		p = s.PlanNextPair({ 1.0 / 120.0, 120.0, 144.0, true, false });
	}
	CHECK(p.passthrough);
	CHECK(p.phaseCount == 0u);
	CHECK(p.emitRealCurrent);
	CHECK(p.updateHistoryOnly);
	CHECK(p.presentInterval.count() == 0);

	// Dip to 115 FPS (95.8%, between 94% and 98%) -> MUST stay in passthrough (no flicker)
	for (int i = 0; i < 25; ++i) {
		p = s.PlanNextPair({ 1.0 / 115.0, 120.0, 144.0, true, false });
		CHECK(p.passthrough);
	}

	// Drop to 100 FPS (83.3% < 94%) -> MUST exit passthrough cleanly
	bool exited = false;
	for (int i = 0; i < 15; ++i) {
		p = s.PlanNextPair({ 1.0 / 100.0, 120.0, 144.0, true, false });
		if (!p.passthrough) {
			exited = true;
			break;
		}
	}
	CHECK(exited);
}

void TestHitchClampPauseAndDisplayClamp() {
	// Non-tearing VSync/DWM must clamp 240 FPS target down to 144 Hz displayHz
	{
		AdaptiveFrameScheduler s;
		s.PlanNextPair({ 0.0, 240.0, 144.0, false, false });
		auto p = s.PlanNextPair({ 1.0 / 60.0, 240.0, 144.0, false, false });
		CHECK(std::abs(p.effectiveTargetFps - 144.0) < 1e-6);
		// With tearing/VRR allowed, custom 240 FPS is NOT clamped to 144 Hz
		auto pVrr = s.PlanNextPair({ 1.0 / 60.0, 240.0, 144.0, true, false });
		CHECK(std::abs(pVrr.effectiveTargetFps - 240.0) < 1e-6);
	}

	// Hitch (120ms spike during 60 FPS stream): clamped to max(2.5*16.7ms, 50ms) = 50ms,
	// capped at <= 5 phases + real B, evenly spaced!
	{
		AdaptiveFrameScheduler s;
		s.PlanNextPair({ 0.0, 144.0, 144.0, true, false });
		for (int i = 0; i < 5; ++i) {
			s.PlanNextPair({ 1.0 / 60.0, 144.0, 144.0, true, false });
		}
		auto hitch = s.PlanNextPair({ 0.120, 144.0, 144.0, true, false });
		CHECK(!hitch.resetHistory);
		CHECK(hitch.phaseCount == FRAYXEL_FG_MAX_ADAPTIVE_PHASES);
		CHECK(hitch.emitRealCurrent);
		for (uint32_t k = 0; k < hitch.phaseCount; ++k) {
			CHECK(hitch.times[k] > 0.0f && hitch.times[k] < 1.0f);
			if (k > 0) CHECK(hitch.times[k] > hitch.times[k - 1]);
		}
		// Present interval spread across clamped 50ms / 6 = ~8.33ms
		const double intervalMs = double(hitch.presentInterval.count()) / 1e6;
		CHECK(intervalMs >= 7.5 && intervalMs <= 9.5);
	}

	// Pause >= 250ms: resets history cleanly
	{
		AdaptiveFrameScheduler s;
		s.PlanNextPair({ 0.0, 120.0, 120.0, true, false });
		s.PlanNextPair({ 1.0 / 60.0, 120.0, 120.0, true, false });
		auto paused = s.PlanNextPair({ 0.300, 120.0, 120.0, true, false });
		CHECK(paused.resetHistory);
		CHECK(paused.phaseCount == 0u);
		CHECK(paused.emitRealCurrent);
		CHECK(paused.updateHistoryOnly);
	}

	// Fast sub-period jitter frame (e.g., 3ms arrival while target period is 8.33ms):
	// emits 0 frames, updateHistoryOnly=true, carries remainder seamlessly!
	{
		AdaptiveFrameScheduler s;
		s.PlanNextPair({ 0.0, 120.0, 144.0, true, false });
		for (int i = 0; i < 5; ++i) {
			s.PlanNextPair({ 1.0 / 60.0, 120.0, 144.0, true, false });
		}
		auto fast = s.PlanNextPair({ 0.003, 120.0, 144.0, true, false });
		CHECK(!fast.passthrough && !fast.resetHistory);
		CHECK(fast.phaseCount == 0u);
		CHECK(!fast.emitRealCurrent);
		CHECK(fast.updateHistoryOnly);
	}
}

void TestPresentedFrameCountFilter() {
	auto simulateAdaptive = [](double srcFps, double targetFps, double displayHz, uint64_t frames) {
		AdaptiveFrameScheduler sched;
		PresentedFrameCountFilter filter;
		uint64_t totalCount = 0;
		uint64_t realCount = 0;
		// Warmup frame (id=1): real only
		sched.PlanNextPair({ 0.0, targetFps, displayHz, true, false });
		{
			auto d = filter.Record(1, false, true, true);
			CHECK(d.shouldRecord && d.countRealFrame);
		}
		// Steady-state frames (ids 2..frames+1)
		for (uint64_t i = 0; i < frames; ++i) {
			const uint64_t fid = i + 2;
			const auto plan = sched.PlanNextPair({ 1.0 / srcFps, targetFps, displayHz, true, false });
			for (uint32_t k = 0; k < plan.phaseCount; ++k) {
				auto d = filter.Record(fid, true, true, true);
				CHECK(d.shouldRecord);
				totalCount += 1;
				if (d.countRealFrame) realCount += 1;
			}
			if (plan.emitRealCurrent) {
				auto d = filter.Record(fid, false, true, true);
				CHECK(d.shouldRecord);
				totalCount += 1;
				if (d.countRealFrame) realCount += 1;
				// Duplicate non-generated presentation of the same capture frameId must be suppressed!
				CHECK(!filter.ShouldRecord(fid, false));
				auto dup = filter.Record(fid, false, true, true);
				CHECK(!dup.shouldRecord && !dup.countRealFrame);
			}
		}
		return std::pair<uint64_t, uint64_t>{ totalCount, realCount };
	};

	// 60 -> 120 FPS: exact 120 total / 60 real (+60 gen)
	{
		const auto [total, real] = simulateAdaptive(60.0, 120.0, 144.0, 60);
		CHECK(total == 120 && real == 60);
	}
	// 40 -> 120 FPS: exact 120 total / 40 real (+80 gen)
	{
		const auto [total, real] = simulateAdaptive(40.0, 120.0, 144.0, 40);
		CHECK(total == 120 && real == 40);
	}
	// 60 -> 90 FPS (fractional non-snapped + snapped pairs): exact 90 total / 60 real (+30 gen)
	{
		const auto [total, real] = simulateAdaptive(60.0, 90.0, 144.0, 60);
		CHECK(total == 90 && real == 60);
	}
	// Passthrough (120 -> 120 FPS): exact 120 total / 120 real (+0 gen)
	{
		const auto [total, real] = simulateAdaptive(120.0, 120.0, 144.0, 120);
		CHECK(total == 120 && real == 120);
	}
	// Fixed (non-Adaptive) 2x & 3x parity + duplicate real suppression + zero frameId guard
	{
		PresentedFrameCountFilter filter;
		CHECK(!filter.ShouldRecord(0, false));
		CHECK(!filter.ShouldRecord(0, true));

		// Fixed 3x for frameId=10: 2 generated + 1 real -> total=3, real=1
		auto g1 = filter.Record(10, true, false, true);
		auto g2 = filter.Record(10, true, false, true);
		auto r1 = filter.Record(10, false, false, true);
		auto rDup = filter.Record(10, false, false, true);
		CHECK(g1.shouldRecord && !g1.countRealFrame);
		CHECK(g2.shouldRecord && !g2.countRealFrame);
		CHECK(r1.shouldRecord && r1.countRealFrame);
		CHECK(!rDup.shouldRecord && !rDup.countRealFrame);
	}
	// Adaptive dropped first generated slot (presented=false) still counts real on snapped real B
	{
		PresentedFrameCountFilter filter;
		auto gDrop = filter.Record(42, true, true, false);
		CHECK(gDrop.shouldRecord && !gDrop.countRealFrame);
		auto rOk = filter.Record(42, false, true, true);
		CHECK(rOk.shouldRecord && rOk.countRealFrame);
		CHECK(!filter.ShouldRecord(42, false));
		filter.Reset();
		CHECK(filter.ShouldRecord(42, false));
	}
}

} // namespace

int main() {
	TestParameterContractAndVisibility();
	TestExactIntegerRatios();
	TestFractionalRatiosAndEndpointSnapping();
	TestPassthroughHysteresis();
	TestHitchClampPauseAndDisplayClamp();
	TestPresentedFrameCountFilter();

	if (g_failures != 0) {
		std::fprintf(stderr, "AdaptiveFrameSchedulerTests FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("AdaptiveFrameSchedulerTests ALL PASSED (0 failures)\n");
	return 0;
}
