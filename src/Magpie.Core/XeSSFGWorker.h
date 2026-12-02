#pragma once
#include "PresenterBase.h"
#include "PresenterFailure.h"
#include "ScalingOptions.h"
#include "XeSSFGStateMachine.h"
#include "XeSSFGTiming.h"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <dxgi1_6.h>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <wil/resource.h>
#include <winrt/base.h>

#ifdef MP_ENABLE_XESS_FRAME_GENERATION
#include "D3D12UavClearHeaps.h"
#include "XeSSFGCompatibility.h"
#include <d3d12.h>
#include <xell/xell_d3d12.h>
#include <xess_fg/xefg_swapchain_d3d12.h>

namespace Magpie {

enum class XeSSFGVariant : uint8_t;

// Owns all D3D12, XeLL, XeFG, compatibility-lease, state-machine, and worker
// thread resources for XeSS-FG. UI thread interacts only through thread-safe
// submission, pause/resize, feedback consumption, and shutdown methods.
class XeSSFGWorker final {
public:
	static constexpr uint32_t BUFFER_COUNT = 3;
	static constexpr DXGI_FORMAT HDR_COLOR_FORMAT = DXGI_FORMAT_R10G10B10A2_UNORM;
	static constexpr DXGI_FORMAT LDR_COLOR_FORMAT = DXGI_FORMAT_R8G8B8A8_UNORM;
	static constexpr DXGI_FORMAT HDR_UI_FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;
	static constexpr DXGI_FORMAT LDR_UI_FORMAT = DXGI_FORMAT_R8G8B8A8_UNORM;

	static DXGI_FORMAT ColorFormat(bool hdr) noexcept {
		return hdr ? HDR_COLOR_FORMAT : LDR_COLOR_FORMAT;
	}
	static DXGI_FORMAT UiFormat(bool hdr) noexcept {
		return hdr ? HDR_UI_FORMAT : LDR_UI_FORMAT;
	}

	using CompletePresentFn = HRESULT(*)(
		void* context,
		IDXGISwapChain4* swapChain,
		const PresenterBase::AsyncVRRPresentPlan& plan,
		bool& outRejectedPresentFlags
	) noexcept;

	struct InitParams {
		IDXGIAdapter1* adapter = nullptr;
		IDXGIFactory7* factory = nullptr;
		HWND hwndAttach = nullptr;
		HWND hwndHost = nullptr;
		uint32_t width = 0;
		uint32_t height = 0;
		XeSSFGVariant variant{};
		uint32_t requestedMultiplier = 2;
		bool useExternalMotion = false;
		bool hdrEnabled = false;
		bool benchmarkMode = false;
		double displayRefreshRate = 0.0;
		bool vrrEnabled = false;
		UINT vrrCreationFlags = 0;
		HANDLE sharedDoneFenceHandle = nullptr;
		HANDLE sharedInputFenceHandle = nullptr;
		CompletePresentFn completePresent = nullptr;
		void* completePresentContext = nullptr;
	};

	struct PresentJob {
		uint32_t slot = 0;
		uint64_t inputFence = 0;
		bool requestedIdle = false;
		bool waitForGpu = false;
		bool uiActive = false;
		bool externalMotionValid = false;
		bool externalMotionReset = true;
		bool profilerEnabled = false;
		bool vrrEnabled = false;
		double displayRefreshRate = 0.0;
		double requestedBaseFrameRateLimit = 0.0;
		double sourceReceiveIntervalMs = 0.0;
		double sourceReceivedAtMs = 0.0;
		XeSSFGSourceSample sourceSample{};
		PresenterBase::AsyncVRRPresentPlan vrrPlan{};
	};

	struct WorkerFeedback {
		bool hasPresentResult = false;
		HRESULT presentHr = S_OK;
		bool rejectedPresentFlags = false;
		bool hasPresentedFrameCount = false;
		std::optional<uint32_t> presentedFrameCount;
		bool hasSubmissionTime = false;
		std::chrono::steady_clock::time_point submissionTime{};
	};

	class PauseGuard {
	public:
		explicit PauseGuard(XeSSFGWorker& worker) noexcept;
		~PauseGuard() noexcept;
		PauseGuard(const PauseGuard&) = delete;
		PauseGuard& operator=(const PauseGuard&) = delete;
	private:
		XeSSFGWorker& _worker;
	};

	XeSSFGWorker() noexcept = default;
	~XeSSFGWorker() noexcept;
	XeSSFGWorker(const XeSSFGWorker&) = delete;
	XeSSFGWorker& operator=(const XeSSFGWorker&) = delete;

	bool Initialize(
		const InitParams& params,
		const std::array<HANDLE, BUFFER_COUNT>& sharedColorHandles,
		const std::array<HANDLE, BUFFER_COUNT>& sharedUiHandles,
		const std::array<HANDLE, BUFFER_COUNT>& sharedMotionHandles,
		DXGI_SWAP_CHAIN_DESC1& outActualSwapChainDesc,
		ScalingError& outInitError,
		std::string& outInitContext
	) noexcept;

	bool StartThread() noexcept;
	void BeginShutdown() noexcept;
	void StopAndDrain() noexcept;

	bool SubmitJob(const PresentJob& job) noexcept;
	void WaitForIdle() noexcept;

	bool Resize(
		uint64_t inputFlushFenceValue,
		uint32_t newWidth,
		uint32_t newHeight,
		UINT vrrResizeFlags,
		double displayRefreshRate,
		bool vrrEnabled,
		const std::array<HANDLE, BUFFER_COUNT>& newColorHandles,
		const std::array<HANDLE, BUFFER_COUNT>& newUiHandles,
		const std::array<HANDLE, BUFFER_COUNT>& newMotionHandles
	) noexcept;

	IDXGISwapChain4* SwapChain() const noexcept { return _swapChain.get(); }
	ID3D12Device* Device12() const noexcept { return _device12.get(); }
	uint32_t Multiplier() const noexcept { return _multiplier; }
	bool ObservesOutput() const noexcept { return _compatibility.ObservesOutput(); }
	bool IsInIdlePassthrough() const noexcept {
		return _inIdlePassthrough.load(std::memory_order_acquire);
	}

	bool IsJobPending() const noexcept;
	bool IsSlotInUse(uint32_t slot) const noexcept;
	uint64_t SlotDoneFence(uint32_t slot) const noexcept;
	void ClearSlotDoneFenceIfMatches(uint32_t slot, uint64_t expected) noexcept;
	void NotifyUiWaitingForCapacity() noexcept;

	void SetProfilerEnabled(bool enabled) noexcept;
	PresentationIntervals TakePresentationIntervals() noexcept;
	float LastFrameGenGpuMilliseconds() const noexcept;
	uint32_t LastFrameGenSubFrames() const noexcept;

	WorkerFeedback ConsumeFeedback() noexcept;

	bool HasFatalError() const noexcept { return _fatal.load(std::memory_order_acquire); }
	const PresenterFailure* GetFailure() const noexcept;

	HRESULT CheckDevice12Health() const noexcept;

private:
	enum class WaitOutcome : uint8_t {
		Ready,
		Aborted,
		Deferred,
		Fatal
	};

	void _Fail(std::string_view context, HRESULT hr = E_FAIL, bool deviceLost = false) noexcept;
	void _PostFrontendWakeup() const noexcept;
	bool _CreateCompositePipeline() noexcept;
	bool _CreateSizeDependentResources(
		const std::array<HANDLE, BUFFER_COUNT>& colorHandles,
		const std::array<HANDLE, BUFFER_COUNT>& uiHandles,
		const std::array<HANDLE, BUFFER_COUNT>& motionHandles
	) noexcept;
	void _ReleaseSizeDependentResources() noexcept;
	bool _CreateFlatResource(
		DXGI_FORMAT format,
		winrt::com_ptr<ID3D12Resource>& resource,
		UINT slotIndex,
		const float clearValue[4],
		D3D12_RESOURCE_BARRIER& barrier
	) noexcept;
	void _ResetSlotTracking() noexcept;

	WaitOutcome _WaitFenceAbortable(
		ID3D12Fence* fence,
		HANDLE fenceEvent,
		uint64_t targetValue,
		const char* operation,
		bool isIdleTransition
	) noexcept;
	WaitOutcome _DrainQueueAbortable(const char* operation, bool isIdleTransition) noexcept;
	WaitOutcome _DrainQueueBounded(DWORD totalTimeoutMs, const char* operation) noexcept;

	WaitOutcome _ApplyBaseFrameRateLimit(
		double baseFPS,
		double displayRefreshRate,
		bool vrrEnabled,
		bool idleSuspended,
		bool fgEnabled,
		bool alreadyDrained
	) noexcept;

	void _WorkerMain() noexcept;
	void _ProcessJob(const PresentJob& job) noexcept;
	void _UpdateFgSubFramesAtomic() noexcept;

	// Immutable session config (set in Initialize before worker starts)
	HWND _hwndAttach = nullptr;
	HWND _hwndHost = nullptr;
	IDXGIFactory7* _factory = nullptr;
	CompletePresentFn _completePresent = nullptr;
	void* _completePresentContext = nullptr;
	bool _externalMotionEnabled = false;
	bool _hdrEnabled = false;
	bool _benchmarkMode = false;
	bool _startupTrace = false;
	uint32_t _multiplier = 2;

	// Cross-thread synchronization & mailboxes
	mutable std::mutex _mutex;
	std::condition_variable _workerCv;
	std::condition_variable _idleCv;
	std::optional<PresentJob> _pendingJob;
	WorkerFeedback _feedback{};
	bool _jobActive = false;
	std::atomic<bool> _pauseRequested{ false };
	bool _workerPaused = false;
	std::atomic<bool> _stopping{ false };
	std::atomic<bool> _fatal{ false };
	std::atomic<bool> _deviceLost{ false };
	std::atomic<bool> _profilerEnabled{ false };
	std::atomic<bool> _uiWaitingForCapacity{ false };
	std::atomic<float> _lastFgGpuMs{ 0.0f };
	std::atomic<uint32_t> _lastFgSubFrames{ 1 };
	std::atomic<bool> _inIdlePassthrough{ false };
	std::array<std::atomic<bool>, BUFFER_COUNT> _slotInUseByWorker{};
	std::array<std::atomic<uint64_t>, BUFFER_COUNT> _slotFenceValues{};
	PresenterFailure _failure{};

	// Worker-owned D3D12, XeLL, XeFG, and pacing state
	std::thread _presentThread;
	bool _queueDrainedCleanly = false;
	uint32_t _width = 0;
	uint32_t _height = 0;
	winrt::com_ptr<ID3D12Device> _device12;
	winrt::com_ptr<ID3D12CommandQueue> _queue12;
	std::array<winrt::com_ptr<ID3D12CommandAllocator>, BUFFER_COUNT> _allocators12;
	winrt::com_ptr<ID3D12GraphicsCommandList> _commandList12;
	std::array<winrt::com_ptr<ID3D12CommandAllocator>, BUFFER_COUNT> _postAllocators12;
	winrt::com_ptr<ID3D12GraphicsCommandList> _postCommandList12;
	winrt::com_ptr<ID3D12QueryHeap> _timestampHeap12;
	winrt::com_ptr<ID3D12Resource> _timestampReadback12;
	const uint64_t* _timestampMapped = nullptr;
	uint64_t _timestampFrequency = 0;
	std::array<uint8_t, BUFFER_COUNT> _slotHasTs{};
	std::array<uint64_t, BUFFER_COUNT> _allocatorFenceValues{};
	winrt::com_ptr<ID3D12Fence> _fence12;
	winrt::com_ptr<ID3D12Fence> _inputFence12;
	uint64_t _fenceValue = 0;
	wil::unique_event_nothrow _fenceEvent;
	wil::unique_event_nothrow _inputFenceEvent;
	wil::unique_event_nothrow _stopOrPauseEvent;

	winrt::com_ptr<IDXGISwapChain4> _swapChain;
	std::array<winrt::com_ptr<ID3D12Resource>, BUFFER_COUNT> _backBuffers;
	std::array<winrt::com_ptr<ID3D12Resource>, BUFFER_COUNT> _color12;
	std::array<winrt::com_ptr<ID3D12Resource>, BUFFER_COUNT> _ui12;
	std::array<winrt::com_ptr<ID3D12Resource>, BUFFER_COUNT> _uiPq12;
	winrt::com_ptr<ID3D12Resource> _emptyUiPq12;
	std::array<winrt::com_ptr<ID3D12Resource>, BUFFER_COUNT> _motion12;
	winrt::com_ptr<ID3D12Resource> _zeroMotion12;
	winrt::com_ptr<ID3D12Resource> _flatDepth12;
	D3D12UavClearHeaps _clearHeaps12;

	winrt::com_ptr<ID3D12RootSignature> _compositeRootSig;
	winrt::com_ptr<ID3D12PipelineState> _compositeSdrPso;
	winrt::com_ptr<ID3D12PipelineState> _compositeHdrPso;
	winrt::com_ptr<ID3D12DescriptorHeap> _compositeRtvHeap;
	winrt::com_ptr<ID3D12DescriptorHeap> _compositeSrvHeap;
	UINT _rtvDescriptorSize = 0;
	UINT _srvDescriptorSize = 0;

	xell_context_handle_t _xell = nullptr;
	xefg_swapchain_handle_t _xefg = nullptr;
	XeSSFGCompatibility::Lease _compatibility;
	XeSSFGTiming _timing;
	XeSSFGTiming::Estimate _timingEstimate{};
	XeSSFGStateMachine _stateMachine;

	uint32_t _frameId = 1;
	double _baseFrameRateLimit = 0.0;
	uint32_t _limiterIntervalUs = 0;
	bool _limiterEnabled = false;
	std::chrono::steady_clock::time_point _lastContentPresent{};
	double _xellWaitMs = 0.0;
	double _presentMs = 0.0;
	double _extraWaitMs = 0.0;
	double _sourceQueueMs = 0.0;
	uint64_t _sdkFrames = 0;
	uint64_t _sdkSamples = 0;
	uint64_t _sdkMotionSamples = 0;
	uint64_t _partialBursts = 0;
};

}
#endif
