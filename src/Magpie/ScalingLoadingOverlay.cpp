#include "pch.h"
#include "ScalingLoadingOverlay.h"
#include "App.h"
#include "CommonSharedConstants.h"
#include "LocalizationService.h"
#include "Logger.h"
#include "resource.h"
#include <ShellScalingApi.h>
#include <fmt/xchar.h>
#include <random>
#include <winrt/Windows.ApplicationModel.Resources.h>

using namespace winrt::Windows::ApplicationModel::Resources;

namespace Magpie {

static constexpr const wchar_t* LOADING_OVERLAY_WINDOW_CLASS = L"Magpie_LoadingOverlay";
static constexpr float CARD_MAX_WIDTH_DIP = 468.0f;
static constexpr float CARD_MIN_WIDTH_DIP = 260.0f;
static constexpr float CARD_HEIGHT_DIP = 62.0f;
static constexpr float SHADOW_MARGIN_DIP = 16.0f;
static constexpr float CARD_RADIUS_DIP = 10.0f;
static constexpr float CARD_PAD_X_DIP = 16.0f;
static constexpr float ICON_SIZE_DIP = 22.0f;
static constexpr float ICON_TEXT_GAP_DIP = 10.0f;
static constexpr float BAR_HEIGHT_DIP = 4.0f;
static constexpr float BAR_BOTTOM_MARGIN_DIP = 11.0f;

ScalingLoadingOverlay::~ScalingLoadingOverlay() noexcept {
	Uninitialize();
}

void ScalingLoadingOverlay::Initialize() noexcept {
	_EnsureWindow();
}

void ScalingLoadingOverlay::Uninitialize() noexcept {
	_HideAndStopTimer();
	_iconBitmap = nullptr;
	_textFormat = nullptr;
	_renderTarget = nullptr;
	_dwriteFactory = nullptr;
	_d2dFactory = nullptr;
	_wicFactory = nullptr;
	_ReleaseSurface();

	if (_hwnd) {
		DestroyWindow(_hwnd);
		_hwnd = nullptr;
	}
}

void ScalingLoadingOverlay::Begin(uint64_t sessionId, const RECT& monitorRect, StartupProgressPlan plan,
	std::wstring targetLabel) noexcept {
	if (!_EnsureWindow() || !_EnsureFactories()) {
		return;
	}

	_targetLabel = std::move(targetLabel);
	_monitorRect = monitorRect;
	if (_monitorRect.right <= _monitorRect.left || _monitorRect.bottom <= _monitorRect.top) {
		_monitorRect = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
	}

	UINT dpi = USER_DEFAULT_SCREEN_DPI;
	if (HMONITOR hMon = MonitorFromRect(&_monitorRect, MONITOR_DEFAULTTONEAREST)) {
		UINT monDpiX = dpi, monDpiY = dpi;
		if (SUCCEEDED(GetDpiForMonitor(hMon, MDT_EFFECTIVE_DPI, &monDpiX, &monDpiY)) && monDpiX > 0) {
			dpi = monDpiX;
		}
	}
	_dpi = dpi;

	const float scale = float(_dpi) / float(USER_DEFAULT_SCREEN_DPI);
	const float monWidthDip = float(_monitorRect.right - _monitorRect.left) / scale;
	_cardWidthDip = std::clamp(monWidthDip - 48.0f, CARD_MIN_WIDTH_DIP, CARD_MAX_WIDTH_DIP);
	_cardHeightDip = CARD_HEIGHT_DIP;

	const int pixelW = std::max(1, (int)std::lround((_cardWidthDip + SHADOW_MARGIN_DIP * 2.0f) * scale));
	const int pixelH = std::max(1, (int)std::lround((_cardHeightDip + SHADOW_MARGIN_DIP * 2.0f) * scale));
	if (!_EnsureSurface(pixelW, pixelH, _dpi)) {
		return;
	}

	_EnsureTextFormat();
	_EnsureIconBitmap(_dpi);

	const auto now = std::chrono::steady_clock::now();
	uint64_t seed = static_cast<uint64_t>(now.time_since_epoch().count()) ^
		(sessionId * 0x9E3779B97F4A7C15ULL);
	try {
		std::random_device rd;
		seed ^= (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
	} catch (...) {
	}
	if (seed == 0) {
		seed = 1;
	}
	_controller.Begin(sessionId, std::move(plan), seed);
	_lastTick = now;
	// Advance one tiny tick so the first painted frame already has crisp non-zero alpha.
	_controller.Tick(0.016f);

	if (!_timerActive) {
		_timerActive = SetTimer(_hwnd, ANIMATION_TIMER_ID, ANIMATION_INTERVAL_MS, nullptr) != 0;
	}

	_Render();
}

void ScalingLoadingOverlay::ReportProgress(const StartupProgressEvent& ev) noexcept {
	if (!_controller.IsActive()) {
		return;
	}
	if (!_controller.OnEvent(ev)) {
		return;
	}
	if (_controller.IsFinished()) {
		_HideAndStopTimer();
		return;
	}
	_Render();
}

void ScalingLoadingOverlay::End(uint64_t sessionId, bool completed) noexcept {
	ReportProgress(StartupProgressEvent{
		sessionId,
		completed ? StartupStage::Completed : StartupStage::Cancelled,
		0,
		0,
		false
	});
}

LRESULT CALLBACK ScalingLoadingOverlay::_WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
	if (msg == WM_NCCREATE) {
		const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
		SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
		return TRUE;
	}
	auto* self = reinterpret_cast<ScalingLoadingOverlay*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
	if (self && msg == WM_TIMER && wParam == ANIMATION_TIMER_ID) {
		self->_OnTimer();
		return 0;
	}
	if (msg == WM_MOUSEACTIVATE) {
		return MA_NOACTIVATE;
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

bool ScalingLoadingOverlay::_EnsureWindow() noexcept {
	if (_hwnd) {
		return true;
	}

	static const bool registered = []() noexcept {
		WNDCLASSEXW wcex{
			.cbSize = sizeof(wcex),
			.lpfnWndProc = _WndProc,
			.hInstance = wil::GetModuleInstanceHandle(),
			.lpszClassName = LOADING_OVERLAY_WINDOW_CLASS
		};
		return RegisterClassExW(&wcex) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
	}();
	if (!registered) {
		return false;
	}

	_hwnd = CreateWindowExW(
		WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
		LOADING_OVERLAY_WINDOW_CLASS,
		nullptr,
		WS_POPUP,
		0, 0, 1, 1,
		nullptr,
		nullptr,
		wil::GetModuleInstanceHandle(),
		this
	);
	if (!_hwnd) {
		Logger::Get().Win32Error("CreateWindowExW for ScalingLoadingOverlay failed");
		return false;
	}
	return true;
}

bool ScalingLoadingOverlay::_EnsureFactories() noexcept {
	if (!_d2dFactory) {
		HRESULT hr = D2D1CreateFactory(
			D2D1_FACTORY_TYPE_SINGLE_THREADED,
			__uuidof(ID2D1Factory),
			nullptr,
			_d2dFactory.put_void());
		if (FAILED(hr)) {
			Logger::Get().ComError("D2D1CreateFactory failed", hr);
			return false;
		}
	}
	if (!_renderTarget) {
		const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
			D2D1_RENDER_TARGET_TYPE_SOFTWARE,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
			float(USER_DEFAULT_SCREEN_DPI),
			float(USER_DEFAULT_SCREEN_DPI),
			D2D1_RENDER_TARGET_USAGE_NONE,
			D2D1_FEATURE_LEVEL_DEFAULT);
		HRESULT hr = _d2dFactory->CreateDCRenderTarget(&props, _renderTarget.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("CreateDCRenderTarget failed", hr);
			return false;
		}
		_renderTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
	}
	if (!_dwriteFactory) {
		HRESULT hr = DWriteCreateFactory(
			DWRITE_FACTORY_TYPE_SHARED,
			__uuidof(IDWriteFactory),
			reinterpret_cast<IUnknown**>(_dwriteFactory.put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("DWriteCreateFactory failed", hr);
			return false;
		}
	}
	if (!_wicFactory) {
		HRESULT hr = CoCreateInstance(
			CLSID_WICImagingFactory,
			nullptr,
			CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(_wicFactory.put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("CoCreateInstance(CLSID_WICImagingFactory) failed", hr);
			// Non-fatal: card can still render without icon if WIC is unavailable.
		}
	}
	return true;
}

bool ScalingLoadingOverlay::_EnsureSurface(int pixelW, int pixelH, UINT dpi) noexcept {
	if (_memDC && _dibBitmap && _pixelW == pixelW && _pixelH == pixelH) {
		if (_renderTarget) {
			_renderTarget->SetDpi(float(dpi), float(dpi));
		}
		return true;
	}

	_ReleaseSurface();

	_memDC = CreateCompatibleDC(nullptr);
	if (!_memDC) {
		return false;
	}

	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = pixelW;
	bmi.bmiHeader.biHeight = -pixelH; // top-down
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	void* bits = nullptr;
	_dibBitmap = CreateDIBSection(_memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (!_dibBitmap) {
		_ReleaseSurface();
		return false;
	}
	_oldBitmap = SelectObject(_memDC, _dibBitmap);
	_pixelW = pixelW;
	_pixelH = pixelH;

	if (_renderTarget) {
		_renderTarget->SetDpi(float(dpi), float(dpi));
	}
	return true;
}

void ScalingLoadingOverlay::_ReleaseSurface() noexcept {
	if (_memDC) {
		if (_oldBitmap) {
			SelectObject(_memDC, _oldBitmap);
			_oldBitmap = nullptr;
		}
		DeleteDC(_memDC);
		_memDC = nullptr;
	}
	if (_dibBitmap) {
		DeleteObject(_dibBitmap);
		_dibBitmap = nullptr;
	}
	_pixelW = 0;
	_pixelH = 0;
}

void ScalingLoadingOverlay::_EnsureTextFormat() noexcept {
	if (!_dwriteFactory) {
		return;
	}
	const std::wstring locale(LocalizationService::Get().Language());
	if (_textFormat && _textFormatLocale == locale) {
		return;
	}
	_textFormat = nullptr;
	_textFormatLocale = locale;

	const wchar_t* fontName = locale.starts_with(L"zh") ? L"Microsoft YaHei UI" : L"Segoe UI";
	HRESULT hr = _dwriteFactory->CreateTextFormat(
		fontName,
		nullptr,
		DWRITE_FONT_WEIGHT_NORMAL,
		DWRITE_FONT_STYLE_NORMAL,
		DWRITE_FONT_STRETCH_NORMAL,
		13.5f,
		locale.empty() ? L"" : locale.c_str(),
		_textFormat.put());
	if (FAILED(hr)) {
		return;
	}
	_textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
	_textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	_textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

	winrt::com_ptr<IDWriteInlineObject> ellipsis;
	if (SUCCEEDED(_dwriteFactory->CreateEllipsisTrimmingSign(_textFormat.get(), ellipsis.put()))) {
		DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
		_textFormat->SetTrimming(&trimming, ellipsis.get());
	}
}

void ScalingLoadingOverlay::_EnsureIconBitmap(UINT dpi) noexcept {
	if (!_renderTarget || !_wicFactory) {
		return;
	}
	if (_iconBitmap && _iconBitmapDpi == dpi) {
		return;
	}
	_iconBitmap = nullptr;
	_iconBitmapDpi = dpi;

	const int iconPx = std::max(16, (int)std::lround(ICON_SIZE_DIP * float(dpi) / float(USER_DEFAULT_SCREEN_DPI)));
	HICON hIcon = static_cast<HICON>(LoadImageW(
		wil::GetModuleInstanceHandle(),
		MAKEINTRESOURCEW(IDI_APP),
		IMAGE_ICON,
		iconPx,
		iconPx,
		LR_DEFAULTCOLOR));
	if (!hIcon) {
		return;
	}
	auto destroyIcon = wil::scope_exit([hIcon] { DestroyIcon(hIcon); });

	winrt::com_ptr<IWICBitmap> wicBitmap;
	if (FAILED(_wicFactory->CreateBitmapFromHICON(hIcon, wicBitmap.put()))) {
		return;
	}
	winrt::com_ptr<IWICFormatConverter> converter;
	if (FAILED(_wicFactory->CreateFormatConverter(converter.put()))) {
		return;
	}
	if (FAILED(converter->Initialize(
		wicBitmap.get(),
		GUID_WICPixelFormat32bppPBGRA,
		WICBitmapDitherTypeNone,
		nullptr,
		0.0,
		WICBitmapPaletteTypeMedianCut))) {
		return;
	}
	_renderTarget->CreateBitmapFromWicBitmap(converter.get(), nullptr, _iconBitmap.put());
}

std::wstring ScalingLoadingOverlay::_ResolveMessage(
	StartupStage stage,
	uint32_t msgIndex,
	uint32_t step,
	uint32_t total
) noexcept {
	try {
		const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
		std::wstring key = StartupStageResourceKey(stage, msgIndex);
		if ((stage == StartupStage::SwitchEffectGroup || stage == StartupStage::SwitchRollback) &&
			_targetLabel.empty()) {
			key = StartupFallbackResourceKey(stage, msgIndex);
		}
		std::wstring text(loader.GetString(key));
		if (text.empty()) {
			text = std::wstring(loader.GetString(L"Loading_GraphicsInit_0"));
		}
		if (stage == StartupStage::ShaderCompile) {
			const uint32_t safeTotal = std::max(1u, total);
			const uint32_t safeStep = std::min(step, safeTotal);
			try {
				text = fmt::format(fmt::runtime(text), safeStep, safeTotal);
			} catch (...) {
			}
		} else if ((stage == StartupStage::SwitchEffectGroup || stage == StartupStage::SwitchRollback) &&
			!_targetLabel.empty()) {
			try {
				text = fmt::format(fmt::runtime(text), _targetLabel);
			} catch (...) {
			}
		}
		return text;
	} catch (...) {
		return L"Loading effects...";
	}
}

void ScalingLoadingOverlay::_OnTimer() noexcept {
	if (!_controller.IsActive()) {
		_HideAndStopTimer();
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	const float dtSec = std::chrono::duration<float>(now - _lastTick).count();
	_lastTick = now;

	_controller.Tick(dtSec);
	if (_controller.IsFinished()) {
		_HideAndStopTimer();
		return;
	}

	_Render();
}

void ScalingLoadingOverlay::_Render() noexcept {
	if (!_hwnd || !_memDC || !_renderTarget) {
		return;
	}

	const float masterAlpha = std::clamp(_controller.CardOpacity(), 0.0f, 1.0f);
	if (masterAlpha <= 0.001f) {
		return;
	}

	const RECT bindRect{ 0, 0, _pixelW, _pixelH };
	if (FAILED(_renderTarget->BindDC(_memDC, &bindRect))) {
		return;
	}

	const bool isLight = winrt::Magpie::implementation::App::Get().IsLightTheme();
	const float cardLeft = SHADOW_MARGIN_DIP;
	const float cardTop = SHADOW_MARGIN_DIP + _controller.CardOffsetYDip();
	const float cardRight = cardLeft + _cardWidthDip;
	const float cardBottom = cardTop + _cardHeightDip;

	_renderTarget->BeginDraw();
	_renderTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

	// 1. Soft multi-layer Fluent drop shadow
	for (int s = 4; s >= 1; --s) {
		const float spread = float(s) * 2.2f;
		const float yShift = float(s) * 1.1f;
		const float shadowAlpha = (isLight ? 0.055f : 0.11f) * (1.0f - float(s - 1) * 0.21f) * masterAlpha;
		winrt::com_ptr<ID2D1SolidColorBrush> shadowBrush;
		if (SUCCEEDED(_renderTarget->CreateSolidColorBrush(
			D2D1::ColorF(0.0f, 0.0f, 0.0f, shadowAlpha), shadowBrush.put()))) {
			const D2D1_ROUNDED_RECT shadowRect = D2D1::RoundedRect(
				D2D1::RectF(cardLeft - spread, cardTop - spread * 0.5f + yShift,
					cardRight + spread, cardBottom + spread * 0.85f + yShift),
				CARD_RADIUS_DIP + spread * 0.6f,
				CARD_RADIUS_DIP + spread * 0.6f);
			_renderTarget->FillRoundedRectangle(shadowRect, shadowBrush.get());
		}
	}

	// 2. Card surface & hairline border
	const D2D1_ROUNDED_RECT cardRect = D2D1::RoundedRect(
		D2D1::RectF(cardLeft, cardTop, cardRight, cardBottom),
		CARD_RADIUS_DIP,
		CARD_RADIUS_DIP);
	{
		winrt::com_ptr<ID2D1SolidColorBrush> bgBrush;
		const D2D1_COLOR_F bgCol = isLight
			? D2D1::ColorF(0.985f, 0.985f, 0.992f, 0.95f * masterAlpha)
			: D2D1::ColorF(0.118f, 0.129f, 0.157f, 0.93f * masterAlpha);
		if (SUCCEEDED(_renderTarget->CreateSolidColorBrush(bgCol, bgBrush.put()))) {
			_renderTarget->FillRoundedRectangle(cardRect, bgBrush.get());
		}

		winrt::com_ptr<ID2D1SolidColorBrush> borderBrush;
		const D2D1_COLOR_F borderCol = isLight
			? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.12f * masterAlpha)
			: D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f * masterAlpha);
		if (SUCCEEDED(_renderTarget->CreateSolidColorBrush(borderCol, borderBrush.put()))) {
			_renderTarget->DrawRoundedRectangle(cardRect, borderBrush.get(), 1.0f);
		}
	}

	// 3. Top row: Left Magpie icon + centered rotating status message
	const float topRowTop = cardTop + 11.0f;
	const float topRowBottom = cardBottom - BAR_BOTTOM_MARGIN_DIP - BAR_HEIGHT_DIP - 8.0f;
	const float topRowCenterY = (topRowTop + topRowBottom) * 0.5f;

	if (_iconBitmap) {
		const float iconLeft = cardLeft + CARD_PAD_X_DIP;
		const float iconTop = topRowCenterY - ICON_SIZE_DIP * 0.5f;
		const D2D1_RECT_F iconRect = D2D1::RectF(
			iconLeft, iconTop, iconLeft + ICON_SIZE_DIP, iconTop + ICON_SIZE_DIP);
		_renderTarget->DrawBitmap(
			_iconBitmap.get(),
			iconRect,
			masterAlpha,
			D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
	}

	if (_textFormat) {
		const float symmetricPad = CARD_PAD_X_DIP + ICON_SIZE_DIP + ICON_TEXT_GAP_DIP;
		const float textLeft = cardLeft + symmetricPad;
		const float textRight = std::max(textLeft + 40.0f, cardRight - symmetricPad);

		const float fadeT = _controller.MessageFadeProgress();
		const float easeIn = 1.0f - (1.0f - fadeT) * (1.0f - fadeT) * (1.0f - fadeT);

		auto drawLabel = [&](const std::wstring& str, float opacity, float yOffsetDip) {
			if (str.empty() || opacity <= 0.005f) return;
			winrt::com_ptr<ID2D1SolidColorBrush> textBrush;
			const D2D1_COLOR_F textCol = isLight
				? D2D1::ColorF(0.10f, 0.11f, 0.14f, opacity * masterAlpha)
				: D2D1::ColorF(0.95f, 0.96f, 0.98f, opacity * masterAlpha);
			if (SUCCEEDED(_renderTarget->CreateSolidColorBrush(textCol, textBrush.put()))) {
				const D2D1_RECT_F textRect = D2D1::RectF(
					textLeft, topRowTop + yOffsetDip, textRight, topRowBottom + yOffsetDip);
#pragma push_macro("DrawText")
#undef DrawText
				_renderTarget->DrawText(
					str.c_str(),
					static_cast<UINT32>(str.size()),
					_textFormat.get(),
					textRect,
					textBrush.get(),
					D2D1_DRAW_TEXT_OPTIONS_CLIP);
#pragma pop_macro("DrawText")
			}
		};

		if (_controller.HasPreviousMessage() && fadeT < 1.0f) {
			const std::wstring prevMsg = _ResolveMessage(
				_controller.PreviousStage(),
				_controller.PreviousMessageIndex(),
				_controller.PreviousStep(),
				_controller.PreviousTotal());
			drawLabel(prevMsg, 1.0f - easeIn, -3.0f * easeIn);
		}
		const std::wstring curMsg = _ResolveMessage(
			_controller.CurrentStage(),
			_controller.MessageIndex(),
			_controller.Step(),
			_controller.Total());
		drawLabel(curMsg, _controller.HasPreviousMessage() ? easeIn : 1.0f,
			_controller.HasPreviousMessage() ? 3.0f * (1.0f - easeIn) : 0.0f);
	}

	// 4. Bottom row: Full-width horizontal progress bar (independent of left icon)
	const float barLeft = cardLeft + CARD_PAD_X_DIP;
	const float barRight = cardRight - CARD_PAD_X_DIP;
	const float barWidth = std::max(10.0f, barRight - barLeft);
	const float barBottom = cardBottom - BAR_BOTTOM_MARGIN_DIP;
	const float barTop = barBottom - BAR_HEIGHT_DIP;
	const float barRadius = BAR_HEIGHT_DIP * 0.5f;

	const D2D1_ROUNDED_RECT trackRect = D2D1::RoundedRect(
		D2D1::RectF(barLeft, barTop, barRight, barBottom), barRadius, barRadius);
	{
		winrt::com_ptr<ID2D1SolidColorBrush> trackBrush;
		const D2D1_COLOR_F trackCol = isLight
			? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.09f * masterAlpha)
			: D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f * masterAlpha);
		if (SUCCEEDED(_renderTarget->CreateSolidColorBrush(trackCol, trackBrush.put()))) {
			_renderTarget->FillRoundedRectangle(trackRect, trackBrush.get());
		}
	}

	const float progress = std::clamp(_controller.DisplayedProgress(), 0.0f, 1.0f);
	if (progress > 0.004f) {
		const float fillWidth = std::clamp(barWidth * progress, BAR_HEIGHT_DIP, barWidth);
		const D2D1_ROUNDED_RECT fillRect = D2D1::RoundedRect(
			D2D1::RectF(barLeft, barTop, barLeft + fillWidth, barBottom), barRadius, barRadius);

		const D2D1_GRADIENT_STOP stops[2] = {
			isLight
				? D2D1::GradientStop(0.0f, D2D1::ColorF(0.00f, 0.404f, 0.753f, masterAlpha))
				: D2D1::GradientStop(0.0f, D2D1::ColorF(0.231f, 0.620f, 1.000f, masterAlpha)),
			isLight
				? D2D1::GradientStop(1.0f, D2D1::ColorF(0.063f, 0.518f, 0.910f, masterAlpha))
				: D2D1::GradientStop(1.0f, D2D1::ColorF(0.376f, 0.804f, 1.000f, masterAlpha))
		};
		winrt::com_ptr<ID2D1GradientStopCollection> stopCol;
		winrt::com_ptr<ID2D1LinearGradientBrush> fillBrush;
		if (SUCCEEDED(_renderTarget->CreateGradientStopCollection(stops, 2, stopCol.put())) &&
			SUCCEEDED(_renderTarget->CreateLinearGradientBrush(
				D2D1::LinearGradientBrushProperties(
					D2D1::Point2F(barLeft, barTop), D2D1::Point2F(barRight, barTop)),
				stopCol.get(),
				fillBrush.put()))) {
			_renderTarget->FillRoundedRectangle(fillRect, fillBrush.get());
		}

		// Subtle moving specular shimmer clipped to filled bar while loading
		if (!_controller.IsCompleting() && fillWidth > 18.0f) {
			const float shimmerW = std::min(72.0f, barWidth * 0.25f);
			const float sweepStart = barLeft - shimmerW;
			const float sweepEnd = barLeft + fillWidth + shimmerW;
			const float shimmerCenter = sweepStart + (sweepEnd - sweepStart) * _controller.ShimmerPhase();
			const D2D1_GRADIENT_STOP shimmerStops[3] = {
				D2D1::GradientStop(0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)),
				D2D1::GradientStop(0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f * masterAlpha)),
				D2D1::GradientStop(1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f))
			};
			winrt::com_ptr<ID2D1GradientStopCollection> shimmerCol;
			winrt::com_ptr<ID2D1LinearGradientBrush> shimmerBrush;
			if (SUCCEEDED(_renderTarget->CreateGradientStopCollection(shimmerStops, 3, shimmerCol.put())) &&
				SUCCEEDED(_renderTarget->CreateLinearGradientBrush(
					D2D1::LinearGradientBrushProperties(
						D2D1::Point2F(shimmerCenter - shimmerW * 0.5f, barTop),
						D2D1::Point2F(shimmerCenter + shimmerW * 0.5f, barTop)),
					shimmerCol.get(),
					shimmerBrush.put()))) {
				_renderTarget->FillRoundedRectangle(fillRect, shimmerBrush.get());
			}
		}
	}

	if (FAILED(_renderTarget->EndDraw())) {
		return;
	}

	const float scale = float(_dpi) / float(USER_DEFAULT_SCREEN_DPI);
	const int marginPx = (int)std::lround(16.0f * scale);
	POINT ptDst = ComputeOverlayPlacement(_monitorRect, _pixelW, _pixelH, marginPx);
	POINT ptSrc{ 0, 0 };
	SIZE szWnd{ _pixelW, _pixelH };
	BLENDFUNCTION blend{
		.BlendOp = AC_SRC_OVER,
		.BlendFlags = 0,
		.SourceConstantAlpha = 255,
		.AlphaFormat = AC_SRC_ALPHA
	};
	UpdateLayeredWindow(_hwnd, nullptr, &ptDst, &szWnd, _memDC, &ptSrc, 0, &blend, ULW_ALPHA);
	if (!_visible) {
		SetWindowPos(_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_SHOWWINDOW);
		_visible = true;
	}
}

void ScalingLoadingOverlay::_HideAndStopTimer() noexcept {
	if (_hwnd && _timerActive) {
		KillTimer(_hwnd, ANIMATION_TIMER_ID);
		_timerActive = false;
	}
	if (_hwnd && _visible) {
		ShowWindow(_hwnd, SW_HIDE);
		_visible = false;
	}
}

} // namespace Magpie
