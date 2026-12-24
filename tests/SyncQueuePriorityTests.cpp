#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <wil/common.h>
#include <wil/resource.h>
#include <d3d12.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "CommonDefines.h"
#include "FrameRefreshSettings.h"
#include "ScalingOptions.h"
#include "ProfileFrameRefresh.h"
#include "ConfigRecovery.h"
#include "D3D12QueueHelper.h"

using namespace Magpie;

namespace {

struct DummyOptions {
	FrameRefreshSettings frameRefresh;
	RenderSyncMode syncMode = RenderSyncMode::Default;
	bool isVRREnabled = false;
	uint32_t targetFrameQueue = 0;
	bool isFrontEdgeSyncEnabled = false;
	float frontEdgeSyncFrameRate = 0.0f;
	FrameSyncMode frameSyncMode = FrameSyncMode::FrontEdge;
	std::optional<float> maxFrameRate;
	float minFrameRate = 0.0f;
	CursorRefreshSettings cursorRefresh;
};

static rapidjson::Document ParseJson(const char* json) {
	rapidjson::Document doc;
	doc.Parse(json);
	assert(!doc.HasParseError() && doc.IsObject());
	return doc;
}

static std::string SerializeFrameRefresh(const FrameRefreshSettings& s) {
	rapidjson::StringBuffer buf;
	rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
	writer.StartObject();
	WriteProfileFrameRefresh(writer, s);
	writer.EndObject();
	return std::string(buf.GetString(), buf.GetSize());
}

void TestNormalizationAndHelpers() {
	assert(NormalizeRenderSyncMode(0) == RenderSyncMode::Default);
	assert(NormalizeRenderSyncMode(1) == RenderSyncMode::VSync);
	assert(NormalizeRenderSyncMode(2) == RenderSyncMode::AllowTearing);
	assert(NormalizeRenderSyncMode(3) == RenderSyncMode::VRR);
	assert(NormalizeRenderSyncMode(4) == RenderSyncMode::Default);
	assert(NormalizeRenderSyncMode(999) == RenderSyncMode::Default);

	assert(NormalizeTargetFrameQueue(0) == 0u);
	assert(NormalizeTargetFrameQueue(1) == 1u);
	assert(NormalizeTargetFrameQueue(2) == 2u);
	assert(NormalizeTargetFrameQueue(3) == 3u);
	assert(NormalizeTargetFrameQueue(4) == 0u);

	assert(NormalizeGpuPriorityMode(0) == GpuPriorityMode::Normal);
	assert(NormalizeGpuPriorityMode(1) == GpuPriorityMode::High);
	assert(NormalizeGpuPriorityMode(2) == GpuPriorityMode::Realtime);
	assert(NormalizeGpuPriorityMode(3) == GpuPriorityMode::Realtime);
	assert(SessionPerformanceSettings{}.gpuPriority == GpuPriorityMode::Realtime);
	assert(ScalingOptions{}.gpuPriority == GpuPriorityMode::Realtime);

	assert(NormalizeCpuPriorityMode(0) == CpuPriorityMode::Normal);
	assert(NormalizeCpuPriorityMode(1) == CpuPriorityMode::AboveNormal);
	assert(NormalizeCpuPriorityMode(2) == CpuPriorityMode::High);
	assert(NormalizeCpuPriorityMode(3) == CpuPriorityMode::Normal);

	assert(PublicationBufferMode{} == PublicationBufferMode::DualSlot);
	assert(NormalizePublicationBufferMode(0) == PublicationBufferMode::DualSlot);
	assert(NormalizePublicationBufferMode(1) == PublicationBufferMode::SingleSlot);
	assert(NormalizePublicationBufferMode(2) == PublicationBufferMode::DualSlot);
	assert(NormalizePublicationBufferMode(99) == PublicationBufferMode::DualSlot);

	{
		FrameRefreshSettings norm;
		norm.vrrEnabled = true;
		norm.syncMode = RenderSyncMode::Default;
		NormalizeSyncAndVrr(norm);
		assert(norm.syncMode == RenderSyncMode::VRR && norm.vrrEnabled);

		norm.vrrEnabled = false;
		norm.syncMode = RenderSyncMode::VRR;
		NormalizeSyncAndVrr(norm);
		assert(norm.syncMode == RenderSyncMode::VRR && norm.vrrEnabled);

		norm.vrrEnabled = true;
		norm.syncMode = RenderSyncMode::AllowTearing;
		NormalizeSyncAndVrr(norm);
		assert(norm.syncMode == RenderSyncMode::AllowTearing && !norm.vrrEnabled);
	}

	FrameRefreshSettings s;
	assert(!s.IsVrrRequested() && !s.AllowsTearing() && !s.IsVSyncRequested());

	s.SetSyncMode(RenderSyncMode::VSync);
	assert(s.syncMode == RenderSyncMode::VSync && !s.vrrEnabled);
	assert(s.IsVSyncRequested() && !s.AllowsTearing() && !s.IsVrrRequested());

	s.SetSyncMode(RenderSyncMode::AllowTearing);
	assert(s.syncMode == RenderSyncMode::AllowTearing && !s.vrrEnabled);
	assert(s.AllowsTearing() && !s.IsVrrRequested() && !s.IsVSyncRequested());

	s.SetSyncMode(RenderSyncMode::VRR);
	assert(s.syncMode == RenderSyncMode::VRR && s.vrrEnabled);
	assert(s.AllowsTearing() && s.IsVrrRequested() && !s.IsVSyncRequested());

	s.SetVrrEnabled(false);
	assert(s.syncMode == RenderSyncMode::Default && !s.vrrEnabled);

	s.SetSyncMode(RenderSyncMode::AllowTearing);
	s.SetVrrEnabled(false);
	assert(s.syncMode == RenderSyncMode::AllowTearing && !s.vrrEnabled);

	s.SetVrrEnabled(true);
	assert(s.syncMode == RenderSyncMode::VRR && s.vrrEnabled);
}

void TestEffectiveMergeAndApply() {
	// Legacy vrrEnabled=true with default syncMode projects to VRR.
	FrameRefreshSettings legacyVrr;
	legacyVrr.vrrEnabled = true;
	legacyVrr.syncMode = RenderSyncMode::Default;
	const auto effVrr = EffectiveFrameRefreshSettings(legacyVrr, false);
	assert(effVrr.syncMode == RenderSyncMode::VRR && effVrr.vrrEnabled);

	// Out-of-range queue clamps to Auto (0).
	FrameRefreshSettings badQueue;
	badQueue.targetFrameQueue = 7;
	assert(!badQueue.IsValid());
	assert(EffectiveFrameRefreshSettings(badQueue, false).targetFrameQueue == 0u);

	// ApplyFrameRefreshSettings projects syncMode, isVRREnabled, targetFrameQueue.
	DummyOptions opt;
	FrameRefreshSettings tearing;
	tearing.SetSyncMode(RenderSyncMode::AllowTearing);
	tearing.targetFrameQueue = 1;
	ApplyFrameRefreshSettings(opt, tearing, false);
	assert(opt.syncMode == RenderSyncMode::AllowTearing);
	assert(!opt.isVRREnabled);
	assert(opt.targetFrameQueue == 1u);

	FrameRefreshSettings vrr;
	vrr.SetSyncMode(RenderSyncMode::VRR);
	vrr.targetFrameQueue = 2;
	ApplyFrameRefreshSettings(opt, vrr, false);
	assert(opt.syncMode == RenderSyncMode::VRR);
	assert(opt.isVRREnabled);
	assert(opt.targetFrameQueue == 2u);

	// MergeFrameRefreshSettings: non-conflicting syncMode + targetFrameQueue edits merge cleanly.
	FrameRefreshSettings base;
	FrameRefreshSettings current = base;
	current.SetSyncMode(RenderSyncMode::AllowTearing);
	FrameRefreshSettings after = base;
	after.targetFrameQueue = 1;
	assert(MergeFrameRefreshSettings(current, base, after));
	assert(current.syncMode == RenderSyncMode::AllowTearing && !current.vrrEnabled);
	assert(current.targetFrameQueue == 1u);

	// Conflicting syncMode edits reject the merge.
	FrameRefreshSettings conflict = base;
	conflict.SetSyncMode(RenderSyncMode::VRR);
	assert(!MergeFrameRefreshSettings(current, base, conflict));
	assert(current.syncMode == RenderSyncMode::AllowTearing);

	// Legacy vrrEnabled=true with syncMode==Default is preserved across unrelated merge edits.
	FrameRefreshSettings legacyCurrent = base;
	legacyCurrent.vrrEnabled = true;
	legacyCurrent.syncMode = RenderSyncMode::Default;
	FrameRefreshSettings unrelatedEdit = base;
	unrelatedEdit.contentRate = 45.0f;
	assert(MergeFrameRefreshSettings(legacyCurrent, base, unrelatedEdit));
	assert(legacyCurrent.vrrEnabled && legacyCurrent.syncMode == RenderSyncMode::VRR);
	assert(legacyCurrent.contentRate == 45.0f);
}

void TestJsonMigrationAndRoundTrip() {
	// Legacy config: vrrEnabled=true without syncMode migrates losslessly to VRR.
	{
		const auto doc = ParseJson(R"({"frameRefresh":{"vrrEnabled":true}})");
		const auto loaded = ReadProfileFrameRefresh(doc.GetObj());
		assert(loaded.syncMode == RenderSyncMode::VRR);
		assert(loaded.vrrEnabled);
		assert(loaded.targetFrameQueue == 0u);
	}

	// Explicit syncMode=AllowTearing overrides stale vrrEnabled=true cleanly.
	{
		const auto doc = ParseJson(R"({"frameRefresh":{"vrrEnabled":true,"syncMode":2,"targetFrameQueue":1}})");
		const auto loaded = ReadProfileFrameRefresh(doc.GetObj());
		assert(loaded.syncMode == RenderSyncMode::AllowTearing);
		assert(!loaded.vrrEnabled);
		assert(loaded.AllowsTearing() && !loaded.IsVrrRequested());
		assert(loaded.targetFrameQueue == 1u);
	}

	// Out-of-range syncMode / targetFrameQueue are sanitized.
	{
		const auto doc = ParseJson(R"({"frameRefresh":{"vrrEnabled":false,"syncMode":9,"targetFrameQueue":9}})");
		const auto loaded = ReadProfileFrameRefresh(doc.GetObj());
		assert(loaded.syncMode == RenderSyncMode::Default);
		assert(!loaded.vrrEnabled);
		assert(loaded.targetFrameQueue == 0u);
	}

	// Round-trip serialization preserves syncMode, vrrEnabled, and targetFrameQueue.
	for (uint32_t sm = 0; sm <= 3; ++sm) {
		for (uint32_t q = 0; q <= 3; ++q) {
			FrameRefreshSettings src;
			src.SetSyncMode(static_cast<RenderSyncMode>(sm));
			src.targetFrameQueue = q;
			const std::string json = SerializeFrameRefresh(src);
			const auto doc = ParseJson(json.c_str());
			const auto dst = ReadProfileFrameRefresh(doc.GetObj());
			assert(dst.syncMode == src.syncMode);
			assert(dst.vrrEnabled == (sm == 3));
			assert(dst.targetFrameQueue == q);
		}
	}

	// WriteProfileFrameRefresh preserves legacy vrrEnabled=true with syncMode==Default via NormalizeSyncAndVrr.
	{
		FrameRefreshSettings legacyVrr;
		legacyVrr.vrrEnabled = true;
		legacyVrr.syncMode = RenderSyncMode::Default;
		const std::string json = SerializeFrameRefresh(legacyVrr);
		const auto doc = ParseJson(json.c_str());
		assert(doc["frameRefresh"]["vrrEnabled"].GetBool());
		assert(doc["frameRefresh"]["syncMode"].GetUint() == static_cast<uint32_t>(RenderSyncMode::VRR));
		const auto dst = ReadProfileFrameRefresh(doc.GetObj());
		assert(dst.vrrEnabled && dst.syncMode == RenderSyncMode::VRR);
	}
}

void TestConfigRecoveryValidation() {
	using namespace Magpie::ConfigRecovery;
	const std::string base =
		R"({"experimentalDlssnrSettingsVersion":2,"experimentalDlssSrSettingsVersion":1,"experimentalDepthRemovalVersion":1,"scalingModes":[],)";

	// Valid values do not trigger recovery.
	{
		const std::string valid = base +
			R"("profiles":[{"scalingMode":-1,"gpuPriority":2,"cpuPriority":1,"publicationBufferMode":1,"frameRefresh":{"syncMode":2,"targetFrameQueue":1}}]})";
		const auto plan = Prepare(valid, {}, "Recovered");
		assert(plan.kind == Kind::None && plan.fields.empty());
	}

	// Out-of-range syncMode (4), targetFrameQueue (4), gpuPriority (3), cpuPriority (3), publicationBufferMode (2) trigger repair.
	{
		const std::string invalid = base +
			R"("profiles":[{"scalingMode":-1,"gpuPriority":3,"cpuPriority":3,"publicationBufferMode":2,"frameRefresh":{"syncMode":4,"targetFrameQueue":4}}]})";
		const auto plan = Prepare(invalid, {}, "Recovered");
		assert(plan.kind == Kind::Repaired);
		assert(plan.fields.size() == 5);
		const auto& profile = plan.document["profiles"][0];
		assert(!profile.HasMember("gpuPriority"));
		assert(!profile.HasMember("cpuPriority"));
		assert(!profile.HasMember("publicationBufferMode"));
		assert(!profile["frameRefresh"].HasMember("syncMode"));
		assert(!profile["frameRefresh"].HasMember("targetFrameQueue"));
	}
}

void TestD3D12QueuePriorityHierarchy() {
	// Normal: all queues Normal regardless of FG.
	SetConfiguredD3D12QueuePolicy(GpuPriorityMode::Normal, false);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::PresentationOrFG) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::HeavyCompute) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);

	SetConfiguredD3D12QueuePolicy(GpuPriorityMode::Normal, true);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::PresentationOrFG) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::HeavyCompute) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);

	// High without FG: both High.
	SetConfiguredD3D12QueuePolicy(GpuPriorityMode::High, false);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::PresentationOrFG) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::HeavyCompute) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH);

	// High with FG: FG stays High while HeavyCompute drops to Normal so DLSSNR/AMDOF cannot starve XeSSFG/FSR3FG/DLSSFG.
	SetConfiguredD3D12QueuePolicy(GpuPriorityMode::High, true);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::PresentationOrFG) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::HeavyCompute) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);

	// Realtime: FG gets GLOBAL_REALTIME while HeavyCompute gets HIGH (preserves hierarchy).
	SetConfiguredD3D12QueuePolicy(GpuPriorityMode::Realtime, true);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::PresentationOrFG) == D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::HeavyCompute) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH);

	SetConfiguredD3D12QueuePolicy(GpuPriorityMode::Realtime, false);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::PresentationOrFG) == D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME);
	assert(ResolveConfiguredD3D12QueuePriority(D3D12QueueRole::HeavyCompute) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
}

void TestSessionPerformanceAndEffectParameterState() {
	// IsTearingSyncMode classifies tearing-capable swap-chain modes cleanly.
	assert(!IsTearingSyncMode(RenderSyncMode::Default));
	assert(!IsTearingSyncMode(RenderSyncMode::VSync));
	assert(IsTearingSyncMode(RenderSyncMode::AllowTearing));
	assert(IsTearingSyncMode(RenderSyncMode::VRR));

	// SessionPerformanceSettings equality checks every member.
	SessionPerformanceSettings base;
	SessionPerformanceSettings copy = base;
	assert(base == copy);

	copy.frameRefresh.targetFrameQueue = 1;
	assert(!(base == copy));
	copy = base;

	copy.rtssContentSync = true;
	assert(!(base == copy));
	copy = base;

	copy.gpuPriority = GpuPriorityMode::High;
	assert(!(base == copy));
	copy = base;

	copy.cpuPriority = CpuPriorityMode::High;
	assert(!(base == copy));
	copy = base;

	copy.publicationBufferMode = PublicationBufferMode::SingleSlot;
	assert(!(base == copy));
	copy = base;

	copy.duplicateFrameDetectionMode = DuplicateFrameDetectionMode::Never;
	assert(!(base == copy));

	// EffectParameterSessionState keeps AppliedPerformance and DesiredPerformance cleanly separated.
	FrameRefreshSettings initRefresh;
	initRefresh.SetSyncMode(RenderSyncMode::Default);
	initRefresh.targetFrameQueue = 2;

	EffectParameterSessionState state(
		{}, initRefresh, false, false, false,
		GpuPriorityMode::High, CpuPriorityMode::Normal,
		PublicationBufferMode::DualSlot, DuplicateFrameDetectionMode::Dynamic);

	EffectParameterSessionState::Snapshot snap;
	assert(state.ReadIfChanged(snap));
	assert(snap.revision == 1);
	assert(snap.appliedPerformance == snap.desiredPerformance);
	assert(state.AppliedPerformance() == snap.appliedPerformance);
	assert(snap.appliedPerformance.frameRefresh == initRefresh);
	assert(!snap.appliedPerformance.rtssContentSync);
	assert(snap.appliedPerformance.gpuPriority == GpuPriorityMode::High);
	assert(snap.appliedPerformance.cpuPriority == CpuPriorityMode::Normal);
	assert(snap.appliedPerformance.publicationBufferMode == PublicationBufferMode::DualSlot);
	assert(snap.appliedPerformance.duplicateFrameDetectionMode == DuplicateFrameDetectionMode::Dynamic);

	// Updating DesiredPerformance does not mutate AppliedPerformance.
	SessionPerformanceSettings nextDesired = snap.desiredPerformance;
	nextDesired.frameRefresh.SetSyncMode(RenderSyncMode::VRR);
	nextDesired.rtssContentSync = true;
	nextDesired.gpuPriority = GpuPriorityMode::Realtime;
	nextDesired.cpuPriority = CpuPriorityMode::High;
	nextDesired.publicationBufferMode = PublicationBufferMode::SingleSlot;
	nextDesired.duplicateFrameDetectionMode = DuplicateFrameDetectionMode::Always;

	state.DesiredPerformance(nextDesired);
	assert(state.ReadIfChanged(snap));
	const uint64_t revAfterDesired = snap.revision;
	assert(revAfterDesired == 2);
	assert(snap.desiredPerformance == nextDesired);
	assert(snap.frameRefresh == nextDesired.frameRefresh);
	assert(snap.rtssContentSync == true);
	assert(snap.appliedPerformance.gpuPriority == GpuPriorityMode::High);
	assert(snap.appliedPerformance.cpuPriority == CpuPriorityMode::Normal);
	assert(snap.appliedPerformance.publicationBufferMode == PublicationBufferMode::DualSlot);
	assert(snap.appliedPerformance.duplicateFrameDetectionMode == DuplicateFrameDetectionMode::Dynamic);
	assert(state.AppliedPerformance() == snap.appliedPerformance);

	// Identical DesiredPerformance is a no-op.
	state.DesiredPerformance(nextDesired);
	assert(!state.ReadIfChanged(snap));

	// Updating AppliedPerformance does not overwrite DesiredPerformance.
	SessionPerformanceSettings partiallyApplied = snap.appliedPerformance;
	partiallyApplied.cpuPriority = CpuPriorityMode::High;
	partiallyApplied.duplicateFrameDetectionMode = DuplicateFrameDetectionMode::Always;
	state.AppliedPerformance(partiallyApplied);
	assert(state.ReadIfChanged(snap));
	assert(snap.revision == revAfterDesired + 1);
	assert(snap.appliedPerformance == partiallyApplied);
	assert(snap.desiredPerformance == nextDesired);

	// Identical AppliedPerformance is a no-op.
	state.AppliedPerformance(partiallyApplied);
	assert(!state.ReadIfChanged(snap));

	// DesiredFrameRefresh preserves non-frame-refresh DesiredPerformance fields.
	FrameRefreshSettings updatedRefresh = nextDesired.frameRefresh;
	updatedRefresh.targetFrameQueue = 1;
	state.DesiredFrameRefresh(updatedRefresh, std::nullopt, false, false, true);
	assert(state.ReadIfChanged(snap));
	assert(snap.desiredPerformance.frameRefresh.targetFrameQueue == 1u);
	assert(!snap.desiredPerformance.rtssContentSync);
	assert(snap.desiredPerformance.gpuPriority == GpuPriorityMode::Realtime);
	assert(snap.desiredPerformance.publicationBufferMode == PublicationBufferMode::SingleSlot);
	assert(snap.appliedPerformance == partiallyApplied);
}

} // namespace

int main() {
	TestNormalizationAndHelpers();
	TestEffectiveMergeAndApply();
	TestJsonMigrationAndRoundTrip();
	TestConfigRecoveryValidation();
	TestD3D12QueuePriorityHierarchy();
	TestSessionPerformanceAndEffectParameterState();
	std::cout << "PASS: SyncQueuePriorityTests (sync modes, target frame queue, migration, config recovery, D3D12 queue hierarchy, session performance state)\n";
	return 0;
}
