#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Magpie {

// Forward declaration matching GpuTelemetryMonitor.h without pulling in WIL/DXGI headers.
struct GpuTelemetrySnapshot;

struct PciBdf {
	uint32_t bus = 0;
	uint32_t device = 0;
	uint32_t function = 0;

	bool operator==(const PciBdf&) const noexcept = default;
};

struct AdapterIdentity {
	LUID luid{};
	uint32_t vendorId = 0;
	uint32_t deviceId = 0;
	std::optional<PciBdf> pciBdf;
	std::wstring description;
};

enum class TelemetrySource : uint8_t {
	None = 0,
	Nvml,
	Adlx,
	Igcl,
	D3dkmt
};

inline const char* TelemetrySourceName(TelemetrySource source) noexcept {
	switch (source) {
	case TelemetrySource::Nvml: return "NVML";
	case TelemetrySource::Adlx: return "ADLX";
	case TelemetrySource::Igcl: return "IGCL";
	case TelemetrySource::D3dkmt: return "D3DKMT";
	default: return "None";
	}
}

struct ProviderCapabilities {
	bool usage = false;
	bool temperature = false;
	bool power = false;
	bool powerLimit = false;
};

struct GpuTelemetrySample {
	std::optional<float> usagePercent;     // [0, 100]
	std::optional<float> temperatureC;     // (0, 150)
	std::optional<float> powerWatts;       // (0, 1500)
	std::optional<float> powerLimitWatts;  // (0, 1500)
	std::optional<float> powerPercent;     // Derived from powerWatts / powerLimitWatts [0, 150]
	TelemetrySource usageSource = TelemetrySource::None;
	TelemetrySource temperatureSource = TelemetrySource::None;
	TelemetrySource powerSource = TelemetrySource::None;
};

class IGpuTelemetryProvider {
public:
	virtual ~IGpuTelemetryProvider() = default;
	virtual TelemetrySource Source() const noexcept = 0;
	virtual bool Initialize(const AdapterIdentity& id) noexcept = 0;
	virtual ProviderCapabilities Capabilities() const noexcept { return {}; }
	virtual void SetActive(bool active) noexcept { (void)active; }
	virtual bool NeedsBaselinePriming() const noexcept { return false; }
	virtual void Sample(GpuTelemetrySample& inOutSample) noexcept = 0;
};

// -----------------------------------------------------------------------------
// Compile-time Windows SDK D3DKMT ABI invariants
// -----------------------------------------------------------------------------
static_assert(D3DKMT_QUERYSTATISTICS_ADAPTER == 0);
static_assert(D3DKMT_QUERYSTATISTICS_NODE == 5);
#if defined(_AMD64_)
static_assert(sizeof(D3DKMT_QUERYSTATISTICS) == 0x328);
static_assert(offsetof(D3DKMT_QUERYSTATISTICS, QueryNode) == 0x320);
#endif

// -----------------------------------------------------------------------------
// Minimal NVML C-ABI declarations (dynamically loaded from nvml.dll)
// -----------------------------------------------------------------------------
namespace NvmlAbi {

using ReturnCode = int;
constexpr ReturnCode SUCCESS = 0;
constexpr unsigned int TEMPERATURE_GPU = 0;
constexpr size_t PCI_BUS_ID_LEGACY_SIZE = 16;
constexpr size_t PCI_BUS_ID_SIZE = 32;

struct DeviceOpaque;
using DeviceHandle = DeviceOpaque*;

struct Utilization {
	unsigned int gpu;
	unsigned int memory;
};

struct PciInfo {
	char busIdLegacy[PCI_BUS_ID_LEGACY_SIZE];
	unsigned int domain;
	unsigned int bus;
	unsigned int device;
	unsigned int pciDeviceId;
	unsigned int pciSubSystemId;
	char busId[PCI_BUS_ID_SIZE];
};

static_assert(sizeof(Utilization) == 8);
static_assert(sizeof(PciInfo) == 68);
static_assert(offsetof(PciInfo, domain) == 16);
static_assert(offsetof(PciInfo, bus) == 20);
static_assert(offsetof(PciInfo, device) == 24);
static_assert(offsetof(PciInfo, busId) == 36);

using PfnInitV2 = ReturnCode(*)();
using PfnShutdown = ReturnCode(*)();
using PfnDeviceGetCountV2 = ReturnCode(*)(unsigned int*);
using PfnDeviceGetHandleByIndexV2 = ReturnCode(*)(unsigned int, DeviceHandle*);
using PfnDeviceGetPciInfoV3 = ReturnCode(*)(DeviceHandle, PciInfo*);
using PfnDeviceGetName = ReturnCode(*)(DeviceHandle, char*, unsigned int);
using PfnDeviceGetUtilizationRates = ReturnCode(*)(DeviceHandle, Utilization*);
using PfnDeviceGetTemperature = ReturnCode(*)(DeviceHandle, unsigned int, unsigned int*);
using PfnDeviceGetPowerUsage = ReturnCode(*)(DeviceHandle, unsigned int*);
using PfnDeviceGetEnforcedPowerLimit = ReturnCode(*)(DeviceHandle, unsigned int*);
using PfnDeviceGetPowerManagementLimit = ReturnCode(*)(DeviceHandle, unsigned int*);

} // namespace NvmlAbi

// -----------------------------------------------------------------------------
// Clean-room minimal Intel IGCL C-ABI declarations (dynamically loaded from
// ControlLib.dll). No proprietary Intel SLA header is vendored in this GPLv3 repo.
// Struct layouts and offsets are locked by static_asserts below.
// -----------------------------------------------------------------------------
namespace IgclAbi {

constexpr uint32_t MakeVersion(uint32_t major, uint32_t minor) noexcept {
	return (major << 16) | (minor & 0xFFFFu);
}

using Result = int32_t;
constexpr Result RESULT_SUCCESS = 0x00000000;
constexpr Result RESULT_ERROR_UNSUPPORTED_VERSION = 0x40000009;
constexpr Result RESULT_ERROR_UNSUPPORTED_FEATURE = 0x4000000A;
constexpr Result RESULT_ERROR_INVALID_SIZE = 0x4000000F;
constexpr Result RESULT_ERROR_UNSUPPORTED_SIZE = 0x40000010;

constexpr uint32_t INIT_FLAG_USE_LEVEL_ZERO = 1u << 0;

constexpr uint32_t DEVICE_TYPE_GRAPHICS = 1;

constexpr uint32_t UNITS_POWER_WATTS = 4;
constexpr uint32_t UNITS_TEMPERATURE_CELSIUS = 5;
constexpr uint32_t UNITS_ENERGY_JOULES = 6;
constexpr uint32_t UNITS_TIME_SECONDS = 7;
constexpr uint32_t UNITS_POWER_MILLIWATTS = 10;
constexpr uint32_t UNITS_PERCENT = 11;

constexpr uint32_t DATA_TYPE_INT8 = 0;
constexpr uint32_t DATA_TYPE_UINT8 = 1;
constexpr uint32_t DATA_TYPE_INT16 = 2;
constexpr uint32_t DATA_TYPE_UINT16 = 3;
constexpr uint32_t DATA_TYPE_INT32 = 4;
constexpr uint32_t DATA_TYPE_UINT32 = 5;
constexpr uint32_t DATA_TYPE_INT64 = 6;
constexpr uint32_t DATA_TYPE_UINT64 = 7;
constexpr uint32_t DATA_TYPE_FLOAT = 8;
constexpr uint32_t DATA_TYPE_DOUBLE = 9;

constexpr uint32_t ENGINE_GROUP_GT = 0;
constexpr uint32_t ENGINE_GROUP_RENDER = 1;
constexpr uint32_t ENGINE_GROUP_MEDIA = 2;

constexpr uint32_t TEMP_SENSOR_GLOBAL = 0;
constexpr uint32_t TEMP_SENSOR_GPU = 1;
constexpr uint32_t TEMP_SENSOR_MEMORY = 2;

constexpr size_t MAX_DEVICE_NAME_LEN = 100;
constexpr size_t MAX_RESERVED_SIZE = 108;
constexpr size_t PSU_COUNT = 5;
constexpr size_t FAN_COUNT = 5;

struct ApiOpaque;
struct DeviceAdapterOpaque;
struct PowerOpaque;
struct EngineOpaque;
struct TempOpaque;

using ApiHandle = ApiOpaque*;
using DeviceAdapterHandle = DeviceAdapterOpaque*;
using PowerHandle = PowerOpaque*;
using EngineHandle = EngineOpaque*;
using TempHandle = TempOpaque*;

struct ApplicationId {
	uint32_t data1;
	uint16_t data2;
	uint16_t data3;
	uint8_t data4[8];
};

struct InitArgs {
	uint32_t size;
	uint8_t version;
	uint32_t appVersion;
	uint32_t flags;
	uint32_t supportedVersion;
	ApplicationId applicationUid;
};

struct FirmwareVersion {
	uint64_t majorVersion;
	uint64_t minorVersion;
	uint64_t buildNumber;
};

struct AdapterBdf {
	uint8_t bus;
	uint8_t device;
	uint8_t function;
};

struct DeviceAdapterProperties {
	uint32_t size;
	uint8_t version;
	void* pDeviceId;
	uint32_t deviceIdSize;
	uint32_t deviceType;
	uint32_t supportedSubfunctionFlags;
	uint64_t driverVersion;
	FirmwareVersion firmwareVersion;
	uint32_t pciVendorId;
	uint32_t pciDeviceId;
	uint32_t revId;
	uint32_t numEusPerSubSlice;
	uint32_t numSubSlicesPerSlice;
	uint32_t numSlices;
	char name[MAX_DEVICE_NAME_LEN];
	uint32_t graphicsAdapterProperties;
	uint32_t frequency;
	uint16_t pciSubsysId;
	uint16_t pciSubsysVendorId;
	AdapterBdf adapterBdf;
	uint32_t numXeCores;
	char reserved[MAX_RESERVED_SIZE];
};

union DataValue {
	int8_t data8;
	uint8_t datau8;
	int16_t data16;
	uint16_t datau16;
	int32_t data32;
	uint32_t datau32;
	int64_t data64;
	uint64_t datau64;
	float datafloat;
	double datadouble;
};

struct TelemetryItem {
	bool bSupported;
	uint32_t units;
	uint32_t type;
	DataValue value;
};

struct PsuInfo {
	bool bSupported;
	uint32_t psuType;
	TelemetryItem energyCounter;
	TelemetryItem voltage;
};

struct PowerTelemetry {
	uint32_t size;
	uint8_t version;
	TelemetryItem timeStamp;
	TelemetryItem gpuEnergyCounter;
	TelemetryItem gpuVoltage;
	TelemetryItem gpuCurrentClockFrequency;
	TelemetryItem gpuCurrentTemperature;
	TelemetryItem globalActivityCounter;
	TelemetryItem renderComputeActivityCounter;
	TelemetryItem mediaActivityCounter;
	bool gpuPowerLimited;
	bool gpuTemperatureLimited;
	bool gpuCurrentLimited;
	bool gpuVoltageLimited;
	bool gpuUtilizationLimited;
	TelemetryItem vramEnergyCounter;
	TelemetryItem vramVoltage;
	TelemetryItem vramCurrentClockFrequency;
	TelemetryItem vramCurrentEffectiveFrequency;
	TelemetryItem vramReadBandwidthCounter;
	TelemetryItem vramWriteBandwidthCounter;
	TelemetryItem vramCurrentTemperature;
	bool vramPowerLimited;
	bool vramTemperatureLimited;
	bool vramCurrentLimited;
	bool vramVoltageLimited;
	bool vramUtilizationLimited;
	TelemetryItem totalCardEnergyCounter;
	PsuInfo psu[PSU_COUNT];
	TelemetryItem fanSpeed[FAN_COUNT];
	// Version > 0 extension fields:
	TelemetryItem gpuVrTemp;
	TelemetryItem vramVrTemp;
	TelemetryItem saVrTemp;
	TelemetryItem gpuEffectiveClock;
	TelemetryItem gpuOverVoltagePercent;
	TelemetryItem gpuPowerPercent;
	TelemetryItem gpuTemperaturePercent;
	TelemetryItem vramReadBandwidth;
	TelemetryItem vramWriteBandwidth;
};

struct PowerProperties {
	uint32_t size;
	uint8_t version;
	bool canControl;
	int32_t defaultLimit; // milliwatts, -1 if unknown
	int32_t minLimit;
	int32_t maxLimit;
};

struct PowerEnergyCounter {
	uint32_t size;
	uint8_t version;
	uint64_t energy;    // microjoules
	uint64_t timestamp; // microseconds
};

struct PowerSustainedLimit {
	bool enabled;
	int32_t power;    // milliwatts
	int32_t interval; // milliseconds
};

struct PowerBurstLimit {
	bool enabled;
	int32_t power; // milliwatts
};

struct PowerPeakLimit {
	int32_t powerAC; // milliwatts
	int32_t powerDC; // milliwatts
};

struct PowerLimits {
	uint32_t size;
	uint8_t version;
	PowerSustainedLimit sustainedPowerLimit;
	PowerBurstLimit burstPowerLimit;
	PowerPeakLimit peakPowerLimits;
};

struct EngineProperties {
	uint32_t size;
	uint8_t version;
	uint32_t type;
};

struct EngineStats {
	uint32_t size;
	uint8_t version;
	uint64_t activeTime; // microseconds
	uint64_t timestamp;  // microseconds
};

struct TempProperties {
	uint32_t size;
	uint8_t version;
	uint32_t type;
	double maxTemperature;
};

static_assert(sizeof(ApplicationId) == 16);
static_assert(sizeof(InitArgs) == 36);
static_assert(offsetof(InitArgs, appVersion) == 8);
static_assert(offsetof(InitArgs, flags) == 12);
static_assert(offsetof(InitArgs, supportedVersion) == 16);
static_assert(offsetof(InitArgs, applicationUid) == 20);

static_assert(sizeof(FirmwareVersion) == 24);
static_assert(sizeof(AdapterBdf) == 3);
#if defined(_AMD64_)
static_assert(sizeof(DeviceAdapterProperties) == 320);
static_assert(offsetof(DeviceAdapterProperties, pDeviceId) == 8);
static_assert(offsetof(DeviceAdapterProperties, deviceIdSize) == 16);
static_assert(offsetof(DeviceAdapterProperties, deviceType) == 20);
static_assert(offsetof(DeviceAdapterProperties, pciVendorId) == 64);
static_assert(offsetof(DeviceAdapterProperties, pciDeviceId) == 68);
static_assert(offsetof(DeviceAdapterProperties, name) == 88);
static_assert(offsetof(DeviceAdapterProperties, adapterBdf) == 200);
static_assert(offsetof(DeviceAdapterProperties, numXeCores) == 204);
static_assert(offsetof(DeviceAdapterProperties, reserved) == 208);
#endif

static_assert(sizeof(DataValue) == 8);
static_assert(sizeof(TelemetryItem) == 24);
static_assert(offsetof(TelemetryItem, units) == 4);
static_assert(offsetof(TelemetryItem, type) == 8);
static_assert(offsetof(TelemetryItem, value) == 16);
static_assert(sizeof(PsuInfo) == 56);
static_assert(sizeof(PowerTelemetry) == 1024);
static_assert(offsetof(PowerTelemetry, timeStamp) == 8);
static_assert(offsetof(PowerTelemetry, gpuEnergyCounter) == 32);
static_assert(offsetof(PowerTelemetry, gpuCurrentTemperature) == 104);
static_assert(offsetof(PowerTelemetry, globalActivityCounter) == 128);
static_assert(offsetof(PowerTelemetry, renderComputeActivityCounter) == 152);
static_assert(offsetof(PowerTelemetry, vramEnergyCounter) == 208);
static_assert(offsetof(PowerTelemetry, totalCardEnergyCounter) == 384);
static_assert(offsetof(PowerTelemetry, psu) == 408);
static_assert(offsetof(PowerTelemetry, fanSpeed) == 688);
static_assert(offsetof(PowerTelemetry, gpuVrTemp) == 808);

constexpr uint32_t POWER_TELEMETRY_V0_SIZE = static_cast<uint32_t>(offsetof(PowerTelemetry, gpuVrTemp));

static_assert(sizeof(PowerProperties) == 20);
static_assert(offsetof(PowerProperties, canControl) == 5);
static_assert(offsetof(PowerProperties, defaultLimit) == 8);
static_assert(sizeof(PowerEnergyCounter) == 24);
static_assert(offsetof(PowerEnergyCounter, energy) == 8);
static_assert(offsetof(PowerEnergyCounter, timestamp) == 16);
static_assert(sizeof(PowerSustainedLimit) == 12);
static_assert(sizeof(PowerBurstLimit) == 8);
static_assert(sizeof(PowerPeakLimit) == 8);
static_assert(sizeof(PowerLimits) == 36);
static_assert(offsetof(PowerLimits, sustainedPowerLimit) == 8);
static_assert(offsetof(PowerLimits, burstPowerLimit) == 20);
static_assert(offsetof(PowerLimits, peakPowerLimits) == 28);
static_assert(sizeof(EngineProperties) == 12);
static_assert(offsetof(EngineProperties, type) == 8);
static_assert(sizeof(EngineStats) == 24);
static_assert(offsetof(EngineStats, activeTime) == 8);
static_assert(offsetof(EngineStats, timestamp) == 16);
static_assert(sizeof(TempProperties) == 24);
static_assert(offsetof(TempProperties, type) == 8);
static_assert(offsetof(TempProperties, maxTemperature) == 16);

using PfnInit = Result(__cdecl*)(InitArgs*, ApiHandle*);
using PfnClose = Result(__cdecl*)(ApiHandle);
using PfnEnumerateDevices = Result(__cdecl*)(ApiHandle, uint32_t*, DeviceAdapterHandle*);
using PfnGetDeviceProperties = Result(__cdecl*)(DeviceAdapterHandle, DeviceAdapterProperties*);
using PfnPowerTelemetryGet = Result(__cdecl*)(DeviceAdapterHandle, PowerTelemetry*);
using PfnEnumPowerDomains = Result(__cdecl*)(DeviceAdapterHandle, uint32_t*, PowerHandle*);
using PfnPowerGetProperties = Result(__cdecl*)(PowerHandle, PowerProperties*);
using PfnPowerGetEnergyCounter = Result(__cdecl*)(PowerHandle, PowerEnergyCounter*);
using PfnPowerGetLimits = Result(__cdecl*)(PowerHandle, PowerLimits*);
using PfnEnumEngineGroups = Result(__cdecl*)(DeviceAdapterHandle, uint32_t*, EngineHandle*);
using PfnEngineGetProperties = Result(__cdecl*)(EngineHandle, EngineProperties*);
using PfnEngineGetActivity = Result(__cdecl*)(EngineHandle, EngineStats*);
using PfnEnumTemperatureSensors = Result(__cdecl*)(DeviceAdapterHandle, uint32_t*, TempHandle*);
using PfnTemperatureGetProperties = Result(__cdecl*)(TempHandle, TempProperties*);
using PfnTemperatureGetState = Result(__cdecl*)(TempHandle, double*);

} // namespace IgclAbi

// -----------------------------------------------------------------------------
// Pure-logic helpers (shared across providers and unit tests)
// -----------------------------------------------------------------------------
HMODULE LoadSystemLibraryWithFallback(const wchar_t* dllName) noexcept;
std::string NormalizeGpuName(std::string_view input);
std::string WideToUtf8Simple(std::wstring_view input);
std::optional<uint32_t> ParsePciFunctionFromBusId(std::string_view busId) noexcept;
int32_t EncodeAdlxUniqueId(const PciBdf& bdf) noexcept;
bool IsEligibleD3dkmtEngine(DXGK_ENGINE_TYPE engineType, std::wstring_view friendlyName) noexcept;
uint64_t ComputeUnsignedDeltaU64(uint64_t current, uint64_t previous) noexcept;
std::optional<double> ReadIgclTelemetryNumeric(const IgclAbi::TelemetryItem& item) noexcept;
std::optional<float> ComputeWattsFromEnergyDelta(double deltaEnergyJoules, double deltaSeconds) noexcept;
std::optional<float> ComputeWattsFromMicroEnergyDelta(uint64_t curEnergyUj, uint64_t prevEnergyUj,
	uint64_t curTimeUs, uint64_t prevTimeUs) noexcept;
std::optional<float> ComputeUsageFromDelta100ns(uint64_t curTicks100ns, uint64_t prevTicks100ns,
	uint64_t elapsedTicks100ns) noexcept;

// -----------------------------------------------------------------------------
// Injectable backend operation tables for deterministic unit/mock testing
// -----------------------------------------------------------------------------
struct D3dkmtOps {
	std::function<NTSTATUS(D3DKMT_OPENADAPTERFROMLUID*)> openAdapterFromLuid;
	std::function<NTSTATUS(const D3DKMT_CLOSEADAPTER*)> closeAdapter;
	std::function<NTSTATUS(const D3DKMT_QUERYADAPTERINFO*)> queryAdapterInfo;
	std::function<NTSTATUS(D3DKMT_QUERYSTATISTICS*)> queryStatistics;
	std::function<int64_t()> clock100ns;
};

D3dkmtOps CreateSystemD3dkmtOps() noexcept;
std::optional<PciBdf> QueryAdapterPciBdf(LUID luid, const D3dkmtOps& ops) noexcept;

struct NvmlOps {
	NvmlAbi::PfnDeviceGetCountV2 getCount = nullptr;
	NvmlAbi::PfnDeviceGetHandleByIndexV2 getHandleByIndex = nullptr;
	NvmlAbi::PfnDeviceGetPciInfoV3 getPciInfo = nullptr;
	NvmlAbi::PfnDeviceGetName getName = nullptr;
	NvmlAbi::PfnDeviceGetUtilizationRates getUtil = nullptr;
	NvmlAbi::PfnDeviceGetTemperature getTemp = nullptr;
	NvmlAbi::PfnDeviceGetPowerUsage getPower = nullptr;
	NvmlAbi::PfnDeviceGetEnforcedPowerLimit getEnforcedLimit = nullptr;
	NvmlAbi::PfnDeviceGetPowerManagementLimit getMgmtLimit = nullptr;
};

struct IgclOps {
	IgclAbi::ApiHandle apiHandle = nullptr;
	IgclAbi::PfnEnumerateDevices enumerateDevices = nullptr;
	IgclAbi::PfnGetDeviceProperties getDeviceProperties = nullptr;
	IgclAbi::PfnPowerTelemetryGet powerTelemetryGet = nullptr;
	IgclAbi::PfnEnumPowerDomains enumPowerDomains = nullptr;
	IgclAbi::PfnPowerGetProperties powerGetProperties = nullptr;
	IgclAbi::PfnPowerGetEnergyCounter powerGetEnergyCounter = nullptr;
	IgclAbi::PfnPowerGetLimits powerGetLimits = nullptr;
	IgclAbi::PfnEnumEngineGroups enumEngineGroups = nullptr;
	IgclAbi::PfnEngineGetProperties engineGetProperties = nullptr;
	IgclAbi::PfnEngineGetActivity engineGetActivity = nullptr;
	IgclAbi::PfnEnumTemperatureSensors enumTemperatureSensors = nullptr;
	IgclAbi::PfnTemperatureGetProperties temperatureGetProperties = nullptr;
	IgclAbi::PfnTemperatureGetState temperatureGetState = nullptr;
};

// -----------------------------------------------------------------------------
// Concrete providers
// -----------------------------------------------------------------------------
class D3dkmtTelemetryProvider final : public IGpuTelemetryProvider {
public:
	explicit D3dkmtTelemetryProvider(D3dkmtOps ops = CreateSystemD3dkmtOps()) noexcept;
	~D3dkmtTelemetryProvider() noexcept override;

	TelemetrySource Source() const noexcept override { return TelemetrySource::D3dkmt; }
	bool Initialize(const AdapterIdentity& id) noexcept override;
	ProviderCapabilities Capabilities() const noexcept override { return _caps; }
	void SetActive(bool active) noexcept override;
	bool NeedsBaselinePriming() const noexcept override;
	void Sample(GpuTelemetrySample& inOutSample) noexcept override;

	size_t EligibleNodeCount() const noexcept { return _eligibleNodes.size(); }

private:
	D3dkmtOps _ops;
	LUID _luid{};
	D3DKMT_HANDLE _adapter = 0;
	UINT _nodeCount = 0;
	std::vector<UINT> _eligibleNodes;
	std::vector<uint64_t> _prevNodeRunningTime;
	int64_t _prevSample100ns = 0;
	bool _hasPrevSample = false;
	bool _perfDataSupported = true;
	ProviderCapabilities _caps{};
};

class NvmlTelemetryProvider final : public IGpuTelemetryProvider {
public:
	NvmlTelemetryProvider() noexcept = default;
	explicit NvmlTelemetryProvider(NvmlOps ops) noexcept;

	TelemetrySource Source() const noexcept override { return TelemetrySource::Nvml; }
	bool Initialize(const AdapterIdentity& id) noexcept override;
	ProviderCapabilities Capabilities() const noexcept override { return _caps; }
	void Sample(GpuTelemetrySample& inOutSample) noexcept override;

private:
	bool _useCustomOps = false;
	NvmlOps _ops{};
	NvmlAbi::DeviceHandle _device = nullptr;
	ProviderCapabilities _caps{};
};

class IgclTelemetryProvider final : public IGpuTelemetryProvider {
public:
	IgclTelemetryProvider() noexcept = default;
	explicit IgclTelemetryProvider(IgclOps ops) noexcept;

	TelemetrySource Source() const noexcept override { return TelemetrySource::Igcl; }
	bool Initialize(const AdapterIdentity& id) noexcept override;
	ProviderCapabilities Capabilities() const noexcept override { return _caps; }
	void SetActive(bool active) noexcept override;
	bool NeedsBaselinePriming() const noexcept override;
	void Sample(GpuTelemetrySample& inOutSample) noexcept override;

private:
	bool _QueryPowerTelemetry(IgclAbi::PowerTelemetry& out) noexcept;
	void _ProbePowerDomains() noexcept;
	void _ProbeEngineGroups() noexcept;
	void _ProbeTempSensors() noexcept;
	void _ResetBaselines() noexcept;

	bool _useCustomOps = false;
	IgclOps _ops{};
	IgclAbi::DeviceAdapterHandle _device = nullptr;
	bool _telemetrySupported = false;
	uint8_t _telemetryVersion = 1;
	uint32_t _telemetrySize = sizeof(IgclAbi::PowerTelemetry);

	bool _hasPrevTelemetry = false;
	double _prevTelemetryTs = 0.0;
	std::optional<double> _prevTotalEnergyJ;
	std::optional<double> _prevGpuEnergyJ;
	std::optional<double> _prevGlobalActivityS;
	std::optional<double> _prevRenderActivityS;

	IgclAbi::PowerHandle _powerEnergyHandle = nullptr;
	IgclAbi::PowerHandle _powerLimitHandle = nullptr;
	std::optional<float> _cachedPowerLimitWatts;
	bool _hasPrevEnergy = false;
	IgclAbi::PowerEnergyCounter _prevEnergy{};

	IgclAbi::EngineHandle _engineHandle = nullptr;
	bool _hasPrevEngine = false;
	IgclAbi::EngineStats _prevEngine{};

	IgclAbi::TempHandle _tempHandle = nullptr;
	ProviderCapabilities _caps{};
};

// Implemented in GpuTelemetryAdlxProvider.cpp so ADLX's global `using namespace adlx;`
// stays strictly isolated to a single translation unit.
std::unique_ptr<IGpuTelemetryProvider> CreateAdlxTelemetryProvider() noexcept;

// -----------------------------------------------------------------------------
// Layered aggregator + wake anti-flicker policy
// -----------------------------------------------------------------------------
class TelemetryAggregator {
public:
	TelemetryAggregator() noexcept = default;
	TelemetryAggregator(
		std::unique_ptr<IGpuTelemetryProvider> primary,
		std::unique_ptr<IGpuTelemetryProvider> fallback
	) noexcept;

	bool Initialize(const AdapterIdentity& id) noexcept;
	void SetActive(bool active) noexcept;
	bool NeedsBaselinePriming() const noexcept;
	GpuTelemetrySample Sample() noexcept;

	TelemetrySource PrimarySource() const noexcept;
	TelemetrySource FallbackSource() const noexcept;
	ProviderCapabilities CombinedCapabilities() const noexcept;

private:
	std::unique_ptr<IGpuTelemetryProvider> _primary;
	std::unique_ptr<IGpuTelemetryProvider> _fallback;
	bool _primaryReady = false;
	bool _fallbackReady = false;
};

// Converts GpuTelemetrySample into a publishable snapshot while preserving prior valid
// fields during short delta baseline priming so wake-up never flickers "--".
struct TelemetrySnapshotValues {
	std::optional<float> usagePercent;
	std::optional<float> temperatureC;
	std::optional<float> powerPercent;
	std::optional<float> powerWatts;
	std::optional<float> powerLimitWatts;
	bool valid = false;
};

class TelemetryWakeController {
public:
	static constexpr std::chrono::milliseconds WARMUP_INTERVAL{ 120 };

	void OnDeactivated() noexcept;
	bool ConsumePrimingBudget(bool providerNeedsPriming) noexcept;
	TelemetrySnapshotValues MergeSample(
		const GpuTelemetrySample& sample,
		bool wasPrimingBaseline
	) noexcept;
	std::chrono::milliseconds ComputeNextDelay(
		bool wasPrimingBaseline,
		std::chrono::milliseconds pollInterval
	) const noexcept;

	const TelemetrySnapshotValues& Current() const noexcept { return _current; }

private:
	TelemetrySnapshotValues _current{};
	bool _primedThisActivation = false;
};

// Factory selecting vendor primary provider (0x10DE -> NVML, 0x1002 -> ADLX, 0x8086 -> IGCL)
// paired with D3DKMT universal fallback.
TelemetryAggregator CreateDefaultTelemetryAggregator(const AdapterIdentity& id) noexcept;

} // namespace Magpie
