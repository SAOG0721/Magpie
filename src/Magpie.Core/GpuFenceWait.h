#pragma once
#include <cstdint>
#include <dxgi.h>

namespace Magpie {

// An event can also signal for an older timed-out registration on the same handle.
// Keep the original timeout and require the caller's actual fence value.
template<class Fence>
HRESULT WaitForGpuFence(Fence* fence, uint64_t value, HANDLE event, DWORD timeout) noexcept {
	const ULONGLONG started = GetTickCount64();
	DWORD remaining = timeout;
	for (;;) {
		const DWORD result = WaitForSingleObject(event, remaining);
		const DWORD waitError = result == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
		const uint64_t completed = fence->GetCompletedValue();
		if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
		if (completed >= value) return S_OK;
		if (result == WAIT_FAILED) return HRESULT_FROM_WIN32(waitError ? waitError : ERROR_GEN_FAILURE);
		if (result != WAIT_TIMEOUT && result != WAIT_OBJECT_0) return E_UNEXPECTED;
		if (timeout == INFINITE && result == WAIT_OBJECT_0) continue;
		const ULONGLONG elapsed = GetTickCount64() - started;
		if (result == WAIT_TIMEOUT || elapsed >= timeout) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
		remaining = timeout - static_cast<DWORD>(elapsed);
	}
}

enum class FenceWaitStatus : uint8_t {
	Completed,
	Aborted,
	TimedOutDeviceAlive,
	DeviceLost,
	WaitError
};

struct FenceWaitResult {
	FenceWaitStatus status = FenceWaitStatus::WaitError;
	HRESULT hr = E_FAIL;

	bool Completed() const noexcept { return status == FenceWaitStatus::Completed; }
	bool Aborted() const noexcept { return status == FenceWaitStatus::Aborted; }
	bool DeviceLost() const noexcept { return status == FenceWaitStatus::DeviceLost; }
};

// Unified D3D11/D3D12 fence wait that separates real device removal from
// transient GPU backpressure, consumes stale event signals, and optionally
// aborts immediately when abortEvent is signaled.
template<class Fence, class DeviceReasonFn>
FenceWaitResult WaitForGpuFenceChecked(
	Fence* fence,
	uint64_t value,
	HANDLE fenceEvent,
	DWORD timeoutMs,
	DeviceReasonFn&& checkDeviceRemovedReason,
	HANDLE abortEvent = nullptr
) noexcept {
	if (!fence) {
		return { FenceWaitStatus::WaitError, E_POINTER };
	}
	const uint64_t initial = fence->GetCompletedValue();
	if (initial == UINT64_MAX) {
		const HRESULT reason = checkDeviceRemovedReason();
		return { FenceWaitStatus::DeviceLost, FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED };
	}
	if (value == 0 || initial >= value) {
		return { FenceWaitStatus::Completed, S_OK };
	}
	if (abortEvent && WaitForSingleObject(abortEvent, 0) == WAIT_OBJECT_0) {
		return { FenceWaitStatus::Aborted, S_OK };
	}
	if (!fenceEvent) {
		return { FenceWaitStatus::WaitError, E_HANDLE };
	}
	const HRESULT regHr = fence->SetEventOnCompletion(value, fenceEvent);
	if (FAILED(regHr)) {
		const HRESULT reason = checkDeviceRemovedReason();
		if (FAILED(reason)) {
			return { FenceWaitStatus::DeviceLost, reason };
		}
		return { FenceWaitStatus::WaitError, regHr };
	}

	const ULONGLONG started = GetTickCount64();
	DWORD remaining = timeoutMs;
	for (;;) {
		DWORD waitResult = WAIT_FAILED;
		if (abortEvent) {
			HANDLE handles[2]{ fenceEvent, abortEvent };
			waitResult = WaitForMultipleObjects(2, handles, FALSE, remaining);
		} else {
			waitResult = WaitForSingleObject(fenceEvent, remaining);
		}
		const DWORD waitError = waitResult == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;

		const uint64_t completed = fence->GetCompletedValue();
		if (completed == UINT64_MAX) {
			const HRESULT reason = checkDeviceRemovedReason();
			return { FenceWaitStatus::DeviceLost, FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED };
		}
		if (completed >= value) {
			return { FenceWaitStatus::Completed, S_OK };
		}
		if (abortEvent && waitResult == WAIT_OBJECT_0 + 1) {
			return { FenceWaitStatus::Aborted, S_OK };
		}
		if (waitResult == WAIT_FAILED) {
			return { FenceWaitStatus::WaitError, HRESULT_FROM_WIN32(waitError ? waitError : ERROR_GEN_FAILURE) };
		}
		if (waitResult != WAIT_TIMEOUT && waitResult != WAIT_OBJECT_0) {
			return { FenceWaitStatus::WaitError, E_UNEXPECTED };
		}
		if (timeoutMs == INFINITE && waitResult == WAIT_OBJECT_0) {
			continue;
		}
		const ULONGLONG elapsed = GetTickCount64() - started;
		if (waitResult == WAIT_TIMEOUT || elapsed >= timeoutMs) {
			const HRESULT reason = checkDeviceRemovedReason();
			if (FAILED(reason)) {
				return { FenceWaitStatus::DeviceLost, reason };
			}
			return { FenceWaitStatus::TimedOutDeviceAlive, HRESULT_FROM_WIN32(ERROR_TIMEOUT) };
		}
		remaining = timeoutMs - static_cast<DWORD>(elapsed);
	}
}

}
