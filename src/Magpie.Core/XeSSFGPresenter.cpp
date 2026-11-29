#include "pch.h"
#include "FramePacingWait.h"
#include "FrameTrace.h"
#include "XeSSFGPresenter.h"
#include "XeSSFGTiming.h"
#include "DeviceResources.h"
#include "Logger.h"
#include "ScalingWindow.h"
#include "Win32Helper.h"
#include <dcomp.h>

#ifdef MP_ENABLE_XESS_FRAME_GENERATION
#include "XeSSFGCompatibility.h"
#include <d3d12.h>
#include <xell/xell_d3d12.h>
#include <xess_fg/xefg_swapchain_d3d12.h>

namespace Magpie {

static constexpr uint32_t BUFFER_COUNT = 3;
// XeSS-FG HDR terminal contract: HDR10/BT.2100 packed 10:10:10:2 UNORM.
// The proxy swap-chain, shared color surface, and back buffers all use this
// exact format so the SDK observes one consistent terminal resource format.
static constexpr DXGI_FORMAT HDR_COLOR_FORMAT = DXGI_FORMAT_R10G10B10A2_UNORM;
static constexpr DXGI_FORMAT LDR_COLOR_FORMAT = DXGI_FORMAT_R8G8B8A8_UNORM;
// DirectComposition virtual surfaces do not accept the XeSS terminal's
// packed R10 format. Keep the independent UI surface in FP16/scRGB; the
// XeSS proxy swap chain and terminal color resources remain HDR10 R10.
static constexpr DXGI_FORMAT OVERLAY_FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;

static DXGI_FORMAT ColorFormat(bool hdr) noexcept {
	return hdr ? HDR_COLOR_FORMAT : LDR_COLOR_FORMAT;
}
static DXGI_FORMAT OverlayFormat(bool hdr) noexcept {
	return hdr ? OVERLAY_FORMAT : LDR_COLOR_FORMAT;
}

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

struct XeSSFGPresenter::Impl {
	~Impl();
	XeSSFGCompatibility::Lease compatibility;
	XeSSFGTiming timing;
	XeSSFGSourceSample sourceSample;
	XeSSFGTiming::Estimate timingEstimate;
	double extraWaitMs = 0, xellWaitMs = 0, presentMs = 0;
	double sourceReceivedAtMs = 0, sourceReceiveIntervalMs = 0, sourceQueueMs = 0;
	uint64_t sdkFrames = 0, sdkSamples = 0, partialBursts = 0;
	uint32_t consecutiveSyncPresentStalls = 0;
	uint32_t drainCooldownFrames = 0;
	uint64_t backpressureDrains = 0;
	// Opt-in startup diagnostics; normal runs keep the existing log cadence.
	bool startupTrace = GetEnvironmentVariableW(L"MAGPIE_XESS_STARTUP_TRACE", nullptr, 0) != 0;

	HWND hwnd = NULL;
	ID3D11Device5* device11 = nullptr;
	ID3D11DeviceContext4* context11 = nullptr;
	IDXGIFactory7* factory = nullptr;
	winrt::com_ptr<ID3D12Device> device12;
	winrt::com_ptr<ID3D12CommandQueue> queue12;
	std::array<winrt::com_ptr<ID3D12CommandAllocator>, BUFFER_COUNT> allocators12;
	winrt::com_ptr<ID3D12GraphicsCommandList> commandList12;
	std::array<winrt::com_ptr<ID3D12CommandAllocator>, BUFFER_COUNT> postAllocators12;
	winrt::com_ptr<ID3D12GraphicsCommandList> postCommandList12;
	winrt::com_ptr<ID3D12QueryHeap> timestampHeap12;
	winrt::com_ptr<ID3D12Resource> timestampReadback12;
	const uint64_t* timestampMapped = nullptr;
	uint64_t timestampFrequency = 0;
	std::array<uint8_t, BUFFER_COUNT> slotHasTs{};
	std::atomic<float> lastFgGpuMs{ 0.0f };
	winrt::com_ptr<IDXGISwapChain4> swapChain;
	std::array<winrt::com_ptr<ID3D12Resource>, BUFFER_COUNT> backBuffers;

	std::array<winrt::com_ptr<ID3D11Texture2D>, BUFFER_COUNT> color11;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, BUFFER_COUNT> colorRtv11;
	std::array<winrt::com_ptr<ID3D12Resource>, BUFFER_COUNT> color12;
	std::array<winrt::com_ptr<ID3D11Texture2D>, BUFFER_COUNT> motion11;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, BUFFER_COUNT> motionUav11;
	std::array<winrt::com_ptr<ID3D12Resource>, BUFFER_COUNT> motion12;
	std::array<uint64_t, BUFFER_COUNT> slotFenceValues{};
	uint32_t activeSlot = 0;
	winrt::com_ptr<ID3D12Resource> zeroMotion12;
	winrt::com_ptr<ID3D12Resource> flatDepth12;
	winrt::com_ptr<ID3D12DescriptorHeap> clearHeap12;

	winrt::com_ptr<ID3D11Fence> fence11;
	winrt::com_ptr<ID3D12Fence> fence12;
	std::array<uint64_t, BUFFER_COUNT> allocatorFenceValues{};
	uint64_t fenceValue = 0;
	wil::unique_event_nothrow fenceEvent;
	wil::unique_event_nothrow frameLatencyWaitableObject;
	FrameLatencyGate frameLatencyGate;
	winrt::com_ptr<IDCompositionDesktopDevice> overlayDCompDevice;
	winrt::com_ptr<IDCompositionTarget> overlayDCompTarget;
	winrt::com_ptr<IDCompositionVisual2> overlayDCompVisual;
	winrt::com_ptr<IDCompositionVirtualSurface> overlayDCompSurface;
	ID3D11Texture2D* overlayCachedTex = nullptr;
	winrt::com_ptr<ID3D11RenderTargetView> overlayCachedRtv;
	bool overlayDrawActive = false;

	xell_context_handle_t xell = nullptr;
	xefg_swapchain_handle_t xefg = nullptr;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t frameId = 1;
	FrameGuidanceFrameId guidanceFrameId = 0;
	FrameGuidanceFrameId lastSubmittedGuidanceFrameId = 0;
	uint32_t multiplier = 2;
	uint32_t limiterIntervalUs = 0;
	uint32_t consecutiveFailures = 0;
	uint64_t sdkMotionSamples = 0;
	bool frameGenerationEnabled = false;
	bool idlePresentation = false, idleGenerationSuspended = false;
	bool profilerEnabled = false;
	bool outputTimingLogged = false;
	bool limiterEnabled = true;
	bool fatal = false;
	std::chrono::steady_clock::time_point capacityWaitStarted{};
	PresenterFailure failure;
	bool Fail(std::string_view context, HRESULT code = E_FAIL) noexcept {
		fatal = true; failure = { std::string(context), static_cast<uint32_t>(code) };
		Logger::Get().Error(context); return false;
	}
	double baseFrameRateLimit = 0;
	bool externalMotionEnabled = false;
	bool externalMotionValid = false;
	bool externalMotionReset = true;
	bool resetHistory = true;
	bool hdrEnabled = false;
	std::chrono::steady_clock::time_point lastPresent{};
};

static bool WaitForFence(XeSSFGPresenter::Impl& impl, uint64_t value) noexcept {
	const uint64_t completed = impl.fence12->GetCompletedValue();
	if (completed == UINT64_MAX) return false;
	if (!value || completed >= value) {
		return true;
	}
	if (!impl.fenceEvent || !ResetEvent(impl.fenceEvent.get()) ||
		FAILED(impl.fence12->SetEventOnCompletion(value, impl.fenceEvent.get()))) {
		return false;
	}
	// A prior timed-out registration may signal this reusable event first.
	// Only the fence value certifies allocator/resource reuse or queue shutdown.
	if (WaitForSingleObject(impl.fenceEvent.get(), 3000) != WAIT_OBJECT_0) return false;
	const uint64_t finalValue = impl.fence12->GetCompletedValue();
	return finalValue != UINT64_MAX && finalValue >= value;
}

static bool WaitForQueue(XeSSFGPresenter::Impl& impl) noexcept {
	const uint64_t value = ++impl.fenceValue;
	return SUCCEEDED(impl.queue12->Signal(impl.fence12.get(), value)) &&
		WaitForFence(impl, value);
}

XeSSFGPresenter::Impl::~Impl() {
	if (compatibility.ObservesOutput()) XeSSFGCompatibility::Pacing::outputProfiler.SetActive(false);
	overlayCachedTex = nullptr;
	overlayCachedRtv = nullptr;
	bool stopped = true;
	if (queue12 && fence12) {
		stopped = WaitForQueue(*this);
	}

	backBuffers = {};
	swapChain = nullptr;
	frameLatencyWaitableObject.reset();
	if (xefg) {
		xefgSwapChainSetEnabled(xefg, false);
		const xefg_swapchain_result_t result = xefgSwapChainDestroy(xefg);
		if (!XeFGSucceeded(result)) {
			stopped = false;
			LogXeFGResult("destroy failed", result);
		}
		xefg = nullptr;
	}
	if (xell) {
		stopped &= XeLLSucceeded(xellDestroyContext(xell));
		xell = nullptr;
	}
	if (!compatibility.Release(stopped)) Logger::Get().Error("XeSSFG context cleanup or patch restoration failed; further XeSSFG sessions require restarting Magpie");
}

static bool CreateSharedColor(XeSSFGPresenter::Impl& impl) noexcept {
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = impl.width;
	desc.Height = impl.height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = ColorFormat(impl.hdrEnabled);
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		HRESULT hr = impl.device11->CreateTexture2D(&desc, nullptr, impl.color11[i].put());
		if (SUCCEEDED(hr)) {
			hr = impl.device11->CreateRenderTargetView(
				impl.color11[i].get(), nullptr, impl.colorRtv11[i].put());
		}
		if (FAILED(hr)) {
			Logger::Get().ComError("Create XeSSFG D3D11 output texture failed", hr);
			return false;
		}

		winrt::com_ptr<IDXGIResource1> dxgiResource;
		hr = impl.color11[i]->QueryInterface(IID_PPV_ARGS(dxgiResource.put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("Query XeSSFG shared output resource failed", hr);
			return false;
		}
		HANDLE rawHandle = nullptr;
		hr = dxgiResource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &rawHandle);
		if (FAILED(hr)) {
			Logger::Get().ComError("Create XeSSFG shared output handle failed", hr);
			return false;
		}
		wil::unique_handle handle(rawHandle);
		hr = impl.device12->OpenSharedHandle(handle.get(), IID_PPV_ARGS(impl.color12[i].put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("Open XeSSFG shared output in D3D12 failed", hr);
			return false;
		}
	}
	impl.slotFenceValues = {};
	impl.activeSlot = 0;
	return true;
}

static bool CreateSharedMotion(XeSSFGPresenter::Impl& impl) noexcept {
	if (!impl.externalMotionEnabled) {
		return true;
	}
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = impl.width;
	desc.Height = impl.height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R16G16_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	static constexpr float ZERO[4]{};
	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		HRESULT hr = impl.device11->CreateTexture2D(&desc, nullptr, impl.motion11[i].put());
		if (SUCCEEDED(hr)) {
			hr = impl.device11->CreateUnorderedAccessView(
				impl.motion11[i].get(), nullptr, impl.motionUav11[i].put());
		}
		winrt::com_ptr<IDXGIResource1> dxgiResource;
		if (SUCCEEDED(hr)) {
			hr = impl.motion11[i]->QueryInterface(IID_PPV_ARGS(dxgiResource.put()));
		}
		HANDLE rawHandle = nullptr;
		if (SUCCEEDED(hr)) {
			hr = dxgiResource->CreateSharedHandle(
				nullptr, GENERIC_ALL, nullptr, &rawHandle);
		}
		wil::unique_handle handle(rawHandle);
		if (SUCCEEDED(hr)) {
			hr = impl.device12->OpenSharedHandle(
				handle.get(), IID_PPV_ARGS(impl.motion12[i].put()));
		}
		if (FAILED(hr)) {
			Logger::Get().ComError("Create XeSSFG D3D11/D3D12 motion interop failed", hr);
			return false;
		}
		impl.context11->ClearUnorderedAccessViewFloat(impl.motionUav11[i].get(), ZERO);
	}
	return true;
}

static bool CreateFlatResource(
	XeSSFGPresenter::Impl& impl,
	DXGI_FORMAT format,
	winrt::com_ptr<ID3D12Resource>& resource,
	D3D12_CPU_DESCRIPTOR_HANDLE cpu,
	D3D12_GPU_DESCRIPTOR_HANDLE gpu,
	const float clearValue[4],
	D3D12_RESOURCE_BARRIER& barrier
) noexcept {
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = impl.width;
	desc.Height = impl.height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	HRESULT hr = impl.device12->CreateCommittedResource(
		&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
		IID_PPV_ARGS(resource.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG virtual input failed", hr);
		return false;
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.Format = format;
	uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	impl.device12->CreateUnorderedAccessView(resource.get(), nullptr, &uav, cpu);
	impl.commandList12->ClearUnorderedAccessViewFloat(
		gpu, cpu, resource.get(), clearValue, 0, nullptr);

	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {
		resource.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
	};
	return true;
}

static bool CreateSizeDependentResources(XeSSFGPresenter::Impl& impl) noexcept {
	if (!CreateSharedColor(impl) || !CreateSharedMotion(impl)) {
		return false;
	}

	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		HRESULT hr = impl.swapChain->GetBuffer(i, IID_PPV_ARGS(impl.backBuffers[i].put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("Get XeSSFG back buffer failed", hr);
			return false;
		}
	}

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = 2;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	HRESULT hr = impl.device12->CreateDescriptorHeap(
		&heapDesc, IID_PPV_ARGS(impl.clearHeap12.put()));
	if (FAILED(hr)) {
		return false;
	}

	if (!WaitForQueue(impl)) {
		return false;
	}
	hr = impl.allocators12[0]->Reset();
	if (SUCCEEDED(hr)) {
		hr = impl.commandList12->Reset(impl.allocators12[0].get(), nullptr);
	}
	if (FAILED(hr)) {
		return false;
	}
	ID3D12DescriptorHeap* heaps[]{ impl.clearHeap12.get() };
	impl.commandList12->SetDescriptorHeaps(1, heaps);
	const UINT stride = impl.device12->GetDescriptorHandleIncrementSize(
		D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE cpu =
		impl.clearHeap12->GetCPUDescriptorHandleForHeapStart();
	D3D12_GPU_DESCRIPTOR_HANDLE gpu =
		impl.clearHeap12->GetGPUDescriptorHandleForHeapStart();
	D3D12_RESOURCE_BARRIER barriers[2]{};
	static constexpr float ZERO[4]{};
	static constexpr float FLAT_DEPTH[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	if (!CreateFlatResource(impl, DXGI_FORMAT_R16G16_FLOAT,
		impl.zeroMotion12, cpu, gpu, ZERO, barriers[0])) {
		return false;
	}
	cpu.ptr += stride;
	gpu.ptr += stride;
	if (!CreateFlatResource(impl, DXGI_FORMAT_R32_FLOAT,
		impl.flatDepth12, cpu, gpu, FLAT_DEPTH, barriers[1])) {
		return false;
	}
	impl.commandList12->ResourceBarrier(2, barriers);
	hr = impl.commandList12->Close();
	if (FAILED(hr)) {
		return false;
	}
	ID3D12CommandList* lists[]{ impl.commandList12.get() };
	impl.queue12->ExecuteCommandLists(1, lists);
	return WaitForQueue(impl);
}

static void ReleaseSizeDependentResources(XeSSFGPresenter::Impl& impl) noexcept {
	impl.backBuffers = {};
	impl.colorRtv11 = {};
	impl.color11 = {};
	impl.color12 = {};
	impl.motionUav11 = {};
	impl.motion11 = {};
	impl.motion12 = {};
	impl.slotFenceValues = {};
	impl.activeSlot = 0;
	impl.zeroMotion12 = nullptr;
	impl.flatDepth12 = nullptr;
	impl.clearHeap12 = nullptr;
	impl.overlayCachedTex = nullptr;
	impl.overlayCachedRtv = nullptr;
}

bool XeSSFGPresenter::_ResizeOverlaySurface() noexcept {
	if (!_impl) {
		return false;
	}
	Impl& impl = *_impl;
	HRESULT hr = S_OK;
	if (!impl.overlayDCompDevice) {
		hr = DCompositionCreateDevice3(
			impl.device11, IID_PPV_ARGS(impl.overlayDCompDevice.put()));
		if (SUCCEEDED(hr)) {
			hr = impl.overlayDCompDevice->CreateTargetForHwnd(
				impl.hwnd, TRUE, impl.overlayDCompTarget.put());
		}
		if (SUCCEEDED(hr)) {
			hr = impl.overlayDCompDevice->CreateVisual(impl.overlayDCompVisual.put());
		}
		if (SUCCEEDED(hr)) {
			hr = impl.overlayDCompTarget->SetRoot(impl.overlayDCompVisual.get());
		}
		if (FAILED(hr)) {
			Logger::Get().ComError("Create XeSSFG independent UI visual failed", hr);
			return false;
		}
	}

	impl.overlayCachedTex = nullptr;
	impl.overlayCachedRtv = nullptr;
	if (impl.overlayDCompSurface) {
		hr = impl.overlayDCompSurface->Resize(impl.width, impl.height);
	} else {
		hr = impl.overlayDCompDevice->CreateVirtualSurface(
			impl.width, impl.height, OverlayFormat(impl.hdrEnabled),
			DXGI_ALPHA_MODE_PREMULTIPLIED, impl.overlayDCompSurface.put());
		if (SUCCEEDED(hr)) {
			hr = impl.overlayDCompVisual->SetContent(impl.overlayDCompSurface.get());
		}
	}
	if (SUCCEEDED(hr)) {
		hr = impl.overlayDCompDevice->Commit();
	}
	if (FAILED(hr)) {
		Logger::Get().ComError("Resize XeSSFG independent UI surface failed", hr);
		return false;
	}
	return true;
}

XeSSFGPresenter::XeSSFGPresenter(
	XeSSFGVariant variant,
	uint32_t requestedMultiplier,
	bool useExternalMotion
) :
	_variant(variant),
	_requestedMultiplier(requestedMultiplier),
	_useExternalMotion(useExternalMotion),
	_initializationError(requestedMultiplier > 2 ?
		ScalingError::XeSSMfgUnsupported : ScalingError::ScalingFailedGeneral) {}
XeSSFGPresenter::~XeSSFGPresenter() noexcept = default;

bool XeSSFGPresenter::_Initialize(HWND hwndAttach) noexcept {
	if ((_variant == XeSSFGVariant::X2 && _requestedMultiplier != 2) ||
		(_variant == XeSSFGVariant::MultiFrame &&
			(_requestedMultiplier < 2 || _requestedMultiplier > 4))) {
		_initializationContext = fmt::format(
			"XeSSFG variant={} requested={}x is out of supported range",
			_variant == XeSSFGVariant::X2 ? "x2" : "MFG",
			_requestedMultiplier);
		Logger::Get().Error(_initializationContext);
		_initializationError = _variant == XeSSFGVariant::MultiFrame ?
			ScalingError::XeSSMfgMultiplierUnsupported :
			ScalingError::ScalingFailedGeneral;
		return false;
	}

	auto impl = std::make_unique<Impl>();
	impl->hwnd = hwndAttach;
	impl->device11 = _deviceResources->GetD3DDevice();
	impl->context11 = _deviceResources->GetD3DDC();
	impl->factory = _deviceResources->GetDXGIFactory();
	const SIZE size = Win32Helper::GetSizeOfRect(ScalingWindow::Get().RendererRect());
	impl->width = static_cast<uint32_t>(size.cx);
	impl->height = static_cast<uint32_t>(size.cy);
	impl->externalMotionEnabled = _useExternalMotion;
	impl->hdrEnabled = ScalingWindow::Get().Options().IsHdrCompatibilityEnabled();

	HRESULT hr = D3D12CreateDevice(
		_deviceResources->GetGraphicsAdapter(), D3D_FEATURE_LEVEL_11_0,
		IID_PPV_ARGS(impl->device12.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG D3D12 device failed", hr);
		return false;
	}

	D3D12_COMMAND_QUEUE_DESC queueDesc{};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	hr = impl->device12->CreateCommandQueue(
		&queueDesc, IID_PPV_ARGS(impl->queue12.put()));
	for (uint32_t i = 0; SUCCEEDED(hr) && i < BUFFER_COUNT; ++i) {
		hr = impl->device12->CreateCommandAllocator(
			D3D12_COMMAND_LIST_TYPE_DIRECT,
			IID_PPV_ARGS(impl->allocators12[i].put()));
	}
	if (SUCCEEDED(hr)) {
		hr = impl->device12->CreateCommandList(
			0, D3D12_COMMAND_LIST_TYPE_DIRECT, impl->allocators12[0].get(),
			nullptr, IID_PPV_ARGS(impl->commandList12.put()));
	}
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG D3D12 command objects failed", hr);
		return false;
	}
	impl->commandList12->Close();
	{
		UINT64 freq = 0;
		if (SUCCEEDED(impl->queue12->GetTimestampFrequency(&freq)) && freq > 0) {
			bool postOk = true;
			for (uint32_t i = 0; i < BUFFER_COUNT && postOk; ++i) {
				postOk = SUCCEEDED(impl->device12->CreateCommandAllocator(
					D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(impl->postAllocators12[i].put())));
			}
			if (postOk) {
				postOk = SUCCEEDED(impl->device12->CreateCommandList(
					0, D3D12_COMMAND_LIST_TYPE_DIRECT, impl->postAllocators12[0].get(),
					nullptr, IID_PPV_ARGS(impl->postCommandList12.put())));
				if (postOk) impl->postCommandList12->Close();
			}
			D3D12_QUERY_HEAP_DESC qh{};
			qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
			qh.Count = BUFFER_COUNT * 2;
			if (postOk && SUCCEEDED(impl->device12->CreateQueryHeap(&qh, IID_PPV_ARGS(impl->timestampHeap12.put())))) {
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
				if (SUCCEEDED(impl->device12->CreateCommittedResource(
						&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
						nullptr, IID_PPV_ARGS(impl->timestampReadback12.put()))) &&
					SUCCEEDED(impl->timestampReadback12->Map(0, nullptr, &mapped))) {
					impl->timestampMapped = static_cast<const uint64_t*>(mapped);
					impl->timestampFrequency = freq;
				} else {
					impl->timestampHeap12 = nullptr;
					impl->timestampReadback12 = nullptr;
				}
			}
		}
	}

	hr = impl->device11->CreateFence(
		0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(impl->fence11.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG D3D11 shared fence failed", hr);
		return false;
	}
	HANDLE rawFence = nullptr;
	hr = impl->fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &rawFence);
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG shared fence handle failed", hr);
		return false;
	}
	wil::unique_handle fenceHandle(rawFence);
	hr = impl->device12->OpenSharedHandle(
		fenceHandle.get(), IID_PPV_ARGS(impl->fence12.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("Open XeSSFG shared fence in D3D12 failed", hr);
		return false;
	}
	if (!impl->fenceEvent.try_create(wil::EventOptions::None, nullptr)) {
		Logger::Get().Win32Error("Create XeSSFG fence event failed");
		return false;
	}

	xell_result_t xellResult = xellD3D12CreateContext(impl->device12.get(), &impl->xell);
	if (!XeLLSucceeded(xellResult)) {
		Logger::Get().Error(fmt::format("Create XeSSFG XeLL context failed ({})",
			static_cast<int32_t>(xellResult)));
		return false;
	}
	xell_sleep_params_t sleepParams{};
	sleepParams.bLowLatencyMode = 1;
	xellResult = xellSetSleepMode(impl->xell, &sleepParams);
	if (!XeLLSucceeded(xellResult)) {
		Logger::Get().Error(fmt::format("Enable XeSSFG XeLL low latency mode failed ({})",
			static_cast<int32_t>(xellResult)));
		return false;
	}

	DXGI_ADAPTER_DESC1 adapter{};
	if (FAILED(_deviceResources->GetGraphicsAdapter()->GetDesc1(&adapter))) return false;
	const bool compatibility = _requestedMultiplier > 2 && adapter.VendorId != 0x8086;
	if (!impl->compatibility.Acquire(compatibility, _requestedMultiplier,
		reinterpret_cast<const void*>(&xefgSwapChainD3D12CreateContext))) {
		_initializationContext = fmt::format("XeSSFG compatibility unavailable: {}", impl->compatibility.Failure());
		Logger::Get().Error(_initializationContext);
		_initializationError = ScalingError::XeSSMfgCompatibilityUnavailable;
		return false;
	}
	Logger::Get().Info(compatibility ? "XeSSFG: verified 1.3.1.78 compatibility and pacing active (experimental)" : "XeSSFG: native runtime path");
	Logger::Get().Info(impl->compatibility.ObservesOutput() ?
		"XeSSFG per-output timing: verified provider observation available" :
		"XeSSFG per-output timing unavailable for this runtime; native operation preserved");
	xefg_swapchain_result_t result = xefgSwapChainD3D12CreateContext(
		impl->device12.get(), &impl->xefg);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("context creation failed", result);
		return false;
	}
	xefgSwapChainSetLoggingCallback(
		impl->xefg, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, XeFGLogCallback, nullptr);
	result = xefgSwapChainSetLatencyReduction(impl->xefg, impl->xell);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("XeLL connection failed", result);
		return false;
	}
	xefg_swapchain_properties_t properties{};
	result = xefgSwapChainGetProperties(impl->xefg, &properties);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("query interpolation support failed", result);
		return false;
	}
	const uint32_t requestedInterpolations = _requestedMultiplier - 1;
	Logger::Get().Info(fmt::format(
		"XeSSFG capabilities: variant={}, requested={}x, "
		"maxSupportedInterpolations={}",
		_variant == XeSSFGVariant::X2 ? "x2" : "MFG",
		_requestedMultiplier, properties.maxSupportedInterpolations));
	if (properties.maxSupportedInterpolations < requestedInterpolations) {
		_initializationContext = fmt::format(
			"XeSSFG requested={}x, maxSupported={}x",
			_requestedMultiplier, properties.maxSupportedInterpolations + 1);
		Logger::Get().Error(fmt::format(
			"XeSSFG {}x is unsupported: selected runtime path reports at most {}x",
			_requestedMultiplier, properties.maxSupportedInterpolations + 1));
		_initializationError = _requestedMultiplier > 2 ?
			ScalingError::XeSSMfgMultiplierUnsupported :
			ScalingError::ScalingFailedGeneral;
		return false;
	}
	const uint32_t interpolatedFrames = requestedInterpolations;
	impl->multiplier = _requestedMultiplier;

	DXGI_SWAP_CHAIN_DESC1 swapChainDesc{};
	_VRRPathAvailable(true);
	swapChainDesc.Width = impl->width;
	swapChainDesc.Height = impl->height;
	swapChainDesc.Format = ColorFormat(impl->hdrEnabled);
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapChainDesc.BufferCount = BUFFER_COUNT;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
	swapChainDesc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
		_vrr.CreationFlags();

	xefg_swapchain_d3d12_init_params_t initParams{};
	initParams.maxInterpolatedFrames = interpolatedFrames;
	initParams.uiMode = XEFG_SWAPCHAIN_UI_MODE_NONE;
	result = xefgSwapChainD3D12InitFromSwapChainDesc(
		impl->xefg, hwndAttach, &swapChainDesc, nullptr,
		impl->queue12.get(), impl->factory, &initParams);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("proxy swap-chain initialization failed", result);
		return false;
	}
	result = xefgSwapChainD3D12GetSwapChainPtr(
		impl->xefg, IID_PPV_ARGS(impl->swapChain.put()));
	if (!XeFGSucceeded(result) || !impl->swapChain) {
		LogXeFGResult("get proxy swap chain failed", result);
		return false;
	}
	// Validate the proxy's actual descriptor; preserve it for every resize.
	DXGI_SWAP_CHAIN_DESC1 actualDesc{};
	const HRESULT descHr = impl->swapChain->GetDesc1(&actualDesc);
	if (FAILED(descHr)) {
		Logger::Get().ComError("Get XeSSFG proxy swap-chain descriptor failed", descHr);
		return false;
	}
	_vrr.Created(actualDesc.Flags);
	_BindVRRSwapChain(impl->swapChain.get());
	if (impl->hdrEnabled) {
		HRESULT colorSpaceHr = impl->swapChain->SetColorSpace1(
			DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
		if (FAILED(colorSpaceHr)) {
			Logger::Get().ComError("Set XeSSFG HDR10/BT.2100 color space failed", colorSpaceHr);
			return false;
		}
		Logger::Get().Info("XeSSFG endpoint: format=R10G10B10A2_UNORM colorSpace=HDR10/BT.2100");
	}
	impl->swapChain->SetMaximumFrameLatency(1);
	impl->frameLatencyWaitableObject.reset(
		impl->swapChain->GetFrameLatencyWaitableObject());
	if (!impl->frameLatencyWaitableObject) {
		Logger::Get().Error("Get XeSSFG frame latency object failed");
		return false;
	}
	const HRESULT associationHr = impl->factory->MakeWindowAssociation(hwndAttach, DXGI_MWA_NO_ALT_ENTER);
	_vrr.AltEnterDisabled(SUCCEEDED(associationHr));
	_UpdateForegroundCompatibility();
	if (FAILED(associationHr)) Logger::Get().ComWarn("XeSSFG MakeWindowAssociation failed", associationHr);

	result = xefgSwapChainSetNumInterpolatedFrames(impl->xefg, interpolatedFrames);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("set requested interpolation count failed", result);
		return false;
	}
	result = xefgSwapChainSetEnabled(impl->xefg, true);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("enable failed", result);
		return false;
	}
	impl->frameGenerationEnabled = true;

	if (!CreateSizeDependentResources(*impl)) {
		return false;
	}

	_impl = std::move(impl);
	if (!_ResizeOverlaySurface()) {
		_impl.reset();
		return false;
	}
	Logger::Get().Info(fmt::format(
		"XeSSFG initialized: {}x{}, multiplier={}x, motion={}, flat depth, "
		"XeLL enabled, independent UI layer",
		_impl->width, _impl->height, _impl->multiplier,
		_impl->externalMotionEnabled ? "external optical flow" : "Zero-MV"));
	return true;
}

void XeSSFGPresenter::SetFrameGuidance(
	ID3D11Texture2D* motion,
	FrameGuidanceFrameId frameId,
	bool requiresHistoryReset,
	const RECT& destinationRect
) noexcept {
	if (!_impl || !_impl->externalMotionEnabled) {
		return;
	}
	Impl& impl = *_impl;
	impl.guidanceFrameId = frameId;
	impl.externalMotionValid = false;
	impl.externalMotionReset = true;
	const uint32_t slot = impl.activeSlot;
	if (!motion || !impl.motion11[slot] || !impl.motionUav11[slot] || frameId == 0 ||
		frameId <= impl.lastSubmittedGuidanceFrameId) {
		return;
	}

	D3D11_TEXTURE2D_DESC sourceDesc{};
	motion->GetDesc(&sourceDesc);
	const LONG destinationWidth = destinationRect.right - destinationRect.left;
	const LONG destinationHeight = destinationRect.bottom - destinationRect.top;
	if (sourceDesc.Format != DXGI_FORMAT_R16G16_FLOAT ||
		destinationRect.left < 0 || destinationRect.top < 0 ||
		destinationRect.right > static_cast<LONG>(impl.width) ||
		destinationRect.bottom > static_cast<LONG>(impl.height) ||
		destinationWidth != static_cast<LONG>(sourceDesc.Width) ||
		destinationHeight != static_cast<LONG>(sourceDesc.Height)) {
		Logger::Get().Warn(fmt::format(
			"XeSSFG motion frame mismatch: frameId={}, motion={}x{} format={}, "
			"destination={},{},{},{}; using Zero Motion",
			frameId, sourceDesc.Width, sourceDesc.Height,
			static_cast<uint32_t>(sourceDesc.Format),
			destinationRect.left, destinationRect.top,
			destinationRect.right, destinationRect.bottom));
		return;
	}

	if (impl.slotFenceValues[slot] > 0) {
		if (FAILED(impl.context11->Wait(impl.fence11.get(), impl.slotFenceValues[slot]))) {
			return;
		}
		impl.slotFenceValues[slot] = 0;
	}
	if (destinationRect.left != 0 || destinationRect.top != 0 ||
		static_cast<UINT>(destinationRect.right) != impl.width ||
		static_cast<UINT>(destinationRect.bottom) != impl.height) {
		static constexpr float ZERO[4]{};
		impl.context11->ClearUnorderedAccessViewFloat(impl.motionUav11[slot].get(), ZERO);
	}
	impl.context11->CopySubresourceRegion(
		impl.motion11[slot].get(), 0,
		static_cast<UINT>(destinationRect.left),
		static_cast<UINT>(destinationRect.top), 0,
		motion, 0, nullptr);
	impl.externalMotionValid = true;
	impl.externalMotionReset = requiresHistoryReset ||
		(impl.lastSubmittedGuidanceFrameId != 0 && frameId != impl.lastSubmittedGuidanceFrameId + 1);

}

bool XeSSFGPresenter::SetBaseFrameRateLimit(double baseFPS) noexcept {
	return _ApplyBaseFrameRateLimit(baseFPS, false);
}

bool XeSSFGPresenter::_ApplyBaseFrameRateLimit(double baseFPS, bool alreadyDrained) noexcept {
	if (!_impl) return false;
	auto& impl = *_impl;
	impl.baseFrameRateLimit = baseFPS;
	const double outputFPS = impl.idleGenerationSuspended ? 0 :
		baseFPS * (impl.frameGenerationEnabled ? impl.multiplier : 1u);
	const uint32_t intervalUs = outputFPS > 0 ?
		static_cast<uint32_t>(std::max(1.0, std::round(1'000'000.0 / outputFPS))) : 0;
	if (intervalUs == impl.limiterIntervalUs && impl.limiterEnabled == !impl.idleGenerationSuspended) return true;
	// Only configuration changes drain outstanding work, never every frame.
	if (!alreadyDrained) {
		const HRESULT frontendWait = _WaitForGpu();
		if (FAILED(frontendWait)) return impl.Fail("XeSSFG frame limit render fence failed", frontendWait);
		if (!WaitForQueue(impl)) return false;
	}
	xell_sleep_params_t params{};
	params.bLowLatencyMode = !impl.idleGenerationSuspended;
	params.minimumIntervalUs = intervalUs;
	const auto result = xellSetSleepMode(impl.xell, &params);
	if (!XeLLSucceeded(result)) {
		Logger::Get().Error(fmt::format("XeLL input frame limit failed ({})", static_cast<int32_t>(result)));
		return false;
	}
	impl.limiterIntervalUs = intervalUs;
	impl.limiterEnabled = !impl.idleGenerationSuspended;
	Logger::Get().Info(fmt::format("XeLL input pacing: baseTarget={:.3f} outputTarget={:.3f} intervalUs={} VRR={}",
		baseFPS, outputFPS, intervalUs, ScalingWindow::Get().Options().isVRREnabled));
	return true;
}

void XeSSFGPresenter::SetSourceTiming(uint64_t frameId, uint64_t sequence,
	uint64_t generation, int64_t timestamp100ns) noexcept {
	if (!_impl) return;
	if (sequence != _impl->sourceSample.sequence || generation != _impl->sourceSample.generation)
		XeSSFGCompatibility::Pacing::outputProfiler.Reset(false);
	if (frameId != _impl->sourceSample.frameId || generation != _impl->sourceSample.generation) {
		const double now = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		_impl->sourceReceiveIntervalMs = _impl->sourceReceivedAtMs > 0 ? now - _impl->sourceReceivedAtMs : 0;
		_impl->sourceReceivedAtMs = now;
	}
	_impl->sourceSample = {frameId, sequence, generation, timestamp100ns};
}

bool XeSSFGPresenter::BeginFrame(winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv, POINT& drawOffset) noexcept {
	return _BeginFrame(frameTex, frameRtv, drawOffset, false);
}

bool XeSSFGPresenter::BeginIdleFrame(winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv, POINT& drawOffset) noexcept {
	return _BeginFrame(frameTex, frameRtv, drawOffset, true);
}

bool XeSSFGPresenter::_BeginFrame(winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv, POINT& drawOffset, bool idle) noexcept {
	if (!_impl || _impl->fatal || !_impl->color11[0] || !_impl->colorRtv11[0]) {
		return false;
	}
	Impl& impl = *_impl;
	if (idle) XeSSFGCompatibility::Pacing::outputProfiler.SetActive(false);
	if (impl.frameGenerationEnabled && idle != impl.idleGenerationSuspended) {
		// Toggle only on entering/leaving idle, never on every cached present.
		const HRESULT frontendWait = _WaitForGpu();
		if (FAILED(frontendWait)) return impl.Fail("XeSSFG idle transition render fence failed", frontendWait);
		if (!WaitForQueue(impl)) return impl.Fail("XeSSFG idle transition queue timed out");
		// XeLL must be enabled before enabling FG. When entering idle,
		// disable FG first, then remove XeLL low-latency/limiter pacing.
		if (!idle) {
			impl.idleGenerationSuspended = false;
			if (!_ApplyBaseFrameRateLimit(impl.baseFrameRateLimit, true)) return impl.Fail("XeLL resume failed");
		}
		const auto result = xefgSwapChainSetEnabled(impl.xefg, !idle);
		if (!XeFGSucceeded(result)) { LogXeFGResult("idle transition failed", result); return impl.Fail("XeSSFG idle transition failed"); }
		impl.idleGenerationSuspended = idle;
		if (idle && !_ApplyBaseFrameRateLimit(impl.baseFrameRateLimit, true)) return impl.Fail("XeLL idle configuration failed");
		impl.resetHistory = true;
		impl.timing.Reset();
		impl.consecutiveSyncPresentStalls = 0;
		impl.drainCooldownFrames = 0;
		impl.extraWaitMs = 0;
		if (impl.compatibility.Patched()) impl.compatibility.Reset();
	}
	impl.idlePresentation = idle;
	const DWORD capacity = impl.frameLatencyGate.TryAcquire(impl.frameLatencyWaitableObject.get());
	if (capacity == WAIT_TIMEOUT) {
		const auto now = std::chrono::steady_clock::now();
		if (impl.capacityWaitStarted == std::chrono::steady_clock::time_point{}) impl.capacityWaitStarted = now;
		if (now - impl.capacityWaitStarted >= std::chrono::seconds(3)) return impl.Fail("XeSSFG frame capacity stalled for 3 seconds");
		return false;
	}
	impl.capacityWaitStarted = {};
	if (capacity != WAIT_OBJECT_0) {
		Logger::Get().Win32Error("XeSSFG frame latency wait failed");
		return impl.Fail("XeSSFG frame capacity wait failed");
	}
	const auto sleepStart = std::chrono::steady_clock::now();
	// Keep the SDK marker lifecycle even with XeLL pacing disabled.
	xellSleep(impl.xell, impl.frameId);
	impl.xellWaitMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sleepStart).count();
	xellAddMarkerData(impl.xell, impl.frameId, XELL_INPUT_SAMPLE);
	xellAddMarkerData(impl.xell, impl.frameId, XELL_SIMULATION_START);
	const uint32_t slot = impl.activeSlot;
	if (impl.slotFenceValues[slot] > 0) {
		const HRESULT waitHr = impl.context11->Wait(impl.fence11.get(), impl.slotFenceValues[slot]);
		if (FAILED(waitHr)) {
			return impl.Fail("XeSSFG slot fence wait failed", waitHr);
		}
		impl.slotFenceValues[slot] = 0;
	}
	impl.context11->DiscardView(impl.colorRtv11[slot].get());
	drawOffset = {};
	frameTex = impl.color11[slot];
	frameRtv = impl.colorRtv11[slot];
	return true;
}

bool XeSSFGPresenter::HasFatalError() const noexcept { return _impl && _impl->fatal; }
void XeSSFGPresenter::SetProfilerEnabled(bool enabled) noexcept {
	if (!_impl) return;
	if (enabled != _impl->profilerEnabled) _impl->outputTimingLogged = false;
	_impl->profilerEnabled = enabled;
	XeSSFGCompatibility::Pacing::outputProfiler.SetActive(enabled && _impl->compatibility.ObservesOutput() &&
		!_impl->idlePresentation && !_impl->idleGenerationSuspended);
}
PresentationIntervals XeSSFGPresenter::TakePresentationIntervals() noexcept {
	if (!_impl || !_impl->profilerEnabled || !_impl->compatibility.ObservesOutput()) return {};
	auto intervals = XeSSFGCompatibility::Pacing::outputProfiler.Take();
	if (intervals.count && !_impl->outputTimingLogged) {
		double total = 0, peak = 0;
		for (size_t i = 0; i < intervals.count; ++i) {
			const auto& sample = intervals.samples[i];
			const double ms = std::chrono::duration<double, std::milli>(sample.end - sample.begin).count();
			total += ms; peak = std::max(peak, ms);
		}
		Logger::Get().Info(fmt::format("XeSSFG profiler output intervals: samples={} meanMs={:.3f} peakMs={:.3f} (native submissions)",
			intervals.count, total / static_cast<double>(intervals.count), peak));
		_impl->outputTimingLogged = true;
	}
	return intervals;
}
float XeSSFGPresenter::LastFrameGenGpuMilliseconds() const noexcept {
	return _impl ? _impl->lastFgGpuMs.load(std::memory_order_relaxed) : 0.0f;
}
uint32_t XeSSFGPresenter::LastFrameGenSubFrames() const noexcept {
	return _impl && _impl->multiplier > 1 ? (_impl->multiplier - 1u) : 1u;
}
const PresenterFailure* XeSSFGPresenter::GetFailure() const noexcept { return _impl ? &_impl->failure : nullptr; }

bool XeSSFGPresenter::WaitForFrameCapacity(DWORD timeout) noexcept {
	if (!_impl) return false;
	DWORD result = WAIT_TIMEOUT;
	if (!_impl->frameLatencyGate.Wait(_impl->frameLatencyWaitableObject.get(), timeout, result)) return false;
	if (result == WAIT_FAILED) {
		Logger::Get().Win32Error("XeSSFG capacity event wait failed");
		return _impl->Fail("XeSSFG capacity event wait failed");
	}
	return true;
}

bool XeSSFGPresenter::HasIndependentOverlay() const noexcept {
	return _impl && _impl->overlayDCompSurface;
}

bool XeSSFGPresenter::BeginOverlayFrame(
	winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
	POINT& drawOffset
) noexcept {
	if (!_impl || !_impl->overlayDCompSurface || _impl->overlayDrawActive) {
		return false;
	}
	Impl& impl = *_impl;
	HRESULT hr = impl.overlayDCompSurface->BeginDraw(
		nullptr, IID_PPV_ARGS(&frameTex), &drawOffset);
	if (FAILED(hr)) {
		Logger::Get().ComError("Begin XeSSFG independent UI draw failed", hr);
		return false;
	}
	impl.overlayDrawActive = true;
	if (impl.overlayCachedTex != frameTex.get() || !impl.overlayCachedRtv) {
		impl.overlayCachedTex = nullptr;
		impl.overlayCachedRtv = nullptr;
		hr = impl.device11->CreateRenderTargetView(
			frameTex.get(), nullptr, impl.overlayCachedRtv.put());
		if (FAILED(hr)) {
			impl.overlayDCompSurface->EndDraw();
			impl.overlayDrawActive = false;
			Logger::Get().ComError("Create XeSSFG independent UI RTV failed", hr);
			return false;
		}
		impl.overlayCachedTex = frameTex.get();
	}
	frameRtv = impl.overlayCachedRtv;
	return true;
}

bool XeSSFGPresenter::EndOverlayFrame() noexcept {
	if (!_impl || !_impl->overlayDrawActive) {
		return false;
	}
	Impl& impl = *_impl;
	impl.overlayDrawActive = false;
	HRESULT hr = impl.overlayDCompSurface->EndDraw();
	if (SUCCEEDED(hr)) {
		hr = impl.overlayDCompDevice->Commit();
	}
	if (FAILED(hr)) {
		Logger::Get().ComError("Commit XeSSFG independent UI frame failed", hr);
		return false;
	}
	return true;
}

static void SetIdentity(float matrix[16]) noexcept {
	for (uint32_t row = 0; row < 4; ++row) {
		for (uint32_t column = 0; column < 4; ++column) {
			matrix[row * 4 + column] = row == column ? 1.0f : 0.0f;
		}
	}
}

bool XeSSFGPresenter::EndFrame(bool waitForGpu) noexcept {
	if (!_impl) {
		return false;
	}
	Impl& impl = *_impl;
	impl.frameLatencyGate.Reset();
	xellAddMarkerData(impl.xell, impl.frameId, XELL_SIMULATION_END);
	xellAddMarkerData(impl.xell, impl.frameId, XELL_RENDERSUBMIT_START);

	const uint64_t inputReady = ++impl.fenceValue;
	HRESULT hr = impl.context11->Signal(impl.fence11.get(), inputReady);
	if (FAILED(hr)) return impl.Fail("XeSSFG frame resource command failed", hr);
	impl.context11->Flush();
	hr = impl.queue12->Wait(impl.fence12.get(), inputReady);
	if (FAILED(hr)) return impl.Fail("XeSSFG input fence handoff failed", hr);

	const uint32_t bufferIndex = impl.swapChain->GetCurrentBackBufferIndex();
	if (bufferIndex >= BUFFER_COUNT) return impl.Fail("XeSSFG invalid back buffer index");
	if (!WaitForFence(impl, impl.allocatorFenceValues[bufferIndex])) {
		return impl.Fail("XeSSFG command allocator wait timed out");
	}
	if (impl.slotHasTs[bufferIndex] && impl.timestampMapped && impl.timestampFrequency > 0) {
		const uint32_t base = bufferIndex * 2u;
		const uint64_t t0 = impl.timestampMapped[base + 0];
		const uint64_t t1 = impl.timestampMapped[base + 1];
		if (t1 >= t0) {
			const double ms = double(t1 - t0) * 1000.0 / double(impl.timestampFrequency);
			if (ms >= 0.0 && ms < 250.0) {
				impl.lastFgGpuMs.store(static_cast<float>(ms), std::memory_order_relaxed);
			}
		}
		impl.slotHasTs[bufferIndex] = 0;
	}
	hr = impl.allocators12[bufferIndex]->Reset();
	if (SUCCEEDED(hr)) {
		hr = impl.commandList12->Reset(impl.allocators12[bufferIndex].get(), nullptr);
	}
	if (FAILED(hr)) return impl.Fail("XeSSFG frame resource command failed", hr);

	const uint32_t slot = impl.activeSlot;
	D3D12_RESOURCE_BARRIER barriers[2]{};
	barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barriers[0].Transition = {
		impl.color12[slot].get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE
	};
	barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barriers[1].Transition = {
		impl.backBuffers[bufferIndex].get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST
	};
	impl.commandList12->ResourceBarrier(2, barriers);
	impl.commandList12->CopyResource(
		impl.backBuffers[bufferIndex].get(), impl.color12[slot].get());
	for (D3D12_RESOURCE_BARRIER& barrier : barriers) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	}
	impl.commandList12->ResourceBarrier(2, barriers);
	const bool recordQueueTs = impl.profilerEnabled && !impl.idlePresentation && impl.frameGenerationEnabled &&
		impl.timestampHeap12 && impl.timestampReadback12 && impl.timestampMapped &&
		impl.timestampFrequency > 0 && impl.postCommandList12 && impl.postAllocators12[bufferIndex];
	if (recordQueueTs) {
		impl.commandList12->EndQuery(impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, bufferIndex * 2u);
	}
	hr = impl.commandList12->Close();
	if (FAILED(hr)) return impl.Fail("XeSSFG frame resource command failed", hr);
	ID3D12CommandList* lists[]{ impl.commandList12.get() };
	impl.queue12->ExecuteCommandLists(1, lists);

	if (impl.frameGenerationEnabled && !impl.idlePresentation) {
		xefg_swapchain_d3d12_resource_data_t motion{};
		motion.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
		motion.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
		motion.resourceSize = { impl.width, impl.height };
		motion.pResource = impl.externalMotionValid ?
			impl.motion12[slot].get() : impl.zeroMotion12.get();
		motion.incomingState = impl.externalMotionValid ?
			D3D12_RESOURCE_STATE_COMMON :
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		xefg_swapchain_result_t result = xefgSwapChainD3D12TagFrameResource(
			impl.xefg, nullptr, impl.frameId, &motion);

		xefg_swapchain_d3d12_resource_data_t depth{};
		depth.type = XEFG_SWAPCHAIN_RES_DEPTH;
		depth.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
		depth.resourceSize = { impl.width, impl.height };
		depth.pResource = impl.flatDepth12.get();
		depth.incomingState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		if (XeFGSucceeded(result)) {
			result = xefgSwapChainD3D12TagFrameResource(
				impl.xefg, nullptr, impl.frameId, &depth);
		}

		xefg_swapchain_frame_constant_data_t constants{};
		SetIdentity(constants.viewMatrix);
		SetIdentity(constants.projectionMatrix);
		constants.motionVectorScaleX = 1.0f;
		constants.motionVectorScaleY = 1.0f;
		constants.resetHistory =
			(impl.resetHistory || (impl.externalMotionEnabled && impl.externalMotionReset)) ? 1u : 0u;
		const auto now = std::chrono::steady_clock::now();
		if (impl.lastPresent.time_since_epoch().count() != 0) {
			if (now - impl.lastPresent >= std::chrono::milliseconds(500)) constants.resetHistory = 1;
			constants.frameRenderTime = static_cast<float>(
				std::chrono::duration<double, std::milli>(now - impl.lastPresent).count());
		}
		if (impl.compatibility.Patched()) {
			impl.sourceQueueMs = impl.sourceReceivedAtMs > 0 ?
				std::chrono::duration<double, std::milli>(now.time_since_epoch()).count() - impl.sourceReceivedAtMs : 0;
			const double minPeriodMs = impl.limiterEnabled && impl.baseFrameRateLimit > 0.0 ?
				1000.0 / impl.baseFrameRateLimit : 0.0;
			impl.timingEstimate = impl.timing.Submit(impl.sourceSample,
				std::chrono::duration<double, std::milli>(now.time_since_epoch()).count(), impl.extraWaitMs, minPeriodMs);
			if (impl.timingEstimate.reset || constants.resetHistory) {
				impl.compatibility.Reset();
				impl.consecutiveSyncPresentStalls = 0;
				impl.drainCooldownFrames = 0;
			}
			constants.resetHistory |= impl.timingEstimate.reset ? 1u : 0u;
			constants.frameRenderTime = static_cast<float>(impl.timingEstimate.fedMs);
			XeSSFGCompatibility::Pacing::sourcePeriodNs.store(
				static_cast<int64_t>(impl.timingEstimate.fedMs * 1000000),
				std::memory_order_relaxed);
		}
		if (XeFGSucceeded(result)) {
			result = xefgSwapChainTagFrameConstants(
				impl.xefg, impl.frameId, &constants);
		}
		if (XeFGSucceeded(result)) {
			result = xefgSwapChainSetPresentId(impl.xefg, impl.frameId);
		}
		if (!XeFGSucceeded(result)) {
			LogXeFGResult("frame resource tagging failed", result);
			impl.resetHistory = true;
		} else {
			impl.resetHistory = false;
		}
	}

	if (impl.idlePresentation) {
		const auto result = xefgSwapChainSetPresentId(impl.xefg, impl.frameId);
		if (!XeFGSucceeded(result)) { LogXeFGResult("idle present ID failed", result); return impl.Fail("XeSSFG idle present ID failed"); }
	}

	xellAddMarkerData(impl.xell, impl.frameId, XELL_RENDERSUBMIT_END);
	xellAddMarkerData(impl.xell, impl.frameId, XELL_PRESENT_START);
	const auto presentStart = std::chrono::steady_clock::now();
	const auto tracePresent = FrameTrace::Tick();
	const auto extraBefore = XeSSFGCompatibility::Pacing::extraWaitNs.load(std::memory_order_relaxed);
	SetProfilerEnabled(impl.profilerEnabled);
	hr = _PresentWithVRR(impl.swapChain.get(), false);
	impl.presentMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - presentStart).count();
	impl.extraWaitMs = static_cast<double>(XeSSFGCompatibility::Pacing::extraWaitNs.load(std::memory_order_relaxed) - extraBefore) / 1000000.0;
	if (hr == S_OK && impl.frameGenerationEnabled && !impl.idlePresentation && impl.compatibility.Patched()) {
		if (impl.drainCooldownFrames > 0) --impl.drainCooldownFrames;
		if (impl.extraWaitMs >= 1.0 && impl.presentMs >= 4.0) {
			++impl.consecutiveSyncPresentStalls;
			if (impl.consecutiveSyncPresentStalls >= 3 && impl.drainCooldownFrames == 0) {
				impl.compatibility.DrainBurst();
				++impl.backpressureDrains;
				impl.consecutiveSyncPresentStalls = 0;
				impl.drainCooldownFrames = 12;
				if (impl.backpressureDrains <= 3 || impl.backpressureDrains % 60 == 0) {
					Logger::Get().Info(fmt::format(
						"XeSSFG backpressure drain triggered: count={} frame={} PresentMs={:.3f} extraWaitMs={:.3f} fedEstimateMs={:.3f}",
						impl.backpressureDrains, impl.frameId, impl.presentMs, impl.extraWaitMs, impl.timingEstimate.fedMs));
				}
			}
		} else {
			impl.consecutiveSyncPresentStalls = 0;
		}
	}
	FrameTrace::Presentation(tracePresent, FrameTrace::Tick(), hr,
		reinterpret_cast<uintptr_t>(impl.swapChain.get()));
	_lastPresentedFrameCount = hr == S_OK ? std::optional<uint32_t>(1) : std::optional<uint32_t>(0);
	xellAddMarkerData(impl.xell, impl.frameId, XELL_PRESENT_END);
	if (!impl.idlePresentation) impl.lastPresent = presentStart;
	if (SUCCEEDED(hr)) _lastSubmissionTime = std::chrono::steady_clock::now();

	if (FAILED(hr)) {
		Logger::Get().ComError("XeSSFG proxy Present failed", hr);
		impl.resetHistory = true;
	} else if (hr == S_OK && impl.frameGenerationEnabled && !impl.idlePresentation) {
		xefg_swapchain_present_status_t status{};
		const xefg_swapchain_result_t statusResult =
			xefgSwapChainGetLastPresentStatus(impl.xefg, &status);
		_lastPresentedFrameCount = statusResult == XEFG_SWAPCHAIN_RESULT_SUCCESS ?
			std::optional<uint32_t>(status.framesPresented) : std::nullopt;
		if (statusResult == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
			impl.sdkFrames += status.framesPresented;
			++impl.sdkSamples;
			impl.sdkMotionSamples += impl.externalMotionValid && !impl.externalMotionReset;
			impl.partialBursts += status.framesPresented != impl.multiplier;
		}
		const bool traceStartup = impl.startupTrace && impl.frameId <= 240;
		if (traceStartup) {
			Logger::Get().Info(fmt::format("XeSSFG startup: frame={} rtss={} medianNs={} unitNs={} deadlineShiftNs={} (latest worker snapshot)",
				impl.frameId, GetModuleHandleW(L"RTSSHooks64.dll") != nullptr,
				XeSSFGCompatibility::Pacing::diagnosticMedianNs.load(), XeSSFGCompatibility::Pacing::diagnosticUnitNs.load(),
				XeSSFGCompatibility::Pacing::diagnosticDeadlineShiftNs.load()));
		}
		if (traceStartup || impl.frameId % 120 == 0) {
			Logger::Get().Info(fmt::format(
				"XeSSFG SDK output: requested={}x frames={} submissions={} partialBursts={} lastFrames={} lastFGResult={} motionFrames={} (not display events)",
				impl.multiplier, impl.sdkFrames, impl.sdkSamples, impl.partialBursts,
				status.framesPresented, static_cast<int>(status.frameGenResult), impl.sdkMotionSamples));
		}
		if (impl.compatibility.Patched() && (traceStartup || impl.frameId % 120 == 0)) {
			const auto outputs = XeSSFGCompatibility::Pacing::ReadOutputStats();
			Logger::Get().Info(fmt::format("XeSSFG provider submission gaps: samples={} P50={:.3f} P95={:.3f} P99={:.3f} ms; receiveIntervalMs={:.3f} frontendQueueMs={:.3f} (not display events)",
				outputs.count, outputs.p50, outputs.p95, outputs.p99, impl.sourceReceiveIntervalMs, impl.sourceQueueMs));
			Logger::Get().Info(fmt::format(
				"XeSSFG experimental: sourceFrame={} captureSeq={} generation={} timingReset={} sourceMs={:.3f} submitMs={:.3f} fedEstimateMs={:.3f} captureEstimate={} XeLLms={:.3f} PresentMs={:.3f} extraWaitMs={:.3f} SDKframes={}/{} partialBursts={} providerCalls={} schedulerCalls={} backpressureDrains={} (not display events)",
				impl.sourceSample.frameId, impl.sourceSample.sequence, impl.sourceSample.generation,
				impl.timingEstimate.reset, impl.timingEstimate.sourceMs, impl.timingEstimate.submitMs,
				impl.timingEstimate.fedMs, impl.timingEstimate.captured, impl.xellWaitMs, impl.presentMs,
				impl.extraWaitMs, impl.sdkFrames, impl.sdkSamples, impl.partialBursts,
				XeSSFGCompatibility::Pacing::outputCalls.load(), XeSSFGCompatibility::Pacing::schedulerCalls.load(),
				impl.backpressureDrains));
		}
		if (!XeFGSucceeded(statusResult) || status.frameGenResult < 0) {
			++impl.consecutiveFailures;
			if (impl.consecutiveFailures == 1 || impl.consecutiveFailures == 3) {
				LogXeFGResult("frame generation failed", !XeFGSucceeded(statusResult) ? statusResult : status.frameGenResult);
			}
			impl.resetHistory = true;
			if (impl.consecutiveFailures >= 3) {
				xefgSwapChainSetEnabled(impl.xefg, false);
				impl.frameGenerationEnabled = false;
				Logger::Get().Error(
					"XeSSFG disabled for this scaling session after repeated failures");
			}
		} else {
			impl.consecutiveFailures = 0;
		}
	}

	if (recordQueueTs && SUCCEEDED(hr)) {
		if (SUCCEEDED(impl.postAllocators12[bufferIndex]->Reset()) &&
			SUCCEEDED(impl.postCommandList12->Reset(impl.postAllocators12[bufferIndex].get(), nullptr))) {
			const uint32_t base = bufferIndex * 2u;
			impl.postCommandList12->EndQuery(impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 1);
			impl.postCommandList12->ResolveQueryData(
				impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, base, 2,
				impl.timestampReadback12.get(), base * sizeof(uint64_t));
			if (SUCCEEDED(impl.postCommandList12->Close())) {
				ID3D12CommandList* postLists[]{ impl.postCommandList12.get() };
				impl.queue12->ExecuteCommandLists(1, postLists);
				impl.slotHasTs[bufferIndex] = 1;
			}
		}
	}
	const uint64_t copyDone = ++impl.fenceValue;
	HRESULT syncResult = impl.queue12->Signal(impl.fence12.get(), copyDone);
	if (FAILED(syncResult)) {
		Logger::Get().ComError("XeSSFG post-present input synchronization failed", syncResult);
		impl.resetHistory = true;
		return impl.Fail("XeSSFG post-present synchronization failed", syncResult);
	}
	impl.slotFenceValues[slot] = copyDone;
	impl.allocatorFenceValues[bufferIndex] = copyDone;

	if (waitForGpu && !WaitForFence(impl, copyDone)) return impl.Fail("XeSSFG post-present fence timed out");
	impl.activeSlot = (slot + 1) % BUFFER_COUNT;
	if (!impl.idlePresentation && impl.externalMotionValid) {
		impl.lastSubmittedGuidanceFrameId = impl.guidanceFrameId;
	}
	impl.externalMotionValid = false;
	impl.externalMotionReset = true;
	++impl.frameId;
	return SUCCEEDED(hr) || impl.Fail("XeSSFG proxy Present failed", hr);
}

bool XeSSFGPresenter::OnResize() noexcept {
	if (!_impl) {
		return false;
	}
	Impl& impl = *_impl;
	const SIZE size = Win32Helper::GetSizeOfRect(ScalingWindow::Get().RendererRect());
	const uint32_t width = static_cast<uint32_t>(size.cx);
	const uint32_t height = static_cast<uint32_t>(size.cy);
	if (width == impl.width && height == impl.height) {
		return true;
	}

	XeSSFGCompatibility::Pacing::outputProfiler.SetActive(false);
	xefgSwapChainSetEnabled(impl.xefg, false);
	impl.frameGenerationEnabled = false;
	impl.timing.Reset();
	impl.consecutiveSyncPresentStalls = 0;
	impl.drainCooldownFrames = 0;
	impl.extraWaitMs = 0;
	if (impl.compatibility.Patched()) impl.compatibility.Reset();
	if (FAILED(_WaitForGpu()) || !WaitForQueue(impl)) {
		return false;
	}
	ReleaseSizeDependentResources(impl);
	impl.frameLatencyGate.Reset();
	impl.frameLatencyWaitableObject.reset();
	_RefreshVRREnvironment(true);
	const UINT flags = _vrr.ResizeFlags();
	HRESULT hr = impl.swapChain->ResizeBuffers(
		BUFFER_COUNT, width, height, ColorFormat(impl.hdrEnabled), flags);
	if (FAILED(hr)) {
		Logger::Get().ComError("Resize XeSSFG proxy swap chain failed", hr);
		return false;
	}
	if (impl.hdrEnabled) {
		hr = impl.swapChain->SetColorSpace1(
			DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
		if (FAILED(hr)) {
			Logger::Get().ComError(
				"Restore XeSSFG HDR10/BT.2100 color space after resize failed", hr);
			return false;
		}
	}
	impl.width = width;
	impl.height = height;
	impl.frameLatencyWaitableObject.reset(
		impl.swapChain->GetFrameLatencyWaitableObject());
	if (!impl.frameLatencyWaitableObject || !CreateSizeDependentResources(impl)) {
		return false;
	}
	impl.idleGenerationSuspended = false;
	if (!SetBaseFrameRateLimit(impl.baseFrameRateLimit)) return impl.Fail("XeLL resize resume failed");
	const xefg_swapchain_result_t result = xefgSwapChainSetEnabled(impl.xefg, true);
	if (!XeFGSucceeded(result)) {
		LogXeFGResult("re-enable after resize failed", result);
		return false;
	}
	impl.frameGenerationEnabled = true;
	impl.idleGenerationSuspended = impl.idlePresentation = false;
	impl.resetHistory = true;
	impl.consecutiveFailures = 0;
	return _ResizeOverlaySurface();
}

}

#else

namespace Magpie {

struct XeSSFGPresenter::Impl {};
XeSSFGPresenter::XeSSFGPresenter(
	XeSSFGVariant variant,
	uint32_t requestedMultiplier,
	bool useExternalMotion
) :
	_variant(variant),
	_requestedMultiplier(requestedMultiplier),
	_useExternalMotion(useExternalMotion),
	_initializationError(requestedMultiplier > 2 ?
		ScalingError::XeSSMfgUnsupported : ScalingError::ScalingFailedGeneral) {}
XeSSFGPresenter::~XeSSFGPresenter() noexcept = default;
bool XeSSFGPresenter::_Initialize(HWND) noexcept {
	_initializationContext = "XeSS Frame Generation is disabled in this build";
	Logger::Get().Error(_initializationContext);
	return false;
}
void XeSSFGPresenter::SetSourceTiming(uint64_t, uint64_t, uint64_t, int64_t) noexcept {}

bool XeSSFGPresenter::BeginFrame(
	winrt::com_ptr<ID3D11Texture2D>&,
	winrt::com_ptr<ID3D11RenderTargetView>&,
	POINT&) noexcept {
	return false;
}
bool XeSSFGPresenter::BeginIdleFrame(winrt::com_ptr<ID3D11Texture2D>&, winrt::com_ptr<ID3D11RenderTargetView>&, POINT&) noexcept { return false; }
bool XeSSFGPresenter::_BeginFrame(winrt::com_ptr<ID3D11Texture2D>&, winrt::com_ptr<ID3D11RenderTargetView>&, POINT&, bool) noexcept { return false; }
bool XeSSFGPresenter::EndFrame(bool) noexcept { return false; }
void XeSSFGPresenter::SetProfilerEnabled(bool) noexcept {}
PresentationIntervals XeSSFGPresenter::TakePresentationIntervals() noexcept { return {}; }
float XeSSFGPresenter::LastFrameGenGpuMilliseconds() const noexcept { return 0.0f; }
uint32_t XeSSFGPresenter::LastFrameGenSubFrames() const noexcept { return 1; }
bool XeSSFGPresenter::SetBaseFrameRateLimit(double) noexcept { return false; }
bool XeSSFGPresenter::_ApplyBaseFrameRateLimit(double, bool) noexcept { return false; }
bool XeSSFGPresenter::HasFatalError() const noexcept { return false; }
const PresenterFailure* XeSSFGPresenter::GetFailure() const noexcept { return nullptr; }
bool XeSSFGPresenter::WaitForFrameCapacity(DWORD) noexcept { return false; }
void XeSSFGPresenter::SetFrameGuidance(
	ID3D11Texture2D*, FrameGuidanceFrameId, bool, const RECT&) noexcept {}
bool XeSSFGPresenter::HasIndependentOverlay() const noexcept { return false; }
bool XeSSFGPresenter::BeginOverlayFrame(
	winrt::com_ptr<ID3D11Texture2D>&,
	winrt::com_ptr<ID3D11RenderTargetView>&,
	POINT&) noexcept { return false; }
bool XeSSFGPresenter::EndOverlayFrame() noexcept { return false; }
bool XeSSFGPresenter::OnResize() noexcept { return false; }
bool XeSSFGPresenter::_ResizeOverlaySurface() noexcept { return false; }

}

#endif
