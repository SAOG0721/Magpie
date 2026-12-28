#include "GpuTelemetryProviders.h"

// Official MIT ADLX SDK headers stay strictly isolated to this translation unit
// because ADLXStructures.h introduces `using namespace adlx;` at global scope.
#include "third_party/adlx/ADLX.h"
#include "third_party/adlx/ISystem2.h"
#include "third_party/adlx/IPerformanceMonitoring.h"

#include <algorithm>
#include <cmath>
#include <mutex>

namespace Magpie {

namespace {

constexpr uint32_t VENDOR_AMD = 0x1002;

// ADLX_SUCCEEDED / ADLX_FAILED in ADLXDefines.h are multi-evaluation macros;
// wrap them in an inline helper so COM calls inside conditions execute exactly once.
inline bool AdlxSucceeded(ADLX_RESULT res) noexcept {
	return ADLX_SUCCEEDED(res);
}

bool IsValidAdlxTempC(double v) noexcept {
	return std::isfinite(v) && v > 0.0 && v < 150.0;
}

bool IsValidAdlxWatts(double v) noexcept {
	return std::isfinite(v) && v > 0.0 && v < 1500.0;
}

bool IsValidAdlxUsage(double v) noexcept {
	return std::isfinite(v) && v >= 0.0 && v <= 100.0;
}

// Process-scoped lazy singleton for AMD ADLX (amdadlx64.dll).
// Never calls ADLXTerminate/FreeLibrary repeatedly across scaling cycles to avoid
// known ADLX driver deadlocks and heap corruption.
class AdlxRuntime {
public:
	static AdlxRuntime& Get() noexcept {
		static AdlxRuntime instance;
		return instance;
	}

	bool EnsureInitialized(
		adlx::IADLXSystem*& outSystem,
		adlx::IADLMapping*& outAdlMapping,
		adlx::IADLXPerformanceMonitoringServices*& outPerfServices
	) noexcept {
		std::scoped_lock lock(_mutex);
		if (!_attempted) {
			_attempted = true;
			_module = LoadSystemLibraryWithFallback(L"amdadlx64.dll");
			if (_module) {
				auto queryFullVerFn = reinterpret_cast<ADLXQueryFullVersion_Fn>(
					GetProcAddress(_module, ADLX_QUERY_FULL_VERSION_FUNCTION_NAME));
				auto init2Fn = reinterpret_cast<ADLXInitialize2_Fn>(
					GetProcAddress(_module, ADLX_INIT2_FUNCTION_NAME));
				auto init2CompatFn = reinterpret_cast<ADLXInitialize2_Fn>(
					GetProcAddress(_module, ADLX_INIT2_WITH_INCOMPATIBLE_DRIVER_FUNCTION_NAME));
				auto initFn = reinterpret_cast<ADLXInitialize_Fn>(
					GetProcAddress(_module, ADLX_INIT_FUNCTION_NAME));
				auto initCompatFn = reinterpret_cast<ADLXInitialize_Fn>(
					GetProcAddress(_module, ADLX_INIT_WITH_INCOMPATIBLE_DRIVER_FUNCTION_NAME));

				adlx_uint64 dllVer = 0;
				if (queryFullVerFn) {
					queryFullVerFn(&dllVer);
				}
				const adlx_uint64 headerVer = static_cast<adlx_uint64>(ADLX_FULL_VERSION);
				const adlx_uint64 targetVer = (dllVer != 0 && dllVer < headerVer) ? dllVer : headerVer;

				const auto tryInit = [&](adlx_uint64 ver, bool allowIncompatible) noexcept -> ADLX_RESULT {
					if (allowIncompatible) {
						if (init2CompatFn) {
							return init2CompatFn(ver, &_system, &_adlMapping);
						}
						if (initCompatFn) {
							return initCompatFn(ver, &_system);
						}
						return ADLX_NOT_SUPPORTED;
					}
					if (init2Fn) {
						return init2Fn(ver, &_system, &_adlMapping);
					}
					if (initFn) {
						return initFn(ver, &_system);
					}
					return ADLX_NOT_SUPPORTED;
				};

				ADLX_RESULT res = tryInit(targetVer, false);
				if (res == ADLX_BAD_VER && dllVer != 0 && targetVer != dllVer) {
					res = tryInit(dllVer, false);
				}
				if (!AdlxSucceeded(res)) {
					res = tryInit(targetVer, true);
					if (res == ADLX_BAD_VER && dllVer != 0 && targetVer != dllVer) {
						res = tryInit(dllVer, true);
					}
				}

				if (AdlxSucceeded(res) && _system) {
					adlx::IADLXPerformanceMonitoringServices* perf = nullptr;
					if (AdlxSucceeded(_system->GetPerformanceMonitoringServices(&perf)) && perf) {
						_perfServices = perf;
						_ready = true;
					}
				}
			}
		}

		if (!_ready || !_system || !_perfServices) {
			return false;
		}
		outSystem = _system;
		outAdlMapping = _adlMapping;
		outPerfServices = _perfServices;
		return true;
	}

	bool AcquireTracking(adlx::IADLXPerformanceMonitoringServices* perfServices) noexcept {
		if (!perfServices) return false;
		std::scoped_lock lock(_trackingMutex);
		if (_trackingRefCount == 0) {
			if (!AdlxSucceeded(perfServices->StartPerformanceMetricsTracking())) {
				return false;
			}
		}
		++_trackingRefCount;
		return true;
	}

	void ReleaseTracking(adlx::IADLXPerformanceMonitoringServices* perfServices) noexcept {
		if (!perfServices) return;
		std::scoped_lock lock(_trackingMutex);
		if (_trackingRefCount > 0 && --_trackingRefCount == 0) {
			perfServices->StopPerformanceMetricsTracking();
		}
	}

private:
	AdlxRuntime() = default;
	std::mutex _mutex;
	std::mutex _trackingMutex;
	HMODULE _module = nullptr;
	adlx::IADLXSystem* _system = nullptr;
	adlx::IADLMapping* _adlMapping = nullptr;
	adlx::IADLXPerformanceMonitoringServices* _perfServices = nullptr;
	int _trackingRefCount = 0;
	bool _attempted = false;
	bool _ready = false;
};

struct AdlxTrackingHooks {
	std::function<bool(adlx::IADLXPerformanceMonitoringServices*)> acquire;
	std::function<void(adlx::IADLXPerformanceMonitoringServices*)> release;
};

class AdlxTelemetryProvider final : public IGpuTelemetryProvider {
public:
	AdlxTelemetryProvider() noexcept = default;

	AdlxTelemetryProvider(
		adlx::IADLXSystem* system,
		adlx::IADLMapping* adlMapping,
		adlx::IADLXPerformanceMonitoringServices* perfServices,
		AdlxTrackingHooks trackingHooks = {}
	) noexcept
		: _useInjected(true),
		  _system(system),
		  _adlMapping(adlMapping),
		  _perfServices(perfServices),
		  _trackingHooks(std::move(trackingHooks)) {}

	~AdlxTelemetryProvider() noexcept override {
		SetActive(false);
		_gpu.Release();
	}

	TelemetrySource Source() const noexcept override { return TelemetrySource::Adlx; }

	bool Initialize(const AdapterIdentity& id) noexcept override {
		SetActive(false);
		_gpu.Release();
		_caps = {};
		_supportsUsage = false;
		_supportsTotalBoardPower = false;
		_supportsGpuPower = false;
		_supportsTemp = false;
		_supportsHotspotTemp = false;

		if (id.vendorId != VENDOR_AMD) {
			return false;
		}
		if (!_useInjected) {
			if (!AdlxRuntime::Get().EnsureInitialized(_system, _adlMapping, _perfServices)) {
				return false;
			}
		}
		if (!_system || !_perfServices) {
			return false;
		}

		adlx::IADLXGPUListPtr gpuList;
		if (!AdlxSucceeded(_system->GetGPUs(&gpuList)) || !gpuList || gpuList->Empty()) {
			return false;
		}

		const std::string targetNorm = NormalizeGpuName(WideToUtf8Simple(id.description));
		const int32_t targetUniqueId = id.pciBdf ? EncodeAdlxUniqueId(*id.pciBdf) : -1;

		adlx::IADLXGPUPtr luidMatch;
		adlx::IADLXGPUPtr bdfMatch;
		adlx::IADLXGPUPtr uniqueIdMatch;
		adlx::IADLXGPUPtr nameMatch;
		bool anyIdentityQueried = false;

		for (adlx_uint i = gpuList->Begin(); i != gpuList->End(); ++i) {
			adlx::IADLXGPUPtr candidate;
			if (!AdlxSucceeded(gpuList->At(i, &candidate)) || !candidate) {
				continue;
			}

			// Priority 1: IADLXGPU2::LUID exact match (ADLX >= 1.3)
			bool candidateHasLuid = false;
			adlx::IADLXGPU2Ptr gpu2(candidate);
			if (gpu2) {
				ADLX_LUID adlxLuid{};
				if (AdlxSucceeded(gpu2->LUID(&adlxLuid)) && (adlxLuid.lowPart != 0 || adlxLuid.highPart != 0)) {
					candidateHasLuid = true;
					anyIdentityQueried = true;
					if (adlxLuid.lowPart == id.luid.LowPart && adlxLuid.highPart == id.luid.HighPart) {
						luidMatch = candidate;
						break;
					}
					// Explicit non-matching LUID: never match via BDF/name fallback.
					continue;
				}
			}

			// Priority 2: IADLMapping::BdfFromADLXGPU (ADLX >= 1.5)
			if (!candidateHasLuid && id.pciBdf && _adlMapping && !bdfMatch) {
				adlx_int bus = -1;
				adlx_int dev = -1;
				adlx_int fn = -1;
				if (AdlxSucceeded(_adlMapping->BdfFromADLXGPU(candidate.GetPtr(), &bus, &dev, &fn)) &&
					bus >= 0 && dev >= 0 && fn >= 0) {
					anyIdentityQueried = true;
					if (static_cast<uint32_t>(bus) == id.pciBdf->bus &&
						static_cast<uint32_t>(dev) == id.pciBdf->device &&
						static_cast<uint32_t>(fn) == id.pciBdf->function) {
						bdfMatch = candidate;
						continue;
					}
					continue;
				}
			}

			// Priority 3: IADLXGPU::UniqueId PCI BDF encoding fallback (ADLX 1.0..1.2)
			if (!candidateHasLuid && id.pciBdf && !uniqueIdMatch) {
				adlx_int uid = -1;
				if (AdlxSucceeded(candidate->UniqueId(&uid)) && uid >= 0) {
					anyIdentityQueried = true;
					if (uid == targetUniqueId) {
						uniqueIdMatch = candidate;
						continue;
					}
					continue;
				}
			}

			// Priority 4: normalized GPU name fallback ONLY when no LUID/BDF identity existed
			if (!candidateHasLuid && !nameMatch && !targetNorm.empty()) {
				const char* rawName = nullptr;
				if (AdlxSucceeded(candidate->Name(&rawName)) && rawName) {
					const std::string devNorm = NormalizeGpuName(rawName);
					if (!devNorm.empty() &&
						(devNorm == targetNorm ||
						 targetNorm.find(devNorm) != std::string::npos ||
						 devNorm.find(targetNorm) != std::string::npos)) {
						nameMatch = candidate;
					}
				}
			}
		}

		if (luidMatch) {
			_gpu = luidMatch;
		} else if (bdfMatch) {
			_gpu = bdfMatch;
		} else if (uniqueIdMatch) {
			_gpu = uniqueIdMatch;
		} else if (!anyIdentityQueried && nameMatch) {
			_gpu = nameMatch;
		} else {
			return false;
		}

		// Probe supported metrics once to avoid futile per-poll driver calls.
		adlx::IADLXGPUMetricsSupportPtr support;
		if (AdlxSucceeded(_perfServices->GetSupportedGPUMetrics(_gpu.GetPtr(), &support)) && support) {
			adlx_bool flag = false;
			if (AdlxSucceeded(support->IsSupportedGPUUsage(&flag))) {
				_supportsUsage = flag;
			}
			flag = false;
			if (AdlxSucceeded(support->IsSupportedGPUTotalBoardPower(&flag))) {
				_supportsTotalBoardPower = flag;
			}
			flag = false;
			if (AdlxSucceeded(support->IsSupportedGPUPower(&flag))) {
				_supportsGpuPower = flag;
			}
			flag = false;
			if (AdlxSucceeded(support->IsSupportedGPUTemperature(&flag))) {
				_supportsTemp = flag;
			}
			flag = false;
			if (AdlxSucceeded(support->IsSupportedGPUHotspotTemperature(&flag))) {
				_supportsHotspotTemp = flag;
			}
		} else {
			// Conservative fallback if support interface query itself is unavailable.
			_supportsUsage = true;
			_supportsTotalBoardPower = true;
			_supportsGpuPower = true;
			_supportsTemp = true;
			_supportsHotspotTemp = true;
		}

		_caps.usage = _supportsUsage;
		_caps.temperature = _supportsTemp || _supportsHotspotTemp;
		_caps.power = _supportsTotalBoardPower || _supportsGpuPower;
		_caps.powerLimit = false;
		return true;
	}

	ProviderCapabilities Capabilities() const noexcept override { return _caps; }

	void SetActive(bool active) noexcept override {
		if (!_perfServices || !_gpu) {
			return;
		}
		if (active && !_trackingAcquired) {
			bool started = false;
			if (_useInjected && _trackingHooks.acquire) {
				started = _trackingHooks.acquire(_perfServices);
			} else if (_useInjected) {
				started = AdlxSucceeded(_perfServices->StartPerformanceMetricsTracking());
			} else {
				started = AdlxRuntime::Get().AcquireTracking(_perfServices);
			}
			_trackingAcquired = started;
		} else if (!active && _trackingAcquired) {
			if (_useInjected && _trackingHooks.release) {
				_trackingHooks.release(_perfServices);
			} else if (_useInjected) {
				_perfServices->StopPerformanceMetricsTracking();
			} else {
				AdlxRuntime::Get().ReleaseTracking(_perfServices);
			}
			_trackingAcquired = false;
		}
	}

	void Sample(GpuTelemetrySample& inOutSample) noexcept override {
		if (!_perfServices || !_gpu) return;

		adlx::IADLXGPUMetricsPtr metrics;
		if (!AdlxSucceeded(_perfServices->GetCurrentGPUMetrics(_gpu.GetPtr(), &metrics)) || !metrics) {
			return;
		}

		if (!inOutSample.usagePercent.has_value() && _supportsUsage) {
			adlx_double usage = 0.0;
			if (AdlxSucceeded(metrics->GPUUsage(&usage)) && IsValidAdlxUsage(usage)) {
				inOutSample.usagePercent = static_cast<float>(std::clamp(usage, 0.0, 100.0));
				inOutSample.usageSource = TelemetrySource::Adlx;
			}
		}

		if (!inOutSample.powerWatts.has_value()) {
			adlx_double powerW = 0.0;
			if (_supportsTotalBoardPower &&
				AdlxSucceeded(metrics->GPUTotalBoardPower(&powerW)) &&
				IsValidAdlxWatts(powerW)) {
				inOutSample.powerWatts = static_cast<float>(powerW);
				inOutSample.powerSource = TelemetrySource::Adlx;
			} else if (_supportsGpuPower &&
				AdlxSucceeded(metrics->GPUPower(&powerW)) &&
				IsValidAdlxWatts(powerW)) {
				inOutSample.powerWatts = static_cast<float>(powerW);
				inOutSample.powerSource = TelemetrySource::Adlx;
			}
		}

		if (!inOutSample.temperatureC.has_value()) {
			adlx_double tempC = 0.0;
			if (_supportsTemp &&
				AdlxSucceeded(metrics->GPUTemperature(&tempC)) &&
				IsValidAdlxTempC(tempC)) {
				inOutSample.temperatureC = static_cast<float>(tempC);
				inOutSample.temperatureSource = TelemetrySource::Adlx;
			} else if (_supportsHotspotTemp &&
				AdlxSucceeded(metrics->GPUHotspotTemperature(&tempC)) &&
				IsValidAdlxTempC(tempC)) {
				inOutSample.temperatureC = static_cast<float>(tempC);
				inOutSample.temperatureSource = TelemetrySource::Adlx;
			}
		}
	}

private:
	bool _useInjected = false;
	adlx::IADLXSystem* _system = nullptr;
	adlx::IADLMapping* _adlMapping = nullptr;
	adlx::IADLXPerformanceMonitoringServices* _perfServices = nullptr;
	AdlxTrackingHooks _trackingHooks{};
	adlx::IADLXGPUPtr _gpu;
	bool _trackingAcquired = false;
	bool _supportsUsage = false;
	bool _supportsTotalBoardPower = false;
	bool _supportsGpuPower = false;
	bool _supportsTemp = false;
	bool _supportsHotspotTemp = false;
	ProviderCapabilities _caps{};
};

} // namespace

std::unique_ptr<IGpuTelemetryProvider> CreateAdlxTelemetryProvider() noexcept {
	return std::make_unique<AdlxTelemetryProvider>();
}

// Internal test hook (declared only by unit test TU) for injecting mock ADLX COM interfaces.
std::unique_ptr<IGpuTelemetryProvider> CreateAdlxTelemetryProviderForTest(
	void* system,
	void* adlMapping,
	void* perfServices
) noexcept {
	return std::make_unique<AdlxTelemetryProvider>(
		static_cast<adlx::IADLXSystem*>(system),
		static_cast<adlx::IADLMapping*>(adlMapping),
		static_cast<adlx::IADLXPerformanceMonitoringServices*>(perfServices));
}

} // namespace Magpie
