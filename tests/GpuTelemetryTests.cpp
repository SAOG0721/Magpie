#include "../src/Magpie.Core/GpuTelemetryProviders.h"

#include "../src/Magpie.Core/third_party/adlx/ADLX.h"
#include "../src/Magpie.Core/third_party/adlx/ISystem2.h"
#include "../src/Magpie.Core/third_party/adlx/IPerformanceMonitoring.h"

#include <dxgi1_6.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace Magpie {
std::unique_ptr<IGpuTelemetryProvider> CreateAdlxTelemetryProviderForTest(
	void* system,
	void* adlMapping,
	void* perfServices
) noexcept;
}

using namespace Magpie;

namespace {

int g_checks = 0;

void Check(bool cond, const char* label) {
	if (!cond) {
		std::fprintf(stderr, "FAIL: %s\n", label);
		std::exit(1);
	}
	++g_checks;
}

bool Near(float actual, float expected, float eps = 0.25f) {
	return std::fabs(actual - expected) <= eps;
}

// =============================================================================
// 1. D3DKMT Mock Tests (NODE=5, NODEMETADATA filtering, negative RunningTime,
//    wrap-safe delta, MAX semantics, NEVER powerWatts from ADAPTERPERFDATA)
// =============================================================================
void TestD3dkmtProvider() {
	struct NodeState {
		DXGK_ENGINE_TYPE type;
		const wchar_t* name;
		LONGLONG runningTime;
	};
	std::vector<NodeState> nodes = {
		{ DXGK_ENGINE_TYPE_3D, L"", 10'000'000LL },
		{ DXGK_ENGINE_TYPE_COPY, L"", -6'414'095'038LL },                  // Negative RunningTime (observed live!)
		{ DXGK_ENGINE_TYPE_OTHER, L"Security", 50'000'000LL },             // Must be filtered out
		{ DXGK_ENGINE_TYPE_OVERLAY, L"Overlay0", 50'000'000LL },           // Must be filtered out
		{ DXGK_ENGINE_TYPE_CRYPTO, L"", 50'000'000LL },                    // Must be filtered out
		{ DXGK_ENGINE_TYPE_OTHER, L"OFA_0", (std::numeric_limits<LONGLONG>::max)() - 500'000LL }, // Wrap across INT64_MAX -> INT64_MIN
		{ DXGK_ENGINE_TYPE_VIDEO_ENCODE, L"", 2'000'000LL }
	};
	int64_t fakeClock100ns = 100'000'000LL;
	ULONG fakePerfPower = 176;      // 17.6% TDP (MUST NOT be written into powerWatts!)
	ULONG fakePerfTemp = 543;       // 54.3 C
	UINT openCount = 0;
	UINT closeCount = 0;

	D3dkmtOps ops{};
	ops.openAdapterFromLuid = [&](D3DKMT_OPENADAPTERFROMLUID* a) -> NTSTATUS {
		++openCount;
		a->hAdapter = 0x1234;
		return 0;
	};
	ops.closeAdapter = [&](const D3DKMT_CLOSEADAPTER* a) -> NTSTATUS {
		Check(a->hAdapter == 0x1234, "D3DKMT closes exact adapter handle");
		++closeCount;
		return 0;
	};
	ops.queryAdapterInfo = [&](const D3DKMT_QUERYADAPTERINFO* q) -> NTSTATUS {
		if (q->Type == KMTQAITYPE_ADAPTERADDRESS) {
			auto* addr = static_cast<D3DKMT_ADAPTERADDRESS*>(q->pPrivateDriverData);
			addr->BusNumber = 1;
			addr->DeviceNumber = 0;
			addr->FunctionNumber = 0;
			return 0;
		}
		if (q->Type == KMTQAITYPE_NODEMETADATA) {
			auto* nm = static_cast<D3DKMT_NODEMETADATA*>(q->pPrivateDriverData);
			const UINT idx = nm->NodeOrdinalAndAdapterIndex & 0xFFFFu;
			if (idx >= nodes.size()) return static_cast<NTSTATUS>(0xC000000D);
			nm->NodeData.EngineType = nodes[idx].type;
			wcsncpy_s(nm->NodeData.FriendlyName, nodes[idx].name, _TRUNCATE);
			return 0;
		}
		if (q->Type == KMTQAITYPE_ADAPTERPERFDATA) {
			auto* perf = static_cast<D3DKMT_ADAPTER_PERFDATA*>(q->pPrivateDriverData);
			perf->Power = fakePerfPower;
			perf->Temperature = fakePerfTemp;
			return 0;
		}
		return static_cast<NTSTATUS>(0xC00000BB);
	};
	ops.queryStatistics = [&](D3DKMT_QUERYSTATISTICS* s) -> NTSTATUS {
		if (s->Type == D3DKMT_QUERYSTATISTICS_ADAPTER) {
			s->QueryResult.AdapterInformation.NodeCount = static_cast<UINT>(nodes.size());
			return 0;
		}
		Check(s->Type == D3DKMT_QUERYSTATISTICS_NODE, "D3DKMT queries NODE (5), not SEGMENT (3)");
		const UINT idx = s->QueryNode.NodeId;
		if (idx >= nodes.size()) return static_cast<NTSTATUS>(0xC000000D);
		s->QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart = nodes[idx].runningTime;
		return 0;
	};
	ops.clock100ns = [&]() -> int64_t { return fakeClock100ns; };

	AdapterIdentity id{};
	id.luid = { 0x11906, 0 };
	id.vendorId = 0x1002;
	id.pciBdf = QueryAdapterPciBdf(id.luid, ops);
	Check(id.pciBdf.has_value() && *id.pciBdf == PciBdf{ 1, 0, 0 }, "QueryAdapterPciBdf resolves 1:0.0");

	{
		D3dkmtTelemetryProvider provider(ops);
		Check(provider.Initialize(id), "D3DKMT initializes cleanly");
		// Eligible nodes: 3D(0), COPY(1), OFA_0(5), VIDEO_ENCODE(6) => 4 nodes (Security/Overlay/Crypto filtered)
		Check(provider.EligibleNodeCount() == 4, "NODEMETADATA filters Security/Overlay/Crypto");
		Check(provider.NeedsBaselinePriming(), "D3DKMT reports baseline priming needed initially");

		// Sample 1: primes baseline + reads instantaneous temperature ONLY (never power!)
		GpuTelemetrySample s1{};
		provider.Sample(s1);
		Check(!s1.usagePercent.has_value(), "D3DKMT first sample establishes baseline without fake 0%");
		Check(s1.temperatureC.has_value() && Near(*s1.temperatureC, 54.3f), "D3DKMT temperature fallback works");
		Check(!s1.powerWatts.has_value() && !s1.powerPercent.has_value(),
			"D3DKMT NEVER writes ADAPTERPERFDATA::Power (176) into powerWatts/powerPercent");
		Check(!provider.NeedsBaselinePriming(), "Baseline primed after first sample");

		// Advance 250ms (= 2,500,000 ticks of 100ns)
		fakeClock100ns += 2'500'000LL;
		nodes[0].runningTime += 1'500'000LL;     // 3D: 60%
		nodes[1].runningTime += 1'000'000LL;     // Negative COPY: 40%
		nodes[2].runningTime += 2'400'000LL;     // Filtered Security: 96% (must be ignored!)
		// Wrap node 5 across INT64_MAX -> INT64_MIN by +1,750,000 ticks (70%!)
		nodes[5].runningTime = static_cast<LONGLONG>(
			static_cast<uint64_t>(nodes[5].runningTime) + 1'750'000ULL);
		nodes[6].runningTime += 1'250'000LL;     // Video Encode: 50%
		fakePerfPower = 11000;                   // mW quirk driver: STILL must never become 1100W!

		GpuTelemetrySample s2{};
		provider.Sample(s2);
		Check(s2.usagePercent.has_value() && Near(*s2.usagePercent, 70.0f),
			"D3DKMT uses wrap-safe unsigned delta & MAX across eligible nodes (70%, ignoring Security 96% and not summing >100%)");
		Check(!s2.powerWatts.has_value() && !s2.powerPercent.has_value(),
			"D3DKMT NEVER writes mW-like ADAPTERPERFDATA::Power (11000) into powerWatts");

		// Test negative-only progression without wrap (like live RTX 5070 Ti Node 3)
		fakeClock100ns += 2'500'000LL;
		nodes[0].runningTime += 250'000LL;       // 10%
		nodes[1].runningTime += 1'125'000LL;     // Negative -6413095038 -> -6411970038 => 45%
		nodes[5].runningTime += 0;
		nodes[6].runningTime += 0;
		GpuTelemetrySample s3{};
		provider.Sample(s3);
		Check(s3.usagePercent.has_value() && Near(*s3.usagePercent, 45.0f),
			"D3DKMT handles negative LONGLONG RunningTime accurately (45%)");

		// SetActive(false) clears baseline so next wake requires priming
		provider.SetActive(false);
		Check(provider.NeedsBaselinePriming(), "SetActive(false) clears D3DKMT baseline");
	}
	Check(openCount == closeCount, "D3DKMT balances Open/CloseAdapter handles");

	// Virtual adapter sentinel 0xFFFFFFFF -> nullopt PCI BDF
	D3dkmtOps virtualOps = ops;
	virtualOps.queryAdapterInfo = [](const D3DKMT_QUERYADAPTERINFO* q) -> NTSTATUS {
		if (q->Type == KMTQAITYPE_ADAPTERADDRESS) {
			auto* addr = static_cast<D3DKMT_ADAPTERADDRESS*>(q->pPrivateDriverData);
			addr->BusNumber = 0xFFFFFFFFu;
			addr->DeviceNumber = 0xFFFFFFFFu;
			addr->FunctionNumber = 0xFFFFFFFFu;
			return 0;
		}
		return static_cast<NTSTATUS>(0xC00000BB);
	};
	Check(!QueryAdapterPciBdf(id.luid, virtualOps).has_value(), "Virtual adapter 0xFFFFFFFF yields nullopt BDF");
}

// =============================================================================
// 2. NVML Mock Tests (PCI BDF exact match, dual identical GPUs, mismatch rejection)
// =============================================================================
struct FakeNvmlGpu {
	unsigned int bus;
	unsigned int device;
	const char* busId;
	const char* name;
	unsigned int util;
	unsigned int temp;
	unsigned int powerMw;
	unsigned int enforcedLimitMw;
	unsigned int mgmtLimitMw;
};

static std::vector<FakeNvmlGpu> g_fakeNvmlGpus;
static bool g_nvmlPciSupported = true;

NvmlAbi::ReturnCode MockNvmlCount(unsigned int* out) {
	*out = static_cast<unsigned int>(g_fakeNvmlGpus.size());
	return NvmlAbi::SUCCESS;
}
NvmlAbi::ReturnCode MockNvmlHandle(unsigned int idx, NvmlAbi::DeviceHandle* out) {
	if (idx >= g_fakeNvmlGpus.size()) return 1;
	*out = reinterpret_cast<NvmlAbi::DeviceHandle>(static_cast<uintptr_t>(idx + 1));
	return NvmlAbi::SUCCESS;
}
NvmlAbi::ReturnCode MockNvmlPci(NvmlAbi::DeviceHandle h, NvmlAbi::PciInfo* out) {
	if (!g_nvmlPciSupported) return 3;
	const size_t idx = reinterpret_cast<uintptr_t>(h) - 1;
	const auto& g = g_fakeNvmlGpus.at(idx);
	*out = {};
	out->bus = g.bus;
	out->device = g.device;
	strncpy_s(out->busId, g.busId, _TRUNCATE);
	return NvmlAbi::SUCCESS;
}
NvmlAbi::ReturnCode MockNvmlName(NvmlAbi::DeviceHandle h, char* buf, unsigned int len) {
	const size_t idx = reinterpret_cast<uintptr_t>(h) - 1;
	strncpy_s(buf, len, g_fakeNvmlGpus.at(idx).name, _TRUNCATE);
	return NvmlAbi::SUCCESS;
}
NvmlAbi::ReturnCode MockNvmlUtil(NvmlAbi::DeviceHandle h, NvmlAbi::Utilization* out) {
	const size_t idx = reinterpret_cast<uintptr_t>(h) - 1;
	out->gpu = g_fakeNvmlGpus.at(idx).util;
	out->memory = 10;
	return NvmlAbi::SUCCESS;
}
NvmlAbi::ReturnCode MockNvmlTemp(NvmlAbi::DeviceHandle h, unsigned int, unsigned int* out) {
	const size_t idx = reinterpret_cast<uintptr_t>(h) - 1;
	*out = g_fakeNvmlGpus.at(idx).temp;
	return NvmlAbi::SUCCESS;
}
NvmlAbi::ReturnCode MockNvmlPower(NvmlAbi::DeviceHandle h, unsigned int* out) {
	const size_t idx = reinterpret_cast<uintptr_t>(h) - 1;
	*out = g_fakeNvmlGpus.at(idx).powerMw;
	return NvmlAbi::SUCCESS;
}
NvmlAbi::ReturnCode MockNvmlEnforced(NvmlAbi::DeviceHandle h, unsigned int* out) {
	const size_t idx = reinterpret_cast<uintptr_t>(h) - 1;
	if (g_fakeNvmlGpus.at(idx).enforcedLimitMw == 0) return 3;
	*out = g_fakeNvmlGpus.at(idx).enforcedLimitMw;
	return NvmlAbi::SUCCESS;
}
NvmlAbi::ReturnCode MockNvmlMgmt(NvmlAbi::DeviceHandle h, unsigned int* out) {
	const size_t idx = reinterpret_cast<uintptr_t>(h) - 1;
	*out = g_fakeNvmlGpus.at(idx).mgmtLimitMw;
	return NvmlAbi::SUCCESS;
}

void TestNvmlProvider() {
	g_nvmlPciSupported = true;
	g_fakeNvmlGpus = {
		{ 1, 0, "00000000:01:00.0", "NVIDIA GeForce RTX 5070 Ti", 15, 35, 50000, 300000, 300000 },
		{ 5, 0, "00000000:05:00.0", "NVIDIA GeForce RTX 5070 Ti", 88, 72, 240000, 0, 300000 }
	};
	NvmlOps ops{
		MockNvmlCount, MockNvmlHandle, MockNvmlPci, MockNvmlName,
		MockNvmlUtil, MockNvmlTemp, MockNvmlPower, MockNvmlEnforced, MockNvmlMgmt
	};

	// Match second identical GPU strictly by PCI BDF 5:0.0
	AdapterIdentity id{};
	id.vendorId = 0x10DE;
	id.description = L"NVIDIA GeForce RTX 5070 Ti";
	id.pciBdf = PciBdf{ 5, 0, 0 };

	NvmlTelemetryProvider nvml(ops);
	Check(nvml.Initialize(id), "NVML initializes and matches second identical GPU by PCI BDF");
	GpuTelemetrySample sample{};
	nvml.Sample(sample);
	Check(sample.usagePercent && Near(*sample.usagePercent, 88.0f), "NVML reads second GPU usage (88%)");
	Check(sample.temperatureC && Near(*sample.temperatureC, 72.0f), "NVML reads second GPU temp (72C)");
	Check(sample.powerWatts && Near(*sample.powerWatts, 240.0f), "NVML reads second GPU power (240W)");
	Check(sample.powerLimitWatts && Near(*sample.powerLimitWatts, 300.0f), "NVML falls back to MgmtLimit (300W)");

	// Non-matching BDF must NOT silently bind to GPU 0
	id.pciBdf = PciBdf{ 9, 0, 0 };
	NvmlTelemetryProvider mismatch(ops);
	Check(!mismatch.Initialize(id), "NVML refuses wrong PCI BDF instead of misbinding");

	// Name fallback when BDF unavailable
	id.pciBdf.reset();
	g_fakeNvmlGpus[0].name = "NVIDIA GeForce RTX 4060";
	id.description = L"NVIDIA GeForce RTX 5070 Ti";
	NvmlTelemetryProvider byName(ops);
	Check(byName.Initialize(id), "NVML falls back to normalized name when BDF absent");
	GpuTelemetrySample sName{};
	byName.Sample(sName);
	Check(sName.usagePercent && Near(*sName.usagePercent, 88.0f), "NVML name fallback picks RTX 5070 Ti");
}

// =============================================================================
// 3. ADLX Mock Tests (real official MIT ADLX COM vtables under /W4 /WX /GR-)
// =============================================================================
class MockAdlxGpuMetrics final : public adlx::IADLXGPUMetrics {
public:
	double usage = 0.0;
	double temp = 0.0;
	double hotspot = 0.0;
	double gpuPower = 0.0;
	double tbp = 0.0;
	ADLX_RESULT tbpRes = ADLX_OK;
	ADLX_RESULT gpuPowerRes = ADLX_OK;
	ADLX_RESULT tempRes = ADLX_OK;
	ADLX_RESULT hotspotRes = ADLX_OK;

	adlx_long ADLX_STD_CALL Acquire() override { return ++_ref; }
	adlx_long ADLX_STD_CALL Release() override {
		const adlx_long r = --_ref;
		if (r == 0) delete this;
		return r;
	}
	ADLX_RESULT ADLX_STD_CALL QueryInterface(const wchar_t*, void** pp) override { *pp = nullptr; return ADLX_UNKNOWN_INTERFACE; }
	ADLX_RESULT ADLX_STD_CALL TimeStamp(adlx_int64* ms) override { *ms = 1000; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GPUUsage(adlx_double* data) override { *data = usage; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GPUClockSpeed(adlx_int* data) override { *data = 2200; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GPUVRAMClockSpeed(adlx_int* data) override { *data = 2000; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GPUTemperature(adlx_double* data) override { *data = temp; return tempRes; }
	ADLX_RESULT ADLX_STD_CALL GPUHotspotTemperature(adlx_double* data) override { *data = hotspot; return hotspotRes; }
	ADLX_RESULT ADLX_STD_CALL GPUPower(adlx_double* data) override { *data = gpuPower; return gpuPowerRes; }
	ADLX_RESULT ADLX_STD_CALL GPUTotalBoardPower(adlx_double* data) override { *data = tbp; return tbpRes; }
	ADLX_RESULT ADLX_STD_CALL GPUFanSpeed(adlx_int* data) override { *data = 1200; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GPUVRAM(adlx_int* data) override { *data = 4096; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GPUVoltage(adlx_int* data) override { *data = 1050; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GPUIntakeTemperature(adlx_double* data) override { *data = 30.0; return ADLX_OK; }

private:
	std::atomic<adlx_long> _ref{ 1 };
};

class MockAdlxMetricsSupport final : public adlx::IADLXGPUMetricsSupport {
public:
	bool usage = true;
	bool temp = true;
	bool hotspot = true;
	bool gpuPower = true;
	bool tbp = true;

	adlx_long ADLX_STD_CALL Acquire() override { return ++_ref; }
	adlx_long ADLX_STD_CALL Release() override {
		const adlx_long r = --_ref;
		if (r == 0) delete this;
		return r;
	}
	ADLX_RESULT ADLX_STD_CALL QueryInterface(const wchar_t*, void** pp) override { *pp = nullptr; return ADLX_UNKNOWN_INTERFACE; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUUsage(adlx_bool* s) override { *s = usage; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUClockSpeed(adlx_bool* s) override { *s = false; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUVRAMClockSpeed(adlx_bool* s) override { *s = false; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUTemperature(adlx_bool* s) override { *s = temp; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUHotspotTemperature(adlx_bool* s) override { *s = hotspot; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUPower(adlx_bool* s) override { *s = gpuPower; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUTotalBoardPower(adlx_bool* s) override { *s = tbp; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUFanSpeed(adlx_bool* s) override { *s = false; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUVRAM(adlx_bool* s) override { *s = false; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUVoltage(adlx_bool* s) override { *s = false; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GetGPUUsageRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUClockSpeedRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUVRAMClockSpeedRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUTemperatureRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUHotspotTemperatureRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUPowerRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUFanSpeedRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUVRAMRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUVoltageRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUTotalBoardPowerRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUIntakeTemperatureRange(adlx_int*, adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedGPUIntakeTemperature(adlx_bool* s) override { *s = false; return ADLX_OK; }

private:
	std::atomic<adlx_long> _ref{ 1 };
};

class MockAdlxGpu final : public adlx::IADLXGPU2 {
public:
	bool exposeGpu2 = true;
	ADLX_LUID luid{};
	adlx_int uniqueId = 0;
	const char* name = "AMD Radeon RX 9070 XT";

	// Support & metrics config for this GPU
	bool supUsage = true;
	bool supTemp = true;
	bool supHotspot = true;
	bool supTbp = true;
	bool supGpuPower = true;
	double usage = 75.0;
	double temp = 64.0;
	double hotspot = 81.0;
	double tbp = 260.0;
	double gpuPower = 215.0;

	adlx_long ADLX_STD_CALL Acquire() override { return ++_ref; }
	adlx_long ADLX_STD_CALL Release() override { return --_ref; }
	ADLX_RESULT ADLX_STD_CALL QueryInterface(const wchar_t* iid, void** pp) override {
		if (exposeGpu2 && wcscmp(iid, adlx::IADLXGPU2::IID()) == 0) {
			Acquire();
			*pp = static_cast<adlx::IADLXGPU2*>(this);
			return ADLX_OK;
		}
		*pp = nullptr;
		return ADLX_UNKNOWN_INTERFACE;
	}
	ADLX_RESULT ADLX_STD_CALL VendorId(const char** v) override { *v = "1002"; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL ASICFamilyType(ADLX_ASIC_FAMILY_TYPE* t) const override { *t = ASIC_RADEON; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL Type(ADLX_GPU_TYPE* t) const override { *t = GPUTYPE_DISCRETE; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsExternal(adlx_bool* e) const override { *e = false; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL Name(const char** n) const override { *n = name; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL DriverPath(const char** p) const override { *p = ""; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL PNPString(const char** p) const override { *p = ""; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL HasDesktops(adlx_bool* h) const override { *h = true; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL TotalVRAM(adlx_uint* m) override { *m = 16384; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL VRAMType(const char** t) override { *t = "GDDR6"; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL BIOSInfo(const char**, const char**, const char**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL DeviceId(const char** d) override { *d = "7550"; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL RevisionId(const char** r) override { *r = "0"; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL SubSystemId(const char** s) override { *s = "0"; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL SubSystemVendorId(const char** s) override { *s = "0"; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL UniqueId(adlx_int* u) override { *u = uniqueId; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL PCIBusType(ADLX_PCI_BUS_TYPE* b) const override { *b = PCIE_4_0; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL PCIBusLaneWidth(adlx_uint* w) const override { *w = 16; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL MultiGPUMode(ADLX_MGPU_MODE* m) override { *m = MGPU_NONE; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL ProductName(const char** n) const override { *n = name; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL IsPowerOff(adlx_bool* s) override { *s = false; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL PowerOn() override { return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL StartPowerOff(adlx::IADLXGPUConnectChangedListener*, adlx_int) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL AbortPowerOff() override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL IsSupportedApplicationList(adlx_bool* s) override { *s = false; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GetApplications(adlx::IADLXApplicationList**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL AMDSoftwareReleaseDate(adlx_uint*, adlx_uint*, adlx_uint*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL AMDSoftwareEdition(const char**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL AMDSoftwareVersion(const char**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL DriverVersion(const char**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL AMDWindowsDriverVersion(const char**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL LUID(ADLX_LUID* out) override { *out = luid; return ADLX_OK; }

private:
	std::atomic<adlx_long> _ref{ 1 };
};

class MockAdlxGpuList final : public adlx::IADLXGPUList {
public:
	explicit MockAdlxGpuList(std::vector<MockAdlxGpu*> gpus) : _gpus(std::move(gpus)) {}
	adlx_long ADLX_STD_CALL Acquire() override { return ++_ref; }
	adlx_long ADLX_STD_CALL Release() override {
		const adlx_long r = --_ref;
		if (r == 0) delete this;
		return r;
	}
	ADLX_RESULT ADLX_STD_CALL QueryInterface(const wchar_t*, void** pp) override { *pp = nullptr; return ADLX_UNKNOWN_INTERFACE; }
	adlx_uint ADLX_STD_CALL Size() override { return static_cast<adlx_uint>(_gpus.size()); }
	adlx_bool ADLX_STD_CALL Empty() override { return _gpus.empty(); }
	adlx_uint ADLX_STD_CALL Begin() override { return 0; }
	adlx_uint ADLX_STD_CALL End() override { return static_cast<adlx_uint>(_gpus.size()); }
	ADLX_RESULT ADLX_STD_CALL At(const adlx_uint loc, adlx::IADLXInterface** pp) override {
		if (loc >= _gpus.size()) return ADLX_INVALID_ARGS;
		_gpus[loc]->Acquire();
		*pp = _gpus[loc];
		return ADLX_OK;
	}
	ADLX_RESULT ADLX_STD_CALL Clear() override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL Remove_Back() override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL Add_Back(adlx::IADLXInterface*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL At(const adlx_uint loc, adlx::IADLXGPU** pp) override {
		if (loc >= _gpus.size()) return ADLX_INVALID_ARGS;
		_gpus[loc]->Acquire();
		*pp = _gpus[loc];
		return ADLX_OK;
	}
	ADLX_RESULT ADLX_STD_CALL Add_Back(adlx::IADLXGPU*) override { return ADLX_NOT_SUPPORTED; }

private:
	std::vector<MockAdlxGpu*> _gpus;
	std::atomic<adlx_long> _ref{ 1 };
};

class MockAdlxPerfServices final : public adlx::IADLXPerformanceMonitoringServices {
public:
	int startCalls = 0;
	int stopCalls = 0;
	ADLX_RESULT startResult = ADLX_OK;

	adlx_long ADLX_STD_CALL Acquire() override { return ++_ref; }
	adlx_long ADLX_STD_CALL Release() override { return --_ref; }
	ADLX_RESULT ADLX_STD_CALL QueryInterface(const wchar_t*, void** pp) override { *pp = nullptr; return ADLX_UNKNOWN_INTERFACE; }
	ADLX_RESULT ADLX_STD_CALL GetSamplingIntervalRange(ADLX_IntRange*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL SetSamplingInterval(adlx_int) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetSamplingInterval(adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetMaxPerformanceMetricsHistorySizeRange(ADLX_IntRange*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL SetMaxPerformanceMetricsHistorySize(adlx_int) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetMaxPerformanceMetricsHistorySize(adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL ClearPerformanceMetricsHistory() override { return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GetCurrentPerformanceMetricsHistorySize(adlx_int*) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL StartPerformanceMetricsTracking() override { ++startCalls; return startResult; }
	ADLX_RESULT ADLX_STD_CALL StopPerformanceMetricsTracking() override { ++stopCalls; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GetAllMetricsHistory(adlx_int, adlx_int, adlx::IADLXAllMetricsList**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUMetricsHistory(adlx::IADLXGPU*, adlx_int, adlx_int, adlx::IADLXGPUMetricsList**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetSystemMetricsHistory(adlx_int, adlx_int, adlx::IADLXSystemMetricsList**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetFPSHistory(adlx_int, adlx_int, adlx::IADLXFPSList**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetCurrentAllMetrics(adlx::IADLXAllMetrics**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetCurrentGPUMetrics(adlx::IADLXGPU* pGPU, adlx::IADLXGPUMetrics** ppMetrics) override {
		auto* g = static_cast<MockAdlxGpu*>(pGPU);
		auto* m = new MockAdlxGpuMetrics();
		m->usage = g->usage;
		m->temp = g->temp;
		m->hotspot = g->hotspot;
		m->tbp = g->tbp;
		m->gpuPower = g->gpuPower;
		*ppMetrics = m;
		return ADLX_OK;
	}
	ADLX_RESULT ADLX_STD_CALL GetCurrentSystemMetrics(adlx::IADLXSystemMetrics**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetCurrentFPS(adlx::IADLXFPS**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetSupportedGPUMetrics(adlx::IADLXGPU* pGPU, adlx::IADLXGPUMetricsSupport** ppSupport) override {
		auto* g = static_cast<MockAdlxGpu*>(pGPU);
		auto* s = new MockAdlxMetricsSupport();
		s->usage = g->supUsage;
		s->temp = g->supTemp;
		s->hotspot = g->supHotspot;
		s->tbp = g->supTbp;
		s->gpuPower = g->supGpuPower;
		*ppSupport = s;
		return ADLX_OK;
	}
	ADLX_RESULT ADLX_STD_CALL GetSupportedSystemMetrics(adlx::IADLXSystemMetricsSupport**) override { return ADLX_NOT_SUPPORTED; }

private:
	std::atomic<adlx_long> _ref{ 1 };
};

class MockAdlxSystem final : public adlx::IADLXSystem {
public:
	std::vector<MockAdlxGpu*> gpus;
	MockAdlxPerfServices* perf = nullptr;

	ADLX_RESULT ADLX_STD_CALL HybridGraphicsType(ADLX_HG_TYPE* t) override { *t = AMD; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GetGPUs(adlx::IADLXGPUList** ppGPUs) override {
		*ppGPUs = new MockAdlxGpuList(gpus);
		return ADLX_OK;
	}
	ADLX_RESULT ADLX_STD_CALL QueryInterface(const wchar_t*, void** pp) override { *pp = nullptr; return ADLX_UNKNOWN_INTERFACE; }
	ADLX_RESULT ADLX_STD_CALL GetDisplaysServices(adlx::IADLXDisplayServices**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetDesktopsServices(adlx::IADLXDesktopServices**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUsChangedHandling(adlx::IADLXGPUsChangedHandling**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL EnableLog(ADLX_LOG_DESTINATION, ADLX_LOG_SEVERITY, adlx::IADLXLog*, const wchar_t*) override { return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL Get3DSettingsServices(adlx::IADLX3DSettingsServices**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetGPUTuningServices(adlx::IADLXGPUTuningServices**) override { return ADLX_NOT_SUPPORTED; }
	ADLX_RESULT ADLX_STD_CALL GetPerformanceMonitoringServices(adlx::IADLXPerformanceMonitoringServices** pp) override {
		perf->Acquire();
		*pp = perf;
		return ADLX_OK;
	}
	ADLX_RESULT ADLX_STD_CALL TotalSystemRAM(adlx_uint* r) override { *r = 32768; return ADLX_OK; }
	ADLX_RESULT ADLX_STD_CALL GetI2C(adlx::IADLXGPU*, adlx::IADLXI2C**) override { return ADLX_NOT_SUPPORTED; }
};

void TestAdlxProvider() {
	MockAdlxGpu apu;
	apu.luid = { 0x1001, 0 };
	apu.uniqueId = EncodeAdlxUniqueId({ 196, 0, 0 });
	apu.name = "AMD Radeon 780M Graphics";
	apu.supTbp = false;
	apu.supGpuPower = false; // APU without discrete power sensor
	apu.supTemp = false;
	apu.supHotspot = true;
	apu.usage = 38.0;
	apu.hotspot = 59.0;

	MockAdlxGpu dgpu;
	dgpu.luid = { 0x2002, 0 };
	dgpu.uniqueId = EncodeAdlxUniqueId({ 3, 0, 0 });
	dgpu.name = "AMD Radeon RX 7900 XTX";
	dgpu.supTbp = true;
	dgpu.supGpuPower = true;
	dgpu.usage = 92.5;
	dgpu.temp = 66.0;
	dgpu.tbp = 318.0;
	dgpu.gpuPower = 265.0;

	MockAdlxPerfServices perf;
	MockAdlxSystem sys;
	sys.gpus = { &apu, &dgpu };
	sys.perf = &perf;

	// Case A: dGPU LUID match -> TBP preferred over GPUPower + balanced tracking refcount
	{
		AdapterIdentity id{};
		id.vendorId = 0x1002;
		id.luid = { 0x2002, 0 };
		auto prov = CreateAdlxTelemetryProviderForTest(&sys, nullptr, &perf);
		Check(prov->Initialize(id), "ADLX matches dGPU by IADLXGPU2::LUID");
		prov->SetActive(true);
		prov->SetActive(true); // idempotent
		Check(perf.startCalls == 1 && perf.stopCalls == 0, "ADLX StartPerformanceMetricsTracking ref-counted once");

		GpuTelemetrySample s{};
		prov->Sample(s);
		Check(s.usagePercent && Near(*s.usagePercent, 92.5f), "ADLX reads GPUUsage (92.5%)");
		Check(s.temperatureC && Near(*s.temperatureC, 66.0f), "ADLX prefers Edge GPUTemperature (66C)");
		Check(s.powerWatts && Near(*s.powerWatts, 318.0f), "ADLX prefers GPUTotalBoardPower (318W) over GPUPower");

		// TBP returns 0 -> falls back to GPUPower (265W)
		dgpu.tbp = 0.0;
		GpuTelemetrySample sFallback{};
		prov->Sample(sFallback);
		Check(sFallback.powerWatts && Near(*sFallback.powerWatts, 265.0f), "ADLX falls back TBP(0) -> GPUPower(265W)");
	}
	Check(perf.stopCalls == 1, "ADLX destructor calls StopPerformanceMetricsTracking cleanly");

	// Case B: APU LUID match -> both power metrics unsupported -> honest nullopt + Hotspot temp fallback
	{
		AdapterIdentity id{};
		id.vendorId = 0x1002;
		id.luid = { 0x1001, 0 };
		auto prov = CreateAdlxTelemetryProviderForTest(&sys, nullptr, &perf);
		Check(prov->Initialize(id), "ADLX matches APU by IADLXGPU2::LUID");
		GpuTelemetrySample s{};
		prov->Sample(s);
		Check(s.usagePercent && Near(*s.usagePercent, 38.0f), "ADLX reads APU usage");
		Check(s.temperatureC && Near(*s.temperatureC, 59.0f), "ADLX falls back to GPUHotspotTemperature");
		Check(!s.powerWatts.has_value(), "ADLX APU returns honest nullopt when power unsupported");
	}

	// Case C: Older ADLX (IADLXGPU2 unavailable) falls back to UniqueId PCI BDF match
	{
		apu.exposeGpu2 = false;
		dgpu.exposeGpu2 = false;
		dgpu.tbp = 280.0;
		AdapterIdentity id{};
		id.vendorId = 0x1002;
		id.luid = { 0x2002, 0 };
		id.pciBdf = PciBdf{ 3, 0, 0 };
		auto prov = CreateAdlxTelemetryProviderForTest(&sys, nullptr, &perf);
		Check(prov->Initialize(id), "ADLX falls back to UniqueId PCI BDF when IADLXGPU2 unavailable");
		GpuTelemetrySample s{};
		prov->Sample(s);
		Check(s.powerWatts && Near(*s.powerWatts, 280.0f), "ADLX UniqueId match selects dGPU (280W)");
	}

	// Case D: Failed StartPerformanceMetricsTracking never triggers a mismatched Stop
	{
		perf.startCalls = 0;
		perf.stopCalls = 0;
		perf.startResult = ADLX_FAIL;
		AdapterIdentity id{};
		id.vendorId = 0x1002;
		id.luid = { 0x2002, 0 };
		id.pciBdf = PciBdf{ 3, 0, 0 };
		auto prov = CreateAdlxTelemetryProviderForTest(&sys, nullptr, &perf);
		Check(prov->Initialize(id), "ADLX initializes before tracking failure test");
		prov->SetActive(true);
		prov->SetActive(false);
		Check(perf.startCalls == 1 && perf.stopCalls == 0,
			"ADLX failed StartPerformanceMetricsTracking does NOT trigger mismatched Stop");
		perf.startResult = ADLX_OK;
	}
}

// =============================================================================
// 4. IGCL Mock Tests (LUID match, Battlemage zero-total fallback, v1->v0 size
//    negotiation, Path B uJ/us power + mW->W limit + GT/RENDER engine + temp)
// =============================================================================
struct FakeIgclDevice {
	LUID luid{};
	uint32_t vendorId = 0x8086;
	IgclAbi::AdapterBdf bdf{};
	bool telemetrySupported = true;
	bool rejectTelemetryV1 = false;
	IgclAbi::Result rejectTelemetryV1Code = IgclAbi::RESULT_ERROR_UNSUPPORTED_VERSION;
	IgclAbi::PowerTelemetry telemetry{};

	// Path B domains
	struct PowerDom {
		int32_t defaultLimitMw;
		int32_t sustainedLimitMw;
		uint64_t energyUj;
		uint64_t timeUs;
	};
	struct EngineDom {
		uint32_t type;
		uint64_t activeUs;
		uint64_t timeUs;
	};
	struct TempDom {
		uint32_t type;
		double tempC;
	};
	std::vector<PowerDom> powerDomains;
	std::vector<EngineDom> engines;
	std::vector<TempDom> temps;
};

static std::vector<FakeIgclDevice> g_fakeIgclDevices;

IgclAbi::TelemetryItem MakeDoubleItem(double v, uint32_t units, bool supported = true) {
	IgclAbi::TelemetryItem item{};
	item.bSupported = supported;
	item.units = units;
	item.type = IgclAbi::DATA_TYPE_DOUBLE;
	item.value.datadouble = v;
	return item;
}

IgclAbi::Result __cdecl MockIgclEnumDevices(IgclAbi::ApiHandle, uint32_t* count, IgclAbi::DeviceAdapterHandle* out) {
	if (!out) {
		*count = static_cast<uint32_t>(g_fakeIgclDevices.size());
		return IgclAbi::RESULT_SUCCESS;
	}
	const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(g_fakeIgclDevices.size()));
	for (uint32_t i = 0; i < n; ++i) {
		out[i] = reinterpret_cast<IgclAbi::DeviceAdapterHandle>(&g_fakeIgclDevices[i]);
	}
	*count = n;
	return IgclAbi::RESULT_SUCCESS;
}

IgclAbi::Result __cdecl MockIgclGetProps(IgclAbi::DeviceAdapterHandle h, IgclAbi::DeviceAdapterProperties* p) {
	auto* d = reinterpret_cast<FakeIgclDevice*>(h);
	if (p->pDeviceId && p->deviceIdSize >= sizeof(LUID)) {
		std::memcpy(p->pDeviceId, &d->luid, sizeof(LUID));
	}
	p->deviceType = IgclAbi::DEVICE_TYPE_GRAPHICS;
	p->pciVendorId = d->vendorId;
	p->adapterBdf = d->bdf;
	return IgclAbi::RESULT_SUCCESS;
}

IgclAbi::Result __cdecl MockIgclTelemetryGet(IgclAbi::DeviceAdapterHandle h, IgclAbi::PowerTelemetry* t) {
	auto* d = reinterpret_cast<FakeIgclDevice*>(h);
	if (!d->telemetrySupported) {
		return IgclAbi::RESULT_ERROR_UNSUPPORTED_FEATURE;
	}
	if (d->rejectTelemetryV1 && t->version > 0) {
		return d->rejectTelemetryV1Code;
	}
	const uint32_t sz = t->size;
	const uint8_t ver = t->version;
	std::memcpy(t, &d->telemetry, sz);
	t->size = sz;
	t->version = ver;
	return IgclAbi::RESULT_SUCCESS;
}

IgclAbi::Result __cdecl MockIgclEnumPower(IgclAbi::DeviceAdapterHandle h, uint32_t* count, IgclAbi::PowerHandle* out) {
	auto* d = reinterpret_cast<FakeIgclDevice*>(h);
	if (!out) { *count = static_cast<uint32_t>(d->powerDomains.size()); return IgclAbi::RESULT_SUCCESS; }
	const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(d->powerDomains.size()));
	for (uint32_t i = 0; i < n; ++i) out[i] = reinterpret_cast<IgclAbi::PowerHandle>(&d->powerDomains[i]);
	*count = n;
	return IgclAbi::RESULT_SUCCESS;
}
IgclAbi::Result __cdecl MockIgclPowerProps(IgclAbi::PowerHandle h, IgclAbi::PowerProperties* p) {
	auto* dom = reinterpret_cast<FakeIgclDevice::PowerDom*>(h);
	p->canControl = true;
	p->defaultLimit = dom->defaultLimitMw;
	return IgclAbi::RESULT_SUCCESS;
}
IgclAbi::Result __cdecl MockIgclPowerEnergy(IgclAbi::PowerHandle h, IgclAbi::PowerEnergyCounter* c) {
	auto* dom = reinterpret_cast<FakeIgclDevice::PowerDom*>(h);
	c->energy = dom->energyUj;
	c->timestamp = dom->timeUs;
	return IgclAbi::RESULT_SUCCESS;
}
IgclAbi::Result __cdecl MockIgclPowerLimits(IgclAbi::PowerHandle h, IgclAbi::PowerLimits* l) {
	auto* dom = reinterpret_cast<FakeIgclDevice::PowerDom*>(h);
	l->sustainedPowerLimit.enabled = dom->sustainedLimitMw > 0;
	l->sustainedPowerLimit.power = dom->sustainedLimitMw;
	return IgclAbi::RESULT_SUCCESS;
}

IgclAbi::Result __cdecl MockIgclEnumEngines(IgclAbi::DeviceAdapterHandle h, uint32_t* count, IgclAbi::EngineHandle* out) {
	auto* d = reinterpret_cast<FakeIgclDevice*>(h);
	if (!out) { *count = static_cast<uint32_t>(d->engines.size()); return IgclAbi::RESULT_SUCCESS; }
	const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(d->engines.size()));
	for (uint32_t i = 0; i < n; ++i) out[i] = reinterpret_cast<IgclAbi::EngineHandle>(&d->engines[i]);
	*count = n;
	return IgclAbi::RESULT_SUCCESS;
}
IgclAbi::Result __cdecl MockIgclEngineProps(IgclAbi::EngineHandle h, IgclAbi::EngineProperties* p) {
	p->type = reinterpret_cast<FakeIgclDevice::EngineDom*>(h)->type;
	return IgclAbi::RESULT_SUCCESS;
}
IgclAbi::Result __cdecl MockIgclEngineActivity(IgclAbi::EngineHandle h, IgclAbi::EngineStats* s) {
	auto* e = reinterpret_cast<FakeIgclDevice::EngineDom*>(h);
	s->activeTime = e->activeUs;
	s->timestamp = e->timeUs;
	return IgclAbi::RESULT_SUCCESS;
}

IgclAbi::Result __cdecl MockIgclEnumTemps(IgclAbi::DeviceAdapterHandle h, uint32_t* count, IgclAbi::TempHandle* out) {
	auto* d = reinterpret_cast<FakeIgclDevice*>(h);
	if (!out) { *count = static_cast<uint32_t>(d->temps.size()); return IgclAbi::RESULT_SUCCESS; }
	const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(d->temps.size()));
	for (uint32_t i = 0; i < n; ++i) out[i] = reinterpret_cast<IgclAbi::TempHandle>(&d->temps[i]);
	*count = n;
	return IgclAbi::RESULT_SUCCESS;
}
IgclAbi::Result __cdecl MockIgclTempProps(IgclAbi::TempHandle h, IgclAbi::TempProperties* p) {
	p->type = reinterpret_cast<FakeIgclDevice::TempDom*>(h)->type;
	return IgclAbi::RESULT_SUCCESS;
}
IgclAbi::Result __cdecl MockIgclTempState(IgclAbi::TempHandle h, double* out) {
	*out = reinterpret_cast<FakeIgclDevice::TempDom*>(h)->tempC;
	return IgclAbi::RESULT_SUCCESS;
}

void TestIgclProvider() {
	g_fakeIgclDevices.clear();
	g_fakeIgclDevices.resize(2);

	// Device 0: Intel iGPU (LUID 0xA001) — Path B only (telemetry unsupported)
	auto& igpu = g_fakeIgclDevices[0];
	igpu.luid = { 0xA001, 0 };
	igpu.bdf = { 0, 2, 0 };
	igpu.telemetrySupported = false;
	igpu.powerDomains = {
		{ 15000, 15000, 100'000'000ULL, 1'000'000ULL }, // sub-domain 15W
		{ 45000, 45000, 500'000'000ULL, 1'000'000ULL }  // package domain 45W (preferred)
	};
	igpu.engines = {
		{ IgclAbi::ENGINE_GROUP_MEDIA, 10'000ULL, 1'000'000ULL },
		{ IgclAbi::ENGINE_GROUP_RENDER, 20'000ULL, 1'000'000ULL },
		{ IgclAbi::ENGINE_GROUP_GT, 50'000ULL, 1'000'000ULL } // preferred
	};
	igpu.temps = {
		{ IgclAbi::TEMP_SENSOR_MEMORY, 42.0 },
		{ IgclAbi::TEMP_SENSOR_GPU, 58.0 },
		{ IgclAbi::TEMP_SENSOR_GLOBAL, 61.5 } // preferred
	};

	// Device 1: Intel Arc B580 Battlemage (LUID 0xB580) — Path A with v0 negotiation + zero-total quirk!
	auto& b580 = g_fakeIgclDevices[1];
	b580.luid = { 0xB580, 0 };
	b580.bdf = { 3, 0, 0 };
	b580.telemetrySupported = true;
	b580.rejectTelemetryV1 = true;
	b580.telemetry.timeStamp = MakeDoubleItem(1000.0, IgclAbi::UNITS_TIME_SECONDS);
	b580.telemetry.totalCardEnergyCounter = MakeDoubleItem(0.0, IgclAbi::UNITS_ENERGY_JOULES, true); // stuck at 0!
	b580.telemetry.gpuEnergyCounter = MakeDoubleItem(500.0, IgclAbi::UNITS_ENERGY_JOULES, true);
	b580.telemetry.globalActivityCounter = MakeDoubleItem(0.0, IgclAbi::UNITS_TIME_SECONDS, false);
	b580.telemetry.renderComputeActivityCounter = MakeDoubleItem(10.0, IgclAbi::UNITS_TIME_SECONDS, true);
	b580.telemetry.gpuCurrentTemperature = MakeDoubleItem(63.0, IgclAbi::UNITS_TEMPERATURE_CELSIUS, true);
	b580.powerDomains = { { 190000, 190000, 0, 0 } }; // 190W sustained limit

	IgclOps ops{};
	ops.apiHandle = reinterpret_cast<IgclAbi::ApiHandle>(0x1);
	ops.enumerateDevices = MockIgclEnumDevices;
	ops.getDeviceProperties = MockIgclGetProps;
	ops.powerTelemetryGet = MockIgclTelemetryGet;
	ops.enumPowerDomains = MockIgclEnumPower;
	ops.powerGetProperties = MockIgclPowerProps;
	ops.powerGetEnergyCounter = MockIgclPowerEnergy;
	ops.powerGetLimits = MockIgclPowerLimits;
	ops.enumEngineGroups = MockIgclEnumEngines;
	ops.engineGetProperties = MockIgclEngineProps;
	ops.engineGetActivity = MockIgclEngineActivity;
	ops.enumTemperatureSensors = MockIgclEnumTemps;
	ops.temperatureGetProperties = MockIgclTempProps;
	ops.temperatureGetState = MockIgclTempState;

	// Test Battlemage Path A (v1->v0 fallback + totalCardEnergy=0 -> gpuEnergyCounter fallback + sustained limit)
	{
		AdapterIdentity id{};
		id.vendorId = 0x8086;
		id.luid = { 0xB580, 0 };
		IgclTelemetryProvider prov(ops);
		Check(prov.Initialize(id), "IGCL matches Battlemage by exact LUID and negotiates v0 telemetry");
		Check(prov.NeedsBaselinePriming(), "IGCL delta path requires baseline priming");

		GpuTelemetrySample s1{};
		prov.Sample(s1);
		Check(s1.temperatureC && Near(*s1.temperatureC, 63.0f), "IGCL Path A reads temperature immediately");
		Check(!s1.powerWatts.has_value(), "IGCL Path A first sample primes energy baseline");

		// Advance 0.25s: totalCard stays 0.0 (Battlemage bug), gpuEnergy +37.5 J -> 150.0W, renderActivity +0.20s -> 80%
		b580.telemetry.timeStamp = MakeDoubleItem(1000.25, IgclAbi::UNITS_TIME_SECONDS);
		b580.telemetry.totalCardEnergyCounter = MakeDoubleItem(0.0, IgclAbi::UNITS_ENERGY_JOULES, true);
		b580.telemetry.gpuEnergyCounter = MakeDoubleItem(537.5, IgclAbi::UNITS_ENERGY_JOULES, true);
		b580.telemetry.renderComputeActivityCounter = MakeDoubleItem(10.20, IgclAbi::UNITS_TIME_SECONDS, true);

		GpuTelemetrySample s2{};
		prov.Sample(s2);
		Check(s2.powerWatts && Near(*s2.powerWatts, 150.0f),
			"IGCL Battlemage zero totalCardEnergyCounter falls back to gpuEnergyCounter (150W)");
		Check(s2.powerLimitWatts && Near(*s2.powerLimitWatts, 190.0f),
			"IGCL reads sustained power limit (190W) from power domain");
		Check(s2.usagePercent && Near(*s2.usagePercent, 80.0f),
			"IGCL falls back globalActivity -> renderComputeActivity (80%)");
	}

	// Verify RESULT_ERROR_INVALID_SIZE also negotiates v1 -> v0 cleanly
	{
		b580.rejectTelemetryV1Code = IgclAbi::RESULT_ERROR_INVALID_SIZE;
		AdapterIdentity id{};
		id.vendorId = 0x8086;
		id.luid = { 0xB580, 0 };
		IgclTelemetryProvider prov(ops);
		Check(prov.Initialize(id), "IGCL negotiates v1->v0 fallback on RESULT_ERROR_INVALID_SIZE");
		b580.rejectTelemetryV1Code = IgclAbi::RESULT_ERROR_UNSUPPORTED_VERSION;
	}

	// Test iGPU Path B (domain enumeration uJ/us = W, GT engine activity, GLOBAL temp)
	{
		AdapterIdentity id{};
		id.vendorId = 0x8086;
		id.luid = { 0xA001, 0 };
		IgclTelemetryProvider prov(ops);
		Check(prov.Initialize(id), "IGCL matches iGPU by exact LUID via Path B");

		GpuTelemetrySample s1{};
		prov.Sample(s1);
		Check(s1.temperatureC && Near(*s1.temperatureC, 61.5f), "IGCL Path B prefers GLOBAL temp sensor (61.5C)");

		// Advance 250,000 us (250ms): package energy +7,500,000 uJ => 30.0W; GT active +180,000 us => 72.0%
		igpu.powerDomains[1].energyUj += 7'500'000ULL;
		igpu.powerDomains[1].timeUs += 250'000ULL;
		igpu.engines[2].activeUs += 180'000ULL;
		igpu.engines[2].timeUs += 250'000ULL;

		GpuTelemetrySample s2{};
		prov.Sample(s2);
		Check(s2.powerWatts && Near(*s2.powerWatts, 30.0f), "IGCL Path B computes uJ/us = 30.0W on package domain");
		Check(s2.powerLimitWatts && Near(*s2.powerLimitWatts, 45.0f), "IGCL Path B reports 45W limit");
		Check(s2.usagePercent && Near(*s2.usagePercent, 72.0f), "IGCL Path B computes GT engine delta = 72%");
	}
}

// =============================================================================
// 5. Layered Per-Field Aggregation & Wake Anti-Flicker Tests
// =============================================================================
class StubProvider final : public IGpuTelemetryProvider {
public:
	TelemetrySource src;
	ProviderCapabilities caps;
	bool priming = false;
	GpuTelemetrySample nextSample{};

	StubProvider(TelemetrySource s, ProviderCapabilities c) : src(s), caps(c) {}
	TelemetrySource Source() const noexcept override { return src; }
	bool Initialize(const AdapterIdentity&) noexcept override { return true; }
	ProviderCapabilities Capabilities() const noexcept override { return caps; }
	void SetActive(bool active) noexcept override { if (!active) priming = true; }
	bool NeedsBaselinePriming() const noexcept override { return priming; }
	void Sample(GpuTelemetrySample& io) noexcept override {
		if (!io.usagePercent && nextSample.usagePercent) { io.usagePercent = nextSample.usagePercent; io.usageSource = src; }
		if (!io.temperatureC && nextSample.temperatureC) { io.temperatureC = nextSample.temperatureC; io.temperatureSource = src; }
		if (!io.powerWatts && nextSample.powerWatts) { io.powerWatts = nextSample.powerWatts; io.powerSource = src; }
		if (!io.powerLimitWatts && nextSample.powerLimitWatts) { io.powerLimitWatts = nextSample.powerLimitWatts; }
		priming = false;
	}
};

void TestAggregationAndWakeAntiFlicker() {
	auto primaryRaw = std::make_unique<StubProvider>(
		TelemetrySource::Adlx, ProviderCapabilities{ false, true, true, true });
	auto fallbackRaw = std::make_unique<StubProvider>(
		TelemetrySource::D3dkmt, ProviderCapabilities{ true, true, false, false });
	auto* primary = primaryRaw.get();
	auto* fallback = fallbackRaw.get();

	TelemetryAggregator agg(std::move(primaryRaw), std::move(fallbackRaw));
	AdapterIdentity id{};
	Check(agg.Initialize(id), "Aggregator initializes primary + fallback");

	// Per-field merge: Primary fills temp (67C) + power (180W / 240W), Fallback fills missing usage (62%) without clobbering temp!
	primary->nextSample = {};
	primary->nextSample.temperatureC = 67.0f;
	primary->nextSample.powerWatts = 180.0f;
	primary->nextSample.powerLimitWatts = 240.0f;
	fallback->nextSample = {};
	fallback->nextSample.usagePercent = 62.0f;
	fallback->nextSample.temperatureC = 99.0f; // Must NOT overwrite Primary's 67C!

	TelemetryWakeController wake;
	const GpuTelemetrySample s1 = agg.Sample();
	Check(s1.usagePercent && Near(*s1.usagePercent, 62.0f) && s1.usageSource == TelemetrySource::D3dkmt,
		"Fallback fills missing usagePercent");
	Check(s1.temperatureC && Near(*s1.temperatureC, 67.0f) && s1.temperatureSource == TelemetrySource::Adlx,
		"Fallback does NOT clobber Primary temperatureC");
	Check(s1.powerPercent && Near(*s1.powerPercent, 75.0f),
		"Aggregator derives powerPercent = 180/240*100 = 75%");

	const auto snap1 = wake.MergeSample(s1, false);
	Check(snap1.valid && snap1.usagePercent && Near(*snap1.usagePercent, 62.0f), "Initial snapshot published");

	// Deactivate then wake up: fallback needs baseline priming (usage = nullopt on priming sample)
	agg.SetActive(false);
	wake.OnDeactivated();
	Check(agg.NeedsBaselinePriming(), "Aggregator detects fallback needs baseline priming after wake");

	agg.SetActive(true);
	primary->nextSample.temperatureC = 69.0f;
	fallback->nextSample.usagePercent.reset(); // priming sample has no delta usage yet
	const bool wasPriming = wake.ConsumePrimingBudget(agg.NeedsBaselinePriming());
	Check(wasPriming, "wasPriming is true on first wake poll");
	const auto snapWake = wake.MergeSample(agg.Sample(), wasPriming);
	Check(snapWake.valid, "Wake snapshot stays valid");
	Check(snapWake.usagePercent && Near(*snapWake.usagePercent, 62.0f),
		"Wake anti-flicker preserves prior valid usagePercent during 120ms baseline priming (zero '--' flicker)");
	Check(snapWake.temperatureC && Near(*snapWake.temperatureC, 69.0f),
		"Wake priming still updates fresh instantaneous temperature immediately");
	Check(wake.ComputeNextDelay(wasPriming, std::chrono::milliseconds(500)) == std::chrono::milliseconds(120),
		"Wake priming uses short 120ms warm-up window instead of 500ms");

	// Even if a broken provider keeps reporting NeedsBaselinePriming()==true,
	// priming budget is one-shot per activation so wait relaxes back to pollInterval.
	Check(!wake.ConsumePrimingBudget(true),
		"One-shot priming budget prevents spinning at 120ms when provider keeps failing");
	Check(wake.ComputeNextDelay(false, std::chrono::milliseconds(500)) == std::chrono::milliseconds(500),
		"Relaxed delay returns to 500ms after one priming attempt");

	// Post-priming steady-state poll replaces with fresh delta value
	fallback->nextSample.usagePercent = 74.0f;
	const bool wasPriming2 = wake.ConsumePrimingBudget(agg.NeedsBaselinePriming());
	Check(!wasPriming2, "Second poll is steady-state");
	const auto snap2 = wake.MergeSample(agg.Sample(), wasPriming2);
	Check(snap2.usagePercent && Near(*snap2.usagePercent, 74.0f), "Steady-state poll publishes fresh 74%");
	Check(wake.ComputeNextDelay(wasPriming2, std::chrono::milliseconds(500)) == std::chrono::milliseconds(500),
		"Steady-state restores 500ms poll interval");
}

// =============================================================================
// 6. Live Host RTX 5070 Ti Verification (D3DKMT NODE vs NVML cross-check)
// =============================================================================
void TestLiveHostGpu() {
	IDXGIFactory6* factory = nullptr;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory))) || !factory) {
		std::printf("SKIP live host check: DXGI factory unavailable.\n");
		return;
	}

	AdapterIdentity id{};
	bool found = false;
	for (UINT i = 0;; ++i) {
		IDXGIAdapter1* adapter = nullptr;
		if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) break;
		DXGI_ADAPTER_DESC1 desc{};
		const HRESULT hr = adapter->GetDesc1(&desc);
		adapter->Release();
		if (SUCCEEDED(hr) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
			id.luid = desc.AdapterLuid;
			id.vendorId = desc.VendorId;
			id.deviceId = desc.DeviceId;
			id.description = desc.Description;
			found = true;
			break;
		}
	}
	factory->Release();
	if (!found) {
		std::printf("SKIP live host check: no hardware adapter.\n");
		return;
	}

	id.pciBdf = QueryAdapterPciBdf(id.luid, CreateSystemD3dkmtOps());
	std::printf("LIVE HOST GPU: %ls | Vendor=0x%04X Device=0x%04X LUID=%08X:%08X BDF=%s\n",
		id.description.c_str(),
		id.vendorId,
		id.deviceId,
		static_cast<uint32_t>(id.luid.HighPart),
		id.luid.LowPart,
		id.pciBdf ? (std::to_string(id.pciBdf->bus) + ":" + std::to_string(id.pciBdf->device) + "." + std::to_string(id.pciBdf->function)).c_str() : "N/A");

	Check(id.pciBdf.has_value(), "Live host resolves PCI BDF via KMTQAITYPE_ADAPTERADDRESS");

	D3dkmtTelemetryProvider d3dkmt;
	Check(d3dkmt.Initialize(id), "Live D3dkmtTelemetryProvider initializes on host GPU");
	Check(d3dkmt.EligibleNodeCount() > 0, "Live D3DKMT finds eligible GPU engine nodes");

	GpuTelemetrySample d3dPrime{};
	d3dkmt.Sample(d3dPrime);
	Check(!d3dPrime.powerWatts.has_value() && !d3dPrime.powerPercent.has_value(),
		"Live D3DKMT priming sample NEVER reports ADAPTERPERFDATA::Power as Watts");

	std::this_thread::sleep_for(std::chrono::milliseconds(200));

	GpuTelemetrySample d3dSample{};
	d3dkmt.Sample(d3dSample);
	Check(d3dSample.usagePercent.has_value() && *d3dSample.usagePercent >= 0.0f && *d3dSample.usagePercent <= 100.0f,
		"Live D3DKMT NODE (5) reports valid usagePercent in [0, 100]");
	Check(!d3dSample.powerWatts.has_value() && !d3dSample.powerPercent.has_value(),
		"Live D3DKMT NEVER writes ADAPTERPERFDATA::Power into powerWatts or powerPercent");

	std::printf("LIVE D3DKMT: usage=%.1f%% temp=%s eligibleNodes=%zu powerWatts=%s\n",
		*d3dSample.usagePercent,
		d3dSample.temperatureC ? (std::to_string(*d3dSample.temperatureC) + "C").c_str() : "N/A",
		d3dkmt.EligibleNodeCount(),
		d3dSample.powerWatts ? "UNEXPECTED" : "nullopt (correct)");

	if (id.vendorId == 0x10DE) {
		NvmlTelemetryProvider nvml;
		Check(nvml.Initialize(id), "Live NvmlTelemetryProvider initializes via PCI BDF match");
		GpuTelemetrySample nvmlSample{};
		nvml.Sample(nvmlSample);
		Check(nvmlSample.usagePercent.has_value(), "Live NVML reports usagePercent");
		Check(nvmlSample.temperatureC.has_value(), "Live NVML reports temperatureC");
		Check(nvmlSample.powerWatts.has_value() && *nvmlSample.powerWatts > 1.0f, "Live NVML reports real powerWatts");
		Check(nvmlSample.powerLimitWatts.has_value() && *nvmlSample.powerLimitWatts > 10.0f, "Live NVML reports powerLimitWatts");
		if (d3dSample.temperatureC && nvmlSample.temperatureC) {
			Check(std::fabs(*d3dSample.temperatureC - *nvmlSample.temperatureC) <= 15.0f,
				"Live D3DKMT temperature aligns with NVML temperature");
		}
		std::printf("LIVE NVML:   usage=%.1f%% temp=%.1fC power=%.1fW / %.0fW\n",
			*nvmlSample.usagePercent,
			*nvmlSample.temperatureC,
			*nvmlSample.powerWatts,
			*nvmlSample.powerLimitWatts);
	}
}

} // namespace

int main() {
	TestD3dkmtProvider();
	TestNvmlProvider();
	TestAdlxProvider();
	TestIgclProvider();
	TestAggregationAndWakeAntiFlicker();
	TestLiveHostGpu();
	std::printf("PASS: %d GPU telemetry ABI, mock provider, wake anti-flicker, and live host checks passed.\n", g_checks);
	return 0;
}
