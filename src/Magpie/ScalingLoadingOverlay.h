#pragma once
#include "StartupProgressModel.h"
#include <chrono>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <winrt/base.h>

namespace Magpie {

// Renders a click-through, non-activating Direct2D layered loading / scaling-started card
// on ToastService's dedicated STA thread.
class ScalingLoadingOverlay {
public:
	ScalingLoadingOverlay() = default;
	~ScalingLoadingOverlay() noexcept;

	ScalingLoadingOverlay(const ScalingLoadingOverlay&) = delete;
	ScalingLoadingOverlay& operator=(const ScalingLoadingOverlay&) = delete;

	void Initialize() noexcept;
	void Uninitialize() noexcept;

	void Begin(uint64_t sessionId, const RECT& monitorRect, StartupProgressPlan plan,
		std::wstring targetLabel = {}) noexcept;
	void ReportProgress(const StartupProgressEvent& ev) noexcept;
	void End(uint64_t sessionId, bool completed) noexcept;
	void DismissCompletionOverlay() noexcept;

private:
	static constexpr UINT_PTR ANIMATION_TIMER_ID = 1;
	static constexpr UINT ANIMATION_INTERVAL_MS = 16;

	static LRESULT CALLBACK _WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

	bool _EnsureWindow() noexcept;
	bool _EnsureFactories() noexcept;
	bool _PrepareRenderResources() noexcept;
	bool _EnsureSurface(int pixelW, int pixelH, UINT dpi) noexcept;
	void _ReleaseSurface() noexcept;
	void _EnsureTextFormat() noexcept;
	void _EnsureIconBitmap(UINT dpi) noexcept;

	bool _RefreshTargetAnchor() noexcept;
	void _SyncWindowVisibilityAndZOrder() noexcept;

	std::wstring _ResolveMessage(StartupStage stage, uint32_t msgIndex, uint32_t step, uint32_t total) noexcept;
	void _OnTimer() noexcept;
	void _Render() noexcept;
	void _HideAndStopTimer() noexcept;

	HWND _hwnd = nullptr;
	HWND _targetHwnd = nullptr;
	bool _timerActive = false;
	bool _visible = false;
	bool _isTopmost = true;

	RECT _monitorRect{};
	RECT _anchorRect{};
	UINT _dpi = USER_DEFAULT_SCREEN_DPI;
	float _cardWidthDip = 480.0f;
	float _cardHeightDip = 62.0f;
	int _pixelW = 0;
	int _pixelH = 0;

	HDC _memDC = nullptr;
	HBITMAP _dibBitmap = nullptr;
	HGDIOBJ _oldBitmap = nullptr;

	winrt::com_ptr<ID2D1Factory> _d2dFactory;
	winrt::com_ptr<ID2D1DCRenderTarget> _renderTarget;
	winrt::com_ptr<IDWriteFactory> _dwriteFactory;
	winrt::com_ptr<IDWriteTextFormat> _textFormat;
	winrt::com_ptr<IWICImagingFactory> _wicFactory;
	winrt::com_ptr<ID2D1Bitmap> _iconBitmap;
	UINT _iconBitmapDpi = 0;
	std::wstring _textFormatLocale;
	std::wstring _targetLabel;

	StartupProgressController _controller;
	std::chrono::steady_clock::time_point _lastTick{};
};

} // namespace Magpie
