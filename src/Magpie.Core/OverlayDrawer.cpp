#include "pch.h"
#include "HdrParameterPolicy.h"
#include "NvidiaVfxParameterPolicy.h"
#include "OverlayDrawer.h"
#include "CursorManager.h"
#include "DeviceResources.h"
#include "EffectDesc.h"
#include "EffectParameterValue.h"
#include "EffectParameterPopupLayout.h"
#include "EffectParameterRules.h"
#include "DLSSFGParameters.h"
#include "FrayxelFGParameters.h"
#include "EffectParameterLocalization.h"
#include "FrameSourceBase.h"
#include "ImGuiFontsCacheManager.h"
#include "Logger.h"
#include "LocalizedStringCache.h"
#include "OverlayHelper.h"
#include "Renderer.h"
#include "ScalingOptions.h"
#include "ScalingWindow.h"
#include "StrHelper.h"
#include "Win32Helper.h"
#include <ShlObj.h>
#include <imgui_internal.h>

using namespace std::chrono;

namespace Magpie {

static const char* COLOR_INDICATOR = "■";
static const wchar_t COLOR_INDICATOR_W = L'■';

static const float CORNER_ROUNDING = 6;

static const char* TOOLBAR_WINDOW_ID = "toolbar";
static const char* PROFILER_WINDOW_ID = "profiler";
static const char* EFFECT_PARAMETERS_WINDOW_ID = "effectParameters";

static constexpr float EFFECT_PARAMETERS_MIN_WIDTH = 360.0f;
static constexpr float EFFECT_PARAMETERS_MIN_HEIGHT = 400.0f;

static bool IsHeavyAiOrFrameGenEffect(std::string_view name) noexcept {
	return ClassifyFrameGenerationEffect(name) != FrameGenerationEffectKind::None ||
		name == "DLSSNR\\DLSSNR_AI_Filter" ||
		name == NVIDIA_VFX_VSR_ID ||
		name == NVIDIA_VFX_UPSCALE_ID ||
		name == NVIDIA_VFX_TRUE_HDR_ID ||
		name.starts_with("DLSS\\") ||
		name.starts_with("DLSSFG\\") ||
		name.starts_with("DLSSNR\\") ||
		name.starts_with("XeSS\\") ||
		name.starts_with("XeSSFG\\") ||
		name.starts_with("FSR2\\") ||
		name.starts_with("FSR3\\") ||
		name.starts_with("FSR3FG\\") ||
		name.starts_with("FrayxelFG\\") ||
		name.starts_with("FSR4\\") ||
		name.starts_with("NvidiaVFX\\") ||
		name.starts_with("RTXVideo\\");
}

static void SetDefaultWindowOptions(
	phmap::flat_hash_map<std::string, OverlayWindowOption>& windowOptions
) noexcept {
	if (!windowOptions.contains(PROFILER_WINDOW_ID)) {
		// 右侧竖直居中
		windowOptions.emplace(PROFILER_WINDOW_ID, OverlayWindowOption{
			.hArea = 2,
			.vArea = 1,
			.hPos = 60.0f,
			.vPos = 0.5f
		});
	}
	if (!windowOptions.contains(EFFECT_PARAMETERS_WINDOW_ID)) {
		windowOptions.emplace(EFFECT_PARAMETERS_WINDOW_ID, OverlayWindowOption{
			.hArea = 0,
			.vArea = 1,
			.hPos = 60.0f,
			.vPos = 0.5f
		});
	}
}

bool OverlayDrawer::Initialize(DeviceResources& deviceResources, OverlayOptions& overlayOptions) noexcept {
	_overlayOptions = &overlayOptions;
	_parameterPanelOpacity = std::clamp(overlayOptions.parameterPanelOpacity, 0.40f, 1.0f);
	_lastProfilerCompactHud = overlayOptions.profiler.compactHud;
	_lastProfilerClickThrough = overlayOptions.profiler.clickThrough;
	_lastProfilerLockedHeight = -1.0f;
	_activeProfilerRunning = false;
	_ResetGpuHeadroomHintStates();
	_lastGpuToastAlpha = 0.0f;
	_lastSyncedTelemetryNeeded.reset();
	_lastSyncedTelemetryProactiveOnly = false;
	const auto& scalingWindow = ScalingWindow::Get();
	const auto& scalingOptions = scalingWindow.Options();
	_parameterFocusSwitchingEnabled = scalingOptions.isParameterFocusSwitchingEnabled &&
		!scalingOptions.Is3DGameMode() &&
		!scalingOptions.IsSimulateExclusiveFullscreen() &&
		!scalingWindow.IsMonitorCapture();
	_toolbarPlacement.state.docks = scalingOptions.toolbarDocks;
	_imguiImpl.ParameterFocusSwitchingEnabled(_parameterFocusSwitchingEnabled);
	SetDefaultWindowOptions(overlayOptions.windows);

	if (!_imguiImpl.Initialize(deviceResources)) {
		Logger::Get().Error("初始化 ImGuiImpl 失败");
		return false;
	}
	if (!_sharedGpuTelemetry) {
		_gpuTelemetry.Initialize(deviceResources.GetGraphicsAdapter());
	}

	_dpiScale = GetDpiForWindow(ScalingWindow::Get().Handle()) / float(USER_DEFAULT_SCREEN_DPI);

	ImGui::StyleColorsDark();
	ImGuiStyle& style = ImGui::GetStyle();
	style.PopupRounding = style.WindowRounding = CORNER_ROUNDING;
	style.ChildRounding = 6.0f;
	style.FrameRounding = 4.0f;
	style.GrabRounding = 4.0f;
	style.TabRounding = 4.0f;
	style.WindowBorderSize = 1.0f;
	style.FrameBorderSize = 1.0f;
	style.PopupBorderSize = 1.0f;
	style.WindowPadding = ImVec2(12.0f, 10.0f);
	style.FramePadding = ImVec2(8.0f, 5.0f);
	style.ItemSpacing = ImVec2(8.0f, 6.0f);
	style.HoverFlagsForTooltipMouse = ImGuiHoveredFlags_DelayNone;
	style.WindowMinSize = ImVec2(10, 10);

	// Unified Windows 11 Fluent Dark surface palette
	ImVec4* colors = style.Colors;
	colors[ImGuiCol_WindowBg] = ImVec4(0.110f, 0.114f, 0.125f, 0.94f);
	colors[ImGuiCol_ChildBg] = ImVec4(0.137f, 0.141f, 0.157f, 0.72f);
	colors[ImGuiCol_PopupBg] = ImVec4(0.133f, 0.137f, 0.153f, 0.97f);
	colors[ImGuiCol_Border] = ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
	colors[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
	colors[ImGuiCol_FrameBg] = ImVec4(0.180f, 0.188f, 0.212f, 0.90f);
	colors[ImGuiCol_FrameBgHovered] = ImVec4(0.220f, 0.231f, 0.263f, 0.95f);
	colors[ImGuiCol_FrameBgActive] = ImVec4(0.255f, 0.271f, 0.306f, 1.00f);
	colors[ImGuiCol_TitleBg] = ImVec4(0.098f, 0.102f, 0.114f, 0.98f);
	colors[ImGuiCol_TitleBgActive] = ImVec4(0.118f, 0.122f, 0.137f, 0.99f);
	colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.098f, 0.102f, 0.114f, 0.85f);
	colors[ImGuiCol_CheckMark] = ImVec4(0.298f, 0.761f, 1.000f, 1.00f);
	colors[ImGuiCol_SliderGrab] = ImVec4(0.298f, 0.761f, 1.000f, 0.90f);
	colors[ImGuiCol_SliderGrabActive] = ImVec4(0.450f, 0.830f, 1.000f, 1.00f);
	colors[ImGuiCol_Button] = ImVec4(0.196f, 0.204f, 0.227f, 0.92f);
	colors[ImGuiCol_ButtonHovered] = ImVec4(0.247f, 0.259f, 0.290f, 1.00f);
	colors[ImGuiCol_ButtonActive] = ImVec4(0.149f, 0.157f, 0.176f, 1.00f);
	colors[ImGuiCol_Header] = ImVec4(0.000f, 0.471f, 0.831f, 0.45f);
	colors[ImGuiCol_HeaderHovered] = ImVec4(0.000f, 0.471f, 0.831f, 0.68f);
	colors[ImGuiCol_HeaderActive] = ImVec4(0.000f, 0.471f, 0.831f, 0.88f);
	colors[ImGuiCol_Tab] = ImVec4(0.153f, 0.161f, 0.180f, 0.90f);
	colors[ImGuiCol_TabHovered] = ImVec4(0.000f, 0.471f, 0.831f, 0.70f);
	colors[ImGuiCol_TabSelected] = ImVec4(0.000f, 0.471f, 0.831f, 0.92f);
	colors[ImGuiCol_PlotLines] = ImVec4(0.298f, 0.761f, 1.000f, 1.00f);
	colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.450f, 0.840f, 1.000f, 1.00f);
	colors[ImGuiCol_PlotHistogram] = ImVec4(0.960f, 0.700f, 0.220f, 1.00f);
	colors[ImGuiCol_PlotHistogramHovered] = ImVec4(1.000f, 0.800f, 0.360f, 1.00f);
	colors[ImGuiCol_Separator] = ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
	colors[ImGuiCol_TextDisabled] = ImVec4(0.65f, 0.67f, 0.71f, 1.00f);

	_baseStyle = style;
	style.ScaleAllSizes(_dpiScale);

	if (!_BuildFonts()) {
		Logger::Get().Error("_BuildFonts 失败");
		return false;
	}

	// 将 _fontUI 设为默认字体
	ImGui::GetIO().FontDefault = _fontUI;

	// 获取硬件信息
	DXGI_ADAPTER_DESC desc{};
	HRESULT hr = deviceResources.GetGraphicsAdapter()->GetDesc(&desc);
	_hardwareInfo.gpuName = SUCCEEDED(hr) ? StrHelper::UTF16ToUTF8(desc.Description) : "UNAVAILABLE";

	UpdateAfterActiveEffectsChanged();
	return true;
}

bool OverlayDrawer::BuildFrame(
	uint32_t fps,
	const EffectsProfilerSnapshot& profile,
	float hdrWhiteScale
) noexcept {
	_hasPreparedFrame = false;
	_overlayDirty = false;
	const float dpiScale = GetDpiForWindow(ScalingWindow::Get().Handle()) / float(USER_DEFAULT_SCREEN_DPI);
	if (dpiScale > 0 && dpiScale != _dpiScale) {
		ClearStates();
		const float oldDpiScale = _dpiScale;
		_dpiScale = dpiScale;
		ImGui::GetStyle() = _baseStyle;
		ImGui::GetStyle().ScaleAllSizes(_dpiScale);
		ImGui::GetIO().Fonts->Clear();
		if (_BuildFonts()) {
			ImGui::GetIO().FontDefault = _fontUI;
			ImGui::GetIO().FontGlobalScale = 1.0f;
		} else {
			_dpiScale = oldDpiScale;
			ImGui::GetIO().Fonts->Clear();
			if (_BuildFonts()) {
				ImGui::GetIO().FontDefault = _fontUI;
				ImGui::GetIO().FontGlobalScale = dpiScale / oldDpiScale;
			}
		}
		_effectParametersWindowLayoutInitialized = false;
		_profilerWindowLayoutInitialized = false;
	}
	if (!AnyVisibleWindow()) {
		_lastComparisonStatusAlpha = 0.0f;
		_lastGpuToastAlpha = 0.0f;
		_lastDrawHadGeometry = false;
		_imguiImpl.ClearCachedDrawData();
		_lastPointerOverInteractive = false;
		_lastInteractiveCursorPos = { LONG_MIN, LONG_MIN };
		_FlushDirtyOverlaySettings();
		_SyncGpuTelemetryActive();
		return false;
	}

	_lastDrawTime = steady_clock::now();
	_lastFPS = fps;
	_lastFrameRateText = _FormatFrameRate(fps);
	const bool needsLayoutFollowUp = std::exchange(_isFirstFrame, false);

	// Shift edge input inward for both docks. Free dragging uses the real pointer.
	float fittsLawAdjustment = 0;
	const char* hoveredWindowId = _imguiImpl.GetHoveredWindowId();
	if (!_toolbarPlacement.IsDragging() && hoveredWindowId &&
		hoveredWindowId == std::string_view(TOOLBAR_WINDOW_ID)) {
		const SIZE viewport = Win32Helper::GetSizeOfRect(ScalingWindow::Get().Renderer().DestRect());
		const ToolbarGeometry geometry(float(viewport.cx), float(viewport.cy), _dpiScale);
		fittsLawAdjustment = 4 * geometry.scale *
			(_toolbarPlacement.Dock(ScalingWindow::Get().Options().IsWindowedMode()) == ToolbarDock::Top ? 1 : -1);
	}

	_imguiImpl.NewFrame(_overlayOptions->windows, fittsLawAdjustment, _dpiScale);
	_isHdrOverlay = hdrWhiteScale > 0;
	if (_isHdrOverlay) {
		// Block HDR highlights without changing glyph coverage or fade animation.
		for (ImGuiCol color : { ImGuiCol_WindowBg, ImGuiCol_PopupBg }) {
			ImVec4 background = ImGui::GetStyle().Colors[color];
			background.w = 1;
			ImGui::PushStyleColor(color, background);
		}
	}
	if (!_isEffectParametersVisible || _imguiImpl.FrameInputCanceled()) {
		_parameterResetGesture.Clear();
	}

	bool needRedraw = false;
	// 防止 ID 冲突
	int itemId = 0;

	if (_isHdrOverlay) {
		ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.04f));
		ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(1.0f, 1.0f, 1.0f, 0.04f));
	}
	auto popHdrBorders = wil::scope_exit([this] {
		if (_isHdrOverlay) ImGui::PopStyleColor(2);
	});

	if (_isToolbarVisible && _DrawToolbar(fps, itemId)) {
		needRedraw = true;
	}

	if (_isProfilerVisible && _DrawProfiler(profile, fps, itemId)) {
		needRedraw = true;
	}

	const bool wasEffectParametersVisible = _isEffectParametersVisible;
	if (_isEffectParametersVisible && _DrawEffectParameters(itemId)) {
		needRedraw = true;
	}
	if (wasEffectParametersVisible && !_isEffectParametersVisible &&
		ScalingWindow::Get().Options().Is3DGameMode()) {
		ScalingWindow::Get().Renderer().On3DParameterPanelClosed();
	}
	if (!_isEffectParametersVisible && _parameterPanelState != ParameterPanelState::Closed) {
		_SetParameterPanelState(ParameterPanelState::Closed);
		_isEffectParametersVisible = _parameterPanelState != ParameterPanelState::Closed;
	}
	if (_DrawGpuHeadroomToast()) {
		needRedraw = true;
	}
	_FlushDirtyOverlaySettings();
	_isEffectParameterInputActive = _isEffectParametersVisible && ImGui::IsAnyItemActive();
	const float comparisonAlpha = _CalcComparisonStatusAlpha();
	_lastComparisonStatusAlpha = comparisonAlpha;
	if (comparisonAlpha > 0.0f) {
		const bool originalActive = ScalingWindow::Get().Renderer().IsPassThroughActive();
		const std::string& statusText = _GetResourceString(originalActive ?
			L"Overlay_Comparison_Original" : L"Overlay_Comparison_Processed");
		const ImVec2 textSize = ImGui::CalcTextSize(statusText.c_str());
		const ImVec2 padding = ImGui::GetStyle().WindowPadding;
		const float margin = 12.0f * _dpiScale;
		// Size from this label now, avoiding an invisible auto-fit frame or
		// clipping when switching between labels on a static source.
		ImGui::SetNextWindowSize({ textSize.x + padding.x * 2, textSize.y + padding.y * 2 });
		ImGui::SetNextWindowPos({ ImGui::GetIO().DisplaySize.x - margin,
			ImGui::GetIO().DisplaySize.y - margin }, ImGuiCond_Always, { 1.0f, 1.0f });
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, comparisonAlpha);
		if (originalActive) {
			ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.149f, 0.157f, 0.173f, _isHdrOverlay ? 1.0f : 0.90f));
			ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.561f, 0.588f, 0.635f, 0.90f));
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.898f, 0.914f, 0.941f, 1.00f));
		} else {
			ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.024f, 0.416f, 0.741f, _isHdrOverlay ? 1.0f : 0.94f));
			ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.298f, 0.761f, 1.000f, 0.92f));
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.000f, 1.000f, 1.000f, 1.00f));
		}
		if (ImGui::Begin("##passThroughStatus", nullptr,
			ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove)) {
			ImGui::TextUnformatted(statusText.c_str());
		}
		ImGui::End();
		ImGui::PopStyleColor(3);
		ImGui::PopStyleVar();
	}

#ifdef _DEBUG
	if (_isDemoWindowVisible) {
		ImGui::ShowDemoWindow(&_isDemoWindowVisible);
	}
#endif

	// ImGui validates the style stack at EndFrame (inside BuildFrame/Render).
	popHdrBorders.reset();
	if (_isHdrOverlay) ImGui::PopStyleColor(2);
	_imguiImpl.AllowFocusFreeTextInput(_isEffectParametersVisible && !IsEditingParameters());
	_imguiImpl.SetOKLabPicking(IsOKLabColorPicking());
	_imguiImpl.BuildFrame();
	_lastDrawHadGeometry = _imguiImpl.HasRenderedGeometry();
	_preparedNeedRedraw = needRedraw;
	_preparedNeedsLayoutFollowUp = needsLayoutFollowUp;
	_hasPreparedFrame = true;
	return _lastDrawHadGeometry;
}

void OverlayDrawer::RenderPrepared(
	POINT drawOffset,
	float hdrWhiteScale
) noexcept {
	if (!_hasPreparedFrame) {
		return;
	}
	_hasPreparedFrame = false;

	_imguiImpl.RenderPrepared(drawOffset, hdrWhiteScale);
	_lastDrawHadGeometry = _imguiImpl.HasRenderedGeometry();
	_wantNumericKeyInput.store(
		_isEffectParametersVisible && !IsEditingParameters() && ImGui::GetIO().WantTextInput,
		std::memory_order_release);
	_overlayDirty = _preparedNeedRedraw || _preparedNeedsLayoutFollowUp ||
		ImGui::IsAnyMouseDown() || ImGui::IsAnyItemActive();

	if (_isProfilerVisible != _activeProfilerRunning) {
		_activeProfilerRunning = _isProfilerVisible;
		Renderer& renderer = ScalingWindow::Get().Renderer();
		if (_isProfilerVisible) {
			renderer.StartProfile();
		} else {
			renderer.StopProfile();
		}
	}
	if (_pendingPassThroughToggle) {
		const bool target = *_pendingPassThroughToggle;
		_pendingPassThroughToggle.reset();
		_ApplyPassThroughToggle(target);
	}
	_SyncGpuTelemetryActive();

	{
		const POINT curPos = _CurrentCursorPos();
		_lastPointerOverInteractive = _IsPointerOverInteractive(curPos);
		_lastInteractiveCursorPos = curPos;
	}

	_ClearStatesIfNoVisibleWindow();
}

void OverlayDrawer::Draw(
	uint32_t fps,
	const EffectsProfilerSnapshot& profile,
	POINT drawOffset,
	float hdrWhiteScale
) noexcept {
	// This method is called only after Presenter::BeginFrame has provided a valid
	// back buffer. Build and draw one complete ImGui frame in the same frontend
	// render that will present it.
	BuildFrame(fps, profile, hdrWhiteScale);
	RenderPrepared(drawOffset, hdrWhiteScale);
}

void OverlayDrawer::ClearStates() noexcept {
	_toolbarPlacement.Cancel();
	_isToolbarDragHovered = false;
	_stagedToolbarRect.reset();
	_stagedToolbarButtons.clear();
	_presentedToolbarRect.reset();
	_presentedToolbarButtons.clear();
	_pendingPassThroughToggle.reset();
	_isEffectParameterInputActive = false;
	_parameterResetGesture.Clear();
	_imguiImpl.ClearStates();
	_isCursorOnCaptionArea = false;
	_isToolbarItemActive = false;
	_lastPointerOverInteractive = false;
	_lastInteractiveCursorPos = { LONG_MIN, LONG_MIN };
	_lastGpuToastAlpha = 0.0f;
	_overlayDirty = true;
	_lastDrawHadGeometry = false;
	_hasPreparedFrame = false;
}

bool OverlayDrawer::CanBackoffPoll() const noexcept {
	const auto now = steady_clock::now();
	_PollGpuHeadroomToast(now);
	if (_isProfilerVisible || _isEffectParametersVisible ||
		_parameterPanelState != ParameterPanelState::Closed ||
		_is3DInteractiveOverlay || _overlayDirty ||
		_imguiImpl.HasPendingInput() || _imguiImpl.HasOwnedMouseButtons() ||
		_imguiImpl.HasOpenPopup() || _pendingPassThroughToggle ||
		_effectParametersWindowLayoutDirty || _profilerWindowLayoutDirty || _profilerSettingsDirty ||
		_lastComparisonStatusAlpha > 0.0f || _CalcComparisonStatusAlpha() > 0.0f ||
		_lastGpuToastAlpha > 0.0f || _CalcGpuToastAlpha(now) > 0.0f) {
		return false;
	}
#ifdef _DEBUG
	if (_isDemoWindowVisible) return false;
#endif
	if (!_isToolbarVisible) return true;
	if (_isToolbarPinned || _toolbarPlacement.IsDragging() ||
		_isToolbarItemActive || _isToolbarDragHovered ||
		_lastToolbarAlpha != 0.0f) {
		return false;
	}
	if (_CalcToolbarAlpha() > 0.0f) return false;
	POINT cursorPos{};
	if (const CursorManager* cm = ScalingWindow::Get().TryGetCursorManager()) {
		cursorPos = cm->CursorPos();
		if (cm->IsCursorOnOverlay() || cm->IsCursorCapturedOnOverlay()) return false;
	} else {
		GetCursorPos(&cursorPos);
	}
	if (IsInToolbarRevealZone(cursorPos)) return false;
	return true;
}

bool OverlayDrawer::CanBypassDraw() const noexcept {
	if (_isFirstFrame) return false;
	if (!CanBackoffPoll()) return false;
	const auto& window = ScalingWindow::Get();
	const float dpiScale = GetDpiForWindow(window.Handle()) / float(USER_DEFAULT_SCREEN_DPI);
	if (dpiScale > 0 && dpiScale != _dpiScale) return false;
	const SIZE destSize = Win32Helper::GetSizeOfRect(window.Renderer().DestRect());
	if (!ImGui::GetCurrentContext()) return false;
	const ImVec2 displaySize = ImGui::GetIO().DisplaySize;
	if (displaySize.x != float(destSize.cx) || displaySize.y != float(destSize.cy)) return false;
	if (ImGui::IsAnyMouseDown() || ImGui::IsAnyItemActive()) return false;
	if (_isToolbarVisible) {
		if (!_imguiImpl.GetWindowRect(TOOLBAR_WINDOW_ID).has_value()) return false;
	}
	return true;
}

POINT OverlayDrawer::_CurrentCursorPos() const noexcept {
	if (const auto virtualPos = ScalingWindow::Get().Renderer().VirtualCursorPos()) {
		return *virtualPos;
	}
	POINT cursorPos{};
	if (const CursorManager* cm = ScalingWindow::Get().TryGetCursorManager()) {
		cursorPos = cm->CursorPos();
	} else {
		GetCursorPos(&cursorPos);
	}
	return cursorPos;
}

bool OverlayDrawer::_IsPointerOverInteractive(POINT cursorPos) const noexcept {
	return _imguiImpl.HasOwnedMouseButtons() ||
		IsPointerOverOverlay(cursorPos) || IsToolbarAt(cursorPos) ||
		IsParameterPreviewAt(cursorPos) || IsOKLabColorPicking() ||
		(_isToolbarVisible && !_isToolbarPinned && IsInToolbarRevealZone(cursorPos));
}

bool OverlayDrawer::CanUseCachedDraw() const noexcept {
	if (_isFirstFrame || _overlayDirty || _imguiImpl.HasPendingInput()) {
		return false;
	}
#ifdef _DEBUG
	if (_isDemoWindowVisible) {
		return false;
	}
#endif
	const auto& window = ScalingWindow::Get();
	const float dpiScale = GetDpiForWindow(window.Handle()) / float(USER_DEFAULT_SCREEN_DPI);
	if (dpiScale > 0 && dpiScale != _dpiScale) {
		return false;
	}
	return _imguiImpl.CanDrawCached(Win32Helper::GetSizeOfRect(window.Renderer().DestRect()));
}

bool OverlayDrawer::DrawCached(POINT drawOffset, float hdrWhiteScale) noexcept {
	return _imguiImpl.DrawCached(drawOffset, hdrWhiteScale);
}

void OverlayDrawer::OnPresentSucceeded() noexcept {
	_imguiImpl.OnPresentSucceeded();
	_presentedToolbarRect = _stagedToolbarRect;
	_presentedToolbarButtons = _stagedToolbarButtons;
	_UpdateParameterPreviewHost();
}

void OverlayDrawer::OnPresentFailed() noexcept {
	if (_hasPreparedFrame && _preparedNeedsLayoutFollowUp) {
		_isFirstFrame = true;
	}
	_overlayDirty = true;
	_hasPreparedFrame = false;
}

ToolbarState OverlayDrawer::ToolbarState() const noexcept {
	if (!_isToolbarVisible) {
		return ToolbarState::Off;
	} else {
		return _isToolbarPinned ? ToolbarState::AlwaysShow : ToolbarState::AutoHide;
	}
}

void OverlayDrawer::ToolbarState(Magpie::ToolbarState value) noexcept {
	if (ToolbarState() == value) {
		return;
	}

	if (value == ToolbarState::Off) {
		_toolbarPlacement.Cancel();
		_isToolbarDragHovered = false;
		_stagedToolbarRect.reset();
	_stagedToolbarButtons.clear();
		_presentedToolbarRect.reset();
	_presentedToolbarButtons.clear();
		_isToolbarVisible = false;
		_isToolbarPinned = false;
		_ClearStatesIfNoVisibleWindow();
	} else if (value == ToolbarState::AlwaysShow) {
		_isToolbarVisible = true;
		_isToolbarPinned = true;
	} else {
		_isToolbarVisible = true;
		_isToolbarPinned = false;
	}

	_SyncGpuTelemetryActive();
	_overlayDirty = true;
}

OverlaySessionState OverlayDrawer::CaptureSessionState() const noexcept {
	OverlaySessionState result{ _isToolbarVisible, _isToolbarPinned, _isProfilerVisible, _isEffectParametersVisible };
	if (_parameterFocusSwitchingEnabled) {
		result.parameterPanelState = _parameterEditPending ? ParameterPanelState::Edit :
			IsEditingParameters() ? _pendingParameterPanelState : _parameterPanelState;
		result.effectParametersVisible = result.parameterPanelState != ParameterPanelState::Closed;
	}
	result.toolbarPosition = _toolbarPlacement.state;
	result.activeParameterTab = _activeParameterTabId;
	if (!_oklabEditors.empty()) {
		const auto& ok = _oklabEditors.begin()->second;
		result.oklabSection = ok.section;
		result.oklabColor = ok.color;
		result.oklabSlot = ok.slot;
		result.oklabCurve = ok.curve;
		result.oklabWheel = ok.wheel;
		result.hasOklabState = true;
	}
	if (!_dlssnrTabs.empty()) {
		const auto& [tab, pass] = _dlssnrTabs.begin()->second;
		result.dlssnrTab = tab;
		result.dlssnrPass = pass;
		result.hasDlssnrState = true;
	}
	return result;
}

void OverlayDrawer::RestoreSessionState(const OverlaySessionState& state) noexcept {
	_pendingRestoredSession = state;
	_toolbarPlacement.Cancel();
	_toolbarPlacement.state = state.toolbarPosition;
	_activeParameterTabId = state.activeParameterTab;
	_restoreParameterTab = !state.activeParameterTab.empty();
	for (auto& [idx, ok] : _oklabEditors) {
		ok.section = state.oklabSection;
		ok.color = state.oklabColor;
		ok.slot = state.oklabSlot;
		ok.curve = state.oklabCurve;
		ok.wheel = state.oklabWheel;
		ok.picking = false;
		ok.pickArmed = false;
		ok.drag = -1;
		ok.resetAllConfirmPending = false;
	}
	if (state.hasDlssnrState) {
		for (auto& [idx, dlss] : _dlssnrTabs) {
			dlss.first = state.dlssnrTab;
			dlss.second = state.dlssnrPass;
		}
	}
	_isToolbarVisible = state.toolbarVisible;
	_isToolbarPinned = state.toolbarPinned;
	const auto parameterState = state.parameterPanelState == ParameterPanelState::Closed && state.effectParametersVisible
		? ParameterPanelState::Preview : state.parameterPanelState;
	// A restart can restore intent before the first valid frame admits/shows
	// the output. Input ownership is always acquired anew after that boundary.
	const bool waitForOutput = _parameterFocusSwitchingEnabled && parameterState == ParameterPanelState::Edit &&
		!IsWindowVisible(ScalingWindow::Get().Handle()) && _HasParameterForeground();
	_SetParameterPanelState(waitForOutput ? ParameterPanelState::Preview : parameterState, false, "session restore");
	_parameterEditPending = waitForOutput;
	_parameterEditRunId = waitForOutput ? ScalingWindow::RunId() : 0;
	if (_isProfilerVisible != state.profilerVisible) InvokeAction(OverlayAction::Profiler);
	_SyncGpuTelemetryActive();
	_overlayDirty = true;
	_ClearStatesIfNoVisibleWindow();
}

void OverlayDrawer::InvokeAction(OverlayAction action) noexcept {
    switch (action) {
    case OverlayAction::Profiler:
        if (_isProfilerVisible && _overlayOptions && _overlayOptions->profiler.clickThrough) {
            _overlayOptions->profiler.clickThrough = false;
            _profilerSettingsDirty = true;
            break;
        }
        _isProfilerVisible = !_isProfilerVisible;
        if (!_isProfilerVisible && _overlayOptions) _overlayOptions->profiler.clickThrough = false;
        _activeProfilerRunning = _isProfilerVisible;
        if (_isProfilerVisible) ScalingWindow::Get().Renderer().StartProfile();
        else ScalingWindow::Get().Renderer().StopProfile();
        break;
    case OverlayAction::EffectParameters:
        _ToggleParameterPanel();
        break;
    case OverlayAction::ToolbarPin:
        _isToolbarPinned = !_isToolbarPinned;
        _isToolbarVisible = true;
        break;
    case OverlayAction::Comparison:
        _ApplyPassThroughToggle(!ScalingWindow::Get().Renderer().IsPassThroughRequested());
        _ClearStatesIfNoVisibleWindow();
        return;
    default:
        return;
    }
    _SyncGpuTelemetryActive();
    _overlayDirty = true;
    _ClearStatesIfNoVisibleWindow();
}

bool OverlayDrawer::AnyVisibleWindow() const noexcept {
	bool result = _isToolbarVisible || _isProfilerVisible ||
		_isEffectParametersVisible || _CalcComparisonStatusAlpha() > 0.0f ||
		_CalcGpuToastAlpha(steady_clock::now()) > 0.0f;
#ifdef _DEBUG
	result = result || _isDemoWindowVisible;
#endif
	return result;
}

bool OverlayDrawer::MessageHandler(UINT msg, WPARAM wParam, LPARAM lParam,
	std::optional<POINT> overridePoint) noexcept {
	if (const auto handled = _HandleParameterInputMessage(ScalingWindow::Get().Handle(), msg, wParam, lParam))
		return *handled == ImGuiInputResult::Urgent;
	if (!AnyVisibleWindow()) {
		return false;
	}

	// The cursor can already be at the end of a drag when its DOWN is dispatched.
	// Keep the queued event's screen position, or the explicit virtual cursor point in 3D mode.
	POINT point{};
	if (overridePoint) {
		point = *overridePoint;
	} else {
		const DWORD position = GetMessagePos();
		point = { GET_X_LPARAM(position), GET_Y_LPARAM(position) };
	}
	const ImGuiInputResult result = _imguiImpl.MessageHandler(msg, wParam, lParam, point);
	if (result != ImGuiInputResult::None) {
		_overlayDirty = true;
	}
	_ClearStatesIfNoVisibleWindow();
	return result == ImGuiInputResult::Urgent;
}

bool OverlayDrawer::HasPendingInput() const noexcept {
	return _imguiImpl.HasPendingInput();
}

bool OverlayDrawer::HasUrgentInput() const noexcept {
	return _imguiImpl.HasUrgentInput();
}

bool OverlayDrawer::NeedRedraw(uint32_t fps) const noexcept {
	const auto now = steady_clock::now();
	_PollGpuHeadroomToast(now);
	const float gpuToastAlpha = _CalcGpuToastAlpha(now);
	if (_overlayDirty || _imguiImpl.HasPendingInput() ||
		_CalcComparisonStatusAlpha() != _lastComparisonStatusAlpha ||
		gpuToastAlpha != _lastGpuToastAlpha) {
		return true;
	}
	if (!AnyVisibleWindow()) {
		return false;
	}
	const POINT cursorPos = _CurrentCursorPos();
	const bool overInteractive = _IsPointerOverInteractive(cursorPos);
	if (overInteractive != _lastPointerOverInteractive ||
		(overInteractive && (cursorPos.x != _lastInteractiveCursorPos.x ||
			cursorPos.y != _lastInteractiveCursorPos.y))) {
		return true;
	}
	const auto& scalingWindow = ScalingWindow::Get();
	const auto& renderer = scalingWindow.Renderer();
	if (_isProfilerVisible) {
		const bool graphsVisible = _overlayOptions &&
			!_overlayOptions->profiler.compactHud &&
			_overlayOptions->profiler.graphsExpanded;
		if (graphsVisible) {
			// Unified across all presenters: OverlayPresentationClock paces expanded
			// graphs at the >= 60 Hz floor on <60 FPS sources and piggybacks on >=60 FPS.
			return true;
		}
		static constexpr auto COMPACT_PROFILER_INTERVAL = std::chrono::milliseconds(250);
		if (_lastDrawTime == steady_clock::time_point{} ||
			now - _lastDrawTime >= COMPACT_PROFILER_INTERVAL) {
			return true;
		}
	}
	if (_isEffectParametersVisible) {
		const auto& opts = scalingWindow.Options();
		if (!_effectParametersInitialized ||
			_lastEffectParametersSaveResult != _effectParametersSaveState->result.load(std::memory_order_acquire) ||
			opts.parameterSession->HasChanges(_parameterSessionSnapshot.revision) ||
			(opts.dlssNrSession && opts.dlssNrSession->Read().revision != _lastDlssNrRevision)) {
			return true;
		}
		for (const auto& [idx, ok] : _oklabEditors) {
			if (ok.pickResult && ok.pickResult->completion.load(std::memory_order_acquire) != 0) {
				return true;
			}
		}
	}
	if (_CalcToolbarAlpha() != _lastToolbarAlpha) {
		return true;
	}
	// On a shared swap chain, every incoming content frame already redraws the
	// overlay. Defer passive telemetry changes (500 ms GPU %, 1 s FPS text) to
	// the next content frame while active (>= 5 FPS) to avoid standalone
	// out-of-band Present() calls that cause periodic frametime dips.
	const bool allowPassiveStandaloneRedraw =
		renderer.HasIndependentOverlay() ||
		scalingWindow.IsResizingOrMoving() ||
		_lastDrawTime == steady_clock::time_point{} ||
		now - _lastDrawTime >= 200ms;
	if (!allowPassiveStandaloneRedraw) {
		return false;
	}
	if (_isToolbarVisible && _lastToolbarAlpha > FLOAT_EPSILON<float>) {
		const GpuTelemetrySnapshot snap = _GpuTelemetry().Snapshot();
		const int curGpu = (snap.valid && snap.usagePercent) ? int(std::lround(*snap.usagePercent)) : -1;
		if (curGpu != _lastToolbarGpuUsage) {
			return true;
		}
	}
	return _lastFrameRateText != _FormatFrameRate(fps) &&
		(_lastToolbarAlpha > FLOAT_EPSILON<float> ||
			_isProfilerVisible || _isEffectParametersVisible);
}

bool OverlayDrawer::IsOKLabColorPicking() const noexcept {
	if (!_isEffectParametersVisible || (_parameterFocusSwitchingEnabled && !IsEditingParameters())) {
		return false;
	}
	for (const auto& [idx, ok] : _oklabEditors) {
		if (ok.picking) return true;
	}
	return false;
}

std::string OverlayDrawer::_FormatFrameRate(uint32_t /*fps*/) const noexcept {
	const auto& renderer = ScalingWindow::Get().Renderer();
	const auto rate = renderer.PresentationRate();
	if (!renderer.HasFrameGeneration()) return fmt::format("{} FPS", rate.real);
	std::string text = rate.totalKnown ? fmt::format("{}/{} FPS", rate.total, rate.real) :
		fmt::format("--/{} FPS", rate.real);
	if (rate.idleSubmissions) text += fmt::format(" +{} R/s", rate.idleSubmissions);
	return text;
}

void OverlayDrawer::OnPassThroughActivated() noexcept {
	_ShowComparisonStatus(true);
	_PollGpuHeadroomToast(steady_clock::now());
	_SyncGpuTelemetryActive();
}

void OverlayDrawer::OnPassThroughCancelled() noexcept {
	_comparisonStatusOriginal = false;
	_comparisonStatusStarted = {};
	if (_isToolbarVisible) {
		_overlayDirty = true;
	}
	_SyncGpuTelemetryActive();
}

void OverlayDrawer::_ApplyPassThroughToggle(bool target) noexcept {
	Renderer& renderer = ScalingWindow::Get().Renderer();
	if (target) {
		if (renderer.SetPassThroughActive(true)) {
			if (renderer.IsPassThroughActive()) {
				OnPassThroughActivated();
			} else if (_isToolbarVisible) {
				_overlayDirty = true;
			}
		}
	} else {
		const bool wasActive = renderer.IsPassThroughActive();
		if (renderer.SetPassThroughActive(false)) {
			if (wasActive) {
				_ShowComparisonStatus(false);
			} else {
				OnPassThroughCancelled();
			}
		}
	}
}

void OverlayDrawer::_ShowComparisonStatus(bool original) noexcept {
	_comparisonStatusOriginal = original;
	_comparisonStatusStarted = steady_clock::now();
	_overlayDirty = true;
}

float OverlayDrawer::_CalcComparisonStatusAlpha() const noexcept {
	if (ScalingWindow::Get().Renderer().IsPassThroughActive()) return 1.0f;
	if (_comparisonStatusOriginal || _comparisonStatusStarted == steady_clock::time_point{}) return 0.0f;
	const auto elapsed = steady_clock::now() - _comparisonStatusStarted;
	if (elapsed <= 2s) return 1.0f;
	if (elapsed >= 2500ms) return 0.0f;
	return 1.0f - duration<float>(elapsed - 2s).count() / 0.5f;
}

void OverlayDrawer::UpdateAfterActiveEffectsChanged() noexcept {
	_parameterResetGesture.Clear();
	const auto& scalingWindow = ScalingWindow::Get();
	const std::vector<const EffectDesc*>& effectDescs =
		scalingWindow.Renderer().ActiveEffectDescs();
	_timelineColors = OverlayHelper::GenerateTimelineColors(effectDescs);

	if (!effectDescs.empty()) {
		_hasHeavyAiOrFgEffect = std::ranges::any_of(effectDescs, [](const EffectDesc* desc) {
			return desc && IsHeavyAiOrFrameGenEffect(desc->name);
		});
	} else {
		_hasHeavyAiOrFgEffect = std::ranges::any_of(scalingWindow.Options().effects, [](const EffectOption& effect) {
			return IsHeavyAiOrFrameGenEffect(effect.name);
		});
	}
	_hasDlssNrAdaptiveEffect = std::ranges::any_of(scalingWindow.Options().effects, [](const EffectOption& effect) {
		if (effect.name != "DLSSNR\\DLSSNR_AI_Filter") return false;
		const auto it = effect.parameters.find("resolutionControl");
		return it == effect.parameters.end() || it->second == 0.0f;
	});

	uint32_t passCount = 0;
	for (const EffectDesc* info : effectDescs) {
		passCount += (uint32_t)info->passes.size();
	}

	// 清空旧时间数据
	_effectTimingsStatistics.clear();
	_effectTimingsStatistics.resize(passCount);
	_lastestAvgEffectTimings.clear();
	_lastestAvgEffectTimings.resize(passCount);
	_lastUpdateTime = {};
	_overlayDirty = true;
	_SyncGpuTelemetryActive();
}

static const std::wstring& GetAppLanguage() noexcept {
	static std::wstring language;
	if (language.empty()) {
		winrt::ResourceContext resourceContext = winrt::ResourceContext::GetForViewIndependentUse();
		language = resourceContext.QualifierValues().Lookup(L"Language");
		StrHelper::ToLowerCase(language);
	}
	return language;
}

static const std::wstring& GetSystemFontsFolder() noexcept {
	static std::wstring result;

	if (result.empty()) {
		wil::unique_cotaskmem_string fontsFolder;
		HRESULT hr = SHGetKnownFolderPath(FOLDERID_Fonts, 0, NULL, fontsFolder.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("SHGetKnownFolderPath 失败", hr);
			return result;
		}

		result = fontsFolder.get();
	}

	return result;
}

bool OverlayDrawer::_BuildFonts() noexcept {
	const std::wstring& language = GetAppLanguage();
	ImFontAtlas& fontAtlas = *ImGui::GetIO().Fonts;

	auto buildFontAtlas = [&]() {
		fontAtlas.Flags |= ImFontAtlasFlags_NoPowerOfTwoHeight | ImFontAtlasFlags_NoMouseCursors;

		std::wstring uiFontPath = GetSystemFontsFolder();
		std::string iconFontPath = StrHelper::UTF16ToUTF8(uiFontPath);
		if (Win32Helper::GetOSVersion().IsWin11()) {
			uiFontPath += L"\\SegUIVar.ttf";
			iconFontPath += "\\SegoeIcons.ttf";
		} else {
			uiFontPath += L"\\segoeui.ttf";
			iconFontPath += "\\segmdl2.ttf";
		}

		std::vector<uint8_t> uiFontData;
		if (!Win32Helper::ReadFile(uiFontPath.c_str(), uiFontData)) {
			Logger::Get().Error("读取字体文件失败");
			return false;
		}

		// 构建 ImFontAtlas 前 ranges 不能析构，因为 ImGui 只保存了指针
		if (const auto& report = ScalingWindow::Get().Options().reportStartupProgress) {
			report(StartupProgressEvent{
				ScalingWindow::Get().Options().startupSessionId, StartupStage::OverlayFonts, 0, 0, true });
		}
		SmallVector<ImWchar> uiRanges = _BuildFontUI(language, uiFontData);
		_BuildFontIcons(iconFontPath.c_str());

		if (!fontAtlas.Build()) {
			Logger::Get().Error("构建 ImFontAtlas 失败");
			return false;
		}

		return true;
	};

	if (ScalingWindow::Get().Options().IsFontCacheDisabled()) {
		if (!buildFontAtlas()) {
			return false;
		}
	} else {
		const uint32_t dpi = (uint32_t)std::lroundf(_dpiScale * USER_DEFAULT_SCREEN_DPI);
		if (ImGuiFontsCacheManager::Get().Load(language, dpi, fontAtlas)) {
			_fontUI = fontAtlas.Fonts[0];
			_fontMonoNumbers = fontAtlas.Fonts[1];
			_fontIcons = fontAtlas.Fonts[2];
		} else {
			if (!buildFontAtlas()) {
				return false;
			}

			ImGuiFontsCacheManager::Get().Save(language, dpi, fontAtlas);
		}
	}

	if (!_imguiImpl.BuildFonts()) {
		Logger::Get().Error("构建字体失败");
		return false;
	}

	return true;
}

template <size_t SIZE>
static void SetGlyphRanges(SmallVector<ImWchar>& uiRanges, const ImWchar (&ranges)[SIZE]) noexcept {
	uiRanges.assign(std::begin(ranges), std::end(ranges));
}

// 指针重载，但不能直接使用指针
template <typename T, typename = std::enable_if_t<std::is_same_v<T, const ImWchar*>>>
static void SetGlyphRanges(SmallVector<ImWchar>& uiRanges, T ranges) noexcept {
	// 删除末尾的 0
	for (const ImWchar* range = ranges; *range; ++range) {
		uiRanges.push_back(*range);
	}
}

SmallVector<ImWchar> OverlayDrawer::_BuildFontUI(
	std::wstring_view language,
	const std::vector<uint8_t>& fontData
) noexcept {
	ImFontAtlas& fontAtlas = *ImGui::GetIO().Fonts;

	std::string extraFontPath;
	const ImWchar* extraRanges = nullptr;
	int extraFontNo = 0;

	SmallVector<ImWchar> ranges;
	if (language == L"en-us") {
		SetGlyphRanges(ranges, OverlayHelper::BASIC_LATIN_RANGES);
	} else if (language == L"ru" || language == L"uk") {
		SetGlyphRanges(ranges, fontAtlas.GetGlyphRangesCyrillic());
	} else if (language == L"tr" || language == L"pl" || language == L"fi") {
		SetGlyphRanges(ranges, OverlayHelper::EXTENDED_LATIN_RANGES);
	} else if (language == L"vi") {
		SetGlyphRanges(ranges, fontAtlas.GetGlyphRangesVietnamese());
	} else if (language == L"fr") {
		SetGlyphRanges(ranges, OverlayHelper::FRENCH_RANGES);
	} else {
		// Basic Latin 使用默认字体
		SetGlyphRanges(ranges, OverlayHelper::BASIC_LATIN_RANGES);

		// 一些语言需要加载额外的字体:
		// 简体中文 -> Microsoft YaHei UI
		// 繁体中文 -> Microsoft JhengHei UI
		// 日语 -> Yu Gothic UI
		// 韩语/朝鲜语 -> Malgun Gothic
		// 泰米尔语 -> Nirmala UI
		// 参见 https://learn.microsoft.com/en-us/windows/apps/design/style/typography#fonts-for-non-latin-languages
		if (language == L"zh-hans") {
			// msyh.ttc: 0 是微软雅黑，1 是 Microsoft YaHei UI
			extraFontPath = StrHelper::Concat(StrHelper::UTF16ToUTF8(GetSystemFontsFolder()), "\\msyh.ttc");
			extraFontNo = 1;
			extraRanges = OverlayHelper::GetGlyphRangesChineseSimplifiedOfficial();
		} else if (language == L"zh-hant") {
			// msjh.ttc: 0 是 Microsoft JhengHei，1 是 Microsoft JhengHei UI
			extraFontPath = StrHelper::Concat(StrHelper::UTF16ToUTF8(GetSystemFontsFolder()), "\\msjh.ttc");
			extraFontNo = 1;
			extraRanges = OverlayHelper::GetGlyphRangesChineseTraditionalOfficial();
		} else if (language == L"ja") {
			// YuGothM.ttc: 0 是 Yu Gothic Medium，1 是 Yu Gothic UI
			extraFontPath = StrHelper::Concat(StrHelper::UTF16ToUTF8(GetSystemFontsFolder()), "\\YuGothM.ttc");
			extraFontNo = 1;
			extraRanges = fontAtlas.GetGlyphRangesJapanese();
		} else if (language == L"ko") {
			extraFontPath = StrHelper::Concat(StrHelper::UTF16ToUTF8(GetSystemFontsFolder()), "\\malgun.ttf");
			extraRanges = fontAtlas.GetGlyphRangesKorean();
		} else if (language == L"ta") {
			extraFontPath = StrHelper::Concat(StrHelper::UTF16ToUTF8(GetSystemFontsFolder()), "\\Nirmala.ttf");
			extraRanges = OverlayHelper::EXTRA_TAMIL_RANGES;
		}
	}

	// OKLab white-point offsets, typography punctuation, status badges, and wheel readouts.
	static constexpr ImWchar extraGlyphs[] = {
		0x00B0, // °
		0x00B7, // ·
		0x0394, // Δ
		0x2013, // –
		0x2019, // ’
		0x201C, // “
		0x201D, // ”
		0x2026, // …
		0x2192, // →
		0x25CF, // ●
	};
	for (ImWchar cp : extraGlyphs) {
		ranges.push_back(cp);
		ranges.push_back(cp);
	}
	ranges.push_back(COLOR_INDICATOR_W);
	ranges.push_back(COLOR_INDICATOR_W);
	ranges.push_back(0);

	ImFontConfig config;
	// fontData 需要多次使用，我们自己读取并管理生命周期
	config.FontDataOwnedByAtlas = false;

	const float fontSize = 18 * _dpiScale;

	//////////////////////////////////////////////////////////
	//
	// ranges (+ extraRanges) -> _fontUI
	//
	//////////////////////////////////////////////////////////


#ifdef _DEBUG
	std::char_traits<char>::copy(config.Name, "_fontUI", std::size(config.Name));
#endif

	_fontUI = fontAtlas.AddFontFromMemoryTTF(
		(void*)fontData.data(), (int)fontData.size(), fontSize, &config, ranges.data());

	if (extraRanges) {
		assert(Win32Helper::FileExists(StrHelper::UTF8ToUTF16(extraFontPath).c_str()));

		// 在 MergeMode 下已有字符会跳过而不是覆盖
		config.MergeMode = true;
		config.FontNo = extraFontNo;
		// 额外字体数据由 ImGui 管理，初始化完成后释放
		config.FontDataOwnedByAtlas = true;
		fontAtlas.AddFontFromFileTTF(extraFontPath.c_str(), fontSize, &config, extraRanges);
		config.FontDataOwnedByAtlas = false;
		config.FontNo = 0;
		config.MergeMode = false;
	}

	//////////////////////////////////////////////////////////
	//
	// NUMBER_RANGES + NOT_NUMBER_RANGES -> _fontMonoNumbers
	//
	//////////////////////////////////////////////////////////

#ifdef _DEBUG
	std::char_traits<char>::copy(config.Name, "_fontMonoNumbers", std::size(config.Name));
#endif

	// 等宽的数字字符
	config.GlyphMinAdvanceX = config.GlyphMaxAdvanceX = fontSize * 0.42f;
	_fontMonoNumbers = fontAtlas.AddFontFromMemoryTTF(
		(void*)fontData.data(), (int)fontData.size(), fontSize, &config, OverlayHelper::NUMBER_RANGES);

	// 其他不等宽的字符
	config.MergeMode = true;
	config.GlyphMinAdvanceX = 0;
	config.GlyphMaxAdvanceX = std::numeric_limits<float>::max();
	fontAtlas.AddFontFromMemoryTTF(
		(void*)fontData.data(), (int)fontData.size(), fontSize, &config, OverlayHelper::NOT_NUMBER_RANGES);

	return ranges;
}

void OverlayDrawer::_BuildFontIcons(const char* fontPath) noexcept {
	ImFontConfig config;
#ifdef _DEBUG
	std::char_traits<char>::copy(config.Name, "_fontIcons", std::size(config.Name));
#endif

	const float fontSize = 16 * _dpiScale;
	_fontIcons = ImGui::GetIO().Fonts->AddFontFromFileTTF(
		fontPath, fontSize, &config, OverlayHelper::ICON_RANGES);
}

static std::string_view GetEffectDisplayName(const EffectDesc& effectDesc) noexcept {
	// Match the picker aliases without changing saved IDs or effect filenames.
	if (effectDesc.name == OKLab::EffectId) return "OKLab Image Adjustment";
	if (effectDesc.name == "XeSSFG\\XeSS_FrameGeneration") return "XeSS_FrameGeneration";
	if (effectDesc.name == FRAYXEL_FG_EFFECT_NAME) return "Frayxel FrameGeneration";
	if (!effectDesc.sortName.empty()) {
		return effectDesc.sortName;
	}
	auto delimPos = effectDesc.name.find_last_of('\\');
	if (delimPos == std::string::npos) {
		return effectDesc.name;
	} else {
		return std::string_view(effectDesc.name.begin() + delimPos + 1, effectDesc.name.end());
	}
}

bool OverlayDrawer::_DrawTimingItem(
	int& itemId,
	const char* text,
	const ImColor* color,
	float time,
	bool isExpanded,
	float scale
) const noexcept {
	ImGui::TableNextRow();
	ImGui::TableNextColumn();

	const std::string timeStr = _profilerTimingKnown ? fmt::format("{:.3f} ms", time) : "-- ms";
	ImGui::PushFont(_fontMonoNumbers);
	const float timeWidth = _fontMonoNumbers->CalcTextSizeA(
		ImGui::GetFontSize(), FLT_MAX, 0.0f, timeStr.c_str()).x;
	ImGui::PopFont();

	// 计算布局
	const float spacingBeforeText = 4.0f * scale;
	const float spacingAfterText = 8.0f * scale;
	const float availX = std::max(1.0f, ImGui::GetContentRegionAvail().x);
	const float descWrapPos = ImGui::GetCursorPosX() + std::max(1.0f, availX - timeWidth - spacingAfterText);
	const float colorWidth = color ? ImGui::CalcTextSize(COLOR_INDICATOR).x + spacingBeforeText : 0.0f;
	const float wrapWidth = std::max(1.0f, availX - timeWidth - spacingAfterText - colorWidth);
	const float descHeight = ImGui::CalcTextSize(text, nullptr, false, wrapWidth).y;

	const float fontHeight = ImGui::GetFontSize();

	ImGui::PushID(itemId++);

	bool isHovered = false;
	if (color) {
		ImGui::Selectable("", false, 0, ImVec2(0, descHeight));
		if (ImGui::IsItemHovered()) {
			isHovered = true;
		}
		ImGui::SameLine(0, 0);

		ImGui::PushStyleColor(ImGuiCol_Text, (ImU32)*color);

		if (descHeight >= fontHeight * 1.5f) {
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2());
			ImGui::BeginGroup();
			ImGui::Dummy(ImVec2(0, (descHeight - fontHeight) / 2.0f));
			ImGui::TextUnformatted(COLOR_INDICATOR);
			ImGui::EndGroup();
			ImGui::PopStyleVar();
		} else {
			ImGui::TextUnformatted(COLOR_INDICATOR);
		}
		ImGui::PopStyleColor();

		ImGui::SameLine(0, spacingBeforeText);
	}

	ImGui::PushTextWrapPos(descWrapPos);
	ImGui::TextUnformatted(text);
	ImGui::PopTextWrapPos();
	ImGui::SameLine(0, 0);

	// 描述过长导致换行时竖直居中时间
	if (descHeight >= fontHeight * 1.5f) {
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (descHeight - fontHeight) / 2.0f);
	}

	if (isExpanded) {
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
	}

	ImGui::PushFont(_fontMonoNumbers);
	ImGui::SetCursorPosX(descWrapPos + spacingAfterText);
	ImGui::TextUnformatted(timeStr.c_str());
	ImGui::PopFont();

	if (isExpanded) {
		ImGui::PopStyleColor();
	}

	ImGui::PopID();

	return isHovered;
}

// 返回鼠标悬停的项的序号，未悬停于任何项返回 -1
int OverlayDrawer::_DrawEffectTimings(
	int& itemId,
	const _EffectDrawInfo& drawInfo,
	bool showPasses,
	std::span<const ImColor> colors,
	bool singleEffect,
	float scale
) const noexcept {
	int result = -1;

	showPasses &= drawInfo.passTimings.size() > 1;

	std::string effectName;
	if (ScalingWindow::Get().Options().IsDeveloperMode() && drawInfo.desc->flags & EffectFlags::FP16) {
		// 开发者选项开启时显示效果是否使用 FP16
		effectName = StrHelper::Concat(drawInfo.label, " (FP16)");
	} else {
		effectName = drawInfo.label;
	}

	if (_DrawTimingItem(
		itemId,
		effectName.c_str(),
		(!singleEffect && !showPasses) ? &colors[0] : nullptr,
		drawInfo.totalTime,
		showPasses,
		scale
	)) {
		result = 0;
	}

	if (showPasses) {
		const float indentW = 16.0f * scale;
		for (size_t j = 0; j < drawInfo.passTimings.size(); ++j) {
			ImGui::Indent(indentW);

			if (_DrawTimingItem(
				itemId,
				drawInfo.desc->passes[j].desc.c_str(),
				&colors[j],
				drawInfo.passTimings[j],
				false,
				scale
			)) {
				result = (int)j;
			}

			ImGui::Unindent(indentW);
		}
	}

	return result;
}

bool OverlayDrawer::_DrawTimelineItem(
	int& itemId,
	ImU32 color,
	float scale,
	std::string_view name,
	float time,
	float effectsTotalTime,
	bool selected
) {
	ImGui::PushID(itemId++);

	ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, color);
	ImGui::PushStyleColor(ImGuiCol_HeaderActive, color);
	ImGui::PushStyleColor(ImGuiCol_HeaderHovered, color);
	ImGui::PushStyleColor(ImGuiCol_Header, color);
	ImGui::Selectable("", selected);
	ImGui::PopStyleColor(3);

	const bool hovered = ImGui::IsItemHovered();
	const bool clicked = ImGui::IsItemClicked();
	if (hovered || selected) {
		ImGui::GetWindowDrawList()->AddRect(
			ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
			IM_COL32(255, 255, 255, selected ? 235 : 175), 0.0f, 0, std::max(1.0f, 1.5f * scale));
	}
	if (hovered || clicked) {
		std::string content = fmt::format("{}\n{:.3f} ms\n{}%", name, time, std::lroundf(time / effectsTotalTime * 100));
		_imguiImpl.Tooltip(content.c_str(), scale, nullptr, 500 * scale);
	}

	// 空间足够时显示文字
	std::string text;
	if (selected || hovered) {
		text = fmt::format("{}%", std::lroundf(time / effectsTotalTime * 100));
	} else {
		text.assign(name);
	}

	const float textWidth = ImGui::CalcTextSize(text.c_str()).x;
	const float itemWidth = ImGui::GetItemRectSize().x;
	if (itemWidth > textWidth + 6.0f * scale) {
		ImGui::SameLine(0, 0);
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (itemWidth - textWidth) / 2.0f);
		// 竖直方向居中
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 0.5f * scale);
		ImGui::TextUnformatted(text.c_str());
	}

	ImGui::PopID();
	return hovered;
}

static std::string IconLabel(ImWchar iconChar) noexcept {
	const wchar_t text[] = { iconChar, L'\0' };
	return StrHelper::UTF16ToUTF8(text);
}

static std::string FormatToolbarTooltip(std::string_view name, std::string_view shortcut) {
	std::string result(name);
	if (!shortcut.empty()) result.append(" (").append(shortcut).append(")");
	return result;
}

bool OverlayDrawer::_DrawToolbar(uint32_t fps, int& itemId) noexcept {
	bool needRedraw = false;

	const auto& options = ScalingWindow::Get().Options();
	const bool windowed = options.IsWindowedMode();
	const ImVec2 viewport = ImGui::GetIO().DisplaySize;
	const ToolbarGeometry geometry(viewport.x, viewport.y, _dpiScale);
	const float toolbarScale = geometry.scale;
	const ImVec2 mouse = _imguiImpl.FrameMousePosition();
	if (_imguiImpl.FrameInputCanceled()) _toolbarPlacement.Cancel();
	if (_toolbarPlacement.IsDragging()) {
		_toolbarPlacement.Update(geometry, mouse.x, mouse.y);
		if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
			if (const auto changed = _toolbarPlacement.Release(geometry, mouse.x, mouse.y);
				changed && options.saveToolbarDock) {
				options.saveToolbarDock(windowed, *changed, ScalingWindow::RunId());
			}
			needRedraw = true;
		} else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
			_toolbarPlacement.Cancel();
		}
	}
	const bool bottom = _toolbarPlacement.Target().value_or(_toolbarPlacement.Dock(windowed)) == ToolbarDock::Bottom;
	const float contentTop = bottom ? 0.0f : CORNER_ROUNDING;
	const auto rect = _toolbarPlacement.Layout(windowed, geometry);
	ImGui::SetNextWindowSize({ rect.width, rect.height });
	ImGui::SetNextWindowPos({ rect.x, rect.y });

	_lastToolbarAlpha = _CalcToolbarAlpha();
	_SyncGpuTelemetryActive();
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, _lastToolbarAlpha);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.110f, 0.114f, 0.125f, _isHdrOverlay ? 1.0f : 0.90f));
	ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, _isHdrOverlay ? 0.06f : 0.12f));
	const ImVec2 originalWindowPadding = ImGui::GetStyle().WindowPadding;
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 8.0f * toolbarScale, 0.0f });
	ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, { 1.0f, 1.0f });
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, geometry.rounding);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

	_isToolbarItemActive = false;
	_isToolbarDragHovered = false;
	_stagedToolbarRect.reset();
	_stagedToolbarButtons.clear();

	if (ImGui::Begin(StrHelper::Concat("##", TOOLBAR_WINDOW_ID).c_str(), nullptr,
		ImGuiWindowFlags_NoTitleBar |
		ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoScrollbar |
		ImGuiWindowFlags_NoScrollWithMouse |
		ImGuiWindowFlags_NoSavedSettings |
		ImGuiWindowFlags_NoBackground))
	{
		ImGui::SetWindowFontScale(toolbarScale / _dpiScale);
		// All toolbar input is client input; background dragging moves this bar.
		_isCursorOnCaptionArea = false;
		const bool dragging = _toolbarPlacement.IsDragging();
		const ImVec2 bgMin{ rect.x, dragging ? rect.y : std::max(0.0f, rect.y) };
		const ImVec2 bgMax{ rect.x + rect.width, dragging ? (rect.y + rect.height) : std::min(viewport.y, rect.y + rect.height) };
		_stagedToolbarRect = ImVec4(bgMin.x, bgMin.y, bgMax.x, bgMax.y);
		auto* toolbarDraw = ImGui::GetWindowDrawList();
		if (!dragging) {
			// Clip docked toolbar cleanly to DestRect so top/bottom overhang never bleeds into letterbox bars.
			toolbarDraw->PushClipRect({ 0.0f, 0.0f }, viewport, false);
		}
		const ImDrawFlags bgRoundFlags = dragging
			? ImDrawFlags_RoundCornersAll
			: (bottom ? ImDrawFlags_RoundCornersTop : ImDrawFlags_RoundCornersBottom);
		toolbarDraw->AddRectFilled(bgMin, bgMax, ImGui::GetColorU32(ImGuiCol_WindowBg), geometry.rounding, bgRoundFlags);
		toolbarDraw->AddRect(bgMin, bgMax, ImGui::GetColorU32(ImGuiCol_Border), geometry.rounding, bgRoundFlags, 1.0f);
		auto recordButton = [&] {
			const auto min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
			_stagedToolbarButtons.emplace_back(min.x, min.y, max.x, max.y);
		};

		const float btnSize = 26.0f * toolbarScale;
		const float btnTopY = (contentTop + 5.0f) * toolbarScale;
		const float btnGap = 3.0f * toolbarScale;
		ImGui::SetCursorPos({ 14.0f * toolbarScale, btnTopY });

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, originalWindowPadding);
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, { 0.0f, 0.0f });
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * toolbarScale);
		ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, { btnGap, 0.0f });
		// 禁用仅为阻止交互，不应有视觉改变
		ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f);
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.10f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.0f, 1.0f, 1.0f, 0.06f));

		const uint8_t alpha255 = uint8_t(std::lround(std::clamp(_lastToolbarAlpha, 0.0f, 1.0f) * 255.0f));
		const ImU32 dividerCol = IM_COL32(255, 255, 255, uint8_t(std::lround(36.0f * _lastToolbarAlpha)));
		const ImU32 gripCol = IM_COL32(255, 255, 255, uint8_t(std::lround(72.0f * _lastToolbarAlpha)));
		const ImU32 iconIdleCol = IM_COL32(236, 240, 246, uint8_t(std::lround(230.0f * _lastToolbarAlpha)));
		const ImU32 iconActiveCol = IM_COL32(255, 255, 255, alpha255);
		const float iconFontSize = std::max(11.0f, 15.0f * toolbarScale);
		ImFont* iconFont = _fontIcons ? _fontIcons : ImGui::GetFont();

		auto drawCenteredIcon = [&](ImWchar icon, bool emphasized) {
			const ImVec2 bMin = ImGui::GetItemRectMin();
			const ImVec2 bMax = ImGui::GetItemRectMax();
			const std::string glyph = IconLabel(icon);
			const ImVec2 glyphSz = iconFont->CalcTextSizeA(iconFontSize, FLT_MAX, 0.0f, glyph.c_str());
			const ImVec2 glyphPos{
				std::floor(bMin.x + (bMax.x - bMin.x - glyphSz.x) * 0.5f),
				std::floor(bMin.y + (bMax.y - bMin.y - glyphSz.y) * 0.5f)
			};
			toolbarDraw->AddText(iconFont, iconFontSize, glyphPos, emphasized ? iconActiveCol : iconIdleCol, glyph.c_str());
		};

		auto drawToggleButton = [&](bool& value, ImWchar icon, const char* tooltip, const char* description = nullptr, bool amberAccent = false) {
			ImGui::SetCursorPosY(btnTopY);
			const bool stylePushed = value;
			if (stylePushed) {
				if (amberAccent) {
					ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.850f, 0.560f, 0.080f, 0.88f));
					ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.930f, 0.650f, 0.140f, 0.96f));
					ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.750f, 0.480f, 0.060f, 0.96f));
				} else {
					ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.000f, 0.471f, 0.831f, 0.88f));
					ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.080f, 0.545f, 0.900f, 0.96f));
					ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.000f, 0.400f, 0.720f, 0.96f));
				}
			}

			const std::string btnId = fmt::format("##tbToggle_{}", itemId++);
			if (ImGui::Button(btnId.c_str(), { btnSize, btnSize })) {
				value = !value;
				needRedraw = true;
			}
			recordButton();
			const bool hovered = ImGui::IsItemHovered();
			const bool active = ImGui::IsItemActive();
			drawCenteredIcon(icon, stylePushed || hovered || active);
			if (hovered || active) {
				_isCursorOnCaptionArea = false;
				_isToolbarItemActive = true;
			}
			if (hovered) {
				_imguiImpl.Tooltip(tooltip, toolbarScale, description);
			}

			if (stylePushed) {
				ImGui::PopStyleColor(3);
			}
		};

		auto drawButton = [&](ImWchar icon, const char* tooltip, const char* description = nullptr) {
			ImGui::SetCursorPosY(btnTopY);
			const std::string btnId = fmt::format("##tbBtn_{}", itemId++);
			const bool clicked = ImGui::Button(btnId.c_str(), { btnSize, btnSize });
			recordButton();
			const bool hovered = ImGui::IsItemHovered();
			const bool active = ImGui::IsItemActive();
			drawCenteredIcon(icon, hovered || active);
			if (hovered || active) {
				_isCursorOnCaptionArea = false;
				_isToolbarItemActive = true;
			}
			if (hovered) {
				_imguiImpl.Tooltip(tooltip, toolbarScale, description);
			}
			return clicked;
		};

		auto drawGroupDivider = [&]() {
			const float lastEndLocalX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
			const float divLocalX = lastEndLocalX + 4.0f * toolbarScale;
			const float divX = std::round(rect.x + divLocalX);
			const float divTop = rect.y + (contentTop + 9.0f) * toolbarScale;
			const float divBottom = rect.y + (contentTop + 27.0f) * toolbarScale;
			toolbarDraw->AddLine({ divX, divTop }, { divX, divBottom }, dividerCol, std::max(1.0f, toolbarScale));
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::SetCursorPosX(divLocalX + 5.0f * toolbarScale);
		};

		// Leading drag grip indicator (2x3 subtle dots with compact breathing room)
		for (int gy = 0; gy < 3; ++gy) {
			for (int gx = 0; gx < 2; ++gx) {
				const float dotX = rect.x + (5.0f + gx * 2.8f) * toolbarScale;
				const float dotY = rect.y + (contentTop + 13.0f + gy * 4.0f) * toolbarScale;
				toolbarDraw->AddRectFilled({ dotX, dotY }, { dotX + 1.5f * toolbarScale, dotY + 1.5f * toolbarScale }, gripCol);
			}
		}

		// 光标不在缩放窗口上时阻止交互（无焦点软光标与显示器捕获模式下均允许直接交互）
		ImGui::BeginDisabled(false);

		const auto& shortcuts = ScalingWindow::Get().Options().toolbarShortcutLabels;
		auto tooltip = [&](std::wstring_view name, std::string_view shortcut) {
			return FormatToolbarTooltip(_GetResourceString(name), shortcut);
		};
		const std::string pinStr = tooltip(L"Overlay_Toolbar_Pin", shortcuts.pin);
		const std::string pinDesc = _GetResourceString(L"Overlay_Toolbar_Pin_Desc");
		drawToggleButton(_isToolbarPinned, OverlayHelper::SegoeIcons::Pinned, pinStr.c_str(), pinDesc.empty() ? nullptr : pinDesc.c_str());
		drawGroupDivider();
		const std::string profilerStr = tooltip(L"Overlay_Toolbar_Profiler", shortcuts.profiler);
		std::string profilerDesc = _GetResourceString(L"Overlay_Toolbar_Profiler_Desc");
		const bool profLocked = _isProfilerVisible && _overlayOptions && _overlayOptions->profiler.clickThrough;
		if (profLocked) {
			if (!profilerDesc.empty()) profilerDesc += "\n";
			profilerDesc += _GetResourceString(L"Overlay_Profiler_LockedHint");
		}
		bool profilerActive = _isProfilerVisible;
		drawToggleButton(profilerActive,
			profLocked ? OverlayHelper::SegoeIcons::Lock : OverlayHelper::SegoeIcons::Diagnostic,
			profilerStr.c_str(), profilerDesc.empty() ? nullptr : profilerDesc.c_str(), profLocked);
		if (profilerActive != _isProfilerVisible) {
			InvokeAction(OverlayAction::Profiler);
			needRedraw = true;
		}
		if (bottom) {
			ImGui::SetNextWindowPos({ ImGui::GetItemRectMin().x, rect.y }, ImGuiCond_Appearing, { 0.0f, 1.0f });
		}
		if (_overlayOptions && ImGui::BeginPopupContextItem("##profilerQuickMenu")) {
			_isCursorOnCaptionArea = false;
			_isToolbarItemActive = true;
			ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 6.0f * toolbarScale);
			bool compactHud = _overlayOptions->profiler.compactHud;
			if (ImGui::Checkbox(_GetResourceString(L"Overlay_Profiler_CompactHud").c_str(), &compactHud)) {
				_overlayOptions->profiler.compactHud = compactHud;
				_profilerSettingsDirty = true;
				if (!_isProfilerVisible && compactHud) InvokeAction(OverlayAction::Profiler);
				needRedraw = true;
			}
			bool clickThrough = _overlayOptions->profiler.clickThrough;
			if (ImGui::Checkbox(_GetResourceString(L"Overlay_Profiler_Lock").c_str(), &clickThrough)) {
				_overlayOptions->profiler.clickThrough = clickThrough;
				_profilerSettingsDirty = true;
				if (!_isProfilerVisible && clickThrough) InvokeAction(OverlayAction::Profiler);
				needRedraw = true;
			}
			ImGui::PopStyleVar();
			ImGui::EndPopup();
		}
		ImGui::SameLine();
		const std::string parametersStr = tooltip(L"Overlay_Toolbar_EffectParameters", shortcuts.parameters);
		const std::string paramsDesc = _GetResourceString(L"Overlay_Toolbar_Parameters_Desc");
		bool parametersVisible = _isEffectParametersVisible;
		drawToggleButton(parametersVisible, OverlayHelper::SegoeIcons::Parameters, parametersStr.c_str(), paramsDesc.empty() ? nullptr : paramsDesc.c_str());
		if (parametersVisible != _isEffectParametersVisible) InvokeAction(OverlayAction::EffectParameters);
		drawGroupDivider();
		Renderer& renderer = ScalingWindow::Get().Renderer();
		bool passThrough = renderer.IsPassThroughRequested();
		const std::string comparisonTip = tooltip(L"Overlay_Toolbar_PassThrough", shortcuts.comparison);
		const std::string compDesc = _GetResourceString(L"Overlay_Toolbar_PassThrough_Desc");
		drawToggleButton(passThrough, OverlayHelper::SegoeIcons::View, comparisonTip.c_str(), compDesc.empty() ? nullptr : compDesc.c_str(), true);
		if (passThrough != renderer.IsPassThroughRequested()) {
			_pendingPassThroughToggle = passThrough;
		}
#ifdef _DEBUG
		ImGui::SameLine();
		const std::string& demoStr = _GetResourceString(L"Overlay_Toolbar_Demo");
		drawToggleButton(_isDemoWindowVisible, OverlayHelper::SegoeIcons::Design, demoStr.c_str());
#endif
		ImGui::SameLine();
		const std::string screenshotStr = tooltip(L"Overlay_Toolbar_TakeScreenshot", shortcuts.screenshot);
		const std::string ssDesc = _GetResourceString(L"Overlay_Toolbar_Screenshot_Desc");
		if (drawButton(OverlayHelper::SegoeIcons::Camera, screenshotStr.c_str(), ssDesc.empty() ? nullptr : ssDesc.c_str())) {
			ScalingWindow::Get().Renderer().TakeDisplayedScreenshot();
		}
		const float leftControlsEnd = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
		// Dear ImGui's normal popup placement can prefer the space below the
		// mouse. Anchor a bottom toolbar's context menu above its visible edge.
		if (bottom) {
			ImGui::SetNextWindowPos({ ImGui::GetItemRectMin().x, rect.y }, ImGuiCond_Appearing, { 0.0f, 1.0f });
		}
		// 截图按钮右键菜单
		if (ImGui::BeginPopupContextItem()) {
			_isCursorOnCaptionArea = false;
			_isToolbarItemActive = true;

			ImGui::SeparatorText(_GetResourceString(L"Overlay_Toolbar_TakeScreenshot_PopupTitle").c_str());
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4.0f * toolbarScale);
			ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, 6.0f * toolbarScale);

			const std::vector<const EffectDesc*>& effectDescs =
				ScalingWindow::Get().Renderer().ActiveEffectDescs();
			const uint32_t effectCount = (uint32_t)effectDescs.size();

			const bool isDeveloperMode = ScalingWindow::Get().Options().IsDeveloperMode();
			for (uint32_t i = 0; i < effectCount; ++i) {
				const EffectDesc& effectDesc = *effectDescs[i];
				std::string_view effectName = GetEffectDisplayName(effectDesc);

				if (isDeveloperMode && effectDesc.passes.size() > 1) {
					// 开发者模式允许保存任意通道的输出
					ImGui::PushID(itemId++);
					if (ImGui::BeginMenu(effectName.data())) {
						const uint32_t passCount = (uint32_t)effectDesc.passes.size();
						for (uint32_t j = 0; j < passCount; ++j) {
							const EffectPassDesc& passDesc = effectDesc.passes[j];
							const uint32_t outputCount = (uint32_t)passDesc.outputs.size();

							if (outputCount == 1) {
								ImGui::PushID(itemId++);
								if (ImGui::MenuItem(passDesc.desc.c_str())) {
									ScalingWindow::Get().Renderer().TakeScreenshot(i, j);
								}
								ImGui::PopID();
							} else {
								ImGui::PushID(itemId++);
								if (ImGui::BeginMenu(passDesc.desc.c_str())) {
									for (uint32_t k = 0; k < outputCount; ++k) {
										ImGui::PushID(itemId++);
										if (ImGui::MenuItem(effectDesc.textures[passDesc.outputs[k]].name.c_str())) {
											ScalingWindow::Get().Renderer().TakeScreenshot(i, j, k);
										}
										ImGui::PopID();
									}

									ImGui::EndMenu();
								}
								ImGui::PopID();
							}
						}

						ImGui::EndMenu();
					}
					ImGui::PopID();
				} else {
					ImGui::PushID(itemId++);
					if (ImGui::MenuItem(effectName.data())) {
						ScalingWindow::Get().Renderer().TakeScreenshot(i);
					}
					ImGui::PopID();
				}
			}

			ImGui::PopStyleVar();
			ImGui::EndPopup();
		}

		// Right window-control group geometry & leading divider
		const bool isMonitorCapture = ScalingWindow::Get().IsMonitorCapture();
		const HWND hwndSrc = isMonitorCapture ? nullptr : ScalingWindow::Get().SrcTracker().Handle();
		const bool canSrcMinimized = !isMonitorCapture && (GetWindowStyle(hwndSrc) & WS_MINIMIZEBOX) != 0;
		const bool canSwitchWindowed = !isMonitorCapture && !options.Is3DGameMode();
		const int rightBtnCount = 1 + (canSrcMinimized ? 1 : 0) + (canSwitchWindowed ? 1 : 0);
		const float rightControlsW = rightBtnCount * btnSize + (rightBtnCount - 1) * btnGap;
		const float rightControlsStart = rect.width - 8.0f * toolbarScale - rightControlsW;
		const float rightDividerLocalX = rightControlsStart - 5.0f * toolbarScale;
		{
			const float divX = std::round(rect.x + rightDividerLocalX);
			const float divTop = rect.y + (contentTop + 9.0f) * toolbarScale;
			const float divBottom = rect.y + (contentTop + 27.0f) * toolbarScale;
			toolbarDraw->AddLine({ divX, divTop }, { divX, divBottom }, dividerCol, std::max(1.0f, toolbarScale));
		}

		// Center Telemetry Pill: FPS + Color-Coded GPU Usage % (strictly geometrically centered)
		ImGui::NewLine();
		const std::string fpsText = _FormatFrameRate(fps);
		const GpuTelemetrySnapshot gpuTel = _lastToolbarAlpha > 0.01f ? _GpuTelemetry().Snapshot() : GpuTelemetrySnapshot{};
		const int gpuPct = (gpuTel.valid && gpuTel.usagePercent) ? int(std::lround(*gpuTel.usagePercent)) : -1;
		_lastToolbarGpuUsage = gpuPct;
		const std::string sepText = " \xC2\xB7 ";
		const std::string gpuPrefix = "GPU ";
		const std::string gpuValText = gpuPct >= 0 ? fmt::format("{}%", gpuPct) : std::string{};
		const ImVec4 gpuColor = gpuPct >= 90
			? ImVec4(0.92f, 0.34f, 0.34f, 1.0f)
			: gpuPct >= 80
				? ImVec4(0.95f, 0.71f, 0.22f, 1.0f)
				: ImVec4(0.30f, 0.76f, 1.00f, 1.0f);

		const float leftBound = leftControlsEnd + 8.0f * toolbarScale;
		const float rightBound = rightDividerLocalX - 8.0f * toolbarScale;
		const float centerX = rect.width * 0.5f;
		const float maxHalfW = std::max(1.0f, std::min(centerX - leftBound, rightBound - centerX));
		const float maxPillW = maxHalfW * 2.0f;

		ImGui::PushFont(_fontMonoNumbers);
		const float fpsW = ImGui::CalcTextSize(fpsText.c_str()).x;
		const float sepW = gpuPct >= 0 ? ImGui::CalcTextSize(sepText.c_str()).x : 0.0f;
		const float gpuPrefixW = gpuPct >= 0 ? ImGui::CalcTextSize(gpuPrefix.c_str()).x : 0.0f;
		const float gpuValW = gpuPct >= 0 ? ImGui::CalcTextSize(gpuValText.c_str()).x : 0.0f;
		const float totalTextW = fpsW + sepW + gpuPrefixW + gpuValW;
		const float pillPadX = 9.0f * toolbarScale;
		const float maxTextRoom = std::max(1.0f, maxPillW - pillPadX * 2.0f);
		const float textScale = totalTextW > maxTextRoom ? std::max(0.65f, maxTextRoom / std::max(1.0f, totalTextW)) : 1.0f;
		const float scaledTextW = totalTextW * textScale;
		const float pillW = std::min(maxPillW, scaledTextW + pillPadX * 2.0f);
		const float pillH = 24.0f * toolbarScale;
		const float pillLocalX = centerX - pillW * 0.5f;
		const ImVec2 pillMin{ rect.x + pillLocalX, rect.y + (contentTop + 6.0f) * toolbarScale };
		const ImVec2 pillMax{ pillMin.x + pillW, pillMin.y + pillH };
		toolbarDraw->AddRectFilled(pillMin, pillMax,
			IM_COL32(255, 255, 255, uint8_t(std::lround(14.0f * _lastToolbarAlpha))), pillH * 0.5f);
		toolbarDraw->AddRect(pillMin, pillMax,
			IM_COL32(255, 255, 255, uint8_t(std::lround(26.0f * _lastToolbarAlpha))), pillH * 0.5f, 0, 1.0f);

		ImGui::SetWindowFontScale(toolbarScale / _dpiScale * textScale);
		const float textStartLocalX = pillLocalX + (pillW - scaledTextW) * 0.5f;
		const float textY = (contentTop + 18.0f) * toolbarScale - ImGui::GetFontSize() * 0.5f;
		ImGui::SetCursorPos({ textStartLocalX, textY });
		ImGui::TextUnformatted(fpsText.c_str());
		if (gpuPct >= 0) {
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::SetCursorPosY(textY);
			ImGui::TextDisabled("%s%s", sepText.c_str(), gpuPrefix.c_str());
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::SetCursorPosY(textY);
			ImGui::TextColored(gpuColor, "%s", gpuValText.c_str());
		}
		ImGui::PopFont();
		ImGui::SetWindowFontScale(toolbarScale / _dpiScale);

		// Pill hover tooltip (rich GPU telemetry summary + FG rate help if active)
		if (!_toolbarPlacement.IsDragging() &&
			mouse.x >= pillMin.x && mouse.x < pillMax.x && mouse.y >= pillMin.y && mouse.y < pillMax.y) {
			const char* hoveredWin = _imguiImpl.GetHoveredWindowId();
			if (hoveredWin && std::string_view(hoveredWin) == TOOLBAR_WINDOW_ID) {
				std::string pillTip;
				if (gpuTel.valid) {
					pillTip = "GPU";
					if (gpuTel.usagePercent) pillTip += fmt::format(" {:.0f}%", *gpuTel.usagePercent);
					if (gpuTel.temperatureC) pillTip += fmt::format(" \xC2\xB7 {:.0f}\xC2\xB0""C", *gpuTel.temperatureC);
					if (gpuTel.powerWatts) {
						const float watts = *gpuTel.powerWatts;
						const std::string wStr = watts < 10.0f ? fmt::format("{:.1f}W", watts) : fmt::format("{:.0f}W", watts);
						if (gpuTel.powerLimitWatts && *gpuTel.powerLimitWatts > 0.0f) {
							const float limitW = *gpuTel.powerLimitWatts;
							const float pp = gpuTel.powerPercent.value_or(std::clamp(watts * 100.0f / limitW, 0.0f, 150.0f));
							pillTip += fmt::format(" \xC2\xB7 {} / {:.0f}W ({:.0f}%)", wStr, limitW, pp);
						} else {
							pillTip += fmt::format(" \xC2\xB7 {}", wStr);
						}
					} else if (gpuTel.powerPercent) {
						pillTip += fmt::format(" \xC2\xB7 {:.0f}%", *gpuTel.powerPercent);
					}
				}
				if (ScalingWindow::Get().Renderer().HasFrameGeneration()) {
					if (!pillTip.empty()) pillTip += "\n";
					pillTip += _GetResourceString(ScalingWindow::Get().Renderer().PresentationRate().source == ContentFrameCountSource::Submitted ?
						L"Overlay_FG_SubmittedRateHelp" : L"Overlay_FG_FrameRateHelp");
				}
				if (!pillTip.empty()) {
					_imguiImpl.Tooltip(pillTip.c_str(), toolbarScale, nullptr, 360.0f * toolbarScale);
				}
			}
		}

		// Right controls: Minimize (if supported), Fullscreen/Windowed, Close
		ImGui::SameLine(0.0f, 0.0f);
		ImGui::SetCursorPos({ rightControlsStart, btnTopY });

		if (canSrcMinimized) {
			const std::string& minimizeStr = _GetResourceString(L"Overlay_Toolbar_Minimize");
			const ImWchar icon = Win32Helper::GetOSVersion().IsWin11() ?
				OverlayHelper::SegoeIcons::CheckboxIndeterminate : OverlayHelper::SegoeIcons::Remove;
			if (drawButton(icon, minimizeStr.c_str())) {
				// 模拟通过标题栏最小化，失败则回落到 ShowWindow
				if (!PostMessage(hwndSrc, WM_SYSCOMMAND, SC_MINIMIZE, 0)) {
					ShowWindowAsync(hwndSrc, SW_SHOWMINIMIZED);
				}
			}
			ImGui::SameLine();
		}

		if (canSwitchWindowed) {
			const bool isWindowedMode = ScalingWindow::Get().Options().IsWindowedMode();
			const ImWchar icon = isWindowedMode ?
				OverlayHelper::SegoeIcons::FullScreen : OverlayHelper::SegoeIcons::Favicon;
			const std::string switchScalingStr = tooltip(
				isWindowedMode ? L"Overlay_Toolbar_SwitchToFullscreen" : L"Overlay_Toolbar_SwitchToWindowed",
				isWindowedMode ? shortcuts.fullscreen : shortcuts.windowed);
			if (drawButton(icon, switchScalingStr.c_str())) {
				ScalingWindow::Dispatcher().TryEnqueue([]() {
					ScalingWindow::Get().ToggleScaling(!ScalingWindow::Get().Options().IsWindowedMode());
				});
			}
			ImGui::SameLine();
		}

		// 和主窗口保持一致 (#C42B1C)
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.769f, 0.169f, 0.110f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.650f, 0.140f, 0.090f, 0.95f));

		const std::string closeStr = tooltip(L"Overlay_Toolbar_Close",
			ScalingWindow::Get().Options().IsWindowedMode() ? shortcuts.windowed : shortcuts.fullscreen);
		const std::string& closeDesc = _GetResourceString(L"Overlay_Toolbar_Close_Description");
		if (drawButton(OverlayHelper::SegoeIcons::Cancel, closeStr.c_str(), closeDesc.empty() ? nullptr : closeDesc.c_str())) {
			ScalingWindow::Get().RequestStop(ScalingWindow::RunId());
		}
		if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
			ScalingWindow::Dispatcher().TryEnqueue([this, runId(ScalingWindow::RunId())]() {
				if (runId == ScalingWindow::RunId()) {
					ToolbarState(ToolbarState::Off);
					if (ScalingWindow::Get().Options().Is3DGameMode()) {
						ScalingWindow::Get().Renderer().Set3DInteractiveOverlay(false);
					}
					ScalingWindow::Get().Renderer().Render(true);
				}
			});
		}
		ImGui::PopStyleColor(2);

		// Register the background only outside successfully presented buttons.
		// An active background item keeps ownership until release/cancellation.
		const auto contains = [&](const ImVec4& r) {
			return mouse.x >= r.x && mouse.x < r.z && mouse.y >= r.y && mouse.y < r.w;
		};
		const bool presentedBackground = _presentedToolbarRect && contains(*_presentedToolbarRect) &&
			std::none_of(_presentedToolbarButtons.begin(), _presentedToolbarButtons.end(), contains);
		const char* hovered = _imguiImpl.GetHoveredWindowId();
		const bool toolbarHovered = hovered && std::string_view(hovered) == TOOLBAR_WINDOW_ID;
		if (_toolbarPlacement.IsDragging() || (presentedBackground && toolbarHovered)) {
			ImGui::SetCursorPos({ 0.f, 0.f });
			ImGui::InvisibleButton("##toolbarBackgroundDrag", { rect.width, rect.height });
			_isToolbarDragHovered = ImGui::IsItemHovered();
			if (_isToolbarDragHovered || _toolbarPlacement.IsDragging()) {
				_isToolbarItemActive = true;
				ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
			}
			if (!_imguiImpl.FrameInputCanceled() && ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
				_toolbarPlacement.Begin(windowed, geometry, mouse.x, mouse.y);
				needRedraw = true;
			}
		}

		ImGui::EndDisabled();
		ImGui::SetWindowFontScale(1.0f);

		ImGui::PopStyleColor(3);
		ImGui::PopStyleVar(6);
		if (!dragging) {
			toolbarDraw->PopClipRect();
		}
	} else {
		_isCursorOnCaptionArea = false;
	}
	ImGui::End();

	ImGui::PopStyleColor(2);
	ImGui::PopStyleVar(5);
	if (_toolbarPlacement.IsDragging()) {
		_DrawToolbarDockHints(geometry);
	}

	return needRedraw;
}

void OverlayDrawer::_DrawToolbarDockHints(const ToolbarGeometry& geometry) noexcept {
	// Draw lists have no window/input region, so the strips cannot intercept a
	// click in the game. The existing paired pointer capture owns this drag.
	ImDrawList* drawList = ImGui::GetBackgroundDrawList();
	const auto target = _toolbarPlacement.Target();
	for (const ToolbarDock dock : { ToolbarDock::Top, ToolbarDock::Bottom }) {
		const float y = dock == ToolbarDock::Top ? 0.0f : geometry.viewportHeight - geometry.zone;
		drawList->AddRectFilled({ 0.0f, y }, { geometry.viewportWidth, y + geometry.zone },
			IM_COL32(76, 194, 255, target == dock ? 68 : 28));
	}
	if (_toolbarPlacement.IsCenterSnapped()) {
		// Integer-aligned filled rectangle: subtle accent center guide.
		const float x = std::floor(geometry.viewportWidth / 2.0f) - 1.0f;
		drawList->AddRectFilled({ x, 0.0f }, { x + 2.0f, geometry.viewportHeight },
			IM_COL32(76, 194, 255, 165));
	}

	if (target) {
		const auto preview = _toolbarPlacement.Preview(geometry);
		const ImVec2 pMin{ preview.x, std::max(0.0f, preview.y) };
		const ImVec2 pMax{ preview.x + preview.width, std::min(geometry.viewportHeight, preview.y + preview.height) };
		const ImDrawFlags roundFlags = *target == ToolbarDock::Top
			? ImDrawFlags_RoundCornersBottom : ImDrawFlags_RoundCornersTop;
		drawList->AddRectFilled(pMin, pMax, IM_COL32(76, 194, 255, 36), geometry.rounding, roundFlags);
		drawList->AddRect(pMin, pMax, IM_COL32(76, 194, 255, 220), geometry.rounding, roundFlags, 1.5f * geometry.scale);
	}
}

bool OverlayDrawer::IsToolbarAt(POINT screenPoint) const noexcept {
	if (ScalingWindow::Get().Options().Is3DGameMode() && !_is3DInteractiveOverlay) return false;
	if (!_isToolbarVisible || !_presentedToolbarRect || (!_isToolbarPinned && _lastToolbarAlpha <= 0.05f)) return false;
	const auto& dest = ScalingWindow::Get().Renderer().DestRect();
	const float x = float(screenPoint.x - dest.left), y = float(screenPoint.y - dest.top);
	const auto& rect = *_presentedToolbarRect;
	return x >= rect.x && x < rect.z && y >= rect.y && y < rect.w;
}

#ifdef MP_DEBUG_INFO_ON_OVERLAY
static std::string RectToStr(const RECT& rect) noexcept {
	return fmt::format("{},{},{},{} ({}x{})",
		rect.left, rect.top, rect.right, rect.bottom,
		rect.right - rect.left, rect.bottom - rect.top);
}
#endif

static bool ParameterValuesEqual(float left, float right) noexcept {
	return std::abs(left - right) <= 1e-5f;
}

static bool IsEffectParameterDescriptorValid(
	const EffectParameterDesc& parameter
) noexcept {
	if (parameter.name.empty()) {
		return false;
	}

	if (IsChoiceEffectParameter(parameter)) {
		const int defaultValue = std::get<1>(parameter.constant).defaultValue;
		bool hasDefault = false;
		for (size_t i = 0; i < parameter.choices.size(); ++i) {
			const EffectParameterChoice& choice = parameter.choices[i];
			if (choice.label.empty()) return false;
			hasDefault = hasDefault || choice.value == defaultValue;
			for (size_t j = 0; j < i; ++j) {
				if (parameter.choices[j].value == choice.value) return false;
			}
		}
		return hasDefault;
	}

	if (parameter.constant.index() == 0) {
		const EffectConstant<float>& value = std::get<0>(parameter.constant);
		if (!std::isfinite(value.defaultValue) || !std::isfinite(value.minValue) ||
			!std::isfinite(value.maxValue) || !std::isfinite(value.step) ||
			value.minValue > value.maxValue || value.step <= 0.0f ||
			value.defaultValue < value.minValue || value.defaultValue > value.maxValue) {
			return false;
		}
	} else {
		const EffectConstant<int>& value = std::get<1>(parameter.constant);
		if (value.minValue > value.maxValue || value.step <= 0 ||
			value.defaultValue < value.minValue || value.defaultValue > value.maxValue) {
			return false;
		}
	}

	int currentTick = 0;
	int maximumTick = 0;
	return GetEffectParameterTicks(
		parameter,
		parameter.constant.index() == 0
			? std::get<0>(parameter.constant).defaultValue
			: static_cast<float>(std::get<1>(parameter.constant).defaultValue),
		currentTick,
		maximumTick);
}

static RenderSyncMode ResolveOverlaySyncMode(const FrameRefreshSettings& fr) noexcept {
	RenderSyncMode mode = NormalizeRenderSyncMode(static_cast<uint32_t>(fr.syncMode));
	if (fr.vrrEnabled && mode == RenderSyncMode::Default) {
		mode = RenderSyncMode::VRR;
	}
	return mode;
}

void OverlayDrawer::_InitEffectParameterValues() noexcept {
	_oklabEditors.clear();
	_hdrBridgeAdvancedExpanded.clear();
	const ScalingOptions& options = ScalingWindow::Get().Options();
	_effectParametersSaveState = options.parameterSession->saveState;
	_effectParametersRevision = options.parameterSession->saveRevision;
	const std::vector<const EffectDesc*>& descriptions =
		ScalingWindow::Get().Renderer().ActiveEffectDescs();
	const size_t effectCount = std::min(options.effects.size(), descriptions.size());
	if (descriptions.size() < options.effects.size()) {
		Logger::Get().Error(fmt::format(
			"Overlay parameter initialization is missing {} active effect description(s)",
			options.effects.size() - descriptions.size()));
	} else if (descriptions.size() > options.effects.size() + 1) {
		Logger::Get().Warn(fmt::format(
			"Overlay parameter initialization found {} unexpected appended effect(s)",
			descriptions.size() - options.effects.size()));
	}

	_localizedEffectParameters.clear();
	_localizedEffectParameters.resize(effectCount);
	_startupEffectParameterValues.clear();
	_startupEffectParameterValues.resize(effectCount);
	for (size_t effectIdx = 0; effectIdx < effectCount; ++effectIdx) {
		const EffectDesc& description = *descriptions[effectIdx];
		_localizedEffectParameters[effectIdx] = description.params;
		EffectParameterLocalization::Localize(options.effects[effectIdx].name,
			_localizedEffectParameters[effectIdx]);
		std::vector<float>& values = _startupEffectParameterValues[effectIdx];
		values.reserve(description.params.size());
		for (const EffectParameterDesc& parameter : description.params) {
			float value = parameter.constant.index() == 0
				? std::get<0>(parameter.constant).defaultValue
				: static_cast<float>(std::get<1>(parameter.constant).defaultValue);
			if (description.name == "Color\\SDR_to_HDR" && parameter.name == "nativeWhiteNits")
				value = NativeHdrWhiteValue(options.effects[effectIdx].parameters, std::string("nativeWhiteNits"), std::string("whiteNits"), std::string("exposure"));
			if (auto it = options.effects[effectIdx].parameters.find(parameter.name);
				it != options.effects[effectIdx].parameters.end()) {
				value = it->second;
			}
			if (description.name == NVIDIA_VFX_VSR_ID && parameter.name == "strength") {
				const auto catIt = options.effects[effectIdx].parameters.find("category");
				const int cat = NvidiaVfxCategory(catIt == options.effects[effectIdx].parameters.end() ? 0.f : catIt->second);
				value = float(NvidiaVfxTier(cat, value));
			}
			const bool preserveChoice = description.name == "DLSSNR\\DLSSNR_AI_Filter" &&
				(IsDLSSNRPerformanceParameter(parameter.name) || parameter.name == "antiFlicker" || parameter.name == "modelPreset");
			values.push_back(preserveChoice ? value : NormalizeEffectParameterValue(parameter, value));
		}
	}
	_appliedEffectParameterValues = _startupEffectParameterValues;
	_draftEffectParameterValues = _startupEffectParameterValues;
	_submittedEffectParameterValues = _startupEffectParameterValues;
	_submittedEffectOptions = options.effects;
	_startupEffectOptions = options.effects;
	_startupPerformance = SessionPerformanceSettings{
		.frameRefresh = options.frameRefresh,
		.rtssContentSync = options.rtssContentSync,
		.gpuPriority = options.gpuPriority,
		.cpuPriority = options.cpuPriority,
		.publicationBufferMode = options.publicationBufferMode,
		.duplicateFrameDetectionMode = options.duplicateFrameDetectionMode
	};
	_appliedPerformance = _startupPerformance;
	_draftPerformance = _startupPerformance;
	_submittedPerformance = _startupPerformance;
	_effectParametersInitialized = true;
}


void OverlayDrawer::_SyncEffectParameterValues() noexcept {
	const auto& session = ScalingWindow::Get().Options().parameterSession;
	if (!session || !session->ReadIfChanged(_parameterSessionSnapshot)) return;
	_appliedPerformance = _parameterSessionSnapshot.appliedPerformance;
	const auto& desiredPerf = _parameterSessionSnapshot.desiredPerformance;
	const auto& refresh = desiredPerf.frameRefresh;
	// Bring only external changes into the draft. Unsubmitted local edits to
	// other fields remain available for the transactional save below.
	auto sync = [](auto& draft, auto& submitted, const auto& desired) {
		if (desired != submitted) draft = submitted = desired;
	};
	sync(_draftPerformance.frameRefresh.contentMode, _submittedPerformance.frameRefresh.contentMode, refresh.contentMode);
	sync(_draftPerformance.frameRefresh.contentRate, _submittedPerformance.frameRefresh.contentRate, refresh.contentRate);
	sync(_draftPerformance.frameRefresh.pacing, _submittedPerformance.frameRefresh.pacing, refresh.pacing);
	sync(_draftPerformance.frameRefresh.cursorMode, _submittedPerformance.frameRefresh.cursorMode, refresh.cursorMode);
	sync(_draftPerformance.frameRefresh.cursorSupplement, _submittedPerformance.frameRefresh.cursorSupplement, refresh.cursorSupplement);
	sync(_draftPerformance.frameRefresh.cursorRate, _submittedPerformance.frameRefresh.cursorRate, refresh.cursorRate);
	sync(_draftPerformance.frameRefresh.idleEnabled, _submittedPerformance.frameRefresh.idleEnabled, refresh.idleEnabled);
	sync(_draftPerformance.frameRefresh.idleRate, _submittedPerformance.frameRefresh.idleRate, refresh.idleRate);
	sync(_draftPerformance.frameRefresh.vrrEnabled, _submittedPerformance.frameRefresh.vrrEnabled, refresh.vrrEnabled);
	sync(_draftPerformance.frameRefresh.syncMode, _submittedPerformance.frameRefresh.syncMode, refresh.syncMode);
	sync(_draftPerformance.frameRefresh.targetFrameQueue, _submittedPerformance.frameRefresh.targetFrameQueue, refresh.targetFrameQueue);
	sync(_draftPerformance.frameRefresh.legacyContentLimit, _submittedPerformance.frameRefresh.legacyContentLimit, refresh.legacyContentLimit);
	sync(_draftPerformance.frameRefresh.legacySourceTarget, _submittedPerformance.frameRefresh.legacySourceTarget, refresh.legacySourceTarget);
	sync(_draftPerformance.frameRefresh.legacyLimiterOnly, _submittedPerformance.frameRefresh.legacyLimiterOnly, refresh.legacyLimiterOnly);
	sync(_draftPerformance.frameRefresh.legacyResponsiveMinimum, _submittedPerformance.frameRefresh.legacyResponsiveMinimum, refresh.legacyResponsiveMinimum);
	sync(_draftPerformance.rtssContentSync, _submittedPerformance.rtssContentSync, desiredPerf.rtssContentSync);
	sync(_draftPerformance.gpuPriority, _submittedPerformance.gpuPriority, desiredPerf.gpuPriority);
	sync(_draftPerformance.cpuPriority, _submittedPerformance.cpuPriority, desiredPerf.cpuPriority);
	sync(_draftPerformance.publicationBufferMode, _submittedPerformance.publicationBufferMode, desiredPerf.publicationBufferMode);
	sync(_draftPerformance.duplicateFrameDetectionMode, _submittedPerformance.duplicateFrameDetectionMode, desiredPerf.duplicateFrameDetectionMode);
	const auto& descriptions = ScalingWindow::Get().Renderer().ActiveEffectDescs();
	for (size_t i = 0; i < _draftEffectParameterValues.size(); ++i) {
		if (i >= _parameterSessionSnapshot.applied.size() ||
			i >= _parameterSessionSnapshot.desired.size()) break;
		const auto& desired = _parameterSessionSnapshot.desired[i];
		const auto& applied = _parameterSessionSnapshot.applied[i];
		for (size_t j = 0; j < descriptions[i]->params.size(); ++j) {
			const auto& parameter = descriptions[i]->params[j];
			float fallback = parameter.constant.index() == 0 ?
				std::get<0>(parameter.constant).defaultValue : float(std::get<1>(parameter.constant).defaultValue);
			auto value = [&](const EffectOption& option) {
				if (option.name == "Color\\SDR_to_HDR" && parameter.name == "nativeWhiteNits")
					return NormalizeEffectParameterValue(parameter, NativeHdrWhiteValue(option.parameters, std::string("nativeWhiteNits"), std::string("whiteNits"), std::string("exposure")));
				const auto it = option.parameters.find(parameter.name);
				float stored = it == option.parameters.end() ? fallback : it->second;
				if (option.name == NVIDIA_VFX_VSR_ID && parameter.name == "strength") {
					const auto catIt = option.parameters.find("category");
					const int cat = NvidiaVfxCategory(catIt == option.parameters.end() ? 0.f : catIt->second);
					stored = float(NvidiaVfxTier(cat, stored));
				}
				const bool preserveChoice = option.name == "DLSSNR\\DLSSNR_AI_Filter" &&
					(IsDLSSNRPerformanceParameter(parameter.name) || parameter.name == "antiFlicker" || parameter.name == "modelPreset");
				return preserveChoice ? stored : NormalizeEffectParameterValue(parameter, stored);
			};
			_appliedEffectParameterValues[i][j] = value(applied);
			const float target = value(desired);
			if (!ParameterValuesEqual(target, _submittedEffectParameterValues[i][j])) {
				_draftEffectParameterValues[i][j] = target;
				_submittedEffectParameterValues[i][j] = target;
			}
		}
	}
	_submittedEffectOptions = _parameterSessionSnapshot.desired;
}

std::vector<EffectOption> OverlayDrawer::_BuildDraftEffectOptions(bool restoreStartupSizing) const noexcept {
	std::vector<EffectOption> effects = _submittedEffectOptions;
	const std::vector<const EffectDesc*>& descriptions =
		ScalingWindow::Get().Renderer().ActiveEffectDescs();
	for (size_t effectIdx = 0;
		effectIdx < _draftEffectParameterValues.size() &&
			effectIdx < effects.size() && effectIdx < descriptions.size();
		++effectIdx) {
		const EffectDesc& description = *descriptions[effectIdx];
		if (effects[effectIdx].name == NVIDIA_VFX_VSR_ID) {
			for (size_t p = 0; p < description.params.size(); ++p)
				if (description.params[p].name == "category")
					ChangeNvidiaVfxVsrCategory(effects[effectIdx], NvidiaVfxCategory(_draftEffectParameterValues[effectIdx][p]));
			if (restoreStartupSizing && effectIdx < _startupEffectOptions.size()) {
				effects[effectIdx].scalingType = _startupEffectOptions[effectIdx].scalingType;
				effects[effectIdx].scale = _startupEffectOptions[effectIdx].scale;
			}
		}
		for (size_t parameterIdx = 0;
			parameterIdx < description.params.size() &&
				parameterIdx < _draftEffectParameterValues[effectIdx].size();
			++parameterIdx) {
			// Category restoration may replace the tier even when it equals the
			// last submitted value. Always apply the complete visible VSR draft.
			if (effects[effectIdx].name != NVIDIA_VFX_VSR_ID &&
				ParameterValuesEqual(_draftEffectParameterValues[effectIdx][parameterIdx],
					_submittedEffectParameterValues[effectIdx][parameterIdx])) continue;
			effects[effectIdx].parameters[description.params[parameterIdx].name] =
				_draftEffectParameterValues[effectIdx][parameterIdx];
		}
		if (effects[effectIdx].name == NVIDIA_VFX_VSR_ID) {
			const auto catIt = effects[effectIdx].parameters.find("category");
			const int cat = NvidiaVfxCategory(catIt == effects[effectIdx].parameters.end() ? 0.f : catIt->second);
			const auto strIt = effects[effectIdx].parameters.find("strength");
			const float str = strIt == effects[effectIdx].parameters.end() ? 1.f : strIt->second;
			effects[effectIdx].parameters["strength"] = float(NvidiaVfxTier(cat, str));
		}
	}
	return effects;
}

bool OverlayDrawer::_RequestEffectParameters(EffectParametersRequestKind kind, bool restoreStartupSizing) noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();
	const uint64_t revision = ++options.parameterSession->saveRevision;
	_effectParametersRevision = revision;
	try {
		auto effects = _BuildDraftEffectOptions(restoreStartupSizing);
		EffectParametersRequest request{
			.kind = kind,
			.effects = effects,
			.previousEffects = _submittedEffectOptions,
			.frameRefresh = _draftPerformance.frameRefresh,
			.previousFrameRefresh = _submittedPerformance.frameRefresh,
			.rtssContentSync = _draftPerformance.rtssContentSync,
			.previousRtssContentSync = _submittedPerformance.rtssContentSync,
			.hasPerformanceFields = true,
			.gpuPriority = _draftPerformance.gpuPriority,
			.previousGpuPriority = _submittedPerformance.gpuPriority,
			.cpuPriority = _draftPerformance.cpuPriority,
			.previousCpuPriority = _submittedPerformance.cpuPriority,
			.publicationBufferMode = _draftPerformance.publicationBufferMode,
			.previousPublicationBufferMode = _submittedPerformance.publicationBufferMode,
			.duplicateFrameDetectionMode = _draftPerformance.duplicateFrameDetectionMode,
			.previousDuplicateFrameDetectionMode = _submittedPerformance.duplicateFrameDetectionMode,
			.overlayState = kind == EffectParametersRequestKind::SaveAndRestart
				? std::optional<OverlaySessionState>(CaptureSessionState())
				: std::nullopt,
			.saveState = _effectParametersSaveState,
			.revision = revision,
			.hwndSource = ScalingWindow::Get().SrcTracker().Handle(),
			.hwndScaling = ScalingWindow::Get().Handle(),
			.scalingRunId = ScalingWindow::RunId()
		};
		if (options.requestEffectParameters &&
			options.requestEffectParameters(options, std::move(request))) {
			options.parameterSession->Desired(effects);
			options.parameterSession->DesiredPerformance(_draftPerformance);
			_submittedPerformance = _draftPerformance;
			_submittedEffectOptions = std::move(effects);
			_submittedEffectParameterValues = _draftEffectParameterValues;
			return true;
		}
	} catch (...) {
		Logger::Get().Error("Unable to submit effect parameter snapshot");
	}
	_effectParametersSaveState->Complete(revision, EffectParametersSaveError::WriteFailed);
	return false;
}

static bool DrawEffectParameterSlider(const char* label, const EffectParameterDesc& parameter,
	float& value, int& currentTick, int maximumTick, const char* displayValue) noexcept {
	const ImGuiID id = ImGui::GetID(label);
	const ImVec2 position = ImGui::GetCursorScreenPos();
	const ImVec2 end(position.x + ImGui::CalcItemWidth(), position.y + ImGui::GetFrameHeight());
	const bool textInput = ImGui::TempInputIsActive(id) ||
		(ImGui::GetIO().KeyCtrl && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
			ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(position, end));
	if (textInput) {
		// The slider's integer is a STEP index, not the parameter's value. Use
		// actual units for text input, then let the caller normalize to the grid.
		const float minimum = GetEffectParameterValueFromTick(parameter, 0, maximumTick);
		const float maximum = GetEffectParameterValueFromTick(parameter, maximumTick, maximumTick);
		const std::string format = "%." + std::to_string(GetEffectParameterDisplayPrecision(parameter)) + "f";
		return ImGui::SliderFloat(label, &value, minimum, maximum, format.c_str(),
			ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat);
	}
	const float previous = value;
	bool changed = ImGui::SliderInt(label, &currentTick, 0, maximumTick,
		displayValue, ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput);
	if (changed) value = GetEffectParameterValueFromTick(parameter, currentTick, maximumTick);
	if (parameter.inputStep > 0) {
		const bool up = ImGui::IsItemFocused() && (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_UpArrow));
		const bool down = ImGui::IsItemFocused() && (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_DownArrow));
		if (up || down) {
			value = StepEffectParameter(parameter, previous, up, ImGui::GetIO().KeyShift);
			changed = value != previous;
		}
	}
	return changed;
}

// Ctrl+wheel belongs to this panel, including over its sliders. ImGui's normal
// wheel path already reserves Ctrl, so it must not also reach a control/menu.
static bool UpdateEffectParameterZoom(float& zoom, bool hovered) noexcept {
	auto& io = ImGui::GetIO();
	if (!hovered || !io.KeyCtrl || io.MouseWheel == 0 || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) return false;
	const float previous = zoom;
	zoom = std::clamp(std::round((zoom + io.MouseWheel * .1f) * 20.f) / 20.f, .75f, 1.6f);
	io.MouseWheel = io.MouseWheelH = 0;
	return zoom != previous;
}

static float StepOverlayZoom(float zoom, float delta) noexcept {
	return std::clamp(std::round((zoom + delta) * 20.0f) / 20.0f, 0.75f, 1.60f);
}

static std::string ConciseEffectTabName(std::string_view effectName, std::string_view displayName) {
	if (effectName == OKLab::EffectId) return "OKLab";
	if (effectName == "DLSSNR\\DLSSNR_AI_Filter") return "DLSS NR";
	return std::string(displayName);
}

bool OverlayDrawer::_DrawEffectParameters([[maybe_unused]] int& itemId) noexcept {
	const ImGuiIO& resetInput = ImGui::GetIO();
	_parameterResetGesture.Move(resetInput.MousePos.x, resetInput.MousePos.y, 4.0f * _dpiScale);
	if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
		_parameterResetGesture.Release(_imguiImpl.LeftReleaseWasDrag());
	}
	bool resetPressClaimed = false;
	Renderer& renderer = ScalingWindow::Get().Renderer();
	const std::vector<const EffectDesc*>& descriptions = renderer.ActiveEffectDescs();
	const auto& runtimeInfos = renderer.EffectParameterRuntimeInfos();
	const auto nrSnapshot = ScalingWindow::Get().Options().dlssNrSession->Read();
	_lastDlssNrRevision = nrSnapshot.revision;
	if (!_effectParametersInitialized) {
		_InitEffectParameterValues();
	}
	_SyncEffectParameterValues();

	const size_t configuredEffectCount = std::min(
		ScalingWindow::Get().Options().effects.size(), descriptions.size());
	auto frameSyncChangeCount = [&]() noexcept -> uint32_t {
		uint32_t count = 0;
		const bool draftCustom = _draftPerformance.frameRefresh.contentMode == ContentFrameRateMode::Custom;
		const bool appliedCustom = _appliedPerformance.frameRefresh.contentMode == ContentFrameRateMode::Custom;
		if (draftCustom != appliedCustom) ++count;
		if (draftCustom &&
			(std::abs(_draftPerformance.frameRefresh.contentRate - _appliedPerformance.frameRefresh.contentRate) > 1e-4f ||
			 _draftPerformance.frameRefresh.legacyLimiterOnly != _appliedPerformance.frameRefresh.legacyLimiterOnly)) {
			++count;
		}
		if (draftCustom && _draftPerformance.frameRefresh.pacing != _appliedPerformance.frameRefresh.pacing) {
			++count;
		}
		if (_draftPerformance.rtssContentSync != _appliedPerformance.rtssContentSync) ++count;
		if (ResolveOverlaySyncMode(_draftPerformance.frameRefresh) !=
			ResolveOverlaySyncMode(_appliedPerformance.frameRefresh)) {
			++count;
		}
		if (NormalizeTargetFrameQueue(_draftPerformance.frameRefresh.targetFrameQueue) !=
			NormalizeTargetFrameQueue(_appliedPerformance.frameRefresh.targetFrameQueue)) {
			++count;
		}
		if (_draftPerformance.duplicateFrameDetectionMode != _appliedPerformance.duplicateFrameDetectionMode) ++count;
		if (!renderer.HasSoftwareFrameGenerator() &&
			_draftPerformance.publicationBufferMode != _appliedPerformance.publicationBufferMode) {
			++count;
		}
		if (_draftPerformance.gpuPriority != _appliedPerformance.gpuPriority) ++count;
		if (_draftPerformance.cpuPriority != _appliedPerformance.cpuPriority) ++count;
		if (_parameterSessionSnapshot.refreshPolicyChanged) ++count;
		return count;
	};
	auto countRestartChanges = [&]() noexcept -> uint32_t {
		uint32_t count = frameSyncChangeCount();
		for (size_t effectIdx = 0; effectIdx < configuredEffectCount; ++effectIdx) {
			for (size_t parameterIdx = 0;
				parameterIdx < _draftEffectParameterValues[effectIdx].size();
				++parameterIdx) {
				const bool changed = !ParameterValuesEqual(
					_draftEffectParameterValues[effectIdx][parameterIdx],
					_appliedEffectParameterValues[effectIdx][parameterIdx]);
				if (changed && effectIdx < runtimeInfos.size() &&
					parameterIdx < runtimeInfos[effectIdx].size() &&
					runtimeInfos[effectIdx][parameterIdx].applyMode ==
						EffectParameterApplyMode::RestartRequired) {
					++count;
				}
			}
		}
		return count;
	};
	auto effectHasPendingRestart = [&](size_t effectIdx) noexcept -> bool {
		if (effectIdx >= configuredEffectCount) return false;
		for (size_t p = 0; p < _draftEffectParameterValues[effectIdx].size(); ++p) {
			if (effectIdx < runtimeInfos.size() && p < runtimeInfos[effectIdx].size() &&
				runtimeInfos[effectIdx][p].applyMode == EffectParameterApplyMode::RestartRequired &&
				!ParameterValuesEqual(_draftEffectParameterValues[effectIdx][p], _appliedEffectParameterValues[effectIdx][p])) {
				return true;
			}
		}
		return false;
	};
	uint32_t restartChangeCount = countRestartChanges();

	const ImGuiViewport* parameterViewport = ImGui::GetMainViewport();
	const ImVec2 displaySize = parameterViewport->WorkSize;
	const ImVec2 viewportOrigin = parameterViewport->WorkPos;
	const float viewportMargin = 16.0f * _dpiScale;
	const ImVec2 maxWindowSize{
		std::max(1.0f, displaySize.x - viewportMargin),
		std::max(1.0f, displaySize.y - viewportMargin)
	};
	const ImVec2 minWindowSize{
		std::min(EFFECT_PARAMETERS_MIN_WIDTH * _dpiScale, maxWindowSize.x),
		std::min(EFFECT_PARAMETERS_MIN_HEIGHT * _dpiScale, maxWindowSize.y)
	};
	ImGui::SetNextWindowSizeConstraints(minWindowSize, maxWindowSize);
	OverlayWindowOption& windowOption = _overlayOptions->windows.at(EFFECT_PARAMETERS_WINDOW_ID);
	windowOption.zoom = std::clamp(windowOption.zoom, 0.75f, 1.60f);
	const bool restoreLayout = !_effectParametersWindowLayoutInitialized ||
		_effectParametersViewport.x != displaySize.x || _effectParametersViewport.y != displaySize.y ||
		_effectParametersViewportOrigin.x != viewportOrigin.x || _effectParametersViewportOrigin.y != viewportOrigin.y;
	if (restoreLayout) {
		const auto rect = RestoreEffectParametersWindow(
			windowOption, displaySize.x, displaySize.y, _dpiScale);
		ImGui::SetNextWindowSize({ rect.width, rect.height });
		ImGui::SetNextWindowPos({ rect.x + viewportOrigin.x, rect.y + viewportOrigin.y });
		_effectParametersWindowLayoutInitialized = true;
		_effectParametersViewport = displaySize;
		_effectParametersViewportOrigin = viewportOrigin;
	}

	const std::string title = !_parameterFocusSwitchingEnabled
		? StrHelper::Concat(_GetResourceString(L"Overlay_EffectParameters"), "##", EFFECT_PARAMETERS_WINDOW_ID)
		: StrHelper::Concat(
		_GetResourceString(L"Overlay_EffectParameters"),
		" - ", _GetResourceString(IsEditingParameters() ? L"Overlay_Parameters_Edit" : L"Overlay_Parameters_Preview"),
		"###", EFFECT_PARAMETERS_WINDOW_ID);
	ImGuiWindow* previousWindow = ImGui::FindWindowByName(title.c_str());
	ImGuiWindow* hoveredWindow = ImGui::GetCurrentContext()->HoveredWindow;
	const bool zoomChanged = UpdateEffectParameterZoom(windowOption.zoom,
		(!_parameterFocusSwitchingEnabled || IsEditingParameters()) && previousWindow && hoveredWindow &&
		hoveredWindow->RootWindow == previousWindow);
	if (zoomChanged) {
		_effectParametersWindowLayoutDirty = true;
	}
	const float parameterScale = _dpiScale * windowOption.zoom;
	const ImGuiStyle previousStyle = ImGui::GetStyle();
	ImGui::GetStyle().ScaleAllSizes(windowOption.zoom);
	ImGui::GetStyle().MouseCursorScale = previousStyle.MouseCursorScale;
	auto restoreStyle = wil::scope_exit([&] { ImGui::GetStyle() = previousStyle; });
	const bool editingActive = IsEditingParameters();
	ImGui::PushStyleColor(
		ImGuiCol_ResizeGrip, ImVec4(0.55f, 0.55f, 0.55f, 0.28f));
	ImGui::PushStyleColor(
		ImGuiCol_ResizeGripHovered, ImVec4(0.35f, 0.67f, 0.95f, 0.72f));
	ImGui::PushStyleColor(
		ImGuiCol_ResizeGripActive, ImVec4(0.35f, 0.67f, 0.95f, 1.0f));
	ImGui::PushStyleColor(
		ImGuiCol_Border,
		_parameterFocusSwitchingEnabled
			? (editingActive ? ImVec4(0.298f, 0.761f, 1.000f, 0.95f) : ImVec4(1.0f, 1.0f, 1.0f, 0.16f))
			: ImVec4(1.0f, 1.0f, 1.0f, 0.14f));
	ImGui::PushStyleVar(
		ImGuiStyleVar_WindowBorderSize,
		(_parameterFocusSwitchingEnabled && editingActive ? 2.0f : 1.0f) * parameterScale);
	ImGui::SetNextWindowBgAlpha(_isHdrOverlay ? 1.0f : _parameterPanelOpacity);
	const bool expanded = ImGui::Begin(title.c_str(), &_isEffectParametersVisible,
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
		((!_parameterFocusSwitchingEnabled || editingActive) ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize));
	ImGui::SetWindowFontScale(windowOption.zoom);
	ImGuiWindow* window = ImGui::GetCurrentWindow();
	if (editingActive && window->TitleBarRect().Contains(ImGui::GetIO().MousePos)) {
		const auto& shortcut = ScalingWindow::Get().Options().toolbarShortcutLabels.parameters;
		const std::string hint = shortcut.empty() ?
			_GetResourceString(L"Overlay_Parameters_InputHintWithoutShortcut") :
			StrHelper::Concat(_GetResourceString(L"Overlay_Parameters_InputHint"), " ", shortcut);
		_imguiImpl.Tooltip(hint.c_str(), parameterScale);
	}
	const OverlayWindowRect rect{
		std::clamp(window->Pos.x, viewportOrigin.x, viewportOrigin.x + std::max(0.0f, displaySize.x - window->Size.x)),
		std::clamp(window->Pos.y, viewportOrigin.y, viewportOrigin.y + std::max(0.0f, displaySize.y - window->Size.y)),
		window->SizeFull.x, window->SizeFull.y
	};
	ImGui::SetWindowPos(window, { rect.x, rect.y });
	if (!restoreLayout && !_imguiImpl.FrameInputCanceled() &&
		(ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseReleased(ImGuiMouseButton_Left))) {
		const auto& previous = _effectParametersWindowRect;
		const bool moved = rect.x != previous.x || rect.y != previous.y;
		const bool resizedX = rect.width != previous.width;
		const bool resizedY = rect.height != previous.height;
		if (moved || resizedX || resizedY) {
			RememberOverlayWindowPosition(windowOption,
				{rect.x - viewportOrigin.x, rect.y - viewportOrigin.y, rect.width, rect.height},
				displaySize.x, displaySize.y, _dpiScale);
			if (resizedX) windowOption.width = rect.width / _dpiScale;
			if (resizedY) windowOption.height = rect.height / _dpiScale;
			_effectParametersWindowLayoutDirty = true;
		}
	}
	_effectParametersWindowRect = rect;
	if (!expanded) {
		if (_parameterFocusSwitchingEnabled && editingActive) {
			_SetParameterPanelState(ParameterPanelState::Preview, true, "collapse");
		}
		ImGui::End();
		ImGui::PopStyleVar();
		ImGui::PopStyleColor(4);
		_parameterResetGesture.Clear();
		return false;
	}

	bool needRedraw = zoomChanged;
	const ImGuiStyle& style = ImGui::GetStyle();
	bool openParamSettings = false;

	// Single-row compact top utility bar matching Profiler's header geometry:
	// [Mode status / Header] ... [Preview] [Settings Gear]
	{
		const float topRowStartX = ImGui::GetCursorPosX();
		const float topRowAvailW = ImGui::GetContentRegionAvail().x;
		const float gearBtnSize = std::ceil(ImGui::GetFrameHeight());
		const float rightEdge = topRowStartX + topRowAvailW;
		if (_parameterFocusSwitchingEnabled) {
			const std::string& previewBtnText = _GetResourceString(L"Overlay_Parameters_PreviewButton");
			const float previewBtnW = editingActive
				? (ImGui::CalcTextSize(previewBtnText.c_str()).x + style.FramePadding.x * 2.0f + style.ItemSpacing.x)
				: 0.0f;
			const float rightClusterW = previewBtnW + gearBtnSize + style.ItemSpacing.x;
			const float textWrapW = std::max(40.0f * parameterScale, topRowAvailW - rightClusterW);
			ImGui::AlignTextToFramePadding();
			ImGui::PushTextWrapPos(topRowStartX + textWrapW);
			ImGui::TextColored(
				editingActive ? ImVec4(0.30f, 0.76f, 1.0f, 1.0f) : ImVec4(0.76f, 0.78f, 0.82f, 1.0f),
				"%s",
				_GetResourceString(editingActive ? L"Overlay_Parameters_EditBanner" : L"Overlay_Parameters_PreviewBanner").c_str());
			ImGui::PopTextWrapPos();
			if (editingActive) {
				ImGui::SameLine(0.0f, 0.0f);
				ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), rightEdge - gearBtnSize - previewBtnW));
				if (ImGui::SmallButton((previewBtnText + "##switchPreview").c_str())) {
					_SetParameterPanelState(ParameterPanelState::Preview, true, "banner button");
					needRedraw = true;
				}
			}
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), rightEdge - gearBtnSize));
		} else {
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", _GetResourceString(L"Overlay_Toolbar_EffectParameters").c_str());
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), rightEdge - gearBtnSize));
		}
		if (_DrawSettingsGearButton("##paramSettingsBtn", parameterScale)) {
			openParamSettings = true;
		}
	}
	if (openParamSettings) {
		ImGui::OpenPopup("##paramSettingsPopup");
	}
	if (ImGui::BeginPopup("##paramSettingsPopup")) {
		ImGui::TextDisabled("%s", _GetResourceString(L"Overlay_Profiler_Zoom").c_str());
		ImGui::SameLine();
		const std::string zoomText = fmt::format("{}%", int(std::lround(windowOption.zoom * 100.0f)));
		const float pmBtnW = 24.0f * parameterScale;
		if (ImGui::Button("-##zoomOut", ImVec2(pmBtnW, 0.0f))) {
			windowOption.zoom = StepOverlayZoom(windowOption.zoom, -0.1f);
			_effectParametersWindowLayoutDirty = true;
			needRedraw = true;
		}
		ImGui::SameLine();
		ImGui::PushFont(_fontMonoNumbers);
		if (ImGui::Button((zoomText + "##zoomReset").c_str())) {
			windowOption.zoom = 1.0f;
			_effectParametersWindowLayoutDirty = true;
			needRedraw = true;
		}
		ImGui::PopFont();
		ImGui::SameLine();
		if (ImGui::Button("+##zoomIn", ImVec2(pmBtnW, 0.0f))) {
			windowOption.zoom = StepOverlayZoom(windowOption.zoom, 0.1f);
			_effectParametersWindowLayoutDirty = true;
			needRedraw = true;
		}
		ImGui::BeginDisabled(_isHdrOverlay);
		ImGui::SetNextItemWidth(190.0f * parameterScale);
		int opStep = std::clamp(int(std::lround(_parameterPanelOpacity * 20.0f)), 8, 20);
		const std::string opFmt = fmt::format("{}: {}%%", _GetResourceString(L"Overlay_Panel_Opacity"), opStep * 5);
		if (ImGui::SliderInt("##paramOpacity", &opStep, 8, 20, opFmt.c_str(),
			ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
			_parameterPanelOpacity = float(opStep * 5) / 100.0f;
			_overlayOptions->parameterPanelOpacity = _parameterPanelOpacity;
			_effectParametersWindowLayoutDirty = true;
			needRedraw = true;
		}
		ImGui::EndDisabled();
		if (_isHdrOverlay && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
			_imguiImpl.Tooltip(_GetResourceString(L"Overlay_Panel_OpacityHdrHint").c_str(), parameterScale);
		}
		ImGui::EndPopup();
	}
	ImGui::Separator();

	if (_parameterFocusFailed) ImGui::TextWrapped("%s", _GetResourceString(L"Overlay_Parameters_FocusFailed").c_str());

	if (!renderer.MotionConfigurationNotice().empty()) {
		ImGui::TextWrapped("%s", StrHelper::UTF16ToUTF8(renderer.MotionConfigurationNotice()).c_str());
		ImGui::Separator();
	}

	{
		const ScalingOptions& liveOpts = ScalingWindow::Get().Options();
		if (!liveOpts.availableScalingModes.empty() && liveOpts.requestSwitchScalingMode) {
			ImGui::Dummy({ 0.0f, 2.0f * parameterScale });
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", _GetResourceString(L"Home_CaptureSource_EffectGroup").c_str());
			ImGui::SameLine();
			ImGui::SetNextItemWidth(-FLT_MIN);
			const std::string currentModeUtf8 = StrHelper::UTF16ToUTF8(liveOpts.scalingModeName);
			ImGui::BeginDisabled(_scalingModeSwitchPending);
			if (ImGui::BeginCombo("##liveScalingMode", currentModeUtf8.c_str(), ImGuiComboFlags_HeightLarge)) {
				const float lineH = ImGui::GetTextLineHeight();
				const float subScale = 0.86f;
				const float subLineH = lineH * subScale;
				const float padY = 4.0f * parameterScale;
				const float padX = 6.0f * parameterScale;
				const ImU32 primaryCol = ImGui::GetColorU32(ImGuiCol_Text);
				const ImU32 disabledCol = ImGui::GetColorU32(ImGuiCol_TextDisabled);
				for (const LiveScalingModeOption& opt : liveOpts.availableScalingModes) {
					const bool isSelected = (opt.index == liveOpts.scalingModeIdx && opt.name == liveOpts.scalingModeName);
					const std::string nameUtf8 = StrHelper::UTF16ToUTF8(opt.name);
					const std::string subUtf8 = StrHelper::UTF16ToUTF8(opt.valid ? opt.effectChain : opt.disabledReason);
					const float itemH = subUtf8.empty()
						? (lineH + padY * 2.0f)
						: (lineH + subLineH + padY * 2.0f + 2.0f * parameterScale);
					ImGui::PushID(static_cast<int>(opt.index));
					if (!opt.valid) ImGui::BeginDisabled(true);
					const bool clicked = ImGui::Selectable("##modeRow", isSelected,
						ImGuiSelectableFlags_SpanAvailWidth, ImVec2(0.0f, itemH));
					const ImVec2 itemMin = ImGui::GetItemRectMin();
					const ImVec2 itemMax = ImGui::GetItemRectMax();
					const ImVec4 clipRect(itemMin.x + padX, itemMin.y, itemMax.x - padX, itemMax.y);
					ImDrawList* dl = ImGui::GetWindowDrawList();
					dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
						ImVec2(itemMin.x + padX, itemMin.y + padY),
						opt.valid ? primaryCol : disabledCol,
						nameUtf8.c_str(), nullptr, 0.0f, &clipRect);
					if (!subUtf8.empty()) {
						dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * subScale,
							ImVec2(itemMin.x + padX, itemMin.y + padY + lineH + 2.0f * parameterScale),
							disabledCol,
							subUtf8.c_str(), nullptr, 0.0f, &clipRect);
					}
					if (!opt.valid) ImGui::EndDisabled();
					if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !subUtf8.empty()) {
						_imguiImpl.Tooltip(subUtf8.c_str(), parameterScale);
					}
					if (clicked && opt.valid && !isSelected && !_scalingModeSwitchPending) {
						if (_draftEffectParameterValues != _submittedEffectParameterValues ||
							_draftPerformance != _submittedPerformance) {
							_RequestEffectParameters(EffectParametersRequestKind::AutoSave, false);
						}
						OverlaySessionState state = CaptureSessionState();
						state.effectParametersVisible = true;
						if (state.parameterPanelState == ParameterPanelState::Closed) {
							state.parameterPanelState = ParameterPanelState::Preview;
						}
						state.activeParameterTab.clear();
						state.hasOklabState = false;
						state.hasDlssnrState = false;
						SwitchScalingModeRequest req{
							.hwndSource = ScalingWindow::Get().IsMonitorCapture()
								? nullptr : ScalingWindow::Get().SrcTracker().Handle(),
							.hwndScaling = ScalingWindow::Get().Handle(),
							.scalingRunId = ScalingWindow::RunId(),
							.targetScalingModeIdx = opt.index,
							.targetScalingModeName = opt.name,
							.overlayState = std::move(state)
						};
						if (liveOpts.requestSwitchScalingMode(liveOpts, std::move(req))) {
							_scalingModeSwitchPending = true;
							needRedraw = true;
						}
					}
					ImGui::PopID();
				}
				ImGui::EndCombo();
			}
			ImGui::EndDisabled();
		}
	}

	// Preserve pipeline order for effect tabs, disambiguate duplicate names.
	std::vector<size_t> orderedEffects;
	orderedEffects.reserve(configuredEffectCount);
	std::map<std::string, int> displayNameCounts;
	for (size_t i = 0; i < configuredEffectCount; ++i) {
		if (!descriptions[i]->params.empty()) {
			orderedEffects.push_back(i);
			++displayNameCounts[std::string(GetEffectDisplayName(*descriptions[i]))];
		}
	}
	std::map<std::string, int> displayNameSeen;

	// Full-width Tab Bar placed slightly below the top utility bar with zero right-edge truncation
	ImGui::Dummy({ 0.0f, 3.0f * parameterScale });
	std::optional<size_t> selectedEffectIdx;
	bool selectedFrameRefresh = false;
	if (ImGui::BeginTabBar("##effectParamTabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
		for (const size_t effectIdx : orderedEffects) {
			const EffectDesc& description = *descriptions[effectIdx];
			const std::string fullName(GetEffectDisplayName(description));
			const int totalOfKind = displayNameCounts[fullName];
			const int ordinal = ++displayNameSeen[fullName];
			std::string tabText = ConciseEffectTabName(description.name, fullName);
			if (totalOfKind > 1) tabText += " #" + std::to_string(ordinal);
			if (effectHasPendingRestart(effectIdx)) tabText += " \xE2\x97\x8F";
			const std::string tabId = "fx_" + std::to_string(effectIdx) + "_" + description.name;
			const std::string tabLabel = StrHelper::Concat(tabText, "###", tabId);
			ImGuiTabItemFlags flags = (_restoreParameterTab && _activeParameterTabId == tabId)
				? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
			const bool active = ImGui::BeginTabItem(tabLabel.c_str(), nullptr, flags);
			if (ImGui::IsItemHovered() && tabText != fullName) {
				_imguiImpl.Tooltip(fullName.c_str(), parameterScale);
			}
			if (active) {
				_activeParameterTabId = tabId;
				if (flags & ImGuiTabItemFlags_SetSelected) _restoreParameterTab = false;
				selectedEffectIdx = effectIdx;
				ImGui::EndTabItem();
			}
		}
		{
			std::string tabText = _GetResourceString(L"Overlay_Tab_FrameAndPerformance");
			if (frameSyncChangeCount() > 0) tabText += " \xE2\x97\x8F";
			const std::string tabId = "frame_refresh";
			const std::string tabLabel = StrHelper::Concat(tabText, "###", tabId);
			ImGuiTabItemFlags flags = (_restoreParameterTab && _activeParameterTabId == tabId)
				? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
			if (ImGui::BeginTabItem(tabLabel.c_str(), nullptr, flags)) {
				_activeParameterTabId = tabId;
				if (flags & ImGuiTabItemFlags_SetSelected) _restoreParameterTab = false;
				selectedFrameRefresh = true;
				ImGui::EndTabItem();
			}
		}
		_restoreParameterTab = false;
		ImGui::EndTabBar();
	}

	bool hasInvalidDlssNrConfig = false;
	auto buildFooterStatus = [&](uint32_t pendingRestartCount, bool& pendingAmber, bool& statusError) {
		pendingAmber = false;
		statusError = false;
		if (_scalingModeSwitchPending) {
			pendingAmber = true;
			return _GetResourceString(L"Overlay_EffectParameters_SwitchingMode");
		}
		if (hasInvalidDlssNrConfig) {
			statusError = true;
			return EffectParameterLocalization::Resource(L"EffectParam_DLSSNR_DLSSNR_AI_Filter_InvalidConfiguration");
		}
		_lastEffectParametersSaveResult = _effectParametersSaveState->result.load(std::memory_order_acquire);
		const uint64_t completedRevision = _lastEffectParametersSaveResult >> 3;
		const auto error = static_cast<EffectParametersSaveError>(_lastEffectParametersSaveResult & 7);
		std::string s;
		if (completedRevision < _effectParametersRevision) {
			s = _GetResourceString(L"Overlay_EffectParameters_RequestPending");
		} else if (error != EffectParametersSaveError::None) {
			statusError = true;
			std::wstring_view key = L"Overlay_EffectParameters_SaveFailed";
			if (error == EffectParametersSaveError::Conflict) key = L"Overlay_EffectParameters_ScalingModeConflict";
			else if (error == EffectParametersSaveError::SessionExpired) key = L"Overlay_EffectParameters_SessionExpired";
			else if (error == EffectParametersSaveError::SourceUnavailable) key = L"Overlay_EffectParameters_SourceUnavailable";
			s = _GetResourceString(key);
		} else if (_effectParametersRevision) {
			s = _GetResourceString(L"Overlay_EffectParameters_AutoSaved");
		}
		uint32_t livePending = 0;
		for (size_t i = 0; i < _draftEffectParameterValues.size(); ++i) {
			for (size_t j = 0; j < _draftEffectParameterValues[i].size(); ++j) {
				if (i < runtimeInfos.size() && j < runtimeInfos[i].size() &&
					runtimeInfos[i][j].applyMode == EffectParameterApplyMode::Live &&
					!ParameterValuesEqual(_draftEffectParameterValues[i][j], _appliedEffectParameterValues[i][j])) {
					++livePending;
				}
			}
		}
		if (_parameterSessionSnapshot.applying || livePending || _parameterSessionSnapshot.applyFailed) {
			if (!s.empty()) s += "  ";
			s += _GetResourceString(_parameterSessionSnapshot.applyFailed && !livePending
				? L"Overlay_EffectParameters_ApplyRolledBack" : L"Overlay_EffectParameters_Applying");
		}
		if (pendingRestartCount > 0) {
			pendingAmber = true;
			if (!s.empty()) s += "  ";
			s += fmt::format(fmt::runtime(_GetResourceString(
				L"Overlay_EffectParameters_ApplyPending")), pendingRestartCount);
		}
		return s;
	};

	const std::string revertLabel = _GetResourceString(L"Overlay_EffectParameters_Revert");
	const std::string applyLabel = _GetResourceString(L"Overlay_EffectParameters_ApplyAndRestart");
	// Keep footer status height strictly constant (1 line) so editing never jitters contentHeight.
	const float statusHeight = ImGui::GetTextLineHeight() + style.ItemSpacing.y * 1.25f;
	const ParameterPanelFooterLayout footer(revertLabel.c_str(), applyLabel.c_str(), parameterScale, statusHeight);

	ImGui::BeginChild("##effectParametersContent", ImVec2(0.0f, footer.contentHeight),
		ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar |
		(!_parameterFocusSwitchingEnabled || editingActive ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoInputs));
	ImGui::SetScrollX(0);
	const float leftBarInset = 6.0f * parameterScale;
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + leftBarInset);
	const float contentWidth = std::max(1.0f, ImGui::GetContentRegionAvail().x);
	ParameterPanelLayout layout(contentWidth, parameterScale, zoomChanged ? _parameterHoverAnchor : ParameterPanelAnchor{});
	bool queueFailure = false;
	std::vector<std::tuple<uint32_t, uint32_t, float>> liveUpdates;
	bool parameterEdited = false;
	bool requestRestart = false;
	bool restoreStartupSizing = false;

	auto drawFrameRefreshTab = [&]() {
		ImGui::PushID("frameRefresh");
		bool perfEdited = false;

		auto drawAccentBar = [&](bool pendingRestart, bool modifiedFromDefault) {
			if (!pendingRestart && !modifiedFromDefault) return;
			const ImVec2 pMin = ImGui::GetCursorScreenPos();
			ImGui::GetWindowDrawList()->AddRectFilled(
				{ pMin.x - 5.5f * parameterScale, pMin.y + 2.0f * parameterScale },
				{ pMin.x - 3.0f * parameterScale, pMin.y + ImGui::GetFrameHeight() - 2.0f * parameterScale },
				pendingRestart ? IM_COL32(242, 180, 56, 235) : IM_COL32(76, 194, 255, 220),
				1.5f * parameterScale);
		};

		auto drawHeaderWithBadge = [&](const wchar_t* labelKey, bool isLive, bool pendingRestart,
			const wchar_t* extraNoteKey = nullptr) {
			const std::string& labelStr = _GetResourceString(labelKey);
			ImGui::TextWrapped("%s", labelStr.c_str());
			bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
			if (!isLive || pendingRestart) {
				const std::string badge = "[" + _GetResourceString(L"Overlay_EffectParameters_RestartRequired") + "]";
				const float remaining = ImGui::GetContentRegionAvail().x -
					(ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x) - style.ItemSpacing.x;
				if (ImGui::CalcTextSize(badge.c_str()).x <= remaining) {
					ImGui::SameLine();
				}
				if (pendingRestart) {
					ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.22f, 1.0f), "%s", badge.c_str());
				} else {
					ImGui::TextDisabled("%s", badge.c_str());
				}
				hovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
			}
			if (hovered && extraNoteKey) {
				const std::string& noteStr = _GetResourceString(extraNoteKey);
				if (!noteStr.empty()) {
					_imguiImpl.Tooltip(labelStr.c_str(), parameterScale, noteStr.c_str());
				}
			}
		};

		auto perfChoice = [&](const char* id, const wchar_t* labelKey, auto& value,
			const auto& choiceKeys, const auto& tipKeys,
			bool isLive, bool pendingRestart, bool modifiedFromDefault,
			bool disabled = false, const wchar_t* extraNoteKey = nullptr) {
			layout.Item(id);
			drawAccentBar(pendingRestart, modifiedFromDefault);
			drawHeaderWithBadge(labelKey, isLive, pendingRestart, extraNoteKey);
			ImGui::BeginDisabled(disabled);
			ImGui::SetNextItemWidth(-1.0f);
			bool changed = false;
			const uint32_t currentIdx = static_cast<uint32_t>(value);
			const uint32_t safeIdx = currentIdx < std::size(choiceKeys) ? currentIdx : 0u;
			if (ImGui::BeginCombo(id, _GetResourceString(choiceKeys[safeIdx]).c_str())) {
				for (uint32_t i = 0; i < std::size(choiceKeys); ++i) {
					const std::string& choiceLabel = _GetResourceString(choiceKeys[i]);
					const bool isSelected = (i == safeIdx);
					if (ImGui::Selectable(choiceLabel.c_str(), isSelected)) {
						if (!isSelected) {
							value = static_cast<std::remove_reference_t<decltype(value)>>(i);
							changed = perfEdited = parameterEdited = needRedraw = true;
						}
					}
					if (isSelected) ImGui::SetItemDefaultFocus();
					if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
						const std::string& choiceTip = _GetResourceString(tipKeys[i]);
						if (!choiceTip.empty()) {
							_imguiImpl.Tooltip(choiceLabel.c_str(), parameterScale, choiceTip.c_str());
						}
					}
				}
				ImGui::EndCombo();
			}
			ImGui::EndDisabled();
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) &&
				!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
				constexpr size_t N = std::size(choiceKeys);
				std::array<std::string, N> labels;
				std::array<std::string, N> descs;
				std::array<ImGuiImpl::TooltipOptionEntry, N> entries;
				for (size_t i = 0; i < N; ++i) {
					labels[i] = _GetResourceString(choiceKeys[i]);
					descs[i] = _GetResourceString(tipKeys[i]);
					entries[i] = ImGuiImpl::TooltipOptionEntry{
						.label = labels[i].c_str(),
						.description = descs[i].c_str(),
						.selected = (i == safeIdx)
					};
				}
				const std::string footer = extraNoteKey ? _GetResourceString(extraNoteKey) : std::string{};
				_imguiImpl.OptionComparisonTooltip(
					entries,
					parameterScale,
					footer.empty() ? nullptr : footer.c_str());
			}
			return changed;
		};

		auto rate = [&](const char* id, const wchar_t* label, float& value) {
			layout.Item(id);
			ImGui::TextWrapped("%s", _GetResourceString(label).c_str());
			ImGui::SetNextItemWidth(-1.0f);
			constexpr int minimum = FrameRefreshSettings::MinimumEditedRate;
			constexpr int maximum = FrameRefreshSettings::MaximumEditedRate;
			int integerValue = static_cast<int>(std::round(std::clamp(value, float(minimum), float(maximum))));
			const bool changed = ImGui::SliderInt(id, &integerValue, minimum, maximum, "%d FPS",
				ImGuiSliderFlags_AlwaysClamp | (_parameterFocusSwitchingEnabled ? ImGuiSliderFlags_None : ImGuiSliderFlags_NoInput));
			if (changed) {
				value = static_cast<float>(integerValue);
				parameterEdited = needRedraw = true;
			}
			return changed;
		};

		// Section 1: Frame Rate & Synchronization
		layout.Section("frameAndSync");
		ParameterHeading(_GetResourceString(L"Overlay_Section_FrameAndSync").c_str());

		static constexpr const wchar_t* contentKeys[]{ L"FrameRefresh_Source/Content", L"FrameRefresh_Custom/Content" };
		static constexpr const wchar_t* contentTips[]{ L"Overlay_Tip_Content_Source", L"Overlay_Tip_Content_Custom" };
		int contentMode = _draftPerformance.frameRefresh.contentMode == ContentFrameRateMode::Custom ? 1 : 0;
		const bool appliedCustom = _appliedPerformance.frameRefresh.contentMode == ContentFrameRateMode::Custom;
		const bool contentModePending = (contentMode == 1) != appliedCustom;
		if (perfChoice("##contentMode", L"FrameRefresh_Content/Header", contentMode, contentKeys, contentTips,
			false, contentModePending, contentMode == 1)) {
			_draftPerformance.frameRefresh.contentMode = contentMode == 1
				? ContentFrameRateMode::Custom : ContentFrameRateMode::Source;
			_draftPerformance.frameRefresh.ContentEdited();
		}

		if (_draftPerformance.frameRefresh.contentMode == ContentFrameRateMode::Custom) {
			const bool ratePending = std::abs(_draftPerformance.frameRefresh.contentRate -
				_appliedPerformance.frameRefresh.contentRate) > 1e-4f ||
				_draftPerformance.frameRefresh.legacyLimiterOnly != _appliedPerformance.frameRefresh.legacyLimiterOnly;
			const bool rateModified = std::abs(_draftPerformance.frameRefresh.contentRate - 60.0f) > 1e-4f;
			if (rate("##contentRate", L"FrameRefresh_ContentRate/Header", _draftPerformance.frameRefresh.contentRate)) {
				_draftPerformance.frameRefresh.ContentEdited();
				perfEdited = true;
			}
			if (ratePending || rateModified) {
				const ImVec2 rMin = ImGui::GetItemRectMin();
				const ImVec2 rMax = ImGui::GetItemRectMax();
				ImGui::GetWindowDrawList()->AddRectFilled(
					{ rMin.x - 5.5f * parameterScale, rMin.y + 2.0f * parameterScale },
					{ rMin.x - 3.0f * parameterScale, rMax.y - 2.0f * parameterScale },
					ratePending ? IM_COL32(242, 180, 56, 235) : IM_COL32(76, 194, 255, 220),
					1.5f * parameterScale);
			}
		}

		if (!ScalingWindow::Get().IsMonitorCapture()) {
			layout.Item("rtssSync");
			const bool rtssPending = _draftPerformance.rtssContentSync != _appliedPerformance.rtssContentSync;
			drawAccentBar(rtssPending, _draftPerformance.rtssContentSync);
			ImGui::BeginDisabled(_draftPerformance.frameRefresh.contentMode == ContentFrameRateMode::Source);
			const std::string& rtssLabel = _GetResourceString(L"Overlay_FrameRefresh_RtssSync");
			if (ParameterCheckbox(rtssLabel.c_str(), &_draftPerformance.rtssContentSync)) {
				perfEdited = parameterEdited = needRedraw = true;
			}
			ImGui::EndDisabled();
			if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
				const std::string& rtssTip = _GetResourceString(L"Overlay_RtssSync_Tip");
				if (!rtssTip.empty()) {
					_imguiImpl.Tooltip(rtssLabel.c_str(), parameterScale, rtssTip.c_str());
				}
			}
		}

		static constexpr const wchar_t* syncModeKeys[]{
			L"FrameRefresh_SyncMode_Default/Content",
			L"FrameRefresh_SyncMode_VSync/Content",
			L"FrameRefresh_SyncMode_AllowTearing/Content",
			L"FrameRefresh_SyncMode_VRR/Content"
		};
		static constexpr const wchar_t* syncModeTips[]{
			L"Overlay_Tip_Sync_Default",
			L"Overlay_Tip_Sync_VSync",
			L"Overlay_Tip_Sync_AllowTearing",
			L"Overlay_Tip_Sync_VRR"
		};
		RenderSyncMode syncMode = ResolveOverlaySyncMode(_draftPerformance.frameRefresh);
		const RenderSyncMode appliedSyncMode = ResolveOverlaySyncMode(_appliedPerformance.frameRefresh);
		const bool syncLive = !IsTearingSyncMode(appliedSyncMode) && !IsTearingSyncMode(syncMode);
		const bool syncPending = syncMode != appliedSyncMode;
		if (perfChoice("##syncMode", L"FrameRefresh_SyncMode/Header", syncMode, syncModeKeys, syncModeTips,
			syncLive, syncPending, syncMode != RenderSyncMode::Default)) {
			_draftPerformance.frameRefresh.SetSyncMode(syncMode);
		}

		static constexpr const wchar_t* frameQueueKeys[]{
			L"FrameRefresh_TargetFrameQueue_Auto/Content",
			L"FrameRefresh_TargetFrameQueue_1/Content",
			L"FrameRefresh_TargetFrameQueue_2/Content",
			L"FrameRefresh_TargetFrameQueue_3/Content"
		};
		static constexpr const wchar_t* frameQueueTips[]{
			L"Overlay_Tip_Queue_Auto",
			L"Overlay_Tip_Queue_1",
			L"Overlay_Tip_Queue_2",
			L"Overlay_Tip_Queue_3"
		};
		uint32_t targetFrameQueue = NormalizeTargetFrameQueue(_draftPerformance.frameRefresh.targetFrameQueue);
		const uint32_t appliedFrameQueue = NormalizeTargetFrameQueue(_appliedPerformance.frameRefresh.targetFrameQueue);
		const bool proxyFgSlotBoundary = renderer.UsesProxyFgDoubleBuffer() &&
			_appliedPerformance.publicationBufferMode == PublicationBufferMode::DualSlot &&
			((appliedFrameQueue == 1u) != (targetFrameQueue == 1u));
		const bool queueLive = !proxyFgSlotBoundary;
		const bool queuePending = targetFrameQueue != appliedFrameQueue;
		if (perfChoice("##targetFrameQueue", L"FrameRefresh_TargetFrameQueue/Header", targetFrameQueue,
			frameQueueKeys, frameQueueTips, queueLive, queuePending, targetFrameQueue != 0u)) {
			_draftPerformance.frameRefresh.targetFrameQueue = targetFrameQueue;
		}

		if (_draftPerformance.frameRefresh.contentMode == ContentFrameRateMode::Custom) {
			static constexpr const wchar_t* pacingKeys[]{
				L"FrameSync_Mode_FrontEdge/Content",
				L"FrameSync_Mode_Async/Content",
				L"FrameSync_Mode_Reflex/Content"
			};
			static constexpr const wchar_t* pacingTips[]{
				L"Overlay_Tip_Pacing_FrontEdge",
				L"Overlay_Tip_Pacing_Async",
				L"Overlay_Tip_Pacing_Reflex"
			};
			const bool pacingPending = _draftPerformance.frameRefresh.pacing != _appliedPerformance.frameRefresh.pacing;
			if (perfChoice("##pacing", L"FrameRefresh_Pacing/Header", _draftPerformance.frameRefresh.pacing,
				pacingKeys, pacingTips, false, pacingPending,
				_draftPerformance.frameRefresh.pacing != FrameSyncMode::FrontEdge)) {
				_draftPerformance.frameRefresh.ContentEdited();
			}
		}

		static constexpr const wchar_t* dupKeys[]{
			L"Home_Advanced_DeveloperOptions_DuplicateFrameDetection_Always/Content",
			L"Home_Advanced_DeveloperOptions_DuplicateFrameDetection_Dynamic/Content",
			L"Home_Advanced_DeveloperOptions_DuplicateFrameDetection_Never/Content"
		};
		static constexpr const wchar_t* dupTips[]{
			L"Overlay_Tip_Dup_Always",
			L"Overlay_Tip_Dup_Dynamic",
			L"Overlay_Tip_Dup_Never"
		};
		const bool dupPending = _draftPerformance.duplicateFrameDetectionMode != _appliedPerformance.duplicateFrameDetectionMode;
		perfChoice("##dupFrameDetection", L"Home_Advanced_DeveloperOptions_DuplicateFrameDetection/Header",
			_draftPerformance.duplicateFrameDetectionMode, dupKeys, dupTips,
			true, dupPending, _draftPerformance.duplicateFrameDetectionMode != DuplicateFrameDetectionMode::Dynamic);

		// Section 2: Performance & Scheduling
		layout.Section("performanceAndScheduling");
		ParameterHeading(_GetResourceString(L"Overlay_Section_PerformanceAndScheduling").c_str());

		static constexpr const wchar_t* pubBufKeys[]{
			L"Profile_RenderPerformance_PublicationBuffer_DualSlot/Content",
			L"Profile_RenderPerformance_PublicationBuffer_SingleSlot/Content"
		};
		static constexpr const wchar_t* pubBufTips[]{
			L"Overlay_Tip_PubBuf_DualSlot",
			L"Overlay_Tip_PubBuf_SingleSlot"
		};
		const bool hasSoftwareFg = renderer.HasSoftwareFrameGenerator();
		const bool pubBufPending = !hasSoftwareFg &&
			_draftPerformance.publicationBufferMode != _appliedPerformance.publicationBufferMode;
		perfChoice("##publicationBuffer", L"Profile_RenderPerformance_PublicationBuffer/Header",
			_draftPerformance.publicationBufferMode, pubBufKeys, pubBufTips,
			hasSoftwareFg, pubBufPending,
			_draftPerformance.publicationBufferMode != PublicationBufferMode::DualSlot,
			hasSoftwareFg, hasSoftwareFg ? L"Overlay_PublicationBuffer_SoftwareFgNote" : nullptr);
		if (hasSoftwareFg) {
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			ImGui::TextWrapped("%s", _GetResourceString(L"Overlay_PublicationBuffer_SoftwareFgNote").c_str());
			ImGui::PopStyleColor();
		}

		static constexpr const wchar_t* gpuPrioKeys[]{
			L"Profile_RenderPerformance_GpuPriority_Normal/Content",
			L"Profile_RenderPerformance_GpuPriority_High/Content",
			L"Profile_RenderPerformance_GpuPriority_Realtime/Content"
		};
		static constexpr const wchar_t* gpuPrioTips[]{
			L"Overlay_Tip_GpuPrio_Normal",
			L"Overlay_Tip_GpuPrio_High",
			L"Overlay_Tip_GpuPrio_Realtime"
		};
		const bool hasD3D12Queues = renderer.HasD3D12Queues();
		const bool gpuPrioPending = _draftPerformance.gpuPriority != _appliedPerformance.gpuPriority;
		perfChoice("##gpuPriority", L"Profile_RenderPerformance_GpuPriority/Header",
			_draftPerformance.gpuPriority, gpuPrioKeys, gpuPrioTips,
			!hasD3D12Queues, gpuPrioPending,
			_draftPerformance.gpuPriority != GpuPriorityMode::Realtime,
			false, hasD3D12Queues ? L"Overlay_GpuPriority_D3D12QueueNote" : nullptr);

		static constexpr const wchar_t* cpuPrioKeys[]{
			L"Profile_RenderPerformance_CpuPriority_Normal/Content",
			L"Profile_RenderPerformance_CpuPriority_AboveNormal/Content",
			L"Profile_RenderPerformance_CpuPriority_High/Content"
		};
		static constexpr const wchar_t* cpuPrioTips[]{
			L"Overlay_Tip_CpuPrio_Normal",
			L"Overlay_Tip_CpuPrio_AboveNormal",
			L"Overlay_Tip_CpuPrio_High"
		};
		const bool cpuPrioPending = _draftPerformance.cpuPriority != _appliedPerformance.cpuPriority;
		perfChoice("##cpuPriority", L"Profile_RenderPerformance_CpuPriority/Header",
			_draftPerformance.cpuPriority, cpuPrioKeys, cpuPrioTips,
			true, cpuPrioPending, _draftPerformance.cpuPriority != CpuPriorityMode::Normal);

		layout.Group("legacy");
		if (_draftPerformance.frameRefresh.legacyContentLimit > 0 ||
			_draftPerformance.frameRefresh.legacySourceTarget >= 0 ||
			_draftPerformance.frameRefresh.legacyLimiterOnly) {
			ImGui::TextWrapped("%s", _GetResourceString(L"FrameRefresh_LegacyNotice").c_str());
		}
		if (_draftPerformance.frameRefresh.legacyContentLimit > 0) {
			ImGui::TextWrapped("%s", fmt::format(
				fmt::runtime(_GetResourceString(L"FrameRefresh_LegacyCapNotice")),
				_draftPerformance.frameRefresh.legacyContentLimit).c_str());
		}
		if (ParameterButton(_GetResourceString(L"FrameRefresh_ResetButton/Content").c_str(), ImGui::GetContentRegionAvail().x)) {
			const PublicationBufferMode keptPubBuf = _appliedPerformance.publicationBufferMode;
			_draftPerformance = SessionPerformanceSettings{};
			if (hasSoftwareFg) {
				_draftPerformance.publicationBufferMode = keptPubBuf;
			}
			perfEdited = parameterEdited = needRedraw = true;
		}

		if (perfEdited) {
			_appliedPerformance = ScalingWindow::Get().ApplyLivePerformanceChanges(_draftPerformance);
		}
		layout.End();
		ImGui::PopID();
	};

	auto getDraftValue = [&](size_t effectIdx, const EffectDesc& description,
		std::string_view name, float fallback) noexcept {
		if (name == "__hdrHasPair") {
			const auto plan = BuildHdrComponentPlan(_BuildDraftEffectOptions(), ScalingWindow::Get().Options().legacyHdrCaptureIntent);
			return plan.error == HdrComponentError::None && effectIdx < plan.stages.size() &&
				plan.stages[effectIdx].pairIndex != size_t(-1) ? 1.f : 0.f;
		}
		for (size_t i = 0; i < description.params.size(); ++i) {
			if (description.params[i].name == name &&
				effectIdx < _draftEffectParameterValues.size() &&
				i < _draftEffectParameterValues[effectIdx].size()) {
				return _draftEffectParameterValues[effectIdx][i];
			}
		}
		return fallback;
	};
	auto isSessionLive = [&](size_t effectIdx, size_t parameterIdx) noexcept {
		if (effectIdx < descriptions.size() && descriptions[effectIdx]->name == NVIDIA_VFX_VSR_ID &&
			descriptions[effectIdx]->params[parameterIdx].name == "strength") {
			const auto applied = _parameterSessionSnapshot.applied[effectIdx].parameters.find("category");
			if (NvidiaVfxCategory(getDraftValue(effectIdx, *descriptions[effectIdx], "category", 0.f)) !=
				NvidiaVfxCategory(applied == _parameterSessionSnapshot.applied[effectIdx].parameters.end() ? 0.f : applied->second)) return false;
		}
		if (effectIdx < descriptions.size() &&
			(descriptions[effectIdx]->name == "Color\\HDR_to_SDR" ||
			 descriptions[effectIdx]->name == "Color\\SDR_to_HDR") &&
			descriptions[effectIdx]->params[parameterIdx].name != "mode") {
			const auto applied = _parameterSessionSnapshot.applied[effectIdx].parameters.find("mode");
			const float appliedMode = applied == _parameterSessionSnapshot.applied[effectIdx].parameters.end() ? 0.f : applied->second;
			if (!ParameterValuesEqual(getDraftValue(effectIdx, *descriptions[effectIdx], "mode", 0.f), appliedMode)) {
				return false;
			}
		}
		if (effectIdx >= runtimeInfos.size() ||
			parameterIdx >= runtimeInfos[effectIdx].size() ||
			runtimeInfos[effectIdx][parameterIdx].applyMode !=
				EffectParameterApplyMode::Live) {
			return false;
		}
		return true;
	};

	auto drawEffectTab = [&](size_t effectIdx) {
		const EffectDesc& description = *descriptions[effectIdx];
		ImGui::PushID(int(effectIdx));
		layout.Section("header");
		ParameterHeading(std::string(GetEffectDisplayName(description)).c_str());
		const auto hdrPlan = BuildHdrComponentPlan(_BuildDraftEffectOptions(),
			ScalingWindow::Get().Options().legacyHdrCaptureIntent);
		{
			std::string hdrNote;
			if (description.name == "Color\\SDR_to_HDR") {
				if (hdrPlan.error == HdrComponentError::None && effectIdx < hdrPlan.stages.size() &&
					hdrPlan.stages[effectIdx].pairIndex != size_t(-1)) {
					hdrNote = EffectParameterLocalization::HdrPairSource(hdrPlan.stages[effectIdx].pairIndex);
				} else {
					hdrNote = _GetResourceString(L"HdrParameter_SdrToHdrHint");
				}
			} else if (description.name == "Color\\HDR_to_SDR") {
				if (getDraftValue(effectIdx, description, "mode", 0.f) == 0.f) {
					size_t pairedDownstream = size_t(-1);
					if (hdrPlan.error == HdrComponentError::None) {
						for (size_t j = effectIdx + 1; j < hdrPlan.stages.size(); ++j) {
							if (hdrPlan.stages[j].pairIndex == effectIdx) {
								pairedDownstream = j;
								break;
							}
						}
					}
					if (pairedDownstream != size_t(-1)) {
						hdrNote = fmt::format(
							fmt::runtime(_GetResourceString(L"HdrParameter_HdrToSdrBridgePaired")),
							pairedDownstream + 1);
					} else {
						hdrNote = _GetResourceString(L"HdrParameter_HdrToSdrBridgeUnpaired");
					}
				} else {
					hdrNote = _GetResourceString(L"HdrParameter_HdrToSdrDisplayHint");
				}
			}
			if (!hdrNote.empty()) {
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.68f, 0.84f, 0.98f, 0.95f));
				ImGui::TextWrapped("%s", hdrNote.c_str());
				ImGui::PopStyleColor();
				ImGui::Spacing();
			}
		}

		const bool isDlssNr = description.name == "DLSSNR\\DLSSNR_AI_Filter";
		const DlssNrStatus* nrStatus = isDlssNr && effectIdx < nrSnapshot.effects.size()
			? &nrSnapshot.effects[effectIdx] : nullptr;
		int* dlssNrTabPtr = nullptr;
		int* dlssNrPassPtr = nullptr;
		if (isDlssNr) {
			auto [it, inserted] = _dlssnrTabs.try_emplace(effectIdx, 0, 0);
			if (inserted && _pendingRestoredSession && _pendingRestoredSession->hasDlssnrState) {
				it->second.first = std::clamp(_pendingRestoredSession->dlssnrTab, 0, 2);
				it->second.second = std::clamp(_pendingRestoredSession->dlssnrPass, 0, 2);
				_pendingRestoredSession->hasDlssnrState = false;
			}
			dlssNrTabPtr = &it->second.first;
			dlssNrPassPtr = &it->second.second;
		}

		if (nrStatus) {
			ImGui::TextWrapped("%s", _GetResourceString(DlssNrStateKey(nrStatus->state)).c_str());
			if (nrStatus->Failed()) {
				ImGui::TextWrapped("%s", _GetResourceString(DlssNrReasonKey(nrStatus->failure.reason)).c_str());
				ImGui::TextWrapped("%s", _GetResourceString(DlssNrAdviceKey(*nrStatus)).c_str());
				if (ImGui::Button(_GetResourceString(L"DlssNr_OpenHelp").c_str())) {
					if (const auto& open = ScalingWindow::Get().Options().openDlssNrHelp) open(static_cast<uint32_t>(effectIdx));
				}
			}
		}

		if (isDlssNr &&
			!IsDLSSNRPerformanceConfigurationValid([&](std::string_view name, float fallback) {
				return getDraftValue(effectIdx, description, name, fallback);
			})) {
			hasInvalidDlssNrConfig = true;
		}

		auto [okIt, okInserted] = description.name == OKLab::EffectId
			? _oklabEditors.try_emplace(effectIdx)
			: std::pair{ _oklabEditors.end(), false };
		OKLabEditorState* okEditor = description.name == OKLab::EffectId ? &okIt->second : nullptr;
		if (okEditor && okInserted && _pendingRestoredSession && _pendingRestoredSession->hasOklabState) {
			okEditor->section = _pendingRestoredSession->oklabSection;
			okEditor->color = _pendingRestoredSession->oklabColor;
			okEditor->slot = _pendingRestoredSession->oklabSlot;
			okEditor->curve = _pendingRestoredSession->oklabCurve;
			okEditor->wheel = _pendingRestoredSession->oklabWheel;
			_pendingRestoredSession->hasOklabState = false;
		}

		// Build O(1) name->index table for this effect so OKLab's 285 parameters
		// never trigger O(N^2) linear scans per frame.
		phmap::flat_hash_map<std::string_view, size_t> paramIndexMap;
		if (okEditor) {
			paramIndexMap.reserve(description.params.size());
			for (size_t i = 0; i < description.params.size(); ++i) {
				paramIndexMap.emplace(description.params[i].name, i);
			}
		}
		auto fastGetDraft = [&](std::string_view name, float fallback) noexcept -> float {
			if (okEditor) {
				if (const auto it = paramIndexMap.find(name); it != paramIndexMap.end() &&
					effectIdx < _draftEffectParameterValues.size() &&
					it->second < _draftEffectParameterValues[effectIdx].size()) {
					return _draftEffectParameterValues[effectIdx][it->second];
				}
				return fallback;
			}
			return getDraftValue(effectIdx, description, name, fallback);
		};

		if (okEditor) {
			if (okEditor->section != 5 && okEditor->picking) {
				okEditor->picking = false;
				okEditor->pickArmed = false;
			}
			auto set = [&](std::string_view name, float raw) {
				const auto it = paramIndexMap.find(name);
				if (it == paramIndexMap.end()) return;
				const size_t index = it->second;
				float value = NormalizeEffectParameterValue(description.params[index], raw);
				auto& current = _draftEffectParameterValues[effectIdx][index];
				if (ParameterValuesEqual(current, value)) return;
				current = value; parameterEdited = needRedraw = true;
				if (isSessionLive(effectIdx, index)) liveUpdates.emplace_back(uint32_t(effectIdx), uint32_t(index), value);
			};
			const bool compactCommon = layout.Common("oklabCommon");
			const bool hasLut = !ScalingWindow::Get().Options().effects[effectIdx].oklabLut.empty();
			if (DrawOKLabEditor(*okEditor,
				fastGetDraft,
				set, [&](std::wstring_view key) -> const std::string& { return _GetResourceString(key); }, [&] {
					layout.EndCommon();
					if (okEditor->HasSectionTools()) layout.Group("oklabSection");
				}, compactCommon, hasLut)) needRedraw = true;
			if (okEditor->section == 5) {
				if (okEditor->lastPickedRgb) {
					const auto& rgb = *okEditor->lastPickedRgb;
					ImGui::ColorButton("##okLastSample", { rgb[0], rgb[1], rgb[2], 1.0f },
						ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoBorder);
					ImGui::SameLine();
				}
				if (ParameterButton(_GetResourceString(L"OKLab_PickColor").c_str(),
					ImGui::GetContentRegionAvail().x)) {
					okEditor->picking = true;
					okEditor->pickArmed = false;
					okEditor->pickSlot = okEditor->slot;
					needRedraw = true;
				}
			}
			if (okEditor->picking) {
				if (_imguiImpl.FrameInputCanceled() || (_parameterFocusSwitchingEnabled && !IsEditingParameters()) ||
					ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
					okEditor->picking = false;
					okEditor->pickArmed = false;
					needRedraw = true;
				} else {
					if (!okEditor->pickArmed && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
						okEditor->pickArmed = true;
					}
					ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.00f, 0.47f, 0.83f, 0.25f));
					ImGui::BeginChild("##okPickBanner", ImVec2(0.0f, 0.0f),
						ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
					const std::string& cancelText = _GetResourceString(L"Overlay_OKLab_CancelPick");
					const float cancelW = ImGui::CalcTextSize(cancelText.c_str()).x + style.FramePadding.x * 2.0f + style.ItemSpacing.x;
					ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(40.0f * parameterScale, ImGui::GetContentRegionAvail().x - cancelW));
					ImGui::TextColored(ImVec4(0.30f, 0.76f, 1.0f, 1.0f), "%s", _GetResourceString(L"Overlay_OKLab_PickArmedBanner").c_str());
					ImGui::PopTextWrapPos();
					ImGui::SameLine();
					if (ImGui::SmallButton((cancelText + "##cancelPick").c_str())) {
						okEditor->picking = false;
						okEditor->pickArmed = false;
						needRedraw = true;
					}
					ImGui::EndChild();
					ImGui::PopStyleColor();

					// Draw subtle crosshair reticle on foreground when aiming over the image.
					const auto mouse = ImGui::GetIO().MousePos;
					const bool overOverlayWin = ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow);
					if (!overOverlayWin && mouse.x >= 0.0f && mouse.y >= 0.0f) {
						auto* fg = ImGui::GetForegroundDrawList();
						const float r = 10.0f * parameterScale;
						fg->AddCircle(mouse, r, IM_COL32(0, 0, 0, 210), 24, 2.5f * parameterScale);
						fg->AddCircle(mouse, r, IM_COL32(76, 194, 255, 255), 24, 1.2f * parameterScale);
					}
					const bool firePick = okEditor->pickArmed && !overOverlayWin &&
						ImGui::IsMouseClicked(ImGuiMouseButton_Left);
					if (firePick) {
						const auto size = Win32Helper::GetSizeOfRect(renderer.DestRect());
						if (mouse.x >= 0 && mouse.y >= 0 && mouse.x < size.cx && mouse.y < size.cy) {
							okEditor->pickResult = std::make_shared<OKLab::PickResult>();
							if (!renderer.RequestOKLabSample(uint32_t(effectIdx), mouse.x / std::max(1L, size.cx),
								mouse.y / std::max(1L, size.cy), okEditor->pickResult)) okEditor->pickResult.reset();
						}
						okEditor->picking = false;
						okEditor->pickArmed = false;
						needRedraw = true;
					}
				}
			}
			if (okEditor->pickResult && okEditor->pickResult->completion.load(std::memory_order_acquire) != 0) {
				if (okEditor->pickResult->completion.load(std::memory_order_relaxed) == 1) {
					okEditor->PushUndo(OKLabSnapshot(fastGetDraft));
					const auto lab = okEditor->pickResult->lab;
					okEditor->lastPickedRgb = OKLab::LabToSrgb(lab);
					const float chroma = std::hypot(lab[1], lab[2]);
					const float hue = std::fmod(std::atan2(lab[2], lab[1]) * 57.2957795f + 360.f, 360.f);
					const auto prefix = "sel" + std::to_string(okEditor->pickSlot);
					set(prefix + "Enabled", 1.f); set(prefix + "Hue", hue);
					set(prefix + "CLow", std::max(0.f, chroma - .025f)); set(prefix + "CHigh", chroma + .025f);
					set(prefix + "LLow", std::max(0.f, lab[0] - .1f)); set(prefix + "LHigh", lab[0] + .1f);
				}
				okEditor->pickResult.reset();
				needRedraw = true;
			}
		}

		// Find parameter index by name
		auto findParamIdx = [&](std::string_view name) -> std::optional<size_t> {
			if (okEditor) {
				if (const auto it = paramIndexMap.find(name); it != paramIndexMap.end()) return it->second;
				return std::nullopt;
			}
			for (size_t i = 0; i < description.params.size(); ++i) {
				if (description.params[i].name == name) return i;
			}
			return std::nullopt;
		};

		// 仅在 _DEBUG 下读取（参数元数据一致性告警），release 下以 maybe_unused 抑制 ClangCL -Werror
		[[maybe_unused]] uint32_t validCount = 0;
		[[maybe_unused]] uint32_t invalidCount = 0;

		auto renderParameter = [&](size_t parameterIdx, bool useLayoutItem, bool forcePairedCheckbox) {
			auto parameter = _localizedEffectParameters[effectIdx][parameterIdx];
			const std::string& effectName = ScalingWindow::Get().Options().effects[effectIdx].name;
			FilterNvidiaVfxVsrChoices(effectName, parameter, NvidiaVfxCategory(getDraftValue(effectIdx, description, "category", 0.f)));
			if (useLayoutItem && !forcePairedCheckbox) layout.Item(parameter.name.c_str());

			const EffectParameterRuntimeInfo* info =
				effectIdx < runtimeInfos.size() &&
				parameterIdx < runtimeInfos[effectIdx].size()
					? &runtimeInfos[effectIdx][parameterIdx] : nullptr;
			const bool hasValueStorage =
				effectIdx < _draftEffectParameterValues.size() &&
				parameterIdx < _draftEffectParameterValues[effectIdx].size();
			const bool displayOnly = effectName == "DLSSNR\\DLSSNR_AI_Filter" && IsDLSSNRDisplayParameter(parameter.name);
			const bool backendUnavailable = !displayOnly && ((nrStatus && nrStatus->Failed()) || (info &&
				info->applyMode == EffectParameterApplyMode::Unavailable));
			const bool restricted = info && info->applyMode == EffectParameterApplyMode::Restricted;
			const wchar_t* unavailableKey = backendUnavailable ? L"Overlay_EffectParameters_BackendUnavailable" : restricted
				? (nrStatus ? L"DlssNr_Parameter_HdrRestricted" : L"Overlay_EffectParameters_Restricted")
				: L"Overlay_EffectParameters_Invalid";
			bool parameterValid = !backendUnavailable && !restricted && hasValueStorage && info &&
				info->name == parameter.name &&
				IsEffectParameterDescriptorValid(parameter);
			float placeholderValue = parameter.constant.index() == 0
				? std::get<0>(parameter.constant).defaultValue
				: static_cast<float>(std::get<1>(parameter.constant).defaultValue);
			if (!std::isfinite(placeholderValue)) {
				placeholderValue = 0.0f;
			}
			const bool frontEdgeSyncEnabled = ScalingWindow::Get().Options().isFrontEdgeSyncEnabled;
			bool okEnabledOverride = true;
			if (okEditor) {
				const std::string_view sv = parameter.name;
				if (okEditor->section == 5) {
					const std::string prefix = "sel" + std::to_string(okEditor->slot);
					if (sv.starts_with(prefix) && sv != prefix + "Enabled") {
						okEnabledOverride = getDraftValue(effectIdx, description, prefix + "Enabled", 0.f) != 0.f;
					}
				} else if (okEditor->section == 9 && sv != "maskMode") {
					okEnabledOverride = getDraftValue(effectIdx, description, "maskMode", 0.f) != 0.f;
				} else if (okEditor->section == 11 &&
					(sv == "sourceKelvin" || sv == "targetKelvin" || sv == "whiteTint")) {
					okEnabledOverride = getDraftValue(effectIdx, description, "temperatureEnabled", 0.f) != 0.f;
				} else if (okEditor->section == 12) {
					if (sv == "ditherBits") okEnabledOverride = fastGetDraft("dither", 0.f) > 0.f;
					else if (sv == "splitPosition") okEnabledOverride = fastGetDraft("split", 0.f) != 0.f;
				} else if (okEditor->section == 13) {
					okEnabledOverride = !ScalingWindow::Get().Options().effects[effectIdx].oklabLut.empty();
				}
			}
			const bool parameterEnabled = okEnabledOverride && IsEffectParameterEnabled(effectName, parameter.name,
				frontEdgeSyncEnabled, [&](std::string_view name, float fallback) {
					return getDraftValue(effectIdx, description, name, fallback);
				});
			const bool forcedFollowMode = IsFrameRateFilterEffect(effectName) &&
				frontEdgeSyncEnabled && parameter.name == "frameRateMode";
			const bool automaticResolution = effectName == "DLSSNR\\DLSSNR_AI_Filter" &&
				parameter.name == "inputResolutionPercent" &&
				getDraftValue(effectIdx, description, "resolutionControl", 1.f) == 0.f;
			float forcedValue = automaticResolution ?
				(nrStatus && nrStatus->activeInputResolutionPercent ? float(nrStatus->activeInputResolutionPercent) :
					getDraftValue(effectIdx, description, "inputResolutionPercent", 100.f)) : 0.f;
			float& value = forcedFollowMode || automaticResolution ? forcedValue : hasValueStorage
				? _draftEffectParameterValues[effectIdx][parameterIdx]
				: placeholderValue;
			const bool isBoolean = IsBooleanEffectParameter(parameter);
			const bool isChoice = IsChoiceEffectParameter(parameter);
			int currentTick = 0;
			int maximumTick = 0;
			if (!isBoolean && !isChoice && parameterValid && !GetEffectParameterTicks(
				parameter, value, currentTick, maximumTick)) {
				parameterValid = false;
			}
			const bool isLive = parameterValid && isSessionLive(effectIdx, parameterIdx);
			std::string badge = restricted ? _GetResourceString(L"Overlay_EffectParameters_RestrictedBadge") : backendUnavailable ?
				_GetResourceString(L"Overlay_EffectParameters_Unavailable") : parameterValid
				? _GetResourceString(info->automaticRestart ? L"Overlay_EffectParameters_AutoRestart" : isLive
					? L"Overlay_EffectParameters_Live"
					: L"Overlay_EffectParameters_RestartRequired")
				: "[!]";
			if (automaticResolution) badge = _GetResourceString(L"EffectParam_DLSSNR_DLSSNR_AI_Filter_ResolutionAutomatic");

			const bool isModifiedFromApplied = parameterValid && !displayOnly && !forcedFollowMode && !automaticResolution &&
				!ParameterValuesEqual(value, _appliedEffectParameterValues[effectIdx][parameterIdx]);
			const bool isModifiedFromDefault = parameterValid && parameterEnabled && !displayOnly && !forcedFollowMode && !automaticResolution &&
				!ParameterValuesEqual(value, NormalizeEffectParameterValue(parameter, placeholderValue));

			std::string appliedBadgeSuffix;
			if (isModifiedFromApplied) {
				const float applied = _appliedEffectParameterValues[effectIdx][parameterIdx];
				std::string actual = fmt::format("{:.7g}", applied);
				if (isChoice) {
					const auto choice = std::ranges::find(parameter.choices, int(std::lround(applied)), &EffectParameterChoice::value);
					if (choice != parameter.choices.end()) actual = choice->label;
				}
				appliedBadgeSuffix = " \xC2\xB7 " + fmt::format(fmt::runtime(_GetResourceString(
					L"Overlay_EffectParameters_NotApplied")), actual);
				badge += appliedBadgeSuffix;
			}
			const bool pendingRestart = isModifiedFromApplied && !isLive;
			std::string visibleBadge;
			if (automaticResolution || restricted || backendUnavailable || !parameterValid) {
				visibleBadge = badge;
			} else if (!isLive) {
				visibleBadge = badge;
			}

			const std::string& label =
				parameter.label.empty() ? parameter.name : parameter.label;
			if (parameterValid) ++validCount;
			else if (!backendUnavailable && !restricted) ++invalidCount;

			ImGui::PushID(int(parameterIdx));
			if (isModifiedFromApplied || isModifiedFromDefault) {
				const ImVec2 pMin = ImGui::GetCursorScreenPos();
				ImGui::GetWindowDrawList()->AddRectFilled(
					{ pMin.x - 5.5f * parameterScale, pMin.y + 2.0f * parameterScale },
					{ pMin.x - 3.0f * parameterScale, pMin.y + ImGui::GetFrameHeight() - 2.0f * parameterScale },
					pendingRestart ? IM_COL32(242, 180, 56, 235) : IM_COL32(76, 194, 255, 220),
					1.5f * parameterScale);
			}
			ImGui::BeginDisabled(!parameterValid || !parameterEnabled);
			bool changed = false;
			bool parameterHovered = false;
			bool parameterNameHovered = false;
			const float valueBeforeEdit = value;

			auto drawResetButton = [&]() -> bool {
				if (!isModifiedFromDefault) return false;
				const float btnSize = std::ceil(ImGui::GetTextLineHeight() + 4.0f * parameterScale);
				const float availRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
				const float remaining = availRight - ImGui::GetItemRectMax().x - style.ItemSpacing.x;
				if (remaining >= btnSize) {
					ImGui::SameLine(0.0f, 4.0f * parameterScale);
					// Vertically align compact square button with the label baseline.
					ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 2.0f * parameterScale);
				}
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
				const bool clicked = ImGui::Button("##reset", ImVec2(btnSize, btnSize));
				ImGui::PopStyleVar();
				ImGui::PopStyleColor();
				const ImVec2 bMin = ImGui::GetItemRectMin();
				const ImVec2 bMax = ImGui::GetItemRectMax();
				const std::string resetIcon = IconLabel(OverlayHelper::SegoeIcons::Reset);
				const float iconSize = std::max(9.0f, ImGui::GetFontSize() * 0.78f);
				ImFont* iconFont = _fontIcons ? _fontIcons : ImGui::GetFont();
				const ImVec2 glyphSize = iconFont->CalcTextSizeA(iconSize, FLT_MAX, 0.0f, resetIcon.c_str());
				const ImVec2 glyphPos{
					std::floor(bMin.x + (bMax.x - bMin.x - glyphSize.x) * 0.5f),
					std::floor(bMin.y + (bMax.y - bMin.y - glyphSize.y) * 0.5f)
				};
				const bool hovered = ImGui::IsItemHovered();
				const ImU32 iconCol = ImGui::GetColorU32(hovered ? ImGuiCol_Text : ImGuiCol_TextDisabled);
				ImGui::GetWindowDrawList()->AddText(iconFont, iconSize, glyphPos, iconCol, resetIcon.c_str());
				if (hovered) {
					_imguiImpl.Tooltip(_GetResourceString(L"Overlay_EffectParameters_ResetItem").c_str(), parameterScale);
				}
				return clicked;
			};

			auto drawParameterName = [&]() -> bool {
				ImGui::TextWrapped("%s", label.c_str());
				parameterNameHovered = ImGui::IsItemHovered(
					ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNone);
				parameterHovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
				if (!visibleBadge.empty()) {
					const float remaining = ImGui::GetContentRegionAvail().x -
						(ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x) - style.ItemSpacing.x;
					if (ImGui::CalcTextSize(visibleBadge.c_str()).x <= remaining) {
						ImGui::SameLine();
					}
					if (pendingRestart) {
						ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.22f, 1.0f), "%s", visibleBadge.c_str());
					} else {
						ImGui::TextDisabled("%s", visibleBadge.c_str());
					}
				}
				return drawResetButton();
			};

			if (isBoolean) {
				bool boolValue = std::lround(value) != 0;
				const auto baseName = DLSSNRBaseParameter(parameter.name);
				const bool passToggle = effectName == "DLSSNR\\DLSSNR_AI_Filter" &&
					(baseName == "useAutoMask" || baseName == "uiCorrection");
				if (forcePairedCheckbox) {
					const float leftWidth = ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x;
					const float width = ImGui::GetContentRegionAvail().x;
					const float offset = float(GetPairedCheckboxOffset(width, leftWidth, 8.f * parameterScale));
					const float rightWidth = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(label.c_str()).x;
					if (offset + rightWidth <= width) ImGui::SameLine(0, offset - leftWidth);
				}
				const bool checkboxChanged = displayOnly || passToggle
					? ParameterCheckbox(label.c_str(), &boolValue)
					: ImGui::Checkbox("##value", &boolValue);
				if (displayOnly || passToggle) parameterNameHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
				parameterHovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
				if (checkboxChanged) {
					value = boolValue ? 1.0f : 0.0f;
				}
				bool resetClicked = false;
				if (!displayOnly && !passToggle) {
					ImGui::SameLine();
					resetClicked = drawParameterName();
				} else if (!displayOnly) {
					resetClicked = drawResetButton();
				}
				parameterHovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
				if (resetClicked) {
					value = NormalizeEffectParameterValue(parameter, placeholderValue);
					boolValue = std::lround(value) != 0;
				}
				changed = checkboxChanged || resetClicked;
			} else if (isChoice) {
				const bool resetClicked = drawParameterName();
				if (resetClicked) {
					value = NormalizeEffectParameterValue(parameter, placeholderValue);
				}
				parameterHovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
				ImGui::SetNextItemWidth(-FLT_MIN);
				const bool preserveDraft = effectName == "DLSSNR\\DLSSNR_AI_Filter" &&
					(IsDLSSNRPerformanceParameter(parameter.name) || parameter.name == "antiFlicker" || parameter.name == "modelPreset");
				const float choiceValue = preserveDraft ? value : NormalizeEffectParameterValue(parameter, value);
				const int selectedValue = std::isfinite(choiceValue) && choiceValue == std::floor(choiceValue) &&
					double(choiceValue) >= std::numeric_limits<int>::min() && double(choiceValue) <= std::numeric_limits<int>::max()
					? static_cast<int>(choiceValue) : std::numeric_limits<int>::min();
				const auto selected = std::ranges::find(
					parameter.choices, selectedValue,
					&EffectParameterChoice::value);
				const char* preview = selected == parameter.choices.end()
					? "--" : selected->label.c_str();
				bool comboChanged = false;
				if (ImGui::BeginCombo("##value", preview)) {
					for (const EffectParameterChoice& choice : parameter.choices) {
						const bool isSelected = choice.value == selectedValue;
						auto draftLookup = [&](std::string_view name, float fallback) {
							return getDraftValue(effectIdx, description, name, fallback);
						};
						const bool choiceEnabled = effectName == "DLSSNR\\DLSSNR_AI_Filter"
							? IsDLSSNRChoiceEnabled(parameter.name, choice.value, draftLookup)
							: effectName == "DLSSFG\\DLSS_FrameGeneration"
								? IsDLSSFGChoiceEnabled(parameter.name, choice.value, draftLookup)
								: true;
						if (!choiceEnabled && parameter.name == "multiPass") continue;
						ImGui::BeginDisabled(!choiceEnabled);
						if (ImGui::Selectable(choice.label.c_str(), isSelected) && choiceEnabled) {
							value = static_cast<float>(choice.value);
							comboChanged = true;
						}
						if (isSelected) ImGui::SetItemDefaultFocus();
						ImGui::EndDisabled();
						if (!choiceEnabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
							const std::string reason = effectName == "DLSSFG\\DLSS_FrameGeneration"
								? EffectParameterLocalization::DLSSFGChoiceReason()
								: EffectParameterLocalization::DLSSNRChoiceReason(parameter.name, draftLookup);
							_imguiImpl.Tooltip(reason.c_str(), parameterScale);
						}
					}
					ImGui::EndCombo();
				}
				changed = resetClicked || comboChanged;
				parameterHovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
			} else {
				const bool resetClicked = drawParameterName();
				if (resetClicked) {
					value = NormalizeEffectParameterValue(parameter, placeholderValue);
					if (parameterValid) GetEffectParameterTicks(parameter, value, currentTick, maximumTick);
				}
				parameterHovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
				bool sliderChanged = false;
				if (parameterValid) {
					const int displayPrecision = GetEffectParameterDisplayPrecision(parameter);
					float displayVal = value;
					if (parameter.constant.index() == 0 &&
						std::abs(displayVal) < 0.5f * std::pow(10.0f, -displayPrecision)) {
						displayVal = 0.0f;
					}
					std::string displayValue =
						parameter.constant.index() == 0
							? fmt::format("{:.{}f}", displayVal, displayPrecision)
							: fmt::format("{}",
								static_cast<int>(std::lround(value)));
					if (effectName == FRAYXEL_FG_EFFECT_NAME) {
						if (parameter.name == "adaptiveRefreshRatio") {
							displayValue += "%%";
						} else if (parameter.name == "adaptiveTargetFps") {
							displayValue += " FPS";
						}
					}
					const float previousValue = value;
					const bool showInlineInput = parameter.inputStep > 0;
					const float inlineInputW = showInlineInput ? 72.0f * parameterScale : 0.0f;
					if (showInlineInput) {
						const float availW = ImGui::GetContentRegionAvail().x;
						ImGui::SetNextItemWidth(std::max(60.0f * parameterScale, availW - inlineInputW - style.ItemInnerSpacing.x));
					} else {
						ImGui::SetNextItemWidth(-FLT_MIN);
					}
					sliderChanged = DrawEffectParameterSlider("##value", parameter, value,
						currentTick, maximumTick, displayValue.c_str());
					if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
						!_imguiImpl.LeftPressHasControl() && !resetInput.KeyCtrl &&
						!ImGui::TempInputIsActive(ImGui::GetItemID())) {
						resetPressClaimed = true;
						const uint64_t control = (uint64_t(effectIdx) << 32) | (parameterIdx + 1);
						if (_parameterResetGesture.Press(control, _imguiImpl.LeftPressTimeUs(),
							resetInput.MousePos.x, resetInput.MousePos.y, 4.0f * parameterScale,
							uint64_t(GetDoubleClickTime()) * 1000ULL)) {
							value = NormalizeEffectParameterValue(parameter, placeholderValue);
							sliderChanged = !ParameterValuesEqual(previousValue, value);
							ImGui::ClearActiveID();
						}
					}
					if (showInlineInput) {
						ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
						ImGui::SetNextItemWidth(inlineInputW);
						const std::string fmtStr = "%." + std::to_string(displayPrecision) + "f";
						float editVal = displayVal;
						const bool entered = ImGui::InputFloat("##exact", &editVal, 0.0f, 0.0f, fmtStr.c_str(),
							ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
						const bool committed = entered || ImGui::IsItemDeactivatedAfterEdit();
						if (committed && std::isfinite(editVal)) {
							const float clamped = NormalizeEffectParameterInput(parameter, editVal);
							if (!ParameterValuesEqual(clamped, value)) {
								value = clamped;
								sliderChanged = true;
							}
						}
						parameterHovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
					}
				} else {
					ImGui::SetNextItemWidth(-FLT_MIN);
					float unavailableValue = 0.0f;
					ImGui::SliderFloat("##value", &unavailableValue, 0.0f, 1.0f, "--");
				}
				changed = resetClicked || sliderChanged;
				parameterHovered |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
			}
			ImGui::EndDisabled();

			if (changed && parameterValid && parameterEnabled) {
				if (okEditor && effectIdx < _draftEffectParameterValues.size() &&
					_draftEffectParameterValues[effectIdx].size() == std::size(OKLab::Parameters)) {
					std::vector<float> preSnap = _draftEffectParameterValues[effectIdx];
					preSnap[parameterIdx] = valueBeforeEdit;
					okEditor->PushUndo(std::move(preSnap), parameter.name);
					okEditor->resetAllConfirmPending = false;
					// Keep cyclic hue curves (curve1..3) endpoints synchronized when edited via raw sliders.
					if (okEditor->section == 8 && okEditor->curve >= 1 && okEditor->curve <= 3) {
						const std::string pfx = "curve" + std::to_string(okEditor->curve);
						if (parameter.name == pfx + "y0" || parameter.name == pfx + "y7") {
							const std::string peer = (parameter.name == pfx + "y0") ? (pfx + "y7") : (pfx + "y0");
							if (auto peerIdx = findParamIdx(peer)) {
								_draftEffectParameterValues[effectIdx][*peerIdx] = NormalizeEffectParameterInput(description.params[*peerIdx], value);
								if (isSessionLive(effectIdx, *peerIdx)) {
									liveUpdates.emplace_back(static_cast<uint32_t>(effectIdx),
										static_cast<uint32_t>(*peerIdx), _draftEffectParameterValues[effectIdx][*peerIdx]);
								}
							}
						}
					}
				}
				if (effectName == NVIDIA_VFX_VSR_ID && parameter.name == "category" &&
					effectIdx < _submittedEffectOptions.size()) {
					EffectOption switchedEffect = _submittedEffectOptions[effectIdx];
					ChangeNvidiaVfxVsrCategory(switchedEffect, NvidiaVfxCategory(value));
					for (size_t p = 0; p < description.params.size(); ++p)
						if (description.params[p].name == "strength") _draftEffectParameterValues[effectIdx][p] = switchedEffect.parameters.at("strength");
				}
				parameterEdited = true;
				value = NormalizeEffectParameterInput(parameter, value);
				if (effectName == "DLSSNR\\DLSSNR_AI_Filter") {
					NormalizeDLSSNRParameterEdit(parameter.name, [&](std::string_view name, float fallback) {
						return getDraftValue(effectIdx, description, name, fallback);
					}, [&](std::string_view name, float normalized) {
						for (size_t p = 0; p < description.params.size(); ++p)
							if (description.params[p].name == name) _draftEffectParameterValues[effectIdx][p] = normalized;
					});
				} else if (effectName == "DLSSFG\\DLSS_FrameGeneration") {
					NormalizeDLSSFGParameterEdit(parameter.name, [&](std::string_view name, float fallback) {
						return getDraftValue(effectIdx, description, name, fallback);
					}, [&](std::string_view name, float normalized) {
						for (size_t p = 0; p < description.params.size(); ++p)
							if (description.params[p].name == name) _draftEffectParameterValues[effectIdx][p] = normalized;
					});
				}
				if (isLive) liveUpdates.emplace_back(static_cast<uint32_t>(effectIdx),
					static_cast<uint32_t>(parameterIdx), value);
				needRedraw = true;
			}

			if (parameterNameHovered) {
				std::string help = badge + "\n" + EffectParameterLocalization::Tooltip(effectName, parameter, parameterEnabled);
				if (!parameterValid) {
					help += "\n" + _GetResourceString(unavailableKey);
				} else if (info->automaticRestart) {
					help += "\n" + _GetResourceString(L"Overlay_EffectParameters_Reason_AutoRestart");
				} else if (!isLive) {
					help += "\n" + _GetResourceString(L"Overlay_EffectParameters_RestartRequired");
				}
				if (parameterValid && parameterEnabled && !isBoolean && !isChoice) {
					help += "\n" + fmt::format(fmt::runtime(_GetResourceString(
						L"Overlay_EffectParameters_ResetDefault")), fmt::format("{:.7g}", placeholderValue));
				}
				_imguiImpl.Tooltip(help.c_str(), parameterScale);
			} else if (parameterHovered) {
				std::string resetHint;
				if (parameterValid && parameterEnabled && !isBoolean && !isChoice) {
					resetHint = fmt::format(fmt::runtime(_GetResourceString(
						L"Overlay_EffectParameters_ResetDefault")),
						fmt::format("{:.7g}", placeholderValue));
				}
				if (!parameterValid) {
					_imguiImpl.Tooltip(_GetResourceString(
						unavailableKey).c_str(), parameterScale);
				} else if (info->automaticRestart) {
					_imguiImpl.Tooltip(_GetResourceString(L"Overlay_EffectParameters_Reason_AutoRestart").c_str(),
						parameterScale, resetHint.empty() ? nullptr : resetHint.c_str());
				} else if (!isLive) {
					std::wstring_view reasonKey =
						L"Overlay_EffectParameters_Reason_Native";
					if (info->applyMode == EffectParameterApplyMode::Live) {
						reasonKey =
							L"Overlay_EffectParameters_Reason_Resources";
					} else {
						switch (info->restartReason) {
						case EffectParameterRestartReason::InlineParameters:
							reasonKey = L"Overlay_EffectParameters_Reason_Inline";
							break;
						case EffectParameterRestartReason::ResourceRecreation:
							reasonKey = L"Overlay_EffectParameters_Reason_Resources";
							break;
						case EffectParameterRestartReason::FrameGuidance:
							reasonKey = L"Overlay_EffectParameters_Reason_Guidance";
							break;
						case EffectParameterRestartReason::FrameGeneration:
							reasonKey = L"Overlay_EffectParameters_Reason_FrameGeneration";
							break;
						default:
							break;
						}
					}
					_imguiImpl.Tooltip(
						_GetResourceString(reasonKey).c_str(), parameterScale,
						resetHint.empty() ? nullptr : resetHint.c_str());
				} else if (!resetHint.empty()) {
					_imguiImpl.Tooltip(resetHint.c_str(), parameterScale);
				}
			}
			ImGui::PopID();
		};

		if (isDlssNr) {
			int& nrTab = *dlssNrTabPtr;
			int& nrPass = *dlssNrPassPtr;
			auto getNr = [&](std::string_view name, float fallback) {
				return getDraftValue(effectIdx, description, name, fallback);
			};

			// Check pending restart changes per sub-tab
			auto tabHasPendingRestart = [&](int tabIdx) noexcept {
				for (size_t p = 0; p < description.params.size(); ++p) {
					const std::string_view pName = description.params[p].name;
					const bool belongs = tabIdx == 0
						? (pName == "modelPreset" || pName == "multiPass")
						: tabIdx == 2 && (IsDLSSNRPerformanceParameter(pName) || pName == "antiFlicker" || pName == "antiFlickerTimeMs");
					if (belongs && !ParameterValuesEqual(_draftEffectParameterValues[effectIdx][p], _appliedEffectParameterValues[effectIdx][p])) {
						return true;
					}
				}
				return false;
			};

			layout.Group("dlssnrTabs");
			static constexpr std::array<const wchar_t*, 3> kNrTabKeys{
				L"EffectParam_DLSSNR_Tab_ModelPasses",
				L"EffectParam_DLSSNR_Tab_Detail",
				L"EffectParam_DLSSNR_Tab_Performance"
			};
			float tabBarX = 0.0f;
			for (int t = 0; t < 3; ++t) {
				std::string label = _GetResourceString(kNrTabKeys[t]);
				if (tabHasPendingRestart(t)) label += " \xE2\x97\x8F";
				const float btnW = ImGui::CalcTextSize(label.c_str()).x + style.FramePadding.x * 2.0f;
				if (t > 0 && tabBarX + style.ItemSpacing.x + btnW <= ImGui::GetContentRegionAvail().x) {
					ImGui::SameLine();
					tabBarX += style.ItemSpacing.x + btnW;
				} else {
					tabBarX = btnW;
				}
				const bool active = nrTab == t;
				if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.47f, 0.83f, 0.90f));
				if (ImGui::Button((label + "##nrTab_" + std::to_string(t)).c_str())) {
					nrTab = t;
					needRedraw = true;
				}
				if (active) ImGui::PopStyleColor();
			}
			layout.End();

			auto getNrVisibility = [&](std::string_view name, float fallback) {
				if (name == "residualShowAdvanced" || name == "performanceShowAdvanced") return 1.0f;
				return getNr(name, fallback);
			};
			auto renderNrList = [&](std::initializer_list<std::string_view> names) {
				for (const auto name : names) {
					if (auto idx = findParamIdx(name)) {
						if (IsEffectParameterVisible(description.name, description.params[*idx].name, getNrVisibility)) {
							renderParameter(*idx, true, false);
						}
					}
				}
			};
			auto renderNrSection = [&](const char* groupId, std::wstring_view headingKey, std::initializer_list<std::string_view> names) {
				bool anyVisible = false;
				for (const auto name : names) {
					if (auto idx = findParamIdx(name)) {
						if (IsEffectParameterVisible(description.name, description.params[*idx].name, getNrVisibility)) {
							anyVisible = true;
							break;
						}
					}
				}
				if (!anyVisible) return;
				layout.Group(groupId);
				ParameterHeading(_GetResourceString(headingKey).c_str());
				layout.End();
				renderNrList(names);
			};

			if (nrTab == 0) {
				renderNrSection("nrPipeline", L"Overlay_DLSSNR_PipelineSetup", { "modelPreset", "multiPass" });
				const int passCount = DLSSNRPassCount(getNr);
				nrPass = std::clamp(nrPass, 0, passCount - 1);
				static constexpr std::array<const wchar_t*, 3> kPassHeadingKeys{
					L"EffectParam_DLSSNR_DLSSNR_AI_Filter_Group_DLSSNR____Pass_1",
					L"EffectParam_DLSSNR_DLSSNR_AI_Filter_Group_DLSSNR____Pass_2",
					L"EffectParam_DLSSNR_DLSSNR_AI_Filter_Group_DLSSNR____Pass_3"
				};
				auto passHeading = [&](int pIdx) -> std::string {
					std::string text = _GetResourceString(kPassHeadingKeys[pIdx]);
					if (text.empty()) {
						text = "Pass " + std::to_string(pIdx + 1);
					}
					return text;
				};
				auto passPillLabel = [&](int pIdx) -> std::string {
					std::string text = passHeading(pIdx);
					constexpr std::string_view kPrefix = "DLSSNR \xC2\xB7 ";
					if (text.starts_with(kPrefix) && text.size() > kPrefix.size()) {
						text.erase(0, kPrefix.size());
					}
					return text;
				};
				auto passParamNames = [](int pIdx) -> std::array<std::string, 7> {
					const std::string pfx = pIdx == 0 ? "" : ("pass" + std::to_string(pIdx + 1) + "_");
					std::array<std::string, 7> out{};
					for (size_t k = 0; k < DLSSNR_PASS_PARAMETERS.size(); ++k) {
						out[k] = pfx + std::string(DLSSNR_PASS_PARAMETERS[k]);
					}
					return out;
				};
				auto passModified = [&](int pIdx) {
					for (const auto& nm : passParamNames(pIdx)) {
						if (auto idx = findParamIdx(nm)) {
							const auto& desc = description.params[*idx];
							const float defVal = desc.constant.index() == 0
								? std::get<0>(desc.constant).defaultValue : float(std::get<1>(desc.constant).defaultValue);
							if (!ParameterValuesEqual(_draftEffectParameterValues[effectIdx][*idx], NormalizeEffectParameterValue(desc, defVal))) {
								return true;
							}
						}
					}
					return false;
				};

				const bool widePassCols = passCount >= 2 && contentWidth >= (passCount == 2 ? 600.0f : 840.0f) * parameterScale;
				if (passCount == 1) {
					renderNrSection("nrPass0", kPassHeadingKeys[0], {
						"style", "intensity", "localToneStrength", "localStructureStrength",
						"skinStructureStrength", "useAutoMask", "uiCorrection"
					});
				} else if (widePassCols) {
					layout.Group("nrPassTable");
					if (ImGui::BeginTable("##dlssnrPasses", passCount, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
						ImGui::TableNextRow();
						for (int p = 0; p < passCount; ++p) {
							ImGui::TableSetColumnIndex(p);
							ImGui::PushID(p);
							ParameterHeading(passHeading(p).c_str());
							for (const auto& nm : passParamNames(p)) {
								if (auto idx = findParamIdx(nm)) {
									renderParameter(*idx, false, false);
								}
							}
							ImGui::PopID();
						}
						ImGui::EndTable();
					}
					layout.End();
				} else {
					layout.Group("nrPassPills");
					float pillBarX = 0.0f;
					for (int p = 0; p < passCount; ++p) {
						std::string pLabel = passPillLabel(p);
						if (passModified(p)) pLabel += " \xE2\x97\x8F";
						const float btnW = ImGui::CalcTextSize(pLabel.c_str()).x + style.FramePadding.x * 2.0f;
						if (p > 0 && pillBarX + style.ItemSpacing.x + btnW <= ImGui::GetContentRegionAvail().x) {
							ImGui::SameLine();
							pillBarX += style.ItemSpacing.x + btnW;
						} else {
							pillBarX = btnW;
						}
						const bool sel = nrPass == p;
						if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.47f, 0.83f, 0.86f));
						if (ImGui::Button((pLabel + "##nrPass_" + std::to_string(p)).c_str())) {
							nrPass = p;
							needRedraw = true;
						}
						if (sel) ImGui::PopStyleColor();
					}
					layout.End();
					for (const auto& nm : passParamNames(nrPass)) {
						if (auto idx = findParamIdx(nm)) {
							renderParameter(*idx, true, false);
						}
					}
				}
			} else if (nrTab == 1) {
				bool anyHdrRestricted = false;
				for (size_t p = 0; p < description.params.size(); ++p) {
					if (p < runtimeInfos[effectIdx].size() && runtimeInfos[effectIdx][p].applyMode == EffectParameterApplyMode::Restricted) {
						anyHdrRestricted = true;
						break;
					}
				}
				if (anyHdrRestricted) {
					layout.Group("nrHdrBanner");
					ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
					ImGui::TextWrapped("%s", _GetResourceString(L"DlssNr_Parameter_HdrRestricted").c_str());
					ImGui::PopStyleColor();
					layout.End();
				}
				if (getNr("residualDebugView", 0.f) != 0.f) {
					layout.Group("nrDebugActive");
					ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.32f, 0.21f, 0.04f, 0.48f));
					ImGui::BeginChild("##nrDebugBanner", ImVec2(0.0f, 0.0f),
						ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
					const std::string& exitText = _GetResourceString(L"Overlay_DLSSNR_ExitDebugView");
					const float exitW = ImGui::CalcTextSize(exitText.c_str()).x + style.FramePadding.x * 2.0f + style.ItemSpacing.x;
					ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(40.0f * parameterScale, ImGui::GetContentRegionAvail().x - exitW));
					ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f), "%s", _GetResourceString(L"Overlay_DLSSNR_DebugViewActive").c_str());
					ImGui::PopTextWrapPos();
					ImGui::SameLine();
					if (ImGui::SmallButton((exitText + "##exitDebug").c_str())) {
						if (auto idx = findParamIdx("residualDebugView")) {
							_draftEffectParameterValues[effectIdx][*idx] = 0.0f;
							parameterEdited = needRedraw = true;
							if (isSessionLive(effectIdx, *idx)) liveUpdates.emplace_back(uint32_t(effectIdx), uint32_t(*idx), 0.0f);
						}
					}
					ImGui::EndChild();
					ImGui::PopStyleColor();
					layout.End();
				}
				renderNrSection("nrDetailStr", L"EffectParam_DLSSNR_Section_DetailStrength", {
					"residualMultiplier", "residualSaturation", "residualLightness",
					"shadowStructureMultiplier", "residualMidtoneStrength", "reflectionGlowMultiplier"
				});
				renderNrSection("nrProtection", L"EffectParam_DLSSNR_Section_Protection", {
					"residualHueProtection", "residualChromaProtection", "residualDarkProtection",
					"residualHighlightProtection", "residualLocalCompression"
				});
				renderNrSection("nrFreq", L"EffectParam_DLSSNR_Section_FreqBands", {
					"residualLowFrequencyGain", "residualDetailGain"
				});
				renderNrSection("nrDiag", L"EffectParam_DLSSNR_Section_Diagnostics", {
					"residualDebugView"
				});
			} else {
				layout.Group("nrPerfNotice");
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
				ImGui::TextWrapped("%s", _GetResourceString(L"Overlay_DLSSNR_PerfTabNotice").c_str());
				ImGui::PopStyleColor();
				layout.End();
				renderNrSection("nrResCadence", L"EffectParam_DLSSNR_Section_ResolutionCadence", {
					"resolutionControl", "inputResolutionPercent", "processingMode", "sparseUpdateInterval", "residualTransfer"
				});
				renderNrSection("nrFlowStab", L"EffectParam_DLSSNR_Section_FlowStability", {
					"opticalFlowMethod", "amdOpticalFlowMode", "nvidiaOpticalFlowQuality", "laminarOpticalFlowQuality", "antiFlicker", "antiFlickerTimeMs"
				});
			}
		} else if (description.name == "Color\\HDR_to_SDR" &&
			getDraftValue(effectIdx, description, "mode", 0.f) == 0.f) {
			if (auto modeIdx = findParamIdx("mode")) {
				renderParameter(*modeIdx, true, false);
			}
			const bool anyBridgeModified =
				std::abs(getDraftValue(effectIdx, description, "whiteNits", 203.f) - 203.f) > 1e-4f ||
				std::abs(getDraftValue(effectIdx, description, "peakNits", 1000.f) - 1000.f) > 1e-4f ||
				std::abs(getDraftValue(effectIdx, description, "exposure", 1.f) - 1.f) > 1e-4f ||
				std::abs(getDraftValue(effectIdx, description, "shoulder", 1.f) - 1.f) > 1e-4f;
			auto [advIt, inserted] = _hdrBridgeAdvancedExpanded.try_emplace(effectIdx, anyBridgeModified);
			bool& advOpen = advIt->second;
			layout.Group("##hdrBridgeAdv");
			{
				const std::string& toggleLabel = _GetResourceString(L"HdrParameter_BridgeAdvancedToggle");
				const float btnW = ImGui::GetContentRegionAvail().x;
				const float btnH = ImGui::GetFrameHeight() + 2.0f * parameterScale;
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.180f, 0.188f, 0.212f, 0.72f));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.235f, 0.247f, 0.282f, 0.92f));
				ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.155f, 0.163f, 0.186f, 0.95f));
				ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
				if (ImGui::Button((toggleLabel + "##hdrAdvBtn").c_str(), ImVec2(btnW, btnH))) {
					advOpen = !advOpen;
					needRedraw = true;
				}
				ImGui::PopStyleVar();
				ImGui::PopStyleColor(3);
				const ImVec2 bMin = ImGui::GetItemRectMin();
				const ImVec2 bMax = ImGui::GetItemRectMax();
				const float cx = bMax.x - 14.0f * parameterScale;
				const float cy = (bMin.y + bMax.y) * 0.5f;
				const float r = 3.5f * parameterScale;
				const ImU32 chevCol = ImGui::GetColorU32(ImGuiCol_TextDisabled);
				ImDrawList* dl = ImGui::GetWindowDrawList();
				if (advOpen) {
					dl->AddLine({ cx - r, cy + r * 0.45f }, { cx, cy - r * 0.55f }, chevCol, 1.4f * parameterScale);
					dl->AddLine({ cx, cy - r * 0.55f }, { cx + r, cy + r * 0.45f }, chevCol, 1.4f * parameterScale);
				} else {
					dl->AddLine({ cx - r, cy - r * 0.45f }, { cx, cy + r * 0.55f }, chevCol, 1.4f * parameterScale);
					dl->AddLine({ cx, cy + r * 0.55f }, { cx + r, cy - r * 0.45f }, chevCol, 1.4f * parameterScale);
				}
			}
			layout.End();
			if (advOpen) {
				for (size_t parameterIdx = 0; parameterIdx < description.params.size(); ++parameterIdx) {
					const auto& rawParam = _localizedEffectParameters[effectIdx][parameterIdx];
					if (rawParam.name == "mode") continue;
					if (!IsEffectParameterVisible(ScalingWindow::Get().Options().effects[effectIdx].name, rawParam.name,
						[&](std::string_view name, float fallback) { return getDraftValue(effectIdx, description, name, fallback); })) continue;
					renderParameter(parameterIdx, true, false);
				}
			}
		} else if (okEditor) {
			auto renderOkSubgroup = [&](const char* groupId, const wchar_t* headingKey,
				std::initializer_list<std::string_view> names) {
				std::vector<size_t> visibleIndices;
				visibleIndices.reserve(names.size());
				for (const auto name : names) {
					if (auto idx = findParamIdx(name)) {
						const auto& rawParam = _localizedEffectParameters[effectIdx][*idx];
						if (OKLab::Visible(rawParam.name, okEditor->section, okEditor->color, okEditor->slot, okEditor->curve, okEditor->wheel) &&
							IsEffectParameterVisible(ScalingWindow::Get().Options().effects[effectIdx].name, rawParam.name, fastGetDraft)) {
							visibleIndices.push_back(*idx);
						}
					}
				}
				if (visibleIndices.empty()) return;
				layout.Group(groupId);
				if (headingKey) ParameterHeading(_GetResourceString(headingKey).c_str());
				layout.End();
				for (size_t idx : visibleIndices) renderParameter(idx, true, false);
			};
			switch (okEditor->section) {
			case 0: // Basic
				renderOkSubgroup("okBasicTone", L"EffectParam_OKLabImageAdjustment_Sub_BasicTone",
					{ "amount", "exposure", "lightness", "contrast", "gamma", "shadows", "highlights" });
				renderOkSubgroup("okBasicColor", L"EffectParam_OKLabImageAdjustment_Sub_BasicColor",
					{ "chroma", "vibrance", "warmth", "tint" });
				break;
			case 1: // Tone
				renderOkSubgroup("okToneLevels", L"EffectParam_OKLabImageAdjustment_Sub_ToneLevels",
					{ "blackIn", "whiteIn", "blackOut", "whiteOut", "pivot" });
				renderOkSubgroup("okToneZones", L"EffectParam_OKLabImageAdjustment_Sub_ToneZones",
					{ "midtones", "balance", "zoneWidth", "toe", "shoulder", "darkProtect", "lightProtect", "tone25", "tone50", "tone75" });
				break;
			case 2: // Color
				renderOkSubgroup("okColorGlobal", L"EffectParam_OKLabImageAdjustment_Sub_ColorGlobal",
					{ "hue", "chromaLow", "chromaMid", "chromaHigh", "shadowChroma", "midChroma", "highlightChroma", "neutralProtect", "biasA", "biasB" });
				renderOkSubgroup("okColorSkin", L"EffectParam_OKLabImageAdjustment_Sub_ColorSkin",
					{ "skinProtect", "skinHue", "skinWidth", "skinLightLow", "skinLightHigh", "skinChromaLow", "skinChromaHigh" });
				break;
			case 7: // Spatial
				renderOkSubgroup("okSpatialClarity", L"EffectParam_OKLabImageAdjustment_Sub_Clarity", { "clarity", "clarityRadius", "edgeProtect" });
				renderOkSubgroup("okSpatialTexture", L"EffectParam_OKLabImageAdjustment_Sub_Texture", { "textureStrength", "textureRadius", "noiseFloor" });
				renderOkSubgroup("okSpatialChroma", L"EffectParam_OKLabImageAdjustment_Sub_ChromaSmooth", { "chromaSmooth", "chromaRadius" });
				renderOkSubgroup("okSpatialDeband", L"EffectParam_OKLabImageAdjustment_Sub_Deband", { "deband", "debandRadius", "debandThreshold" });
				renderOkSubgroup("okSpatialBloom", L"EffectParam_OKLabImageAdjustment_Sub_Bloom", { "bloom", "bloomRadius", "bloomThreshold", "bloomSoftness" });
				renderOkSubgroup("okSpatialDehaze", L"EffectParam_OKLabImageAdjustment_Sub_Dehaze", { "dehaze", "dehazeRadius", "dehazeProtect" });
				break;
			case 11: // Calibration
				renderOkSubgroup("okCalWB", L"EffectParam_OKLabImageAdjustment_Sub_WhiteBalance",
					{ "temperatureEnabled", "sourceKelvin", "targetKelvin", "whiteTint" });
				renderOkSubgroup("okCalMatrix", L"EffectParam_OKLabImageAdjustment_Sub_RgbMatrix",
					{ "gain0", "matrix00", "matrix01", "matrix02", "gain1", "matrix10", "matrix11", "matrix12", "gain2", "matrix20", "matrix21", "matrix22" });
				break;
			case 12: // Output
				renderOkSubgroup("okOutGamut", L"EffectParam_OKLabImageAdjustment_Sub_GamutHdr",
					{ "outputGamut", "gamutSoft", "referenceWhite", "peakNits" });
				renderOkSubgroup("okOutDither", L"EffectParam_OKLabImageAdjustment_Sub_DitherSplitView",
					{ "view", "split", "splitPosition", "dither", "ditherBits" });
				break;
			default:
				for (size_t parameterIdx = 0; parameterIdx < description.params.size(); ++parameterIdx) {
					const auto& rawParam = _localizedEffectParameters[effectIdx][parameterIdx];
					if (!OKLab::Visible(rawParam.name,
						okEditor->section, okEditor->color, okEditor->slot, okEditor->curve, okEditor->wheel)) continue;
					if (okEditor->section == 8 && !okEditor->showRawCurveCoords &&
						std::string_view(rawParam.name).starts_with("curve") &&
						!std::string_view(rawParam.name).ends_with("Enabled")) continue;
					if (okEditor->section == 6) {
						const int sMode = int(std::lround(fastGetDraft("styleMode", 0.f)));
						const std::string_view sv(rawParam.name);
						if (sMode == 0 && sv != "styleMode") continue;
						if (sMode == 1 && (sv.starts_with("style0") || sv.starts_with("style1") || sv.starts_with("style2") || sv == "styleBalance")) continue;
						if (sMode == 2 && (sv.starts_with("bw") || sv.starts_with("style1"))) continue;
						if (sMode == 3 && sv.starts_with("bw")) continue;
					}
					if (!IsEffectParameterVisible(ScalingWindow::Get().Options().effects[effectIdx].name, rawParam.name, fastGetDraft)) continue;
					renderParameter(parameterIdx, true, false);
				}
				break;
			}
		} else if (description.name == FRAYXEL_FG_EFFECT_NAME) {
			const auto frayxelDraftLookup = [&](std::string_view name, float fallback) {
				return getDraftValue(effectIdx, description, name, fallback);
			};
			for (size_t parameterIdx = 0; parameterIdx < description.params.size(); ++parameterIdx) {
				const auto& rawParam = _localizedEffectParameters[effectIdx][parameterIdx];
				if (rawParam.name == "qualityPreset") continue;
				if (!IsEffectParameterVisible(ScalingWindow::Get().Options().effects[effectIdx].name, rawParam.name, frayxelDraftLookup)) continue;
				renderParameter(parameterIdx, true, false);
			}
			if (auto presetIdx = findParamIdx("qualityPreset")) {
				const size_t pIdx = *presetIdx;
				const bool hasStorage = effectIdx < _draftEffectParameterValues.size() &&
					pIdx < _draftEffectParameterValues[effectIdx].size();
				const bool hasApplied = effectIdx < _appliedEffectParameterValues.size() &&
					pIdx < _appliedEffectParameterValues[effectIdx].size();
				const bool isLive = isSessionLive(effectIdx, pIdx);
				float rawDraft = hasStorage ? _draftEffectParameterValues[effectIdx][pIdx] : 1.0f;
				int selectedPreset = static_cast<int>(NormalizeFrayxelQualityPreset(rawDraft));
				const float appliedVal = hasApplied ? _appliedEffectParameterValues[effectIdx][pIdx] : rawDraft;
				const int appliedPreset = static_cast<int>(NormalizeFrayxelQualityPreset(appliedVal));
				const bool isModifiedFromApplied = hasStorage && hasApplied &&
					!ParameterValuesEqual(static_cast<float>(selectedPreset), appliedVal);
				const bool isModifiedFromDefault = selectedPreset != 1;
				const bool pendingRestart = isModifiedFromApplied && !isLive;

				layout.Group("frayxelPreset");
				ImGui::PushID(int(pIdx));
				if (isModifiedFromApplied || isModifiedFromDefault) {
					const ImVec2 pMin = ImGui::GetCursorScreenPos();
					ImGui::GetWindowDrawList()->AddRectFilled(
						{ pMin.x - 5.5f * parameterScale, pMin.y + 2.0f * parameterScale },
						{ pMin.x - 3.0f * parameterScale, pMin.y + ImGui::GetFrameHeight() - 2.0f * parameterScale },
						pendingRestart ? IM_COL32(242, 180, 56, 235) : IM_COL32(76, 194, 255, 220),
						1.5f * parameterScale);
				}
				const std::string& presetLabel = _GetResourceString(
					L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Label");
				const std::string& presetTip = _GetResourceString(
					L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Description");
				ImGui::TextUnformatted(presetLabel.c_str());
				bool presetHeaderHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNone);
				ImGui::SameLine(0.0f, 4.0f * parameterScale);
				ImGui::TextDisabled("(?)");
				presetHeaderHovered = presetHeaderHovered ||
					ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNone);
				if (presetHeaderHovered && !presetTip.empty()) {
					_imguiImpl.Tooltip(presetTip.c_str(), parameterScale);
				}
				static constexpr std::array<const wchar_t*, 3> kPresetTabKeys{
					L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Option_0",
					L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Option_1",
					L"EffectParam_FrayxelFG_Frayxel_FrameGeneration_qualityPreset_Option_2"
				};
				std::string badge = _GetResourceString(isLive
					? L"Overlay_EffectParameters_Live"
					: L"Overlay_EffectParameters_RestartRequired");
				if (isModifiedFromApplied) {
					badge += " \xC2\xB7 " + fmt::format(fmt::runtime(_GetResourceString(
						L"Overlay_EffectParameters_NotApplied")), _GetResourceString(kPresetTabKeys[size_t(appliedPreset)]));
				}
				if (!isLive || isModifiedFromApplied) {
					const float rem = ImGui::GetContentRegionAvail().x -
						(ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x) - style.ItemSpacing.x;
					if (ImGui::CalcTextSize(badge.c_str()).x <= rem) ImGui::SameLine();
					if (pendingRestart) {
						ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.22f, 1.0f), "%s", badge.c_str());
					} else {
						ImGui::TextDisabled("%s", badge.c_str());
					}
				}
				auto commitPreset = [&](int nextPreset) {
					if (!hasStorage || nextPreset == selectedPreset) return;
					selectedPreset = nextPreset;
					_draftEffectParameterValues[effectIdx][pIdx] = static_cast<float>(nextPreset);
					parameterEdited = true;
					needRedraw = true;
					if (isLive) {
						liveUpdates.emplace_back(static_cast<uint32_t>(effectIdx),
							static_cast<uint32_t>(pIdx), static_cast<float>(nextPreset));
					}
				};
				if (isModifiedFromDefault) {
					const float btnSize = std::ceil(ImGui::GetTextLineHeight() + 4.0f * parameterScale);
					const float availRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
					if (availRight - ImGui::GetItemRectMax().x - style.ItemSpacing.x >= btnSize) {
						ImGui::SameLine(0.0f, 4.0f * parameterScale);
						ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 2.0f * parameterScale);
					}
					ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
					ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
					const bool resetClicked = ImGui::Button("##resetPreset", ImVec2(btnSize, btnSize));
					ImGui::PopStyleVar();
					ImGui::PopStyleColor();
					const ImVec2 bMin = ImGui::GetItemRectMin();
					const ImVec2 bMax = ImGui::GetItemRectMax();
					const std::string resetIcon = IconLabel(OverlayHelper::SegoeIcons::Reset);
					const float iconSize = std::max(9.0f, ImGui::GetFontSize() * 0.78f);
					ImFont* iconFont = _fontIcons ? _fontIcons : ImGui::GetFont();
					const ImVec2 glyphSize = iconFont->CalcTextSizeA(iconSize, FLT_MAX, 0.0f, resetIcon.c_str());
					const ImVec2 glyphPos{
						std::floor(bMin.x + (bMax.x - bMin.x - glyphSize.x) * 0.5f),
						std::floor(bMin.y + (bMax.y - bMin.y - glyphSize.y) * 0.5f)
					};
					const bool hovered = ImGui::IsItemHovered();
					ImGui::GetWindowDrawList()->AddText(iconFont, iconSize, glyphPos,
						ImGui::GetColorU32(hovered ? ImGuiCol_Text : ImGuiCol_TextDisabled), resetIcon.c_str());
					if (hovered) {
						_imguiImpl.Tooltip(_GetResourceString(L"Overlay_EffectParameters_ResetItem").c_str(), parameterScale);
					}
					if (resetClicked) commitPreset(1);
				}

				// 3-segment preset tab bar
				float tabBarX = 0.0f;
				const float availW = ImGui::GetContentRegionAvail().x;
				const float equalBtnW = std::floor((availW - style.ItemSpacing.x * 2.0f) / 3.0f);
				bool fitsSingleRow = true;
				for (int t = 0; t < 3; ++t) {
					const float minW = ImGui::CalcTextSize(_GetResourceString(kPresetTabKeys[size_t(t)]).c_str()).x + style.FramePadding.x * 2.0f;
					if (minW > equalBtnW) { fitsSingleRow = false; break; }
				}
				for (int t = 0; t < 3; ++t) {
					const std::string& tabLabel = _GetResourceString(kPresetTabKeys[size_t(t)]);
					const float btnW = fitsSingleRow ? equalBtnW
						: (ImGui::CalcTextSize(tabLabel.c_str()).x + style.FramePadding.x * 2.0f);
					if (t > 0 && (fitsSingleRow || tabBarX + style.ItemSpacing.x + btnW <= availW)) {
						ImGui::SameLine();
						tabBarX += style.ItemSpacing.x + btnW;
					} else {
						tabBarX = btnW;
					}
					const bool active = selectedPreset == t;
					if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.47f, 0.83f, 0.90f));
					if (ImGui::Button((tabLabel + "##frayxelPreset_" + std::to_string(t)).c_str(),
						fitsSingleRow ? ImVec2(btnW, 0.0f) : ImVec2(0.0f, 0.0f))) {
						commitPreset(t);
					}
					if (active) ImGui::PopStyleColor();
				}

				// Read-only 5-item capability card synced live from GetFrayxelPresetCapabilities
				const auto cap = GetFrayxelPresetCapabilities(static_cast<FrayxelQualityPreset>(selectedPreset));
				struct FrayxelCapRow {
					const wchar_t* labelKey;
					const wchar_t* statusKey;
					bool active;
				};
				const std::array<FrayxelCapRow, 5> capRows{{
					{ L"FrayxelFG_Cap_FullResFlow", cap.fullResFlow ? L"FrayxelFG_CapStatus_FullRes" : L"FrayxelFG_CapStatus_HalfRes", cap.fullResFlow },
					{ L"FrayxelFG_Cap_FullPrecisionLuma", cap.fullPrecisionLuma ? L"FrayxelFG_CapStatus_FullFp16" : L"FrayxelFG_CapStatus_SdrCompact", cap.fullPrecisionLuma },
					{ L"FrayxelFG_Cap_OcclusionGuard", cap.occlusionEdgeGuard ? L"FrayxelFG_CapStatus_On" : L"FrayxelFG_CapStatus_Off", cap.occlusionEdgeGuard },
					{ L"FrayxelFG_Cap_ColoredHud", cap.coloredHudProtection ? L"FrayxelFG_CapStatus_On" : L"FrayxelFG_CapStatus_Off", cap.coloredHudProtection },
					{ L"FrayxelFG_Cap_GuardedPan", cap.guardedPan ? L"FrayxelFG_CapStatus_Auto" : L"FrayxelFG_CapStatus_Off", cap.guardedPan }
				}};
				ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.14f, 0.15f, 0.175f, 0.72f));
				if (ImGui::BeginChild("##frayxelCaps", ImVec2(0.0f, 0.0f),
					ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar)) {
					const float iconBox = std::ceil(12.0f * parameterScale);
					const float lineH = ImGui::GetTextLineHeight();
					ImDrawList* dl = ImGui::GetWindowDrawList();
					for (const auto& row : capRows) {
						const ImVec2 pos = ImGui::GetCursorScreenPos();
						const float localStartX = ImGui::GetCursorPosX();
						const float availRowW = ImGui::GetContentRegionAvail().x;
						const float cx = pos.x + iconBox * 0.45f;
						const float cy = pos.y + lineH * 0.52f;
						const float r = 3.5f * parameterScale;
						if (row.active) {
							const ImU32 okCol = IM_COL32(92, 214, 128, 255);
							dl->AddLine({ cx - r, cy }, { cx - r * 0.25f, cy + r * 0.75f }, okCol, 1.6f * parameterScale);
							dl->AddLine({ cx - r * 0.25f, cy + r * 0.75f }, { cx + r * 1.05f, cy - r * 0.75f }, okCol, 1.6f * parameterScale);
						} else {
							const ImU32 offCol = ImGui::GetColorU32(ImGuiCol_TextDisabled);
							dl->AddLine({ cx - r * 0.7f, cy - r * 0.7f }, { cx + r * 0.7f, cy + r * 0.7f }, offCol, 1.4f * parameterScale);
							dl->AddLine({ cx - r * 0.7f, cy + r * 0.7f }, { cx + r * 0.7f, cy - r * 0.7f }, offCol, 1.4f * parameterScale);
						}
						const std::string& statusStr = _GetResourceString(row.statusKey);
						const float statusW = ImGui::CalcTextSize(statusStr.c_str()).x;
						const float labelStartX = localStartX + iconBox + 4.0f * parameterScale;
						ImGui::SetCursorPosX(labelStartX);
						ImGui::PushTextWrapPos(std::max(labelStartX + 40.0f * parameterScale, localStartX + availRowW - statusW - 8.0f * parameterScale));
						ImGui::TextUnformatted(_GetResourceString(row.labelKey).c_str());
						ImGui::PopTextWrapPos();
						const float afterY = ImGui::GetCursorPosY();
						ImGui::SetCursorScreenPos({ std::max(pos.x + iconBox + 4.0f * parameterScale, pos.x + availRowW - statusW), pos.y });
						ImGui::TextDisabled("%s", statusStr.c_str());
						ImGui::SetCursorPosY(std::max(afterY, ImGui::GetCursorPosY()));
					}
				}
				ImGui::EndChild();
				ImGui::PopStyleColor();
				ImGui::PopID();
				layout.End();
			}
		} else {
			std::string currentGroup;
			for (size_t parameterIdx = 0; parameterIdx < description.params.size(); ++parameterIdx) {
				const auto& rawParam = _localizedEffectParameters[effectIdx][parameterIdx];
				if (!IsEffectParameterVisible(ScalingWindow::Get().Options().effects[effectIdx].name, rawParam.name,
					[&](std::string_view name, float fallback) { return getDraftValue(effectIdx, description, name, fallback); })) continue;

				if (rawParam.group != currentGroup) {
					currentGroup = rawParam.group;
					layout.Group(("##group_" + currentGroup).c_str());
					if (!currentGroup.empty()) ParameterHeading(currentGroup.c_str());
					layout.End();
				}
				renderParameter(parameterIdx, true, false);
			}
		}

#ifdef _DEBUG
		if (invalidCount > 0) {
			Logger::Get().Warn(fmt::format(
				"Overlay parameter metadata mismatch: effect#{} ({}) "
				"declared={} valid={} invalid={}",
				effectIdx, description.name, description.params.size(),
				validCount, invalidCount));
		}
#endif
		layout.End();
		ImGui::PopID();
	};

	if (selectedEffectIdx) {
		drawEffectTab(*selectedEffectIdx);
	} else if (selectedFrameRefresh) {
		drawFrameRefreshTab();
	}

	layout.Finish();
	_parameterHoverAnchor = layout.hovered;
	if (!footer.scrollWithContent) {
		ImGui::EndChild();
	} else {
		ImGui::SetCursorPosX(ImGui::GetStyle().WindowPadding.x);
	}
	if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !resetPressClaimed) {
		_parameterResetGesture.Clear();
	}

	{
		ImGui::Separator();
		if (ParameterButton(revertLabel.c_str(), footer.inlineButtons ? footer.revertWidth : footer.width)) {
			parameterEdited = true;
			_draftEffectParameterValues = _startupEffectParameterValues;
			restoreStartupSizing = true;
			_draftPerformance = _startupPerformance;
			_appliedPerformance = ScalingWindow::Get().ApplyLivePerformanceChanges(_draftPerformance);
			for (auto& [idx, ok] : _oklabEditors) {
				ok.picking = false;
				ok.pickArmed = false;
				ok.drag = -1;
				ok.resetAllConfirmPending = false;
			}
			for (size_t effectIdx = 0;
				effectIdx < configuredEffectCount; ++effectIdx) {
				for (size_t parameterIdx = 0;
					parameterIdx <
						_draftEffectParameterValues[effectIdx].size();
					++parameterIdx) {
					if (isSessionLive(effectIdx, parameterIdx)) liveUpdates.emplace_back(
						static_cast<uint32_t>(effectIdx), static_cast<uint32_t>(parameterIdx),
						_draftEffectParameterValues[effectIdx][parameterIdx]);
				}
			}
			needRedraw = true;
		}
		if (footer.inlineButtons) ImGui::SameLine();
		const bool saveFailed = (_effectParametersSaveState->result.load(std::memory_order_acquire) & 7) != 0;
		const auto drafts = _BuildDraftEffectOptions(restoreStartupSizing);
		const bool configurationsValid = std::ranges::all_of(drafts, [](const auto& option) {
			return IsDLSSNRPerformanceOptionValid(option);
		});
		const bool highlightApply = restartChangeCount > 0 || saveFailed;
		ImGui::BeginDisabled(!configurationsValid || !highlightApply ||
			!ScalingWindow::Get().Options().requestEffectParameters);
		if (highlightApply && configurationsValid) {
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.000f, 0.471f, 0.831f, 0.95f));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.090f, 0.545f, 0.900f, 1.00f));
			ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.000f, 0.392f, 0.710f, 1.00f));
		}
		if (ParameterButton(applyLabel.c_str(), footer.inlineButtons ? footer.applyWidth : footer.width)) {
			requestRestart = true;
			needRedraw = true;
		}
		if (highlightApply && configurationsValid) {
			ImGui::PopStyleColor(3);
		}
		ImGui::EndDisabled();
	}
	bool submitted = true;
	if (parameterEdited || requestRestart) {
		submitted = _RequestEffectParameters(requestRestart ? EffectParametersRequestKind::SaveAndRestart
			: EffectParametersRequestKind::AutoSave, restoreStartupSizing);
	}
	// Publish desired values and enqueue persistence before waking the backend.
	// Otherwise an immediate load failure could race ahead of the edit it rolls back.
	if (submitted && !requestRestart) for (const auto& [effect, parameter, value] : liveUpdates) {
		if (effect < _submittedEffectOptions.size() && _submittedEffectOptions[effect].name == "DLSSNR\\DLSSNR_AI_Filter") {
			const auto applied = ScalingWindow::Get().Options().parameterSession->Applied();
			if (effect >= applied.size() || !IsDLSSNRPerformanceOptionValid(_submittedEffectOptions[effect]) ||
				!SameDLSSNRPerformanceControls(applied[effect], _submittedEffectOptions[effect])) continue;
		}
		if (!renderer.QueueEffectParameterUpdate(effect, parameter, value)) queueFailure = true;
	}
	if (queueFailure) ScalingWindow::Get().ShowError(ScalingError::EffectParameterLiveFailed);
	// Recount after this frame's edits (including Revert), keeping persistence
	// separate from the values that have actually reached the backend.
	restartChangeCount = countRestartChanges();
	bool statusAmber = false;
	bool statusError = false;
	const std::string status = buildFooterStatus(restartChangeCount, statusAmber, statusError);

	ImGui::Separator();
	ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
	ImGui::BeginChild(
		"##effectParametersStatus",
		ImVec2(-ImGui::GetFrameHeight(), statusHeight),
		ImGuiChildFlags_None,
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
		(_parameterFocusSwitchingEnabled && !IsEditingParameters() ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None));
	const float statusYOff = std::floor(std::max(0.0f, (statusHeight - ImGui::GetTextLineHeight()) * 0.5f));
	if (statusYOff > 0.0f) {
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + statusYOff);
	}
	const ImVec4 statusColor = statusError
		? ImVec4(0.98f, 0.42f, 0.42f, 1.0f)
		: statusAmber
			? ImVec4(0.95f, 0.72f, 0.22f, 1.0f)
			: ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
	ImGui::PushStyleColor(ImGuiCol_Text, statusColor);
	ImGui::TextUnformatted(status.c_str());
	ImGui::PopStyleColor();
	if (ImGui::IsItemHovered() &&
		ImGui::CalcTextSize(status.c_str()).x >
		ImGui::GetContentRegionAvail().x) {
		_imguiImpl.Tooltip(
			status.c_str(), parameterScale, nullptr, 480.0f * parameterScale);
	}
	ImGui::EndChild();
	ImGui::PopStyleColor();
	if (footer.scrollWithContent) ImGui::EndChild();

	ImGui::End();
	ImGui::PopStyleVar();
	ImGui::PopStyleColor(4);
	return needRedraw;
}

void OverlayDrawer::_DrawProfilerGraph(const ProfilerHistory::Plot& plot, int metric, bool available) noexcept {
	static constexpr const wchar_t* LABELS[]{ L"Overlay_Profiler_GraphFPS", L"Overlay_Profiler_GraphInterval", L"Overlay_Profiler_GraphEffects" };
	static constexpr const wchar_t* HELP[]{ L"Overlay_Profiler_GraphFPSHelp", L"Overlay_Profiler_GraphIntervalHelp", L"Overlay_Profiler_GraphEffectsHelp" };
	const float profZoom = _overlayOptions && _overlayOptions->windows.contains(PROFILER_WINDOW_ID)
		? std::clamp(_overlayOptions->windows.at(PROFILER_WINDOW_ID).zoom, 0.75f, 1.60f) : 1.0f;
	const float profilerScale = _dpiScale * profZoom;
	const char* unit = metric == 0 ? "FPS" : "ms";
	auto values = [metric](const ProfilerHistory::Point& point) {
		if (metric == 0) return ProfilerHistory::Values{ point.fps, point.fps, point.fpsValid ? 1u : 0u };
		return metric == 1 ? point.interval : point.effects;
	};
	struct Series {
		const ProfilerHistory::Plot* plot;
		std::string label;
		ImGuiCol color;
		bool available;
		ProfilerHistory::Values summary{};
		std::optional<float> current{};
	};
	const bool hasFg = ScalingWindow::Get().Renderer().HasFrameGeneration();
	const int seriesCount = (metric == 2 || !hasFg) ? 1 : 2;
	Series series[]{
		{ &plot, _GetResourceString(L"Overlay_Profiler_CaptureSeries"), ImGuiCol_PlotLines, available },
		{ &_profilerOutputProfile.plot, _GetResourceString(_profilerOutputProfile.source == ContentFrameCountSource::Submitted
			? L"Overlay_Profiler_OutputSubmittedSeries" : L"Overlay_Profiler_OutputSeries"),
			ImGuiCol_PlotHistogram, _profilerOutputProfile.active && (metric == 0 || _profilerOutputProfile.individualTimestamps) }
	};
	const auto now = plot.points.back().time;
	double plotMaximum = 0;
	for (int i = 0; i < seriesCount; ++i) {
		auto& s = series[i];
		for (const auto& point : s.plot->points) {
			const auto value = values(point);
			if (!value.count) continue;
			s.summary.total += value.total;
			s.summary.count += value.count;
			s.summary.maximum = std::max(s.summary.maximum, value.maximum);
			if (now - point.time <= 500ms) s.current = float(value.Mean());
		}
		if (!s.available || s.plot->suspended) s.current.reset();
		plotMaximum = std::max(plotMaximum, s.summary.maximum);
	}
	ImGui::PushID(metric);
	ImGui::PushTextWrapPos();
	// Compact 1-line graph header: Title on left, Current + (10s Mean/Peak) on right
	ImGui::TextUnformatted(_GetResourceString(LABELS[metric]).c_str());
	if (ImGui::IsItemHovered()) _imguiImpl.Tooltip(_GetResourceString(HELP[metric]).c_str(), profilerScale);
	{
		std::string headerStats;
		if (seriesCount == 1) {
			const auto& s = series[0];
			const std::string cur = s.current ? fmt::format("{:.1f} {}", *s.current, unit) : fmt::format("-- {}", unit);
			if (s.summary.count) {
				headerStats = fmt::format("{}  ({:.1f}/{:.1f})", cur, s.summary.Mean(), s.summary.maximum);
			} else {
				headerStats = cur;
			}
		} else {
			const auto& s0 = series[0];
			const auto& s1 = series[1];
			const std::string c0 = s0.current ? fmt::format("{:.0f}", *s0.current) : "--";
			const std::string c1 = s1.current ? fmt::format("{:.0f}", *s1.current) : "--";
			headerStats = fmt::format("{} -> {} {}", c0, c1, unit);
		}
		ImGui::PushFont(_fontMonoNumbers);
		const float statsW = ImGui::CalcTextSize(headerStats.c_str()).x;
		const float lineEndX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
		const float rightX = lineEndX - statsW;
		if (rightX >= ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetStyle().ItemSpacing.x) {
			ImGui::SameLine(rightX);
		}
		ImGui::TextUnformatted(headerStats.c_str());
		ImGui::PopFont();
	}
	const float target = std::max(metric == 0 ? 10.0f : 0.1f, float(plotMaximum) * 1.15f);
	float& scale = _profilerGraphMax[metric];
	scale = target >= scale ? target : std::max(target, scale * std::exp(-ImGui::GetIO().DeltaTime * 0.65f));
	const ImVec2 origin = ImGui::GetCursorScreenPos();
	const ImVec2 size(std::max(1.0f, ImGui::GetContentRegionAvail().x), 68.0f * profilerScale);
	ImGui::InvisibleButton("history", size);
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const ImVec2 end(origin.x + size.x, origin.y + size.y);
	draw->AddRectFilled(origin, end, ImGui::GetColorU32(ImGuiCol_FrameBg), 3.0f * profilerScale);
	draw->PushClipRect(origin, end, true);
	// Horizontal 25%, 50%, 75% reference gridlines
	for (int g = 1; g <= 3; ++g) {
		const float gy = origin.y + 2.0f * profilerScale + (size.y - 4.0f * profilerScale) * (float(g) / 4.0f);
		const int gridAlpha = g == 2 ? (_isHdrOverlay ? 22 : 36) : (_isHdrOverlay ? 12 : 20);
		draw->AddLine({ origin.x, gy }, { end.x, gy }, IM_COL32(255, 255, 255, gridAlpha));
	}
	auto position = [&](const auto& point, double value) {
		const float age = float(duration<double>(now - point.time).count());
		return ImVec2(end.x - std::clamp(age / 10.0f, 0.0f, 1.0f) * size.x,
			end.y - 2.0f * profilerScale - float(value / scale) * (size.y - 4.0f * profilerScale));
	};
	if (metric == 1 && scale > 18.0f) {
		const float y60 = end.y - 2.0f * profilerScale - (16.6667f / scale) * (size.y - 4.0f * profilerScale);
		if (y60 > origin.y + 4.0f * profilerScale && y60 < end.y - 4.0f * profilerScale) {
			draw->AddLine({ origin.x, y60 }, { end.x, y60 }, IM_COL32(140, 210, 255, _isHdrOverlay ? 24 : 42));
		}
	}
	bool hasSamples = false;
	const float baselineY = end.y - 2.0f * profilerScale;
	for (int i = 0; i < seriesCount; ++i) {
		const auto& s = series[i];
		hasSamples = hasSamples || s.summary.count != 0;
		const ImU32 line = ImGui::GetColorU32(s.color);
		const ImVec4 lineColor = ImGui::GetStyleColorVec4(s.color);
		const ImU32 fill = ImGui::ColorConvertFloat4ToU32({ lineColor.x, lineColor.y, lineColor.z, 0.14f });
		const ImU32 peak = ImGui::GetColorU32(metric == 2 ? ImGuiCol_PlotLinesHovered : s.color, 0.50f);
		std::optional<ImVec2> previous;
		for (const auto& point : s.plot->points) {
			const auto value = values(point);
			if (!value.count) { previous.reset(); continue; }
			const auto mean = position(point, value.Mean());
			if (previous) {
				draw->AddQuadFilled({ previous->x, baselineY }, *previous, mean, { mean.x, baselineY }, fill);
				draw->AddLine(*previous, mean, line, std::max(1.0f, 1.5f * profilerScale));
			} else {
				draw->AddCircleFilled(mean, std::max(1.0f, 1.5f * profilerScale), line);
			}
			if (metric != 0) draw->AddLine(mean, position(point, value.maximum), peak, profilerScale);
			previous = mean;
		}
	}
	const bool hovered = ImGui::IsItemHovered();
	if (hovered && hasSamples) {
		const float scrubX = std::clamp(ImGui::GetIO().MousePos.x, origin.x, end.x);
		draw->AddLine({ scrubX, origin.y }, { scrubX, end.y }, IM_COL32(255, 255, 255, 110), std::max(1.0f, profilerScale));
	}
	const float axisFontSize = ImGui::GetFontSize() * 0.85f;
	auto drawAxisPill = [&](ImVec2 pos, const std::string& label, ImU32 col) {
		const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(axisFontSize, FLT_MAX, 0.0f, label.c_str());
		draw->AddRectFilled({ pos.x - 2.0f * profilerScale, pos.y },
			{ pos.x + ts.x + 3.0f * profilerScale, pos.y + ts.y + 1.0f * profilerScale },
			IM_COL32(16, 18, 22, 175), 2.0f * profilerScale);
		draw->AddText(ImGui::GetFont(), axisFontSize, pos, col, label.c_str());
	};
	const auto limit = fmt::format("{:.1f} {}", scale, unit);
	const auto halfLimit = fmt::format("{:.1f}", scale * 0.5f);
	drawAxisPill({ origin.x + 4.0f * profilerScale, origin.y + 2.0f * profilerScale }, limit, ImGui::GetColorU32(ImGuiCol_TextDisabled));
	drawAxisPill({ origin.x + 4.0f * profilerScale, origin.y + size.y * 0.5f - axisFontSize * 0.5f }, halfLimit, ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.72f));
	if (!hasSamples) draw->AddText(ImVec2(origin.x + 4.0f * profilerScale, origin.y + size.y * 0.5f + axisFontSize * 0.7f),
		ImGui::GetColorU32(ImGuiCol_TextDisabled), _GetResourceString(available ? L"Overlay_Profiler_WaitingSamples" : L"Overlay_Profiler_TimingUnavailable").c_str());
	draw->PopClipRect();
	if (hovered) {
		const float age = std::clamp((end.x - ImGui::GetIO().MousePos.x) / size.x, 0.0f, 1.0f) * 10.0f;
		std::string tooltip = metric == 0
			? fmt::format("-{:.1f} s", age)
			: fmt::format("-{:.1f} s\n{}", age, _GetResourceString(L"Overlay_Profiler_MeanPeak"));
		for (int i = 0; i < seriesCount; ++i) {
			const auto& s = series[i];
			const ProfilerHistory::Point* nearest = &s.plot->points.front();
			float distance = std::numeric_limits<float>::max();
			for (const auto& point : s.plot->points) {
				const float delta = std::abs(float(duration<double>(now - point.time).count()) - age);
				if (delta < distance) { distance = delta; nearest = &point; }
			}
			const auto value = values(*nearest);
			std::string sample = "--";
			if (value.count) {
				sample = metric == 0
					? fmt::format("{:.2f} {}", value.Mean(), unit)
					: fmt::format("{:.2f} / {:.2f} {}", value.Mean(), value.maximum, unit);
			}
			tooltip += seriesCount > 1 ? fmt::format("\n{}: {}", s.label, sample) : "\n" + sample;
		}
		_imguiImpl.Tooltip(tooltip.c_str(), profilerScale);
	}
	if (metric == 0 && (plot.points.back().warming || _profilerOutputProfile.plot.points.back().warming))
		ImGui::TextDisabled("%s", _GetResourceString(L"Overlay_Profiler_Warming").c_str());
	if (metric == 1 && !_profilerOutputProfile.individualTimestamps)
		ImGui::TextDisabled("%s", _GetResourceString(L"Overlay_Profiler_OutputIntervalUnavailable").c_str());
	ImGui::Spacing();
	ImGui::PopTextWrapPos();
	ImGui::PopID();
}


bool OverlayDrawer::_DrawProfilerHeader(const char* label, bool& expanded) noexcept {
	ImGui::SetNextItemOpen(expanded, ImGuiCond_Always);
	const bool open = ImGui::CollapsingHeader(label);
	if (open != expanded) {
		expanded = open;
		_profilerSettingsDirty = true;
	}
	return open;
}

bool OverlayDrawer::_DrawSettingsGearButton(const char* buttonId, float scale) noexcept {
	const float gearBtnSize = std::ceil(ImGui::GetFrameHeight());
	ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
	const bool clicked = ImGui::Button(buttonId, ImVec2(gearBtnSize, gearBtnSize));
	ImGui::PopStyleVar();
	ImGui::PopStyleColor();
	const ImVec2 bMin = ImGui::GetItemRectMin();
	const ImVec2 bMax = ImGui::GetItemRectMax();
	const std::string gearIcon = IconLabel(OverlayHelper::SegoeIcons::Settings);
	const float iconSize = std::max(10.0f, ImGui::GetFontSize() * 0.85f);
	ImFont* iconFont = _fontIcons ? _fontIcons : ImGui::GetFont();
	const ImVec2 glyphSz = iconFont->CalcTextSizeA(iconSize, FLT_MAX, 0.0f, gearIcon.c_str());
	const ImVec2 glyphPos{
		std::floor(bMin.x + (bMax.x - bMin.x - glyphSz.x) * 0.5f),
		std::floor(bMin.y + (bMax.y - bMin.y - glyphSz.y) * 0.5f)
	};
	const bool hovered = ImGui::IsItemHovered();
	ImGui::GetWindowDrawList()->AddText(iconFont, iconSize, glyphPos,
		ImGui::GetColorU32(hovered ? ImGuiCol_Text : ImGuiCol_TextDisabled), gearIcon.c_str());
	if (hovered) {
		_imguiImpl.Tooltip(_GetResourceString(L"Overlay_Profiler_Settings").c_str(), scale);
	}
	return clicked;
}

bool OverlayDrawer::_BeginProfilerWindow() noexcept {
	const ImGuiViewport* vp = ImGui::GetMainViewport();
	const ImVec2 displaySize = vp->WorkSize;
	const ImVec2 viewportOrigin = vp->WorkPos;
	const float viewportMargin = 16.0f * _dpiScale;
	const ImVec2 maxWindowSize{
		std::max(1.0f, displaySize.x - viewportMargin),
		std::max(1.0f, displaySize.y - viewportMargin)
	};
	OverlayWindowOption& windowOption = _overlayOptions->windows.at(PROFILER_WINDOW_ID);
	windowOption.zoom = std::clamp(windowOption.zoom, 0.75f, 1.60f);
	const bool compact = _overlayOptions->profiler.compactHud;
	const bool clickThrough = _overlayOptions->profiler.clickThrough;
	const bool lockedFull = clickThrough && !compact;
	const float minW = (compact ? 220.0f : PROFILER_MIN_WIDTH) * _dpiScale * windowOption.zoom;
	const float minH = (compact || clickThrough ? 54.0f : PROFILER_MIN_HEIGHT) * _dpiScale * windowOption.zoom;
	ImGui::SetNextWindowSizeConstraints(
		{ std::min(minW, maxWindowSize.x), std::min(minH, maxWindowSize.y) }, maxWindowSize);

	const bool exitingCompact = _lastProfilerCompactHud && !compact;
	const bool exitingClickThrough = _lastProfilerClickThrough && !clickThrough;
	const bool restoreLayout = !_profilerWindowLayoutInitialized || exitingCompact || exitingClickThrough ||
		_profilerViewport.x != displaySize.x || _profilerViewport.y != displaySize.y ||
		_profilerViewportOrigin.x != viewportOrigin.x || _profilerViewportOrigin.y != viewportOrigin.y;
	float restoredWidth = _profilerWindowRect.width;
	if (restoreLayout) {
		const auto rect = RestoreProfilerWindow(windowOption, displaySize.x, displaySize.y, _dpiScale);
		if (!compact) {
			ImGui::SetNextWindowSize({ rect.width, rect.height });
		}
		ImGui::SetNextWindowPos({ rect.x + viewportOrigin.x, rect.y + viewportOrigin.y });
		ImGui::SetNextWindowCollapsed(clickThrough ? false : _overlayOptions->profiler.windowCollapsed);
		restoredWidth = rect.width;
		_profilerWindowLayoutInitialized = true;
		_profilerViewport = displaySize;
		_profilerViewportOrigin = viewportOrigin;
	} else if (clickThrough) {
		ImGui::SetNextWindowCollapsed(false);
	}
	if (lockedFull) {
		const float fallbackWidth = restoredWidth > 0.0f ? restoredWidth
			: RestoreProfilerWindow(windowOption, displaySize.x, displaySize.y, _dpiScale).width;
		const float lockedWidth = std::clamp(fallbackWidth, std::min(minW, maxWindowSize.x), maxWindowSize.x);
		ImGui::SetNextWindowSize({ lockedWidth, 0.0f }, ImGuiCond_Always);
		ImGui::SetNextWindowScroll({ 0.0f, 0.0f });
	}
	_lastProfilerCompactHud = compact;
	_lastProfilerClickThrough = clickThrough;

	const std::string title = StrHelper::Concat(_GetResourceString(L"Overlay_Profiler"), "##", PROFILER_WINDOW_ID);
	ImGuiWindow* previousWindow = ImGui::FindWindowByName(title.c_str());
	ImGuiWindow* hoveredWindow = ImGui::GetCurrentContext()->HoveredWindow;
	if (!clickThrough &&
		UpdateEffectParameterZoom(windowOption.zoom, previousWindow && hoveredWindow && hoveredWindow->RootWindow == previousWindow)) {
		_profilerWindowLayoutDirty = true;
	}

	ImGui::PushStyleColor(ImGuiCol_ResizeGrip, ImVec4(0.55f, 0.55f, 0.55f, 0.28f));
	ImGui::PushStyleColor(ImGuiCol_ResizeGripHovered, ImVec4(0.35f, 0.67f, 0.95f, 0.72f));
	ImGui::PushStyleColor(ImGuiCol_ResizeGripActive, ImVec4(0.35f, 0.67f, 0.95f, 1.0f));
	ImGui::SetNextWindowBgAlpha(_isHdrOverlay ? 1.0f : _overlayOptions->profiler.opacity);
	const ImGuiWindowFlags flags =
		(clickThrough ? (ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize) : ImGuiWindowFlags_None) |
		(compact ? ImGuiWindowFlags_AlwaysAutoResize : ImGuiWindowFlags_None);
	const bool expanded = ImGui::Begin(title.c_str(), &_isProfilerVisible, flags);
	ImGui::SetWindowFontScale(windowOption.zoom);
	ImGui::PopStyleColor(3);
	ImGuiWindow* window = ImGui::GetCurrentWindow();
	if (!clickThrough && _overlayOptions->profiler.windowCollapsed != window->Collapsed) {
		_overlayOptions->profiler.windowCollapsed = window->Collapsed;
		_profilerSettingsDirty = true;
	}
	const ImVec2 clampSize = window->Collapsed ? window->Size : window->SizeFull;
	const OverlayWindowRect rect{
		std::clamp(window->Pos.x, viewportOrigin.x, viewportOrigin.x + std::max(0.0f, displaySize.x - clampSize.x)),
		std::clamp(window->Pos.y, viewportOrigin.y, viewportOrigin.y + std::max(0.0f, displaySize.y - clampSize.y)),
		window->SizeFull.x, window->SizeFull.y
	};
	ImGui::SetWindowPos(window, { rect.x, rect.y });
	if (!clickThrough && !restoreLayout && !_imguiImpl.FrameInputCanceled() &&
		(ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseReleased(ImGuiMouseButton_Left))) {
		const auto& previous = _profilerWindowRect;
		const bool moved = rect.x != previous.x || rect.y != previous.y;
		const bool resizedX = !window->Collapsed && !compact && rect.width != previous.width;
		const bool resizedY = !window->Collapsed && !compact && rect.height != previous.height;
		if (moved || resizedX || resizedY) {
			RememberOverlayWindowPosition(windowOption,
				{ rect.x - viewportOrigin.x, rect.y - viewportOrigin.y, window->Size.x, window->Size.y },
				displaySize.x, displaySize.y, _dpiScale);
			if (resizedX) windowOption.width = rect.width / _dpiScale;
			if (resizedY) windowOption.height = rect.height / _dpiScale;
			_profilerWindowLayoutDirty = true;
		}
	}
	_profilerWindowRect = rect;
	return expanded;
}

bool OverlayDrawer::_DrawProfilerGraphs(const EffectsProfilerSnapshot& profile) noexcept {
	if (_overlayOptions->profiler.clickThrough && !_overlayOptions->profiler.graphsExpanded) {
		return false;
	}
	ImGui::Spacing();
	const bool wasExpanded = _overlayOptions->profiler.graphsExpanded;
	const bool expanded = _DrawProfilerHeader(
		_GetResourceString(L"Overlay_Profiler_Graphs").c_str(),
		_overlayOptions->profiler.graphsExpanded);
	const bool toggled = expanded != wasExpanded;
	if (expanded) {
		const float rowStartX = ImGui::GetCursorPosX();
		const float rowAvailW = ImGui::GetContentRegionAvail().x;
		ImGui::TextDisabled("-10 s");
		const float zeroW = ImGui::CalcTextSize("0 s").x;
		ImGui::SameLine(0.0f, 0.0f);
		ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), rowStartX + rowAvailW - zeroW));
		ImGui::TextDisabled("0 s");
		const auto now = steady_clock::now();
		const auto plot = profile.history.Read(now);
		_profilerOutputProfile = ScalingWindow::Get().Renderer().PresentationProfile(now);
		if (plot.suspended) ImGui::TextUnformatted(_GetResourceString(L"Overlay_Profiler_Paused").c_str());
		_DrawProfilerGraph(plot, 0, profile.history.Active());
		_DrawProfilerGraph(plot, 1, profile.history.Active());
		_DrawProfilerGraph(plot, 2, profile.gpuAvailable);
	}
	return toggled;
}

bool OverlayDrawer::_DrawProfiler(const EffectsProfilerSnapshot& profile, uint32_t fps, int& itemId) noexcept {
	_lastProfilerDrawTime = steady_clock::now();
	const auto& effectTimings = profile.passTimings;
	_profilerTimingKnown = profile.gpuAvailable && !profile.history.Suspended() &&
		profile.sampleTime != ProfilerHistory::Time{} && _lastProfilerDrawTime - profile.sampleTime <= 1s;
	if (_profilerGeneration != profile.generation) {
		_profilerGeneration = profile.generation;
		_lastUpdateTime = {};
		_lastExternalTimingsUpdateTime = {};
		for (auto& value : _effectTimingsStatistics) value = {};
		for (auto& value : _lastestAvgEffectTimings) value = 0;
		for (auto& value : _externalTimingsStatistics) value = {};
		for (auto& value : _latestAvgExternalTimings) value = 0.0f;
		_opticalFlowTimingStatistics = {};
		_latestAvgOpticalFlowTiming = 0.0f;
		_lastOpticalFlowMethod = OpticalFlowMethod::None;
		_profilerGraphMax = {};
		_profilerOutputProfile = {};
		_highGpuUsageSince.reset();
		_profilerHintDeadline = {};
		_highGpuHeadroomHintActive = false;
	}
	const ScalingOptions& options = ScalingWindow::Get().Options();
	const Renderer& renderer = ScalingWindow::Get().Renderer();

	const uint32_t passCount = (uint32_t)_effectTimingsStatistics.size();

	bool needRedraw = false;

	// Samples arrive asynchronously and are consumed once by the visible UI.
	// Ignore a stale chain's sample while effect descriptors are being updated.
	if (!effectTimings.empty() && effectTimings.size() == passCount) {
		steady_clock::time_point now = steady_clock::now();
		if (_lastUpdateTime == steady_clock::time_point{}) {
			// 后端渲染的第一帧
			_lastUpdateTime = now;

			for (uint32_t i = 0; i < passCount; ++i) {
				_lastestAvgEffectTimings[i] = effectTimings[i];
			}
		} else {
			if (now - _lastUpdateTime > 500ms) {
				// 更新间隔不少于 500ms，而不是 500ms 更新一次
				_lastUpdateTime = now;

				for (uint32_t i = 0; i < passCount; ++i) {
					auto& [total, count] = _effectTimingsStatistics[i];
					if (count > 0) {
						_lastestAvgEffectTimings[i] = total / count;
					}

					count = 0;
					total = 0;
				}
			}

			for (uint32_t i = 0; i < passCount; ++i) {
				auto& [total, count] = _effectTimingsStatistics[i];
				// 有时会跳过某些效果的渲染，即渲染时间为 0，这时不应计入
				if (effectTimings[i] > 1e-3) {
					++count;
					total += effectTimings[i];
				}
			}
		}
	}

	OverlayWindowOption& windowOption = _overlayOptions->windows.at(PROFILER_WINDOW_ID);
	windowOption.zoom = std::clamp(windowOption.zoom, 0.75f, 1.60f);
	const ImGuiStyle previousStyle = ImGui::GetStyle();
	ImGui::GetStyle().ScaleAllSizes(windowOption.zoom);
	ImGui::GetStyle().MouseCursorScale = previousStyle.MouseCursorScale;
	auto restoreStyle = wil::scope_exit([&] { ImGui::GetStyle() = previousStyle; });
	const float profilerScale = _dpiScale * windowOption.zoom;

	if (!_BeginProfilerWindow()) {
		_lastProfilerLockedHeight = -1.0f;
		ImGui::End();
		return needRedraw;
	}

	const ImGuiStyle& style = ImGui::GetStyle();
	const GpuTelemetrySnapshot gpuTel = _GpuTelemetry().Snapshot();

	// Single-row compact top control bar: [Compact] [Lock] ... [Settings Gear Popup]
	if (!_overlayOptions->profiler.clickThrough) {
		const float topRowStartX = ImGui::GetCursorPosX();
		const float topRowAvailW = ImGui::GetContentRegionAvail().x;
		bool compact = _overlayOptions->profiler.compactHud;
		if (ImGui::Checkbox(_GetResourceString(L"Overlay_Profiler_CompactHud").c_str(), &compact)) {
			_overlayOptions->profiler.compactHud = compact;
			_profilerSettingsDirty = true;
			needRedraw = true;
		}
		ImGui::SameLine();
		if (ImGui::Button(_GetResourceString(L"Overlay_Profiler_Lock").c_str())) {
			_overlayOptions->profiler.clickThrough = true;
			needRedraw = true;
		}
		if (ImGui::IsItemHovered()) {
			_imguiImpl.Tooltip(_GetResourceString(L"Overlay_Profiler_LockHelp").c_str(), profilerScale);
		}
		const float gearBtnSize = std::ceil(ImGui::GetFrameHeight());
		const float rightEdge = topRowStartX + topRowAvailW;
		const float lastItemEndX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetScrollX();
		if (lastItemEndX + style.ItemSpacing.x + gearBtnSize <= rightEdge) {
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::SetCursorPosX(rightEdge - gearBtnSize);
		}
		if (_DrawSettingsGearButton("##profSettingsBtn", profilerScale)) {
			ImGui::OpenPopup("##profSettingsPopup");
		}
		if (ImGui::BeginPopup("##profSettingsPopup")) {
			ImGui::TextDisabled("%s", _GetResourceString(L"Overlay_Profiler_Zoom").c_str());
			ImGui::SameLine();
			const std::string zoomText = fmt::format("{}%", int(std::lround(windowOption.zoom * 100.0f)));
			const float pmBtnW = 24.0f * profilerScale;
			if (ImGui::Button("-##profZoomOut", ImVec2(pmBtnW, 0.0f))) {
				windowOption.zoom = StepOverlayZoom(windowOption.zoom, -0.1f);
				_profilerWindowLayoutDirty = true;
				needRedraw = true;
			}
			ImGui::SameLine();
			ImGui::PushFont(_fontMonoNumbers);
			if (ImGui::Button((zoomText + "##profZoomReset").c_str())) {
				windowOption.zoom = 1.0f;
				_profilerWindowLayoutDirty = true;
				needRedraw = true;
			}
			ImGui::PopFont();
			ImGui::SameLine();
			if (ImGui::Button("+##profZoomIn", ImVec2(pmBtnW, 0.0f))) {
				windowOption.zoom = StepOverlayZoom(windowOption.zoom, 0.1f);
				_profilerWindowLayoutDirty = true;
				needRedraw = true;
			}
			ImGui::BeginDisabled(_isHdrOverlay);
			ImGui::SetNextItemWidth(190.0f * profilerScale);
			int opStep = std::clamp(int(std::lround(_overlayOptions->profiler.opacity * 20.0f)), 7, 20);
			const std::string opFmt = fmt::format("{}: {}%%", _GetResourceString(L"Overlay_Panel_Opacity"), opStep * 5);
			if (ImGui::SliderInt("##profOpacity", &opStep, 7, 20, opFmt.c_str(),
				ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
				_overlayOptions->profiler.opacity = float(opStep * 5) / 100.0f;
				_profilerSettingsDirty = true;
			}
			ImGui::EndDisabled();
			if (_isHdrOverlay && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
				_imguiImpl.Tooltip(_GetResourceString(L"Overlay_Panel_OpacityHdrHint").c_str(), profilerScale);
			}
			if (ImGui::Checkbox(_GetResourceString(L"Overlay_Profiler_CompactShowGpu").c_str(),
				&_overlayOptions->profiler.compactShowGpu)) {
				_profilerSettingsDirty = true;
				needRedraw = true;
			}
			if (ImGui::Checkbox(_GetResourceString(L"Overlay_Profiler_ShowGpuHeadroomHints").c_str(),
				&_overlayOptions->profiler.showGpuHeadroomHints)) {
				_profilerSettingsDirty = true;
				if (!_overlayOptions->profiler.showGpuHeadroomHints) {
					_DismissGpuHeadroomHints();
				} else {
					_ResetGpuHeadroomHintStates();
					_SyncGpuTelemetryActive();
				}
				needRedraw = true;
			}
			ImGui::EndPopup();
		}
		ImGui::Separator();
	}

	const std::vector<const EffectDesc*>& effectDescs = renderer.ActiveEffectDescs();
	const uint32_t nEffect = (uint32_t)effectDescs.size();

	if (!_profilerTimingKnown) {
		for (auto& value : _lastestAvgEffectTimings) value = 0.0f;
		for (auto& value : _externalTimingsStatistics) value = {};
		for (auto& value : _latestAvgExternalTimings) value = 0.0f;
		_opticalFlowTimingStatistics = {};
		_latestAvgOpticalFlowTiming = 0.0f;
		_lastOpticalFlowMethod = OpticalFlowMethod::None;
		_lastExternalTimingsUpdateTime = {};
	} else {
		if (_externalTimingsStatistics.size() != nEffect) {
			_externalTimingsStatistics.assign(nEffect, {});
			_latestAvgExternalTimings.assign(nEffect, 0.0f);
			_lastExternalTimingsUpdateTime = {};
		}
		const steady_clock::time_point now = _lastProfilerDrawTime;
		if (_lastExternalTimingsUpdateTime == steady_clock::time_point{}) {
			_lastExternalTimingsUpdateTime = now;
		}
		for (uint32_t i = 0; i < nEffect; ++i) {
			const float rawExt = i < profile.externalEffectTimings.size() ? profile.externalEffectTimings[i] : 0.0f;
			if (rawExt > 1e-3f) {
				_externalTimingsStatistics[i].first += rawExt;
				++_externalTimingsStatistics[i].second;
				if (_latestAvgExternalTimings[i] <= 1e-3f) {
					_latestAvgExternalTimings[i] = rawExt;
				}
			}
		}
		if (profile.opticalFlowMethod != _lastOpticalFlowMethod) {
			_lastOpticalFlowMethod = profile.opticalFlowMethod;
			_opticalFlowTimingStatistics = {};
			_latestAvgOpticalFlowTiming = 0.0f;
		}
		if (profile.opticalFlowTimeMs > 1e-3f) {
			_opticalFlowTimingStatistics.first += profile.opticalFlowTimeMs;
			++_opticalFlowTimingStatistics.second;
			if (_latestAvgOpticalFlowTiming <= 1e-3f) {
				_latestAvgOpticalFlowTiming = profile.opticalFlowTimeMs;
			}
		}
		if (now - _lastExternalTimingsUpdateTime >= 500ms) {
			_lastExternalTimingsUpdateTime = now;
			for (uint32_t i = 0; i < nEffect; ++i) {
				auto& [total, count] = _externalTimingsStatistics[i];
				if (count > 0) {
					_latestAvgExternalTimings[i] = total / float(count);
				} else if ((i < profile.externalEffectTimings.size() ? profile.externalEffectTimings[i] : 0.0f) <= 1e-3f) {
					_latestAvgExternalTimings[i] = 0.0f;
				}
				total = 0.0f;
				count = 0;
			}
			if (_opticalFlowTimingStatistics.second > 0) {
				_latestAvgOpticalFlowTiming = _opticalFlowTimingStatistics.first / float(_opticalFlowTimingStatistics.second);
			} else if (profile.opticalFlowTimeMs <= 1e-3f) {
				_latestAvgOpticalFlowTiming = 0.0f;
			}
			_opticalFlowTimingStatistics = {};
		}
	}

	// Build effect draw infos (including 500ms-averaged external FG GPU timings & optical flow)
	SmallVector<_EffectDrawInfo, 4> effectDrawInfos(effectDescs.size());
	bool hasUnmeasuredFG = false;
	{
		uint32_t idx = 0;
		for (uint32_t i = 0; i < nEffect; ++i) {
			_EffectDrawInfo& drawInfo = effectDrawInfos[i];
			drawInfo.desc = effectDescs[i];
			drawInfo.label = GetEffectDisplayName(*drawInfo.desc);
			const auto fg = ClassifyFrameGenerationEffect(drawInfo.desc->name);

			uint32_t nPass = (uint32_t)drawInfo.desc->passes.size();
			drawInfo.passTimings = { _lastestAvgEffectTimings.begin() + idx, nPass };
			idx += nPass;

			for (float t : drawInfo.passTimings) {
				drawInfo.totalTime += t;
			}
			const float extMs = i < _latestAvgExternalTimings.size() ? _latestAvgExternalTimings[i] : 0.0f;
			if (extMs > 1e-3f) {
				drawInfo.totalTime = extMs;
				drawInfo.isExternal = true;
				drawInfo.subFrames = i < profile.externalEffectSubFrames.size() ? std::max(1u, profile.externalEffectSubFrames[i]) : 1u;
				drawInfo.isEstimated = i < profile.externalEffectEstimated.size() && profile.externalEffectEstimated[i] != 0;
			} else if (fg == FrameGenerationEffectKind::FSR3 || fg == FrameGenerationEffectKind::XeSSX2 ||
				fg == FrameGenerationEffectKind::XeSSMultiFrame) {
				hasUnmeasuredFG = true;
				drawInfo.label += " (" + _GetResourceString(L"Overlay_FG_InputCopyTiming") + ")";
			}
		}
	}
	const bool hasOpticalFlowTiming = _profilerTimingKnown && _latestAvgOpticalFlowTiming > 1e-3f &&
		profile.opticalFlowMethod != OpticalFlowMethod::None;
	float effectsTotalTime = 0.0f;
	for (const _EffectDrawInfo& drawInfo : effectDrawInfos) {
		effectsTotalTime += drawInfo.totalTime;
	}
	if (hasOpticalFlowTiming) {
		effectsTotalTime += _latestAvgOpticalFlowTiming;
	}

	const ImGuiWindowFlags childFlags = ImGuiWindowFlags_NoScrollbar |
		(_overlayOptions->profiler.clickThrough ? ImGuiWindowFlags_NoInputs : ImGuiWindowFlags_None);
	if (_overlayOptions->profiler.compactHud) {
		_lastProfilerLockedHeight = -1.0f;
		_highGpuUsageSince.reset();
		_profilerHintDeadline = {};
		_highGpuHeadroomHintActive = false;
		ImGui::PushFont(_fontMonoNumbers);
		ImGui::TextUnformatted(fmt::format("{}  |  {}", _FormatFrameRate(fps),
			_profilerTimingKnown ? fmt::format("{:.2f} ms", effectsTotalTime) : "-- ms").c_str());
		ImGui::PopFont();
		if (_overlayOptions->profiler.compactShowGpu && gpuTel.valid) {
			std::string telLine = "GPU";
			if (gpuTel.usagePercent) telLine += fmt::format(" {:.0f}%", *gpuTel.usagePercent);
			if (gpuTel.temperatureC) telLine += fmt::format(" \xC2\xB7 {:.0f}\xC2\xB0""C", *gpuTel.temperatureC);
			if (gpuTel.powerWatts) {
				telLine += *gpuTel.powerWatts < 10.0f
					? fmt::format(" \xC2\xB7 {:.1f}W", *gpuTel.powerWatts)
					: fmt::format(" \xC2\xB7 {:.0f}W", *gpuTel.powerWatts);
			} else if (gpuTel.powerPercent) {
				telLine += fmt::format(" \xC2\xB7 {:.0f}%", *gpuTel.powerPercent);
			}
			ImGui::PushFont(_fontMonoNumbers);
			ImGui::TextDisabled("%s", telLine.c_str());
			ImGui::PopFont();
		} else {
			ImGui::TextDisabled("%s", renderer.FrameSource().Name());
		}
		ImGui::End();
		return needRedraw;
	}

	const auto rate = renderer.PresentationRate();
	const bool submittedRate = rate.source == ContentFrameCountSource::Submitted;

	// 1. Two-Column Hero Metric Cards (FPS | Total Effects GPU)
	if (ImGui::BeginTable("##profHero", 2, ImGuiTableFlags_SizingStretchSame)) {
		ImGui::TableNextRow();
		ImGui::TableNextColumn();

		const std::string fpsText = _FormatFrameRate(fps);
		const std::string gpuText = _profilerTimingKnown ? fmt::format("{:.2f} ms", effectsTotalTime) : std::string("-- ms");
		const float cardOuterW = ImGui::GetContentRegionAvail().x;
		const float cardInnerW = std::max(1.0f, cardOuterW - style.WindowPadding.x * 2.0f);
		float heroZoomFps = 1.25f;
		float heroZoomGpu = 1.25f;
		ImGui::PushFont(_fontMonoNumbers);
		{
			const float fpsBaseW = ImGui::CalcTextSize(fpsText.c_str()).x;
			const float gpuBaseW = ImGui::CalcTextSize(gpuText.c_str()).x;
			if (fpsBaseW > 0.0f && cardInnerW > 0.0f) {
				heroZoomFps = std::min(1.25f, cardInnerW / fpsBaseW);
			}
			if (gpuBaseW > 0.0f && cardInnerW > 0.0f) {
				heroZoomGpu = std::min(1.25f, cardInnerW / gpuBaseW);
			}
		}
		ImGui::PopFont();

		const float baseLineH = ImGui::GetTextLineHeight();
		constexpr float budgetFontScale = 0.84f;
		const float budgetLineH = baseLineH * budgetFontScale;
		const float barGapY = std::max(1.0f, std::floor(2.0f * profilerScale));
		const float heroBarH = std::max(3.0f, std::floor(3.0f * profilerScale));
		const auto stepLine = [](float y, float h, float sp) { return std::floor(y + h + sp); };
		const float fpsContentH = stepLine(stepLine(0.0f, baseLineH, style.ItemSpacing.y),
			baseLineH * heroZoomFps, style.ItemSpacing.y) + std::ceil(baseLineH);
		const float gpuContentH = stepLine(stepLine(stepLine(0.0f, baseLineH, style.ItemSpacing.y),
			baseLineH * heroZoomGpu, style.ItemSpacing.y), budgetLineH, barGapY) + std::ceil(heroBarH);
		const float sharedContentH = std::max(fpsContentH, gpuContentH);
		const float heroCardH = std::ceil(sharedContentH + style.WindowPadding.y * 2.0f);

		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.15f, 0.16f, 0.185f, 0.85f));
		ImGui::BeginChild("##heroFps", ImVec2(0.0f, heroCardH), ImGuiChildFlags_Borders, childFlags);
		ImGui::SetWindowFontScale(1.0f);
		const float fpsTopPad = std::floor((sharedContentH - fpsContentH) * 0.5f);
		if (fpsTopPad > 0.0f) {
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + fpsTopPad);
		}
		const std::string& fpsLabel = _GetResourceString(renderer.HasFrameGeneration() ?
			(submittedRate ? L"Overlay_FG_SubmittedRate" : L"Overlay_Profiler_FrameRateWithFG") : L"Overlay_Profiler_FrameRate");
		ImGui::TextDisabled("%s", fpsLabel.c_str());
		ImGui::PushFont(_fontMonoNumbers);
		{
			ImGui::SetWindowFontScale(heroZoomFps);
			ImGui::TextUnformatted(fpsText.c_str());
			ImGui::SetWindowFontScale(1.0f);
		}
		ImGui::PopFont();
		if (renderer.HasFrameGeneration()) {
			const std::string genText = rate.totalKnown ? fmt::format("+{} FPS", rate.generated) : std::string("--");
			ImGui::TextDisabled("%s", fmt::format(fmt::runtime(_GetResourceString(L"Overlay_Profiler_FGGeneratedShort")), genText).c_str());
		} else if (options.IsStatisticsForDynamicDetectionEnabled() &&
			options.duplicateFrameDetectionMode == DuplicateFrameDetectionMode::Dynamic) {
			const auto statistics = renderer.FrameSource().GetStatisticsForDynamicDetection();
			ImGui::TextDisabled("%u/%u (%.0f%%)", statistics.first, statistics.second,
				statistics.second == 0 ? 0.0f : statistics.first * 100.0f / statistics.second);
		} else {
			ImGui::PushFont(_fontMonoNumbers);
			ImGui::TextDisabled("%s", fps > 0 ? fmt::format("{:.1f} ms", 1000.0f / float(fps)).c_str() : "-- ms");
			ImGui::PopFont();
		}
		ImGui::EndChild();
		ImGui::PopStyleColor();
		if (renderer.HasFrameGeneration() && ImGui::IsItemHovered()) {
			std::string tip;
			if (submittedRate) {
				tip = _GetResourceString(L"Overlay_FG_SubmittedRateHelp");
			}
			if (rate.idleSubmissions > 0) {
				if (!tip.empty()) tip += "\n";
				tip += fmt::format("{}: {}", _GetResourceString(L"Overlay_FG_IdleSubmissions"), rate.idleSubmissions);
			}
			if (!tip.empty()) {
				_imguiImpl.Tooltip(tip.c_str(), profilerScale);
			}
		}

		ImGui::TableNextColumn();
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.15f, 0.16f, 0.185f, 0.85f));
		ImGui::BeginChild("##heroGpu", ImVec2(0.0f, heroCardH), ImGuiChildFlags_Borders, childFlags);
		ImGui::SetWindowFontScale(1.0f);
		const float gpuTopPad = std::floor((sharedContentH - gpuContentH) * 0.5f);
		if (gpuTopPad > 0.0f) {
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + gpuTopPad);
		}
		ImGui::TextDisabled("%s", _GetResourceString(L"Overlay_Profiler_TotalEffects").c_str());
		ImGui::PushFont(_fontMonoNumbers);
		{
			ImGui::SetWindowFontScale(heroZoomGpu);
			ImGui::TextUnformatted(gpuText.c_str());
			ImGui::SetWindowFontScale(1.0f);
		}
		ImGui::PopFont();
		const bool hasBudget = _profilerTimingKnown && fps > 0;
		const float budgetMs = hasBudget ? (1000.0f / float(fps)) : 0.0f;
		const float budgetPct = hasBudget ? std::min(999.0f, effectsTotalTime * float(fps) * 0.1f) : 0.0f;
		const ImU32 budgetBarCol = budgetPct >= 95.0f ? IM_COL32(235, 87, 87, 235) :
			budgetPct >= 70.0f ? IM_COL32(242, 180, 56, 235) : IM_COL32(82, 196, 126, 230);
		bool budgetHovered = false;
		ImGui::SetWindowFontScale(budgetFontScale);
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(style.ItemSpacing.x, barGapY));
		if (hasBudget) {
			const float rowStartX = ImGui::GetCursorPosX();
			const float rowAvailW = ImGui::GetContentRegionAvail().x;
			const std::string budgetLabel = fmt::format(
				fmt::runtime(_GetResourceString(L"Overlay_Profiler_FrameBudget")), budgetPct);
			if (budgetPct >= 95.0f) {
				ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.42f, 1.0f), "%s", budgetLabel.c_str());
			} else if (budgetPct >= 70.0f) {
				ImGui::TextColored(ImVec4(0.95f, 0.74f, 0.28f, 1.0f), "%s", budgetLabel.c_str());
			} else {
				ImGui::TextDisabled("%s", budgetLabel.c_str());
			}
			budgetHovered |= ImGui::IsItemHovered();
			const float labelEndX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetScrollX();
			const std::string capBudgetStr = fmt::format("/{:.1f}ms", budgetMs);
			ImGui::PushFont(_fontMonoNumbers);
			const float capBudgetW = ImGui::CalcTextSize(capBudgetStr.c_str()).x;
			const float capBudgetX = rowStartX + rowAvailW - capBudgetW;
			if (capBudgetX > labelEndX + 4.0f * profilerScale) {
				ImGui::SameLine(0.0f, 0.0f);
				ImGui::SetCursorPosX(capBudgetX);
				ImGui::TextDisabled("%s", capBudgetStr.c_str());
				budgetHovered |= ImGui::IsItemHovered();
			}
			ImGui::PopFont();
		} else {
			ImGui::TextDisabled("%s", renderer.FrameSource().Name());
		}
		ImGui::PopStyleVar();
		ImGui::SetWindowFontScale(1.0f);
		{
			const ImVec2 p0 = ImGui::GetCursorScreenPos();
			const float barW = std::max(10.0f, ImGui::GetContentRegionAvail().x);
			ImGui::Dummy(ImVec2(barW, heroBarH));
			budgetHovered |= ImGui::IsItemHovered();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			dl->AddRectFilled(p0, { p0.x + barW, p0.y + heroBarH }, IM_COL32(255, 255, 255, 24), heroBarH * 0.5f);
			if (hasBudget && budgetPct > 0.0f) {
				const float fillRatio = std::clamp(budgetPct / 100.0f, 0.0f, 1.0f);
				dl->AddRectFilled(p0, { p0.x + barW * fillRatio, p0.y + heroBarH }, budgetBarCol, heroBarH * 0.5f);
			}
		}
		ImGui::EndChild();
		ImGui::PopStyleColor();
		if (hasBudget && (budgetHovered || ImGui::IsItemHovered())) {
			const std::string tip = fmt::format(
				"{:.2f} ms / {:.2f} ms ({:.0f}% @ {} FPS)",
				effectsTotalTime, budgetMs, budgetPct, fps);
			_imguiImpl.Tooltip(tip.c_str(), profilerScale);
		}
		ImGui::EndTable();
	}

	// 2. GPU Hardware Telemetry Strip (Name + Capture | Usage %, Temp C, Power %)
	ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.145f, 0.153f, 0.175f, 0.78f));
	ImGui::BeginChild("##gpuTelemetryCard", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders, childFlags);
	{
		const float headerStartX = ImGui::GetCursorPosX();
		const char* capName = renderer.FrameSource().Name();
		const float capW = ImGui::CalcTextSize(capName).x;
		const float availW = ImGui::GetContentRegionAvail().x;
		const float gpuMaxW = std::max(40.0f * profilerScale, availW - capW - style.ItemSpacing.x * 1.5f);
		ImGui::PushTextWrapPos(headerStartX + gpuMaxW);
		ImGui::TextUnformatted(_hardwareInfo.gpuName.c_str());
		ImGui::PopTextWrapPos();
		if (ImGui::IsItemHovered() && ImGui::CalcTextSize(_hardwareInfo.gpuName.c_str()).x > gpuMaxW) {
			_imguiImpl.Tooltip(_hardwareInfo.gpuName.c_str(), profilerScale);
		}
		const float gpuEndX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetScrollX();
		if (gpuEndX + style.ItemSpacing.x + capW <= headerStartX + availW) {
			ImGui::SameLine(0.0f, 0.0f);
			ImGui::SetCursorPosX(headerStartX + availW - capW);
		}
		ImGui::TextDisabled("%s", capName);
	}
	if (ImGui::BeginTable("##gpuTelBars", 3, ImGuiTableFlags_SizingStretchSame)) {
		auto drawMiniMetric = [&](const char* label, const std::string& valueStr, float ratio, ImU32 barCol, const std::string& tip) {
			ImGui::TableNextColumn();
			const float colStartX = ImGui::GetCursorPosX();
			const float colAvailW = ImGui::GetContentRegionAvail().x;
			ImGui::TextDisabled("%s", label);
			bool cellHovered = ImGui::IsItemHovered();
			const float labelEndX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetScrollX();
			ImGui::PushFont(_fontMonoNumbers);
			const float vw = ImGui::CalcTextSize(valueStr.c_str()).x;
			const float valueX = colStartX + colAvailW - vw;
			if (valueX > labelEndX + 2.0f * profilerScale) {
				ImGui::SameLine(0.0f, 0.0f);
				ImGui::SetCursorPosX(valueX);
			}
			ImGui::TextUnformatted(valueStr.c_str());
			cellHovered |= ImGui::IsItemHovered();
			ImGui::PopFont();
			const ImVec2 p0 = ImGui::GetCursorScreenPos();
			const float barW = std::max(10.0f, ImGui::GetContentRegionAvail().x);
			const float barH = std::max(3.0f, 3.5f * profilerScale);
			ImGui::Dummy(ImVec2(barW, barH));
			cellHovered |= ImGui::IsItemHovered();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			dl->AddRectFilled(p0, { p0.x + barW, p0.y + barH }, IM_COL32(255, 255, 255, 24), barH * 0.5f);
			if (ratio > 0.0f) {
				dl->AddRectFilled(p0, { p0.x + barW * std::clamp(ratio, 0.0f, 1.0f), p0.y + barH }, barCol, barH * 0.5f);
			}
			if (!tip.empty() && cellHovered) {
				_imguiImpl.Tooltip(tip.c_str(), profilerScale);
			}
		};
		ImGui::TableNextRow();
		// Usage %
		const float usageVal = gpuTel.usagePercent.value_or(-1.0f);
		const ImU32 usageCol = usageVal >= 90.0f ? IM_COL32(235, 87, 87, 235) :
			usageVal >= 80.0f ? IM_COL32(242, 180, 56, 235) : IM_COL32(76, 194, 255, 230);
		drawMiniMetric(_GetResourceString(L"Overlay_Profiler_GpuUsage").c_str(),
			usageVal >= 0.0f ? fmt::format("{:.0f}%", usageVal) : "--",
			usageVal >= 0.0f ? usageVal / 100.0f : 0.0f, usageCol, {});

		// Temperature C
		const float tempVal = gpuTel.temperatureC.value_or(-1.0f);
		const ImU32 tempCol = tempVal >= 86.0f ? IM_COL32(235, 87, 87, 235) :
			tempVal >= 78.0f ? IM_COL32(242, 180, 56, 235) : IM_COL32(82, 196, 126, 230);
		drawMiniMetric(_GetResourceString(L"Overlay_Profiler_GpuTemp").c_str(),
			tempVal >= 0.0f ? fmt::format("{:.0f}\xC2\xB0""C", tempVal) : "--",
			tempVal >= 0.0f ? tempVal / 100.0f : 0.0f, tempCol, {});

		// Power W primary (with % bar & warning colors when power limit is known)
		std::string powerStr = "--";
		float powerRatio = 0.0f;
		ImU32 powerCol = IM_COL32(158, 134, 255, 230);
		std::string powerTip;
		if (gpuTel.powerWatts) {
			const float watts = *gpuTel.powerWatts;
			powerStr = watts < 10.0f ? fmt::format("{:.1f}W", watts) : fmt::format("{:.0f}W", watts);
			if (gpuTel.powerLimitWatts && *gpuTel.powerLimitWatts > 0.0f) {
				const float limitW = *gpuTel.powerLimitWatts;
				const float pp = gpuTel.powerPercent.value_or(std::clamp(watts * 100.0f / limitW, 0.0f, 150.0f));
				powerRatio = pp / 100.0f;
				if (pp >= 100.0f) powerCol = IM_COL32(235, 87, 87, 235);
				else if (pp >= 90.0f) powerCol = IM_COL32(242, 180, 56, 235);
				powerTip = fmt::format("{:.1f} W / {:.0f} W ({:.0f}%)", watts, limitW, pp);
			} else {
				// No power limit available: show subtle neutral bar without a misleading fixed denominator.
				powerRatio = 1.0f;
				powerCol = IM_COL32(158, 134, 255, 110);
				powerTip = fmt::format("{:.1f} W", watts);
			}
		} else if (gpuTel.powerPercent) {
			const float pp = *gpuTel.powerPercent;
			powerStr = fmt::format("{:.0f}%", pp);
			powerRatio = pp / 100.0f;
			if (pp >= 100.0f) powerCol = IM_COL32(235, 87, 87, 235);
			else if (pp >= 90.0f) powerCol = IM_COL32(242, 180, 56, 235);
		}
		drawMiniMetric(_GetResourceString(L"Overlay_Profiler_GpuPower").c_str(),
			powerStr, powerRatio, powerCol, powerTip);

		ImGui::EndTable();
	}
	{
		const bool hintsEnabled = _overlayOptions && _overlayOptions->profiler.showGpuHeadroomHints && _hasHeavyAiOrFgEffect;
		const bool wasHintActive = _highGpuHeadroomHintActive;
		const auto now = _lastProfilerDrawTime;
		const bool highLoad = gpuTel.valid && gpuTel.usagePercent && *gpuTel.usagePercent >= 90.0f;
		if (!hintsEnabled) {
			_highGpuUsageSince.reset();
			_profilerHintDeadline = {};
			_highGpuHeadroomHintActive = false;
		} else if (_highGpuHeadroomHintActive) {
			if (highLoad) {
				_profilerHintDeadline = now + 15s;
			}
			if (now >= _profilerHintDeadline) {
				_highGpuHeadroomHintActive = false;
				_profilerHintDeadline = {};
				_highGpuUsageSince.reset();
			}
		} else if (highLoad) {
			if (!_highGpuUsageSince) {
				_highGpuUsageSince = now;
			} else if (now - *_highGpuUsageSince >= 3s) {
				_highGpuHeadroomHintActive = true;
				_profilerHintDeadline = now + 15s;
				_highGpuUsageSince.reset();
			}
		} else {
			_highGpuUsageSince.reset();
		}
		if (_highGpuHeadroomHintActive != wasHintActive) {
			needRedraw = true;
		}
		if (_highGpuHeadroomHintActive) {
			ImGui::Spacing();
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.74f, 0.28f, 1.0f));
			ImGui::TextWrapped("%s", _GetResourceString(L"Overlay_Profiler_GpuHeadroomHint").c_str());
			ImGui::PopStyleColor();
			if (!_overlayOptions->profiler.clickThrough) {
				ImGui::Spacing();
				ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * profilerScale, 2.0f * profilerScale));
				ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * profilerScale);
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.95f, 0.72f, 0.24f, 0.16f));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.95f, 0.72f, 0.24f, 0.30f));
				ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.95f, 0.72f, 0.24f, 0.42f));
				ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.95f, 0.72f, 0.24f, 0.40f));
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.84f, 0.46f, 1.0f));
				if (ImGui::SmallButton(StrHelper::Concat(_GetResourceString(L"Overlay_GpuHeadroom_Dismiss"), "##profGpuHintDismiss").c_str())) {
					_DismissGpuHeadroomHints();
					needRedraw = true;
				}
				ImGui::PopStyleColor(5);
				ImGui::PopStyleVar(2);
			}
		}
	}
	ImGui::EndChild();
	ImGui::PopStyleColor();

	if (renderer.HasFrameGeneration() && renderer.IsWaitingForNewContent()) {
		ImGui::TextWrapped("%s", _GetResourceString(L"Overlay_FG_Waiting").c_str());
	}

	// Developer pass-level toggle integrated cleanly into Effect Timings header
	const bool hasDeveloperContent = options.IsDeveloperMode() && std::ranges::any_of(
		effectDrawInfos, [](const auto& effect) { return effect.passTimings.size() > 1; });
	bool showPasses = hasDeveloperContent && _overlayOptions->profiler.showPasses;

#ifdef MP_DEBUG_INFO_ON_OVERLAY
	const bool showDebugSection = !_overlayOptions->profiler.clickThrough || _overlayOptions->profiler.debugExpanded;
	if (showDebugSection) {
		ImGui::Spacing();
	}
	if (showDebugSection && _DrawProfilerHeader("调试信息", _overlayOptions->profiler.debugExpanded)) {
		ImGui::TextUnformatted(StrHelper::Concat("源矩形: ",
			RectToStr(renderer.SrcRect())).c_str());
		ImGui::TextUnformatted(StrHelper::Concat("目标矩形: ",
			RectToStr(renderer.DestRect())).c_str());
		ImGui::TextUnformatted(StrHelper::Concat("渲染矩形: ",
			RectToStr(ScalingWindow::Get().RendererRect())).c_str());
		RECT scalingWndRect;
		GetWindowRect(ScalingWindow::Get().Handle(), &scalingWndRect);
		ImGui::TextUnformatted(StrHelper::Concat("缩放窗口矩形: ",
			RectToStr(scalingWndRect)).c_str());

		bool isTopMost = GetWindowExStyle(ScalingWindow::Get().Handle()) & WS_EX_TOPMOST;
		ImGui::TextUnformatted(
			StrHelper::Concat("缩放窗口置顶: ", isTopMost ? "是" : "否").c_str());

		const auto* dbgCursor = ScalingWindow::Get().TryGetCursorManager();
		ImGui::TextUnformatted(StrHelper::Concat("已捕获光标: ",
			(dbgCursor && dbgCursor->IsCursorCaptured()) ? "是" : "否").c_str());

		RECT cursorClip;
		GetClipCursor(&cursorClip);
		ImGui::TextUnformatted(StrHelper::Concat("光标限制区域: ",
			RectToStr(cursorClip)).c_str());
	}
#endif

	// 效果渲染用时
	const bool showTimingsSection = !_overlayOptions->profiler.clickThrough || _overlayOptions->profiler.timingsExpanded;
	if (showTimingsSection) {
		ImGui::Spacing();
	}
	const std::string& timingsStr = _GetResourceString(L"Overlay_Profiler_Timings");
	if (showTimingsSection && _DrawProfilerHeader(timingsStr.c_str(), _overlayOptions->profiler.timingsExpanded)) {
		if (hasDeveloperContent) {
			const std::string& buttonStr = _GetResourceString(showPasses
				? L"Overlay_Profiler_Timings_SwitchToEffects"
				: L"Overlay_Profiler_Timings_SwitchToPasses");
			if (ImGui::SmallButton(buttonStr.c_str())) {
				showPasses = !showPasses;
				_overlayOptions->profiler.showPasses = showPasses;
				_profilerSettingsDirty = true;
				needRedraw = true;
			}
		}
		if (!profile.gpuAvailable) ImGui::TextDisabled("%s", _GetResourceString(L"Overlay_Profiler_TimingUnavailable").c_str());
		if (hasUnmeasuredFG) {
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			ImGui::TextWrapped("%s", _GetResourceString(L"Overlay_Profiler_FGCaveatSummary").c_str());
			ImGui::PopStyleColor();
			if (ImGui::IsItemHovered()) {
				_imguiImpl.Tooltip(_GetResourceString(L"Overlay_FG_UnmeasuredTiming").c_str(), profilerScale);
			}
		}

		SmallVector<ImColor, 4> colors;
		colors.reserve(_timelineColors.size() + 1);
		if (showPasses) {
			uint32_t i = 0;
			for (const _EffectDrawInfo& drawInfo : effectDrawInfos) {
				if (drawInfo.passTimings.size() == 1) {
					colors.push_back(OverlayHelper::TIMELINE_COLORS[_timelineColors[i]]);
					++i;
					continue;
				}

				++i;
				for (uint32_t j = 0; j < drawInfo.passTimings.size(); ++j) {
					colors.push_back(OverlayHelper::TIMELINE_COLORS[_timelineColors[i]]);
					++i;
				}
			}
		} else {
			size_t i = 0;
			for (const _EffectDrawInfo& drawInfo : effectDrawInfos) {
				colors.push_back(OverlayHelper::TIMELINE_COLORS[_timelineColors[i]]);

				++i;
				if (drawInfo.passTimings.size() > 1) {
					i += drawInfo.passTimings.size();
				}
			}
		}
		const ImColor flowColor(0, 172, 193, 255);
		constexpr int FLOW_TIMELINE_IDX = -2;
		const auto opticalFlowMethodKey = [](OpticalFlowMethod method) noexcept -> std::wstring_view {
			switch (method) {
			case OpticalFlowMethod::Nvidia: return L"Motion_Method_Nvidia";
			case OpticalFlowMethod::LaminarDis: return L"Motion_Method_LaminarDis";
			case OpticalFlowMethod::LaminarCpmLk: return L"Motion_Method_LaminarCpmLk";
			case OpticalFlowMethod::Amd:
			default: return L"Motion_Method_Amd";
			}
		};
		const std::string flowLabel = hasOpticalFlowTiming
			? fmt::format(fmt::runtime(_GetResourceString(L"Overlay_Profiler_OpticalFlow")),
				_GetResourceString(opticalFlowMethodKey(profile.opticalFlowMethod)))
			: std::string{};

		if (nEffect > 1 || showPasses || hasOpticalFlowTiming) {
			ImGui::Spacing();
			ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(0, 0));
			ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.5f, 0.5f));
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(5 * profilerScale, 5 * profilerScale));
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));

			if (effectsTotalTime > FLOAT_EPSILON<float>) {
				if (showPasses) {
					uint32_t visiblePassCount = hasOpticalFlowTiming ? 1u : 0u;
					for (const _EffectDrawInfo& drawInfo : effectDrawInfos) {
						for (float t : drawInfo.passTimings) {
							if (t >= FLOAT_EPSILON<float>) ++visiblePassCount;
						}
					}
					if (visiblePassCount > 0 && ImGui::BeginTable("timeline", (int)visiblePassCount)) {
						uint32_t passColorIdx = 0;
						for (const _EffectDrawInfo& drawInfo : effectDrawInfos) {
							for (uint32_t j = 0, end = (uint32_t)drawInfo.passTimings.size(); j < end; ++j) {
								const float t = drawInfo.passTimings[j];
								if (t >= FLOAT_EPSILON<float>) {
									ImGui::TableSetupColumn(
										std::to_string(passColorIdx).c_str(),
										ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_NoReorder,
										t / effectsTotalTime
									);
								}
								++passColorIdx;
							}
						}
						if (hasOpticalFlowTiming) {
							ImGui::TableSetupColumn("flow",
								ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_NoReorder,
								_latestAvgOpticalFlowTiming / effectsTotalTime);
						}

						ImGui::TableNextRow();

						passColorIdx = 0;
						for (const _EffectDrawInfo& drawInfo : effectDrawInfos) {
							for (uint32_t j = 0, end = (uint32_t)drawInfo.passTimings.size(); j < end; ++j) {
								const float t = drawInfo.passTimings[j];
								if (t >= FLOAT_EPSILON<float>) {
									ImGui::TableNextColumn();
									std::string name;
									if (drawInfo.passTimings.size() == 1) {
										name = std::string(GetEffectDisplayName(*drawInfo.desc));
									} else if (nEffect == 1) {
										name = drawInfo.desc->passes[j].desc;
									} else {
										name = StrHelper::Concat(
											GetEffectDisplayName(*drawInfo.desc), "/",
											drawInfo.desc->passes[j].desc
										);
									}
									if (_DrawTimelineItem(itemId, colors[passColorIdx], profilerScale, name, t,
										effectsTotalTime, _profilerSelectedIdx == (int)passColorIdx)) {
										needRedraw = true;
									}
								}
								++passColorIdx;
							}
						}
						if (hasOpticalFlowTiming) {
							ImGui::TableNextColumn();
							if (_DrawTimelineItem(itemId, flowColor, profilerScale, flowLabel,
								_latestAvgOpticalFlowTiming, effectsTotalTime, _profilerSelectedIdx == FLOW_TIMELINE_IDX)) {
								needRedraw = true;
							}
						}

						ImGui::EndTable();
					}
				} else {
					uint32_t visibleEffectCount = hasOpticalFlowTiming ? 1u : 0u;
					for (uint32_t i = 0; i < nEffect; ++i) {
						if (effectDrawInfos[i].totalTime >= FLOAT_EPSILON<float>) ++visibleEffectCount;
					}
					if (visibleEffectCount > 0 && ImGui::BeginTable("timeline", (int)visibleEffectCount)) {
						for (uint32_t i = 0; i < nEffect; ++i) {
							if (effectDrawInfos[i].totalTime < FLOAT_EPSILON<float>) {
								continue;
							}

							ImGui::TableSetupColumn(
								std::to_string(i).c_str(),
								ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_NoReorder,
								effectDrawInfos[i].totalTime / effectsTotalTime
							);
						}
						if (hasOpticalFlowTiming) {
							ImGui::TableSetupColumn("flow",
								ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_NoReorder,
								_latestAvgOpticalFlowTiming / effectsTotalTime);
						}

						ImGui::TableNextRow();

						for (uint32_t i = 0; i < nEffect; ++i) {
							auto& drawInfo = effectDrawInfos[i];
							if (drawInfo.totalTime < FLOAT_EPSILON<float>) {
								continue;
							}

							ImGui::TableNextColumn();
							if (_DrawTimelineItem(
								itemId,
								colors[i],
								profilerScale,
								drawInfo.label,
								drawInfo.totalTime,
								effectsTotalTime,
								_profilerSelectedIdx == (int)i
							)) {
								needRedraw = true;
							}
						}
						if (hasOpticalFlowTiming) {
							ImGui::TableNextColumn();
							if (_DrawTimelineItem(itemId, flowColor, profilerScale, flowLabel,
								_latestAvgOpticalFlowTiming, effectsTotalTime, _profilerSelectedIdx == FLOW_TIMELINE_IDX)) {
								needRedraw = true;
							}
						}

						ImGui::EndTable();
					}
				}
			} else {
				// 还未统计出时间时渲染占位
				if (ImGui::BeginTable("timeline", 1)) {
					ImGui::TableSetupColumn("0", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_NoReorder);
					ImGui::TableNextRow();
					ImGui::TableNextColumn();

					const ImU32 color = ImGui::GetColorU32(ImGuiCol_FrameBg);
					ImGui::PushStyleColor(ImGuiCol_HeaderActive, color);
					ImGui::PushStyleColor(ImGuiCol_HeaderHovered, color);
					ImGui::PushStyleColor(ImGuiCol_Header, color);
					ImGui::Selectable("");
					ImGui::PopStyleColor(3);

					ImGui::EndTable();
				}
			}

			ImGui::PopStyleVar(4);

			ImGui::Spacing();
		}

		const int prevSelectedIdx = _profilerSelectedIdx;
		_profilerSelectedIdx = -1;

		if (ImGui::BeginTable("timings", 1, ImGuiTableFlags_PadOuterX)) {
			ImGui::TableSetupColumn(nullptr, ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_NoReorder);

			const bool singleTimingItem = (nEffect == 1 && !hasOpticalFlowTiming);
			int idx = 0;
			for (const _EffectDrawInfo& effectDesc : effectDrawInfos) {
				int idxBegin = idx;

				std::span<const ImColor> colorSpan;
				if (!showPasses || effectDesc.passTimings.size() == 1) {
					colorSpan = std::span(colors.begin() + idx, colors.begin() + idx + 1);
					++idx;
				} else {
					colorSpan = std::span(colors.begin() + idx, colors.begin() + idx + effectDesc.passTimings.size());
					idx += (int)effectDesc.passTimings.size();
				}

				int hovered = _DrawEffectTimings(itemId, effectDesc, showPasses, colorSpan, singleTimingItem, profilerScale);
				if (hovered >= 0) {
					_profilerSelectedIdx = idxBegin + hovered;
					if (effectDesc.isExternal) {
						std::string tip;
						if (effectDesc.subFrames > 1) {
							tip = fmt::format(fmt::runtime(_GetResourceString(L"Overlay_Profiler_FGSubFrameTip")),
								effectDesc.totalTime, effectDesc.totalTime / float(effectDesc.subFrames));
						}
						if (effectDesc.isEstimated) {
							if (!tip.empty()) tip += "\n";
							tip += _GetResourceString(L"Overlay_Profiler_FGEstimatedTip");
						}
						if (!tip.empty()) _imguiImpl.Tooltip(tip.c_str(), profilerScale);
					}
				}
			}
			if (hasOpticalFlowTiming) {
				if (_DrawTimingItem(itemId, flowLabel.c_str(), &flowColor, _latestAvgOpticalFlowTiming, false, profilerScale)) {
					_profilerSelectedIdx = FLOW_TIMELINE_IDX;
				}
			}

			ImGui::EndTable();
		}
		if (_profilerSelectedIdx != prevSelectedIdx) {
			needRedraw = true;
		}

		if (nEffect > 1 || hasOpticalFlowTiming) {
			ImGui::Separator();

			if (ImGui::BeginTable("total", 1, ImGuiTableFlags_PadOuterX)) {
				ImGui::TableSetupColumn(nullptr, ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoResize | ImGuiTableColumnFlags_NoReorder);

				_DrawTimingItem(itemId, _GetResourceString(hasUnmeasuredFG ? L"Overlay_FG_MeasuredTotal" : L"Overlay_Profiler_Timings_Total").c_str(), nullptr, effectsTotalTime, false, profilerScale);

				ImGui::EndTable();
			}
		}
	}

	if (_DrawProfilerGraphs(profile)) needRedraw = true;

	if (_overlayOptions->profiler.clickThrough && !_overlayOptions->profiler.compactHud) {
		const float currentHeight = ImGui::GetWindowSize().y;
		if (currentHeight != _lastProfilerLockedHeight) {
			_lastProfilerLockedHeight = currentHeight;
			needRedraw = true;
		}
	} else {
		_lastProfilerLockedHeight = -1.0f;
	}

	ImGui::End();
	return needRedraw;
}

const std::string& OverlayDrawer::_GetResourceString(const std::wstring_view& key) noexcept {
	static LocalizedStringCache cache;
	return cache.Get(key, [](std::wstring_view name) {
		return StrHelper::UTF16ToUTF8(ScalingWindow::Get().GetLocalizedString(name));
	});
}

float OverlayDrawer::_CalcToolbarAlpha() const noexcept {
	if (ScalingWindow::Get().IsResizingOrMoving()) {
		// 调整缩放窗口大小时不能按需渲染，所以不要改变工具栏透明度
		return _lastToolbarAlpha;
	}

	// 3D 游戏模式下禁用顶部/底部悬停自动唤出，仅通过快捷键进入交互模式；固定后可保留只读状态栏
	if (ScalingWindow::Get().Options().Is3DGameMode()) {
		return (_is3DInteractiveOverlay || _isToolbarPinned) ? 1.0f : 0.0f;
	}

	// 鼠标被工具栏中的按钮捕获时不要隐藏工具栏
	if (_isToolbarPinned || _isToolbarItemActive || _toolbarPlacement.IsDragging()) {
		return 1.0f;
	}

	std::optional<ImVec4> windowRect = _imguiImpl.GetWindowRect(TOOLBAR_WINDOW_ID);
	if (!windowRect) {
		return 0.0f;
	}

	// Both docks clip the outer rounded edge. Use only the visible rectangle
	// for reveal distance, rather than extending the bottom hit zone offscreen.
	windowRect->y = std::max(0.0f, windowRect->y);
	windowRect->w = std::min(ImGui::GetIO().DisplaySize.y, windowRect->w);

	// ImGui::GetIO().MousePos 在调整缩放窗口大小或鼠标被前台窗口捕获时不是真实位置，这里应重新计算
	POINT cursorPos{};
	if (const CursorManager* cm = ScalingWindow::Get().TryGetCursorManager()) {
		cursorPos = cm->CursorPos();
	} else if (!GetCursorPos(&cursorPos)) {
		return 0.0f;
	}
	const RECT& destRect = ScalingWindow::Get().Renderer().DestRect();
	const float cursorX = float(cursorPos.x - destRect.left);
	const float cursorY = float(cursorPos.y - destRect.top);

	// 计算离边或角最短的距离
	float dist = 0;
	if (cursorX < windowRect->x) {
		if (cursorY < windowRect->y) {
			dist = std::hypot(windowRect->x - cursorX, windowRect->y - cursorY);
		} else if (cursorY > windowRect->w) {
			dist = std::hypot(windowRect->x - cursorX, cursorY - windowRect->w);
		} else {
			dist = windowRect->x - cursorX;
		}
	} else if (cursorX > windowRect->z) {
		if (cursorY < windowRect->y) {
			dist = std::hypot(cursorX - windowRect->z, windowRect->y - cursorY);
		} else if (cursorY > windowRect->w) {
			dist = std::hypot(cursorX - windowRect->z, cursorY - windowRect->w);
		} else {
			dist = cursorX - windowRect->z;
		}
	} else {
		if (cursorY < windowRect->y) {
			dist = windowRect->y - cursorY;
		} else if (cursorY > windowRect->w) {
			dist = cursorY - windowRect->w;
		} else {
			dist = 0;
		}
	}
	dist /= _dpiScale;

	return (40.0f - std::clamp(dist - 10.0f, 0.0f, 40.0f)) / 40.0f;
}

void OverlayDrawer::Set3DInteractiveOverlay(bool active) noexcept {
	_is3DInteractiveOverlay = active;
	_overlayDirty = true;
	_SyncGpuTelemetryActive();
}

void OverlayDrawer::_FlushDirtyOverlaySettings() noexcept {
	if ((_effectParametersWindowLayoutDirty || _profilerWindowLayoutDirty || _profilerSettingsDirty) &&
		(!ImGui::GetCurrentContext() || !ImGui::IsAnyMouseDown())) {
		const ScalingWindow& scalingWindow = ScalingWindow::Get();
		const ScalingOptions& options = scalingWindow.Options();
		if (options.save) options.save(options, scalingWindow.Handle());
		_effectParametersWindowLayoutDirty = false;
		_profilerWindowLayoutDirty = false;
		_profilerSettingsDirty = false;
	}
}

void OverlayDrawer::_ClearStatesIfNoVisibleWindow() noexcept {
	_SyncGpuTelemetryActive();
	if (AnyVisibleWindow()) {
		return;
	}

	ClearStates();
}

void OverlayDrawer::SetGpuTelemetryMonitor(
	GpuTelemetryMonitor* monitor,
	std::function<void()> onActiveChanged
) noexcept {
	_sharedGpuTelemetry = monitor;
	_onGpuTelemetryActiveChanged = std::move(onActiveChanged);
	_lastSyncedTelemetryNeeded.reset();
	_lastSyncedTelemetryProactiveOnly = false;
	if (_sharedGpuTelemetry) {
		_gpuTelemetry.SetActive(false);
	}
	_SyncGpuTelemetryActive();
}

bool OverlayDrawer::_NeedsInteractiveGpuTelemetry() const noexcept {
	if (_isProfilerVisible) return true;
	if (!_isToolbarVisible) return false;
	return _isToolbarPinned || _lastToolbarAlpha > 0.01f;
}

bool OverlayDrawer::_NeedsProactiveGpuTelemetry() const noexcept {
	if (!_NeedsInteractiveGpuTelemetry()) return false;
	if (!_IsGpuHeadroomToastEligible()) return false;
	if (_gpuToastShowCount >= _GpuHeadroomToastMaxShows()) return false;
	if (_gpuToastVisibleUntil != steady_clock::time_point{}) return false;
	if (_gpuToastCooldownUntil != steady_clock::time_point{} &&
		steady_clock::now() < _gpuToastCooldownUntil) {
		return false;
	}
	return true;
}

bool OverlayDrawer::NeedsGpuTelemetry() const noexcept {
	return _NeedsInteractiveGpuTelemetry() || _NeedsProactiveGpuTelemetry();
}

void OverlayDrawer::_SyncGpuTelemetryActive() const noexcept {
	const bool interactive = _NeedsInteractiveGpuTelemetry();
	const bool proactive = _NeedsProactiveGpuTelemetry();
	const bool needed = interactive || proactive;
	const bool proactiveOnly = !interactive && proactive;
	if (_lastSyncedTelemetryNeeded && *_lastSyncedTelemetryNeeded == needed &&
		_lastSyncedTelemetryProactiveOnly == proactiveOnly) {
		return;
	}
	_lastSyncedTelemetryNeeded = needed;
	_lastSyncedTelemetryProactiveOnly = proactiveOnly;
	if (_onGpuTelemetryActiveChanged) {
		_onGpuTelemetryActiveChanged();
	} else {
		_GpuTelemetry().SetActive(needed);
	}
	if (needed) {
		if (proactiveOnly && !_hasDlssNrAdaptiveEffect) {
			_GpuTelemetry().SetPollInterval(std::chrono::milliseconds(1000));
		} else if (!_onGpuTelemetryActiveChanged) {
			_GpuTelemetry().SetPollInterval(std::chrono::milliseconds(500));
		}
	}
}

uint32_t OverlayDrawer::_GpuHeadroomToastMaxShows() const noexcept {
	const bool is3DNonInteractive = ScalingWindow::Get().Options().Is3DGameMode() && !_is3DInteractiveOverlay;
	return is3DNonInteractive ? 1u : 2u;
}

bool OverlayDrawer::_IsGpuHeadroomToastEligible() const noexcept {
	if (!_NeedsInteractiveGpuTelemetry()) {
		return false;
	}
	if (!_hasHeavyAiOrFgEffect || !_overlayOptions || !_overlayOptions->profiler.showGpuHeadroomHints) {
		return false;
	}
	// Full Profiler displays its own GPU headroom hint inside the GPU card.
	if (_isProfilerVisible && !_overlayOptions->profiler.compactHud) {
		return false;
	}
	if (ScalingWindow::Get().Renderer().IsPassThroughActive()) {
		return false;
	}
	return true;
}

float OverlayDrawer::_CalcGpuToastAlpha(steady_clock::time_point now) const noexcept {
	if (!_IsGpuHeadroomToastEligible()) {
		return 0.0f;
	}
	if (_gpuToastVisibleUntil == steady_clock::time_point{} || now >= _gpuToastVisibleUntil) {
		return 0.0f;
	}
	const float fadeIn = std::clamp(duration<float>(now - _gpuToastStarted).count() / 0.20f, 0.02f, 1.0f);
	const float fadeOut = std::clamp(duration<float>(_gpuToastVisibleUntil - now).count() / 0.25f, 0.0f, 1.0f);
	return std::min(fadeIn, fadeOut);
}

void OverlayDrawer::_PollGpuHeadroomToast(steady_clock::time_point now) const noexcept {
	if (!_IsGpuHeadroomToastEligible()) {
		_gpuToastHighLoadSince.reset();
		if (_gpuToastVisibleUntil != steady_clock::time_point{}) {
			_gpuToastStarted = {};
			_gpuToastVisibleUntil = {};
			_gpuToastCooldownUntil = now + 60s;
			_SyncGpuTelemetryActive();
		}
		return;
	}

	if (_gpuToastVisibleUntil != steady_clock::time_point{}) {
		if (now >= _gpuToastVisibleUntil) {
			_gpuToastStarted = {};
			_gpuToastVisibleUntil = {};
			_gpuToastCooldownUntil = now + 60s;
			_gpuToastHighLoadSince.reset();
			_SyncGpuTelemetryActive();
		}
		return;
	}

	if (_gpuToastShowCount >= _GpuHeadroomToastMaxShows()) {
		_gpuToastHighLoadSince.reset();
		_SyncGpuTelemetryActive();
		return;
	}

	if (_gpuToastCooldownUntil != steady_clock::time_point{}) {
		if (now < _gpuToastCooldownUntil) {
			_gpuToastHighLoadSince.reset();
			return;
		}
		_gpuToastCooldownUntil = {};
		_lastGpuToastPollTime = now;
		_SyncGpuTelemetryActive();
		return;
	}

	if (_lastGpuToastPollTime != steady_clock::time_point{} && now - _lastGpuToastPollTime < 500ms) {
		return;
	}
	_lastGpuToastPollTime = now;

	if (!_NeedsInteractiveGpuTelemetry() && !_hasDlssNrAdaptiveEffect) {
		_GpuTelemetry().SetPollInterval(std::chrono::milliseconds(1000));
	}

	const GpuTelemetrySnapshot snap = _GpuTelemetry().Snapshot();
	if (snap.valid && snap.usagePercent && *snap.usagePercent >= 90.0f) {
		if (!_gpuToastHighLoadSince) {
			_gpuToastHighLoadSince = now;
		} else if (now - *_gpuToastHighLoadSince >= 3s) {
			_gpuToastStarted = now;
			_gpuToastVisibleUntil = now + 10s;
			++_gpuToastShowCount;
			_gpuToastHighLoadSince.reset();
			_SyncGpuTelemetryActive();
		}
	} else {
		_gpuToastHighLoadSince.reset();
	}
}

bool OverlayDrawer::_DrawGpuHeadroomToast() noexcept {
	const auto now = steady_clock::now();
	_PollGpuHeadroomToast(now);
	const float toastAlpha = _CalcGpuToastAlpha(now);
	_lastGpuToastAlpha = toastAlpha;
	if (toastAlpha <= 0.0f) {
		return false;
	}

	const ImVec2 viewport = ImGui::GetIO().DisplaySize;
	const float margin = 12.0f * _dpiScale;
	const float padX = 12.0f * _dpiScale;
	const float padY = 8.0f * _dpiScale;
	const float accentBarW = 3.0f * _dpiScale;
	const float accentGap = 9.0f * _dpiScale;
	const float actionGap = 10.0f * _dpiScale;

	const bool is3DNonInteractive = ScalingWindow::Get().Options().Is3DGameMode() && !_is3DInteractiveOverlay;
	const bool showDismiss = !is3DNonInteractive;

	const std::string& toastText = _GetResourceString(L"Overlay_Toolbar_GpuHeadroomToast");
	const std::string& dismissText = _GetResourceString(L"Overlay_GpuHeadroom_Dismiss");
	const ImVec2 btnPad{ 8.0f * _dpiScale, 3.0f * _dpiScale };
	const ImVec2 dismissTextSize = showDismiss ? ImGui::CalcTextSize(dismissText.c_str()) : ImVec2{};
	const float dismissBtnW = showDismiss ? std::ceil(dismissTextSize.x + btnPad.x * 2.0f) : 0.0f;
	const float dismissBtnH = showDismiss ? std::ceil(dismissTextSize.y + btnPad.y * 2.0f) : 0.0f;

	const float maxCardW = std::max(180.0f * _dpiScale,
		std::min(viewport.x - margin * 2.0f, 540.0f * _dpiScale));
	const float inlineTextMaxW = maxCardW - padX * 2.0f - accentBarW - accentGap -
		(showDismiss ? (actionGap + dismissBtnW) : 0.0f);
	const bool stackDismiss = showDismiss && inlineTextMaxW < 180.0f * _dpiScale;
	const float textWrapW = std::ceil(std::max(80.0f * _dpiScale,
		stackDismiss ? (maxCardW - padX * 2.0f - accentBarW - accentGap) : inlineTextMaxW));
	const ImVec2 textSize = ImGui::CalcTextSize(toastText.c_str(), nullptr, false, textWrapW);

	const float contentW = stackDismiss
		? std::max(textSize.x, dismissBtnW)
		: (textSize.x + (showDismiss ? (actionGap + dismissBtnW) : 0.0f));
	const float contentH = stackDismiss
		? (textSize.y + 6.0f * _dpiScale + dismissBtnH)
		: std::max(textSize.y, showDismiss ? dismissBtnH : 0.0f);

	const float cardW = std::ceil(padX * 2.0f + accentBarW + accentGap + contentW);
	const float cardH = std::ceil(padY * 2.0f + contentH);

	const float toolbarGap = 8.0f * _dpiScale;
	float centerX = viewport.x * 0.5f;
	float posY = 16.0f * _dpiScale;
	float pivotY = 0.0f;
	if (_isToolbarVisible && _lastToolbarAlpha > 0.05f && _stagedToolbarRect) {
		centerX = (_stagedToolbarRect->x + _stagedToolbarRect->z) * 0.5f;
		const bool fitsBelow = _stagedToolbarRect->w + toolbarGap + cardH + margin <= viewport.y;
		const bool fitsAbove = _stagedToolbarRect->y - toolbarGap - cardH - margin >= 0.0f;
		const bool windowed = ScalingWindow::Get().Options().IsWindowedMode();
		const bool dockedBottom = _toolbarPlacement.Target().value_or(_toolbarPlacement.Dock(windowed)) == ToolbarDock::Bottom;
		if ((dockedBottom || !fitsBelow) && fitsAbove) {
			posY = _stagedToolbarRect->y - toolbarGap;
			pivotY = 1.0f;
		} else {
			posY = std::min(_stagedToolbarRect->w + toolbarGap, std::max(margin, viewport.y - cardH - margin));
			pivotY = 0.0f;
		}
	}
	if (viewport.x > cardW + margin * 2.0f) {
		centerX = std::clamp(centerX, cardW * 0.5f + margin, viewport.x - cardW * 0.5f - margin);
	} else {
		centerX = viewport.x * 0.5f;
	}

	ImGui::SetNextWindowSize({ cardW, cardH }, ImGuiCond_Always);
	ImGui::SetNextWindowPos({ std::floor(centerX), std::floor(posY) }, ImGuiCond_Always, { 0.5f, pivotY });
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, toastAlpha);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { padX, padY });
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * _dpiScale);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.118f, 0.122f, 0.135f, _isHdrOverlay ? 1.0f : 0.94f));
	ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.950f, 0.680f, 0.220f, 0.85f));
	ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.955f, 0.960f, 0.975f, 1.00f));

	ImGuiWindowFlags flags =
		ImGuiWindowFlags_NoDecoration |
		ImGuiWindowFlags_NoSavedSettings |
		ImGuiWindowFlags_NoFocusOnAppearing |
		ImGuiWindowFlags_NoNav |
		ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoScrollbar |
		ImGuiWindowFlags_NoScrollWithMouse;
	if (is3DNonInteractive) {
		flags |= ImGuiWindowFlags_NoInputs;
	}

	bool needRedraw = false;
	if (ImGui::Begin("##gpuHeadroomBanner", nullptr, flags)) {
		const ImVec2 winPos = ImGui::GetWindowPos();
		const ImVec2 winSize = ImGui::GetWindowSize();
		const ImU32 accentCol = IM_COL32(242, 178, 58, uint8_t(std::lround(235.0f * toastAlpha)));
		ImGui::GetWindowDrawList()->AddRectFilled(
			{ winPos.x + padX, winPos.y + padY },
			{ winPos.x + padX + accentBarW, winPos.y + winSize.y - padY },
			accentCol, accentBarW * 0.5f);

		const float textStartX = padX + accentBarW + accentGap;
		const float textStartY = stackDismiss
			? padY
			: padY + std::floor(std::max(0.0f, (contentH - textSize.y) * 0.5f));
		ImGui::SetCursorPos({ textStartX, textStartY });
		ImGui::PushTextWrapPos(textStartX + textWrapW + 1.0f);
		ImGui::TextUnformatted(toastText.c_str());
		ImGui::PopTextWrapPos();

		if (showDismiss) {
			if (stackDismiss) {
				ImGui::SetCursorPos({ textStartX, padY + textSize.y + 6.0f * _dpiScale });
			} else {
				const float btnX = textStartX + textSize.x + actionGap;
				const float btnY = padY + std::floor(std::max(0.0f, (contentH - dismissBtnH) * 0.5f));
				ImGui::SetCursorPos({ btnX, btnY });
			}
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, btnPad);
			ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * _dpiScale);
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.950f, 0.720f, 0.240f, 0.16f));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.950f, 0.720f, 0.240f, 0.30f));
			ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.950f, 0.720f, 0.240f, 0.42f));
			ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.950f, 0.720f, 0.240f, 0.45f));
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.980f, 0.840f, 0.460f, 1.00f));
			if (ImGui::Button(StrHelper::Concat(dismissText, "##gpuToastDismiss").c_str(), { dismissBtnW, dismissBtnH })) {
				_DismissGpuHeadroomHints();
				needRedraw = true;
			}
			ImGui::PopStyleColor(5);
			ImGui::PopStyleVar(2);
		}
	}
	ImGui::End();
	ImGui::PopStyleColor(3);
	ImGui::PopStyleVar(4);
	return needRedraw;
}

void OverlayDrawer::_DismissGpuHeadroomHints() noexcept {
	if (_overlayOptions) {
		_overlayOptions->profiler.showGpuHeadroomHints = false;
	}
	_profilerSettingsDirty = true;
	_highGpuUsageSince.reset();
	_profilerHintDeadline = {};
	_highGpuHeadroomHintActive = false;
	_gpuToastHighLoadSince.reset();
	_gpuToastStarted = {};
	_gpuToastVisibleUntil = {};
	_gpuToastCooldownUntil = {};
	_lastGpuToastPollTime = {};
	_lastGpuToastAlpha = 0.0f;
	_overlayDirty = true;
	_SyncGpuTelemetryActive();
}

void OverlayDrawer::_ResetGpuHeadroomHintStates() noexcept {
	_highGpuUsageSince.reset();
	_profilerHintDeadline = {};
	_highGpuHeadroomHintActive = false;
	_gpuToastHighLoadSince.reset();
	_gpuToastStarted = {};
	_gpuToastVisibleUntil = {};
	_gpuToastCooldownUntil = {};
	_lastGpuToastPollTime = {};
	_gpuToastShowCount = 0;
}

bool OverlayDrawer::IsInToolbarRevealZone(POINT screenPoint) const noexcept {
	if (!_isToolbarVisible) return false;
	const RECT& destRect = ScalingWindow::Get().Renderer().DestRect();
	if (screenPoint.x < destRect.left || screenPoint.x >= destRect.right ||
		screenPoint.y < destRect.top || screenPoint.y >= destRect.bottom) {
		return false;
	}
	const float cursorX = float(screenPoint.x - destRect.left);
	const float cursorY = float(screenPoint.y - destRect.top);
	if (std::optional<ImVec4> rect = _imguiImpl.GetWindowRect(TOOLBAR_WINDOW_ID)) {
		const float margin = 52.0f * _dpiScale;
		return cursorX >= rect->x - margin && cursorX <= rect->z + margin &&
			cursorY >= std::max(0.0f, rect->y) - margin &&
			cursorY <= std::min(float(destRect.bottom - destRect.top), rect->w) + margin;
	}
	const bool windowed = ScalingWindow::Get().Options().IsWindowedMode();
	const bool bottom = _toolbarPlacement.Dock(windowed) == ToolbarDock::Bottom;
	const float edgeStrip = 56.0f * _dpiScale;
	const float height = float(destRect.bottom - destRect.top);
	return bottom ? (cursorY >= height - edgeStrip) : (cursorY <= edgeStrip);
}

}
