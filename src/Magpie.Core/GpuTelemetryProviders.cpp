#include "GpuTelemetryProviders.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <mutex>

namespace Magpie {

namespace {

constexpr uint32_t VENDOR_NVIDIA = 0x10DE;
constexpr uint32_t VENDOR_AMD = 0x1002;
constexpr uint32_t VENDOR_INTEL = 0x8086;

constexpr uint64_t MIN_DELTA_100NS = 200'000ULL;       // 20 ms
constexpr uint64_t MAX_DELTA_100NS = 300'000'000ULL;   // 30 s
constexpr uint64_t MIN_DELTA_US = 20'000ULL;           // 20 ms
constexpr uint64_t MAX_DELTA_US = 30'000'000ULL;       // 30 s
constexpr double MIN_DELTA_SEC = 0.02;                 // 20 ms
constexpr double MAX_DELTA_SEC = 30.0;                 // 30 s
constexpr double MAX_PLAUSIBLE_USAGE_PCT = 105.0;
constexpr double MAX_PLAUSIBLE_WATTS = 1500.0;

std::wstring ToLowerWide(std::wstring_view input) {
	std::wstring out;
	out.reserve(input.size());
	for (wchar_t ch : input) {
		out.push_back(static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch))));
	}
	return out;
}

bool IsValidTempC(double tempC) noexcept {
	return std::isfinite(tempC) && tempC > 0.0 && tempC < 150.0;
}

bool IsValidWatts(double watts) noexcept {
	return std::isfinite(watts) && watts > 0.0 && watts < MAX_PLAUSIBLE_WATTS;
}

bool IsValidPowerLimitWatts(double watts) noexcept {
	return std::isfinite(watts) && watts > 0.0 && watts < MAX_PLAUSIBLE_WATTS;
}

int64_t SteadyClock100ns() noexcept {
	const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
	return ns / 100;
}

NTSTATUS RealOpenAdapterFromLuid(D3DKMT_OPENADAPTERFROMLUID* arg) noexcept {
	return D3DKMTOpenAdapterFromLuid(arg);
}

NTSTATUS RealCloseAdapter(const D3DKMT_CLOSEADAPTER* arg) noexcept {
	return D3DKMTCloseAdapter(arg);
}

NTSTATUS RealQueryAdapterInfo(const D3DKMT_QUERYADAPTERINFO* arg) noexcept {
	return D3DKMTQueryAdapterInfo(arg);
}

NTSTATUS RealQueryStatistics(D3DKMT_QUERYSTATISTICS* arg) noexcept {
	return D3DKMTQueryStatistics(arg);
}

// Process-scoped lazy singleton for NVML (never unloads repeatedly across scaling cycles).
class NvmlRuntime {
public:
	static NvmlRuntime& Get() noexcept {
		static NvmlRuntime instance;
		return instance;
	}

	bool EnsureInitialized(NvmlOps& outOps) noexcept {
		std::scoped_lock lock(_mutex);
		if (!_attempted) {
			_attempted = true;
			_module = LoadSystemLibraryWithFallback(L"nvml.dll");
			if (_module) {
				auto initFn = reinterpret_cast<NvmlAbi::PfnInitV2>(GetProcAddress(_module, "nvmlInit_v2"));
				_ops.getCount = reinterpret_cast<NvmlAbi::PfnDeviceGetCountV2>(GetProcAddress(_module, "nvmlDeviceGetCount_v2"));
				_ops.getHandleByIndex = reinterpret_cast<NvmlAbi::PfnDeviceGetHandleByIndexV2>(GetProcAddress(_module, "nvmlDeviceGetHandleByIndex_v2"));
				_ops.getPciInfo = reinterpret_cast<NvmlAbi::PfnDeviceGetPciInfoV3>(GetProcAddress(_module, "nvmlDeviceGetPciInfo_v3"));
				_ops.getName = reinterpret_cast<NvmlAbi::PfnDeviceGetName>(GetProcAddress(_module, "nvmlDeviceGetName"));
				_ops.getUtil = reinterpret_cast<NvmlAbi::PfnDeviceGetUtilizationRates>(GetProcAddress(_module, "nvmlDeviceGetUtilizationRates"));
				_ops.getTemp = reinterpret_cast<NvmlAbi::PfnDeviceGetTemperature>(GetProcAddress(_module, "nvmlDeviceGetTemperature"));
				_ops.getPower = reinterpret_cast<NvmlAbi::PfnDeviceGetPowerUsage>(GetProcAddress(_module, "nvmlDeviceGetPowerUsage"));
				_ops.getEnforcedLimit = reinterpret_cast<NvmlAbi::PfnDeviceGetEnforcedPowerLimit>(GetProcAddress(_module, "nvmlDeviceGetEnforcedPowerLimit"));
				_ops.getMgmtLimit = reinterpret_cast<NvmlAbi::PfnDeviceGetPowerManagementLimit>(GetProcAddress(_module, "nvmlDeviceGetPowerManagementLimit"));

				if (initFn && _ops.getCount && _ops.getHandleByIndex && initFn() == NvmlAbi::SUCCESS) {
					_ready = true;
				}
			}
		}
		if (!_ready) {
			return false;
		}
		outOps = _ops;
		return true;
	}

private:
	NvmlRuntime() = default;
	std::mutex _mutex;
	HMODULE _module = nullptr;
	NvmlOps _ops{};
	bool _attempted = false;
	bool _ready = false;
};

// Process-scoped lazy singleton for Intel IGCL (ControlLib.dll).
class IgclRuntime {
public:
	static IgclRuntime& Get() noexcept {
		static IgclRuntime instance;
		return instance;
	}

	bool EnsureInitialized(IgclOps& outOps) noexcept {
		std::scoped_lock lock(_mutex);
		if (!_attempted) {
			_attempted = true;
			_module = LoadSystemLibraryWithFallback(L"ControlLib.dll");
			if (_module) {
				auto initFn = reinterpret_cast<IgclAbi::PfnInit>(GetProcAddress(_module, "ctlInit"));
				_ops.enumerateDevices = reinterpret_cast<IgclAbi::PfnEnumerateDevices>(GetProcAddress(_module, "ctlEnumerateDevices"));
				_ops.getDeviceProperties = reinterpret_cast<IgclAbi::PfnGetDeviceProperties>(GetProcAddress(_module, "ctlGetDeviceProperties"));
				_ops.powerTelemetryGet = reinterpret_cast<IgclAbi::PfnPowerTelemetryGet>(GetProcAddress(_module, "ctlPowerTelemetryGet"));
				_ops.enumPowerDomains = reinterpret_cast<IgclAbi::PfnEnumPowerDomains>(GetProcAddress(_module, "ctlEnumPowerDomains"));
				_ops.powerGetProperties = reinterpret_cast<IgclAbi::PfnPowerGetProperties>(GetProcAddress(_module, "ctlPowerGetProperties"));
				_ops.powerGetEnergyCounter = reinterpret_cast<IgclAbi::PfnPowerGetEnergyCounter>(GetProcAddress(_module, "ctlPowerGetEnergyCounter"));
				_ops.powerGetLimits = reinterpret_cast<IgclAbi::PfnPowerGetLimits>(GetProcAddress(_module, "ctlPowerGetLimits"));
				_ops.enumEngineGroups = reinterpret_cast<IgclAbi::PfnEnumEngineGroups>(GetProcAddress(_module, "ctlEnumEngineGroups"));
				_ops.engineGetProperties = reinterpret_cast<IgclAbi::PfnEngineGetProperties>(GetProcAddress(_module, "ctlEngineGetProperties"));
				_ops.engineGetActivity = reinterpret_cast<IgclAbi::PfnEngineGetActivity>(GetProcAddress(_module, "ctlEngineGetActivity"));
				_ops.enumTemperatureSensors = reinterpret_cast<IgclAbi::PfnEnumTemperatureSensors>(GetProcAddress(_module, "ctlEnumTemperatureSensors"));
				_ops.temperatureGetProperties = reinterpret_cast<IgclAbi::PfnTemperatureGetProperties>(GetProcAddress(_module, "ctlTemperatureGetProperties"));
				_ops.temperatureGetState = reinterpret_cast<IgclAbi::PfnTemperatureGetState>(GetProcAddress(_module, "ctlTemperatureGetState"));

				if (initFn && _ops.enumerateDevices && _ops.getDeviceProperties) {
					const auto tryInit = [&](uint32_t appVersion, uint32_t flags) noexcept -> bool {
						IgclAbi::InitArgs args{};
						args.size = sizeof(args);
						args.version = 0;
						args.appVersion = appVersion;
						args.flags = flags;
						IgclAbi::ApiHandle handle = nullptr;
						if (initFn(&args, &handle) == IgclAbi::RESULT_SUCCESS && handle != nullptr) {
							_ops.apiHandle = handle;
							return true;
						}
						return false;
					};

					// Prefer Level Zero flag for full telemetry domain coverage; fall back gracefully.
					constexpr uint32_t VER_1_1 = IgclAbi::MakeVersion(1, 1);
					constexpr uint32_t VER_1_0 = IgclAbi::MakeVersion(1, 0);
					_ready = tryInit(VER_1_1, IgclAbi::INIT_FLAG_USE_LEVEL_ZERO)
						|| tryInit(VER_1_0, IgclAbi::INIT_FLAG_USE_LEVEL_ZERO)
						|| tryInit(VER_1_1, 0)
						|| tryInit(VER_1_0, 0);
				}
			}
		}
		if (!_ready) {
			return false;
		}
		outOps = _ops;
		return true;
	}

private:
	IgclRuntime() = default;
	std::mutex _mutex;
	HMODULE _module = nullptr;
	IgclOps _ops{};
	bool _attempted = false;
	bool _ready = false;
};

} // namespace

// -----------------------------------------------------------------------------
// Shared pure-logic helpers
// -----------------------------------------------------------------------------
HMODULE LoadSystemLibraryWithFallback(const wchar_t* dllName) noexcept {
	if (!dllName || !*dllName) return nullptr;
	if (HMODULE mod = LoadLibraryExW(dllName, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
		return mod;
	}
	return LoadLibraryW(dllName);
}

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

std::string WideToUtf8Simple(std::wstring_view input) {
	if (input.empty()) return {};
	const int needed = WideCharToMultiByte(
		CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
	if (needed <= 0) return {};
	std::string out(static_cast<size_t>(needed), '\0');
	WideCharToMultiByte(
		CP_UTF8, 0, input.data(), static_cast<int>(input.size()), out.data(), needed, nullptr, nullptr);
	return out;
}

std::optional<uint32_t> ParsePciFunctionFromBusId(std::string_view busId) noexcept {
	const size_t dotPos = busId.rfind('.');
	if (dotPos == std::string_view::npos || dotPos + 1 >= busId.size()) {
		return std::nullopt;
	}
	uint32_t value = 0;
	bool hasDigit = false;
	for (size_t i = dotPos + 1; i < busId.size(); ++i) {
		const unsigned char ch = static_cast<unsigned char>(busId[i]);
		if (ch == '\0') break;
		if (std::isdigit(ch)) {
			value = value * 16u + static_cast<uint32_t>(ch - '0');
			hasDigit = true;
		} else if (ch >= 'a' && ch <= 'f') {
			value = value * 16u + static_cast<uint32_t>(10 + ch - 'a');
			hasDigit = true;
		} else if (ch >= 'A' && ch <= 'F') {
			value = value * 16u + static_cast<uint32_t>(10 + ch - 'A');
			hasDigit = true;
		} else {
			return std::nullopt;
		}
	}
	return hasDigit ? std::optional<uint32_t>(value) : std::nullopt;
}

int32_t EncodeAdlxUniqueId(const PciBdf& bdf) noexcept {
	const uint32_t encoded = ((bdf.bus & 0xFFu) << 8)
		| ((bdf.device & 0x1Fu) << 3)
		| (bdf.function & 0x07u);
	return static_cast<int32_t>(encoded);
}

bool IsEligibleD3dkmtEngine(DXGK_ENGINE_TYPE engineType, std::wstring_view friendlyName) noexcept {
	switch (engineType) {
	case DXGK_ENGINE_TYPE_3D:
	case DXGK_ENGINE_TYPE_VIDEO_DECODE:
	case DXGK_ENGINE_TYPE_VIDEO_ENCODE:
	case DXGK_ENGINE_TYPE_VIDEO_PROCESSING:
	case DXGK_ENGINE_TYPE_SCENE_ASSEMBLY:
	case DXGK_ENGINE_TYPE_COPY:
	case DXGK_ENGINE_TYPE_VIDEO_CODEC:
		return true;
	case DXGK_ENGINE_TYPE_OVERLAY:
	case DXGK_ENGINE_TYPE_CRYPTO:
		return false;
	case DXGK_ENGINE_TYPE_OTHER: {
		if (friendlyName.empty()) {
			return true;
		}
		const std::wstring lower = ToLowerWide(friendlyName);
		if (lower.find(L"security") != std::wstring::npos ||
			lower.find(L"paging") != std::wstring::npos ||
			lower.find(L"virtual") != std::wstring::npos ||
			lower.find(L"dummy") != std::wstring::npos ||
			lower.find(L"gsp") != std::wstring::npos ||
			lower.find(L"overlay") != std::wstring::npos) {
			return false;
		}
		return true;
	}
	default:
		return true;
	}
}

uint64_t ComputeUnsignedDeltaU64(uint64_t current, uint64_t previous) noexcept {
	return current - previous;
}

std::optional<double> ReadIgclTelemetryNumeric(const IgclAbi::TelemetryItem& item) noexcept {
	if (!item.bSupported) {
		return std::nullopt;
	}
	double val = 0.0;
	switch (item.type) {
	case IgclAbi::DATA_TYPE_INT8: val = static_cast<double>(item.value.data8); break;
	case IgclAbi::DATA_TYPE_UINT8: val = static_cast<double>(item.value.datau8); break;
	case IgclAbi::DATA_TYPE_INT16: val = static_cast<double>(item.value.data16); break;
	case IgclAbi::DATA_TYPE_UINT16: val = static_cast<double>(item.value.datau16); break;
	case IgclAbi::DATA_TYPE_INT32: val = static_cast<double>(item.value.data32); break;
	case IgclAbi::DATA_TYPE_UINT32: val = static_cast<double>(item.value.datau32); break;
	case IgclAbi::DATA_TYPE_INT64: val = static_cast<double>(item.value.data64); break;
	case IgclAbi::DATA_TYPE_UINT64: val = static_cast<double>(item.value.datau64); break;
	case IgclAbi::DATA_TYPE_FLOAT: val = static_cast<double>(item.value.datafloat); break;
	case IgclAbi::DATA_TYPE_DOUBLE: val = item.value.datadouble; break;
	default: return std::nullopt;
	}
	if (!std::isfinite(val)) {
		return std::nullopt;
	}
	return val;
}

std::optional<float> ComputeWattsFromEnergyDelta(double deltaEnergyJoules, double deltaSeconds) noexcept {
	if (!std::isfinite(deltaEnergyJoules) || !std::isfinite(deltaSeconds)) {
		return std::nullopt;
	}
	if (deltaSeconds < MIN_DELTA_SEC || deltaSeconds > MAX_DELTA_SEC || deltaEnergyJoules <= 0.0) {
		return std::nullopt;
	}
	const double watts = deltaEnergyJoules / deltaSeconds;
	if (!IsValidWatts(watts)) {
		return std::nullopt;
	}
	return static_cast<float>(watts);
}

std::optional<float> ComputeWattsFromMicroEnergyDelta(
	uint64_t curEnergyUj,
	uint64_t prevEnergyUj,
	uint64_t curTimeUs,
	uint64_t prevTimeUs
) noexcept {
	const uint64_t deltaTimeUs = ComputeUnsignedDeltaU64(curTimeUs, prevTimeUs);
	if (deltaTimeUs < MIN_DELTA_US || deltaTimeUs > MAX_DELTA_US) {
		return std::nullopt;
	}
	const uint64_t deltaEnergyUj = ComputeUnsignedDeltaU64(curEnergyUj, prevEnergyUj);
	if (deltaEnergyUj == 0) {
		return std::nullopt;
	}
	// microjoules / microseconds == joules / seconds == Watts
	const double watts = static_cast<double>(deltaEnergyUj) / static_cast<double>(deltaTimeUs);
	if (!IsValidWatts(watts)) {
		return std::nullopt;
	}
	return static_cast<float>(watts);
}

std::optional<float> ComputeUsageFromDelta100ns(
	uint64_t curTicks100ns,
	uint64_t prevTicks100ns,
	uint64_t elapsedTicks100ns
) noexcept {
	if (elapsedTicks100ns < MIN_DELTA_100NS || elapsedTicks100ns > MAX_DELTA_100NS) {
		return std::nullopt;
	}
	const uint64_t deltaTicks = ComputeUnsignedDeltaU64(curTicks100ns, prevTicks100ns);
	const double pct = (static_cast<double>(deltaTicks) / static_cast<double>(elapsedTicks100ns)) * 100.0;
	if (!std::isfinite(pct) || pct < 0.0 || pct > MAX_PLAUSIBLE_USAGE_PCT) {
		return std::nullopt;
	}
	return static_cast<float>(std::clamp(pct, 0.0, 100.0));
}

D3dkmtOps CreateSystemD3dkmtOps() noexcept {
	D3dkmtOps ops{};
	ops.openAdapterFromLuid = RealOpenAdapterFromLuid;
	ops.closeAdapter = RealCloseAdapter;
	ops.queryAdapterInfo = RealQueryAdapterInfo;
	ops.queryStatistics = RealQueryStatistics;
	ops.clock100ns = SteadyClock100ns;
	return ops;
}

std::optional<PciBdf> QueryAdapterPciBdf(LUID luid, const D3dkmtOps& ops) noexcept {
	if (!ops.openAdapterFromLuid || !ops.closeAdapter || !ops.queryAdapterInfo) {
		return std::nullopt;
	}
	D3DKMT_OPENADAPTERFROMLUID open{};
	open.AdapterLuid = luid;
	if (ops.openAdapterFromLuid(&open) < 0 || open.hAdapter == 0) {
		return std::nullopt;
	}

	D3DKMT_ADAPTERADDRESS addr{};
	D3DKMT_QUERYADAPTERINFO query{};
	query.hAdapter = open.hAdapter;
	query.Type = KMTQAITYPE_ADAPTERADDRESS;
	query.pPrivateDriverData = &addr;
	query.PrivateDriverDataSize = sizeof(addr);
	const NTSTATUS status = ops.queryAdapterInfo(&query);

	D3DKMT_CLOSEADAPTER close{};
	close.hAdapter = open.hAdapter;
	ops.closeAdapter(&close);

	if (status < 0) {
		return std::nullopt;
	}
	// Virtual/software adapters report 0xFFFFFFFF sentinel values.
	if (addr.BusNumber == 0xFFFFFFFFu || addr.DeviceNumber == 0xFFFFFFFFu || addr.FunctionNumber == 0xFFFFFFFFu) {
		return std::nullopt;
	}
	return PciBdf{ addr.BusNumber, addr.DeviceNumber, addr.FunctionNumber };
}

// -----------------------------------------------------------------------------
// D3dkmtTelemetryProvider (Windows SDK <d3dkmthk.h>, universal usage & temp fallback)
// -----------------------------------------------------------------------------
D3dkmtTelemetryProvider::D3dkmtTelemetryProvider(D3dkmtOps ops) noexcept
	: _ops(std::move(ops)) {
	if (!_ops.clock100ns) {
		_ops.clock100ns = SteadyClock100ns;
	}
}

D3dkmtTelemetryProvider::~D3dkmtTelemetryProvider() noexcept {
	if (_adapter != 0 && _ops.closeAdapter) {
		D3DKMT_CLOSEADAPTER close{};
		close.hAdapter = _adapter;
		_ops.closeAdapter(&close);
		_adapter = 0;
	}
}

bool D3dkmtTelemetryProvider::Initialize(const AdapterIdentity& id) noexcept {
	_luid = id.luid;
	_caps = {};
	_eligibleNodes.clear();
	_prevNodeRunningTime.clear();
	_hasPrevSample = false;
	_perfDataSupported = false;

	if (_ops.openAdapterFromLuid && _ops.closeAdapter) {
		D3DKMT_OPENADAPTERFROMLUID open{};
		open.AdapterLuid = _luid;
		if (_ops.openAdapterFromLuid(&open) >= 0 && open.hAdapter != 0) {
			_adapter = open.hAdapter;
		}
	}

	if (_ops.queryStatistics) {
		D3DKMT_QUERYSTATISTICS stats{};
		stats.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
		stats.AdapterLuid = _luid;
		if (_ops.queryStatistics(&stats) >= 0) {
			_nodeCount = std::min<UINT>(stats.QueryResult.AdapterInformation.NodeCount, 128u);
		}
	}

	if (_nodeCount > 0) {
		for (UINT n = 0; n < _nodeCount; ++n) {
			bool eligible = true;
			if (_adapter != 0 && _ops.queryAdapterInfo) {
				D3DKMT_NODEMETADATA meta{};
				meta.NodeOrdinalAndAdapterIndex = n;
				D3DKMT_QUERYADAPTERINFO query{};
				query.hAdapter = _adapter;
				query.Type = KMTQAITYPE_NODEMETADATA;
				query.pPrivateDriverData = &meta;
				query.PrivateDriverDataSize = sizeof(meta);
				if (_ops.queryAdapterInfo(&query) >= 0) {
					const size_t nameLen = wcsnlen(meta.NodeData.FriendlyName, DXGK_MAX_METADATA_NAME_LENGTH);
					eligible = IsEligibleD3dkmtEngine(
						meta.NodeData.EngineType,
						std::wstring_view(meta.NodeData.FriendlyName, nameLen));
				}
			}
			if (eligible) {
				_eligibleNodes.push_back(n);
			}
		}
		if (_eligibleNodes.empty()) {
			_eligibleNodes.reserve(_nodeCount);
			for (UINT n = 0; n < _nodeCount; ++n) {
				_eligibleNodes.push_back(n);
			}
		}
		_prevNodeRunningTime.assign(_eligibleNodes.size(), 0);
		_caps.usage = true;
	}

	if (_adapter != 0 && _ops.queryAdapterInfo) {
		D3DKMT_ADAPTER_PERFDATA perf{};
		perf.PhysicalAdapterIndex = 0;
		D3DKMT_QUERYADAPTERINFO query{};
		query.hAdapter = _adapter;
		query.Type = KMTQAITYPE_ADAPTERPERFDATA;
		query.pPrivateDriverData = &perf;
		query.PrivateDriverDataSize = sizeof(perf);
		if (_ops.queryAdapterInfo(&query) >= 0) {
			_perfDataSupported = true;
			if (perf.Temperature > 0 && perf.Temperature < 1500) {
				_caps.temperature = true;
			}
		}
	}

	// D3DKMT never provides powerWatts (ADAPTER_PERFDATA::Power is 0.1% TDP / driver-inconsistent).
	_caps.power = false;
	_caps.powerLimit = false;
	return _caps.usage || _perfDataSupported;
}

void D3dkmtTelemetryProvider::SetActive(bool active) noexcept {
	if (!active) {
		_hasPrevSample = false;
	}
}

bool D3dkmtTelemetryProvider::NeedsBaselinePriming() const noexcept {
	return !_eligibleNodes.empty() && !_hasPrevSample;
}

void D3dkmtTelemetryProvider::Sample(GpuTelemetrySample& inOutSample) noexcept {
	// 1. Universal temperature fallback ONLY. NEVER write perf.Power into powerWatts or powerPercent!
	if (!inOutSample.temperatureC.has_value() && _adapter != 0 && _perfDataSupported && _ops.queryAdapterInfo) {
		D3DKMT_ADAPTER_PERFDATA perf{};
		perf.PhysicalAdapterIndex = 0;
		D3DKMT_QUERYADAPTERINFO query{};
		query.hAdapter = _adapter;
		query.Type = KMTQAITYPE_ADAPTERPERFDATA;
		query.pPrivateDriverData = &perf;
		query.PrivateDriverDataSize = sizeof(perf);
		if (_ops.queryAdapterInfo(&query) >= 0) {
			if (perf.Temperature > 0 && perf.Temperature < 1500) {
				const float tempC = static_cast<float>(perf.Temperature) / 10.0f;
				if (IsValidTempC(tempC)) {
					inOutSample.temperatureC = tempC;
					inOutSample.temperatureSource = TelemetrySource::D3dkmt;
				}
			}
		}
	}

	// 2. Engine-filtered NODE (5) usage via wrap-safe unsigned 100ns delta and Task Manager MAX semantics.
	if (!inOutSample.usagePercent.has_value() && _ops.queryStatistics && !_eligibleNodes.empty()) {
		const int64_t now100ns = _ops.clock100ns();
		const uint64_t elapsed100ns = _hasPrevSample && now100ns > _prevSample100ns
			? static_cast<uint64_t>(now100ns - _prevSample100ns)
			: 0ULL;

		float maxNodePct = 0.0f;
		bool anyNode = false;
		bool anyQueried = false;

		for (size_t i = 0; i < _eligibleNodes.size(); ++i) {
			D3DKMT_QUERYSTATISTICS stats{};
			stats.Type = D3DKMT_QUERYSTATISTICS_NODE;
			stats.AdapterLuid = _luid;
			stats.QueryNode.NodeId = _eligibleNodes[i];
			if (_ops.queryStatistics(&stats) < 0) {
				continue;
			}
			anyQueried = true;
			const uint64_t curU64 = static_cast<uint64_t>(stats.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart);
			if (_hasPrevSample) {
				if (const auto pct = ComputeUsageFromDelta100ns(curU64, _prevNodeRunningTime[i], elapsed100ns)) {
					maxNodePct = std::max(maxNodePct, *pct);
					anyNode = true;
				}
			}
			_prevNodeRunningTime[i] = curU64;
		}

		if (anyQueried) {
			_prevSample100ns = now100ns;
			_hasPrevSample = true;
		}
		if (anyNode) {
			inOutSample.usagePercent = maxNodePct;
			inOutSample.usageSource = TelemetrySource::D3dkmt;
		}
	}
}

// -----------------------------------------------------------------------------
// NvmlTelemetryProvider (NVIDIA 0x10DE, PCI BDF exact match + name fallback)
// -----------------------------------------------------------------------------
NvmlTelemetryProvider::NvmlTelemetryProvider(NvmlOps ops) noexcept
	: _useCustomOps(true), _ops(ops) {}

bool NvmlTelemetryProvider::Initialize(const AdapterIdentity& id) noexcept {
	_device = nullptr;
	_caps = {};
	if (id.vendorId != VENDOR_NVIDIA) {
		return false;
	}
	if (!_useCustomOps) {
		if (!NvmlRuntime::Get().EnsureInitialized(_ops)) {
			return false;
		}
	}
	if (!_ops.getCount || !_ops.getHandleByIndex) {
		return false;
	}

	unsigned int count = 0;
	if (_ops.getCount(&count) != NvmlAbi::SUCCESS || count == 0) {
		return false;
	}

	const std::string targetNorm = NormalizeGpuName(WideToUtf8Simple(id.description));
	NvmlAbi::DeviceHandle bdfMatch = nullptr;
	NvmlAbi::DeviceHandle nameMatch = nullptr;
	NvmlAbi::DeviceHandle firstHandle = nullptr;
	bool anyPciQueried = false;

	for (unsigned int i = 0; i < count; ++i) {
		NvmlAbi::DeviceHandle dev = nullptr;
		if (_ops.getHandleByIndex(i, &dev) != NvmlAbi::SUCCESS || !dev) {
			continue;
		}
		if (!firstHandle) {
			firstHandle = dev;
		}

		if (id.pciBdf.has_value() && _ops.getPciInfo) {
			NvmlAbi::PciInfo pci{};
			if (_ops.getPciInfo(dev, &pci) == NvmlAbi::SUCCESS) {
				anyPciQueried = true;
				const size_t busIdLen = strnlen(pci.busId, sizeof(pci.busId));
				const uint32_t fn = ParsePciFunctionFromBusId(std::string_view(pci.busId, busIdLen)).value_or(0u);
				if (pci.bus == id.pciBdf->bus &&
					pci.device == id.pciBdf->device &&
					fn == id.pciBdf->function) {
					bdfMatch = dev;
					break;
				}
			}
		}

		if (!nameMatch && _ops.getName && !targetNorm.empty()) {
			char buf[128]{};
			if (_ops.getName(dev, buf, sizeof(buf)) == NvmlAbi::SUCCESS) {
				const std::string devNorm = NormalizeGpuName(buf);
				if (!devNorm.empty() &&
					(devNorm == targetNorm ||
					 targetNorm.find(devNorm) != std::string::npos ||
					 devNorm.find(targetNorm) != std::string::npos)) {
					nameMatch = dev;
				}
			}
		}
	}

	if (bdfMatch) {
		_device = bdfMatch;
	} else if (id.pciBdf.has_value() && anyPciQueried) {
		// BDF information was available on both DXGI and NVML, and no device matched this slot.
		return false;
	} else if (nameMatch) {
		_device = nameMatch;
	} else if (count == 1) {
		_device = firstHandle;
	} else {
		return false;
	}

	if (_ops.getUtil) {
		NvmlAbi::Utilization util{};
		_caps.usage = (_ops.getUtil(_device, &util) == NvmlAbi::SUCCESS && util.gpu <= 100u);
	}
	if (_ops.getTemp) {
		unsigned int temp = 0;
		_caps.temperature = (_ops.getTemp(_device, NvmlAbi::TEMPERATURE_GPU, &temp) == NvmlAbi::SUCCESS && temp > 0 && temp < 150);
	}
	if (_ops.getPower) {
		unsigned int powerMw = 0;
		_caps.power = (_ops.getPower(_device, &powerMw) == NvmlAbi::SUCCESS && powerMw > 0);
	}
	if (_ops.getEnforcedLimit || _ops.getMgmtLimit) {
		unsigned int limitMw = 0;
		_caps.powerLimit =
			(_ops.getEnforcedLimit && _ops.getEnforcedLimit(_device, &limitMw) == NvmlAbi::SUCCESS && limitMw > 0) ||
			(_ops.getMgmtLimit && _ops.getMgmtLimit(_device, &limitMw) == NvmlAbi::SUCCESS && limitMw > 0);
	}
	return true;
}

void NvmlTelemetryProvider::Sample(GpuTelemetrySample& inOutSample) noexcept {
	if (!_device) return;

	if (!inOutSample.usagePercent.has_value() && _ops.getUtil) {
		NvmlAbi::Utilization util{};
		if (_ops.getUtil(_device, &util) == NvmlAbi::SUCCESS && util.gpu <= 100u) {
			inOutSample.usagePercent = static_cast<float>(util.gpu);
			inOutSample.usageSource = TelemetrySource::Nvml;
		}
	}

	if (!inOutSample.temperatureC.has_value() && _ops.getTemp) {
		unsigned int temp = 0;
		if (_ops.getTemp(_device, NvmlAbi::TEMPERATURE_GPU, &temp) == NvmlAbi::SUCCESS && temp > 0 && temp < 150) {
			inOutSample.temperatureC = static_cast<float>(temp);
			inOutSample.temperatureSource = TelemetrySource::Nvml;
		}
	}

	if (!inOutSample.powerWatts.has_value() && _ops.getPower) {
		unsigned int powerMw = 0;
		if (_ops.getPower(_device, &powerMw) == NvmlAbi::SUCCESS && powerMw > 0) {
			const float watts = static_cast<float>(powerMw) / 1000.0f;
			if (IsValidWatts(watts)) {
				inOutSample.powerWatts = watts;
				inOutSample.powerSource = TelemetrySource::Nvml;
			}
		}
	}

	if (inOutSample.powerWatts.has_value() && !inOutSample.powerLimitWatts.has_value()) {
		unsigned int limitMw = 0;
		if ((_ops.getEnforcedLimit && _ops.getEnforcedLimit(_device, &limitMw) == NvmlAbi::SUCCESS && limitMw > 0) ||
			(_ops.getMgmtLimit && _ops.getMgmtLimit(_device, &limitMw) == NvmlAbi::SUCCESS && limitMw > 0)) {
			const float limitW = static_cast<float>(limitMw) / 1000.0f;
			if (IsValidPowerLimitWatts(limitW)) {
				inOutSample.powerLimitWatts = limitW;
			}
		}
	}
}

// -----------------------------------------------------------------------------
// IgclTelemetryProvider (Intel 0x8086, LUID match, TelemetryGet + Domain fallback)
// -----------------------------------------------------------------------------
IgclTelemetryProvider::IgclTelemetryProvider(IgclOps ops) noexcept
	: _useCustomOps(true), _ops(ops) {}

bool IgclTelemetryProvider::Initialize(const AdapterIdentity& id) noexcept {
	_device = nullptr;
	_telemetrySupported = false;
	_powerEnergyHandle = nullptr;
	_powerLimitHandle = nullptr;
	_cachedPowerLimitWatts.reset();
	_engineHandle = nullptr;
	_tempHandle = nullptr;
	_caps = {};
	_ResetBaselines();

	if (id.vendorId != VENDOR_INTEL) {
		return false;
	}
	if (!_useCustomOps) {
		if (!IgclRuntime::Get().EnsureInitialized(_ops)) {
			return false;
		}
	}
	if (!_ops.apiHandle || !_ops.enumerateDevices || !_ops.getDeviceProperties) {
		return false;
	}

	uint32_t count = 0;
	if (_ops.enumerateDevices(_ops.apiHandle, &count, nullptr) != IgclAbi::RESULT_SUCCESS || count == 0) {
		return false;
	}
	std::vector<IgclAbi::DeviceAdapterHandle> handles(count, nullptr);
	if (_ops.enumerateDevices(_ops.apiHandle, &count, handles.data()) != IgclAbi::RESULT_SUCCESS) {
		return false;
	}
	handles.resize(count);

	IgclAbi::DeviceAdapterHandle bdfFallback = nullptr;
	for (IgclAbi::DeviceAdapterHandle h : handles) {
		if (!h) continue;
		LUID devLuid{};
		IgclAbi::DeviceAdapterProperties props{};
		props.size = sizeof(props);
		props.version = 2;
		props.pDeviceId = &devLuid;
		props.deviceIdSize = sizeof(devLuid);
		IgclAbi::Result r = _ops.getDeviceProperties(h, &props);
		if (r == IgclAbi::RESULT_ERROR_UNSUPPORTED_VERSION) {
			props = {};
			props.size = sizeof(props);
			props.version = 0;
			props.pDeviceId = &devLuid;
			props.deviceIdSize = sizeof(devLuid);
			r = _ops.getDeviceProperties(h, &props);
		}
		if (r != IgclAbi::RESULT_SUCCESS) {
			continue;
		}
		if (props.deviceType != IgclAbi::DEVICE_TYPE_GRAPHICS) {
			continue;
		}
		const bool hasLuid = (devLuid.LowPart != 0 || devLuid.HighPart != 0);
		if (hasLuid) {
			if (devLuid.LowPart == id.luid.LowPart && devLuid.HighPart == id.luid.HighPart) {
				_device = h;
				break;
			}
			// Explicit non-matching LUID: never match via BDF/fallback.
			continue;
		}
		if (!bdfFallback && id.pciBdf.has_value() && props.version >= 2 &&
			props.pciVendorId == id.vendorId &&
			props.adapterBdf.bus == id.pciBdf->bus &&
			props.adapterBdf.device == id.pciBdf->device &&
			props.adapterBdf.function == id.pciBdf->function) {
			bdfFallback = h;
		}
	}

	if (!_device) {
		_device = bdfFallback;
	}
	if (!_device) {
		return false;
	}

	// Probe Path A: ctlPowerTelemetryGet (negotiate v1 1024B -> v0 808B)
	if (_ops.powerTelemetryGet) {
		IgclAbi::PowerTelemetry t{};
		t.size = sizeof(IgclAbi::PowerTelemetry);
		t.version = 1;
		IgclAbi::Result r = _ops.powerTelemetryGet(_device, &t);
		if (r == IgclAbi::RESULT_ERROR_UNSUPPORTED_VERSION ||
			r == IgclAbi::RESULT_ERROR_UNSUPPORTED_SIZE ||
			r == IgclAbi::RESULT_ERROR_INVALID_SIZE) {
			t = {};
			t.size = IgclAbi::POWER_TELEMETRY_V0_SIZE;
			t.version = 0;
			r = _ops.powerTelemetryGet(_device, &t);
		}
		if (r == IgclAbi::RESULT_SUCCESS) {
			_telemetrySupported = true;
			_telemetryVersion = t.version;
			_telemetrySize = t.size;
			if (t.globalActivityCounter.bSupported || t.renderComputeActivityCounter.bSupported) {
				_caps.usage = true;
			}
			if (t.totalCardEnergyCounter.bSupported || t.gpuEnergyCounter.bSupported) {
				_caps.power = true;
			}
			if (t.gpuCurrentTemperature.bSupported) {
				_caps.temperature = true;
			}
		}
	}

	// Probe Path B: domain enumeration (fills missing metrics + sustained power limit)
	_ProbePowerDomains();
	_ProbeEngineGroups();
	_ProbeTempSensors();

	return _telemetrySupported || _powerEnergyHandle != nullptr || _engineHandle != nullptr || _tempHandle != nullptr;
}

bool IgclTelemetryProvider::_QueryPowerTelemetry(IgclAbi::PowerTelemetry& out) noexcept {
	if (!_telemetrySupported || !_ops.powerTelemetryGet || !_device) {
		return false;
	}
	out = {};
	out.size = _telemetrySize;
	out.version = _telemetryVersion;
	return _ops.powerTelemetryGet(_device, &out) == IgclAbi::RESULT_SUCCESS;
}

void IgclTelemetryProvider::_ProbePowerDomains() noexcept {
	if (!_ops.enumPowerDomains || !_device) return;
	uint32_t count = 0;
	if (_ops.enumPowerDomains(_device, &count, nullptr) != IgclAbi::RESULT_SUCCESS || count == 0) {
		return;
	}
	std::vector<IgclAbi::PowerHandle> domains(count, nullptr);
	if (_ops.enumPowerDomains(_device, &count, domains.data()) != IgclAbi::RESULT_SUCCESS) {
		return;
	}
	domains.resize(count);

	int32_t bestEnergyLimitMw = -1;
	int32_t bestLimitMw = -1;

	for (IgclAbi::PowerHandle h : domains) {
		if (!h) continue;

		int32_t domainLimitMw = -1;
		if (_ops.powerGetLimits) {
			IgclAbi::PowerLimits lim{};
			lim.size = sizeof(lim);
			lim.version = 0;
			if (_ops.powerGetLimits(h, &lim) == IgclAbi::RESULT_SUCCESS && lim.sustainedPowerLimit.power > 0) {
				domainLimitMw = lim.sustainedPowerLimit.power;
			}
		}
		if (domainLimitMw <= 0 && _ops.powerGetProperties) {
			IgclAbi::PowerProperties prop{};
			prop.size = sizeof(prop);
			prop.version = 0;
			if (_ops.powerGetProperties(h, &prop) == IgclAbi::RESULT_SUCCESS && prop.defaultLimit > 0) {
				domainLimitMw = prop.defaultLimit;
			}
		}

		// Highest valid TDP domain represents CARD > PACKAGE > GPU sub-domain.
		if (domainLimitMw > bestLimitMw) {
			const float limitW = static_cast<float>(domainLimitMw) / 1000.0f;
			if (IsValidPowerLimitWatts(limitW)) {
				bestLimitMw = domainLimitMw;
				_powerLimitHandle = h;
				_cachedPowerLimitWatts = limitW;
				_caps.powerLimit = true;
			}
		}

		if (_ops.powerGetEnergyCounter) {
			IgclAbi::PowerEnergyCounter c{};
			c.size = sizeof(c);
			c.version = 0;
			if (_ops.powerGetEnergyCounter(h, &c) == IgclAbi::RESULT_SUCCESS) {
				if (!_powerEnergyHandle || domainLimitMw > bestEnergyLimitMw) {
					_powerEnergyHandle = h;
					bestEnergyLimitMw = domainLimitMw;
					_caps.power = true;
				}
			}
		}
	}
}

void IgclTelemetryProvider::_ProbeEngineGroups() noexcept {
	if (!_ops.enumEngineGroups || !_ops.engineGetProperties || !_ops.engineGetActivity || !_device) {
		return;
	}
	uint32_t count = 0;
	if (_ops.enumEngineGroups(_device, &count, nullptr) != IgclAbi::RESULT_SUCCESS || count == 0) {
		return;
	}
	std::vector<IgclAbi::EngineHandle> engines(count, nullptr);
	if (_ops.enumEngineGroups(_device, &count, engines.data()) != IgclAbi::RESULT_SUCCESS) {
		return;
	}
	engines.resize(count);

	int bestRank = 100;
	for (IgclAbi::EngineHandle h : engines) {
		if (!h) continue;
		IgclAbi::EngineProperties prop{};
		prop.size = sizeof(prop);
		prop.version = 0;
		if (_ops.engineGetProperties(h, &prop) != IgclAbi::RESULT_SUCCESS) {
			continue;
		}
		int rank = 50;
		if (prop.type == IgclAbi::ENGINE_GROUP_GT) {
			rank = 0;
		} else if (prop.type == IgclAbi::ENGINE_GROUP_RENDER) {
			rank = 1; // Render + Compute combined in IGCL
		} else if (prop.type == IgclAbi::ENGINE_GROUP_MEDIA) {
			rank = 10;
		} else {
			rank = 2; // Future compute/other groups
		}
		if (rank >= bestRank) {
			continue;
		}
		IgclAbi::EngineStats stats{};
		stats.size = sizeof(stats);
		stats.version = 0;
		if (_ops.engineGetActivity(h, &stats) == IgclAbi::RESULT_SUCCESS) {
			bestRank = rank;
			_engineHandle = h;
			_caps.usage = true;
		}
	}
}

void IgclTelemetryProvider::_ProbeTempSensors() noexcept {
	if (!_ops.enumTemperatureSensors || !_ops.temperatureGetProperties || !_ops.temperatureGetState || !_device) {
		return;
	}
	uint32_t count = 0;
	if (_ops.enumTemperatureSensors(_device, &count, nullptr) != IgclAbi::RESULT_SUCCESS || count == 0) {
		return;
	}
	std::vector<IgclAbi::TempHandle> sensors(count, nullptr);
	if (_ops.enumTemperatureSensors(_device, &count, sensors.data()) != IgclAbi::RESULT_SUCCESS) {
		return;
	}
	sensors.resize(count);

	int bestRank = 100;
	for (IgclAbi::TempHandle h : sensors) {
		if (!h) continue;
		IgclAbi::TempProperties prop{};
		prop.size = sizeof(prop);
		prop.version = 0;
		if (_ops.temperatureGetProperties(h, &prop) != IgclAbi::RESULT_SUCCESS) {
			continue;
		}
		int rank = 100;
		if (prop.type == IgclAbi::TEMP_SENSOR_GLOBAL) {
			rank = 0;
		} else if (prop.type == IgclAbi::TEMP_SENSOR_GPU) {
			rank = 1;
		} else {
			continue;
		}
		if (rank >= bestRank) {
			continue;
		}
		double tempC = 0.0;
		if (_ops.temperatureGetState(h, &tempC) == IgclAbi::RESULT_SUCCESS) {
			bestRank = rank;
			_tempHandle = h;
			_caps.temperature = true;
		}
	}
}

void IgclTelemetryProvider::_ResetBaselines() noexcept {
	_hasPrevTelemetry = false;
	_prevTelemetryTs = 0.0;
	_prevTotalEnergyJ.reset();
	_prevGpuEnergyJ.reset();
	_prevGlobalActivityS.reset();
	_prevRenderActivityS.reset();
	_hasPrevEnergy = false;
	_prevEnergy = {};
	_hasPrevEngine = false;
	_prevEngine = {};
}

void IgclTelemetryProvider::SetActive(bool active) noexcept {
	if (!active) {
		_ResetBaselines();
	}
}

bool IgclTelemetryProvider::NeedsBaselinePriming() const noexcept {
	if (_telemetrySupported && (_caps.power || _caps.usage) && !_hasPrevTelemetry) {
		return true;
	}
	if (_powerEnergyHandle && !_hasPrevEnergy) {
		return true;
	}
	if (_engineHandle && !_hasPrevEngine) {
		return true;
	}
	return false;
}

void IgclTelemetryProvider::Sample(GpuTelemetrySample& inOutSample) noexcept {
	if (!_device) return;

	// Path A: ctlPowerTelemetryGet (PresentMon single-call snapshot)
	if (_telemetrySupported) {
		IgclAbi::PowerTelemetry t{};
		if (_QueryPowerTelemetry(t)) {
			if (!inOutSample.temperatureC.has_value()) {
				if (const auto temp = ReadIgclTelemetryNumeric(t.gpuCurrentTemperature);
					temp && IsValidTempC(*temp)) {
					inOutSample.temperatureC = static_cast<float>(*temp);
					inOutSample.temperatureSource = TelemetrySource::Igcl;
				}
			}

			const auto curTs = ReadIgclTelemetryNumeric(t.timeStamp);
			const auto curTotalE = ReadIgclTelemetryNumeric(t.totalCardEnergyCounter);
			const auto curGpuE = ReadIgclTelemetryNumeric(t.gpuEnergyCounter);
			const auto curGlobalAct = ReadIgclTelemetryNumeric(t.globalActivityCounter);
			const auto curRenderAct = ReadIgclTelemetryNumeric(t.renderComputeActivityCounter);

			// Instantaneous power/percent if a driver ever reports direct units.
			if (!inOutSample.powerWatts.has_value()) {
				if (curTotalE && (t.totalCardEnergyCounter.units == IgclAbi::UNITS_POWER_WATTS ||
					t.totalCardEnergyCounter.units == IgclAbi::UNITS_POWER_MILLIWATTS)) {
					const double w = t.totalCardEnergyCounter.units == IgclAbi::UNITS_POWER_MILLIWATTS
						? (*curTotalE / 1000.0) : *curTotalE;
					if (IsValidWatts(w)) {
						inOutSample.powerWatts = static_cast<float>(w);
						inOutSample.powerSource = TelemetrySource::Igcl;
					}
				} else if (curGpuE && (t.gpuEnergyCounter.units == IgclAbi::UNITS_POWER_WATTS ||
					t.gpuEnergyCounter.units == IgclAbi::UNITS_POWER_MILLIWATTS)) {
					const double w = t.gpuEnergyCounter.units == IgclAbi::UNITS_POWER_MILLIWATTS
						? (*curGpuE / 1000.0) : *curGpuE;
					if (IsValidWatts(w)) {
						inOutSample.powerWatts = static_cast<float>(w);
						inOutSample.powerSource = TelemetrySource::Igcl;
					}
				}
			}

			if (!inOutSample.usagePercent.has_value()) {
				if (curGlobalAct && t.globalActivityCounter.units == IgclAbi::UNITS_PERCENT &&
					*curGlobalAct >= 0.0 && *curGlobalAct <= MAX_PLAUSIBLE_USAGE_PCT) {
					inOutSample.usagePercent = static_cast<float>(std::clamp(*curGlobalAct, 0.0, 100.0));
					inOutSample.usageSource = TelemetrySource::Igcl;
				} else if (curRenderAct && t.renderComputeActivityCounter.units == IgclAbi::UNITS_PERCENT &&
					*curRenderAct >= 0.0 && *curRenderAct <= MAX_PLAUSIBLE_USAGE_PCT) {
					inOutSample.usagePercent = static_cast<float>(std::clamp(*curRenderAct, 0.0, 100.0));
					inOutSample.usageSource = TelemetrySource::Igcl;
				}
			}

			if (curTs && _hasPrevTelemetry) {
				const double dt = *curTs - _prevTelemetryTs;
				if (dt >= MIN_DELTA_SEC && dt <= MAX_DELTA_SEC) {
					if (!inOutSample.powerWatts.has_value()) {
						// Prefer totalCardEnergyCounter; automatically fall back to gpuEnergyCounter
						// when totalCardEnergyCounter is unsupported or stuck at 0 (Battlemage quirk).
						std::optional<float> watts;
						if (curTotalE && _prevTotalEnergyJ &&
							t.totalCardEnergyCounter.units == IgclAbi::UNITS_ENERGY_JOULES) {
							watts = ComputeWattsFromEnergyDelta(*curTotalE - *_prevTotalEnergyJ, dt);
						}
						if (!watts.has_value() && curGpuE && _prevGpuEnergyJ &&
							t.gpuEnergyCounter.units == IgclAbi::UNITS_ENERGY_JOULES) {
							watts = ComputeWattsFromEnergyDelta(*curGpuE - *_prevGpuEnergyJ, dt);
						}
						if (watts) {
							inOutSample.powerWatts = *watts;
							inOutSample.powerSource = TelemetrySource::Igcl;
						}
					}

					if (!inOutSample.usagePercent.has_value()) {
						std::optional<double> pct;
						if (curGlobalAct && _prevGlobalActivityS &&
							t.globalActivityCounter.units == IgclAbi::UNITS_TIME_SECONDS &&
							*curGlobalAct >= *_prevGlobalActivityS) {
							pct = ((*curGlobalAct - *_prevGlobalActivityS) / dt) * 100.0;
						} else if (curRenderAct && _prevRenderActivityS &&
							t.renderComputeActivityCounter.units == IgclAbi::UNITS_TIME_SECONDS &&
							*curRenderAct >= *_prevRenderActivityS) {
							pct = ((*curRenderAct - *_prevRenderActivityS) / dt) * 100.0;
						}
						if (pct && std::isfinite(*pct) && *pct >= 0.0 && *pct <= MAX_PLAUSIBLE_USAGE_PCT) {
							inOutSample.usagePercent = static_cast<float>(std::clamp(*pct, 0.0, 100.0));
							inOutSample.usageSource = TelemetrySource::Igcl;
						}
					}
				}
			}

			if (curTs) {
				_prevTelemetryTs = *curTs;
				_prevTotalEnergyJ = curTotalE;
				_prevGpuEnergyJ = curGpuE;
				_prevGlobalActivityS = curGlobalAct;
				_prevRenderActivityS = curRenderAct;
				_hasPrevTelemetry = true;
			}
		}
	}

	// Path B: Domain enumeration fallback (energy uJ/us, sustained power limit mW->W, engine activity, temp)
	if (!inOutSample.powerWatts.has_value() && _powerEnergyHandle && _ops.powerGetEnergyCounter) {
		IgclAbi::PowerEnergyCounter cur{};
		cur.size = sizeof(cur);
		cur.version = 0;
		if (_ops.powerGetEnergyCounter(_powerEnergyHandle, &cur) == IgclAbi::RESULT_SUCCESS) {
			if (_hasPrevEnergy) {
				if (const auto watts = ComputeWattsFromMicroEnergyDelta(
					cur.energy, _prevEnergy.energy, cur.timestamp, _prevEnergy.timestamp)) {
					inOutSample.powerWatts = *watts;
					inOutSample.powerSource = TelemetrySource::Igcl;
				}
			}
			_prevEnergy = cur;
			_hasPrevEnergy = true;
		}
	}

	if (inOutSample.powerWatts.has_value() && !inOutSample.powerLimitWatts.has_value()) {
		if (_powerLimitHandle && _ops.powerGetLimits) {
			IgclAbi::PowerLimits lim{};
			lim.size = sizeof(lim);
			lim.version = 0;
			if (_ops.powerGetLimits(_powerLimitHandle, &lim) == IgclAbi::RESULT_SUCCESS &&
				lim.sustainedPowerLimit.power > 0) {
				const float limitW = static_cast<float>(lim.sustainedPowerLimit.power) / 1000.0f;
				if (IsValidPowerLimitWatts(limitW)) {
					_cachedPowerLimitWatts = limitW;
				}
			}
		}
		if (_cachedPowerLimitWatts) {
			inOutSample.powerLimitWatts = _cachedPowerLimitWatts;
		}
	}

	if (!inOutSample.usagePercent.has_value() && _engineHandle && _ops.engineGetActivity) {
		IgclAbi::EngineStats cur{};
		cur.size = sizeof(cur);
		cur.version = 0;
		if (_ops.engineGetActivity(_engineHandle, &cur) == IgclAbi::RESULT_SUCCESS) {
			if (_hasPrevEngine) {
				const uint64_t deltaTimeUs = ComputeUnsignedDeltaU64(cur.timestamp, _prevEngine.timestamp);
				if (deltaTimeUs >= MIN_DELTA_US && deltaTimeUs <= MAX_DELTA_US) {
					const uint64_t deltaActiveUs = ComputeUnsignedDeltaU64(cur.activeTime, _prevEngine.activeTime);
					const double pct = (static_cast<double>(deltaActiveUs) / static_cast<double>(deltaTimeUs)) * 100.0;
					if (std::isfinite(pct) && pct >= 0.0 && pct <= MAX_PLAUSIBLE_USAGE_PCT) {
						inOutSample.usagePercent = static_cast<float>(std::clamp(pct, 0.0, 100.0));
						inOutSample.usageSource = TelemetrySource::Igcl;
					}
				}
			}
			_prevEngine = cur;
			_hasPrevEngine = true;
		}
	}

	if (!inOutSample.temperatureC.has_value() && _tempHandle && _ops.temperatureGetState) {
		double tempC = 0.0;
		if (_ops.temperatureGetState(_tempHandle, &tempC) == IgclAbi::RESULT_SUCCESS && IsValidTempC(tempC)) {
			inOutSample.temperatureC = static_cast<float>(tempC);
			inOutSample.temperatureSource = TelemetrySource::Igcl;
		}
	}
}

// -----------------------------------------------------------------------------
// TelemetryAggregator & TelemetryWakeController
// -----------------------------------------------------------------------------
TelemetryAggregator::TelemetryAggregator(
	std::unique_ptr<IGpuTelemetryProvider> primary,
	std::unique_ptr<IGpuTelemetryProvider> fallback
) noexcept
	: _primary(std::move(primary)), _fallback(std::move(fallback)) {}

bool TelemetryAggregator::Initialize(const AdapterIdentity& id) noexcept {
	_primaryReady = _primary ? _primary->Initialize(id) : false;
	_fallbackReady = _fallback ? _fallback->Initialize(id) : false;
	return _primaryReady || _fallbackReady;
}

void TelemetryAggregator::SetActive(bool active) noexcept {
	if (_primaryReady && _primary) {
		_primary->SetActive(active);
	}
	if (_fallbackReady && _fallback) {
		_fallback->SetActive(active);
	}
}

bool TelemetryAggregator::NeedsBaselinePriming() const noexcept {
	if (_primaryReady && _primary && _primary->NeedsBaselinePriming()) {
		return true;
	}
	if (_fallbackReady && _fallback && _fallback->NeedsBaselinePriming()) {
		// Only wait on fallback priming if primary does not already supply usage.
		const bool primaryProvidesUsage = _primaryReady && _primary && _primary->Capabilities().usage;
		if (!primaryProvidesUsage) {
			return true;
		}
	}
	return false;
}

GpuTelemetrySample TelemetryAggregator::Sample() noexcept {
	GpuTelemetrySample sample{};
	if (_primaryReady && _primary) {
		_primary->Sample(sample);
	}
	if (_fallbackReady && _fallback) {
		_fallback->Sample(sample);
	}
	if (sample.powerWatts.has_value() &&
		sample.powerLimitWatts.has_value() &&
		*sample.powerLimitWatts > 0.0f &&
		!sample.powerPercent.has_value()) {
		sample.powerPercent = std::clamp(
			(*sample.powerWatts) * 100.0f / (*sample.powerLimitWatts), 0.0f, 150.0f);
	}
	return sample;
}

TelemetrySource TelemetryAggregator::PrimarySource() const noexcept {
	return (_primaryReady && _primary) ? _primary->Source() : TelemetrySource::None;
}

TelemetrySource TelemetryAggregator::FallbackSource() const noexcept {
	return (_fallbackReady && _fallback) ? _fallback->Source() : TelemetrySource::None;
}

ProviderCapabilities TelemetryAggregator::CombinedCapabilities() const noexcept {
	ProviderCapabilities combined{};
	if (_primaryReady && _primary) {
		const ProviderCapabilities p = _primary->Capabilities();
		combined.usage |= p.usage;
		combined.temperature |= p.temperature;
		combined.power |= p.power;
		combined.powerLimit |= p.powerLimit;
	}
	if (_fallbackReady && _fallback) {
		const ProviderCapabilities f = _fallback->Capabilities();
		combined.usage |= f.usage;
		combined.temperature |= f.temperature;
		combined.power |= f.power;
		combined.powerLimit |= f.powerLimit;
	}
	return combined;
}

void TelemetryWakeController::OnDeactivated() noexcept {
	// Preserve `_current` across sleep/wake so the short baseline priming window
	// never flickers "--", while re-arming the one-shot priming budget for next wake.
	_primedThisActivation = false;
}

bool TelemetryWakeController::ConsumePrimingBudget(bool providerNeedsPriming) noexcept {
	if (!providerNeedsPriming || _primedThisActivation) {
		return false;
	}
	_primedThisActivation = true;
	return true;
}

TelemetrySnapshotValues TelemetryWakeController::MergeSample(
	const GpuTelemetrySample& sample,
	bool wasPrimingBaseline
) noexcept {
	TelemetrySnapshotValues next{};
	if (wasPrimingBaseline && _current.valid) {
		// Keep prior valid fields that are waiting for their second delta sample,
		// while immediately applying any freshly sampled instantaneous metrics.
		next.usagePercent = sample.usagePercent.has_value() ? sample.usagePercent : _current.usagePercent;
		next.temperatureC = sample.temperatureC.has_value() ? sample.temperatureC : _current.temperatureC;
		if (sample.powerWatts.has_value()) {
			next.powerWatts = sample.powerWatts;
			next.powerLimitWatts = sample.powerLimitWatts;
			next.powerPercent = sample.powerPercent;
		} else {
			next.powerWatts = _current.powerWatts;
			next.powerLimitWatts = _current.powerLimitWatts;
			next.powerPercent = _current.powerPercent;
		}
	} else {
		next.usagePercent = sample.usagePercent;
		next.temperatureC = sample.temperatureC;
		next.powerWatts = sample.powerWatts;
		next.powerLimitWatts = sample.powerLimitWatts;
		next.powerPercent = sample.powerPercent;
	}

	next.valid = next.usagePercent.has_value() ||
		next.temperatureC.has_value() ||
		next.powerPercent.has_value() ||
		next.powerWatts.has_value();

	_current = next;
	return next;
}

std::chrono::milliseconds TelemetryWakeController::ComputeNextDelay(
	bool wasPrimingBaseline,
	std::chrono::milliseconds pollInterval
) const noexcept {
	if (wasPrimingBaseline) {
		return std::min(WARMUP_INTERVAL, pollInterval);
	}
	return pollInterval;
}

TelemetryAggregator CreateDefaultTelemetryAggregator(const AdapterIdentity& id) noexcept {
	std::unique_ptr<IGpuTelemetryProvider> primary;
	if (id.vendorId == VENDOR_NVIDIA) {
		primary = std::make_unique<NvmlTelemetryProvider>();
	} else if (id.vendorId == VENDOR_AMD) {
		primary = CreateAdlxTelemetryProvider();
	} else if (id.vendorId == VENDOR_INTEL) {
		primary = std::make_unique<IgclTelemetryProvider>();
	}
	auto fallback = std::make_unique<D3dkmtTelemetryProvider>();
	return TelemetryAggregator(std::move(primary), std::move(fallback));
}

} // namespace Magpie
