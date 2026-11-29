#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace Magpie {

struct GpuTelemetrySnapshot {
	std::optional<float> usagePercent;
	std::optional<float> temperatureC;
	std::optional<float> powerPercent;
	std::optional<float> powerWatts;
	std::optional<float> powerLimitWatts;
	bool valid = false;
};

// Lightweight, zero-stall GPU hardware monitor (usage %, temperature C, power %/W).
// Strictly matches the active rendering IDXGIAdapter4 (LUID / VendorId / Name)
// and polls every 500 ms on a dedicated background thread ONLY while active.
class GpuTelemetryMonitor {
public:
	GpuTelemetryMonitor() = default;
	~GpuTelemetryMonitor() noexcept;
	GpuTelemetryMonitor(const GpuTelemetryMonitor&) = delete;
	GpuTelemetryMonitor& operator=(const GpuTelemetryMonitor&) = delete;

	void Initialize(IDXGIAdapter4* adapter) noexcept;
	void SetActive(bool active) noexcept;
	void SetPollInterval(std::chrono::milliseconds interval) noexcept;
	GpuTelemetrySnapshot Snapshot() const noexcept;

private:
	struct Impl;
	void _WorkerProc() noexcept;
	void _SampleOnce(Impl& impl) noexcept;

	LUID _adapterLuid{};
	UINT _vendorId = 0;
	UINT _deviceId = 0;
	std::wstring _adapterDescription;
	bool _initialized = false;

	mutable wil::srwlock _snapshotLock;
	GpuTelemetrySnapshot _snapshot;

	std::mutex _workerMutex;
	std::condition_variable _workerCv;
	std::thread _workerThread;
	std::chrono::milliseconds _pollInterval{ 500 };
	bool _active = false;
	bool _stopping = false;
};

}
