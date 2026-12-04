#include "pch.h"
// Include D3D11/DXGI/DComp/D2D1 BEFORE Win32Helper.h (see Win32Helper.h RECT operator== guard).
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <ShellScalingApi.h>
#include <dwmapi.h>

#include "RegionPickerOverlay.h"
#include "App.h"
#include "AppSettings.h"
#include "CommonSharedConstants.h"
#include "LocalizationService.h"
#include "Logger.h"
#include "Profile.h"
#include "ProfileService.h"
#include "ScalingMode.h"
#include "ShortcutService.h"
#include "SourceWindowGeometry.h"
#include "SourceWindowRelations.h"
#include "Win32Helper.h"
#include "WindowHelper.h"

using namespace winrt::Windows::ApplicationModel::Resources;

namespace Magpie {

static constexpr const wchar_t* REGION_OVERLAY_WINDOW_CLASS = L"Magpie_RegionPickerOverlay";
static constexpr int MIN_SELECTION_SIZE = 64;
static constexpr int DRAG_START_THRESHOLD_PX = 4;
static constexpr int MAGNETIC_SNAP_THRESHOLD_PX = 6;

struct RegionPickerOverlay::GraphicsState {
	struct CachedResources {
		winrt::com_ptr<ID2D1SolidColorBrush> scrimBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> panelBgBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> popupBgBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> wellBgBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> frameBgBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> frameHoverBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> frameActiveBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> segActiveBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> subtleHoverBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> subtleActiveBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> borderBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> dividerBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> skyAccentBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> primaryBlueBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> primaryHoverBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> primaryActiveBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> dropSelectedBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> dropHoverBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> scrollThumbBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> closeHoverBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> closeActiveBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> warnBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> darkOutlineBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> textPrimaryBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> textSecondaryBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> textDisabledBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> whiteBrush;
		winrt::com_ptr<ID2D1SolidColorBrush> shadowBrushes[3];
		winrt::com_ptr<IDWriteTextFormat> mainFormat;
		winrt::com_ptr<IDWriteTextFormat> smallFormat;
		winrt::com_ptr<IDWriteTextFormat> iconFormat;
	};

	struct MonitorOverlay {
		HMONITOR hMonitor = nullptr;
		RECT rect{};
		UINT dpi = USER_DEFAULT_SCREEN_DPI;
		float dpiScale = 1.0f;
		wil::unique_hwnd hwnd;
		winrt::com_ptr<IDXGISwapChain1> swapChain;
		winrt::com_ptr<IDXGISwapChain2> swapChain2;
		wil::unique_handle frameLatencyWaitableObject;
		bool latencyTokenAcquired = false;
		bool dirty = false;
		bool renderedOnce = false;
		bool renderedEmptyScrimOnly = false;
		winrt::com_ptr<IDCompositionTarget> dcompTarget;
		winrt::com_ptr<IDCompositionVisual> dcompVisual;
		winrt::com_ptr<ID2D1DeviceContext> d2dContext;
		CachedResources res;
	};

	winrt::com_ptr<ID3D11Device> d3dDevice;
	winrt::com_ptr<ID3D11DeviceContext> d3dContext;
	winrt::com_ptr<IDXGIFactory2> dxgiFactory;
	winrt::com_ptr<IDCompositionDevice> dcompDevice;
	winrt::com_ptr<ID2D1Factory1> d2dFactory;
	winrt::com_ptr<ID2D1Device> d2dDevice;
	winrt::com_ptr<IDWriteFactory> dwriteFactory;
	std::vector<MonitorOverlay> monitors;
};

RegionPickerOverlay* RegionPickerOverlay::s_activeInstance = nullptr;

static D2D1_RECT_F ToD2D(const RegionPickerOverlay::RectF& r) noexcept {
	return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

static bool PtInRectF(const RegionPickerOverlay::RectF& r, float x, float y) noexcept {
	return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

static D2D1_SIZE_F MeasureTextDWrite(
	IDWriteFactory* dwriteFactory,
	const std::wstring& text,
	IDWriteTextFormat* format,
	float maxWidth = 2000.0f
) noexcept {
	if (!dwriteFactory || !format || text.empty()) {
		return D2D1::SizeF(0.0f, 0.0f);
	}
	winrt::com_ptr<IDWriteTextLayout> layout;
	if (FAILED(dwriteFactory->CreateTextLayout(
		text.c_str(), static_cast<UINT32>(text.size()), format, maxWidth, 128.0f, layout.put())) || !layout) {
		return D2D1::SizeF(0.0f, 0.0f);
	}
	DWRITE_TEXT_METRICS metrics{};
	if (FAILED(layout->GetMetrics(&metrics))) {
		return D2D1::SizeF(0.0f, 0.0f);
	}
	return D2D1::SizeF(metrics.widthIncludingTrailingWhitespace, metrics.height);
}

static void DrawTextCenteredDWrite(
	ID2D1DeviceContext* ctx,
	IDWriteFactory* dwriteFactory,
	const std::wstring& text,
	IDWriteTextFormat* format,
	const D2D1_RECT_F& rect,
	ID2D1SolidColorBrush* brush
) noexcept {
	if (!ctx || !dwriteFactory || !format || !brush || text.empty()) {
		return;
	}
	const float w = std::max(1.0f, rect.right - rect.left);
	const float h = std::max(1.0f, rect.bottom - rect.top);
	winrt::com_ptr<IDWriteTextLayout> layout;
	if (FAILED(dwriteFactory->CreateTextLayout(
		text.c_str(), static_cast<UINT32>(text.size()), format, w, h, layout.put())) || !layout) {
		return;
	}
	(void)layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
	(void)layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	(void)layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
	DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
	winrt::com_ptr<IDWriteInlineObject> ellipsis;
	if (SUCCEEDED(dwriteFactory->CreateEllipsisTrimmingSign(format, ellipsis.put()))) {
		(void)layout->SetTrimming(&trimming, ellipsis.get());
	}
	ctx->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

static void DrawSoftShadow(
	ID2D1DeviceContext* ctx,
	const winrt::com_ptr<ID2D1SolidColorBrush> (&shadowBrushes)[3],
	const D2D1_RECT_F& rect,
	float radius,
	float s
) noexcept {
	if (!ctx) return;
	static constexpr float spreads[3] = { 6.5f, 3.8f, 1.8f };
	static constexpr float yShifts[3] = { 3.5f, 2.0f, 1.0f };
	for (int i = 0; i < 3; ++i) {
		if (shadowBrushes[i]) {
			const float sp = spreads[i] * s;
			const float ys = yShifts[i] * s;
			const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
				D2D1::RectF(rect.left - sp, rect.top - sp * 0.45f + ys, rect.right + sp, rect.bottom + sp * 0.85f + ys),
				radius + sp * 0.5f,
				radius + sp * 0.5f);
			ctx->FillRoundedRectangle(rr, shadowBrushes[i].get());
		}
	}
}

static void DrawTextLeftEllipsisDWrite(
	ID2D1DeviceContext* ctx,
	IDWriteFactory* dwriteFactory,
	const std::wstring& text,
	IDWriteTextFormat* format,
	const D2D1_RECT_F& rect,
	ID2D1SolidColorBrush* brush
) noexcept {
	if (!ctx || !dwriteFactory || !format || !brush || text.empty()) {
		return;
	}
	const float w = std::max(1.0f, rect.right - rect.left);
	const float h = std::max(1.0f, rect.bottom - rect.top);
	winrt::com_ptr<IDWriteTextLayout> layout;
	if (FAILED(dwriteFactory->CreateTextLayout(
		text.c_str(), static_cast<UINT32>(text.size()), format, w, h, layout.put())) || !layout) {
		return;
	}
	(void)layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
	(void)layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	(void)layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
	DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
	winrt::com_ptr<IDWriteInlineObject> ellipsis;
	if (SUCCEEDED(dwriteFactory->CreateEllipsisTrimmingSign(format, ellipsis.put()))) {
		(void)layout->SetTrimming(&trimming, ellipsis.get());
	}
	ctx->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

static void DrawIconAndLabelCenteredDWrite(
	ID2D1DeviceContext* ctx,
	IDWriteFactory* dwriteFactory,
	wchar_t iconGlyph,
	IDWriteTextFormat* iconFormat,
	const std::wstring& label,
	IDWriteTextFormat* textFormat,
	const D2D1_RECT_F& rect,
	ID2D1SolidColorBrush* brush,
	float gapPx
) noexcept {
	if (!ctx || !dwriteFactory || !brush) return;
	const std::wstring glyphStr = iconGlyph ? std::wstring(1, iconGlyph) : std::wstring{};
	const D2D1_SIZE_F iconSz = (!glyphStr.empty() && iconFormat)
		? MeasureTextDWrite(dwriteFactory, glyphStr, iconFormat, 64.0f)
		: D2D1::SizeF(0.0f, 0.0f);
	const D2D1_SIZE_F textSz = (!label.empty() && textFormat)
		? MeasureTextDWrite(dwriteFactory, label, textFormat, std::max(1.0f, rect.right - rect.left))
		: D2D1::SizeF(0.0f, 0.0f);
	const float actualGap = (iconSz.width > 0.0f && textSz.width > 0.0f) ? gapPx : 0.0f;
	const float totalW = iconSz.width + actualGap + textSz.width;
	const float availW = std::max(1.0f, rect.right - rect.left);
	const float startX = rect.left + std::max(0.0f, (availW - totalW) * 0.5f);

	float curX = startX;
	if (!glyphStr.empty() && iconFormat) {
		const D2D1_RECT_F iconRect = D2D1::RectF(curX, rect.top, curX + iconSz.width + 2.0f, rect.bottom);
		DrawTextCenteredDWrite(ctx, dwriteFactory, glyphStr, iconFormat, iconRect, brush);
		curX += iconSz.width + actualGap;
	}
	if (!label.empty() && textFormat) {
		const D2D1_RECT_F textRect = D2D1::RectF(curX, rect.top, std::min(rect.right, curX + textSz.width + 4.0f), rect.bottom);
		DrawTextLeftEllipsisDWrite(ctx, dwriteFactory, label, textFormat, textRect, brush);
	}
}

static std::wstring LoadResString(const ResourceLoader& loader, const wchar_t* key, const wchar_t* fallback) noexcept {
	try {
		const winrt::hstring val = loader.GetString(key);
		if (!val.empty()) {
			return std::wstring(val);
		}
	} catch (...) {
	}
	return fallback;
}

RegionPickerOverlay::RegionPickerOverlay()
	: _gfx(std::make_unique<GraphicsState>()) {}

RegionPickerOverlay::~RegionPickerOverlay() noexcept {
	Cancel();
}

void RegionPickerOverlay::_LoadLocalizedStrings() noexcept {
	try {
		const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
		_strings.hintHover = LoadResString(loader, L"RegionPicker_Hint_Hover",
			L"Click to lock  |  Wheel / Tab: switch control  |  Drag: custom box  |  Esc: cancel");
		_strings.hintAdjust = LoadResString(loader, L"RegionPicker_Hint_Adjust",
			L"Drag handles or Arrow keys to adjust  |  Enter / Double-click: confirm  |  Right-click / Esc: reselect");
		_strings.btnStart = LoadResString(loader, L"RegionPicker_Button_Start", L"Start");
		_strings.btnApplyCrop = LoadResString(loader, L"RegionPicker_Button_ApplyCrop", L"Apply crop");
		_strings.btnFullscreen = LoadResString(loader, L"RegionPicker_Mode_Fullscreen", L"Fullscreen");
		_strings.btnWindowed = LoadResString(loader, L"RegionPicker_Mode_Windowed", L"Windowed");
		_strings.btnReselect = LoadResString(loader, L"RegionPicker_Button_Reselect", L"Reselect");
		_strings.noEffectGroup = LoadResString(loader, L"RegionPicker_NoEffectGroup", L"No effect group");
		_strings.blockForbidden = LoadResString(loader, L"RegionPicker_Block_Forbidden", L"System window cannot be scaled");
		_strings.blockHigherIL = LoadResString(loader, L"RegionPicker_Block_HigherIL", L"Requires administrator privileges");
		_strings.blockTooSmall = LoadResString(loader, L"RegionPicker_Block_TooSmall", L"Region must be at least 64\x00D7" L"64 px");
		_strings.blockNoWindow = LoadResString(loader, L"RegionPicker_Block_NoWindow", L"No capturable window under cursor");
		_strings.blockWindowedUnavailable = LoadResString(loader, L"RegionPicker_Block_WindowedUnavailable", L"Windowed mode unavailable");
		_strings.warnProfileMismatch = LoadResString(loader, L"RegionPicker_Warn_ProfileMismatch", L"Window does not belong to current profile");
		_strings.cropInsetsFormat = LoadResString(loader, L"RegionPicker_CropInsets", L"L {}  T {}  R {}  B {} px");
	} catch (...) {
		_strings.hintHover = L"Click to lock | Wheel/Tab: switch control | Drag: custom box | Esc: cancel";
		_strings.hintAdjust = L"Drag handles or Arrow keys | Enter: confirm | Right-click/Esc: reselect";
		_strings.btnStart = L"Start";
		_strings.btnApplyCrop = L"Apply crop";
		_strings.btnFullscreen = L"Fullscreen";
		_strings.btnWindowed = L"Windowed";
		_strings.btnReselect = L"Reselect";
		_strings.noEffectGroup = L"No effect group";
		_strings.blockForbidden = L"System window cannot be scaled";
		_strings.blockHigherIL = L"Requires administrator privileges";
		_strings.blockTooSmall = L"Region must be at least 64x64 px";
		_strings.blockNoWindow = L"No capturable window under cursor";
		_strings.blockWindowedUnavailable = L"Windowed mode unavailable";
		_strings.warnProfileMismatch = L"Window does not belong to current profile";
		_strings.cropInsetsFormat = L"L {}  T {}  R {}  B {} px";
	}

	const std::wstring_view lang = LocalizationService::Get().Language();
	_strings.fontName = (lang.starts_with(L"zh") || lang.starts_with(L"ZH"))
		? L"Microsoft YaHei UI"
		: L"Segoe UI";
	_strings.iconFontName = Win32Helper::GetOSVersion().IsWin11()
		? L"Segoe Fluent Icons"
		: L"Segoe MDL2 Assets";
}

bool RegionPickerOverlay::_InitGraphics() noexcept {
	if (!_gfx) {
		_gfx = std::make_unique<GraphicsState>();
	}
	if (_gfx->d3dDevice && _gfx->dxgiFactory && _gfx->dcompDevice &&
		_gfx->d2dFactory && _gfx->d2dDevice && _gfx->dwriteFactory) {
		return true;
	}

	constexpr D3D_FEATURE_LEVEL levels[] = {
		D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1,
		D3D_FEATURE_LEVEL_10_0
	};
	constexpr UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
	HRESULT hr = D3D11CreateDevice(
		nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
		levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
		_gfx->d3dDevice.put(), nullptr, _gfx->d3dContext.put());
	if (FAILED(hr)) {
		_gfx->d3dContext = nullptr;
		hr = D3D11CreateDevice(
			nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
			levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
			_gfx->d3dDevice.put(), nullptr, _gfx->d3dContext.put());
	}
	if (FAILED(hr) || !_gfx->d3dDevice) {
		Logger::Get().ComError("RegionPickerOverlay D3D11CreateDevice failed", hr);
		_ReleaseGraphics();
		return false;
	}

	auto dxgiDevice = _gfx->d3dDevice.try_as<IDXGIDevice>();
	winrt::com_ptr<IDXGIAdapter> adapter;
	if (!dxgiDevice || FAILED(dxgiDevice->GetAdapter(adapter.put())) || !adapter ||
		FAILED(adapter->GetParent(IID_PPV_ARGS(_gfx->dxgiFactory.put()))) || !_gfx->dxgiFactory) {
		Logger::Get().Error("RegionPickerOverlay failed to acquire IDXGIFactory2");
		_ReleaseGraphics();
		return false;
	}

	hr = DCompositionCreateDevice(dxgiDevice.get(), IID_PPV_ARGS(_gfx->dcompDevice.put()));
	if (FAILED(hr) || !_gfx->dcompDevice) {
		Logger::Get().ComError("RegionPickerOverlay DCompositionCreateDevice failed", hr);
		_ReleaseGraphics();
		return false;
	}

	hr = D2D1CreateFactory(
		D2D1_FACTORY_TYPE_SINGLE_THREADED,
		__uuidof(ID2D1Factory1),
		nullptr,
		_gfx->d2dFactory.put_void());
	if (FAILED(hr) || !_gfx->d2dFactory) {
		Logger::Get().ComError("RegionPickerOverlay D2D1CreateFactory failed", hr);
		_ReleaseGraphics();
		return false;
	}

	hr = _gfx->d2dFactory->CreateDevice(dxgiDevice.get(), _gfx->d2dDevice.put());
	if (FAILED(hr) || !_gfx->d2dDevice) {
		Logger::Get().ComError("RegionPickerOverlay CreateDevice(D2D) failed", hr);
		_ReleaseGraphics();
		return false;
	}

	hr = DWriteCreateFactory(
		DWRITE_FACTORY_TYPE_SHARED,
		__uuidof(IDWriteFactory),
		reinterpret_cast<IUnknown**>(_gfx->dwriteFactory.put()));
	if (FAILED(hr) || !_gfx->dwriteFactory) {
		Logger::Get().ComError("RegionPickerOverlay DWriteCreateFactory failed", hr);
		_ReleaseGraphics();
		return false;
	}

	return true;
}

void RegionPickerOverlay::_ReleaseGraphics() noexcept {
	_DestroyMonitorOverlays();
	if (!_gfx) return;
	_gfx->dwriteFactory = nullptr;
	_gfx->d2dDevice = nullptr;
	_gfx->d2dFactory = nullptr;
	_gfx->dcompDevice = nullptr;
	_gfx->dxgiFactory = nullptr;
	_gfx->d3dContext = nullptr;
	_gfx->d3dDevice = nullptr;
}

bool RegionPickerOverlay::_CreateMonitorOverlays() noexcept {
	_DestroyMonitorOverlays();

	static const bool classRegistered = []() noexcept {
		WNDCLASSEXW wcex{};
		wcex.cbSize = sizeof(wcex);
		wcex.style = CS_DBLCLKS;
		wcex.lpfnWndProc = _OverlayWndProc;
		wcex.hInstance = wil::GetModuleInstanceHandle();
		wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		wcex.lpszClassName = REGION_OVERLAY_WINDOW_CLASS;
		return RegisterClassExW(&wcex) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
	}();
	if (!classRegistered) {
		Logger::Get().Win32Error("RegionPickerOverlay RegisterClassExW failed");
		return false;
	}

	const auto displays = Win32Helper::GetDisplayMonitors();
	if (displays.empty()) {
		return false;
	}

	_gfx->monitors.reserve(displays.size());
	for (const auto& disp : displays) {
		const int w = disp.rect.right - disp.rect.left;
		const int h = disp.rect.bottom - disp.rect.top;
		if (w <= 0 || h <= 0) {
			continue;
		}

		GraphicsState::MonitorOverlay mon;
		mon.hMonitor = disp.handle;
		mon.rect = disp.rect;

		UINT dpiX = USER_DEFAULT_SCREEN_DPI, dpiY = USER_DEFAULT_SCREEN_DPI;
		if (SUCCEEDED(GetDpiForMonitor(disp.handle, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX > 0) {
			mon.dpi = dpiX;
		}
		mon.dpiScale = float(mon.dpi) / float(USER_DEFAULT_SCREEN_DPI);

		constexpr DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP |
			WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
		HWND hwnd = CreateWindowExW(
			exStyle,
			REGION_OVERLAY_WINDOW_CLASS,
			L"",
			WS_POPUP,
			disp.rect.left,
			disp.rect.top,
			w,
			h,
			nullptr,
			nullptr,
			wil::GetModuleInstanceHandle(),
			this);
		if (!hwnd) {
			Logger::Get().Win32Error("RegionPickerOverlay CreateWindowExW failed");
			_DestroyMonitorOverlays();
			return false;
		}
		mon.hwnd.reset(hwnd);

		SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
		// Overlays are destroyed before scaling starts, so capture exclusion is unnecessary
		// and would hide the picker UI from screenshots/diagnostics.

		DXGI_SWAP_CHAIN_DESC1 scDesc{};
		scDesc.Width = static_cast<UINT>(w);
		scDesc.Height = static_cast<UINT>(h);
		scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		scDesc.SampleDesc.Count = 1;
		scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		scDesc.BufferCount = 2;
		scDesc.Scaling = DXGI_SCALING_STRETCH;
		scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		scDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
		scDesc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

		HRESULT hr = _gfx->dxgiFactory->CreateSwapChainForComposition(
			_gfx->d3dDevice.get(), &scDesc, nullptr, mon.swapChain.put());
		if (FAILED(hr) || !mon.swapChain) {
			mon.swapChain = nullptr;
			scDesc.Flags = 0;
			hr = _gfx->dxgiFactory->CreateSwapChainForComposition(
				_gfx->d3dDevice.get(), &scDesc, nullptr, mon.swapChain.put());
		}
		if (FAILED(hr) || !mon.swapChain) {
			Logger::Get().ComError("RegionPickerOverlay CreateSwapChainForComposition failed", hr);
			_DestroyMonitorOverlays();
			return false;
		}
		if (scDesc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
			mon.swapChain2 = mon.swapChain.try_as<IDXGISwapChain2>();
			if (mon.swapChain2) {
				(void)mon.swapChain2->SetMaximumFrameLatency(1);
				mon.frameLatencyWaitableObject.reset(mon.swapChain2->GetFrameLatencyWaitableObject());
			}
		}

		hr = _gfx->dcompDevice->CreateTargetForHwnd(hwnd, TRUE, mon.dcompTarget.put());
		if (SUCCEEDED(hr)) hr = _gfx->dcompDevice->CreateVisual(mon.dcompVisual.put());
		if (SUCCEEDED(hr)) hr = mon.dcompVisual->SetContent(mon.swapChain.get());
		if (SUCCEEDED(hr)) hr = mon.dcompTarget->SetRoot(mon.dcompVisual.get());
		if (FAILED(hr)) {
			Logger::Get().ComError("RegionPickerOverlay DirectComposition binding failed", hr);
			_DestroyMonitorOverlays();
			return false;
		}

		hr = _gfx->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, mon.d2dContext.put());
		if (FAILED(hr) || !mon.d2dContext) {
			Logger::Get().ComError("RegionPickerOverlay CreateDeviceContext failed", hr);
			_DestroyMonitorOverlays();
			return false;
		}
		mon.d2dContext->SetDpi(96.0f, 96.0f);
		mon.d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

		// Cache static D2D brushes and DWrite text formats once per monitor overlay.
		auto* ctx = mon.d2dContext.get();
		auto& res = mon.res;
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.36f), res.scrimBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.110f, 0.114f, 0.125f, 0.94f), res.panelBgBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.133f, 0.137f, 0.153f, 0.97f), res.popupBgBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.137f, 0.141f, 0.157f, 0.78f), res.wellBgBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.180f, 0.188f, 0.212f, 0.92f), res.frameBgBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.220f, 0.231f, 0.263f, 0.96f), res.frameHoverBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.255f, 0.271f, 0.306f, 1.00f), res.frameActiveBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.196f, 0.212f, 0.247f, 0.96f), res.segActiveBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), res.subtleHoverBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f), res.subtleActiveBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), res.borderBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), res.dividerBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.298f, 0.761f, 1.000f, 1.00f), res.skyAccentBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.000f, 0.471f, 0.831f, 0.95f), res.primaryBlueBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.090f, 0.545f, 0.900f, 1.00f), res.primaryHoverBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.000f, 0.392f, 0.710f, 1.00f), res.primaryActiveBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.000f, 0.471f, 0.831f, 0.45f), res.dropSelectedBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f), res.dropHoverBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f), res.scrollThumbBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.769f, 0.169f, 0.110f, 1.00f), res.closeHoverBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.650f, 0.140f, 0.090f, 0.95f), res.closeActiveBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.960f, 0.700f, 0.220f, 1.00f), res.warnBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.68f), res.darkOutlineBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.98f), res.textPrimaryBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.65f, 0.67f, 0.71f, 1.00f), res.textSecondaryBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.65f, 0.67f, 0.71f, 0.48f), res.textDisabledBrush.put());
		(void)ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.00f), res.whiteBrush.put());
		static constexpr float shadowAlphas[3] = { 0.055f, 0.105f, 0.175f };
		for (int si = 0; si < 3; ++si) {
			(void)ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, shadowAlphas[si]), res.shadowBrushes[si].put());
		}

		auto* dwf = _gfx->dwriteFactory.get();
		const float s = mon.dpiScale;
		(void)dwf->CreateTextFormat(
			_strings.fontName.c_str(), nullptr,
			DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
			12.5f * s, L"", res.mainFormat.put());
		(void)dwf->CreateTextFormat(
			_strings.fontName.c_str(), nullptr,
			DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
			12.0f * s, L"", res.smallFormat.put());
		(void)dwf->CreateTextFormat(
			_strings.iconFontName.c_str(), nullptr,
			DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
			13.0f * s, L"", res.iconFormat.put());

		_gfx->monitors.push_back(std::move(mon));
	}

	if (_gfx->monitors.empty()) {
		return false;
	}

	(void)_gfx->dcompDevice->Commit();
	return true;
}

void RegionPickerOverlay::_ShowMonitorOverlays() noexcept {
	if (!_gfx) return;
	for (auto& mon : _gfx->monitors) {
		if (!mon.hwnd) continue;
		ShowWindow(mon.hwnd.get(), SW_SHOWNOACTIVATE);
		SetWindowPos(mon.hwnd.get(), HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	}
}

void RegionPickerOverlay::_DestroyMonitorOverlays() noexcept {
	_StopRenderTimer();
	if (_captureHwnd) {
		if (GetCapture() == _captureHwnd) {
			ReleaseCapture();
		}
		_captureHwnd = nullptr;
	}
	if (!_gfx) return;

	// 1. Hide all overlay windows first so DWM stops compositing them visibly.
	for (auto& mon : _gfx->monitors) {
		if (mon.hwnd) {
			ShowWindow(mon.hwnd.get(), SW_HIDE);
		}
	}

	// 2. Detach D2D targets, cached resources, and DComp visual/target bindings while HWNDs remain alive.
	for (auto& mon : _gfx->monitors) {
		if (mon.d2dContext) {
			mon.d2dContext->SetTarget(nullptr);
		}
		mon.res = {};
		if (mon.dcompVisual) {
			(void)mon.dcompVisual->SetContent(nullptr);
		}
		if (mon.dcompTarget) {
			(void)mon.dcompTarget->SetRoot(nullptr);
		}
	}

	// 3. Commit & wait for DWM to apply detachments BEFORE releasing targets/swapchains/HWNDs.
	if (_gfx->dcompDevice) {
		(void)_gfx->dcompDevice->Commit();
		(void)_gfx->dcompDevice->WaitForCommitCompletion();
	}

	// 4. Flush D3D11 immediate context to ensure GPU references are released cleanly.
	if (_gfx->d3dContext) {
		_gfx->d3dContext->ClearState();
		_gfx->d3dContext->Flush();
	}

	// 5. Release COM resources and finally destroy the overlay HWNDs.
	for (auto& mon : _gfx->monitors) {
		mon.d2dContext = nullptr;
		mon.frameLatencyWaitableObject.reset();
		mon.swapChain2 = nullptr;
		mon.swapChain = nullptr;
		mon.dcompVisual = nullptr;
		mon.dcompTarget = nullptr;
		mon.hwnd.reset();
	}
	_gfx->monitors.clear();
}

bool RegionPickerOverlay::_InstallLowLevelHooks() noexcept {
	_UninstallLowLevelHooks();
	s_activeInstance = this;
	_mouseHook.reset(SetWindowsHookExW(WH_MOUSE_LL, _LowLevelMouseProc, nullptr, 0));
	_keyboardHook.reset(SetWindowsHookExW(WH_KEYBOARD_LL, _LowLevelKeyboardProc, nullptr, 0));
	if (!_mouseHook || !_keyboardHook) {
		Logger::Get().Win32Error("RegionPickerOverlay SetWindowsHookExW failed");
		_UninstallLowLevelHooks();
		return false;
	}
	return true;
}

void RegionPickerOverlay::_UninstallLowLevelHooks() noexcept {
	_mouseHook.reset();
	_keyboardHook.reset();
	if (s_activeInstance == this) {
		s_activeInstance = nullptr;
	}
}

void RegionPickerOverlay::_SetOverlaysInteractive(bool interactive, HWND focusHwnd) noexcept {
	if (!_gfx) return;
	for (auto& mon : _gfx->monitors) {
		if (!mon.hwnd) continue;
		LONG_PTR exStyle = GetWindowLongPtrW(mon.hwnd.get(), GWL_EXSTYLE);
		if (interactive) {
			exStyle &= ~(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
		} else {
			exStyle |= (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
		}
		SetWindowLongPtrW(mon.hwnd.get(), GWL_EXSTYLE, exStyle);
		SetWindowPos(mon.hwnd.get(), HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
	}
	if (interactive && focusHwnd && IsWindow(focusHwnd)) {
		SetForegroundWindow(focusHwnd);
		SetFocus(focusHwnd);
	}
}

bool RegionPickerOverlay::Start(
	RegionPickRequest request,
	std::function<void(RegionPickResult)> onCompleted
) noexcept {
	if (_active) {
		return false;
	}

	_request = std::move(request);
	_onCompleted = std::move(onCompleted);
	_LoadLocalizedStrings();

	if (!_InitGraphics()) {
		_onCompleted = nullptr;
		return false;
	}

	_detector.CaptureWindowSnapshot(GetCurrentProcessId());

	if (!_CreateMonitorOverlays()) {
		_ReleaseGraphics();
		_onCompleted = nullptr;
		return false;
	}

	_active = true;
	_hoverGeneration = 0;
	_hoverResult = {};
	_hoverCandidateIdx = 0;
	_hoverUserPinnedLevel = false;
	_hoverHasUiaRefined = false;
	_lastUiaRequestPt = { LONG_MIN, LONG_MIN };
	_lButtonDownInHover = false;
	_transientWarning.clear();
	_lockedRootHwnd = nullptr;
	_lockedChildHwnd = nullptr;
	_lockedBaseSrcRect = {};
	_lockedRect = {};
	_lockedProfileMismatch = false;
	_selectedScalingModeIdx = -1;
	_selectedWindowed = false;
	_toolbar = {};
	_activeDragHandle = DragHandle::None;
	_hasConfirmHoverPt = false;
	_pressedToolbarBtn = ToolbarButton::None;
	_pressedDropdownIdx = -1;
	_lastHoveredToolbarBtn = ToolbarButton::None;
	_lastHoveredDropdownIdx = -1;
	_lastHoveringDisabledWindowed = false;
	_llMouseMovePending.store(false, std::memory_order_release);
	_renderTimerActive = false;
	_lastRenderTime = {};

	ShortcutService::Get().StopKeyboardHook();
	_shortcutHookPaused = true;

	_detector.StartAsyncWorker(_gfx->monitors[0].hwnd.get(), WM_APP_UIA_RESULT);
	_EnterHoverDetect(false);
	if (!_active) {
		return false;
	}

	POINT pt{};
	if (GetCursorPos(&pt)) {
		_hoverResult = _detector.QueryInstant(pt);
		_hoverCandidateIdx = 0;
		_lastUiaRequestPt = pt;
		++_hoverGeneration;
		if (_hoverResult.rootHwnd && _hoverResult.windowBlockReason == TargetBlockReason::None) {
			_detector.RequestAsyncRefine(pt, _hoverResult.rootHwnd, _hoverGeneration);
		}
	}

	// Render initial frame into all monitor swapchains before committing & showing overlays.
	for (auto& mon : _gfx->monitors) {
		mon.dirty = true;
	}
	_FlushDirtyRenders();
	for (const auto& mon : _gfx->monitors) {
		if (mon.dirty) {
			_StartRenderTimer();
			break;
		}
	}
	if (_gfx->dcompDevice) {
		(void)_gfx->dcompDevice->Commit();
	}
	_ShowMonitorOverlays();

	return true;
}

void RegionPickerOverlay::Cancel() noexcept {
	if (!_active) {
		return;
	}
	_Finish(RegionPickResult{ .confirmed = false });
}

void RegionPickerOverlay::_Finish(RegionPickResult result) noexcept {
	if (!_active) {
		return;
	}
	_active = false;
	_state = State::Inactive;
	_llMouseMovePending.store(false, std::memory_order_release);
	_UninstallLowLevelHooks();
	_detector.StopAsyncWorker();
	_ReleaseGraphics();

	if (_shortcutHookPaused) {
		_shortcutHookPaused = false;
		ShortcutService::Get().StartKeyboardHook();
	}

	auto callback = std::move(_onCompleted);
	_onCompleted = nullptr;
	if (callback) {
		callback(std::move(result));
	}
}

void RegionPickerOverlay::_EnterHoverDetect(bool renderNow) noexcept {
	if (_captureHwnd) {
		if (GetCapture() == _captureHwnd) {
			ReleaseCapture();
		}
		_captureHwnd = nullptr;
	}
	_activeDragHandle = DragHandle::None;
	_pressedToolbarBtn = ToolbarButton::None;
	_pressedDropdownIdx = -1;
	_lastHoveredToolbarBtn = ToolbarButton::None;
	_lastHoveredDropdownIdx = -1;
	_lastHoveringDisabledWindowed = false;
	_toolbar.dropdownOpen = false;
	_lButtonDownInHover = false;
	_hoverUserPinnedLevel = false;
	_hoverHasUiaRefined = false;
	_lastUiaRequestPt = { LONG_MIN, LONG_MIN };
	_llMouseMovePending.store(false, std::memory_order_release);
	_state = State::HoverDetect;
	if (renderNow) {
		_SetOverlaysInteractive(false);
	}
	if (!_InstallLowLevelHooks()) {
		Cancel();
		return;
	}
	if (renderNow) {
		_RequestRenderAll(true);
	}
}

void RegionPickerOverlay::_EnterAdjustConfirm(HWND rootHwnd, RECT selectedRect, HWND childHwnd) noexcept {
	_llMouseMovePending.store(false, std::memory_order_release);
	_UninstallLowLevelHooks();

	_lockedRootHwnd = rootHwnd;
	_lockedChildHwnd = childHwnd;
	_lockedProfileMismatch = false;
	_transientWarning.clear();
	_activeDragHandle = DragHandle::None;
	_lastHoveredToolbarBtn = ToolbarButton::None;
	_lastHoveredDropdownIdx = -1;
	_lastHoveringDisabledWindowed = false;
	_toolbar = {};

	bool captureTitleBar = false;
	if (_request.mode == RegionPickMode::ProfileCropping) {
		captureTitleBar = _request.targetProfileCaptureTitleBar;
	} else if (const Profile* p = ProfileService::Get().GetProfileForWindow(rootHwnd, false)) {
		captureTitleBar = p->IsCaptureTitleBar() &&
			p->captureMethod != CaptureMethod::GDI &&
			p->captureMethod != CaptureMethod::DwmSharedSurface;
	}

	if (!WindowHelper::CalcBaseSourceRect(rootHwnd, captureTitleBar, _lockedBaseSrcRect)) {
		RECT snapBase{};
		HWND dummy = nullptr;
		if (!_detector.FindRootWindowAtPoint(
			{ (selectedRect.left + selectedRect.right) / 2, (selectedRect.top + selectedRect.bottom) / 2 },
			dummy, snapBase)) {
			GetWindowRect(rootHwnd, &_lockedBaseSrcRect);
		} else {
			_lockedBaseSrcRect = snapBase;
		}
	}

	_lockedRect = {
		std::max(_lockedBaseSrcRect.left, selectedRect.left),
		std::max(_lockedBaseSrcRect.top, selectedRect.top),
		std::min(_lockedBaseSrcRect.right, selectedRect.right),
		std::min(_lockedBaseSrcRect.bottom, selectedRect.bottom)
	};
	if (_lockedRect.right - _lockedRect.left < MIN_SELECTION_SIZE ||
		_lockedRect.bottom - _lockedRect.top < MIN_SELECTION_SIZE) {
		_transientWarning = _strings.blockTooSmall;
		_EnterHoverDetect();
		return;
	}

	_lockedWindowTitle = Win32Helper::GetWindowTitle(rootHwnd);
	_lockedProcessName = Win32Helper::GetWindowExeName(rootHwnd);
	if (_lockedProcessName.size() > 4 &&
		_wcsicmp(_lockedProcessName.c_str() + _lockedProcessName.size() - 4, L".exe") == 0) {
		_lockedProcessName.resize(_lockedProcessName.size() - 4);
	}

	if (_request.mode == RegionPickMode::ProfileCropping) {
		if (!_request.targetProfileIsDefault) {
			const Profile* matched = ProfileService::Get().GetProfileForWindow(rootHwnd, false);
			const auto targetId = _request.targetProfileIdentity.lock();
			_lockedProfileMismatch = !matched || !targetId || matched->runtimeIdentity != targetId;
		}
	} else {
		const auto initPreview = ScalingService::Get().PreviewManualCapture(
			RegisterSessionWindow(rootHwnd), ManualCaptureOptions{});
		_selectedScalingModeIdx = initPreview.resolvedScalingMode;
		if (_selectedScalingModeIdx < 0 && !AppSettings::Get().ScalingModes().empty()) {
			_selectedScalingModeIdx = 0;
		}
		_selectedWindowed = false;
	}

	_state = State::AdjustConfirm;
	_RefreshConfirmPreview();

	const size_t targetMon = _FindMonitorForRect(_lockedRect);
	HWND focusHwnd = (_gfx && targetMon < _gfx->monitors.size()) ? _gfx->monitors[targetMon].hwnd.get() : nullptr;
	_SetOverlaysInteractive(true, focusHwnd);
	_UpdateToolbarLayout();
	_RequestRenderAll(true);
}

void RegionPickerOverlay::_RefreshConfirmPreview() noexcept {
	if (_request.mode != RegionPickMode::Scaling || !_lockedRootHwnd) {
		return;
	}
	ManualCaptureOptions opts;
	opts.windowedOverride = _selectedWindowed;
	if (_selectedScalingModeIdx >= 0) {
		opts.scalingModeOverride = _selectedScalingModeIdx;
	}
	Cropping crop{};
	if (_ComputeCurrentCropping(crop)) {
		opts.regionOverride = RegionCropOverride{
			.cropping = crop,
			.trackedChildHwnd = _lockedChildHwnd
		};
	}
	_confirmPreview = ScalingService::Get().PreviewManualCapture(
		RegisterSessionWindow(_lockedRootHwnd), opts);
	if (_selectedWindowed && !_confirmPreview.canUseWindowed) {
		_selectedWindowed = false;
		opts.windowedOverride = false;
		_confirmPreview = ScalingService::Get().PreviewManualCapture(
			RegisterSessionWindow(_lockedRootHwnd), opts);
	}
}

bool RegionPickerOverlay::_ComputeCurrentCropping(Cropping& outCropping, RECT* outClamped) const noexcept {
	float l = 0.0f, t = 0.0f, r = 0.0f, b = 0.0f;
	if (!ComputeCroppingFromScreenRect(_lockedBaseSrcRect, _lockedRect, MIN_SELECTION_SIZE, l, t, r, b, outClamped)) {
		return false;
	}
	outCropping = { l, t, r, b };
	return true;
}

void RegionPickerOverlay::_FlushPendingLowLevelMouseMove() noexcept {
	if (_llMouseMovePending.exchange(false, std::memory_order_acq_rel)) {
		const uint64_t packed = _llMouseMovePackedPt.load(std::memory_order_acquire);
		const POINT pt{
			static_cast<LONG>(static_cast<int32_t>(static_cast<uint32_t>(packed & 0xFFFFFFFFULL))),
			static_cast<LONG>(static_cast<int32_t>(static_cast<uint32_t>(packed >> 32)))
		};
		_OnHoverMouseMove(pt);
	}
}

void RegionPickerOverlay::_UpdateDragRect(POINT pt) noexcept {
	RECT raw{
		std::min(_dragAnchor.x, pt.x),
		std::min(_dragAnchor.y, pt.y),
		std::max(_dragAnchor.x, pt.x),
		std::max(_dragAnchor.y, pt.y)
	};
	const bool altDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
	if (!altDown && !_dragSnapTargets.empty()) {
		raw = SnapRectEdgesToCandidates(raw, _dragSnapTargets, MAGNETIC_SNAP_THRESHOLD_PX);
	}
	_dragCurrentRect = raw;
}

void RegionPickerOverlay::_OnHoverMouseMove(POINT pt) noexcept {
	if (!_active) return;

	if (_state == State::HoverDetect) {
		if (_lButtonDownInHover &&
			(std::abs(pt.x - _dragAnchor.x) > DRAG_START_THRESHOLD_PX ||
			 std::abs(pt.y - _dragAnchor.y) > DRAG_START_THRESHOLD_PX)) {
			_state = State::DragSelecting;
			_transientWarning.clear();
			HWND anchorRoot = nullptr;
			RECT anchorBase{};
			if (_detector.FindRootWindowAtPoint(_dragAnchor, anchorRoot, anchorBase)) {
				_dragSnapTargets = _detector.GetSnapRectsForWindow(anchorRoot);
			} else {
				_dragSnapTargets.clear();
			}
		} else {
			const bool hasCurrent = !_hoverResult.candidates.empty() && _hoverCandidateIdx < _hoverResult.candidates.size();
			const HWND prevRoot = _hoverResult.rootHwnd;
			const RECT prevRect = hasCurrent ? _hoverResult.candidates[_hoverCandidateIdx].screenRect : RECT{};
			const HWND prevChildHwnd = hasCurrent ? _hoverResult.candidates[_hoverCandidateIdx].childHwnd : nullptr;

			PointDetectionResult instant = _detector.QueryInstant(pt);
			const bool sameRoot = (instant.rootHwnd == prevRoot && prevRoot != nullptr);

			if (!sameRoot || instant.windowBlockReason != TargetBlockReason::None) {
				_hoverResult = std::move(instant);
				_hoverCandidateIdx = 0;
				_hoverUserPinnedLevel = false;
				_hoverHasUiaRefined = false;
				_transientWarning.clear();
				_lastUiaRequestPt = pt;
				++_hoverGeneration;

				if (_hoverResult.rootHwnd && _hoverResult.windowBlockReason == TargetBlockReason::None) {
					_detector.RequestAsyncRefine(pt, _hoverResult.rootHwnd, _hoverGeneration);
				}
				_RequestRenderAll(false);
				return;
			}

			// Same capturable top-level window:
			// 1. Real Win32 WS_CHILD window transitions (e.g. PotPlayer video pane vs playlist/toolbar) respond immediately
			//    unless the user explicitly pinned an enclosing container that still contains the cursor.
			const bool instantHasChild = !instant.candidates.empty() &&
				instant.candidates[0].source == DetectedElementSource::ChildWindow;
			const bool cursorInsidePrev = hasCurrent && (PtInRect(&prevRect, pt) != FALSE);
			if (instantHasChild && instant.candidates[0].childHwnd != prevChildHwnd &&
				(!_hoverUserPinnedLevel || !cursorInsidePrev)) {
				_hoverResult = std::move(instant);
				_hoverCandidateIdx = 0;
				_hoverUserPinnedLevel = false;
				_hoverHasUiaRefined = false;
				_lastUiaRequestPt = pt;
				++_hoverGeneration;
				_detector.RequestAsyncRefine(pt, _hoverResult.rootHwnd, _hoverGeneration);
				_RequestRenderAll(false);
				return;
			}

			// 2. Cursor stays inside the current selected rect:
			//    NEVER overwrite refined UIA highlight with coarse L1 top-level window!
			if (cursorInsidePrev) {
				if (!_hoverUserPinnedLevel) {
					const bool movedEnough = !_hoverHasUiaRefined ||
						std::abs(pt.x - _lastUiaRequestPt.x) >= 6 ||
						std::abs(pt.y - _lastUiaRequestPt.y) >= 6;
					if (movedEnough) {
						_lastUiaRequestPt = pt;
						++_hoverGeneration;
						_detector.RequestAsyncRefine(pt, _hoverResult.rootHwnd, _hoverGeneration);
					}
				}
				return;
			}

			// 3. Cursor moved outside prevRect within the same top-level window:
			//    release manual level lock, step cleanly to the smallest known candidate containing pt,
			//    and request async UIA refinement for the new area.
			_hoverUserPinnedLevel = false;
			bool steppedToExisting = false;
			for (size_t i = 0; i < _hoverResult.candidates.size(); ++i) {
				if (PtInRect(&_hoverResult.candidates[i].screenRect, pt)) {
					_hoverCandidateIdx = i;
					steppedToExisting = true;
					break;
				}
			}
			if (!steppedToExisting) {
				_hoverResult = std::move(instant);
				_hoverCandidateIdx = 0;
				_hoverHasUiaRefined = false;
			}

			_lastUiaRequestPt = pt;
			++_hoverGeneration;
			_detector.RequestAsyncRefine(pt, _hoverResult.rootHwnd, _hoverGeneration);

			const RECT curRect = (!_hoverResult.candidates.empty() && _hoverCandidateIdx < _hoverResult.candidates.size())
				? _hoverResult.candidates[_hoverCandidateIdx].screenRect : RECT{};
			if (curRect.left != prevRect.left || curRect.top != prevRect.top ||
				curRect.right != prevRect.right || curRect.bottom != prevRect.bottom) {
				_RequestRenderAll(false);
			}
			return;
		}
	}

	if (_state == State::DragSelecting) {
		_UpdateDragRect(pt);
		_RequestRenderAll(false);
	}
}

void RegionPickerOverlay::_OnHoverWheelOrTab(int delta) noexcept {
	if (_state != State::HoverDetect || _hoverResult.candidates.size() <= 1) {
		return;
	}
	const size_t count = _hoverResult.candidates.size();
	if (delta > 0) {
		_hoverCandidateIdx = (_hoverCandidateIdx + 1) % count;
	} else {
		_hoverCandidateIdx = (_hoverCandidateIdx + count - 1) % count;
	}
	_hoverUserPinnedLevel = true;
	_RequestRenderAll(true);
}

void RegionPickerOverlay::_OnHoverLButtonDown(POINT pt) noexcept {
	if (_state != State::HoverDetect) return;
	_lButtonDownInHover = true;
	_dragAnchor = pt;
	_dragCurrentRect = { pt.x, pt.y, pt.x, pt.y };
}

void RegionPickerOverlay::_OnHoverLButtonUp(POINT pt) noexcept {
	if (!_lButtonDownInHover && _state != State::DragSelecting) {
		return;
	}
	_lButtonDownInHover = false;

	if (_state == State::DragSelecting) {
		_UpdateDragRect(pt);
		RECT finalRect = _dragCurrentRect;
		if (finalRect.right - finalRect.left < MIN_SELECTION_SIZE ||
			finalRect.bottom - finalRect.top < MIN_SELECTION_SIZE) {
			_transientWarning = _strings.blockTooSmall;
			_state = State::HoverDetect;
			_RequestRenderAll(true);
			return;
		}

		const POINT center{ (finalRect.left + finalRect.right) / 2, (finalRect.top + finalRect.bottom) / 2 };
		HWND rootHwnd = nullptr;
		RECT baseSrc{};
		TargetBlockReason blockReason = TargetBlockReason::None;
		if (!_detector.FindRootWindowAtPoint(center, rootHwnd, baseSrc, nullptr, nullptr, &blockReason) &&
			!_detector.FindRootWindowAtPoint(_dragAnchor, rootHwnd, baseSrc, nullptr, nullptr, &blockReason)) {
			_transientWarning = _strings.blockNoWindow;
			_state = State::HoverDetect;
			_RequestRenderAll(true);
			return;
		}
		if (blockReason == TargetBlockReason::ForbiddenSystemWindow) {
			_transientWarning = _strings.blockForbidden;
			_state = State::HoverDetect;
			_RequestRenderAll(true);
			return;
		}
		if (blockReason == TargetBlockReason::HigherIntegrityLevel) {
			_transientWarning = _strings.blockHigherIL;
			_state = State::HoverDetect;
			_RequestRenderAll(true);
			return;
		}

		_EnterAdjustConfirm(rootHwnd, finalRect, nullptr);
		return;
	}

	if (_hoverResult.rootHwnd == nullptr || _hoverResult.candidates.empty()) {
		_transientWarning = _strings.blockNoWindow;
		_RequestRenderAll(true);
		return;
	}
	if (_hoverResult.windowBlockReason == TargetBlockReason::ForbiddenSystemWindow) {
		_transientWarning = _strings.blockForbidden;
		_RequestRenderAll(true);
		return;
	}
	if (_hoverResult.windowBlockReason == TargetBlockReason::HigherIntegrityLevel) {
		_transientWarning = _strings.blockHigherIL;
		_RequestRenderAll(true);
		return;
	}

	const size_t idx = std::min(_hoverCandidateIdx, _hoverResult.candidates.size() - 1);
	const auto& cand = _hoverResult.candidates[idx];
	if (cand.blockReason == TargetBlockReason::TooSmall ||
		cand.screenRect.right - cand.screenRect.left < MIN_SELECTION_SIZE ||
		cand.screenRect.bottom - cand.screenRect.top < MIN_SELECTION_SIZE) {
		_transientWarning = _strings.blockTooSmall;
		_RequestRenderAll(true);
		return;
	}

	(void)pt;
	_EnterAdjustConfirm(cand.rootHwnd, cand.screenRect,
		cand.source == DetectedElementSource::ChildWindow ? cand.childHwnd : nullptr);
}

void RegionPickerOverlay::_OnUiaResult(uint64_t generation) noexcept {
	if (_state != State::HoverDetect || generation != _hoverGeneration) {
		return;
	}
	PointDetectionResult refined;
	if (!_detector.ConsumeAsyncResult(generation, refined)) {
		return;
	}
	if (refined.rootHwnd != _hoverResult.rootHwnd || refined.candidates.empty()) {
		return;
	}

	const bool hasCurrent = !_hoverResult.candidates.empty() && _hoverCandidateIdx < _hoverResult.candidates.size();
	const RECT prevRect = hasCurrent ? _hoverResult.candidates[_hoverCandidateIdx].screenRect : RECT{};
	const HoverRefineResolution res = ResolveHoverRefinement(
		refined.candidates,
		refined.queryPoint,
		hasCurrent,
		prevRect,
		_hoverUserPinnedLevel,
		4
	);
	if (res.decision == HoverRefineDecision::KeepCurrentStable) {
		_hoverHasUiaRefined = true;
		return;
	}

	_hoverResult = std::move(refined);
	_hoverCandidateIdx = std::min(res.selectedIndex, _hoverResult.candidates.size() - 1);
	_hoverHasUiaRefined = true;
	_RequestRenderAll(true);
}

size_t RegionPickerOverlay::_FindMonitorForRect(const RECT& r) const noexcept {
	if (!_gfx || _gfx->monitors.empty()) return 0;
	const POINT center{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
	for (size_t i = 0; i < _gfx->monitors.size(); ++i) {
		if (PtInRect(&_gfx->monitors[i].rect, center)) {
			return i;
		}
	}
	int64_t bestOverlap = -1;
	size_t bestIdx = 0;
	for (size_t i = 0; i < _gfx->monitors.size(); ++i) {
		RECT inter{};
		if (IntersectRect(&inter, &r, &_gfx->monitors[i].rect)) {
			const int64_t area = RectArea(inter);
			if (area > bestOverlap) {
				bestOverlap = area;
				bestIdx = i;
			}
		}
	}
	return bestIdx;
}

size_t RegionPickerOverlay::_FindMonitorForHwnd(HWND hWnd) const noexcept {
	if (!_gfx) return 0;
	for (size_t i = 0; i < _gfx->monitors.size(); ++i) {
		if (_gfx->monitors[i].hwnd.get() == hWnd) {
			return i;
		}
	}
	return _gfx->monitors.size();
}

void RegionPickerOverlay::_UpdateToolbarLayout() noexcept {
	if (_state != State::AdjustConfirm || !_gfx || _gfx->monitors.empty()) {
		return;
	}
	_lastHoveredToolbarBtn = ToolbarButton::None;
	_lastHoveredDropdownIdx = -1;
	_lastHoveringDisabledWindowed = false;

	const size_t monIdx = _FindMonitorForRect(_lockedRect);
	const auto& mon = _gfx->monitors[monIdx];
	const float s = mon.dpiScale;
	const float monW = float(mon.rect.right - mon.rect.left);
	const float monH = float(mon.rect.bottom - mon.rect.top);

	const float pad = 6.0f * s;
	const float gap = 6.0f * s;
	const float divGap = 7.0f * s;
	const float btnH = 28.0f * s;
	const float barH = btnH + pad * 2.0f;

	float totalW = pad * 2.0f;
	float modeDropW = 0.0f;
	float wellPad = 2.0f * s;
	float fsW = 0.0f;
	float winW = 0.0f;
	float confirmW = 0.0f;
	float cancelW = 0.0f;
	const float closeW = btnH;

	if (_request.mode == RegionPickMode::Scaling) {
		modeDropW = 224.0f * s;
		fsW = 68.0f * s;
		winW = 68.0f * s;
		confirmW = 98.0f * s;
		cancelW = 66.0f * s;
		const float wellW = wellPad * 2.0f + fsW + 2.0f * s + winW;
		totalW += modeDropW + divGap * 2.0f + 1.0f + wellW + divGap * 2.0f + 1.0f +
			confirmW + gap + cancelW + 4.0f * s + closeW;
	} else {
		confirmW = 104.0f * s;
		cancelW = 66.0f * s;
		totalW += confirmW + gap + cancelW + 4.0f * s + closeW;
	}

	const float selRight = float(_lockedRect.right - mon.rect.left);
	const float selTop = float(_lockedRect.top - mon.rect.top);
	const float selBottom = float(_lockedRect.bottom - mon.rect.top);

	float barLeft = selRight - totalW;
	barLeft = std::clamp(barLeft, 12.0f * s, std::max(12.0f * s, monW - totalW - 12.0f * s));

	const float margin = 10.0f * s;
	float barTop = selBottom + margin;
	if (barTop + barH > monH - 12.0f * s) {
		if (selTop - margin - barH >= 52.0f * s) {
			barTop = selTop - margin - barH;
		} else {
			barTop = std::max(52.0f * s, selBottom - margin - barH);
		}
	}

	_toolbar.monitorIdx = monIdx;
	_toolbar.barRect = { barLeft, barTop, barLeft + totalW, barTop + barH };

	float x = barLeft + pad;
	const float y0 = barTop + pad;
	const float y1 = y0 + btnH;

	if (_request.mode == RegionPickMode::Scaling) {
		_toolbar.modeDropdownBtn = { x, y0, x + modeDropW, y1 };
		x += modeDropW + divGap;
		_toolbar.divider1X = x;
		x += 1.0f + divGap;

		const float wellW = wellPad * 2.0f + fsW + 2.0f * s + winW;
		_toolbar.modeWellRect = { x, y0, x + wellW, y1 };
		const float segY0 = y0 + wellPad;
		const float segY1 = y1 - wellPad;
		_toolbar.fullscreenBtn = { x + wellPad, segY0, x + wellPad + fsW, segY1 };
		_toolbar.windowedBtn = { x + wellPad + fsW + 2.0f * s, segY0, x + wellPad + fsW + 2.0f * s + winW, segY1 };
		x += wellW + divGap;

		_toolbar.divider2X = x;
		x += 1.0f + divGap;

		_toolbar.confirmBtn = { x, y0, x + confirmW, y1 };
		x += confirmW + gap;
		_toolbar.cancelBtn = { x, y0, x + cancelW, y1 };
		x += cancelW + 4.0f * s;
		_toolbar.closeBtn = { x, y0, x + closeW, y1 };
	} else {
		_toolbar.modeDropdownBtn = {};
		_toolbar.modeWellRect = {};
		_toolbar.fullscreenBtn = {};
		_toolbar.windowedBtn = {};
		_toolbar.divider1X = 0.0f;
		_toolbar.divider2X = 0.0f;
		_toolbar.confirmBtn = { x, y0, x + confirmW, y1 };
		x += confirmW + gap;
		_toolbar.cancelBtn = { x, y0, x + cancelW, y1 };
		x += cancelW + 4.0f * s;
		_toolbar.closeBtn = { x, y0, x + closeW, y1 };
	}

	_toolbar.dropdownItemRects.clear();
	if (_toolbar.dropdownOpen && _request.mode == RegionPickMode::Scaling) {
		const auto& modes = AppSettings::Get().ScalingModes();
		const int totalItems = static_cast<int>(modes.size());
		const int visibleCount = std::min(totalItems, _toolbar.dropdownMaxVisible);
		_toolbar.dropdownItemHeight = 30.0f * s;
		const float dropPad = 5.0f * s;
		const float dropW = std::max(modeDropW, 256.0f * s);
		const float dropH = visibleCount > 0 ? (visibleCount * _toolbar.dropdownItemHeight + dropPad * 2.0f) : (36.0f * s);

		const int maxScroll = std::max(0, totalItems - visibleCount);
		_toolbar.dropdownScrollOffset = std::clamp(_toolbar.dropdownScrollOffset, 0, maxScroll);

		float dropLeft = _toolbar.modeDropdownBtn.left;
		dropLeft = std::clamp(dropLeft, 12.0f * s, std::max(12.0f * s, monW - dropW - 12.0f * s));
		float dropTop = _toolbar.barRect.bottom + 6.0f * s;
		if (dropTop + dropH > monH - 12.0f * s) {
			dropTop = std::max(12.0f * s, _toolbar.barRect.top - 6.0f * s - dropH);
		}
		_toolbar.dropdownRect = { dropLeft, dropTop, dropLeft + dropW, dropTop + dropH };

		const float scrollReserve = (totalItems > visibleCount) ? (8.0f * s) : 0.0f;
		for (int i = 0; i < visibleCount; ++i) {
			const float iy0 = dropTop + dropPad + i * _toolbar.dropdownItemHeight;
			_toolbar.dropdownItemRects.push_back(
				{ dropLeft + dropPad, iy0, dropLeft + dropW - dropPad - scrollReserve, iy0 + _toolbar.dropdownItemHeight });
		}
	}

	if (_hasConfirmHoverPt && _gfx && _toolbar.monitorIdx < _gfx->monitors.size()) {
		const float lx = float(_confirmHoverScreenPt.x - _gfx->monitors[_toolbar.monitorIdx].rect.left);
		const float ly = float(_confirmHoverScreenPt.y - _gfx->monitors[_toolbar.monitorIdx].rect.top);
		int dropIdx = -1;
		_lastHoveredToolbarBtn = _HitTestToolbar(_toolbar.monitorIdx, lx, ly, &dropIdx);
		_lastHoveredDropdownIdx = dropIdx;
		_lastHoveringDisabledWindowed = (_request.mode == RegionPickMode::Scaling) &&
			!_confirmPreview.canUseWindowed &&
			PtInRectF(_toolbar.windowedBtn, lx, ly);
	}
}

RegionPickerOverlay::DragHandle RegionPickerOverlay::_HitTestHandle(POINT screenPt) const noexcept {
	if (_state != State::AdjustConfirm) {
		return DragHandle::None;
	}
	const size_t monIdx = _FindMonitorForRect(_lockedRect);
	const float s = (_gfx && monIdx < _gfx->monitors.size()) ? _gfx->monitors[monIdx].dpiScale : 1.0f;
	const int hitR = std::max(6, static_cast<int>(std::lround(7.0f * s)));

	const int midX = (_lockedRect.left + _lockedRect.right) / 2;
	const int midY = (_lockedRect.top + _lockedRect.bottom) / 2;

	auto nearPt = [screenPt, hitR](int x, int y) noexcept {
		return std::abs(screenPt.x - x) <= hitR && std::abs(screenPt.y - y) <= hitR;
	};

	if (nearPt(_lockedRect.left, _lockedRect.top)) return DragHandle::TopLeft;
	if (nearPt(_lockedRect.right, _lockedRect.top)) return DragHandle::TopRight;
	if (nearPt(_lockedRect.left, _lockedRect.bottom)) return DragHandle::BottomLeft;
	if (nearPt(_lockedRect.right, _lockedRect.bottom)) return DragHandle::BottomRight;
	if (nearPt(midX, _lockedRect.top)) return DragHandle::Top;
	if (nearPt(midX, _lockedRect.bottom)) return DragHandle::Bottom;
	if (nearPt(_lockedRect.left, midY)) return DragHandle::Left;
	if (nearPt(_lockedRect.right, midY)) return DragHandle::Right;

	if (screenPt.y >= _lockedRect.top && screenPt.y <= _lockedRect.bottom) {
		if (std::abs(screenPt.x - _lockedRect.left) <= hitR) return DragHandle::Left;
		if (std::abs(screenPt.x - _lockedRect.right) <= hitR) return DragHandle::Right;
	}
	if (screenPt.x >= _lockedRect.left && screenPt.x <= _lockedRect.right) {
		if (std::abs(screenPt.y - _lockedRect.top) <= hitR) return DragHandle::Top;
		if (std::abs(screenPt.y - _lockedRect.bottom) <= hitR) return DragHandle::Bottom;
	}

	if (PtInRect(&_lockedRect, screenPt)) {
		return DragHandle::Move;
	}
	return DragHandle::None;
}

void RegionPickerOverlay::_ApplyHandleDrag(POINT screenPt) noexcept {
	const int dx = screenPt.x - _adjustDragStartPt.x;
	const int dy = screenPt.y - _adjustDragStartPt.y;
	RECT r = _adjustDragStartRect;

	switch (_activeDragHandle) {
	case DragHandle::Move:
	{
		const int w = r.right - r.left;
		const int h = r.bottom - r.top;
		LONG newLeft = std::clamp(r.left + dx, _lockedBaseSrcRect.left, _lockedBaseSrcRect.right - w);
		LONG newTop = std::clamp(r.top + dy, _lockedBaseSrcRect.top, _lockedBaseSrcRect.bottom - h);
		r = { newLeft, newTop, newLeft + w, newTop + h };
		break;
	}
	case DragHandle::Left:
		r.left = std::clamp(r.left + dx, _lockedBaseSrcRect.left, r.right - MIN_SELECTION_SIZE);
		break;
	case DragHandle::Right:
		r.right = std::clamp(r.right + dx, r.left + MIN_SELECTION_SIZE, _lockedBaseSrcRect.right);
		break;
	case DragHandle::Top:
		r.top = std::clamp(r.top + dy, _lockedBaseSrcRect.top, r.bottom - MIN_SELECTION_SIZE);
		break;
	case DragHandle::Bottom:
		r.bottom = std::clamp(r.bottom + dy, r.top + MIN_SELECTION_SIZE, _lockedBaseSrcRect.bottom);
		break;
	case DragHandle::TopLeft:
		r.left = std::clamp(r.left + dx, _lockedBaseSrcRect.left, r.right - MIN_SELECTION_SIZE);
		r.top = std::clamp(r.top + dy, _lockedBaseSrcRect.top, r.bottom - MIN_SELECTION_SIZE);
		break;
	case DragHandle::TopRight:
		r.right = std::clamp(r.right + dx, r.left + MIN_SELECTION_SIZE, _lockedBaseSrcRect.right);
		r.top = std::clamp(r.top + dy, _lockedBaseSrcRect.top, r.bottom - MIN_SELECTION_SIZE);
		break;
	case DragHandle::BottomLeft:
		r.left = std::clamp(r.left + dx, _lockedBaseSrcRect.left, r.right - MIN_SELECTION_SIZE);
		r.bottom = std::clamp(r.bottom + dy, r.top + MIN_SELECTION_SIZE, _lockedBaseSrcRect.bottom);
		break;
	case DragHandle::BottomRight:
		r.right = std::clamp(r.right + dx, r.left + MIN_SELECTION_SIZE, _lockedBaseSrcRect.right);
		r.bottom = std::clamp(r.bottom + dy, r.top + MIN_SELECTION_SIZE, _lockedBaseSrcRect.bottom);
		break;
	default:
		return;
	}

	if (r.left != _lockedRect.left || r.top != _lockedRect.top ||
		r.right != _lockedRect.right || r.bottom != _lockedRect.bottom) {
		_lockedRect = r;
		_lockedChildHwnd = nullptr;
		_UpdateToolbarLayout();
		_RequestRenderAll(false);
	}
}

void RegionPickerOverlay::_ApplyNudge(int dx, int dy, bool resize) noexcept {
	if (_state != State::AdjustConfirm) return;
	RECT r = _lockedRect;
	if (resize) {
		r.right = std::clamp(r.right + dx, r.left + MIN_SELECTION_SIZE, _lockedBaseSrcRect.right);
		r.bottom = std::clamp(r.bottom + dy, r.top + MIN_SELECTION_SIZE, _lockedBaseSrcRect.bottom);
	} else {
		const int w = r.right - r.left;
		const int h = r.bottom - r.top;
		const LONG nl = std::clamp(r.left + dx, _lockedBaseSrcRect.left, _lockedBaseSrcRect.right - w);
		const LONG nt = std::clamp(r.top + dy, _lockedBaseSrcRect.top, _lockedBaseSrcRect.bottom - h);
		r = { nl, nt, nl + w, nt + h };
	}
	if (r.left != _lockedRect.left || r.top != _lockedRect.top ||
		r.right != _lockedRect.right || r.bottom != _lockedRect.bottom) {
		_lockedRect = r;
		_lockedChildHwnd = nullptr;
		_RefreshConfirmPreview();
		_UpdateToolbarLayout();
		_RequestRenderAll(true);
	}
}

RegionPickerOverlay::ToolbarButton RegionPickerOverlay::_HitTestToolbar(
	size_t monIdx,
	float lx,
	float ly,
	int* outDropdownIdx
) const noexcept {
	if (outDropdownIdx) {
		*outDropdownIdx = -1;
	}
	if (_state != State::AdjustConfirm || monIdx != _toolbar.monitorIdx) {
		return ToolbarButton::None;
	}
	if (_toolbar.dropdownOpen && PtInRectF(_toolbar.dropdownRect, lx, ly)) {
		const auto& modes = AppSettings::Get().ScalingModes();
		for (size_t i = 0; i < _toolbar.dropdownItemRects.size(); ++i) {
			if (PtInRectF(_toolbar.dropdownItemRects[i], lx, ly)) {
				const int idx = _toolbar.dropdownScrollOffset + static_cast<int>(i);
				if (idx >= 0 && static_cast<size_t>(idx) < modes.size()) {
					if (outDropdownIdx) *outDropdownIdx = idx;
					return ToolbarButton::DropdownItem;
				}
			}
		}
		return ToolbarButton::None;
	}
	if (!PtInRectF(_toolbar.barRect, lx, ly)) {
		return ToolbarButton::None;
	}
	if (_request.mode == RegionPickMode::Scaling) {
		if (PtInRectF(_toolbar.modeDropdownBtn, lx, ly)) return ToolbarButton::ModeDropdown;
		if (PtInRectF(_toolbar.fullscreenBtn, lx, ly)) return ToolbarButton::Fullscreen;
		if (PtInRectF(_toolbar.windowedBtn, lx, ly)) return ToolbarButton::Windowed;
	}
	if (PtInRectF(_toolbar.confirmBtn, lx, ly)) return ToolbarButton::Confirm;
	if (PtInRectF(_toolbar.cancelBtn, lx, ly)) return ToolbarButton::Reselect;
	if (PtInRectF(_toolbar.closeBtn, lx, ly)) return ToolbarButton::Close;
	return ToolbarButton::None;
}

bool RegionPickerOverlay::_ExecuteToolbarAction(ToolbarButton btn, int dropdownIdx) noexcept {
	switch (btn) {
	case ToolbarButton::DropdownItem:
	{
		const auto& modes = AppSettings::Get().ScalingModes();
		if (dropdownIdx >= 0 && static_cast<size_t>(dropdownIdx) < modes.size()) {
			_selectedScalingModeIdx = dropdownIdx;
			_toolbar.dropdownOpen = false;
			_RefreshConfirmPreview();
			_UpdateToolbarLayout();
			_RequestRenderAll(true);
		}
		return true;
	}
	case ToolbarButton::ModeDropdown:
		if (_request.mode == RegionPickMode::Scaling && !AppSettings::Get().ScalingModes().empty()) {
			_toolbar.dropdownOpen = !_toolbar.dropdownOpen;
			if (_toolbar.dropdownOpen && _selectedScalingModeIdx >= 0) {
				const int visible = _toolbar.dropdownMaxVisible;
				if (_selectedScalingModeIdx >= visible) {
					_toolbar.dropdownScrollOffset = _selectedScalingModeIdx - visible / 2;
				}
			}
			_UpdateToolbarLayout();
			_RequestRenderAll(true);
		}
		return true;
	case ToolbarButton::Fullscreen:
		if (_request.mode == RegionPickMode::Scaling && _selectedWindowed) {
			_selectedWindowed = false;
			_RefreshConfirmPreview();
			_RequestRenderAll(true);
		}
		return true;
	case ToolbarButton::Windowed:
		if (_request.mode == RegionPickMode::Scaling && _confirmPreview.canUseWindowed && !_selectedWindowed) {
			_selectedWindowed = true;
			_RefreshConfirmPreview();
			_RequestRenderAll(true);
		}
		return true;
	case ToolbarButton::Confirm:
		_TryConfirm();
		return true;
	case ToolbarButton::Reselect:
		_EnterHoverDetect();
		return true;
	case ToolbarButton::Close:
		Cancel();
		return true;
	default:
		return false;
	}
}

void RegionPickerOverlay::_TryConfirm() noexcept {
	if (_state != State::AdjustConfirm || !_lockedRootHwnd) {
		return;
	}
	Cropping crop{};
	RECT clamped{};
	if (!_ComputeCurrentCropping(crop, &clamped)) {
		return;
	}
	if (_request.mode == RegionPickMode::Scaling) {
		_RefreshConfirmPreview();
		if (!_confirmPreview.valid) {
			return;
		}
	}

	RegionPickResult res;
	res.confirmed = true;
	res.rootHwnd = _lockedRootHwnd;
	res.trackedChildHwnd = _lockedChildHwnd;
	res.selectedScreenRect = clamped;
	res.cropping = crop;
	res.windowed = _selectedWindowed;
	res.scalingModeIdx = _selectedScalingModeIdx;
	_Finish(std::move(res));
}

void RegionPickerOverlay::_ComputeActiveRenderTarget(
	bool& outHasHighlight,
	RECT& outActiveRect,
	size_t& outActiveMonIdx
) const noexcept {
	outHasHighlight = false;
	outActiveRect = {};
	outActiveMonIdx = 0;

	if (_state == State::HoverDetect) {
		if (!_hoverResult.candidates.empty() && _hoverCandidateIdx < _hoverResult.candidates.size()) {
			outActiveRect = _hoverResult.candidates[_hoverCandidateIdx].screenRect;
			outHasHighlight = true;
		}
	} else if (_state == State::DragSelecting) {
		outActiveRect = _dragCurrentRect;
		outHasHighlight = (outActiveRect.right > outActiveRect.left && outActiveRect.bottom > outActiveRect.top);
	} else if (_state == State::AdjustConfirm) {
		outActiveRect = _lockedRect;
		outHasHighlight = true;
	}

	if (outHasHighlight) {
		outActiveMonIdx = _FindMonitorForRect(outActiveRect);
	} else if (_gfx && !_gfx->monitors.empty()) {
		POINT curPt{};
		if (GetCursorPos(&curPt)) {
			for (size_t i = 0; i < _gfx->monitors.size(); ++i) {
				if (PtInRect(&_gfx->monitors[i].rect, curPt)) {
					outActiveMonIdx = i;
					break;
				}
			}
		}
	}
}

void RegionPickerOverlay::_RequestRenderAll(bool immediate) noexcept {
	if (!_active || !_gfx || _gfx->monitors.empty()) return;

	bool hasHighlight = false;
	RECT activeRect{};
	size_t activeMonIdx = 0;
	_ComputeActiveRenderTarget(hasHighlight, activeRect, activeMonIdx);

	for (size_t i = 0; i < _gfx->monitors.size(); ++i) {
		auto& mon = _gfx->monitors[i];
		RECT inter{};
		const bool hasLocalCutout = hasHighlight && IntersectRect(&inter, &activeRect, &mon.rect);
		const bool needsNonScrim = hasLocalCutout ||
			(i == activeMonIdx) ||
			(_state == State::AdjustConfirm && i == _toolbar.monitorIdx);
		if (!needsNonScrim && mon.renderedOnce && mon.renderedEmptyScrimOnly) {
			continue;
		}
		mon.dirty = true;
	}

	_ScheduleRender(immediate);
}

void RegionPickerOverlay::_RequestRenderMonitor(size_t monIdx, bool immediate) noexcept {
	if (!_active || !_gfx || monIdx >= _gfx->monitors.size()) return;
	_gfx->monitors[monIdx].dirty = true;
	_ScheduleRender(immediate);
}

void RegionPickerOverlay::_ScheduleRender(bool immediate) noexcept {
	if (!_active || !_gfx || _gfx->monitors.empty()) return;

	const auto now = std::chrono::steady_clock::now();
	const bool elapsedEnough = (_lastRenderTime == std::chrono::steady_clock::time_point{}) ||
		(now - _lastRenderTime >= std::chrono::milliseconds(RENDER_COALESCE_INTERVAL_MS));

	if (immediate || (elapsedEnough && !_renderTimerActive)) {
		_FlushDirtyRenders();
		bool anyStillDirty = false;
		for (const auto& mon : _gfx->monitors) {
			if (mon.dirty) {
				anyStillDirty = true;
				break;
			}
		}
		if (anyStillDirty) {
			_StartRenderTimer();
		}
	} else {
		_StartRenderTimer();
	}
}

void RegionPickerOverlay::_FlushDirtyRenders() noexcept {
	if (!_active || !_gfx) return;
	bool presentedAny = false;
	for (size_t i = 0; i < _gfx->monitors.size(); ++i) {
		if (_gfx->monitors[i].dirty) {
			if (_RenderMonitor(i)) {
				presentedAny = true;
			}
		}
	}
	if (presentedAny) {
		_lastRenderTime = std::chrono::steady_clock::now();
	}
}

void RegionPickerOverlay::_StartRenderTimer() noexcept {
	if (_renderTimerActive || !_gfx || _gfx->monitors.empty() || !_gfx->monitors[0].hwnd) {
		return;
	}
	if (SetTimer(_gfx->monitors[0].hwnd.get(), RENDER_TIMER_ID, RENDER_COALESCE_INTERVAL_MS, nullptr) != 0) {
		_renderTimerActive = true;
	}
}

void RegionPickerOverlay::_StopRenderTimer() noexcept {
	if (!_renderTimerActive) {
		return;
	}
	_renderTimerActive = false;
	if (_gfx && !_gfx->monitors.empty() && _gfx->monitors[0].hwnd) {
		KillTimer(_gfx->monitors[0].hwnd.get(), RENDER_TIMER_ID);
	}
}

void RegionPickerOverlay::_OnRenderTimer() noexcept {
	_StopRenderTimer();
	if (!_active || !_gfx) return;
	_FlushDirtyRenders();
	for (const auto& mon : _gfx->monitors) {
		if (mon.dirty) {
			_StartRenderTimer();
			break;
		}
	}
}

bool RegionPickerOverlay::_RenderMonitor(size_t monIdx) noexcept {
	if (!_gfx || monIdx >= _gfx->monitors.size()) return false;
	auto& mon = _gfx->monitors[monIdx];
	if (!mon.swapChain || !mon.d2dContext) return false;

	if (mon.frameLatencyWaitableObject && !mon.latencyTokenAcquired) {
		const DWORD wr = WaitForSingleObject(mon.frameLatencyWaitableObject.get(), 0);
		if (wr == WAIT_OBJECT_0) {
			mon.latencyTokenAcquired = true;
		} else if (wr == WAIT_TIMEOUT) {
			mon.dirty = true;
			return false;
		} else {
			mon.dirty = false;
			return false;
		}
	}

	winrt::com_ptr<IDXGISurface> surface;
	if (FAILED(mon.swapChain->GetBuffer(0, IID_PPV_ARGS(surface.put()))) || !surface) {
		mon.dirty = false;
		return false;
	}

	D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
		D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
		D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
		96.0f, 96.0f);
	winrt::com_ptr<ID2D1Bitmap1> targetBitmap;
	if (FAILED(mon.d2dContext->CreateBitmapFromDxgiSurface(surface.get(), &bp, targetBitmap.put())) || !targetBitmap) {
		mon.dirty = false;
		return false;
	}

	auto* ctx = mon.d2dContext.get();
	auto* dwf = _gfx->dwriteFactory.get();
	const auto& res = mon.res;
	ctx->SetTarget(targetBitmap.get());
	ctx->BeginDraw();
	ctx->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

	const float monW = float(mon.rect.right - mon.rect.left);
	const float monH = float(mon.rect.bottom - mon.rect.top);
	const float s = mon.dpiScale;

	const auto& scrimBrush = res.scrimBrush;
	const auto& panelBgBrush = res.panelBgBrush;
	const auto& popupBgBrush = res.popupBgBrush;
	const auto& wellBgBrush = res.wellBgBrush;
	const auto& frameBgBrush = res.frameBgBrush;
	const auto& frameHoverBrush = res.frameHoverBrush;
	const auto& frameActiveBrush = res.frameActiveBrush;
	const auto& segActiveBrush = res.segActiveBrush;
	const auto& subtleHoverBrush = res.subtleHoverBrush;
	const auto& subtleActiveBrush = res.subtleActiveBrush;
	const auto& borderBrush = res.borderBrush;
	const auto& dividerBrush = res.dividerBrush;
	const auto& skyAccentBrush = res.skyAccentBrush;
	const auto& primaryBlueBrush = res.primaryBlueBrush;
	const auto& primaryHoverBrush = res.primaryHoverBrush;
	const auto& primaryActiveBrush = res.primaryActiveBrush;
	const auto& dropSelectedBrush = res.dropSelectedBrush;
	const auto& dropHoverBrush = res.dropHoverBrush;
	const auto& scrollThumbBrush = res.scrollThumbBrush;
	const auto& closeHoverBrush = res.closeHoverBrush;
	const auto& closeActiveBrush = res.closeActiveBrush;
	const auto& warnBrush = res.warnBrush;
	const auto& darkOutlineBrush = res.darkOutlineBrush;
	const auto& textPrimaryBrush = res.textPrimaryBrush;
	const auto& textSecondaryBrush = res.textSecondaryBrush;
	const auto& textDisabledBrush = res.textDisabledBrush;
	const auto& whiteBrush = res.whiteBrush;

	bool hasHighlight = false;
	RECT activeScreenRect{};
	bool isWarning = false;
	std::wstring infoChipText;
	std::wstring topHintText;
	bool topHintIsWarning = false;

	const float hoverX = _hasConfirmHoverPt ? float(_confirmHoverScreenPt.x - mon.rect.left) : -10000.0f;
	const float hoverY = _hasConfirmHoverPt ? float(_confirmHoverScreenPt.y - mon.rect.top) : -10000.0f;

	if (_state == State::HoverDetect) {
		if (!_hoverResult.candidates.empty() && _hoverCandidateIdx < _hoverResult.candidates.size()) {
			const auto& cand = _hoverResult.candidates[_hoverCandidateIdx];
			activeScreenRect = cand.screenRect;
			hasHighlight = true;
			const int w = activeScreenRect.right - activeScreenRect.left;
			const int h = activeScreenRect.bottom - activeScreenRect.top;

			if (_hoverResult.windowBlockReason == TargetBlockReason::ForbiddenSystemWindow) {
				isWarning = true;
				infoChipText = _strings.blockForbidden;
			} else if (_hoverResult.windowBlockReason == TargetBlockReason::HigherIntegrityLevel) {
				isWarning = true;
				infoChipText = _strings.blockHigherIL;
			} else if (cand.blockReason == TargetBlockReason::TooSmall || w < MIN_SELECTION_SIZE || h < MIN_SELECTION_SIZE) {
				isWarning = true;
				infoChipText = _strings.blockTooSmall;
			} else {
				const std::wstring aspect = FormatAspectRatio(w, h);
				const double scaleX = double(mon.rect.right - mon.rect.left) / double(w);
				const double scaleY = double(mon.rect.bottom - mon.rect.top) / double(h);
				const double fitScale = std::min(scaleX, scaleY);
				if (!cand.processName.empty()) {
					infoChipText = fmt::format(L"{}  \x00B7  {}\x00D7{} ({})  \x00B7  \x00D7{:.2f}",
						cand.processName, w, h, aspect, fitScale);
				} else {
					infoChipText = fmt::format(L"{}\x00D7{} ({})  \x00B7  \x00D7{:.2f}", w, h, aspect, fitScale);
				}
				if (_hoverResult.candidates.size() > 1) {
					infoChipText += fmt::format(L"  [{}/{}]", _hoverCandidateIdx + 1, _hoverResult.candidates.size());
				}
			}
		} else if (!_transientWarning.empty()) {
			isWarning = true;
			infoChipText = _transientWarning;
		}
		topHintText = _strings.hintHover;
	} else if (_state == State::DragSelecting) {
		activeScreenRect = _dragCurrentRect;
		hasHighlight = (activeScreenRect.right > activeScreenRect.left && activeScreenRect.bottom > activeScreenRect.top);
		const int w = activeScreenRect.right - activeScreenRect.left;
		const int h = activeScreenRect.bottom - activeScreenRect.top;
		isWarning = (w < MIN_SELECTION_SIZE || h < MIN_SELECTION_SIZE);
		const std::wstring aspect = FormatAspectRatio(w, h);
		infoChipText = fmt::format(L"{}\x00D7{} ({})", w, h, aspect);
		if (isWarning) {
			infoChipText += L"  \x00B7  " + _strings.blockTooSmall;
		}
		topHintText = _strings.hintHover;
	} else if (_state == State::AdjustConfirm) {
		activeScreenRect = _lockedRect;
		hasHighlight = true;
		const int w = activeScreenRect.right - activeScreenRect.left;
		const int h = activeScreenRect.bottom - activeScreenRect.top;
		const std::wstring aspect = FormatAspectRatio(w, h);

		if (_request.mode == RegionPickMode::ProfileCropping) {
			Cropping crop{};
			if (_ComputeCurrentCropping(crop)) {
				infoChipText = fmt::format(L"{}\x00D7{} ({})  \x00B7  ", w, h, aspect) + fmt::format(
					fmt::runtime(_strings.cropInsetsFormat),
					static_cast<int>(std::lround(crop.Left)),
					static_cast<int>(std::lround(crop.Top)),
					static_cast<int>(std::lround(crop.Right)),
					static_cast<int>(std::lround(crop.Bottom)));
			} else {
				infoChipText = fmt::format(L"{}\x00D7{} ({})", w, h, aspect);
			}
			if (_lockedProfileMismatch) {
				isWarning = true;
				topHintIsWarning = true;
				topHintText = _strings.warnProfileMismatch;
			} else {
				topHintText = _strings.hintAdjust;
			}
		} else {
			const double fitScale = std::min(
				double(mon.rect.right - mon.rect.left) / double(std::max(1, w)),
				double(mon.rect.bottom - mon.rect.top) / double(std::max(1, h)));
			if (!_lockedProcessName.empty()) {
				infoChipText = fmt::format(L"{}  \x00B7  {}\x00D7{} ({})  \x00B7  \x00D7{:.2f}",
					_lockedProcessName, w, h, aspect, fitScale);
			} else {
				infoChipText = fmt::format(L"{}\x00D7{} ({})  \x00B7  \x00D7{:.2f}", w, h, aspect, fitScale);
			}
			const bool hoveringDisabledWindowed = (monIdx == _toolbar.monitorIdx) &&
				!_confirmPreview.canUseWindowed && PtInRectF(_toolbar.windowedBtn, hoverX, hoverY);
			if (!_confirmPreview.valid) {
				isWarning = true;
				topHintIsWarning = true;
				topHintText = _strings.noEffectGroup;
			} else if (hoveringDisabledWindowed) {
				topHintIsWarning = true;
				topHintText = _strings.blockWindowedUnavailable;
			} else {
				topHintText = _strings.hintAdjust;
			}
		}
	}

	// 1. Dimmed backdrop scrim + crisp #4CC2FF cutout selection frame + refined handles
	RECT inter{};
	const bool hasLocalCutout = hasHighlight && IntersectRect(&inter, &activeScreenRect, &mon.rect);
	if (hasLocalCutout) {
		const float cx0 = float(inter.left - mon.rect.left);
		const float cy0 = float(inter.top - mon.rect.top);
		const float cx1 = float(inter.right - mon.rect.left);
		const float cy1 = float(inter.bottom - mon.rect.top);

		if (cy0 > 0.0f) ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, monW, cy0), scrimBrush.get());
		if (cy1 < monH) ctx->FillRectangle(D2D1::RectF(0.0f, cy1, monW, monH), scrimBrush.get());
		if (cx0 > 0.0f) ctx->FillRectangle(D2D1::RectF(0.0f, cy0, cx0, cy1), scrimBrush.get());
		if (cx1 < monW) ctx->FillRectangle(D2D1::RectF(cx1, cy0, monW, cy1), scrimBrush.get());

		const float strokeW = std::max(2.0f, std::round(2.0f * s));
		const D2D1_RECT_F borderRect = D2D1::RectF(
			cx0 + strokeW * 0.5f, cy0 + strokeW * 0.5f,
			cx1 - strokeW * 0.5f, cy1 - strokeW * 0.5f);
		ctx->DrawRectangle(D2D1::RectF(cx0 - 0.5f, cy0 - 0.5f, cx1 + 0.5f, cy1 + 0.5f), darkOutlineBrush.get(), strokeW + 1.5f);
		ctx->DrawRectangle(borderRect, isWarning ? warnBrush.get() : skyAccentBrush.get(), strokeW);

		if (_state == State::AdjustConfirm) {
			const float mx = (cx0 + cx1) * 0.5f;
			const float my = (cy0 + cy1) * 0.5f;
			const float cornerR = 4.5f * s;
			const D2D1_POINT_2F corners[4] = {
				{ cx0, cy0 }, { cx1, cy0 }, { cx0, cy1 }, { cx1, cy1 }
			};
			for (const auto& p : corners) {
				const D2D1_ELLIPSE shadowEl = D2D1::Ellipse(D2D1::Point2F(p.x, p.y + 1.0f * s), cornerR + 1.0f * s, cornerR + 1.0f * s);
				ctx->FillEllipse(shadowEl, darkOutlineBrush.get());
				const D2D1_ELLIPSE el = D2D1::Ellipse(p, cornerR, cornerR);
				ctx->FillEllipse(el, whiteBrush.get());
				ctx->DrawEllipse(el, skyAccentBrush.get(), std::max(1.5f, 1.5f * s));
			}

			// Edge midpoint rounded pills
			const float pillHalfLong = 6.5f * s;
			const float pillHalfShort = 2.2f * s;
			const D2D1_RECT_F edgeRects[4] = {
				D2D1::RectF(mx - pillHalfLong, cy0 - pillHalfShort, mx + pillHalfLong, cy0 + pillHalfShort),
				D2D1::RectF(mx - pillHalfLong, cy1 - pillHalfShort, mx + pillHalfLong, cy1 + pillHalfShort),
				D2D1::RectF(cx0 - pillHalfShort, my - pillHalfLong, cx0 + pillHalfShort, my + pillHalfLong),
				D2D1::RectF(cx1 - pillHalfShort, my - pillHalfLong, cx1 + pillHalfShort, my + pillHalfLong)
			};
			for (const auto& er : edgeRects) {
				const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(er, pillHalfShort, pillHalfShort);
				ctx->FillRoundedRectangle(rr, whiteBrush.get());
				ctx->DrawRoundedRectangle(rr, skyAccentBrush.get(), std::max(1.2f, 1.2f * s));
			}
		}
	} else {
		ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, monW, monH), scrimBrush.get());
	}

	const auto& mainFormat = res.mainFormat;
	const auto& smallFormat = res.smallFormat;
	const auto& iconFormat = res.iconFormat;

	size_t activeMonIdx = hasHighlight ? _FindMonitorForRect(activeScreenRect) : 0;
	if (!hasHighlight) {
		POINT curPt{};
		if (GetCursorPos(&curPt)) {
			for (size_t i = 0; i < _gfx->monitors.size(); ++i) {
				if (PtInRect(&_gfx->monitors[i].rect, curPt)) {
					activeMonIdx = i;
					break;
				}
			}
		}
	}

	// 2. Top-center fixed hint pill (never jumps around with selection; stays quiet & readable)
	D2D1_RECT_F hintPillRect{};
	if (monIdx == activeMonIdx && !topHintText.empty() && smallFormat) {
		const float padX = 12.0f * s;
		const float pillH = 28.0f * s;
		const wchar_t warnGlyph = topHintIsWarning ? L'\xE7BA' : 0;
		const D2D1_SIZE_F sz = MeasureTextDWrite(dwf, topHintText, smallFormat.get(), monW - 64.0f * s);
		const float iconExtra = warnGlyph ? (18.0f * s) : 0.0f;
		const float pillW = std::min(monW - 24.0f * s, sz.width + iconExtra + padX * 2.0f);
		const float pillLeft = std::floor((monW - pillW) * 0.5f);
		const float pillTop = 14.0f * s;
		hintPillRect = D2D1::RectF(pillLeft, pillTop, pillLeft + pillW, pillTop + pillH);

		DrawSoftShadow(ctx, res.shadowBrushes, hintPillRect, 6.0f * s, s);
		const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(hintPillRect, 6.0f * s, 6.0f * s);
		ctx->FillRoundedRectangle(rr, panelBgBrush.get());
		ctx->DrawRoundedRectangle(rr, topHintIsWarning ? warnBrush.get() : borderBrush.get(), 1.0f);

		DrawIconAndLabelCenteredDWrite(
			ctx, dwf, warnGlyph, iconFormat.get(), topHintText, smallFormat.get(),
			hintPillRect, topHintIsWarning ? warnBrush.get() : textSecondaryBrush.get(), 6.0f * s);
	}

	// 3. Compact single-line Info Chip anchored near top-left of selection
	if (monIdx == activeMonIdx && !infoChipText.empty() && mainFormat) {
		const float padX = 10.0f * s;
		const float chipH = 26.0f * s;
		const wchar_t warnGlyph = isWarning ? L'\xE7BA' : 0;
		const D2D1_SIZE_F sz = MeasureTextDWrite(dwf, infoChipText, mainFormat.get(), monW - 48.0f * s);
		const float iconExtra = warnGlyph ? (18.0f * s) : 0.0f;
		const float chipW = std::min(monW - 24.0f * s, sz.width + iconExtra + padX * 2.0f);

		float chipLeft = 16.0f * s;
		float chipTop = 52.0f * s;
		if (hasLocalCutout) {
			const float cx0 = float(inter.left - mon.rect.left);
			const float cy0 = float(inter.top - mon.rect.top);
			chipLeft = std::clamp(cx0, 12.0f * s, std::max(12.0f * s, monW - chipW - 12.0f * s));
			if (cy0 - 8.0f * s - chipH >= 12.0f * s) {
				chipTop = cy0 - 8.0f * s - chipH;
			} else {
				chipTop = std::min(monH - chipH - 12.0f * s, cy0 + 8.0f * s);
			}
			// Avoid colliding with top-center hint pill
			if (hintPillRect.right > hintPillRect.left) {
				const bool horizOverlap = chipLeft < hintPillRect.right + 8.0f * s &&
					chipLeft + chipW > hintPillRect.left - 8.0f * s;
				const bool vertOverlap = chipTop < hintPillRect.bottom + 6.0f * s &&
					chipTop + chipH > hintPillRect.top - 6.0f * s;
				if (horizOverlap && vertOverlap) {
					chipTop = std::min(monH - chipH - 12.0f * s, hintPillRect.bottom + 8.0f * s);
				}
			}
		} else {
			chipLeft = std::floor((monW - chipW) * 0.5f);
			chipTop = (hintPillRect.bottom > 0.0f) ? (hintPillRect.bottom + 8.0f * s) : (52.0f * s);
		}

		const D2D1_RECT_F chipRect = D2D1::RectF(chipLeft, chipTop, chipLeft + chipW, chipTop + chipH);
		DrawSoftShadow(ctx, res.shadowBrushes, chipRect, 6.0f * s, s);
		const D2D1_ROUNDED_RECT chipRR = D2D1::RoundedRect(chipRect, 6.0f * s, 6.0f * s);
		ctx->FillRoundedRectangle(chipRR, panelBgBrush.get());
		ctx->DrawRoundedRectangle(chipRR, isWarning ? warnBrush.get() : borderBrush.get(), 1.0f);

		DrawIconAndLabelCenteredDWrite(
			ctx, dwf, warnGlyph, iconFormat.get(), infoChipText, mainFormat.get(),
			chipRect, isWarning ? warnBrush.get() : textPrimaryBrush.get(), 6.0f * s);
	}

	// 4. Floating Confirmation Toolbar (Magpie OverlayDrawer unified styling)
	if (_state == State::AdjustConfirm && monIdx == _toolbar.monitorIdx && mainFormat && smallFormat) {
		const D2D1_RECT_F barRectD2D = ToD2D(_toolbar.barRect);
		DrawSoftShadow(ctx, res.shadowBrushes, barRectD2D, 6.0f * s, s);
		const D2D1_ROUNDED_RECT barRR = D2D1::RoundedRect(barRectD2D, 6.0f * s, 6.0f * s);
		ctx->FillRoundedRectangle(barRR, panelBgBrush.get());
		ctx->DrawRoundedRectangle(barRR, borderBrush.get(), 1.0f);

		auto drawPrimaryBtn = [&](const RectF& rect, wchar_t icon, const std::wstring& label, bool enabled, ToolbarButton id) {
			const bool hovered = enabled && PtInRectF(rect, hoverX, hoverY);
			const bool pressed = enabled && (_pressedToolbarBtn == id) && hovered;
			ID2D1SolidColorBrush* bg = !enabled ? frameBgBrush.get()
				: (pressed ? primaryActiveBrush.get() : (hovered ? primaryHoverBrush.get() : primaryBlueBrush.get()));
			ID2D1SolidColorBrush* fg = enabled ? whiteBrush.get() : textDisabledBrush.get();
			const D2D1_RECT_F d2d = ToD2D(rect);
			const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(d2d, 4.0f * s, 4.0f * s);
			ctx->FillRoundedRectangle(rr, bg);
			if (!enabled) {
				ctx->DrawRoundedRectangle(rr, borderBrush.get(), 1.0f);
			}
			DrawIconAndLabelCenteredDWrite(ctx, dwf, icon, iconFormat.get(), label, mainFormat.get(), d2d, fg, 5.0f * s);
		};

		auto drawSubtleBtn = [&](const RectF& rect, wchar_t icon, const std::wstring& label, ToolbarButton id, bool dangerClose) {
			const bool hovered = PtInRectF(rect, hoverX, hoverY);
			const bool pressed = (_pressedToolbarBtn == id) && hovered;
			const D2D1_RECT_F d2d = ToD2D(rect);
			const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(d2d, 4.0f * s, 4.0f * s);
			if (pressed) {
				ctx->FillRoundedRectangle(rr, dangerClose ? closeActiveBrush.get() : subtleActiveBrush.get());
			} else if (hovered) {
				ctx->FillRoundedRectangle(rr, dangerClose ? closeHoverBrush.get() : subtleHoverBrush.get());
			}
			ID2D1SolidColorBrush* fg = (hovered && dangerClose) ? whiteBrush.get() : textPrimaryBrush.get();
			DrawIconAndLabelCenteredDWrite(ctx, dwf, icon, iconFormat.get(), label, smallFormat.get(), d2d, fg, 4.0f * s);
		};

		if (_request.mode == RegionPickMode::Scaling) {
			const auto& modes = AppSettings::Get().ScalingModes();
			std::wstring modeLabel = _strings.noEffectGroup;
			if (_selectedScalingModeIdx >= 0 && static_cast<size_t>(_selectedScalingModeIdx) < modes.size()) {
				modeLabel = modes[_selectedScalingModeIdx].name;
			}

			// 4a. Effect Group ComboBox
			{
				const bool enabled = !modes.empty();
				const bool hovered = enabled && PtInRectF(_toolbar.modeDropdownBtn, hoverX, hoverY);
				const bool pressed = enabled && (_pressedToolbarBtn == ToolbarButton::ModeDropdown) && hovered;
				const D2D1_RECT_F d2d = ToD2D(_toolbar.modeDropdownBtn);
				const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(d2d, 4.0f * s, 4.0f * s);
				ID2D1SolidColorBrush* bg = pressed ? frameActiveBrush.get()
					: (hovered || _toolbar.dropdownOpen ? frameHoverBrush.get() : frameBgBrush.get());
				ctx->FillRoundedRectangle(rr, bg);
				ctx->DrawRoundedRectangle(rr, _toolbar.dropdownOpen ? skyAccentBrush.get() : borderBrush.get(), 1.0f);

				const float chevronW = 22.0f * s;
				const D2D1_RECT_F textR = D2D1::RectF(d2d.left + 9.0f * s, d2d.top, d2d.right - chevronW, d2d.bottom);
				DrawTextLeftEllipsisDWrite(ctx, dwf, modeLabel, smallFormat.get(), textR,
					enabled ? textPrimaryBrush.get() : textDisabledBrush.get());
				const D2D1_RECT_F chevR = D2D1::RectF(d2d.right - chevronW, d2d.top, d2d.right - 4.0f * s, d2d.bottom);
				const std::wstring chevGlyph(1, _toolbar.dropdownOpen ? L'\xE70E' : L'\xE70D');
				DrawTextCenteredDWrite(ctx, dwf, chevGlyph, iconFormat.get(), chevR,
					enabled ? textSecondaryBrush.get() : textDisabledBrush.get());
			}

			// Vertical divider 1
			ctx->DrawLine(
				D2D1::Point2F(_toolbar.divider1X, _toolbar.barRect.top + 9.0f * s),
				D2D1::Point2F(_toolbar.divider1X, _toolbar.barRect.bottom - 9.0f * s),
				dividerBrush.get(), 1.0f);

			// 4b. Segmented Fullscreen / Windowed Control (neutral elevated active + #4CC2FF bottom bar)
			{
				const D2D1_ROUNDED_RECT wellRR = D2D1::RoundedRect(ToD2D(_toolbar.modeWellRect), 5.0f * s, 5.0f * s);
				ctx->FillRoundedRectangle(wellRR, wellBgBrush.get());
				ctx->DrawRoundedRectangle(wellRR, borderBrush.get(), 1.0f);

				auto drawSeg = [&](const RectF& rect, wchar_t icon, const std::wstring& label, bool selected, bool enabled, ToolbarButton id) {
					const bool hovered = enabled && PtInRectF(rect, hoverX, hoverY);
					const bool pressed = enabled && (_pressedToolbarBtn == id) && hovered;
					const D2D1_RECT_F d2d = ToD2D(rect);
					const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(d2d, 4.0f * s, 4.0f * s);
					if (selected && enabled) {
						ctx->FillRoundedRectangle(rr, segActiveBrush.get());
						ctx->DrawRoundedRectangle(rr, borderBrush.get(), 1.0f);
						// Crisp #4CC2FF bottom indicator pill
						const float indW = std::max(14.0f * s, (d2d.right - d2d.left) * 0.42f);
						const float indX0 = (d2d.left + d2d.right - indW) * 0.5f;
						const float indH = 2.0f * s;
						ctx->FillRoundedRectangle(
							D2D1::RoundedRect(D2D1::RectF(indX0, d2d.bottom - indH - 1.0f * s, indX0 + indW, d2d.bottom - 1.0f * s), indH * 0.5f, indH * 0.5f),
							skyAccentBrush.get());
					} else if (pressed) {
						ctx->FillRoundedRectangle(rr, subtleActiveBrush.get());
					} else if (hovered) {
						ctx->FillRoundedRectangle(rr, subtleHoverBrush.get());
					}
					ID2D1SolidColorBrush* fg = !enabled ? textDisabledBrush.get()
						: (selected || hovered ? textPrimaryBrush.get() : textSecondaryBrush.get());
					DrawIconAndLabelCenteredDWrite(ctx, dwf, icon, iconFormat.get(), label,
						selected ? mainFormat.get() : smallFormat.get(), d2d, fg, 4.0f * s);
				};

				drawSeg(_toolbar.fullscreenBtn, L'\xE740', _strings.btnFullscreen, !_selectedWindowed,
					_confirmPreview.canUseFullscreen, ToolbarButton::Fullscreen);
				drawSeg(_toolbar.windowedBtn, L'\xE737', _strings.btnWindowed, _selectedWindowed,
					_confirmPreview.canUseWindowed, ToolbarButton::Windowed);
			}

			// Vertical divider 2
			ctx->DrawLine(
				D2D1::Point2F(_toolbar.divider2X, _toolbar.barRect.top + 9.0f * s),
				D2D1::Point2F(_toolbar.divider2X, _toolbar.barRect.bottom - 9.0f * s),
				dividerBrush.get(), 1.0f);

			// 4c. Action Buttons
			drawPrimaryBtn(_toolbar.confirmBtn, L'\xE768', _strings.btnStart, _confirmPreview.valid, ToolbarButton::Confirm);
			drawSubtleBtn(_toolbar.cancelBtn, L'\xE72C', _strings.btnReselect, ToolbarButton::Reselect, false);
			drawSubtleBtn(_toolbar.closeBtn, L'\xE711', L"", ToolbarButton::Close, true);

			// 4d. Scrollable Dropdown Flyout
			if (_toolbar.dropdownOpen) {
				const D2D1_RECT_F dropD2D = ToD2D(_toolbar.dropdownRect);
				DrawSoftShadow(ctx, res.shadowBrushes, dropD2D, 6.0f * s, s);
				const D2D1_ROUNDED_RECT dropRR = D2D1::RoundedRect(dropD2D, 6.0f * s, 6.0f * s);
				ctx->FillRoundedRectangle(dropRR, popupBgBrush.get());
				ctx->DrawRoundedRectangle(dropRR, borderBrush.get(), 1.0f);

				for (size_t i = 0; i < _toolbar.dropdownItemRects.size(); ++i) {
					const int idx = _toolbar.dropdownScrollOffset + static_cast<int>(i);
					if (idx < 0 || static_cast<size_t>(idx) >= modes.size()) continue;
					const RectF& itemRect = _toolbar.dropdownItemRects[i];
					const D2D1_RECT_F itemD2D = ToD2D(itemRect);
					const bool isCurrent = idx == _selectedScalingModeIdx;
					const bool isHovered = PtInRectF(itemRect, hoverX, hoverY);
					if (isCurrent) {
						ctx->FillRoundedRectangle(D2D1::RoundedRect(itemD2D, 4.0f * s, 4.0f * s), dropSelectedBrush.get());
						// WinUI 3 / Magpie left 3px #4CC2FF selection indicator bar
						const float barW = 3.0f * s;
						const float barInset = 6.0f * s;
						ctx->FillRoundedRectangle(
							D2D1::RoundedRect(D2D1::RectF(itemD2D.left + 2.0f * s, itemD2D.top + barInset,
								itemD2D.left + 2.0f * s + barW, itemD2D.bottom - barInset), barW * 0.5f, barW * 0.5f),
							skyAccentBrush.get());
					} else if (isHovered) {
						ctx->FillRoundedRectangle(D2D1::RoundedRect(itemD2D, 4.0f * s, 4.0f * s), dropHoverBrush.get());
					}

					const D2D1_RECT_F labelR = D2D1::RectF(itemD2D.left + 12.0f * s, itemD2D.top, itemD2D.right - 8.0f * s, itemD2D.bottom);
					DrawTextLeftEllipsisDWrite(ctx, dwf, modes[idx].name,
						isCurrent ? mainFormat.get() : smallFormat.get(), labelR, textPrimaryBrush.get());
				}

				// Slim scrollbar thumb when scrollable
				const int totalItems = static_cast<int>(modes.size());
				const int visibleCount = static_cast<int>(_toolbar.dropdownItemRects.size());
				if (totalItems > visibleCount && visibleCount > 0) {
					const float trackTop = dropD2D.top + 6.0f * s;
					const float trackBottom = dropD2D.bottom - 6.0f * s;
					const float trackH = std::max(10.0f, trackBottom - trackTop);
					const float thumbH = std::max(18.0f * s, trackH * (float(visibleCount) / float(totalItems)));
					const int maxScroll = std::max(1, totalItems - visibleCount);
					const float frac = float(_toolbar.dropdownScrollOffset) / float(maxScroll);
					const float thumbTop = trackTop + (trackH - thumbH) * frac;
					const float thumbW = 3.0f * s;
					const float thumbRight = dropD2D.right - 4.0f * s;
					ctx->FillRoundedRectangle(
						D2D1::RoundedRect(D2D1::RectF(thumbRight - thumbW, thumbTop, thumbRight, thumbTop + thumbH),
							thumbW * 0.5f, thumbW * 0.5f),
						scrollThumbBrush.get());
				}
			}
		} else {
			Cropping crop{};
			const bool cropValid = _ComputeCurrentCropping(crop);
			drawPrimaryBtn(_toolbar.confirmBtn, L'\xE73E', _strings.btnApplyCrop, cropValid, ToolbarButton::Confirm);
			drawSubtleBtn(_toolbar.cancelBtn, L'\xE72C', _strings.btnReselect, ToolbarButton::Reselect, false);
			drawSubtleBtn(_toolbar.closeBtn, L'\xE711', L"", ToolbarButton::Close, true);
		}
	}

	(void)ctx->EndDraw();
	ctx->SetTarget(nullptr);
	const HRESULT presentHr = mon.swapChain->Present(0, 0);
	if (SUCCEEDED(presentHr)) {
		mon.latencyTokenAcquired = false;
		mon.dirty = false;
		mon.renderedOnce = true;
		const bool drewNonScrim = hasLocalCutout ||
			(monIdx == activeMonIdx && (!topHintText.empty() || !infoChipText.empty())) ||
			(_state == State::AdjustConfirm && monIdx == _toolbar.monitorIdx);
		mon.renderedEmptyScrimOnly = !drewNonScrim;
		return true;
	}
	if (presentHr == DXGI_ERROR_WAS_STILL_DRAWING) {
		mon.dirty = true;
	} else {
		mon.dirty = false;
	}
	return false;
}

LRESULT CALLBACK RegionPickerOverlay::_OverlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
	RegionPickerOverlay* self = nullptr;
	if (msg == WM_NCCREATE) {
		const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
		self = static_cast<RegionPickerOverlay*>(cs->lpCreateParams);
		SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
	} else {
		self = reinterpret_cast<RegionPickerOverlay*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
	}
	if (self) {
		return self->_HandleMessage(hWnd, msg, wParam, lParam);
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

LRESULT RegionPickerOverlay::_HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
	switch (msg) {
	case WM_NCHITTEST:
		return (_state == State::AdjustConfirm) ? HTCLIENT : HTTRANSPARENT;
	case WM_MOUSEACTIVATE:
		return (_state == State::AdjustConfirm) ? MA_ACTIVATE : MA_NOACTIVATE;
	case WM_DISPLAYCHANGE:
	case WM_DPICHANGED:
		Cancel();
		return 0;
	case WM_TIMER:
		if (wParam == RENDER_TIMER_ID) {
			_OnRenderTimer();
			return 0;
		}
		break;
	case WM_APP_UIA_RESULT:
		_OnUiaResult(static_cast<uint64_t>(lParam));
		return 0;
	case WM_APP_LL_MOUSEMOVE:
		_FlushPendingLowLevelMouseMove();
		return 0;
	case WM_APP_LL_LBUTTONDOWN:
		_FlushPendingLowLevelMouseMove();
		_OnHoverLButtonDown({ static_cast<LONG>(wParam), static_cast<LONG>(lParam) });
		return 0;
	case WM_APP_LL_LBUTTONUP:
		_FlushPendingLowLevelMouseMove();
		_OnHoverLButtonUp({ static_cast<LONG>(wParam), static_cast<LONG>(lParam) });
		return 0;
	case WM_APP_LL_RBUTTONUP:
		if (_state == State::DragSelecting) {
			_lButtonDownInHover = false;
			_state = State::HoverDetect;
			_RequestRenderAll(true);
		} else {
			Cancel();
		}
		return 0;
	case WM_APP_LL_MOUSEWHEEL:
		_OnHoverWheelOrTab(static_cast<int>(static_cast<intptr_t>(wParam)) > 0 ? 1 : -1);
		return 0;
	case WM_APP_LL_KEYDOWN:
	{
		const UINT vk = static_cast<UINT>(wParam);
		if (vk == VK_ESCAPE) {
			if (_state == State::DragSelecting) {
				_lButtonDownInHover = false;
				_state = State::HoverDetect;
				_RequestRenderAll(true);
			} else {
				Cancel();
			}
		} else if (vk == VK_TAB) {
			const bool shift = lParam != 0;
			_OnHoverWheelOrTab(shift ? -1 : 1);
		}
		return 0;
	}
	case WM_SETCURSOR:
	{
		if (_state != State::AdjustConfirm || LOWORD(lParam) != HTCLIENT || !_gfx) {
			break;
		}
		POINT screenPt{};
		GetCursorPos(&screenPt);
		const size_t monIdx = _FindMonitorForHwnd(hWnd);
		if (monIdx < _gfx->monitors.size()) {
			const float lx = float(screenPt.x - _gfx->monitors[monIdx].rect.left);
			const float ly = float(screenPt.y - _gfx->monitors[monIdx].rect.top);
			if (monIdx == _toolbar.monitorIdx &&
				(PtInRectF(_toolbar.barRect, lx, ly) ||
				 (_toolbar.dropdownOpen && PtInRectF(_toolbar.dropdownRect, lx, ly)))) {
				SetCursor(LoadCursorW(nullptr, IDC_HAND));
				return TRUE;
			}
		}
		const DragHandle h = _activeDragHandle != DragHandle::None ? _activeDragHandle : _HitTestHandle(screenPt);
		LPCWSTR cursorId = IDC_ARROW;
		switch (h) {
		case DragHandle::Left:
		case DragHandle::Right: cursorId = IDC_SIZEWE; break;
		case DragHandle::Top:
		case DragHandle::Bottom: cursorId = IDC_SIZENS; break;
		case DragHandle::TopLeft:
		case DragHandle::BottomRight: cursorId = IDC_SIZENWSE; break;
		case DragHandle::TopRight:
		case DragHandle::BottomLeft: cursorId = IDC_SIZENESW; break;
		case DragHandle::Move: cursorId = IDC_SIZEALL; break;
		default: break;
		}
		SetCursor(LoadCursorW(nullptr, cursorId));
		return TRUE;
	}
	case WM_LBUTTONDOWN:
	{
		if (_state != State::AdjustConfirm || !_gfx) return 0;
		const size_t monIdx = _FindMonitorForHwnd(hWnd);
		if (monIdx >= _gfx->monitors.size()) return 0;
		const POINT localPt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		const float lx = float(localPt.x);
		const float ly = float(localPt.y);

		// Close open dropdown if user clicks outside both the dropdown and the ComboBox button.
		if (_toolbar.dropdownOpen) {
			const bool inDrop = (monIdx == _toolbar.monitorIdx) && PtInRectF(_toolbar.dropdownRect, lx, ly);
			const bool inCombo = (monIdx == _toolbar.monitorIdx) && PtInRectF(_toolbar.modeDropdownBtn, lx, ly);
			if (!inDrop && !inCombo) {
				_toolbar.dropdownOpen = false;
				_UpdateToolbarLayout();
				_RequestRenderAll(true);
				if (monIdx != _toolbar.monitorIdx || !PtInRectF(_toolbar.barRect, lx, ly)) {
					return 0;
				}
			}
		}

		int dropIdx = -1;
		const ToolbarButton tb = _HitTestToolbar(monIdx, lx, ly, &dropIdx);
		if (tb != ToolbarButton::None) {
			_pressedToolbarBtn = tb;
			_pressedDropdownIdx = dropIdx;
			_captureHwnd = hWnd;
			SetCapture(hWnd);
			_RequestRenderMonitor(monIdx, true);
			return 0;
		}
		if (monIdx == _toolbar.monitorIdx &&
			(PtInRectF(_toolbar.barRect, lx, ly) ||
			 (_toolbar.dropdownOpen && PtInRectF(_toolbar.dropdownRect, lx, ly)))) {
			return 0;
		}

		const POINT screenPt{
			localPt.x + _gfx->monitors[monIdx].rect.left,
			localPt.y + _gfx->monitors[monIdx].rect.top
		};
		const DragHandle handle = _HitTestHandle(screenPt);
		if (handle != DragHandle::None) {
			_activeDragHandle = handle;
			_adjustDragStartPt = screenPt;
			_adjustDragStartRect = _lockedRect;
			_captureHwnd = hWnd;
			SetCapture(hWnd);
		}
		return 0;
	}
	case WM_MOUSEMOVE:
	{
		if (_state != State::AdjustConfirm || !_gfx) return 0;
		const size_t monIdx = _FindMonitorForHwnd(hWnd);
		if (monIdx >= _gfx->monitors.size()) return 0;
		const float lx = float(GET_X_LPARAM(lParam));
		const float ly = float(GET_Y_LPARAM(lParam));
		const POINT screenPt{
			GET_X_LPARAM(lParam) + _gfx->monitors[monIdx].rect.left,
			GET_Y_LPARAM(lParam) + _gfx->monitors[monIdx].rect.top
		};
		_confirmHoverScreenPt = screenPt;
		_hasConfirmHoverPt = true;
		if (_activeDragHandle != DragHandle::None) {
			_ApplyHandleDrag(screenPt);
		} else {
			int dropIdx = -1;
			const ToolbarButton hoveredBtn = (monIdx == _toolbar.monitorIdx)
				? _HitTestToolbar(monIdx, lx, ly, &dropIdx)
				: ToolbarButton::None;
			const bool hoveringDisabledWindowed = (monIdx == _toolbar.monitorIdx) &&
				(_request.mode == RegionPickMode::Scaling) &&
				!_confirmPreview.canUseWindowed &&
				PtInRectF(_toolbar.windowedBtn, lx, ly);
			if (hoveredBtn != _lastHoveredToolbarBtn ||
				dropIdx != _lastHoveredDropdownIdx ||
				hoveringDisabledWindowed != _lastHoveringDisabledWindowed) {
				_lastHoveredToolbarBtn = hoveredBtn;
				_lastHoveredDropdownIdx = dropIdx;
				_lastHoveringDisabledWindowed = hoveringDisabledWindowed;
				_RequestRenderMonitor(_toolbar.monitorIdx, false);
			}
		}
		return 0;
	}
	case WM_LBUTTONUP:
	{
		if (_state != State::AdjustConfirm || !_gfx) return 0;
		if (_pressedToolbarBtn != ToolbarButton::None) {
			const ToolbarButton pressedBtn = _pressedToolbarBtn;
			const int pressedIdx = _pressedDropdownIdx;
			_pressedToolbarBtn = ToolbarButton::None;
			_pressedDropdownIdx = -1;
			if (_captureHwnd && GetCapture() == _captureHwnd) {
				ReleaseCapture();
			}
			_captureHwnd = nullptr;

			const size_t monIdx = _FindMonitorForHwnd(hWnd);
			const POINT localPt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
			int upIdx = -1;
			const ToolbarButton releasedBtn = _HitTestToolbar(monIdx, float(localPt.x), float(localPt.y), &upIdx);
			if (releasedBtn == pressedBtn &&
				(pressedBtn != ToolbarButton::DropdownItem || upIdx == pressedIdx)) {
				_ExecuteToolbarAction(pressedBtn, pressedIdx);
			} else if (monIdx < _gfx->monitors.size()) {
				_RequestRenderMonitor(monIdx, true);
			}
			return 0;
		}
		if (_activeDragHandle != DragHandle::None) {
			_activeDragHandle = DragHandle::None;
			if (_captureHwnd && GetCapture() == _captureHwnd) {
				ReleaseCapture();
			}
			_captureHwnd = nullptr;
			_RefreshConfirmPreview();
			_UpdateToolbarLayout();
			_RequestRenderAll(true);
		}
		return 0;
	}
	case WM_LBUTTONDBLCLK:
	{
		if (_state != State::AdjustConfirm || !_gfx) return 0;
		const size_t monIdx = _FindMonitorForHwnd(hWnd);
		if (monIdx >= _gfx->monitors.size()) return 0;
		const POINT localPt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		if (monIdx == _toolbar.monitorIdx &&
			(PtInRectF(_toolbar.barRect, float(localPt.x), float(localPt.y)) ||
			 (_toolbar.dropdownOpen && PtInRectF(_toolbar.dropdownRect, float(localPt.x), float(localPt.y))))) {
			return 0;
		}
		const POINT screenPt{
			localPt.x + _gfx->monitors[monIdx].rect.left,
			localPt.y + _gfx->monitors[monIdx].rect.top
		};
		if (PtInRect(&_lockedRect, screenPt)) {
			_TryConfirm();
		}
		return 0;
	}
	case WM_RBUTTONUP:
	{
		if (_state != State::AdjustConfirm) return 0;
		if (_toolbar.dropdownOpen) {
			_toolbar.dropdownOpen = false;
			_UpdateToolbarLayout();
			_RequestRenderAll(true);
		} else {
			_EnterHoverDetect();
		}
		return 0;
	}
	case WM_MOUSEWHEEL:
	{
		if (_state != State::AdjustConfirm || !_toolbar.dropdownOpen) return 0;
		const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
		const auto& modes = AppSettings::Get().ScalingModes();
		const int maxScroll = std::max(0, static_cast<int>(modes.size()) - _toolbar.dropdownMaxVisible);
		_toolbar.dropdownScrollOffset = std::clamp(
			_toolbar.dropdownScrollOffset + (delta > 0 ? -1 : 1), 0, maxScroll);
		_UpdateToolbarLayout();
		_RequestRenderMonitor(_toolbar.monitorIdx, true);
		return 0;
	}
	case WM_KEYDOWN:
	{
		if (_state != State::AdjustConfirm) return 0;
		const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
		switch (wParam) {
		case VK_ESCAPE:
			if (_toolbar.dropdownOpen) {
				_toolbar.dropdownOpen = false;
				_UpdateToolbarLayout();
				_RequestRenderAll(true);
			} else {
				_EnterHoverDetect();
			}
			return 0;
		case VK_RETURN:
			_TryConfirm();
			return 0;
		case VK_LEFT:
			_ApplyNudge(-1, 0, shift);
			return 0;
		case VK_RIGHT:
			_ApplyNudge(1, 0, shift);
			return 0;
		case VK_UP:
			_ApplyNudge(0, -1, shift);
			return 0;
		case VK_DOWN:
			_ApplyNudge(0, 1, shift);
			return 0;
		default:
			break;
		}
		return 0;
	}
	case WM_CAPTURECHANGED:
		_activeDragHandle = DragHandle::None;
		_pressedToolbarBtn = ToolbarButton::None;
		_pressedDropdownIdx = -1;
		_captureHwnd = nullptr;
		if (_state == State::AdjustConfirm) {
			_RefreshConfirmPreview();
			_UpdateToolbarLayout();
			_RequestRenderAll(true);
		}
		return 0;
	default:
		break;
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

LRESULT CALLBACK RegionPickerOverlay::_LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept {
	RegionPickerOverlay* self = s_activeInstance;
	if (nCode < 0 || !self || !self->_active || !self->_gfx || self->_gfx->monitors.empty()) {
		return CallNextHookEx(nullptr, nCode, wParam, lParam);
	}

	const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);

	const HWND targetHwnd = self->_gfx->monitors[0].hwnd.get();
	const LPARAM packedPt = MAKELPARAM(ms->pt.x, ms->pt.y);

	switch (wParam) {
	case WM_MOUSEMOVE:
	{
		const uint64_t packed =
			(static_cast<uint64_t>(static_cast<uint32_t>(ms->pt.y)) << 32) |
			static_cast<uint32_t>(ms->pt.x);
		self->_llMouseMovePackedPt.store(packed, std::memory_order_release);
		if (!self->_llMouseMovePending.exchange(true, std::memory_order_acq_rel)) {
			PostMessageW(targetHwnd, WM_APP_LL_MOUSEMOVE, 0, 0);
		}
		return CallNextHookEx(nullptr, nCode, wParam, lParam);
	}
	case WM_LBUTTONDOWN:
		PostMessageW(targetHwnd, WM_APP_LL_LBUTTONDOWN, static_cast<WPARAM>(ms->pt.x), static_cast<LPARAM>(ms->pt.y));
		return 1;
	case WM_LBUTTONUP:
		PostMessageW(targetHwnd, WM_APP_LL_LBUTTONUP, static_cast<WPARAM>(ms->pt.x), static_cast<LPARAM>(ms->pt.y));
		return 1;
	case WM_RBUTTONDOWN:
		return 1;
	case WM_RBUTTONUP:
		PostMessageW(targetHwnd, WM_APP_LL_RBUTTONUP, static_cast<WPARAM>(ms->pt.x), static_cast<LPARAM>(ms->pt.y));
		return 1;
	case WM_MOUSEWHEEL:
	{
		const short wheelDelta = static_cast<short>(HIWORD(ms->mouseData));
		PostMessageW(targetHwnd, WM_APP_LL_MOUSEWHEEL, static_cast<WPARAM>(wheelDelta), packedPt);
		return 1;
	}
	default:
		return CallNextHookEx(nullptr, nCode, wParam, lParam);
	}
}

LRESULT CALLBACK RegionPickerOverlay::_LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept {
	RegionPickerOverlay* self = s_activeInstance;
	if (nCode < 0 || !self || !self->_active || !self->_gfx || self->_gfx->monitors.empty()) {
		return CallNextHookEx(nullptr, nCode, wParam, lParam);
	}

	const auto* ks = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);

	if (ks->vkCode == VK_ESCAPE || ks->vkCode == VK_TAB) {
		if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
			const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
			PostMessageW(self->_gfx->monitors[0].hwnd.get(), WM_APP_LL_KEYDOWN,
				static_cast<WPARAM>(ks->vkCode), shift ? 1 : 0);
		}
		return 1;
	}

	return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

} // namespace Magpie
