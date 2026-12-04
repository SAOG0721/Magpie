#include "pch.h"
#include "XeSSFGWorker.h"

#ifdef MP_ENABLE_XESS_FRAME_GENERATION
#include "CommonSharedConstants.h"
#include "D3D12QueueHelper.h"
#include "FrameTrace.h"
#include "GpuFenceWait.h"
#include "Logger.h"
#include "XeSSFGPresenter.h"
#include <algorithm>
#include <cmath>

#ifdef MP_ENABLE_FRAME_TRACE
static HRESULT SafeGetMainFrameStatistics(IDXGISwapChain* sc, DXGI_FRAME_STATISTICS* stats) noexcept {
	if (!sc || !stats) return E_POINTER;
	__try {
		return sc->GetFrameStatistics(stats);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return static_cast<HRESULT>(0xE000C005L);
	}
}
#endif

namespace Magpie {

static bool XeFGSucceeded(xefg_swapchain_result_t result) noexcept {
	return result >= XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

static bool XeLLSucceeded(xell_result_t result) noexcept {
	return result == XELL_RESULT_SUCCESS;
}

static void LogXeFGResult(std::string_view operation, xefg_swapchain_result_t result) noexcept {
	if (result == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
		return;
	}
	const std::string message = fmt::format(
		"XeSSFG {} ({})", operation, static_cast<int32_t>(result));
	if (XeFGSucceeded(result)) {
		Logger::Get().Warn(message);
	} else {
		Logger::Get().Error(message);
	}
}

static void XeFGLogCallback(
	const char* message,
	xefg_swapchain_logging_level_t level,
	void*
) {
	if (!message) {
		return;
	}
	switch (level) {
	case XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR:
		Logger::Get().Error(fmt::format("XeSSFG SDK: {}", message));
		break;
	case XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING:
		Logger::Get().Warn(fmt::format("XeSSFG SDK: {}", message));
		break;
	default:
		break;
	}
}

static void SetIdentity(float (&matrix)[16]) noexcept {
	for (float& value : matrix) value = 0.0f;
	matrix[0] = 1.0f;
	matrix[5] = 1.0f;
	matrix[10] = 1.0f;
	matrix[15] = 1.0f;
}

XeSSFGWorker::PauseGuard::PauseGuard(XeSSFGWorker& worker) noexcept : _worker(worker) {
	std::unique_lock lock(_worker._mutex);
	_worker._pauseRequested.store(true, std::memory_order_release);
	_worker._pendingJob.reset();
	if (_worker._stopOrPauseEvent) {
		SetEvent(_worker._stopOrPauseEvent.get());
	}
	_worker._workerCv.notify_one();
	_worker._idleCv.wait(lock, [&] {
		return !_worker._presentThread.joinable() ||
			(_worker._workerPaused && !_worker._jobActive);
	});
}

XeSSFGWorker::PauseGuard::~PauseGuard() noexcept {
	std::lock_guard lock(_worker._mutex);
	_worker._pauseRequested.store(false, std::memory_order_release);
	if (!_worker._stopping.load(std::memory_order_acquire) && _worker._stopOrPauseEvent) {
		ResetEvent(_worker._stopOrPauseEvent.get());
	}
	_worker._workerCv.notify_one();
}

XeSSFGWorker::~XeSSFGWorker() noexcept {
	StopAndDrain();
	_ReleaseSizeDependentResources();
	_swapChain = nullptr;

	bool xefgDestroyed = true;
	if (_xefg) {
		const xefg_swapchain_result_t result = xefgSwapChainDestroy(_xefg);
		xefgDestroyed = XeFGSucceeded(result);
		if (!xefgDestroyed) {
			LogXeFGResult("context destruction failed", result);
		}
		_xefg = nullptr;
	}
	bool xellDestroyed = true;
	if (_xell) {
		const xell_result_t result = xellDestroyContext(_xell);
		xellDestroyed = XeLLSucceeded(result);
		if (!xellDestroyed) {
			Logger::Get().Error(fmt::format("Destroy XeSSFG XeLL context failed ({})",
				static_cast<int32_t>(result)));
		}
		_xell = nullptr;
	}
	if (_timestampReadback12 && _timestampMapped) {
		_timestampReadback12->Unmap(0, nullptr);
		_timestampMapped = nullptr;
	}
	_timestampReadback12 = nullptr;
	_timestampHeap12 = nullptr;
	_postCommandList12 = nullptr;
	_postAllocators12 = {};
	_commandList12 = nullptr;
	_allocators12 = {};
	_inputFence12 = nullptr;
	_fence12 = nullptr;
	_queue12 = nullptr;
	_device12 = nullptr;

	const bool stopped = _queueDrainedCleanly && xefgDestroyed && xellDestroyed;
	if (!_compatibility.Release(stopped)) {
		Logger::Get().Error(
			"XeSSFG context cleanup or patch restoration failed; further XeSSFG sessions require restarting Magpie");
	}
}

void XeSSFGWorker::_Fail(std::string_view context, HRESULT hr, bool deviceLost) noexcept {
	if (deviceLost) {
		_deviceLost.store(true, std::memory_order_release);
		_stateMachine.OnDeviceLost();
	}
	_UpdateFgSubFramesAtomic();
	{
		std::lock_guard lock(_mutex);
		_failure.Record(std::string(context), static_cast<uint32_t>(hr));
	}
	_fatal.store(true, std::memory_order_release);
	Logger::Get().ComError(context, hr);
	_PostFrontendWakeup();
}

void XeSSFGWorker::_PostFrontendWakeup() const noexcept {
	if (_hwndHost && !_stopping.load(std::memory_order_acquire)) {
		PostMessageW(_hwndHost, CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
	}
}

HRESULT XeSSFGWorker::CheckDevice12Health() const noexcept {
	return _device12 ? _device12->GetDeviceRemovedReason() : S_OK;
}

void XeSSFGWorker::_ResetSlotTracking() noexcept {
	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		_slotInUseByWorker[i].store(false, std::memory_order_release);
		_slotFenceValues[i].store(0, std::memory_order_release);
		_allocatorFenceValues[i] = 0;
		_slotHasTs[i] = 0;
	}
}

void XeSSFGWorker::_UpdateFgSubFramesAtomic() noexcept {
	_lastFgSubFrames.store(
		_stateMachine.IsFrameGenActive() ? _multiplier : 1u,
		std::memory_order_relaxed);
	_inIdlePassthrough.store(
		_stateMachine.State() == XeSSFGState::IdlePassthrough,
		std::memory_order_release);
}

XeSSFGWorker::WaitOutcome XeSSFGWorker::_WaitFenceAbortable(
	ID3D12Fence* fence,
	HANDLE fenceEvent,
	uint64_t targetValue,
	const char* operation,
	bool isIdleTransition
) noexcept {
	if (!fence || targetValue == 0) {
		return WaitOutcome::Ready;
	}
	static constexpr DWORD SLICE_MS = 1000;
	const auto checkDevice = [this]() noexcept -> HRESULT {
		return _device12 ? _device12->GetDeviceRemovedReason() : S_OK;
	};
	for (;;) {
		if (_stopping.load(std::memory_order_acquire) || _pauseRequested.load(std::memory_order_acquire)) {
			return WaitOutcome::Aborted;
		}
		const FenceWaitResult wait = WaitForGpuFenceChecked(
			fence, targetValue, fenceEvent, SLICE_MS, checkDevice, _stopOrPauseEvent.get());
		switch (wait.status) {
		case FenceWaitStatus::Completed: {
			const uint64_t progressToken =
				(_fence12 ? _fence12->GetCompletedValue() : 0) ^
				((_inputFence12 ? _inputFence12->GetCompletedValue() : 0) << 1);
			_stateMachine.OnProgressObserved(progressToken);
			return WaitOutcome::Ready;
		}
		case FenceWaitStatus::Aborted:
			return WaitOutcome::Aborted;
		case FenceWaitStatus::DeviceLost:
			_Fail(fmt::format("XeSSFG device lost during {}", operation), wait.hr, true);
			return WaitOutcome::Fatal;
		case FenceWaitStatus::WaitError:
			_Fail(fmt::format("XeSSFG fence wait error during {}", operation), wait.hr, false);
			return WaitOutcome::Fatal;
		case FenceWaitStatus::TimedOutDeviceAlive: {
			const uint64_t nowMs = GetTickCount64();
			const uint64_t doneCompleted = _fence12 ? _fence12->GetCompletedValue() : 0;
			const uint64_t inputCompleted = _inputFence12 ? _inputFence12->GetCompletedValue() : 0;
			const uint64_t progressToken = doneCompleted ^ (inputCompleted << 1);
			const XeSSFGStallAction action = _stateMachine.OnFenceWaitTimeout(
				nowMs, progressToken, isIdleTransition);
			if (action == XeSSFGStallAction::DeferSkip) {
				Logger::Get().Warn(fmt::format(
					"XeSSFG deferred {} because GPU is busy (device healthy)", operation));
				return WaitOutcome::Deferred;
			}
			if (action == XeSSFGStallAction::WarnAndRetry) {
				Logger::Get().Warn(fmt::format(
					"XeSSFG GPU backpressure during {} (device healthy; done={} input={} target={})",
					operation, doneCompleted, inputCompleted, targetValue));
			} else if (action == XeSSFGStallAction::EscalateWatchdogFatal) {
				_Fail(
					fmt::format("XeSSFG GPU watchdog 20s with zero progress during {}", operation),
					HRESULT_FROM_WIN32(ERROR_TIMEOUT),
					false);
				return WaitOutcome::Fatal;
			}
			break;
		}
		}
	}
}

XeSSFGWorker::WaitOutcome XeSSFGWorker::_DrainQueueAbortable(
	const char* operation,
	bool isIdleTransition
) noexcept {
	if (!_queue12 || !_fence12 || !_fenceEvent) {
		return WaitOutcome::Ready;
	}
	const uint64_t target = ++_fenceValue;
	const HRESULT hr = _queue12->Signal(_fence12.get(), target);
	if (FAILED(hr)) {
		const HRESULT reason = CheckDevice12Health();
		_Fail(fmt::format("XeSSFG queue Signal failed during {}", operation),
			FAILED(reason) ? reason : hr, FAILED(reason));
		return WaitOutcome::Fatal;
	}
	return _WaitFenceAbortable(_fence12.get(), _fenceEvent.get(), target, operation, isIdleTransition);
}

XeSSFGWorker::WaitOutcome XeSSFGWorker::_DrainQueueBounded(
	DWORD totalTimeoutMs,
	const char* operation
) noexcept {
	if (!_queue12 || !_fence12 || !_fenceEvent) {
		return WaitOutcome::Ready;
	}
	const uint64_t target = ++_fenceValue;
	const HRESULT hr = _queue12->Signal(_fence12.get(), target);
	if (FAILED(hr)) {
		const HRESULT reason = CheckDevice12Health();
		if (FAILED(reason)) {
			_deviceLost.store(true, std::memory_order_release);
		}
		Logger::Get().ComError(fmt::format("XeSSFG queue Signal failed during {}", operation),
			FAILED(reason) ? reason : hr);
		return WaitOutcome::Fatal;
	}
	const ULONGLONG started = GetTickCount64();
	const auto checkDevice = [this]() noexcept -> HRESULT {
		return _device12 ? _device12->GetDeviceRemovedReason() : S_OK;
	};
	while (true) {
		const ULONGLONG elapsed = GetTickCount64() - started;
		if (elapsed >= totalTimeoutMs) {
			Logger::Get().Warn(fmt::format(
				"XeSSFG bounded queue drain timed out after {} ms during {} (device healthy)",
				elapsed, operation));
			return WaitOutcome::Deferred;
		}
		const DWORD slice = static_cast<DWORD>(std::min<ULONGLONG>(1000, totalTimeoutMs - elapsed));
		const FenceWaitResult wait = WaitForGpuFenceChecked(
			_fence12.get(), target, _fenceEvent.get(), slice, checkDevice, nullptr);
		if (wait.status == FenceWaitStatus::Completed) {
			return WaitOutcome::Ready;
		}
		if (wait.status == FenceWaitStatus::DeviceLost) {
			_deviceLost.store(true, std::memory_order_release);
			Logger::Get().ComError(fmt::format("XeSSFG device lost during {}", operation), wait.hr);
			return WaitOutcome::Fatal;
		}
		if (wait.status == FenceWaitStatus::WaitError) {
			Logger::Get().ComError(fmt::format("XeSSFG fence wait error during {}", operation), wait.hr);
			return WaitOutcome::Fatal;
		}
	}
}

bool XeSSFGWorker::_CreateFlatResource(
	DXGI_FORMAT format,
	winrt::com_ptr<ID3D12Resource>& resource,
	UINT slotIndex,
	const float clearValue[4],
	D3D12_RESOURCE_BARRIER& barrier
) noexcept {
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = _width;
	desc.Height = _height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	HRESULT hr = _device12->CreateCommittedResource(
		&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
		IID_PPV_ARGS(resource.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG virtual input failed", hr);
		return false;
	}
	if (!_clearHeaps12.ClearTexture2DFloat(
		_device12.get(), _commandList12.get(), slotIndex,
		resource.get(), format, clearValue)) {
		return false;
	}
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {
		resource.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
	};
	return true;
}

bool XeSSFGWorker::_CreateSizeDependentResources(
	const std::array<HANDLE, BUFFER_COUNT>& colorHandles,
	const std::array<HANDLE, BUFFER_COUNT>& motionHandles
) noexcept {
	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		HRESULT hr = _device12->OpenSharedHandle(colorHandles[i], IID_PPV_ARGS(_color12[i].put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("Open XeSSFG shared output in D3D12 failed", hr);
			return false;
		}
		if (_externalMotionEnabled) {
			hr = _device12->OpenSharedHandle(motionHandles[i], IID_PPV_ARGS(_motion12[i].put()));
			if (FAILED(hr)) {
				Logger::Get().ComError("Open XeSSFG shared motion in D3D12 failed", hr);
				return false;
			}
		}
		hr = _swapChain->GetBuffer(i, IID_PPV_ARGS(_backBuffers[i].put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("Get XeSSFG back buffer failed", hr);
			return false;
		}
	}

	HRESULT hr = _clearHeaps12.Initialize(_device12.get(), 2);
	if (FAILED(hr)) {
		return false;
	}
	// Caller has already ensured the queue is idle (init or post-drain resize);
	// record and submit the flat virtual-input clears once.
	hr = _allocators12[0]->Reset();
	if (SUCCEEDED(hr)) {
		hr = _commandList12->Reset(_allocators12[0].get(), nullptr);
	}
	if (FAILED(hr) || !_clearHeaps12.Bind(_commandList12.get())) {
		return false;
	}
	D3D12_RESOURCE_BARRIER barriers[2]{};
	static constexpr float ZERO[4]{};
	static constexpr float FLAT_DEPTH[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	if (!_CreateFlatResource(DXGI_FORMAT_R16G16_FLOAT, _zeroMotion12, 0, ZERO, barriers[0]) ||
		!_CreateFlatResource(DXGI_FORMAT_R32_FLOAT, _flatDepth12, 1, FLAT_DEPTH, barriers[1])) {
		return false;
	}
	_commandList12->ResourceBarrier(2, barriers);
	hr = _commandList12->Close();
	if (FAILED(hr)) {
		return false;
	}
	ID3D12CommandList* lists[]{ _commandList12.get() };
	_queue12->ExecuteCommandLists(1, lists);
	_ResetSlotTracking();
	return _DrainQueueBounded(8000, "create size-dependent resources") == WaitOutcome::Ready;
}

void XeSSFGWorker::_ReleaseSizeDependentResources() noexcept {
	_backBuffers = {};
	_color12 = {};
	_motion12 = {};
	_zeroMotion12 = nullptr;
	_flatDepth12 = nullptr;
	_clearHeaps12.Reset();
	_ResetSlotTracking();
}

XeSSFGWorker::WaitOutcome XeSSFGWorker::_ApplyBaseFrameRateLimit(
	double baseFPS,
	double displayRefreshRate,
	bool vrrEnabled,
	bool idleSuspended,
	bool fgEnabled,
	bool alreadyDrained
) noexcept {
	_baseFrameRateLimit = baseFPS;
	double outputFPS = 0.0;
	if (!idleSuspended) {
		if (baseFPS > 0.0) {
			outputFPS = baseFPS * (fgEnabled ? _multiplier : 1u);
		} else if (fgEnabled && !vrrEnabled && !_benchmarkMode && displayRefreshRate >= 30.0) {
			outputFPS = displayRefreshRate;
		}
	}
	const uint32_t intervalUs = outputFPS > 0.0
		? static_cast<uint32_t>(std::max(1.0, std::round(1'000'000.0 / outputFPS)))
		: 0u;
	if (intervalUs == _limiterIntervalUs && _limiterEnabled == !idleSuspended) {
		return WaitOutcome::Ready;
	}
	if (!alreadyDrained) {
		const WaitOutcome drain = _DrainQueueAbortable("XeLL limit update", true);
		if (drain != WaitOutcome::Ready) {
			return drain;
		}
	}
	xell_sleep_params_t params{};
	params.bLowLatencyMode = !idleSuspended ? 1u : 0u;
	params.minimumIntervalUs = intervalUs;
	const xell_result_t result = xellSetSleepMode(_xell, &params);
	if (!XeLLSucceeded(result)) {
		const HRESULT reason = CheckDevice12Health();
		if (FAILED(reason)) {
			_Fail("XeLL device lost during sleep mode update", reason, true);
			return WaitOutcome::Fatal;
		}
		Logger::Get().Warn(fmt::format(
			"XeLL input frame limit failed ({}); continuing without limit change",
			static_cast<int32_t>(result)));
		return WaitOutcome::Deferred;
	}
	_limiterIntervalUs = intervalUs;
	_limiterEnabled = !idleSuspended;
	Logger::Get().Info(fmt::format(
		"XeLL input pacing: baseTarget={:.3f} outputTarget={:.3f} intervalUs={} VRR={} displayHz={:.2f} benchmark={}",
		baseFPS, outputFPS, intervalUs, vrrEnabled, displayRefreshRate, _benchmarkMode));
	return WaitOutcome::Ready;
}

bool XeSSFGWorker::Initialize(
	const InitParams& params,
	const std::array<HANDLE, BUFFER_COUNT>& sharedColorHandles,
	const std::array<HANDLE, BUFFER_COUNT>& sharedMotionHandles,
	DXGI_SWAP_CHAIN_DESC1& outActualSwapChainDesc,
	ScalingError& outInitError,
	std::string& outInitContext
) noexcept {
	_hwndAttach = params.hwndAttach;
	_hwndHost = params.hwndHost ? params.hwndHost : params.hwndAttach;
	_factory = params.factory;
	_completePresent = params.completePresent;
	_completePresentContext = params.completePresentContext;
	_width = params.width;
	_height = params.height;
	_externalMotionEnabled = params.useExternalMotion;
	_hdrEnabled = params.hdrEnabled;
	_benchmarkMode = params.benchmarkMode;
	_startupTrace = GetEnvironmentVariableW(L"MAGPIE_XESS_STARTUP_TRACE", nullptr, 0) != 0;

	HRESULT hr = D3D12CreateDevice(
		params.adapter, D3D_FEATURE_LEVEL_11_0,
		IID_PPV_ARGS(_device12.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG D3D12 device failed", hr);
		return false;
	}

	hr = CreatePrioritizedD3D12CommandQueue(
		_device12.get(), D3D12_COMMAND_LIST_TYPE_DIRECT, _queue12, "XeSSFG",
		D3D12_COMMAND_QUEUE_PRIORITY_HIGH, L"MAGPIE_D3D12_QUEUE_PRIORITY_XESSFG",
		D3D12QueueRole::PresentationOrFG);
	for (uint32_t i = 0; SUCCEEDED(hr) && i < BUFFER_COUNT; ++i) {
		hr = _device12->CreateCommandAllocator(
			D3D12_COMMAND_LIST_TYPE_DIRECT,
			IID_PPV_ARGS(_allocators12[i].put()));
	}
	if (SUCCEEDED(hr)) {
		hr = _device12->CreateCommandList(
			0, D3D12_COMMAND_LIST_TYPE_DIRECT, _allocators12[0].get(),
			nullptr, IID_PPV_ARGS(_commandList12.put()));
	}
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG D3D12 command objects failed", hr);
		return false;
	}
	_commandList12->Close();

	// Optional GPU timestamp queries for EffectsProfiler
	{
		UINT64 freq = 0;
		if (SUCCEEDED(_queue12->GetTimestampFrequency(&freq)) && freq > 0) {
			bool postOk = true;
			for (uint32_t i = 0; i < BUFFER_COUNT && postOk; ++i) {
				postOk = SUCCEEDED(_device12->CreateCommandAllocator(
					D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(_postAllocators12[i].put())));
			}
			if (postOk) {
				postOk = SUCCEEDED(_device12->CreateCommandList(
					0, D3D12_COMMAND_LIST_TYPE_DIRECT, _postAllocators12[0].get(),
					nullptr, IID_PPV_ARGS(_postCommandList12.put())));
				if (postOk) _postCommandList12->Close();
			}
			D3D12_QUERY_HEAP_DESC qh{};
			qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
			qh.Count = BUFFER_COUNT * 2;
			if (postOk && SUCCEEDED(_device12->CreateQueryHeap(&qh, IID_PPV_ARGS(_timestampHeap12.put())))) {
				D3D12_HEAP_PROPERTIES hp{};
				hp.Type = D3D12_HEAP_TYPE_READBACK;
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				rd.Width = BUFFER_COUNT * 2 * sizeof(uint64_t);
				rd.Height = 1;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.SampleDesc.Count = 1;
				rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				void* mapped = nullptr;
				if (SUCCEEDED(_device12->CreateCommittedResource(
						&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
						nullptr, IID_PPV_ARGS(_timestampReadback12.put()))) &&
					SUCCEEDED(_timestampReadback12->Map(0, nullptr, &mapped))) {
					_timestampMapped = static_cast<const uint64_t*>(mapped);
					_timestampFrequency = freq;
				} else {
					_timestampHeap12 = nullptr;
					_timestampReadback12 = nullptr;
				}
			}
		}
	}

	hr = _device12->OpenSharedHandle(params.sharedDoneFenceHandle, IID_PPV_ARGS(_fence12.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("Open XeSSFG shared fence in D3D12 failed", hr);
		return false;
	}
	hr = _device12->OpenSharedHandle(params.sharedInputFenceHandle, IID_PPV_ARGS(_inputFence12.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("Open XeSSFG shared input fence in D3D12 failed", hr);
		return false;
	}
	if (!_fenceEvent.try_create(wil::EventOptions::None, nullptr) ||
		!_inputFenceEvent.try_create(wil::EventOptions::None, nullptr) ||
		!_stopOrPauseEvent.try_create(wil::EventOptions::ManualReset, nullptr)) {
		Logger::Get().Win32Error("Create XeSSFG worker events failed");
		return false;
	}

	xell_result_t xellResult = xellD3D12CreateContext(_device12.get(), &_xell);
	if (!XeLLSucceeded(xellResult)) {
		Logger::Get().Error(fmt::format("Create XeSSFG XeLL context failed ({})",
			static_cast<int32_t>(xellResult)));
		return false;
	}
	xell_sleep_params_t sleepParams{};
	sleepParams.bLowLatencyMode = 1u;
	xellResult = xellSetSleepMode(_xell, &sleepParams);
	if (!XeLLSucceeded(xellResult)) {
		Logger::Get().Error(fmt::format("Enable XeSSFG XeLL low latency mode failed ({})",
			static_cast<int32_t>(xellResult)));
		return false;
	}

	DXGI_ADAPTER_DESC1 adapterDesc{};
	if (FAILED(params.adapter->GetDesc1(&adapterDesc))) {
		return false;
	}
	const bool compatibility = params.requestedMultiplier > 2 && adapterDesc.VendorId != 0x8086;
	if (!_compatibility.Acquire(compatibility, params.requestedMultiplier,
		reinterpret_cast<const void*>(&xefgSwapChainD3D12CreateContext))) {
		outInitContext = fmt::format("XeSSFG compatibility unavailable: {}", _compatibility.Failure());
		Logger::Get().Error(outInitContext);
		outInitError = ScalingError::XeSSMfgCompatibilityUnavailable;
		return false;
	}
	Logger::Get().Info(compatibility
		? "XeSSFG: verified 1.3.1.78 compatibility and pacing active (experimental)"
		: "XeSSFG: native runtime path");
	Logger::Get().Info(_compatibility.ObservesOutput()
		? "XeSSFG per-output timing: verified provider observation available"
		: "XeSSFG per-output timing unavailable for this runtime; native operation preserved");

	xefg_swapchain_result_t result = xefgSwapChainD3D12CreateContext(_device12.get(), &_xefg);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("context creation failed", result);
		return false;
	}
	xefgSwapChainSetLoggingCallback(
		_xefg, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, XeFGLogCallback, nullptr);
	result = xefgSwapChainSetLatencyReduction(_xefg, _xell);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("XeLL connection failed", result);
		return false;
	}
	xefg_swapchain_properties_t properties{};
	result = xefgSwapChainGetProperties(_xefg, &properties);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("query interpolation support failed", result);
		return false;
	}
	const uint32_t requestedInterpolations = params.requestedMultiplier - 1;
	Logger::Get().Info(fmt::format(
		"XeSSFG capabilities: variant={}, requested={}x, maxSupportedInterpolations={}",
		params.variant == XeSSFGVariant::X2 ? "x2" : "MFG",
		params.requestedMultiplier, properties.maxSupportedInterpolations));
	if (properties.maxSupportedInterpolations < requestedInterpolations) {
		outInitContext = fmt::format(
			"XeSSFG requested={}x, maxSupported={}x",
			params.requestedMultiplier, properties.maxSupportedInterpolations + 1);
		Logger::Get().Error(fmt::format(
			"XeSSFG {}x is unsupported: selected runtime path reports at most {}x",
			params.requestedMultiplier, properties.maxSupportedInterpolations + 1));
		outInitError = params.requestedMultiplier > 2
			? ScalingError::XeSSMfgMultiplierUnsupported
			: ScalingError::ScalingFailedGeneral;
		return false;
	}
	_multiplier = params.requestedMultiplier;

	// Proxy swap chain MUST use CreateSwapChainForHwnd (libxess_fg rejects
	// Composition swap chains with -18) and MUST omit WaitLat1
	// (DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT): empirical probe on
	// libxess_fg 1.3.1.78 measured 276.7 Hz MainFS / 220.7 Hz DDA without
	// WaitLat1 vs 165.4 Hz / 91.2 Hz with WaitLat1.
	DXGI_SWAP_CHAIN_DESC1 swapChainDesc{};
	swapChainDesc.Width = _width;
	swapChainDesc.Height = _height;
	swapChainDesc.Format = ColorFormat(_hdrEnabled);
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapChainDesc.BufferCount = BUFFER_COUNT;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
	swapChainDesc.Flags = params.vrrCreationFlags;

	xefg_swapchain_d3d12_init_params_t initParams{};
	initParams.maxInterpolatedFrames = requestedInterpolations;
	initParams.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
	result = xefgSwapChainD3D12InitFromSwapChainDesc(
		_xefg, _hwndAttach, &swapChainDesc, nullptr,
		_queue12.get(), _factory, &initParams);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("proxy swap-chain initialization failed", result);
		return false;
	}
	result = xefgSwapChainD3D12GetSwapChainPtr(_xefg, IID_PPV_ARGS(_swapChain.put()));
	if (!XeFGSucceeded(result) || !_swapChain) {
		LogXeFGResult("get proxy swap chain failed", result);
		return false;
	}
	hr = _swapChain->GetDesc1(&outActualSwapChainDesc);
	if (FAILED(hr)) {
		Logger::Get().ComError("Get XeSSFG proxy swap-chain descriptor failed", hr);
		return false;
	}
	if (_hdrEnabled) {
		const HRESULT colorSpaceHr = _swapChain->SetColorSpace1(
			DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
		if (FAILED(colorSpaceHr)) {
			Logger::Get().ComError("Set XeSSFG HDR10/BT.2100 color space failed", colorSpaceHr);
			return false;
		}
		Logger::Get().Info("XeSSFG endpoint: format=R10G10B10A2_UNORM colorSpace=HDR10/BT.2100");
	}

	result = xefgSwapChainSetNumInterpolatedFrames(_xefg, requestedInterpolations);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("set requested interpolation count failed", result);
		return false;
	}
	_UpdateFgSubFramesAtomic();
	if (_ApplyBaseFrameRateLimit(
		0.0, params.displayRefreshRate, params.vrrEnabled, false, true, true) != WaitOutcome::Ready) {
		return false;
	}
	result = xefgSwapChainSetEnabled(_xefg, true);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("enable failed", result);
		return false;
	}
	if (!_CreateSizeDependentResources(sharedColorHandles, sharedMotionHandles)) {
		return false;
	}
	_queueDrainedCleanly = true;
	return true;
}

bool XeSSFGWorker::StartThread() noexcept {
	try {
		_presentThread = std::thread(&XeSSFGWorker::_WorkerMain, this);
		return true;
	} catch (...) {
		Logger::Get().Error("Create XeSSFG present worker thread failed");
		return false;
	}
}

void XeSSFGWorker::BeginShutdown() noexcept {
	_stopping.store(true, std::memory_order_release);
	{
		std::lock_guard lock(_mutex);
		_pendingJob.reset();
	}
	if (_stopOrPauseEvent) {
		SetEvent(_stopOrPauseEvent.get());
	}
	_workerCv.notify_all();
	_idleCv.notify_all();
}

void XeSSFGWorker::StopAndDrain() noexcept {
	BeginShutdown();
	if (_presentThread.joinable()) {
		_presentThread.join();
	}
	// Always drain the D3D12 queue on shutdown whenever the GPU is still alive,
	// even after a non-device-lost error, so XeSSFGCompatibility::Lease never
	// poisons the process on transient stalls.
	const bool gpuAlive = _device12 && SUCCEEDED(_device12->GetDeviceRemovedReason());
	if (gpuAlive && _queue12 && _fence12 && _fenceEvent) {
		_queueDrainedCleanly = (_DrainQueueBounded(5000, "shutdown") == WaitOutcome::Ready);
	} else if (!gpuAlive) {
		_queueDrainedCleanly = false;
	}
}

bool XeSSFGWorker::SubmitJob(const PresentJob& job) noexcept {
	if (_stopping.load(std::memory_order_acquire) || HasFatalError()) {
		return false;
	}
	_slotInUseByWorker[job.slot].store(true, std::memory_order_release);
	{
		std::lock_guard lock(_mutex);
		if (_stopping.load(std::memory_order_acquire) || HasFatalError()) {
			_slotInUseByWorker[job.slot].store(false, std::memory_order_release);
			return false;
		}
		if (_pendingJob.has_value() && _pendingJob->slot != job.slot) {
			_slotInUseByWorker[_pendingJob->slot].store(false, std::memory_order_release);
		}
		_pendingJob = job;
	}
	_workerCv.notify_one();
	return true;
}

void XeSSFGWorker::WaitForIdle() noexcept {
	std::unique_lock lock(_mutex);
	_idleCv.wait(lock, [this] {
		return (!_pendingJob.has_value() && !_jobActive) ||
			_stopping.load(std::memory_order_acquire) ||
			HasFatalError();
	});
}

bool XeSSFGWorker::Resize(
	uint64_t inputFlushFenceValue,
	uint32_t newWidth,
	uint32_t newHeight,
	UINT vrrResizeFlags,
	double displayRefreshRate,
	bool vrrEnabled,
	const std::array<HANDLE, BUFFER_COUNT>& newColorHandles,
	const std::array<HANDLE, BUFFER_COUNT>& newMotionHandles
) noexcept {
	if (!_swapChain || !_queue12 || !_inputFence12) {
		return false;
	}
	HRESULT hr = _queue12->Wait(_inputFence12.get(), inputFlushFenceValue);
	if (FAILED(hr)) {
		const HRESULT reason = CheckDevice12Health();
		_Fail("XeSSFG resize input fence wait failed", FAILED(reason) ? reason : hr, FAILED(reason));
		return false;
	}
	const WaitOutcome drain = _DrainQueueBounded(8000, "resize D3D12 drain");
	if (drain != WaitOutcome::Ready) {
		const HRESULT reason = CheckDevice12Health();
		_Fail("XeSSFG resize D3D12 queue drain failed",
			FAILED(reason) ? reason : HRESULT_FROM_WIN32(ERROR_TIMEOUT),
			FAILED(reason));
		return false;
	}

	_ReleaseSizeDependentResources();
	hr = _swapChain->ResizeBuffers(
		BUFFER_COUNT, newWidth, newHeight, ColorFormat(_hdrEnabled), vrrResizeFlags);
	if (FAILED(hr)) {
		const HRESULT reason = CheckDevice12Health();
		_Fail("Resize XeSSFG proxy swap chain failed", FAILED(reason) ? reason : hr, FAILED(reason));
		return false;
	}
	if (_hdrEnabled) {
		hr = _swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
		if (FAILED(hr)) {
			_Fail("Restore XeSSFG HDR10/BT.2100 color space after resize failed", hr, false);
			return false;
		}
	}
	_width = newWidth;
	_height = newHeight;
	if (!_CreateSizeDependentResources(newColorHandles, newMotionHandles)) {
		_Fail("Create XeSSFG size-dependent resources after resize failed", E_FAIL, FAILED(CheckDevice12Health()));
		return false;
	}

	_timing.Reset();
	if (_compatibility.Patched()) {
		_compatibility.Reset();
	}
	_lastContentPresent = {};
	_stateMachine.OnResizeSucceeded();
	_UpdateFgSubFramesAtomic();

	if (_ApplyBaseFrameRateLimit(
		_baseFrameRateLimit, displayRefreshRate, vrrEnabled, false, true, true) == WaitOutcome::Fatal) {
		return false;
	}
	const xefg_swapchain_result_t fgResult = xefgSwapChainSetEnabled(_xefg, true);
	if (!XeFGSucceeded(fgResult)) {
		LogXeFGResult("re-enable after resize failed", fgResult);
		const HRESULT reason = CheckDevice12Health();
		_Fail("XeSSFG re-enable after resize failed", FAILED(reason) ? reason : E_FAIL, FAILED(reason));
		return false;
	}
	return true;
}

bool XeSSFGWorker::IsJobPending() const noexcept {
	std::lock_guard lock(_mutex);
	return _pendingJob.has_value() || _pauseRequested.load(std::memory_order_acquire);
}

bool XeSSFGWorker::IsSlotInUse(uint32_t slot) const noexcept {
	return slot < BUFFER_COUNT && _slotInUseByWorker[slot].load(std::memory_order_acquire);
}

uint64_t XeSSFGWorker::SlotDoneFence(uint32_t slot) const noexcept {
	return slot < BUFFER_COUNT ? _slotFenceValues[slot].load(std::memory_order_acquire) : 0;
}

void XeSSFGWorker::ClearSlotDoneFenceIfMatches(uint32_t slot, uint64_t expected) noexcept {
	if (slot < BUFFER_COUNT) {
		_slotFenceValues[slot].compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
	}
}

void XeSSFGWorker::NotifyUiWaitingForCapacity() noexcept {
	_uiWaitingForCapacity.store(true, std::memory_order_release);
}

void XeSSFGWorker::SetProfilerEnabled(bool enabled) noexcept {
	_profilerEnabled.store(enabled, std::memory_order_relaxed);
	if (_compatibility.ObservesOutput()) {
		XeSSFGCompatibility::Pacing::outputProfiler.SetActive(enabled);
	}
}

PresentationIntervals XeSSFGWorker::TakePresentationIntervals() noexcept {
	if (!_compatibility.ObservesOutput()) {
		return {};
	}
	return XeSSFGCompatibility::Pacing::outputProfiler.Take();
}

float XeSSFGWorker::LastFrameGenGpuMilliseconds() const noexcept {
	return _lastFgGpuMs.load(std::memory_order_relaxed);
}

uint32_t XeSSFGWorker::LastFrameGenSubFrames() const noexcept {
	return _lastFgSubFrames.load(std::memory_order_relaxed);
}

XeSSFGWorker::WorkerFeedback XeSSFGWorker::ConsumeFeedback() noexcept {
	std::lock_guard lock(_mutex);
	return std::exchange(_feedback, {});
}

const PresenterFailure* XeSSFGWorker::GetFailure() const noexcept {
	std::lock_guard lock(_mutex);
	return _failure.context.empty() ? nullptr : &_failure;
}

void XeSSFGWorker::_WorkerMain() noexcept {
	SetThreadDescription(GetCurrentThread(), L"Magpie XeSS-FG Present Worker");
	FrameTrace::BindPresenterThread();
	auto unbindTrace = wil::scope_exit([] {
		FrameTrace::UnbindPresenter();
	});
	for (;;) {
		PresentJob job{};
		{
			std::unique_lock lock(_mutex);
			_workerCv.wait(lock, [this] {
				return _stopping.load(std::memory_order_acquire) ||
					_pauseRequested ||
					_pendingJob.has_value();
			});
			if (_stopping.load(std::memory_order_acquire)) {
				_workerPaused = true;
				_idleCv.notify_all();
				return;
			}
			if (_pauseRequested) {
				_workerPaused = true;
				_idleCv.notify_all();
				_workerCv.wait(lock, [this] {
					return _stopping.load(std::memory_order_acquire) || !_pauseRequested;
				});
				_workerPaused = false;
				if (_stopping.load(std::memory_order_acquire)) {
					_idleCv.notify_all();
					return;
				}
				continue;
			}
			if (!_pendingJob.has_value()) {
				continue;
			}
			job = *_pendingJob;
			_pendingJob.reset();
			_jobActive = true;
		}

		_ProcessJob(job);

		const bool wakeUi = _uiWaitingForCapacity.exchange(false, std::memory_order_acq_rel) ||
			HasFatalError();
		{
			std::lock_guard lock(_mutex);
			_jobActive = false;
		}
		_idleCv.notify_all();
		if (wakeUi) {
			_PostFrontendWakeup();
		}
	}
}

void XeSSFGWorker::_ProcessJob(const PresentJob& job) noexcept {
	auto releaseSlot = wil::scope_exit([&] {
		_slotInUseByWorker[job.slot].store(false, std::memory_order_release);
	});

	if (_stopping.load(std::memory_order_acquire) || _pauseRequested.load(std::memory_order_acquire) || HasFatalError()) {
		return;
	}

	const auto nowWall = std::chrono::steady_clock::now();
	const double gapSinceLastContentMs = (_lastContentPresent != std::chrono::steady_clock::time_point{})
		? std::chrono::duration<double, std::milli>(nowWall - _lastContentPresent).count()
		: 0.0;

	const XeSSFGFramePlan plan = _stateMachine.PlanFrame({
		.explicitIdleFrame = job.requestedIdle,
		.sourceResetRequested = _externalMotionEnabled && job.externalMotionReset,
		.gapSinceLastContentMs = gapSinceLastContentMs,
		.geometryOrResizeReset = false
	});

	// 1. Handle explicit idle <-> active transitions with non-fatal bounded drain.
	// Ordering contract: XeLL resume < xefgSwapChainSetEnabled < XeLL idle config.
	if (plan.transitionToIdle || plan.transitionToActive) {
		const WaitOutcome drain = _DrainQueueAbortable("idle transition", true);
		if (drain != WaitOutcome::Ready) {
			// Aborted, deferred (GPU busy but alive), or device lost.
			return;
		}
		if (plan.transitionToActive) {
			const WaitOutcome resumeXeLL = _ApplyBaseFrameRateLimit(
				job.requestedBaseFrameRateLimit, job.displayRefreshRate, job.vrrEnabled,
				false, true, true);
			if (resumeXeLL == WaitOutcome::Fatal) {
				return;
			}
		}
		const xefg_swapchain_result_t toggleResult = xefgSwapChainSetEnabled(
			_xefg, plan.transitionToActive);
		if (!XeFGSucceeded(toggleResult)) {
			LogXeFGResult("idle transition failed", toggleResult);
			const HRESULT reason = CheckDevice12Health();
			if (FAILED(reason)) {
				_Fail("XeSSFG idle transition failed (device lost)", reason, true);
			}
			// Non-device-lost SDK error on idle transition: defer without killing session.
			return;
		}
		if (plan.transitionToIdle) {
			const WaitOutcome idleXeLL = _ApplyBaseFrameRateLimit(
				job.requestedBaseFrameRateLimit, job.displayRefreshRate, job.vrrEnabled,
				true, true, true);
			if (idleXeLL == WaitOutcome::Fatal) {
				return;
			}
		}
		_stateMachine.CommitIdleTransition(plan.transitionToIdle);
		_timing.Reset();
		if (_compatibility.Patched()) {
			_compatibility.Reset();
		}
		_UpdateFgSubFramesAtomic();
		Logger::Get().Info(fmt::format(
			"XeSSFG state transition: {} (explicitIdle={})",
			plan.transitionToIdle ? "ActiveFG -> IdlePassthrough" : "IdlePassthrough -> ActiveFG",
			job.requestedIdle));
	} else if (plan.shouldRunFG) {
		const WaitOutcome limitWait = _ApplyBaseFrameRateLimit(
			job.requestedBaseFrameRateLimit, job.displayRefreshRate, job.vrrEnabled,
			false, true, false);
		if (limitWait == WaitOutcome::Aborted || limitWait == WaitOutcome::Fatal) {
			return;
		}
		// WaitOutcome::Deferred skips updating XeLL limit this frame without failing.
	}

	// 2. Keep the XeLL marker lifecycle even when pacing is disabled.
	const auto sleepStart = std::chrono::steady_clock::now();
	{
		FrameTrace::Scope traceSleep(FrameTrace::Event::XeLLSleep, _frameId);
		xellSleep(_xell, _frameId);
	}
	_xellWaitMs = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - sleepStart).count();
	xellAddMarkerData(_xell, _frameId, XELL_SIMULATION_START);
	xellAddMarkerData(_xell, _frameId, XELL_INPUT_SAMPLE);

	// 3. Abortable, health-checked wait on unidirectional D3D11 input fence.
	if (plan.shouldRunFG) {
		FrameTrace::Scope traceInputWait(
			FrameTrace::Event::XeSSFGInputFenceWait, static_cast<int64_t>(job.inputFence));
		const WaitOutcome inputWait = _WaitFenceAbortable(
			_inputFence12.get(), _inputFenceEvent.get(), job.inputFence, "input ready", false);
		traceInputWait.Data(inputWait == WaitOutcome::Ready ? 1 : 0, static_cast<int64_t>(job.inputFence));
		traceInputWait.End();
		if (inputWait != WaitOutcome::Ready) {
			return;
		}
	} else if (_stopping.load(std::memory_order_acquire) || _pauseRequested.load(std::memory_order_acquire)) {
		return;
	}

	xellAddMarkerData(_xell, _frameId, XELL_SIMULATION_END);
	xellAddMarkerData(_xell, _frameId, XELL_RENDERSUBMIT_START);

	HRESULT hr = _queue12->Wait(_inputFence12.get(), job.inputFence);
	if (FAILED(hr)) {
		const HRESULT reason = CheckDevice12Health();
		_Fail("XeSSFG input fence handoff failed", FAILED(reason) ? reason : hr, FAILED(reason));
		return;
	}

	// 4. Acquire back buffer, wait allocator reuse fence, copy shared color, submit.
	const uint32_t bufferIndex = _swapChain->GetCurrentBackBufferIndex();
	if (bufferIndex >= BUFFER_COUNT) {
		_Fail("XeSSFG invalid back buffer index", E_FAIL, FAILED(CheckDevice12Health()));
		return;
	}
	if (_WaitFenceAbortable(
		_fence12.get(), _fenceEvent.get(), _allocatorFenceValues[bufferIndex],
		"command allocator reuse", false) != WaitOutcome::Ready) {
		return;
	}
	if (_slotHasTs[bufferIndex] && _timestampMapped && _timestampFrequency > 0) {
		const uint32_t base = bufferIndex * 2u;
		const uint64_t t0 = _timestampMapped[base + 0];
		const uint64_t t1 = _timestampMapped[base + 1];
		if (t1 >= t0) {
			const double ms = double(t1 - t0) * 1000.0 / double(_timestampFrequency);
			if (ms >= 0.0 && ms < 250.0) {
				_lastFgGpuMs.store(static_cast<float>(ms), std::memory_order_relaxed);
			}
		}
		_slotHasTs[bufferIndex] = 0;
	}

	hr = _allocators12[bufferIndex]->Reset();
	if (SUCCEEDED(hr)) {
		hr = _commandList12->Reset(_allocators12[bufferIndex].get(), nullptr);
	}
	if (FAILED(hr)) {
		const HRESULT reason = CheckDevice12Health();
		_Fail("XeSSFG frame resource command failed", FAILED(reason) ? reason : hr, FAILED(reason));
		return;
	}

	{
		D3D12_RESOURCE_BARRIER barriers[2]{};
		barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barriers[0].Transition = {
			_color12[job.slot].get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE
		};
		barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barriers[1].Transition = {
			_backBuffers[bufferIndex].get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST
		};
		_commandList12->ResourceBarrier(2, barriers);
		_commandList12->CopyResource(_backBuffers[bufferIndex].get(), _color12[job.slot].get());
		for (D3D12_RESOURCE_BARRIER& barrier : barriers) {
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		}
		_commandList12->ResourceBarrier(2, barriers);
	}

	const bool profilerActive = job.profilerEnabled || _profilerEnabled.load(std::memory_order_relaxed);
	const bool recordQueueTs = profilerActive && plan.shouldRunFG &&
		_timestampHeap12 && _timestampReadback12 && _timestampMapped &&
		_timestampFrequency > 0 && _postCommandList12 && _postAllocators12[bufferIndex];
	if (recordQueueTs) {
		_commandList12->EndQuery(_timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, bufferIndex * 2u);
	}
	hr = _commandList12->Close();
	if (FAILED(hr)) {
		const HRESULT reason = CheckDevice12Health();
		_Fail("XeSSFG frame resource command failed", FAILED(reason) ? reason : hr, FAILED(reason));
		return;
	}
	ID3D12CommandList* lists[]{ _commandList12.get() };
	_queue12->ExecuteCommandLists(1, lists);

	// 5. Tag resources & constants when FG is active; skip timing/tagging on idle or degraded.
	if (plan.shouldRunFG) {
		xefg_swapchain_d3d12_resource_data_t motion{};
		motion.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
		motion.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
		motion.resourceSize = { _width, _height };
		motion.pResource = job.externalMotionValid ? _motion12[job.slot].get() : _zeroMotion12.get();
		motion.incomingState = job.externalMotionValid
			? D3D12_RESOURCE_STATE_COMMON
			: D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		xefg_swapchain_result_t tagResult = xefgSwapChainD3D12TagFrameResource(
			_xefg, nullptr, _frameId, &motion);

		xefg_swapchain_d3d12_resource_data_t depth{};
		depth.type = XEFG_SWAPCHAIN_RES_DEPTH;
		depth.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
		depth.resourceSize = { _width, _height };
		depth.pResource = _flatDepth12.get();
		depth.incomingState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		if (XeFGSucceeded(tagResult)) {
			tagResult = xefgSwapChainD3D12TagFrameResource(_xefg, nullptr, _frameId, &depth);
		}

		xefg_swapchain_frame_constant_data_t constants{};
		SetIdentity(constants.viewMatrix);
		SetIdentity(constants.projectionMatrix);
		constants.motionVectorScaleX = 1.0f;
		constants.motionVectorScaleY = 1.0f;
		const auto tagNow = std::chrono::steady_clock::now();
		const double tagNowMs = std::chrono::duration<double, std::milli>(
			tagNow.time_since_epoch()).count();
		_sourceQueueMs = job.sourceReceivedAtMs > 0.0 ? (tagNowMs - job.sourceReceivedAtMs) : 0.0;
		const double minPeriodMs = (_limiterEnabled && _baseFrameRateLimit > 0.0)
			? (1000.0 / _baseFrameRateLimit) : 0.0;
		_timingEstimate = _timing.Submit(job.sourceSample, tagNowMs, _extraWaitMs, minPeriodMs);
		const bool doReset = plan.resetHistory || _timingEstimate.reset;
		if (_compatibility.Patched() && doReset) {
			_compatibility.Reset();
		}
		constants.resetHistory = doReset ? 1u : 0u;
		constants.frameRenderTime = static_cast<float>(_timingEstimate.fedMs);
		if (_compatibility.Patched()) {
			XeSSFGCompatibility::Pacing::sourcePeriodNs.store(
				static_cast<int64_t>(_timingEstimate.fedMs * 1000000),
				std::memory_order_relaxed);
		}
		if (XeFGSucceeded(tagResult)) {
			tagResult = xefgSwapChainTagFrameConstants(_xefg, _frameId, &constants);
		}
		if (XeFGSucceeded(tagResult)) {
			tagResult = xefgSwapChainSetPresentId(_xefg, _frameId);
		}
		if (!XeFGSucceeded(tagResult)) {
			LogXeFGResult("frame resource tagging failed", tagResult);
		}
		_stateMachine.OnFrameTagged(XeFGSucceeded(tagResult));
	} else if (_stateMachine.State() == XeSSFGState::IdlePassthrough) {
		const xefg_swapchain_result_t idResult = xefgSwapChainSetPresentId(_xefg, _frameId);
		if (!XeFGSucceeded(idResult)) {
			LogXeFGResult("idle present ID failed", idResult);
			const HRESULT reason = CheckDevice12Health();
			if (FAILED(reason)) {
				_Fail("XeSSFG idle present ID failed (device lost)", reason, true);
				return;
			}
		}
	}

	// 6. Proxy Present (VRR plan prepared on UI thread).
	xellAddMarkerData(_xell, _frameId, XELL_RENDERSUBMIT_END);
	xellAddMarkerData(_xell, _frameId, XELL_PRESENT_START);
	const auto presentStart = std::chrono::steady_clock::now();
	const auto tracePresent = FrameTrace::Tick();
	const auto extraBefore = XeSSFGCompatibility::Pacing::extraWaitNs.load(std::memory_order_relaxed);
	XeSSFGCompatibility::Pacing::outputProfiler.SetActive(
		profilerActive && _compatibility.ObservesOutput() && plan.shouldRunFG);

	bool rejectedPresentFlags = false;
	hr = _completePresent(_completePresentContext, _swapChain.get(), job.vrrPlan, rejectedPresentFlags);
	if (FAILED(hr) && rejectedPresentFlags) {
		Logger::Get().ComWarn("XeSSFG proxy Present rejected tearing flags; retrying without tearing", hr);
		hr = _swapChain->Present(0, 0);
	}

	const auto presentEnd = std::chrono::steady_clock::now();
	_presentMs = std::chrono::duration<double, std::milli>(presentEnd - presentStart).count();
	_extraWaitMs = static_cast<double>(
		XeSSFGCompatibility::Pacing::extraWaitNs.load(std::memory_order_relaxed) - extraBefore) / 1000000.0;
	const auto tracePresentEnd = FrameTrace::Tick();
	FrameTrace::Presentation(tracePresent, tracePresentEnd, hr,
		reinterpret_cast<uintptr_t>(_swapChain.get()));
#ifdef MP_ENABLE_FRAME_TRACE
	if (FrameTrace::Enabled() && SUCCEEDED(hr)) {
		const int64_t nowTick = tracePresentEnd;
		DXGI_FRAME_STATISTICS stats{};
		const HRESULT fhr = SafeGetMainFrameStatistics(_swapChain.get(), &stats);
		if (SUCCEEDED(fhr)) {
			const int64_t syncTick = (stats.SyncQPCTime.QuadPart > 0 && stats.SyncQPCTime.QuadPart <= nowTick)
				? stats.SyncQPCTime.QuadPart : nowTick;
			FrameTrace::Record(FrameTrace::Event::MainFrameStats, syncTick, nowTick,
				FrameTrace::Frame(), static_cast<int64_t>(stats.PresentRefreshCount),
				static_cast<int64_t>(stats.PresentCount));
		} else {
			FrameTrace::Record(FrameTrace::Event::MainFrameStats, nowTick, nowTick,
				FrameTrace::Frame(), -1, static_cast<int64_t>(fhr));
		}
	}
#endif
	xellAddMarkerData(_xell, _frameId, XELL_PRESENT_END);

	WorkerFeedback fb{};
	fb.hasPresentResult = true;
	fb.presentHr = hr;
	fb.rejectedPresentFlags = rejectedPresentFlags;
	fb.hasPresentedFrameCount = true;
	fb.presentedFrameCount = (hr == S_OK) ? std::optional<uint32_t>(1u) : std::optional<uint32_t>(0u);
	if (SUCCEEDED(hr)) {
		fb.hasSubmissionTime = true;
		fb.submissionTime = presentEnd;
	}
	if (!job.requestedIdle) {
		_lastContentPresent = presentStart;
	}

	if (FAILED(hr)) {
		_stateMachine.RequestHistoryReset();
		const HRESULT reason = CheckDevice12Health();
		_Fail("XeSSFG proxy Present failed", FAILED(reason) ? reason : hr, FAILED(reason));
	} else if (hr == S_OK && plan.shouldRunFG) {
		xefg_swapchain_present_status_t status{};
		const xefg_swapchain_result_t statusResult =
			xefgSwapChainGetLastPresentStatus(_xefg, &status);
		fb.presentedFrameCount = (statusResult == XEFG_SWAPCHAIN_RESULT_SUCCESS)
			? std::optional<uint32_t>(status.framesPresented) : std::nullopt;
		if (statusResult == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
			_sdkFrames += status.framesPresented;
			++_sdkSamples;
			_sdkMotionSamples += (job.externalMotionValid && !job.externalMotionReset) ? 1u : 0u;
			_partialBursts += (status.framesPresented != _multiplier) ? 1u : 0u;
		}
		const bool traceStartup = _startupTrace && _frameId <= 240;
		if (traceStartup) {
			Logger::Get().Info(fmt::format(
				"XeSSFG startup: frame={} rtss={} medianNs={} unitNs={} deadlineShiftNs={} (latest worker snapshot)",
				_frameId, GetModuleHandleW(L"RTSSHooks64.dll") != nullptr,
				XeSSFGCompatibility::Pacing::diagnosticMedianNs.load(),
				XeSSFGCompatibility::Pacing::diagnosticUnitNs.load(),
				XeSSFGCompatibility::Pacing::diagnosticDeadlineShiftNs.load()));
		}
		if (traceStartup || _frameId % 120 == 0) {
			Logger::Get().Info(fmt::format(
				"XeSSFG SDK output: requested={}x frames={} submissions={} partialBursts={} lastFrames={} lastFGResult={} motionFrames={} (not display events)",
				_multiplier, _sdkFrames, _sdkSamples, _partialBursts,
				status.framesPresented, static_cast<int>(status.frameGenResult), _sdkMotionSamples));
		}
		if (_compatibility.Patched() && (traceStartup || _frameId % 120 == 0)) {
			const auto outputs = XeSSFGCompatibility::Pacing::ReadOutputStats();
			Logger::Get().Info(fmt::format(
				"XeSSFG provider submission gaps: samples={} P50={:.3f} P95={:.3f} P99={:.3f} ms; receiveIntervalMs={:.3f} frontendQueueMs={:.3f} (not display events)",
				outputs.count, outputs.p50, outputs.p95, outputs.p99, job.sourceReceiveIntervalMs, _sourceQueueMs));
		}
		const bool fgOk = XeFGSucceeded(statusResult) && status.frameGenResult >= 0;
		if (!fgOk) {
			const uint32_t nextFail = _stateMachine.ConsecutiveSdkFailures() + 1;
			if (nextFail == 1 || nextFail == XeSSFGStateMachine::CONSECUTIVE_SDK_FAILURES_TO_DEGRADE) {
				LogXeFGResult("frame generation failed",
					!XeFGSucceeded(statusResult) ? statusResult : status.frameGenResult);
			}
		}
		if (_stateMachine.OnSdkPresentStatus(fgOk)) {
			(void)xefgSwapChainSetEnabled(_xefg, false);
			_UpdateFgSubFramesAtomic();
			Logger::Get().Warn(
				"XeSSFG degraded to passthrough after 3 consecutive SDK frame-gen errors");
		}
	}

	if (recordQueueTs && SUCCEEDED(hr)) {
		if (SUCCEEDED(_postAllocators12[bufferIndex]->Reset()) &&
			SUCCEEDED(_postCommandList12->Reset(_postAllocators12[bufferIndex].get(), nullptr))) {
			const uint32_t base = bufferIndex * 2u;
			_postCommandList12->EndQuery(_timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 1);
			_postCommandList12->ResolveQueryData(
				_timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, base, 2,
				_timestampReadback12.get(), base * sizeof(uint64_t));
			if (SUCCEEDED(_postCommandList12->Close())) {
				ID3D12CommandList* postLists[]{ _postCommandList12.get() };
				_queue12->ExecuteCommandLists(1, postLists);
				_slotHasTs[bufferIndex] = 1;
			}
		}
	}

	const uint64_t done = ++_fenceValue;
	const HRESULT syncResult = _queue12->Signal(_fence12.get(), done);
	if (FAILED(syncResult)) {
		const HRESULT reason = CheckDevice12Health();
		_stateMachine.RequestHistoryReset();
		_Fail("XeSSFG post-present synchronization failed",
			FAILED(reason) ? reason : syncResult, FAILED(reason));
	} else {
		_slotFenceValues[job.slot].store(done, std::memory_order_release);
		_allocatorFenceValues[bufferIndex] = done;
		if (job.waitForGpu && !HasFatalError()) {
			(void)_WaitFenceAbortable(
				_fence12.get(), _fenceEvent.get(), done, "post-present sync", false);
		}
	}

	{
		std::lock_guard lock(_mutex);
		_feedback = fb;
	}
	++_frameId;
}

}
#endif
