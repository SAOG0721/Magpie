#include "pch.h"
#include "IndependentOverlayLayer.h"
#include "DeviceResources.h"
#include "FrameTrace.h"
#include "Logger.h"
#include "ScalingWindow.h"
#include <algorithm>
#include <chrono>
#ifdef MP_ENABLE_FRAME_TRACE
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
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
	_ReleaseSurface();
	_drawActive = false;
	_dcompVisual = nullptr;
	_dcompTarget = nullptr;
	_dcompDevice = nullptr;
	_hwnd.reset();
	_device11 = nullptr;
	_context11 = nullptr;
	_width = 0;
	_height = 0;
}

void IndependentOverlayLayer::_ReleaseSurface() noexcept {
	if (_drawActive && _dcompSurface) {
		(void)_dcompSurface->EndDraw();
		_drawActive = false;
	}
	if (_dcompVisual) {
		(void)_dcompVisual->SetContent(nullptr);
		if (_dcompDevice) {
			(void)_dcompDevice->Commit();
		}
	}
	_visualAttached = false;
	_dcompSurface = nullptr;
	_surfaceWidth = 0;
	_surfaceHeight = 0;
	_surfaceHdrEnabled = false;
}

bool IndependentOverlayLayer::_CreateOrResizeSurface() noexcept {
	if (_dcompSurface) {
		if (_drawActive) {
			(void)_dcompSurface->EndDraw();
			_drawActive = false;
		}
		if (_hdrEnabled == _surfaceHdrEnabled) {
			if (_width == _surfaceWidth && _height == _surfaceHeight) {
				SyncWindow();
				return true;
			}
			const HRESULT hr = _dcompSurface->Resize(_width, _height);
			if (SUCCEEDED(hr)) {
				_surfaceWidth = _width;
				_surfaceHeight = _height;
				if (_visualAttached && _dcompDevice) {
					(void)_dcompDevice->Commit();
				}
				SyncWindow();
				return true;
			}
			Logger::Get().ComWarn(
				fmt::format("Resize {} independent UI surface failed; recreating once", _logTag), hr);
			_ReleaseSurface();
		} else {
			_ReleaseSurface();
		}
	}

	const HRESULT hr = _dcompDevice->CreateVirtualSurface(
		_width,
		_height,
		OverlaySwapChainFormat(_hdrEnabled),
		DXGI_ALPHA_MODE_PREMULTIPLIED,
		_dcompSurface.put()
	);
	if (FAILED(hr)) {
		Logger::Get().ComError(
			fmt::format("{} CreateVirtualSurface failed", _logTag), hr);
		_ReleaseSurface();
		return false;
	}

	_surfaceWidth = _width;
	_surfaceHeight = _height;
	_surfaceHdrEnabled = _hdrEnabled;
	_visualAttached = false;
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
	_ownerHwnd = ownerHwnd;
	_width = width;
	_height = height;
	_hdrEnabled = hdrEnabled;
	_logTag = std::string(logTag.empty() ? "Overlay" : logTag);

	if (!_device11 || !_context11) {
		return false;
	}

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
			"{} independent overlay window created: overlayHwnd={:#x} owner={:#x} size={}x{} surface=virtual",
			_logTag,
			reinterpret_cast<uintptr_t>(_hwnd.get()),
			reinterpret_cast<uintptr_t>(_ownerHwnd),
			rect.right - rect.left,
			rect.bottom - rect.top));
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

	return _CreateOrResizeSurface();
}

bool IndependentOverlayLayer::BeginFrame(
	winrt::com_ptr<ID3D11Texture2D>& frameTex,
	winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
	POINT& drawOffset
) noexcept {
	if (!_dcompSurface || !_device11 || _drawActive) {
#ifdef MP_ENABLE_FRAME_TRACE
		if (_drawActive) {
			FrameTrace::Mark(FrameTrace::Event::OverlayBeginRejected, 3, 1);
		}
#endif
		return false;
	}

	winrt::com_ptr<ID3D11Texture2D> surfaceTex;
	POINT offset{};
	HRESULT hr = _dcompSurface->BeginDraw(nullptr, IID_PPV_ARGS(surfaceTex.put()), &offset);
	if (FAILED(hr)) {
		Logger::Get().ComWarn(fmt::format("BeginDraw {} independent UI surface failed", _logTag), hr);
#ifdef MP_ENABLE_FRAME_TRACE
		FrameTrace::Mark(FrameTrace::Event::OverlayBeginRejected, 2, static_cast<int64_t>(hr));
#endif
		return false;
	}

	winrt::com_ptr<ID3D11RenderTargetView> surfaceRtv;
	hr = _device11->CreateRenderTargetView(surfaceTex.get(), nullptr, surfaceRtv.put());
	if (FAILED(hr)) {
		(void)_dcompSurface->EndDraw();
		Logger::Get().ComWarn(
			fmt::format("CreateRenderTargetView {} independent UI surface failed", _logTag), hr);
		return false;
	}

	drawOffset = offset;
	frameTex = std::move(surfaceTex);
	frameRtv = std::move(surfaceRtv);
	_drawActive = true;
	return true;
}

bool IndependentOverlayLayer::EndFrame() noexcept {
	if (!_drawActive || !_dcompSurface) {
		return false;
	}
	_drawActive = false;

	const auto traceOverlayPresent = FrameTrace::Tick();
	HRESULT hr = _dcompSurface->EndDraw();
	bool attachedThisFrame = false;
	if (SUCCEEDED(hr) && !_visualAttached && _dcompVisual) {
		hr = _dcompVisual->SetContent(_dcompSurface.get());
		if (SUCCEEDED(hr)) {
			attachedThisFrame = true;
			_visualAttached = true;
		}
	}
	if (SUCCEEDED(hr) && _dcompDevice) {
		hr = _dcompDevice->Commit();
		if (FAILED(hr) && attachedThisFrame) {
			(void)_dcompVisual->SetContent(nullptr);
			_visualAttached = false;
		}
	}
	const auto traceOverlayEnd = FrameTrace::Tick();
	FrameTrace::OverlayPresentation(traceOverlayPresent, traceOverlayEnd, hr);

#ifdef MP_ENABLE_FRAME_TRACE
	if (FrameTrace::Enabled()) {
		const int64_t nowTick = traceOverlayEnd;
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

	if (FAILED(hr)) {
		Logger::Get().ComError(fmt::format("Commit {} independent UI surface failed", _logTag), hr);
		return false;
	}
	_wakeRequested = false;
	SyncWindow();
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
		}
		if (_hwnd && IsWindowVisible(_hwnd.get())) {
			ShowWindow(_hwnd.get(), SW_HIDE);
		}
		return;
	}

	if (!_visualAttached) {
		_wakeRequested = true;
	}
}

void IndependentOverlayLayer::SyncWindow() noexcept {
	if (!_hwnd || _syncInProgress) {
		return;
	}
	_syncInProgress = true;
	auto resetSyncGuard = wil::scope_exit([this] { _syncInProgress = false; });

	HWND host = _ownerHwnd;
	const bool show = !_stopping && _visualAttached &&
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
