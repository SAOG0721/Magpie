#include "pch.h"
#include "GpuTelemetryMonitor.h"
#include "StrHelper.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

namespace Magpie {

namespace {

// Minimal NVML C-ABI declarations for dynamic nvml.dll loading (no SDK link required).
using nvmlReturn_t = int;
constexpr nvmlReturn_t NVML_SUCCESS = 0;
constexpr unsigned int NVML_TEMPERATURE_GPU = 0;

struct nvmlDevice_st;
using nvmlDevice_t = nvmlDevice_st*;

struct nvmlUtilization_t {
	unsigned int gpu;
	unsigned int memory;
};

using PFN_nvmlInit_v2 = nvmlReturn_t(*)();
using PFN_nvmlShutdown = nvmlReturn_t(*)();
using PFN_nvmlDeviceGetCount_v2 = nvmlReturn_t(*)(unsigned int*);
using PFN_nvmlDeviceGetHandleByIndex_v2 = nvmlReturn_t(*)(unsigned int, nvmlDevice_t*);
using PFN_nvmlDeviceGetName = nvmlReturn_t(*)(nvmlDevice_t, char*, unsigned int);
using PFN_nvmlDeviceGetUtilizationRates = nvmlReturn_t(*)(nvmlDevice_t, nvmlUtilization_t*);
using PFN_nvmlDeviceGetTemperature = nvmlReturn_t(*)(nvmlDevice_t, unsigned int, unsigned int*);
using PFN_nvmlDeviceGetPowerUsage = nvmlReturn_t(*)(nvmlDevice_t, unsigned int*);
using PFN_nvmlDeviceGetEnforcedPowerLimit = nvmlReturn_t(*)(nvmlDevice_t, unsigned int*);
using PFN_nvmlDeviceGetPowerManagementLimit = nvmlReturn_t(*)(nvmlDevice_t, unsigned int*);

// Minimal WDDM D3DKMT ABI declarations (loaded dynamically from gdi32.dll)
// to avoid <d3dkmthk.h> / <winternl.h> header conflicts in Magpie.Core.
using D3DKMT_HANDLE = UINT;
using NTSTATUS_LOCAL = LONG;

struct D3DKMT_OPENADAPTERFROMLUID_LOCAL {
	LUID AdapterLuid;
	D3DKMT_HANDLE hAdapter;
};

struct D3DKMT_CLOSEADAPTER_LOCAL {
	D3DKMT_HANDLE hAdapter;
};

constexpr UINT KMTQAITYPE_ADAPTERPERFDATA_LOCAL = 62;
constexpr UINT KMTQAITYPE_ADAPTERPERFDATACAPS_LOCAL = 63;

struct D3DKMT_QUERYADAPTERINFO_LOCAL {
	D3DKMT_HANDLE hAdapter;
	UINT Type;
	VOID* pPrivateDriverData;
	UINT PrivateDriverDataSize;
};

struct D3DKMT_ADAPTER_PERFDATA_LOCAL {
	UINT32 PhysicalAdapterIndex;
	UINT64 MemoryFrequency;
	UINT64 MaxMemoryFrequency;
	UINT64 MaxMemoryFrequencyOC;
	UINT64 MemoryBandwidth;
	UINT64 PCIEBandwidth;
	UINT32 FanRPM;
	UINT32 Power;       // tenths of a Watt (or driver-defined 0.1W units)
	UINT32 Temperature; // tenths of a degree Celsius
	UCHAR PowerStateOverride;
	UCHAR Reserved[3];
};

struct D3DKMT_ADAPTER_PERFDATACAPS_LOCAL {
	UINT32 PhysicalAdapterIndex;
	UINT64 MaxMemoryBandwidth;
	UINT64 MaxPCIEBandwidth;
	UINT32 MaxFanRPM;
	UINT32 TemperatureMax;
	UINT32 TemperatureWarning;
};

enum D3DKMT_QUERYSTATISTICS_TYPE_LOCAL : UINT {
	D3DKMT_QUERYSTATISTICS_ADAPTER_LOCAL = 0,
	D3DKMT_QUERYSTATISTICS_NODE_LOCAL = 3
};

struct D3DKMT_QUERYSTATISTICS_ADAPTER_INFO_LOCAL {
	UINT NbSegments;
	UINT NodeCount;
	UINT VidPnSourceCount;
	UINT VSyncEnabled;
	UINT TdrDetectedCount;
	LONGLONG ZeroLengthDmaBuffers;
	ULONGLONG RestartedPeriod;
	// Rest of adapter info buffer
	BYTE Padding[512];
};

struct D3DKMT_QUERYSTATISTICS_NODE_INFO_LOCAL {
	LARGE_INTEGER RunningTime; // 100ns units
	UINT QueuePacket;
	UINT PacketSubmited;
	UINT PacketCompleted;
	UINT CommandBufferSize;
	UINT AllocationListSize;
	UINT PatchLocationListSize;
	BYTE Padding[512];
};

struct D3DKMT_QUERYSTATISTICS_LOCAL {
	D3DKMT_QUERYSTATISTICS_TYPE_LOCAL Type;
	LUID AdapterLuid;
	HANDLE hProcess;
	union {
		D3DKMT_QUERYSTATISTICS_ADAPTER_INFO_LOCAL AdapterInformation;
		D3DKMT_QUERYSTATISTICS_NODE_INFO_LOCAL NodeInformation;
		BYTE RawResult[1024];
	} QueryResult;
	union {
		struct {
			UINT NodeId;
		} QueryNode;
		BYTE RawInput[64];
	};
};

using PFN_D3DKMTOpenAdapterFromLuid = NTSTATUS_LOCAL(APIENTRY*)(D3DKMT_OPENADAPTERFROMLUID_LOCAL*);
using PFN_D3DKMTCloseAdapter = NTSTATUS_LOCAL(APIENTRY*)(const D3DKMT_CLOSEADAPTER_LOCAL*);
using PFN_D3DKMTQueryAdapterInfo = NTSTATUS_LOCAL(APIENTRY*)(const D3DKMT_QUERYADAPTERINFO_LOCAL*);
using PFN_D3DKMTQueryStatistics = NTSTATUS_LOCAL(APIENTRY*)(D3DKMT_QUERYSTATISTICS_LOCAL*);

std::string NormalizeGpuName(std::string_view input) {
	std::string out;
	out.reserve(input.size());
	for (unsigned char ch : input) {
		if (std::isalnum(ch)) {
			out.push_back(static_cast<char>(std::tolower(ch)));
		}
	}
	return out;
}

} // namespace

struct GpuTelemetryMonitor::Impl {
	// NVML state
	HMODULE nvmlModule = nullptr;
	bool nvmlInitialized = false;
	nvmlDevice_t nvmlDevice = nullptr;
	PFN_nvmlShutdown nvmlShutdown = nullptr;
	PFN_nvmlDeviceGetUtilizationRates nvmlGetUtil = nullptr;
	PFN_nvmlDeviceGetTemperature nvmlGetTemp = nullptr;
	PFN_nvmlDeviceGetPowerUsage nvmlGetPower = nullptr;
	PFN_nvmlDeviceGetEnforcedPowerLimit nvmlGetEnforcedLimit = nullptr;
	PFN_nvmlDeviceGetPowerManagementLimit nvmlGetMgmtLimit = nullptr;

	// D3DKMT state
	HMODULE gdiModule = nullptr;
	PFN_D3DKMTOpenAdapterFromLuid d3dkmtOpen = nullptr;
	PFN_D3DKMTCloseAdapter d3dkmtClose = nullptr;
	PFN_D3DKMTQueryAdapterInfo d3dkmtQueryInfo = nullptr;
	PFN_D3DKMTQueryStatistics d3dkmtQueryStats = nullptr;
	D3DKMT_HANDLE d3dkmtAdapter = 0;
	UINT nodeCount = 0;
	std::vector<LONGLONG> prevNodeRunningTime;
	std::chrono::steady_clock::time_point prevSampleTime{};
	bool hasPrevNodeSample = false;

	void InitNvml(UINT vendorId, const std::wstring& adapterDesc) noexcept {
		if (vendorId != 0x10DE) return;
		nvmlModule = LoadLibraryW(L"nvml.dll");
		if (!nvmlModule) return;

		auto initFn = reinterpret_cast<PFN_nvmlInit_v2>(GetProcAddress(nvmlModule, "nvmlInit_v2"));
		auto countFn = reinterpret_cast<PFN_nvmlDeviceGetCount_v2>(GetProcAddress(nvmlModule, "nvmlDeviceGetCount_v2"));
		auto handleFn = reinterpret_cast<PFN_nvmlDeviceGetHandleByIndex_v2>(GetProcAddress(nvmlModule, "nvmlDeviceGetHandleByIndex_v2"));
		auto nameFn = reinterpret_cast<PFN_nvmlDeviceGetName>(GetProcAddress(nvmlModule, "nvmlDeviceGetName"));
		nvmlShutdown = reinterpret_cast<PFN_nvmlShutdown>(GetProcAddress(nvmlModule, "nvmlShutdown"));
		nvmlGetUtil = reinterpret_cast<PFN_nvmlDeviceGetUtilizationRates>(GetProcAddress(nvmlModule, "nvmlDeviceGetUtilizationRates"));
		nvmlGetTemp = reinterpret_cast<PFN_nvmlDeviceGetTemperature>(GetProcAddress(nvmlModule, "nvmlDeviceGetTemperature"));
		nvmlGetPower = reinterpret_cast<PFN_nvmlDeviceGetPowerUsage>(GetProcAddress(nvmlModule, "nvmlDeviceGetPowerUsage"));
		nvmlGetEnforcedLimit = reinterpret_cast<PFN_nvmlDeviceGetEnforcedPowerLimit>(GetProcAddress(nvmlModule, "nvmlDeviceGetEnforcedPowerLimit"));
		nvmlGetMgmtLimit = reinterpret_cast<PFN_nvmlDeviceGetPowerManagementLimit>(GetProcAddress(nvmlModule, "nvmlDeviceGetPowerManagementLimit"));

		if (!initFn || !countFn || !handleFn || initFn() != NVML_SUCCESS) {
			CleanupNvml();
			return;
		}
		nvmlInitialized = true;

		unsigned int count = 0;
		if (countFn(&count) != NVML_SUCCESS || count == 0) {
			CleanupNvml();
			return;
		}

		const std::string targetNorm = NormalizeGpuName(StrHelper::UTF16ToUTF8(adapterDesc));
		nvmlDevice_t fallback = nullptr;
		for (unsigned int i = 0; i < count; ++i) {
			nvmlDevice_t dev = nullptr;
			if (handleFn(i, &dev) != NVML_SUCCESS || !dev) continue;
			if (!fallback) fallback = dev;
			if (nameFn) {
				char buf[128]{};
				if (nameFn(dev, buf, sizeof(buf)) == NVML_SUCCESS) {
					const std::string devNorm = NormalizeGpuName(buf);
					if (!devNorm.empty() && !targetNorm.empty() &&
						(devNorm == targetNorm || targetNorm.find(devNorm) != std::string::npos || devNorm.find(targetNorm) != std::string::npos)) {
						nvmlDevice = dev;
						break;
					}
				}
			}
		}
		if (!nvmlDevice) nvmlDevice = fallback;
		if (!nvmlDevice) CleanupNvml();
	}

	void InitD3dkmt(LUID luid) noexcept {
		gdiModule = GetModuleHandleW(L"gdi32.dll");
		if (!gdiModule) return;
		d3dkmtOpen = reinterpret_cast<PFN_D3DKMTOpenAdapterFromLuid>(GetProcAddress(gdiModule, "D3DKMTOpenAdapterFromLuid"));
		d3dkmtClose = reinterpret_cast<PFN_D3DKMTCloseAdapter>(GetProcAddress(gdiModule, "D3DKMTCloseAdapter"));
		d3dkmtQueryInfo = reinterpret_cast<PFN_D3DKMTQueryAdapterInfo>(GetProcAddress(gdiModule, "D3DKMTQueryAdapterInfo"));
		d3dkmtQueryStats = reinterpret_cast<PFN_D3DKMTQueryStatistics>(GetProcAddress(gdiModule, "D3DKMTQueryStatistics"));
		if (!d3dkmtOpen || !d3dkmtClose) return;

		D3DKMT_OPENADAPTERFROMLUID_LOCAL open{};
		open.AdapterLuid = luid;
		if (d3dkmtOpen(&open) == 0 && open.hAdapter != 0) {
			d3dkmtAdapter = open.hAdapter;
		}

		if (d3dkmtQueryStats) {
			D3DKMT_QUERYSTATISTICS_LOCAL stats{};
			stats.Type = D3DKMT_QUERYSTATISTICS_ADAPTER_LOCAL;
			stats.AdapterLuid = luid;
			if (d3dkmtQueryStats(&stats) == 0) {
				nodeCount = std::min<UINT>(stats.QueryResult.AdapterInformation.NodeCount, 64u);
				prevNodeRunningTime.assign(nodeCount, 0);
			}
		}
	}

	void CleanupNvml() noexcept {
		if (nvmlInitialized && nvmlShutdown) {
			nvmlShutdown();
		}
		nvmlInitialized = false;
		nvmlDevice = nullptr;
		if (nvmlModule) {
			FreeLibrary(nvmlModule);
			nvmlModule = nullptr;
		}
	}

	void CleanupD3dkmt() noexcept {
		if (d3dkmtAdapter != 0 && d3dkmtClose) {
			D3DKMT_CLOSEADAPTER_LOCAL close{ d3dkmtAdapter };
			d3dkmtClose(&close);
			d3dkmtAdapter = 0;
		}
		prevNodeRunningTime.clear();
		hasPrevNodeSample = false;
	}

	~Impl() noexcept {
		CleanupNvml();
		CleanupD3dkmt();
	}
};

GpuTelemetryMonitor::~GpuTelemetryMonitor() noexcept {
	{
		std::scoped_lock lock(_workerMutex);
		_stopping = true;
		_active = false;
	}
	_workerCv.notify_all();
	if (_workerThread.joinable()) {
		_workerThread.join();
	}
}

void GpuTelemetryMonitor::Initialize(IDXGIAdapter4* adapter) noexcept {
	if (!adapter) return;
	DXGI_ADAPTER_DESC1 desc{};
	if (FAILED(adapter->GetDesc1(&desc))) return;
	_adapterLuid = desc.AdapterLuid;
	_vendorId = desc.VendorId;
	_deviceId = desc.DeviceId;
	_adapterDescription = desc.Description;
	_initialized = true;
}

void GpuTelemetryMonitor::SetActive(bool active) noexcept {
	if (!_initialized) return;
	std::unique_lock lock(_workerMutex);
	if (_active == active) return;
	_active = active;
	if (_active && !_workerThread.joinable()) {
		_stopping = false;
		_workerThread = std::thread(&GpuTelemetryMonitor::_WorkerProc, this);
	}
	lock.unlock();
	_workerCv.notify_all();
}

void GpuTelemetryMonitor::SetPollInterval(std::chrono::milliseconds interval) noexcept {
	const auto clamped = std::clamp(interval, std::chrono::milliseconds(50), std::chrono::milliseconds(2000));
	bool shortened = false;
	{
		std::scoped_lock lock(_workerMutex);
		if (_pollInterval == clamped) return;
		shortened = clamped < _pollInterval;
		_pollInterval = clamped;
	}
	if (shortened) {
		_workerCv.notify_all();
	}
}

GpuTelemetrySnapshot GpuTelemetryMonitor::Snapshot() const noexcept {
	auto lock = _snapshotLock.lock_shared();
	return _snapshot;
}

void GpuTelemetryMonitor::_WorkerProc() noexcept {
	Impl impl;
	impl.InitNvml(_vendorId, _adapterDescription);
	impl.InitD3dkmt(_adapterLuid);

	while (true) {
		std::chrono::milliseconds interval{ 500 };
		{
			std::unique_lock lock(_workerMutex);
			_workerCv.wait(lock, [this] { return _stopping || _active; });
			if (_stopping) break;
			interval = _pollInterval;
		}

		_SampleOnce(impl);

		std::unique_lock lock(_workerMutex);
		const auto deadline = std::chrono::steady_clock::now() + interval;
		while (!_stopping && _active) {
			const auto target = std::min(deadline, std::chrono::steady_clock::now() + _pollInterval);
			if (_workerCv.wait_until(lock, target) == std::cv_status::timeout) {
				break;
			}
		}
		if (_stopping) break;
		if (!_active) {
			impl.hasPrevNodeSample = false;
		}
	}
}

void GpuTelemetryMonitor::_SampleOnce(Impl& impl) noexcept {
	GpuTelemetrySnapshot next{};

	// 1. NVIDIA NVML (primary for NVIDIA GPUs: exact usage %, temp C, power % & W)
	if (impl.nvmlDevice) {
		if (impl.nvmlGetUtil) {
			nvmlUtilization_t util{};
			if (impl.nvmlGetUtil(impl.nvmlDevice, &util) == NVML_SUCCESS && util.gpu <= 100) {
				next.usagePercent = static_cast<float>(util.gpu);
			}
		}
		if (impl.nvmlGetTemp) {
			unsigned int temp = 0;
			if (impl.nvmlGetTemp(impl.nvmlDevice, NVML_TEMPERATURE_GPU, &temp) == NVML_SUCCESS && temp > 0 && temp < 150) {
				next.temperatureC = static_cast<float>(temp);
			}
		}
		if (impl.nvmlGetPower) {
			unsigned int powerMw = 0;
			if (impl.nvmlGetPower(impl.nvmlDevice, &powerMw) == NVML_SUCCESS && powerMw > 0) {
				const float watts = static_cast<float>(powerMw) / 1000.0f;
				next.powerWatts = watts;
				unsigned int limitMw = 0;
				if ((impl.nvmlGetEnforcedLimit && impl.nvmlGetEnforcedLimit(impl.nvmlDevice, &limitMw) == NVML_SUCCESS && limitMw > 0) ||
					(impl.nvmlGetMgmtLimit && impl.nvmlGetMgmtLimit(impl.nvmlDevice, &limitMw) == NVML_SUCCESS && limitMw > 0)) {
					const float limitW = static_cast<float>(limitMw) / 1000.0f;
					next.powerLimitWatts = limitW;
					next.powerPercent = std::clamp(watts * 100.0f / limitW, 0.0f, 150.0f);
				}
			}
		}
	}

	// 2. Cross-vendor WDDM D3DKMT fallback (fills any missing metrics on AMD/Intel/fallback)
	if (impl.d3dkmtAdapter != 0 && impl.d3dkmtQueryInfo &&
		(!next.temperatureC.has_value() || !next.powerWatts.has_value())) {
		D3DKMT_ADAPTER_PERFDATA_LOCAL perf{};
		perf.PhysicalAdapterIndex = 0;
		D3DKMT_QUERYADAPTERINFO_LOCAL qi{};
		qi.hAdapter = impl.d3dkmtAdapter;
		qi.Type = KMTQAITYPE_ADAPTERPERFDATA_LOCAL;
		qi.pPrivateDriverData = &perf;
		qi.PrivateDriverDataSize = sizeof(perf);
		if (impl.d3dkmtQueryInfo(&qi) == 0) {
			if (!next.temperatureC.has_value() && perf.Temperature > 0 && perf.Temperature < 1500) {
				next.temperatureC = static_cast<float>(perf.Temperature) / 10.0f;
			}
			if (!next.powerWatts.has_value() && perf.Power > 0 && perf.Power < 100000) {
				// WDDM reports AdapterPerfData.Power in tenths of a Watt (or milliwatts on some older drivers).
				float watts = static_cast<float>(perf.Power) / 10.0f;
				if (watts > 1500.0f) watts = static_cast<float>(perf.Power) / 1000.0f;
				if (watts > 0.1f && watts <= 1200.0f) {
					next.powerWatts = watts;
				}
			}
		}
	}

	if (!next.usagePercent.has_value() && impl.d3dkmtQueryStats && impl.nodeCount > 0) {
		const auto now = std::chrono::steady_clock::now();
		double maxNodePct = 0.0;
		bool anyNode = false;
		const double elapsed100ns = impl.hasPrevNodeSample
			? std::chrono::duration<double>(now - impl.prevSampleTime).count() * 1e7
			: 0.0;
		for (UINT n = 0; n < impl.nodeCount; ++n) {
			D3DKMT_QUERYSTATISTICS_LOCAL stats{};
			stats.Type = D3DKMT_QUERYSTATISTICS_NODE_LOCAL;
			stats.AdapterLuid = _adapterLuid;
			stats.QueryNode.NodeId = n;
			if (impl.d3dkmtQueryStats(&stats) != 0) continue;
			const LONGLONG cur = stats.QueryResult.NodeInformation.RunningTime.QuadPart;
			if (impl.hasPrevNodeSample && elapsed100ns > 1e5 && cur >= impl.prevNodeRunningTime[n]) {
				const double pct = (double(cur - impl.prevNodeRunningTime[n]) / elapsed100ns) * 100.0;
				if (pct <= 105.0) {
					maxNodePct = std::max(maxNodePct, std::clamp(pct, 0.0, 100.0));
					anyNode = true;
				}
			}
			impl.prevNodeRunningTime[n] = cur;
		}
		impl.prevSampleTime = now;
		impl.hasPrevNodeSample = true;
		if (anyNode) {
			next.usagePercent = static_cast<float>(maxNodePct);
		}
	}

	next.valid = next.usagePercent.has_value() || next.temperatureC.has_value() ||
		next.powerPercent.has_value() || next.powerWatts.has_value();

	auto lock = _snapshotLock.lock_exclusive();
	_snapshot = next;
}

}
