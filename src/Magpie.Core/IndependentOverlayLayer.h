#pragma once
#include <d3d11_4.h>
#include <dcomp.h>
#include <string>
#include <string_view>
#include <wil/resource.h>
#include <winrt/base.h>

namespace Magpie {

class DeviceResources;

// UI-thread-only transparent DirectComposition overlay window positioned above
// an SDK-owned proxy swap chain (FSR3-FG / XeSS-FG). Uses an
// IDCompositionVirtualSurface with true dormant visual detach (zero overlay
// DXGI swap chains).
class IndependentOverlayLayer {
public:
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

	bool IsActive() const noexcept { return _dcompSurface != nullptr; }

	bool BeginFrame(
		winrt::com_ptr<ID3D11Texture2D>& frameTex,
		winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
		POINT& drawOffset
	) noexcept;
	bool EndFrame() noexcept;

	void SetContentVisible(bool visible) noexcept;
	void SyncWindow() noexcept;

private:
	bool _CreateOrResizeSurface() noexcept;
	void _ReleaseSurface() noexcept;

	ID3D11Device5* _device11 = nullptr;
	ID3D11DeviceContext4* _context11 = nullptr;
	HWND _ownerHwnd = nullptr;
	uint32_t _width = 0;
	uint32_t _height = 0;
	uint32_t _surfaceWidth = 0;
	uint32_t _surfaceHeight = 0;
	bool _hdrEnabled = false;
	bool _surfaceHdrEnabled = false;
	bool _stopping = false;
	bool _drawActive = false;
	bool _syncInProgress = false;
	bool _visualAttached = false;
	bool _wakeRequested = false;
	std::string _logTag;

	wil::unique_hwnd _hwnd;
	winrt::com_ptr<IDCompositionDesktopDevice> _dcompDevice;
	winrt::com_ptr<IDCompositionTarget> _dcompTarget;
	winrt::com_ptr<IDCompositionVisual2> _dcompVisual;
	winrt::com_ptr<IDCompositionVirtualSurface> _dcompSurface;
};

}
