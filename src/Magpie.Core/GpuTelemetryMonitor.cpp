#include "pch.h"
#include "GpuTelemetryMonitor.h"
#include "GpuTelemetryProviders.h"
#include "Logger.h"

#include <algorithm>
#include <chrono>

namespace Magpie {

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
	AdapterIdentity identity{};
	identity.luid = _adapterLuid;
	identity.vendorId = _vendorId;
	identity.deviceId = _deviceId;
	identity.description = _adapterDescription;
	identity.pciBdf = QueryAdapterPciBdf(_adapterLuid, CreateSystemD3dkmtOps());

	TelemetryAggregator aggregator = CreateDefaultTelemetryAggregator(identity);
	aggregator.Initialize(identity);

	const ProviderCapabilities caps = aggregator.CombinedCapabilities();
	const std::string bdfText = identity.pciBdf
		? fmt::format("{}:{}.{}", identity.pciBdf->bus, identity.pciBdf->device, identity.pciBdf->function)
		: std::string("N/A");
	Logger::Get().Info(fmt::format(
		"GpuTelemetry initialized: LUID={:08X}:{:08X} Vendor=0x{:04X} Device=0x{:04X} BDF={} Primary={} Fallback={} Caps=[usage={} temp={} power={} limit={}]",
		static_cast<uint32_t>(identity.luid.HighPart),
		identity.luid.LowPart,
		identity.vendorId,
		identity.deviceId,
		bdfText,
		TelemetrySourceName(aggregator.PrimarySource()),
		TelemetrySourceName(aggregator.FallbackSource()),
		caps.usage ? 1 : 0,
		caps.temperature ? 1 : 0,
		caps.power ? 1 : 0,
		caps.powerLimit ? 1 : 0));

	TelemetryWakeController wakeController;
	bool providerActive = false;

	while (true) {
		std::chrono::milliseconds interval{ 500 };
		{
			std::unique_lock lock(_workerMutex);
			_workerCv.wait(lock, [this] { return _stopping || _active; });
			if (_stopping) break;
			interval = _pollInterval;
		}

		if (!providerActive) {
			aggregator.SetActive(true);
			providerActive = true;
		}

		const bool wasPriming = wakeController.ConsumePrimingBudget(aggregator.NeedsBaselinePriming());
		const GpuTelemetrySample sample = aggregator.Sample();
		const TelemetrySnapshotValues merged = wakeController.MergeSample(sample, wasPriming);

		{
			GpuTelemetrySnapshot snap{};
			snap.usagePercent = merged.usagePercent;
			snap.temperatureC = merged.temperatureC;
			snap.powerPercent = merged.powerPercent;
			snap.powerWatts = merged.powerWatts;
			snap.powerLimitWatts = merged.powerLimitWatts;
			snap.valid = merged.valid;
			auto lock = _snapshotLock.lock_exclusive();
			_snapshot = snap;
		}

		const std::chrono::milliseconds waitDuration = wakeController.ComputeNextDelay(wasPriming, interval);

		std::unique_lock lock(_workerMutex);
		const auto startWait = std::chrono::steady_clock::now();
		while (!_stopping && _active) {
			const auto target = startWait + (wasPriming
				? std::min(waitDuration, _pollInterval)
				: _pollInterval);
			if (_workerCv.wait_until(lock, target) == std::cv_status::timeout) {
				break;
			}
		}
		if (_stopping) break;
		if (!_active && providerActive) {
			lock.unlock();
			aggregator.SetActive(false);
			wakeController.OnDeactivated();
			providerActive = false;
		}
	}

	if (providerActive) {
		aggregator.SetActive(false);
	}
}

}
