#include "pch.h"
#include "IndependentOverlayLayer.h"
#include "DeviceResources.h"
#include "FrameTrace.h"
#include "Logger.h"
#include "OverlayDirtyRects.h"
#include "ScalingWindow.h"
#include <algorithm>
#include <chrono>
#ifdef MP_ENABLE_FRAME_TRACE
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
static HRESULT SafeGetOverlayFrameStatistics(IDXGISwapChain* sc, DXGI_FRAME_STATISTICS* stats) noexcept {
	if (!sc || !stats) return E_POINTER;
	__try {
		return sc->GetFrameStatistics(stats);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return static_cast<HRESULT>(0xE000C005L);
	}
}
#endif

namespace Magpie {

static LRESULT CALLBACK IndependentOverlayWndProc(
	HWND hWnd,
	UINT msg,
	WPARAM wParam,
	LPARAM lParam
) noexcept {
	switch (msg) {
	case WM_NCHITTEST:
		return HTTRANSPARENT;
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;
	default:
		return DefWindowProcW(hWnd, msg, wParam, lParam);
	}
}

static const wchar_t* RegisterIndependentOverlayClass() noexcept {
	static constexpr wchar_t CLASS_NAME[] = L"Magpie_IndependentOverlay";
	static ATOM registeredAtom = []() noexcept -> ATOM {
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.style = CS_HREDRAW | CS_VREDRAW;
		wc.lpfnWndProc = IndependentOverlayWndProc;
		wc.hInstance = wil::GetModuleInstanceHandle();
		wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		wc.lpszClassName = CLASS_NAME;
		return RegisterClassExW(&wc);
	}();
	return registeredAtom ? CLASS_NAME : nullptr;
}

static DXGI_FORMAT OverlaySwapChainFormat(bool hdrEnabled) noexcept {
	return hdrEnabled ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
}

static bool IsWindowAboveTarget(HWND window, HWND target) noexcept {
	for (HWND cur = GetWindow(target, GW_HWNDPREV); cur != nullptr; cur = GetWindow(cur, GW_HWNDPREV)) {
		if (cur == window) {
			return true;
		}
	}
	return false;
}

IndependentOverlayLayer::~IndependentOverlayLayer() noexcept {
	Destroy();
}

void IndependentOverlayLayer::BeginShutdown() noexcept {
	_stopping = true;
	_wakeRequested = false;
	_ownerHwnd = nullptr;
	if (_hwnd) {
		ShowWindow(_hwnd.get(), SW_HIDE);
	}
}

void IndependentOverlayLayer::Destroy() noexcept {
	BeginShutdown();
	_drawActive = false;
	_ReleaseSwapChain();
	_dcompVisual = nullptr;
	_dcompTarget = nullptr;
	_dcompDevice = nullptr;
	_hwnd.reset();
	_device11 = nullptr;
	_context11 = nullptr;
	_factory = nullptr;
	_width = 0;
	_height = 0;
	_supportsClearView = false;
	_dirtyRectsSupported = true;
}

void IndependentOverlayLayer::_ReleaseSwapChain() noexcept {
	if (_dcompVisual) {
		(void)_dcompVisual->SetContent(nullptr);
		if (_dcompDevice) {
			(void)_dcompDevice->Commit();
		}
	}
	_visualAttached = false;
	_needsFullPresent = true;
	_activeForceFull = true;
	_prevPresentedRects.clear();
	_activeDirtyRects.clear();
	_pendingNextPrevRects.clear();
	_backBufferRtv = nullptr;
	_backBuffer = nullptr;
	_waitableObject.reset();
	_latencyGate.Reset();
	_swapChain = nullptr;
}

bool IndependentOverlayLayer::_CreateSwapChain() noexcept {
	DXGI_SWAP_CHAIN_DESC1 csd{
		.Width = _width,
		.Height = _height,
		.Format = OverlaySwapChainFormat(_hdrEnabled),
		.SampleDesc = { .Count = 1 },
		.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
		.BufferCount = OVERLAY_BUFFER_COUNT,
		.Scaling = DXGI_SCALING_STRETCH,
		.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL,
		.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED,
		.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
	};
	winrt::com_ptr<IDXGISwapChain1> compSwapChain;
	HRESULT hr = _factory->CreateSwapChainForComposition(
		_device11, &csd, nullptr, compSwapChain.put());
	if (SUCCEEDED(hr)) {
		_swapChain = compSwapChain.try_as<IDXGISwapChain4>();
		if (!_swapChain) {
			hr = E_NOINTERFACE;
		}
	}
	if (SUCCEEDED(hr) && _hdrEnabled) {
		hr = _swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
	}
	if (SUCCEEDED(hr)) {
		hr = _swapChain->SetMaximumFrameLatency(
			std::max<uint32_t>(1u, OVERLAY_BUFFER_COUNT - 1u));
	}
	if (SUCCEEDED(hr)) {
		_waitableObject.reset(_swapChain->GetFrameLatencyWaitableObject());
		if (!_waitableObject) {
			hr = E_FAIL;
		}
	}
	if (SUCCEEDED(hr)) {
		hr = _swapChain->GetBuffer(0, IID_PPV_ARGS(_backBuffer.put()));
	}
	if (SUCCEEDED(hr)) {
		hr = _device11->CreateRenderTargetView(
			_backBuffer.get(), nullptr, _backBufferRtv.put());
	}
	if (SUCCEEDED(hr)) {
		hr = _dcompVisual->SetContent(_swapChain.get());
		if (SUCCEEDED(hr)) {
			hr = _dcompDevice->Commit();
		}
		if (SUCCEEDED(hr)) {
			_visualAttached = true;
		}
	}
	if (FAILED(hr)) {
		Logger::Get().ComError(
			fmt::format("{} CreateSwapChainForComposition failed", _logTag), hr);
		_ReleaseSwapChain();
		return false;
	}
	// Warm up the composition swap chain with a transparent frame before any
	// worker starts presenting, preventing RTSS font-atlas init races.
	if (_latencyGate.TryAcquire(_waitableObject.get(), 100) == WAIT_OBJECT_0) {
		static constexpr float CLEAR_COLOR[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		_context11->ClearRenderTargetView(_backBufferRtv.get(), CLEAR_COLOR);
		(void)_swapChain->Present(0, 0);
		_latencyGate.Reset();
	}
	_needsFullPresent = true;
	_activeForceFull = true;
	_dirtyRectsSupported = true;
	_prevPresentedRects.clear();
	_activeDirtyRects.clear();
	_pendingNextPrevRects.clear();
	SyncWindow();
	return true;
}

bool IndependentOverlayLayer::InitializeOrResize(
	const DeviceResources& deviceResources,
	HWND ownerHwnd,
	uint32_t width,
	uint32_t height,
	bool hdrEnabled,
	std::string_view logTag
) noexcept {
	if (_stopping || width == 0 || height == 0) {
		return false;
	}
	_device11 = deviceResources.GetD3DDevice();
	_context11 = deviceResources.GetD3DDC();
	_factory = deviceResources.GetDXGIFactory();
	_ownerHwnd = ownerHwnd;
	_width = width;
	_height = height;
	_hdrEnabled = hdrEnabled;
	_logTag = std::string(logTag.empty() ? "Overlay" : logTag);

	if (!_device11 || !_context11 || !_factory) {
		return false;
	}

	D3D11_FEATURE_DATA_D3D11_OPTIONS d3d11Opts{};
	_supportsClearView = SUCCEEDED(_device11->CheckFeatureSupport(
		D3D11_FEATURE_D3D11_OPTIONS, &d3d11Opts, sizeof(d3d11Opts))) &&
		(d3d11Opts.ClearView != FALSE);

	if (!_hwnd) {
		const wchar_t* className = RegisterIndependentOverlayClass();
		if (!className) {
			Logger::Get().Win32Error(fmt::format("Register {} independent overlay window class failed", _logTag));
			return false;
		}
		RECT rect = ScalingWindow::Get().RendererRect();
		if ((rect.right <= rect.left || rect.bottom <= rect.top) && _ownerHwnd) {
			GetWindowRect(_ownerHwnd, &rect);
		}
		const bool hostTopmost = _ownerHwnd && ((GetWindowExStyle(_ownerHwnd) & WS_EX_TOPMOST) != 0);
		const DWORD exStyle = WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT |
			WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | (hostTopmost ? WS_EX_TOPMOST : 0);
		_hwnd.reset(CreateWindowExW(
			exStyle,
			className,
			nullptr,
			WS_POPUP,
			rect.left,
			rect.top,
			std::max<LONG>(1, rect.right - rect.left),
			std::max<LONG>(1, rect.bottom - rect.top),
			_ownerHwnd,
			nullptr,
			wil::GetModuleInstanceHandle(),
			nullptr
		));
		if (!_hwnd) {
			Logger::Get().Win32Error(fmt::format("Create {} independent overlay window failed", _logTag));
			return false;
		}
		if (!SetLayeredWindowAttributes(_hwnd.get(), 0, 255, LWA_ALPHA)) {
			Logger::Get().Win32Warn(fmt::format("Set {} independent overlay layered attributes failed", _logTag));
		}
		DWORD ownerAffinity = WDA_NONE;
		if (_ownerHwnd && GetWindowDisplayAffinity(_ownerHwnd, &ownerAffinity) &&
			ownerAffinity == WDA_EXCLUDEFROMCAPTURE) {
			if (!SetWindowDisplayAffinity(_hwnd.get(), WDA_EXCLUDEFROMCAPTURE)) {
				Logger::Get().Win32Warn(fmt::format("Set {} independent overlay capture exclusion failed", _logTag));
			}
		}
		Logger::Get().Info(fmt::format(
			"{} independent overlay window created: overlayHwnd={:#x} owner={:#x} size={}x{} buffers={}",
			_logTag,
			reinterpret_cast<uintptr_t>(_hwnd.get()),
			reinterpret_cast<uintptr_t>(_ownerHwnd),
			rect.right - rect.left,
			rect.bottom - rect.top,
			OVERLAY_BUFFER_COUNT));
	}

	if (!_dcompDevice) {
		HRESULT hr = DCompositionCreateDevice3(
			_device11, IID_PPV_ARGS(_dcompDevice.put()));
		if (SUCCEEDED(hr)) {
			hr = _dcompDevice->CreateTargetForHwnd(
				_hwnd.get(), TRUE, _dcompTarget.put());
		}
		if (SUCCEEDED(hr)) {
			hr = _dcompDevice->CreateVisual(_dcompVisual.put());
		}
		if (SUCCEEDED(hr)) {
			hr = _dcompTarget->SetRoot(_dcompVisual.get());
		}
		if (FAILED(hr)) {
			Logger::Get().ComError(fmt::format("Create {} independent UI visual failed", _logTag), hr);
			return false;
		}
	}

	if (_swapChain) {
		_latencyGate.TryAcquire(_waitableObject.get(), 100);
		_context11->ClearState();
		_backBufferRtv = nullptr;
		_backBuffer = nullptr;
		_context11->Flush();
		HRESULT hr = _swapChain->ResizeBuffers(
			0,
			_width,
			_height,
			DXGI_FORMAT_UNKNOWN,
			DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
		);
		if (SUCCEEDED(hr)) {
			_latencyGate.Reset();
		}
		if (SUCCEEDED(hr) && _hdrEnabled) {
			hr = _swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
		}
		if (SUCCEEDED(hr)) {
			hr = _swapChain->GetBuffer(0, IID_PPV_ARGS(_backBuffer.put()));
		}
		if (SUCCEEDED(hr)) {
			hr = _device11->CreateRenderTargetView(
				_backBuffer.get(), nullptr, _backBufferRtv.put());
		}
		if (SUCCEEDED(hr)) {
			_needsFullPresent = true;
			_activeForceFull = true;
			_prevPresentedRects.clear();
			_activeDirtyRects.clear();
			_pendingNextPrevRects.clear();
			SyncWindow();
			return true;
		}
		Logger::Get().ComWarn(
			fmt::format("Resize {} independent UI swap chain failed; recreating once", _logTag), hr);
		_ReleaseSwapChain();
	}

	return _CreateSwapChain();
}

bool IndependentOverlayLayer::BeginFrame(
	winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
	POINT& drawOffset
) noexcept {
	if (!_swapChain || _drawActive) {
#ifdef MP_ENABLE_FRAME_TRACE
		if (_drawActive) {
			FrameTrace::Mark(FrameTrace::Event::OverlayBeginRejected, 3, 1);
		}
#endif
		return false;
	}
	const DWORD cap = _latencyGate.TryAcquire(_waitableObject.get(), 0);
	if (cap != WAIT_OBJECT_0) {
		if (cap == WAIT_TIMEOUT && !_visualAttached && _dcompVisual && _dcompDevice) {
			if (SUCCEEDED(_dcompVisual->SetContent(_swapChain.get())) &&
				SUCCEEDED(_dcompDevice->Commit())) {
				_visualAttached = true;
				SyncWindow();
			}
		}
#ifdef MP_ENABLE_FRAME_TRACE
		FrameTrace::Mark(FrameTrace::Event::OverlayBeginRejected, 2, static_cast<int64_t>(cap));
#endif
		if (cap == WAIT_FAILED) {
			Logger::Get().Win32Warn(fmt::format("{} independent UI latency wait failed", _logTag));
		}
		return false;
	}
	drawOffset = {};
	frameTex = _backBuffer;
	frameRtv = _backBufferRtv;
	_activeForceFull = true;
	_activeDirtyRects.clear();
	_pendingNextPrevRects.clear();
	_drawActive = true;
	return true;
}

void IndependentOverlayLayer::PrepareDirtyClear(
	std::span<const RECT> currentRects,
	bool forceFull
) noexcept {
	if (!_drawActive || !_backBufferRtv || !_context11) {
		return;
	}

	static constexpr float CLEAR_TRANSPARENT[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	const LONG w = static_cast<LONG>(_width);
	const LONG h = static_cast<LONG>(_height);

	auto setClampedCurrent = [&]() {
		_pendingNextPrevRects.clear();
		if (w <= 0 || h <= 0) {
			return;
		}
		_pendingNextPrevRects.reserve(currentRects.size());
		for (const RECT& r : currentRects) {
			if (r.right <= r.left || r.bottom <= r.top) {
				continue;
			}
			const RECT clamped{
				(std::max)(LONG{ 0 }, (std::min)(r.left, w)),
				(std::max)(LONG{ 0 }, (std::min)(r.top, h)),
				(std::max)(LONG{ 0 }, (std::min)(r.right, w)),
				(std::max)(LONG{ 0 }, (std::min)(r.bottom, h))
			};
			if (clamped.right > clamped.left && clamped.bottom > clamped.top) {
				_pendingNextPrevRects.push_back(clamped);
			}
		}
	};

	if (_needsFullPresent || forceFull || !_supportsClearView || !_dirtyRectsSupported) {
		_activeForceFull = true;
		_activeDirtyRects.clear();
		_context11->ClearRenderTargetView(_backBufferRtv.get(), CLEAR_TRANSPARENT);
		if (forceFull) {
			_pendingNextPrevRects.clear();
			if (w > 0 && h > 0) {
				_pendingNextPrevRects.push_back(RECT{ 0, 0, w, h });
			}
		} else {
			setClampedCurrent();
		}
		return;
	}

	OverlayDirtyRectPlan plan = CoalesceOverlayDirtyRects(currentRects, _prevPresentedRects, w, h);
	if (plan.useFullFrame) {
		_activeForceFull = true;
		_activeDirtyRects.clear();
		_context11->ClearRenderTargetView(_backBufferRtv.get(), CLEAR_TRANSPARENT);
	} else if (!plan.dirtyRects.empty()) {
		_activeForceFull = false;
		_activeDirtyRects = std::move(plan.dirtyRects);
		_context11->ClearView(
			_backBufferRtv.get(),
			CLEAR_TRANSPARENT,
			_activeDirtyRects.data(),
			static_cast<UINT>(_activeDirtyRects.size())
		);
	} else {
		_activeForceFull = false;
		_activeDirtyRects.clear();
	}
	setClampedCurrent();
}

bool IndependentOverlayLayer::EndFrame() noexcept {
	if (!_drawActive || !_swapChain) {
		return false;
	}
	_drawActive = false;

	const auto traceOverlayPresent = FrameTrace::Tick();
	HRESULT hr = S_OK;
	if (!_activeForceFull && _dirtyRectsSupported && !_activeDirtyRects.empty()) {
		DXGI_PRESENT_PARAMETERS pp{};
		pp.DirtyRectsCount = static_cast<UINT>(_activeDirtyRects.size());
		pp.pDirtyRects = _activeDirtyRects.data();
		hr = _swapChain->Present1(0, 0, &pp);
		if (hr == DXGI_ERROR_INVALID_CALL) {
			Logger::Get().ComWarn(
				fmt::format("{} independent UI Present1 dirty rects rejected; falling back to full Present", _logTag),
				hr);
			_dirtyRectsSupported = false;
			_needsFullPresent = true;
			hr = _swapChain->Present(0, 0);
		}
	} else {
		hr = _swapChain->Present(0, 0);
	}
	const auto traceOverlayEnd = FrameTrace::Tick();
	FrameTrace::OverlayPresentation(traceOverlayPresent, traceOverlayEnd, hr);

#ifdef MP_ENABLE_FRAME_TRACE
	if (FrameTrace::Enabled()) {
		const int64_t nowTick = traceOverlayEnd;
		DXGI_FRAME_STATISTICS stats{};
		const HRESULT fhr = SafeGetOverlayFrameStatistics(_swapChain.get(), &stats);
		if (SUCCEEDED(fhr)) {
			const int64_t syncTick = (stats.SyncQPCTime.QuadPart > 0 && stats.SyncQPCTime.QuadPart <= nowTick)
				? stats.SyncQPCTime.QuadPart : nowTick;
			FrameTrace::Record(FrameTrace::Event::OverlayFrameStats, syncTick, nowTick,
				FrameTrace::Frame(), static_cast<int64_t>(stats.PresentRefreshCount),
				static_cast<int64_t>(stats.PresentCount));
		} else {
			FrameTrace::Record(FrameTrace::Event::OverlayFrameStats, nowTick, nowTick,
				FrameTrace::Frame(), -1, static_cast<int64_t>(fhr));
		}
		if (_dcompDevice) {
			DCOMPOSITION_FRAME_STATISTICS dcompStats{};
			const HRESULT dhr = _dcompDevice->GetFrameStatistics(&dcompStats);
			if (SUCCEEDED(dhr)) {
				const int64_t lastTick = (dcompStats.lastFrameTime.QuadPart > 0)
					? dcompStats.lastFrameTime.QuadPart : nowTick;
				const int64_t curTick = (dcompStats.lastFrameTime.QuadPart > 0 &&
					dcompStats.currentTime.QuadPart >= dcompStats.lastFrameTime.QuadPart)
					? dcompStats.currentTime.QuadPart : lastTick;
				FrameTrace::Record(FrameTrace::Event::DCompFrameStats, lastTick, curTick,
					FrameTrace::Frame(), static_cast<int64_t>(dcompStats.currentCompositionRate.Numerator),
					static_cast<int64_t>(dcompStats.currentCompositionRate.Denominator));
			} else {
				FrameTrace::Record(FrameTrace::Event::DCompFrameStats, nowTick, nowTick,
					FrameTrace::Frame(), -1, static_cast<int64_t>(dhr));
			}
		}
		static thread_local std::chrono::steady_clock::time_point lastDwmSample{};
		const auto sampleNow = std::chrono::steady_clock::now();
		if (lastDwmSample == std::chrono::steady_clock::time_point{} ||
			sampleNow - lastDwmSample >= std::chrono::milliseconds(100)) {
			lastDwmSample = sampleNow;
			DWM_TIMING_INFO dwm{};
			dwm.cbSize = sizeof(dwm);
			const HRESULT dwmHr = DwmGetCompositionTimingInfo(nullptr, &dwm);
			if (SUCCEEDED(dwmHr)) {
				const int64_t vbTick = (static_cast<int64_t>(dwm.qpcVBlank) > 0 &&
					static_cast<int64_t>(dwm.qpcVBlank) <= nowTick)
					? static_cast<int64_t>(dwm.qpcVBlank) : nowTick;
				FrameTrace::Record(FrameTrace::Event::DwmTimingStats, vbTick, nowTick,
					FrameTrace::Frame(), static_cast<int64_t>(dwm.cFramesDropped),
					static_cast<int64_t>(dwm.cFramesMissed));
			} else {
				FrameTrace::Record(FrameTrace::Event::DwmTimingStats, nowTick, nowTick,
					FrameTrace::Frame(), -1, static_cast<int64_t>(dwmHr));
			}
		}
	}
#endif

	_latencyGate.Reset();
	_activeDirtyRects.clear();
	_activeForceFull = true;
	if (FAILED(hr)) {
		_needsFullPresent = true;
		_pendingNextPrevRects.clear();
		Logger::Get().ComError(fmt::format("Present {} independent UI frame failed", _logTag), hr);
		return false;
	}
	_needsFullPresent = false;
	_prevPresentedRects = std::move(_pendingNextPrevRects);
	_pendingNextPrevRects.clear();
	if (!_visualAttached && _dcompVisual && _dcompDevice) {
		const HRESULT attachHr = _dcompVisual->SetContent(_swapChain.get());
		HRESULT commitHr = S_OK;
		if (SUCCEEDED(attachHr)) {
			commitHr = _dcompDevice->Commit();
		}
		if (SUCCEEDED(attachHr) && SUCCEEDED(commitHr)) {
			_visualAttached = true;
		} else {
			Logger::Get().ComWarn(
				fmt::format("Re-attach {} independent UI visual failed", _logTag),
				FAILED(attachHr) ? attachHr : commitHr);
		}
	}
	_wakeRequested = false;
	return true;
}

void IndependentOverlayLayer::SetContentVisible(bool visible) noexcept {
	if (!visible) {
		_wakeRequested = false;
		if (_drawActive) {
			return;
		}
		if (_visualAttached) {
			if (_dcompVisual) {
				(void)_dcompVisual->SetContent(nullptr);
				if (_dcompDevice) {
					(void)_dcompDevice->Commit();
				}
			}
			_visualAttached = false;
			_needsFullPresent = true;
			_prevPresentedRects.clear();
		}
		if (_hwnd && IsWindowVisible(_hwnd.get())) {
			ShowWindow(_hwnd.get(), SW_HIDE);
		}
		return;
	}

	if (!_visualAttached) {
		_wakeRequested = true;
		SyncWindow();
	}
}

void IndependentOverlayLayer::SyncWindow() noexcept {
	if (!_hwnd || _syncInProgress) {
		return;
	}
	_syncInProgress = true;
	auto resetSyncGuard = wil::scope_exit([this] { _syncInProgress = false; });

	HWND host = _ownerHwnd;
	const bool show = !_stopping && (_visualAttached || _drawActive || _wakeRequested) &&
		host && IsWindow(host) && IsWindowVisible(host) && !IsIconic(host);
	if (!show) {
		if (IsWindowVisible(_hwnd.get())) {
			ShowWindow(_hwnd.get(), SW_HIDE);
		}
		return;
	}

	RECT r = ScalingWindow::Get().RendererRect();
	if (r.right <= r.left || r.bottom <= r.top) {
		GetWindowRect(host, &r);
	}
	const LONG targetW = std::max<LONG>(1, r.right - r.left);
	const LONG targetH = std::max<LONG>(1, r.bottom - r.top);
	const bool hostTopmost = (GetWindowExStyle(host) & WS_EX_TOPMOST) != 0;
	const bool ovTopmost = (GetWindowExStyle(_hwnd.get()) & WS_EX_TOPMOST) != 0;
	const bool ovVisible = IsWindowVisible(_hwnd.get()) != FALSE;
	RECT curRect{};
	const bool sameRect = GetWindowRect(_hwnd.get(), &curRect) &&
		curRect.left == r.left && curRect.top == r.top &&
		(curRect.right - curRect.left) == targetW && (curRect.bottom - curRect.top) == targetH;
	HWND prevAboveHost = GetWindow(host, GW_HWNDPREV);
	const bool zOrderExact = (prevAboveHost == _hwnd.get());

	if (ovVisible && hostTopmost == ovTopmost && sameRect && zOrderExact) {
		return;
	}

	if (hostTopmost != ovTopmost) {
		SetWindowPos(
			_hwnd.get(),
			hostTopmost ? HWND_TOPMOST : HWND_NOTOPMOST,
			0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER
		);
		prevAboveHost = GetWindow(host, GW_HWNDPREV);
	}

	UINT swpFlags = SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER;
	if (!ovVisible) {
		swpFlags |= SWP_SHOWWINDOW;
	}
	if (sameRect) {
		swpFlags |= SWP_NOMOVE | SWP_NOSIZE;
	}
	HWND insertAfter = nullptr;
	if (prevAboveHost == _hwnd.get()) {
		swpFlags |= SWP_NOZORDER;
	} else if (prevAboveHost != nullptr && IsWindowVisible(prevAboveHost) &&
		(((GetWindowExStyle(prevAboveHost) & WS_EX_TOPMOST) != 0) == hostTopmost)) {
		insertAfter = prevAboveHost;
	} else {
		insertAfter = HWND_TOP;
	}
	SetWindowPos(
		_hwnd.get(),
		insertAfter,
		r.left,
		r.top,
		targetW,
		targetH,
		swpFlags
	);
	if (!IsWindowAboveTarget(_hwnd.get(), host)) {
		SetWindowPos(
			_hwnd.get(),
			HWND_TOP,
			0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER
		);
		if (!IsWindowAboveTarget(_hwnd.get(), host)) {
			Logger::Get().Warn(fmt::format(
				"{} independent overlay window stayed behind host: overlayHwnd={:#x} host={:#x} hostTopmost={} prevAboveHost={:#x}",
				_logTag,
				reinterpret_cast<uintptr_t>(_hwnd.get()),
				reinterpret_cast<uintptr_t>(host),
				hostTopmost,
				reinterpret_cast<uintptr_t>(prevAboveHost)));
		}
	}
}

}
