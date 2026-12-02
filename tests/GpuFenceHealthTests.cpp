#include <windows.h>
#include "GpuFenceWait.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <thread>

namespace {

struct MockFence {
	std::atomic<uint64_t> completed{ 0 };
	HRESULT registerResult = S_OK;
	uint32_t registrations = 0;

	uint64_t GetCompletedValue() const noexcept { return completed.load(std::memory_order_acquire); }
	HRESULT SetEventOnCompletion(uint64_t, HANDLE) noexcept {
		++registrations;
		return registerResult;
	}
};

void Require(bool cond, const char* msg) {
	if (!cond) throw std::runtime_error(msg);
}

}

int main() try {
	using namespace Magpie;

	// 1. Healthy device timeout -> TimedOutDeviceAlive (NOT DeviceLost)
	{
		HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		MockFence fence;
		const auto res = WaitForGpuFenceChecked(
			&fence, 5, evt, 25, []() noexcept -> HRESULT { return S_OK; });
		CloseHandle(evt);
		Require(res.status == FenceWaitStatus::TimedOutDeviceAlive, "Healthy timeout must be TimedOutDeviceAlive");
		Require(res.hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT), "Healthy timeout hr must be ERROR_TIMEOUT");
	}

	// 2. Timeout with device removed reason -> DeviceLost carrying real HRESULT
	{
		HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		MockFence fence;
		const auto res = WaitForGpuFenceChecked(
			&fence, 5, evt, 25, []() noexcept -> HRESULT { return DXGI_ERROR_DEVICE_HUNG; });
		CloseHandle(evt);
		Require(res.status == FenceWaitStatus::DeviceLost, "Hung device on timeout must be DeviceLost");
		Require(res.hr == DXGI_ERROR_DEVICE_HUNG, "Must preserve actual DXGI_ERROR_DEVICE_HUNG HRESULT");
	}

	// 3. UINT64_MAX sentinel -> immediate DeviceLost with actual device reason
	{
		HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		MockFence fence;
		fence.completed.store(UINT64_MAX);
		const auto res = WaitForGpuFenceChecked(
			&fence, 5, evt, 500, []() noexcept -> HRESULT { return DXGI_ERROR_DEVICE_RESET; });
		CloseHandle(evt);
		Require(res.status == FenceWaitStatus::DeviceLost && res.hr == DXGI_ERROR_DEVICE_RESET,
			"UINT64_MAX must report DeviceLost with real reason");
		Require(fence.registrations == 0, "Must not register event on removed device");
	}

	// 4. Abort event wakes wait immediately
	{
		HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		HANDLE abortEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		MockFence fence;
		std::thread aborter([abortEvt] {
			Sleep(15);
			SetEvent(abortEvt);
		});
		const ULONGLONG t0 = GetTickCount64();
		const auto res = WaitForGpuFenceChecked(
			&fence, 5, evt, 5000, []() noexcept -> HRESULT { return S_OK; }, abortEvt);
		const ULONGLONG elapsed = GetTickCount64() - t0;
		aborter.join();
		CloseHandle(abortEvt);
		CloseHandle(evt);
		Require(res.status == FenceWaitStatus::Aborted, "Abort event must return Aborted");
		Require(elapsed < 1000, "Abort event must wake promptly without waiting 5s");
	}

	// 5. Stale signal ignored while real completion arrives within budget
	{
		HANDLE evt = CreateEventW(nullptr, FALSE, TRUE, nullptr); // pre-signaled stale event!
		MockFence fence;
		std::thread completer([&fence, evt] {
			Sleep(20);
			fence.completed.store(5, std::memory_order_release);
			SetEvent(evt);
		});
		const auto res = WaitForGpuFenceChecked(
			&fence, 5, evt, 1000, []() noexcept -> HRESULT { return S_OK; });
		completer.join();
		CloseHandle(evt);
		Require(res.Completed(), "Must consume stale wake and observe real completion");
	}

	// 6. Registration error on healthy device -> WaitError; on lost device -> DeviceLost
	{
		HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		MockFence fence;
		fence.registerResult = E_OUTOFMEMORY;
		const auto r1 = WaitForGpuFenceChecked(&fence, 5, evt, 50, []() noexcept -> HRESULT { return S_OK; });
		Require(r1.status == FenceWaitStatus::WaitError && r1.hr == E_OUTOFMEMORY, "Healthy reg failure -> WaitError");
		const auto r2 = WaitForGpuFenceChecked(&fence, 5, evt, 50, []() noexcept -> HRESULT { return DXGI_ERROR_DEVICE_REMOVED; });
		Require(r2.status == FenceWaitStatus::DeviceLost && r2.hr == DXGI_ERROR_DEVICE_REMOVED, "Lost reg failure -> DeviceLost");
		CloseHandle(evt);
	}

	std::puts("PASS GpuFenceHealthTests: healthy timeout, hung device, UINT64_MAX, abort wake, stale signal, reg error.");
	return 0;
} catch (const std::exception& e) {
	std::fprintf(stderr, "FAIL GpuFenceHealthTests: %s\n", e.what());
	return 1;
}
