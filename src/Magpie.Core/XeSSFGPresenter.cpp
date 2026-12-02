#include "pch.h"
#include "XeSSFGPresenter.h"
#include "DeviceResources.h"
#include "Logger.h"
#include "ScalingWindow.h"
#include "Win32Helper.h"

#ifdef MP_ENABLE_XESS_FRAME_GENERATION
#include "GpuFenceWait.h"
#include "XeSSFGCompatibility.h"
#include "XeSSFGWorker.h"
#include <array>
#include <chrono>

namespace Magpie {

static constexpr uint32_t BUFFER_COUNT = XeSSFGWorker::BUFFER_COUNT;

static double QueryDisplayRefreshRate(HWND window) noexcept {
	MONITORINFOEXW monitorInfo{};
	monitorInfo.cbSize = sizeof(monitorInfo);
	const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
	if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) {
		return 0.0;
	}
	DEVMODEW mode{};
	mode.dmSize = sizeof(mode);
	if (!EnumDisplaySettingsW(monitorInfo.szDevice, ENUM_CURRENT_SETTINGS, &mode) ||
		mode.dmDisplayFrequency <= 1) {
		return 0.0;
	}
	return static_cast<double>(mode.dmDisplayFrequency);
}

struct XeSSFGPresenter::Impl {
	HWND hwndAttach = nullptr;
	HWND hwndHost = nullptr;
	ID3D11Device5* device11 = nullptr;
	ID3D11DeviceContext4* context11 = nullptr;
	IDXGIFactory7* factory = nullptr;
	uint32_t width = 0;
	uint32_t height = 0;
	bool hdrEnabled = false;
	bool externalMotionEnabled = false;
	bool benchmarkMode = false;
	double displayRefreshRate = 0.0;
	bool displayRefreshRateDirty = false;

	// UI-thread D3D11 interop ring (3 slots)
	std::array<winrt::com_ptr<ID3D11Texture2D>, BUFFER_COUNT> color11;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, BUFFER_COUNT> colorRtv11;
	std::array<winrt::com_ptr<ID3D11Texture2D>, BUFFER_COUNT> ui11;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, BUFFER_COUNT> uiRtv11;
	std::array<winrt::com_ptr<ID3D11Texture2D>, BUFFER_COUNT> motion11;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, BUFFER_COUNT> motionUav11;
	winrt::com_ptr<ID3D11Fence> fence11;       // D3D12 -> D3D11 completion
	winrt::com_ptr<ID3D11Fence> inputFence11;  // D3D11 -> D3D12 input ready
	uint64_t inputFenceValue = 0;
	uint32_t activeSlot = 0;

	// Per-frame UI-thread staging
	bool framePending = false;
	bool requestedIdle = false;
	bool uiActive = false;
	bool capacityBusy = false;
	bool profilerEnabled = false;
	bool hasCompletedWorkerPresent = false;
	double requestedBaseFPS = 0.0;
	XeSSFGSourceSample sourceSample{};
	double sourceReceivedAtMs = 0.0;
	double sourceReceiveIntervalMs = 0.0;
	FrameGuidanceFrameId lastSubmittedGuidanceFrameId = 0;
	bool externalMotionValid = false;
	bool externalMotionReset = true;
	FrameGuidanceFrameId pendingGuidanceFrameId = 0;

	std::chrono::steady_clock::time_point capacityWaitStarted{};
	std::chrono::steady_clock::time_point lastCapacityWarn{};

	bool uiFatal = false;
	PresenterFailure uiFailure{};

	std::unique_ptr<XeSSFGWorker> worker;

	bool FailUi(std::string_view context, HRESULT hr = E_FAIL) noexcept {
		uiFailure.Record(std::string(context), static_cast<uint32_t>(hr));
		Logger::Get().ComError(context, hr);
		uiFatal = true;
		return false;
	}
};

static bool CreateSharedD3D11Interop(
	XeSSFGPresenter::Impl& impl,
	std::array<wil::unique_handle, BUFFER_COUNT>& outColorHandles,
	std::array<wil::unique_handle, BUFFER_COUNT>& outUiHandles,
	std::array<wil::unique_handle, BUFFER_COUNT>& outMotionHandles
) noexcept {
	D3D11_TEXTURE2D_DESC colorDesc{};
	colorDesc.Width = impl.width;
	colorDesc.Height = impl.height;
	colorDesc.MipLevels = 1;
	colorDesc.ArraySize = 1;
	colorDesc.Format = XeSSFGWorker::ColorFormat(impl.hdrEnabled);
	colorDesc.SampleDesc.Count = 1;
	colorDesc.Usage = D3D11_USAGE_DEFAULT;
	colorDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	colorDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		HRESULT hr = impl.device11->CreateTexture2D(&colorDesc, nullptr, impl.color11[i].put());
		if (SUCCEEDED(hr)) {
			hr = impl.device11->CreateRenderTargetView(
				impl.color11[i].get(), nullptr, impl.colorRtv11[i].put());
		}
		winrt::com_ptr<IDXGIResource1> dxgiRes;
		if (SUCCEEDED(hr)) {
			hr = impl.color11[i]->QueryInterface(IID_PPV_ARGS(dxgiRes.put()));
		}
		HANDLE rawHandle = nullptr;
		if (SUCCEEDED(hr)) {
			hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &rawHandle);
		}
		if (FAILED(hr)) {
			Logger::Get().ComError("Create XeSSFG D3D11 shared output failed", hr);
			return false;
		}
		outColorHandles[i].reset(rawHandle);
	}

	D3D11_TEXTURE2D_DESC uiDesc{};
	uiDesc.Width = impl.width;
	uiDesc.Height = impl.height;
	uiDesc.MipLevels = 1;
	uiDesc.ArraySize = 1;
	uiDesc.Format = XeSSFGWorker::UiFormat(impl.hdrEnabled);
	uiDesc.SampleDesc.Count = 1;
	uiDesc.Usage = D3D11_USAGE_DEFAULT;
	uiDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	uiDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	static constexpr float ZERO[4]{};

	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		HRESULT hr = impl.device11->CreateTexture2D(&uiDesc, nullptr, impl.ui11[i].put());
		if (SUCCEEDED(hr)) {
			hr = impl.device11->CreateRenderTargetView(
				impl.ui11[i].get(), nullptr, impl.uiRtv11[i].put());
		}
		winrt::com_ptr<IDXGIResource1> dxgiRes;
		if (SUCCEEDED(hr)) {
			hr = impl.ui11[i]->QueryInterface(IID_PPV_ARGS(dxgiRes.put()));
		}
		HANDLE rawHandle = nullptr;
		if (SUCCEEDED(hr)) {
			hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &rawHandle);
		}
		if (FAILED(hr)) {
			Logger::Get().ComError("Create XeSSFG D3D11 shared UI failed", hr);
			return false;
		}
		outUiHandles[i].reset(rawHandle);
		impl.context11->ClearRenderTargetView(impl.uiRtv11[i].get(), ZERO);
	}

	if (!impl.externalMotionEnabled) {
		return true;
	}

	D3D11_TEXTURE2D_DESC motionDesc{};
	motionDesc.Width = impl.width;
	motionDesc.Height = impl.height;
	motionDesc.MipLevels = 1;
	motionDesc.ArraySize = 1;
	motionDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
	motionDesc.SampleDesc.Count = 1;
	motionDesc.Usage = D3D11_USAGE_DEFAULT;
	motionDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	motionDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		HRESULT hr = impl.device11->CreateTexture2D(&motionDesc, nullptr, impl.motion11[i].put());
		if (SUCCEEDED(hr)) {
			hr = impl.device11->CreateUnorderedAccessView(
				impl.motion11[i].get(), nullptr, impl.motionUav11[i].put());
		}
		winrt::com_ptr<IDXGIResource1> dxgiRes;
		if (SUCCEEDED(hr)) {
			hr = impl.motion11[i]->QueryInterface(IID_PPV_ARGS(dxgiRes.put()));
		}
		HANDLE rawHandle = nullptr;
		if (SUCCEEDED(hr)) {
			hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &rawHandle);
		}
		if (FAILED(hr)) {
			Logger::Get().ComError("Create XeSSFG D3D11 shared motion failed", hr);
			return false;
		}
		outMotionHandles[i].reset(rawHandle);
		impl.context11->ClearUnorderedAccessViewFloat(impl.motionUav11[i].get(), ZERO);
	}
	return true;
}

static void ReleaseSharedD3D11Interop(XeSSFGPresenter::Impl& impl) noexcept {
	impl.colorRtv11 = {};
	impl.color11 = {};
	impl.uiRtv11 = {};
	impl.ui11 = {};
	impl.motionUav11 = {};
	impl.motion11 = {};
	impl.activeSlot = 0;
}

XeSSFGPresenter::XeSSFGPresenter(
	XeSSFGVariant variant,
	uint32_t requestedMultiplier,
	bool useExternalMotion
) :
	_variant(variant),
	_requestedMultiplier(requestedMultiplier),
	_useExternalMotion(useExternalMotion),
	_initializationError(requestedMultiplier > 2
		? ScalingError::XeSSMfgUnsupported : ScalingError::ScalingFailedGeneral) {}

XeSSFGPresenter::~XeSSFGPresenter() noexcept {
	StopWorker();
	if (_impl) {
		_impl->worker.reset();
	}
}

void XeSSFGPresenter::_OnOutputEnvironmentChanged() noexcept {
	if (_impl) {
		_impl->displayRefreshRateDirty = true;
	}
}

void XeSSFGPresenter::BeginShutdown() noexcept {
	if (!_impl) return;
	if (_impl->worker) {
		_impl->worker->BeginShutdown();
	}
}

void XeSSFGPresenter::StopWorker() noexcept {
	if (!_impl || !_impl->worker) return;
	_impl->worker->StopAndDrain();
	_ConsumeWorkerFeedback();
}

void XeSSFGPresenter::_ConsumeWorkerFeedback() noexcept {
	if (!_impl || !_impl->worker) return;
	const XeSSFGWorker::WorkerFeedback fb = _impl->worker->ConsumeFeedback();
	if (fb.hasPresentResult) {
		_ApplyAsyncVRRPresentResult(fb.presentHr, fb.rejectedPresentFlags);
		_impl->hasCompletedWorkerPresent = true;
	}
	if (fb.hasPresentedFrameCount) {
		_lastPresentedFrameCount = fb.presentedFrameCount;
	}
	if (fb.hasSubmissionTime) {
		_lastSubmissionTime = fb.submissionTime;
	}
}

HRESULT XeSSFGPresenter::_CompleteWorkerPresent(
	void* context,
	IDXGISwapChain4* swapChain,
	const AsyncVRRPresentPlan& plan,
	bool& outRejectedPresentFlags
) noexcept {
	auto* self = static_cast<XeSSFGPresenter*>(context);
	return self->_CompleteAsyncVRRPresent(swapChain, plan, false, outRejectedPresentFlags);
}

bool XeSSFGPresenter::_Initialize(HWND hwndAttach) noexcept {
	if ((_variant == XeSSFGVariant::X2 && _requestedMultiplier != 2) ||
		(_variant == XeSSFGVariant::MultiFrame &&
			(_requestedMultiplier < 2 || _requestedMultiplier > 4))) {
		_initializationContext = fmt::format(
			"XeSSFG variant={} requested={}x is out of supported range",
			_variant == XeSSFGVariant::X2 ? "x2" : "MFG",
			_requestedMultiplier);
		Logger::Get().Error(_initializationContext);
		_initializationError = _variant == XeSSFGVariant::MultiFrame
			? ScalingError::XeSSMfgMultiplierUnsupported
			: ScalingError::ScalingFailedGeneral;
		return false;
	}

	auto impl = std::make_unique<Impl>();
	impl->hwndAttach = hwndAttach;
	impl->hwndHost = ScalingWindow::Get().Handle() ? ScalingWindow::Get().Handle() : hwndAttach;
	impl->device11 = _deviceResources->GetD3DDevice();
	impl->context11 = _deviceResources->GetD3DDC();
	impl->factory = _deviceResources->GetDXGIFactory();
	const SIZE size = Win32Helper::GetSizeOfRect(ScalingWindow::Get().RendererRect());
	if (size.cx <= 0 || size.cy <= 0) {
		return false;
	}
	impl->width = static_cast<uint32_t>(size.cx);
	impl->height = static_cast<uint32_t>(size.cy);
	impl->externalMotionEnabled = _useExternalMotion;
	const auto& options = ScalingWindow::Get().Options();
	impl->hdrEnabled = options.IsHdrCompatibilityEnabled();
	impl->benchmarkMode = options.IsBenchmarkMode();
	impl->displayRefreshRate = QueryDisplayRefreshRate(impl->hwndHost);

	// Create unidirectional shared fences (D3D11 side).
	HRESULT hr = impl->device11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(impl->fence11.put()));
	HANDLE rawDoneFence = nullptr;
	if (SUCCEEDED(hr)) hr = impl->fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &rawDoneFence);
	wil::unique_handle doneFenceHandle(rawDoneFence);
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG D3D11 shared completion fence failed", hr);
		return false;
	}

	hr = impl->device11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(impl->inputFence11.put()));
	HANDLE rawInputFence = nullptr;
	if (SUCCEEDED(hr)) hr = impl->inputFence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &rawInputFence);
	wil::unique_handle inputFenceHandle(rawInputFence);
	if (FAILED(hr)) {
		Logger::Get().ComError("Create XeSSFG D3D11 shared input fence failed", hr);
		return false;
	}

	std::array<wil::unique_handle, BUFFER_COUNT> colorHandles;
	std::array<wil::unique_handle, BUFFER_COUNT> uiHandles;
	std::array<wil::unique_handle, BUFFER_COUNT> motionHandles;
	if (!CreateSharedD3D11Interop(*impl, colorHandles, uiHandles, motionHandles)) {
		return false;
	}
	std::array<HANDLE, BUFFER_COUNT> rawColorHandles{};
	std::array<HANDLE, BUFFER_COUNT> rawUiHandles{};
	std::array<HANDLE, BUFFER_COUNT> rawMotionHandles{};
	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		rawColorHandles[i] = colorHandles[i].get();
		rawUiHandles[i] = uiHandles[i].get();
		rawMotionHandles[i] = motionHandles[i].get();
	}

	_VRRPathAvailable(true);
	impl->worker = std::make_unique<XeSSFGWorker>();
	XeSSFGWorker::InitParams initParams{
		.adapter = _deviceResources->GetGraphicsAdapter(),
		.factory = impl->factory,
		.hwndAttach = impl->hwndAttach,
		.hwndHost = impl->hwndHost,
		.width = impl->width,
		.height = impl->height,
		.variant = _variant,
		.requestedMultiplier = _requestedMultiplier,
		.useExternalMotion = _useExternalMotion,
		.hdrEnabled = impl->hdrEnabled,
		.benchmarkMode = impl->benchmarkMode,
		.displayRefreshRate = impl->displayRefreshRate,
		.vrrEnabled = _vrr.PresentFlags() != 0,
		.vrrCreationFlags = _vrr.CreationFlags(),
		.sharedDoneFenceHandle = doneFenceHandle.get(),
		.sharedInputFenceHandle = inputFenceHandle.get(),
		.completePresent = &_CompleteWorkerPresent,
		.completePresentContext = this
	};
	DXGI_SWAP_CHAIN_DESC1 actualDesc{};
	if (!impl->worker->Initialize(
		initParams, rawColorHandles, rawUiHandles, rawMotionHandles, actualDesc,
		_initializationError, _initializationContext)) {
		return false;
	}
	_vrr.Created(actualDesc.Flags);
	_BindVRRSwapChain(impl->worker->SwapChain());
	const HRESULT assocHr = impl->factory->MakeWindowAssociation(hwndAttach, DXGI_MWA_NO_ALT_ENTER);
	_vrr.AltEnterDisabled(SUCCEEDED(assocHr));
	_UpdateForegroundCompatibility();
	if (FAILED(assocHr)) {
		Logger::Get().ComWarn("XeSSFG MakeWindowAssociation failed", assocHr);
	}

	if (!impl->worker->StartThread()) {
		return false;
	}

	Logger::Get().Info(fmt::format(
		"XeSSFG initialized: {}x{}, multiplier={}x, motion={}, flat depth, "
		"XeLL enabled, native UI composition (uiMode={}), asyncWorker=true, displayHz={:.2f}",
		impl->width, impl->height, impl->worker->Multiplier(),
		impl->externalMotionEnabled ? "external optical flow" : "Zero-MV",
		impl->hdrEnabled ? "BACKBUFFER_HUDLESS_UITEXTURE" : "AUTO",
		impl->displayRefreshRate));
	_impl = std::move(impl);
	return true;
}

bool XeSSFGPresenter::_CheckFrameCapacity() noexcept {
	_ConsumeWorkerFeedback();
	if (!_impl || !_impl->worker) {
		return false;
	}
	Impl& impl = *_impl;
	impl.capacityBusy = false;
	if (HasFatalError()) {
		return false;
	}

	const uint64_t completed11 = impl.fence11->GetCompletedValue();
	if (completed11 == UINT64_MAX) {
		const HRESULT reason = impl.device11->GetDeviceRemovedReason();
		return impl.FailUi("XeSSFG D3D11 fence device removed",
			FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED);
	}

	const uint32_t slot = impl.activeSlot;
	const uint64_t requiredFence = impl.worker->SlotDoneFence(slot);
	const bool workerBusy = impl.worker->IsJobPending();
	const bool slotBusy = impl.worker->IsSlotInUse(slot) ||
		(requiredFence > 0 && completed11 < requiredFence);
	if (!workerBusy && !slotBusy) {
		impl.capacityWaitStarted = {};
		impl.lastCapacityWarn = {};
		return true;
	}

	// Verify D3D11/D3D12 device health before treating backpressure as busy.
	if (const HRESULT reason11 = impl.device11->GetDeviceRemovedReason(); FAILED(reason11)) {
		return impl.FailUi("XeSSFG D3D11 device lost while waiting for capacity", reason11);
	}
	if (const HRESULT reason12 = impl.worker->CheckDevice12Health(); FAILED(reason12)) {
		return impl.FailUi("XeSSFG D3D12 device lost while waiting for capacity", reason12);
	}

	impl.capacityBusy = true;
	impl.worker->NotifyUiWaitingForCapacity();
	const auto now = std::chrono::steady_clock::now();
	if (impl.capacityWaitStarted == std::chrono::steady_clock::time_point{}) {
		impl.capacityWaitStarted = now;
	} else if (now - impl.capacityWaitStarted >= std::chrono::seconds(2) &&
		(impl.lastCapacityWarn == std::chrono::steady_clock::time_point{} ||
			now - impl.lastCapacityWarn >= std::chrono::seconds(5))) {
		impl.lastCapacityWarn = now;
		Logger::Get().Warn(fmt::format(
			"XeSSFG frame capacity busy for {:.1f}s (GPU device healthy; workerBusy={} slot={} completed11={} required={})",
			std::chrono::duration<double>(now - impl.capacityWaitStarted).count(),
			workerBusy, slot, completed11, requiredFence));
	}
	return false;
}

bool XeSSFGPresenter::PrepareFrame() noexcept {
	return _CheckFrameCapacity();
}

bool XeSSFGPresenter::BeginFrame(
	winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
	POINT& drawOffset
) noexcept {
	return _BeginFrame(frameTex, frameRtv, drawOffset, false);
}

bool XeSSFGPresenter::BeginIdleFrame(
	winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
	POINT& drawOffset
) noexcept {
	return _BeginFrame(frameTex, frameRtv, drawOffset, true);
}

bool XeSSFGPresenter::_BeginFrame(
	winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
	POINT& drawOffset,
	bool idle
) noexcept {
	if (!_CheckFrameCapacity()) {
		return false;
	}
	Impl& impl = *_impl;
	const uint32_t slot = impl.activeSlot;
	const uint64_t requiredFence = impl.worker->SlotDoneFence(slot);
	if (requiredFence > 0) {
		const HRESULT waitHr = impl.context11->Wait(impl.fence11.get(), requiredFence);
		if (FAILED(waitHr)) {
			const HRESULT reason = impl.device11->GetDeviceRemovedReason();
			return impl.FailUi("XeSSFG slot fence wait failed", FAILED(reason) ? reason : waitHr);
		}
		impl.worker->ClearSlotDoneFenceIfMatches(slot, requiredFence);
	}
	frameTex = impl.color11[slot];
	frameRtv = impl.colorRtv11[slot];
	drawOffset = {};
	impl.framePending = true;
	impl.requestedIdle = idle;
	impl.uiActive = false;
	impl.externalMotionValid = false;
	impl.externalMotionReset = true;
	impl.pendingGuidanceFrameId = 0;
	return true;
}

void XeSSFGPresenter::SetSourceTiming(
	uint64_t frameId,
	uint64_t sequence,
	uint64_t generation,
	int64_t timestamp100ns
) noexcept {
	if (!_impl) return;
	if (sequence != _impl->sourceSample.sequence || generation != _impl->sourceSample.generation) {
		XeSSFGCompatibility::Pacing::outputProfiler.Reset(false);
	}
	if (frameId != _impl->sourceSample.frameId || generation != _impl->sourceSample.generation) {
		const double now = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		_impl->sourceReceiveIntervalMs = _impl->sourceReceivedAtMs > 0.0
			? (now - _impl->sourceReceivedAtMs) : 0.0;
		_impl->sourceReceivedAtMs = now;
	}
	_impl->sourceSample = { frameId, sequence, generation, timestamp100ns };
}

void XeSSFGPresenter::SetFrameGuidance(
	ID3D11Texture2D* motion,
	FrameGuidanceFrameId frameId,
	bool requiresHistoryReset,
	const RECT& destinationRect
) noexcept {
	if (!_impl || !_impl->externalMotionEnabled || HasFatalError()) {
		return;
	}
	Impl& impl = *_impl;
	impl.pendingGuidanceFrameId = frameId;
	impl.externalMotionValid = false;
	impl.externalMotionReset = true;
	const uint32_t slot = impl.activeSlot;
	if (!motion || !impl.motion11[slot] || !impl.motionUav11[slot] ||
		frameId == 0 || frameId <= impl.lastSubmittedGuidanceFrameId) {
		return;
	}

	D3D11_TEXTURE2D_DESC sourceDesc{};
	motion->GetDesc(&sourceDesc);
	const LONG destW = destinationRect.right - destinationRect.left;
	const LONG destH = destinationRect.bottom - destinationRect.top;
	if (sourceDesc.Format != DXGI_FORMAT_R16G16_FLOAT ||
		destinationRect.left < 0 || destinationRect.top < 0 ||
		destinationRect.right > static_cast<LONG>(impl.width) ||
		destinationRect.bottom > static_cast<LONG>(impl.height) ||
		destW != static_cast<LONG>(sourceDesc.Width) ||
		destH != static_cast<LONG>(sourceDesc.Height)) {
		Logger::Get().Warn(fmt::format(
			"XeSSFG motion frame mismatch: frameId={}, motion={}x{} format={}, "
			"destination={},{},{},{}; using Zero Motion",
			frameId, sourceDesc.Width, sourceDesc.Height,
			static_cast<uint32_t>(sourceDesc.Format),
			destinationRect.left, destinationRect.top,
			destinationRect.right, destinationRect.bottom));
		return;
	}

	const uint64_t slotFence = impl.worker->SlotDoneFence(slot);
	if (slotFence > 0) {
		const HRESULT waitHr = impl.context11->Wait(impl.fence11.get(), slotFence);
		if (FAILED(waitHr)) {
			const HRESULT reason = impl.device11->GetDeviceRemovedReason();
			impl.FailUi("XeSSFG motion slot fence wait failed", FAILED(reason) ? reason : waitHr);
			return;
		}
		impl.worker->ClearSlotDoneFenceIfMatches(slot, slotFence);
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

bool XeSSFGPresenter::EndFrame(bool waitForGpu) noexcept {
	if (!_impl || !_impl->worker || !_impl->framePending || HasFatalError()) {
		return false;
	}
	Impl& impl = *_impl;
	impl.framePending = false;

	if (impl.displayRefreshRateDirty) {
		impl.displayRefreshRate = QueryDisplayRefreshRate(impl.hwndHost);
		impl.displayRefreshRateDirty = false;
	}

	const uint32_t slot = impl.activeSlot;
	const uint64_t inputReady = ++impl.inputFenceValue;
	const HRESULT hr = impl.context11->Signal(impl.inputFence11.get(), inputReady);
	if (FAILED(hr)) {
		const HRESULT reason = impl.device11->GetDeviceRemovedReason();
		return impl.FailUi("XeSSFG frame resource command failed", FAILED(reason) ? reason : hr);
	}
	impl.context11->Flush();

	const AsyncVRRPresentPlan vrrPlan = _PrepareAsyncVRRPresent();
	XeSSFGWorker::PresentJob job{
		.slot = slot,
		.inputFence = inputReady,
		.requestedIdle = impl.requestedIdle,
		.waitForGpu = waitForGpu,
		.uiActive = impl.uiActive,
		.externalMotionValid = impl.externalMotionValid,
		.externalMotionReset = impl.externalMotionReset,
		.profilerEnabled = impl.profilerEnabled,
		.vrrEnabled = _vrr.PresentFlags() != 0,
		.displayRefreshRate = impl.displayRefreshRate,
		.requestedBaseFrameRateLimit = impl.requestedBaseFPS,
		.sourceReceiveIntervalMs = impl.sourceReceiveIntervalMs,
		.sourceReceivedAtMs = impl.sourceReceivedAtMs,
		.sourceSample = impl.sourceSample,
		.vrrPlan = vrrPlan
	};
	impl.uiActive = false;

	if (impl.externalMotionValid && impl.pendingGuidanceFrameId != 0) {
		impl.lastSubmittedGuidanceFrameId = impl.pendingGuidanceFrameId;
	}
	if (!impl.worker->SubmitJob(job)) {
		return false;
	}
	impl.activeSlot = (slot + 1u) % BUFFER_COUNT;

	if (!impl.hasCompletedWorkerPresent) {
		_lastPresentedFrameCount = impl.requestedIdle ? 1u : impl.worker->Multiplier();
		_lastSubmissionTime = std::chrono::steady_clock::now();
	}

	if (waitForGpu) {
		// Worker executes the abortable post-present fence wait itself when waitForGpu=true.
		impl.worker->WaitForIdle();
		_ConsumeWorkerFeedback();
		if (HasFatalError()) {
			return false;
		}
	}
	return true;
}

bool XeSSFGPresenter::OnResize() noexcept {
	if (!_impl || !_impl->worker || HasFatalError()) {
		return false;
	}
	Impl& impl = *_impl;
	const SIZE size = Win32Helper::GetSizeOfRect(ScalingWindow::Get().RendererRect());
	if (size.cx <= 0 || size.cy <= 0) {
		return false;
	}
	if (static_cast<uint32_t>(size.cx) == impl.width &&
		static_cast<uint32_t>(size.cy) == impl.height) {
		return true;
	}

	XeSSFGWorker::PauseGuard pause(*impl.worker);
	_ConsumeWorkerFeedback();
	if (HasFatalError()) {
		return false;
	}

	// Health-checked frontend D3D11 drain (up to 8s in 1s slices while GPU alive).
	static constexpr DWORD RESIZE_DRAIN_SLICE_MS = 1000;
	static constexpr DWORD RESIZE_DRAIN_MAX_MS = 8000;
	const ULONGLONG drainStart = GetTickCount64();
	for (;;) {
		const HRESULT waitHr = _WaitForGpu(RESIZE_DRAIN_SLICE_MS);
		if (SUCCEEDED(waitHr)) {
			break;
		}
		if (waitHr != HRESULT_FROM_WIN32(ERROR_TIMEOUT) ||
			FAILED(impl.device11->GetDeviceRemovedReason()) ||
			GetTickCount64() - drainStart >= RESIZE_DRAIN_MAX_MS) {
			return impl.FailUi("XeSSFG resize frontend GPU drain failed", waitHr);
		}
		Logger::Get().Warn("XeSSFG resize frontend GPU drain still waiting (device healthy)");
	}

	const uint64_t flushValue = ++impl.inputFenceValue;
	const HRESULT signalHr = impl.context11->Signal(impl.inputFence11.get(), flushValue);
	if (FAILED(signalHr)) {
		const HRESULT reason = impl.device11->GetDeviceRemovedReason();
		return impl.FailUi("XeSSFG resize input fence signal failed", FAILED(reason) ? reason : signalHr);
	}
	impl.context11->Flush();

	_RefreshVRREnvironment(true);
	impl.displayRefreshRate = QueryDisplayRefreshRate(impl.hwndHost);
	impl.displayRefreshRateDirty = false;
	impl.width = static_cast<uint32_t>(size.cx);
	impl.height = static_cast<uint32_t>(size.cy);
	impl.lastSubmittedGuidanceFrameId = 0;
	impl.capacityBusy = false;
	impl.capacityWaitStarted = {};
	impl.lastCapacityWarn = {};

	ReleaseSharedD3D11Interop(impl);
	std::array<wil::unique_handle, BUFFER_COUNT> colorHandles;
	std::array<wil::unique_handle, BUFFER_COUNT> uiHandles;
	std::array<wil::unique_handle, BUFFER_COUNT> motionHandles;
	if (!CreateSharedD3D11Interop(impl, colorHandles, uiHandles, motionHandles)) {
		return impl.FailUi("Create XeSSFG D3D11 interop resources after resize failed");
	}
	std::array<HANDLE, BUFFER_COUNT> rawColorHandles{};
	std::array<HANDLE, BUFFER_COUNT> rawUiHandles{};
	std::array<HANDLE, BUFFER_COUNT> rawMotionHandles{};
	for (uint32_t i = 0; i < BUFFER_COUNT; ++i) {
		rawColorHandles[i] = colorHandles[i].get();
		rawUiHandles[i] = uiHandles[i].get();
		rawMotionHandles[i] = motionHandles[i].get();
	}

	if (!impl.worker->Resize(
		flushValue, impl.width, impl.height, _vrr.ResizeFlags(),
		impl.displayRefreshRate, _vrr.PresentFlags() != 0,
		rawColorHandles, rawUiHandles, rawMotionHandles)) {
		return false;
	}
	return true;
}

bool XeSSFGPresenter::SetBaseFrameRateLimit(double baseFPS) noexcept {
	if (!_impl || HasFatalError()) {
		return false;
	}
	_impl->requestedBaseFPS = baseFPS;
	return !HasFatalError();
}

void XeSSFGPresenter::SetProfilerEnabled(bool enabled) noexcept {
	if (!_impl) return;
	_impl->profilerEnabled = enabled;
	if (_impl->worker) {
		_impl->worker->SetProfilerEnabled(enabled);
	}
}

PresentationIntervals XeSSFGPresenter::TakePresentationIntervals() noexcept {
	return (_impl && _impl->worker) ? _impl->worker->TakePresentationIntervals() : PresentationIntervals{};
}

float XeSSFGPresenter::LastFrameGenGpuMilliseconds() const noexcept {
	return (_impl && _impl->worker) ? _impl->worker->LastFrameGenGpuMilliseconds() : 0.0f;
}

uint32_t XeSSFGPresenter::LastFrameGenSubFrames() const noexcept {
	return (_impl && _impl->worker) ? _impl->worker->LastFrameGenSubFrames() : 1u;
}

bool XeSSFGPresenter::HasFatalError() const noexcept {
	return _impl && (_impl->uiFatal || (_impl->worker && _impl->worker->HasFatalError()));
}

const PresenterFailure* XeSSFGPresenter::GetFailure() const noexcept {
	if (!_impl) return nullptr;
	if (_impl->uiFatal && !_impl->uiFailure.context.empty()) {
		return &_impl->uiFailure;
	}
	return _impl->worker ? _impl->worker->GetFailure() : nullptr;
}

bool XeSSFGPresenter::WaitForFrameCapacity(DWORD) noexcept {
	return false;
}

bool XeSSFGPresenter::WasFrameCapacityBusy() const noexcept {
	return _impl && _impl->capacityBusy;
}

bool XeSSFGPresenter::HasNativeUiComposition() const noexcept {
	return _impl != nullptr;
}

bool XeSSFGPresenter::BeginNativeUiTarget(
	winrt::com_ptr<ID3D11Texture2D>& uiTex,
	winrt::com_ptr<ID3D11RenderTargetView>& uiRtv
) noexcept {
	if (!_impl || !_impl->framePending) {
		return false;
	}
	const uint32_t slot = _impl->activeSlot;
	uiTex = _impl->ui11[slot];
	uiRtv = _impl->uiRtv11[slot];
	return uiTex && uiRtv;
}

void XeSSFGPresenter::SetNativeUiActive(bool active) noexcept {
	if (_impl) {
		_impl->uiActive = active;
	}
}

bool XeSSFGPresenter::IsInIdlePassthrough() const noexcept {
	return _impl && _impl->worker && _impl->worker->IsInIdlePassthrough();
}

}
#else

namespace Magpie {

struct XeSSFGPresenter::Impl {};

XeSSFGPresenter::XeSSFGPresenter(XeSSFGVariant variant, uint32_t requestedMultiplier, bool useExternalMotion) :
	_variant(variant),
	_requestedMultiplier(requestedMultiplier),
	_useExternalMotion(useExternalMotion) {}

XeSSFGPresenter::~XeSSFGPresenter() noexcept = default;
bool XeSSFGPresenter::_Initialize(HWND) noexcept {
	Logger::Get().Error("XeSSFG is unavailable in this build (EnableXeSSFrameGeneration=false)");
	return false;
}
void XeSSFGPresenter::_OnOutputEnvironmentChanged() noexcept {}
bool XeSSFGPresenter::PrepareFrame() noexcept { return false; }
bool XeSSFGPresenter::BeginFrame(winrt::com_ptr<ID3D11Texture2D>&, winrt::com_ptr<ID3D11RenderTargetView>&, POINT&) noexcept { return false; }
bool XeSSFGPresenter::BeginIdleFrame(winrt::com_ptr<ID3D11Texture2D>&, winrt::com_ptr<ID3D11RenderTargetView>&, POINT&) noexcept { return false; }
bool XeSSFGPresenter::_BeginFrame(winrt::com_ptr<ID3D11Texture2D>&, winrt::com_ptr<ID3D11RenderTargetView>&, POINT&, bool) noexcept { return false; }
bool XeSSFGPresenter::EndFrame(bool) noexcept { return false; }
void XeSSFGPresenter::SetProfilerEnabled(bool) noexcept {}
PresentationIntervals XeSSFGPresenter::TakePresentationIntervals() noexcept { return {}; }
float XeSSFGPresenter::LastFrameGenGpuMilliseconds() const noexcept { return 0.0f; }
uint32_t XeSSFGPresenter::LastFrameGenSubFrames() const noexcept { return 1u; }
bool XeSSFGPresenter::SetBaseFrameRateLimit(double) noexcept { return false; }
bool XeSSFGPresenter::HasFatalError() const noexcept { return false; }
const PresenterFailure* XeSSFGPresenter::GetFailure() const noexcept { return nullptr; }
bool XeSSFGPresenter::WaitForFrameCapacity(DWORD) noexcept { return false; }
bool XeSSFGPresenter::WasFrameCapacityBusy() const noexcept { return false; }
void XeSSFGPresenter::SetSourceTiming(uint64_t, uint64_t, uint64_t, int64_t) noexcept {}
void XeSSFGPresenter::SetFrameGuidance(ID3D11Texture2D*, FrameGuidanceFrameId, bool, const RECT&) noexcept {}
bool XeSSFGPresenter::HasNativeUiComposition() const noexcept { return false; }
bool XeSSFGPresenter::BeginNativeUiTarget(winrt::com_ptr<ID3D11Texture2D>&, winrt::com_ptr<ID3D11RenderTargetView>&) noexcept { return false; }
void XeSSFGPresenter::SetNativeUiActive(bool) noexcept {}
bool XeSSFGPresenter::IsInIdlePassthrough() const noexcept { return false; }
bool XeSSFGPresenter::OnResize() noexcept { return false; }
void XeSSFGPresenter::BeginShutdown() noexcept {}
void XeSSFGPresenter::StopWorker() noexcept {}
bool XeSSFGPresenter::_CheckFrameCapacity() noexcept { return false; }
void XeSSFGPresenter::_ConsumeWorkerFeedback() noexcept {}
HRESULT XeSSFGPresenter::_CompleteWorkerPresent(void*, IDXGISwapChain4*, const AsyncVRRPresentPlan&, bool&) noexcept { return E_NOTIMPL; }

}
#endif
