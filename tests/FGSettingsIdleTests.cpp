#include "FrameGenerationParameters.h"
#include "IdlePresentationClock.h"
#include "FSR3FGPolicy.h"
#include "PresentationFrameRate.h"
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>

using namespace Magpie;
using namespace std::chrono_literals;
static unsigned checks = 0;
static void Check(bool value, const char* message) {
	++checks;
	if (!value) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
template<class Char> struct Effect {
	std::basic_string<Char> name;
	std::map<std::basic_string<Char>, float> parameters;
};
template<class Char> static void Parameters() {
	const auto key = [](std::string_view value) { return std::basic_string<Char>(value.begin(), value.end()); };
	const std::optional<float> methods[]{std::nullopt, 0.f, -1.f, 5.f, 1.5f,
		std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
	for (const auto method : methods) {
		Effect<Char> effect{key("FSR3FG\\FSR3_FrameGeneration"), {{key("amdOpticalFlowMode"), 0.f}}};
		if (method) effect.parameters[key("opticalFlowMethod")] = *method;
		effect.parameters[key("duplicateFrameFiltering")] = 1;
		effect.parameters[key("customValue")] = 42;
		Check(NormalizeFrameGenerationParameters(effect), "old/missing/invalid method migrates");
		Check(effect.parameters.at(key("opticalFlowMethod")) == 1 &&
			effect.parameters.at(key("amdOpticalFlowMode")) == 1, "default is the full AMD Quality pair");
		Check(!effect.parameters.contains(key("duplicateFrameFiltering")), "retired override removed");
		Check(effect.parameters.at(key("customValue")) == 42, "unrelated parameters preserved");
		Check(!NormalizeFrameGenerationParameters(effect), "migration is idempotent");
		auto copy = effect;
		Check(!NormalizeFrameGenerationParameters(copy) && copy.parameters == effect.parameters, "copy/export preserves normalized values");
		copy.parameters.clear();
		NormalizeFrameGenerationParameters(copy);
		Check(copy.parameters.at(key("amdOpticalFlowMode")) == 1, "reset defaults to Quality");
	}
	for (float method : {1.f, 2.f}) for (float amd : {0.f, 1.f}) for (float nv : {1.f, 2.f, 3.f, 4.f, 5.f}) {
		Effect<Char> effect{key("FSR3FG\\FSR3_FrameGeneration"), {
			{key("opticalFlowMethod"), method}, {key("amdOpticalFlowMode"), amd}, {key("nvidiaOpticalFlowQuality"), nv},
			{key("laminarOpticalFlowQuality"), 2.f}}};
		Check(!NormalizeFrameGenerationParameters(effect), "explicit valid provider and qualities preserved");
	}
	{
		// Legacy v4e amdOpticalFlowMode=2 (removed HigherQuality) normalizes to 1 (Quality).
		Effect<Char> legacyAmd{key("FSR3FG\\FSR3_FrameGeneration"), {
			{key("opticalFlowMethod"), 1.f}, {key("amdOpticalFlowMode"), 2.f},
			{key("nvidiaOpticalFlowQuality"), 3.f}, {key("laminarOpticalFlowQuality"), 2.f}}};
		Check(NormalizeFrameGenerationParameters(legacyAmd), "legacy amdOpticalFlowMode=2 normalizes");
		Check(legacyAmd.parameters.at(key("opticalFlowMethod")) == 1 &&
			legacyAmd.parameters.at(key("amdOpticalFlowMode")) == 1 &&
			legacyAmd.parameters.at(key("nvidiaOpticalFlowQuality")) == 3, "legacy amdOpticalFlowMode=2 clamps to Quality");
		Check(!NormalizeFrameGenerationParameters(legacyAmd), "normalized legacy amdOpticalFlowMode is idempotent");
	}
	for (float bad : {-1.f, 6.f, 0.5f, std::numeric_limits<float>::quiet_NaN()}) {
		Effect<Char> effect{key("FSR3FG\\FSR3_FrameGeneration"), {
			{key("opticalFlowMethod"), 2.f}, {key("amdOpticalFlowMode"), bad}, {key("nvidiaOpticalFlowQuality"), bad}}};
		Check(NormalizeFrameGenerationParameters(effect), "invalid qualities normalize");
		Check(effect.parameters.at(key("opticalFlowMethod")) == 2 &&
			effect.parameters.at(key("amdOpticalFlowMode")) == 1 &&
			effect.parameters.at(key("nvidiaOpticalFlowQuality")) == 2, "quality repair preserves provider");
	}
	for (const char* id : {"DLSSFG\\DLSS_FrameGeneration", "XeSSFG\\XeSS_FrameGeneration", "NvidiaVFX\\VFG"}) {
		Effect<Char> effect{key(id), {{key("duplicateFrameFiltering"), 0.f}, {key("opticalFlowMethod"), 0.f}}};
		Check(NormalizeFrameGenerationParameters(effect), "all FG families drop override");
		Check(effect.parameters.at(key("opticalFlowMethod")) == 0, "other FG flow semantics unchanged");
	}
	for (const char* id : {"Custom\\FG", "FSR3\\FSR3_SR", "DLSSNR\\DLSSNR_AI_Filter"}) {
		Effect<Char> effect{key(id), {{key("duplicateFrameFiltering"), 1.f}, {key("opticalFlowMethod"), 0.f}}};
		const auto before = effect.parameters;
		Check(!NormalizeFrameGenerationParameters(effect) && before == effect.parameters, "custom/SR parameters untouched");
	}
}
int main() {
	Parameters<char>(); Parameters<wchar_t>();
	IdlePresentationClock clock;
	const auto start = IdlePresentationClock::Clock::time_point{};
	clock.SetRate(60);
	Check(!clock.Remaining(start + 60s), "no replay before first completed output");
	clock.Presented(start, true);
	for (int fps : {24, 30, 60}) {
		clock.Reset(); clock.Presented(start, true);
		for (int i = 1; i <= fps * 2; ++i) {
			const auto now = start + std::chrono::microseconds(i * 1000000 / fps);
			Check(clock.Remaining(now) && *clock.Remaining(now) > 0ns, "normal input gaps must not toggle FG");
			clock.Presented(now, true);
		}
	}
	clock.Reset(); clock.Presented(start, true);
	Check(*clock.Remaining(start + 499ms) > 0ns, "idle entry grace period");
	Check(*clock.Remaining(start + 500ms) == 0ns, "static output reaches idle deadline");
	clock.Attempted(start + 500ms);
	Check(*clock.Remaining(start + 510ms) > 0ns, "failed capacity attempt cannot busy spin");
	Check(*clock.Remaining(start + 517ms) == 0ns, "steady idle follows target rate");
	clock.Presented(start + 517ms, false);
	Check(*clock.Remaining(start + 518ms) > 15ms, "successful replay advances deadline");
	clock.Presented(start + 520ms, true);
	Check(*clock.Remaining(start + 550ms) > 0ns, "new content exits idle");
	clock.SetRate(0);
	Check(!clock.Remaining(start + 60s), "idle off removes deadline");
	clock.SetRate(std::numeric_limits<double>::quiet_NaN());
	Check(!clock.Remaining(start), "invalid rate disables replay");
	clock.Reset(); clock.SetRate(1); clock.Presented(start, true);
	Check(*clock.Remaining(start + 500ms) > 0ns && *clock.Remaining(start + 1s) == 0ns, "low idle rate respected");

	// Proxy-FG two-way hysteresis: 2000 ms slow-enter + 500 ms 2-frame resume confirm window at 60 Hz replay.
	{
		IdlePresentationClock proxyClock;
		proxyClock.SetRate(60);
		proxyClock.SetEnterDelay(2000ms);
		proxyClock.SetResumeConfirmWindow(500ms);
		proxyClock.Presented(start, true);
		Check(!proxyClock.IsIdle() && !proxyClock.ShouldPresentContentAsPassthrough(start + 100ms),
			"active FG never forces passthrough");
		// 1 FPS (1000 ms gap) and 2 FPS (500 ms gap) must stay in ActiveFG (< 2000 ms enter delay).
		for (int i = 1; i <= 5; ++i) {
			const auto t = start + std::chrono::milliseconds(i * 1000);
			Check(*proxyClock.Remaining(t) > 0ns && !proxyClock.IsIdle(),
				"1 FPS sparse content never enters proxy-FG idle passthrough");
			proxyClock.Presented(t, true);
		}
		const auto lastSparse = start + 5000ms;
		Check(*proxyClock.Remaining(lastSparse + 1999ms) > 0ns, "1999 ms silence stays in ActiveFG");
		Check(*proxyClock.Remaining(lastSparse + 2000ms) == 0ns, "2000 ms silence enters proxy-FG IdlePassthrough");
		proxyClock.Attempted(lastSparse + 2000ms);
		Check(proxyClock.IsIdle(), "Attempted marks proxy-FG idle");
		proxyClock.Presented(lastSparse + 2017ms, false);
		Check(*proxyClock.Remaining(lastSparse + 2018ms) > 14ms && *proxyClock.Remaining(lastSparse + 2034ms) == 0ns,
			"phase-anchored 60 Hz idle passthrough cadence");
		// Single isolated pulse during idle renders in passthrough without toggling FG.
		const auto pulse1 = lastSparse + 2500ms;
		Check(proxyClock.ShouldPresentContentAsPassthrough(pulse1),
			"1st isolated pulse renders immediately in passthrough");
		proxyClock.Presented(pulse1, true, true);
		Check(proxyClock.IsIdle(), "1st isolated pulse keeps IdlePassthrough without FG toggle");
		// Another isolated pulse > 500 ms later (1 FPS background noise) also stays in passthrough.
		const auto pulse2 = pulse1 + 600ms;
		Check(proxyClock.ShouldPresentContentAsPassthrough(pulse2),
			"isolated pulse > 500 ms later still stays in passthrough");
		proxyClock.Presented(pulse2, true, true);
		Check(proxyClock.IsIdle(), "slow 1 FPS noise never flaps proxy FG");
		// Continuous motion resumes: 2nd content frame within 500 ms exits IdlePassthrough!
		const auto pulse3 = pulse2 + 300ms;
		Check(!proxyClock.ShouldPresentContentAsPassthrough(pulse3),
			"2nd content frame within 500 ms confirms motion and resumes ActiveFG");
		proxyClock.Presented(pulse3, true, false);
		Check(!proxyClock.IsIdle() && *proxyClock.Remaining(pulse3 + 1000ms) > 0ns,
			"resumed ActiveFG restores full 2000 ms slow-enter delay");
		// Reset clears transient state but preserves configured 2000 ms / 500 ms policy.
		proxyClock.Reset();
		proxyClock.Presented(pulse3 + 100ms, true);
		Check(!proxyClock.IsIdle() && *proxyClock.Remaining(pulse3 + 2099ms) > 0ns &&
			*proxyClock.Remaining(pulse3 + 2100ms) == 0ns,
			"Reset preserves configured enterDelay and rate");
	}

	FSR3FGHistory history;
	const FSR3FGSourceSample first{1, 7, 3, 10000000};
	history.Submitted(first);
	for (uint64_t id = 2; id <= 12; ++id) {
		Check(history.Replay().sdkFrameId == id, "SDK replay IDs are unique");
		Check(!history.Next(first, true, true).submit, "replay cannot make old input new");
		history.ReplaySubmitted();
	}
	const auto resumed = history.Next({2,7,3,10166667}, false, true);
	Check(resumed.sdkFrameId == 13 && resumed.submit && resumed.reset == uint32_t(FSR3FGReset::Geometry), "resume preserves source chronology and resets SDK history");

	PresentationFrameRate stats;
	stats.Record(std::nullopt, 1, start);
	for (int i = 1; i <= 30; ++i) stats.RecordIdleSubmission(start + std::chrono::milliseconds(i * 20));
	const auto rate = stats.Get(start + 1s);
	Check(rate.windowStart == start && rate.windowEnd == start + 1s &&
		stats.Get(start + 1500ms).windowEnd == rate.windowEnd,
		"UI reads reuse the measured window rather than inventing output samples");
	Check(rate.real == 1 && rate.idleSubmissions == 30 && !rate.totalKnown, "idle cannot inflate input/generated rate or fill unknown output");
	Check(stats.WaitingForContent(start + 1s), "idle replay does not refresh content activity");
	const auto empty = stats.Get(start + 2s);
	Check(empty.real == 0 && empty.total == 0 && empty.idleSubmissions == 0, "quiet counters decay to zero");
	stats.Record(2, 1, start + 2s);
	Check(!stats.WaitingForContent(start + 2s), "new content clears waiting");
	const auto resumedRate = stats.Get(start + 3s);
	Check(resumedRate.total == 2 && resumedRate.real == 1 && resumedRate.generated == 1 && resumedRate.idleSubmissions == 0, "known generated frames stay separate from replays");
	stats.Reset(ContentFrameCountSource::Submitted);
	for (int i = 0; i < 60; ++i)
		stats.Record(2, 1, start + std::chrono::microseconds(i * 1000000 / 60), ContentFrameCountSource::Submitted);
	const auto submitted = stats.Get(start + 1s);
	Check(submitted.total == 120 && submitted.real == 60 && submitted.generated == 60 &&
		submitted.source == ContentFrameCountSource::Submitted, "120/60 submission rate retains provenance");
	stats.Reset(ContentFrameCountSource::Submitted);
	stats.Record(1, 1, start, ContentFrameCountSource::Submitted);
	const auto resetRate = stats.Get(start + 1s);
	Check(resetRate.totalKnown && resetRate.generated == 0 && resetRate.total == 1, "reset copy is not generated content");
	stats.Record(std::nullopt, 1, start + 1s, ContentFrameCountSource::Submitted);
	stats.Record(2, 1, start + 1500ms, ContentFrameCountSource::Submitted);
	Check(!stats.Get(start + 2s).totalKnown, "missing callback poisons the whole window instead of inventing 2x");
	stats.RecordIdleSubmission(start + 2s);
	const auto quiet = stats.Get(start + 3s);
	Check(quiet.totalKnown && quiet.real == 0 && quiet.total == 0 && quiet.idleSubmissions == 1 &&
		quiet.source == ContentFrameCountSource::Submitted, "redraw changes only R/s and preserves rate provenance");
	stats.Reset();
	stats.Record(2, 1, start);
	stats.Record(2, 1, start + 500ms, ContentFrameCountSource::Submitted);
	Check(!stats.Get(start + 1s).totalKnown, "mixed source window cannot claim one complete output count");
	stats.Reset(ContentFrameCountSource::Submitted);
	Check(stats.Get(start).real == 0 && stats.Get(start).generated == 0 && !stats.WaitingForContent(start + 10s),
		"resize/session reset discards old counts and content clock");
	std::printf("FG settings/idle production policy: %u checks passed (no SDK/display acceptance).\n", checks);
}
