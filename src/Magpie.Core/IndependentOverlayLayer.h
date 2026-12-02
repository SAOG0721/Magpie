#pragma once
#include "FramePacingWait.h"
#include <d3d11_4.h>
#include <dcomp.h>
#include <dxgi1_6.h>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <wil/resource.h>
#include <winrt/base.h>

namespace Magpie {

class DeviceResources;

// UI-thread-only transparent DirectComposition overlay window positioned above
// an SDK-owned proxy swap chain (XeSS-FG / FSR3-FG). Uses a flip-sequential
// composition swap chain with a fixed 8-buffer latency ring, dirty-rect
// ClearView/Present1 updates, and true dormant visual detach.
class IndependentOverlayLayer {
public:
	static constexpr uint32_t OVERLAY_BUFFER_COUNT = 8;

	IndependentOverlayLayer() noexcept = default;
	~IndependentOverlayLayer() noexcept;
	IndependentOverlayLayer(const IndependentOverlayLayer&) = delete;
	IndependentOverlayLayer& operator=(const IndependentOverlayLayer&) = delete;

	bool InitializeOrResize(
		const DeviceResources& deviceResources,
		HWND ownerHwnd,
		uint32_t width,
		uint32_t height,
		bool hdrEnabled,
		std::string_view logTag
	) noexcept;

	void BeginShutdown() noexcept;
	void Destroy() noexcept;

	bool IsActive() const noexcept { return _swapChain != nullptr; }

	bool BeginFrame(
		winrt::com_ptr<ID3D11Texture2D>& frameTex,
		winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
		POINT& drawOffset
	) noexcept;
	void PrepareDirtyClear(std::span<const RECT> currentRects, bool forceFull) noexcept;
	bool EndFrame() noexcept;

	void SetContentVisible(bool visible) noexcept;
	void SyncWindow() noexcept;

private:
	bool _CreateSwapChain() noexcept;
	void _ReleaseSwapChain() noexcept;

	ID3D11Device5* _device11 = nullptr;
	ID3D11DeviceContext4* _context11 = nullptr;
	IDXGIFactory7* _factory = nullptr;
	HWND _ownerHwnd = nullptr;
	uint32_t _width = 0;
	uint32_t _height = 0;
	bool _hdrEnabled = false;
	bool _stopping = false;
	bool _drawActive = false;
	bool _syncInProgress = false;
	bool _visualAttached = false;
	bool _wakeRequested = false;
	bool _needsFullPresent = true;
	bool _supportsClearView = false;
	bool _dirtyRectsSupported = true;
	bool _activeForceFull = true;
	std::string _logTag;
	std::vector<RECT> _prevPresentedRects;
	std::vector<RECT> _activeDirtyRects;
	std::vector<RECT> _pendingNextPrevRects;

	wil::unique_hwnd _hwnd;
	winrt::com_ptr<IDCompositionDesktopDevice> _dcompDevice;
	winrt::com_ptr<IDCompositionTarget> _dcompTarget;
	winrt::com_ptr<IDCompositionVisual2> _dcompVisual;
	winrt::com_ptr<IDXGISwapChain4> _swapChain;
	winrt::com_ptr<ID3D11Texture2D> _backBuffer;
	winrt::com_ptr<ID3D11RenderTargetView> _backBufferRtv;
	wil::unique_handle _waitableObject;
	FrameLatencyGate _latencyGate;
};

}
