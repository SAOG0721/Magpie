#pragma once
#include <imgui.h>
#include "SmallVector.h"
#include "ImGuiImpl.h"
#include "ScalingOptions.h"
#include "EffectParameterResetGesture.h"
#include "ProfilerHistory.h"
#include "PresentationFrameRate.h"
#include "OKLabOverlayEditor.h"
#include "GpuTelemetryMonitor.h"
#include <map>

namespace Magpie {

struct EffectDesc;
struct EffectParameterDesc;
struct EffectsProfilerSnapshot;

class OverlayDrawer {
public:
	OverlayDrawer() = default;
	~OverlayDrawer() noexcept;
	OverlayDrawer(const OverlayDrawer&) = delete;
	OverlayDrawer(OverlayDrawer&&) = delete;

	bool Initialize(DeviceResources& deviceResources, OverlayOptions& overlayOptions) noexcept;
	void SetGpuTelemetryMonitor(GpuTelemetryMonitor* monitor, std::function<void()> onActiveChanged = nullptr) noexcept;
	bool NeedsGpuTelemetry() const noexcept;

	bool BuildFrame(
		uint32_t fps,
		const EffectsProfilerSnapshot& profile,
		float hdrWhiteScale
	) noexcept;
	void RenderPrepared(
		POINT drawOffset,
		float hdrWhiteScale
	) noexcept;
	void Draw(
		uint32_t fps,
		const EffectsProfilerSnapshot& profile,
		POINT drawOffset,
		float hdrWhiteScale
	) noexcept;
	void AppendRenderedBounds(POINT drawOffset, std::vector<RECT>& out) const noexcept;
	void ClearStates() noexcept;
	void OnPresentSucceeded() noexcept;
	void OnPresentFailed() noexcept;

	ToolbarState ToolbarState() const noexcept;

	void ToolbarState(Magpie::ToolbarState value) noexcept;

	void InvokeAction(OverlayAction action) noexcept;
	void OnPassThroughActivated() noexcept;
	void OnPassThroughCancelled() noexcept;
	OverlaySessionState CaptureSessionState() const noexcept;
	void RestoreSessionState(const OverlaySessionState& state) noexcept;

	bool AnyVisibleWindow() const noexcept;
	bool CanBackoffPoll() const noexcept;
	bool CanBypassDraw() const noexcept;
	bool CanUseCachedDraw() const noexcept;
	bool DrawCached(POINT drawOffset, float hdrWhiteScale) noexcept;
	bool HasRenderedGeometry() const noexcept { return _lastDrawHadGeometry; }
	bool IsEffectParametersVisible() const noexcept { return _isEffectParametersVisible; }
	bool IsEditingParameters() const noexcept { return _parameterFocusSwitchingEnabled && _parameterPanelState == ParameterPanelState::Edit; }
	bool IsParameterPreviewAt(POINT point) const noexcept {
		return _HasParameterForeground() && _imguiImpl.IsParameterPreviewAt(point);
	}
	HWND ParameterInputHandle() const noexcept { return _hwndParameterInput; }
	bool IsParameterFocusSettling() const noexcept {
		return _HasParameterForeground() && (_parameterInputTransition ||
			std::chrono::steady_clock::now() < _parameterFocusSettlesAt);
	}
	void SuspendParameterInput() noexcept;
	void ReleaseParameterInput() noexcept;
	bool HasHeldParameterInput() const noexcept;
	bool AllowAutomaticSourceFocus() const noexcept { return !IsEditingParameters() && !_parameterFocusFailed; }
	void UpdateParameterInputHost() noexcept;
	bool HandleParameterPreviewEscape(WPARAM message, const KBDLLHOOKSTRUCT& key) noexcept;
	bool IsEffectParameterInputActive() const noexcept {
		return _isEffectParametersVisible && _isEffectParameterInputActive;
	}

	bool MessageHandler(UINT msg, WPARAM wParam, LPARAM lParam,
		std::optional<POINT> overridePoint = std::nullopt) noexcept;
	bool HasPendingInput() const noexcept;
	bool HasUrgentInput() const noexcept;
	bool HasCriticalInput() const noexcept { return _imguiImpl.HasCriticalInput(); }
	bool IsToolbarPinned() const noexcept { return _isToolbarPinned; }
	bool DismissPopupOrTextInput() noexcept { return _imguiImpl.DismissParameterPopup(); }

	bool NeedRedraw(uint32_t fps) const noexcept;

	void UpdateAfterActiveEffectsChanged() noexcept;

	bool IsCursorOnCaptionArea() const noexcept {
		return _isCursorOnCaptionArea && !_toolbarPlacement.IsDragging();
	}
	bool IsToolbarAt(POINT screenPoint) const noexcept;
	bool IsToolbarMoveCursor() const noexcept { return _isToolbarDragHovered || _toolbarPlacement.IsDragging(); }
	bool IsOKLabColorPicking() const noexcept;
	bool WantsNumericKeyInput() const noexcept { return _wantNumericKeyInput.load(std::memory_order_acquire); }
	bool HasOwnedMouseButtons() const noexcept { return _imguiImpl.HasOwnedMouseButtons(); }
	bool IsPointerOverOverlay(POINT screenPoint) const noexcept { return _imguiImpl.OwnsPointerAt(screenPoint); }
	bool IsInToolbarRevealZone(POINT screenPoint) const noexcept;
	void SetVirtualCursor(std::optional<POINT> pos) noexcept { _imguiImpl.SetVirtualCursor(pos); }
	bool Is3DInteractiveOverlay() const noexcept { return _is3DInteractiveOverlay; }
	void Set3DInteractiveOverlay(bool active) noexcept;

private:
	bool _parameterFocusSwitchingEnabled = false;
	std::atomic<bool> _wantNumericKeyInput = false;
	bool _is3DInteractiveOverlay = false;
	void _SetParameterPanelState(ParameterPanelState state, bool returnFocus = true, const char* request = "user action") noexcept;
	void _ToggleParameterPanel() noexcept;
	bool _EnsureParameterInputHost() noexcept;
	void _UpdateParameterPreviewHost() noexcept;
	bool _HasParameterForeground() const noexcept;
	bool _OwnsParameterInput() const noexcept;
	bool _PositionParameterInputHost(const RECT& rect) noexcept;
	void _SyncInheritedParameterKeys() noexcept;
	std::optional<ImGuiInputResult> _HandleParameterInputMessage(
		HWND sourceWindow, UINT message, WPARAM wParam, LPARAM lParam) noexcept;
	bool _BeginParameterInput(const char* request) noexcept;
	void _EndParameterInput(bool returnFocus) noexcept;
	void _FinishParameterInput() noexcept;
	static LRESULT CALLBACK _ParameterInputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
	HWND _hwndParameterInput = nullptr;
	ParameterPanelState _parameterPanelState = ParameterPanelState::Closed;
	ParameterPanelState _pendingParameterPanelState = ParameterPanelState::Edit;
	bool _parameterInputTransition = false;
	bool _parameterInputOwned = false;
	bool _parameterLayerFailed = false;
	bool _parameterHostCanceled = false;
	uint32_t _parameterInputRunId = 0;
	bool _parameterEditPending = false;
	uint32_t _parameterEditRunId = 0;
	std::chrono::steady_clock::time_point _parameterFocusSettlesAt{};
	bool _returnClickPending = false;
	bool _escapePending = false;
	bool _parameterFocusFailed = false;
	bool _parameterResumeClickPending = false;
	bool _previewEscapeOwned = false, _previewEscapeCanClose = false, _previewClosePending = false;
	std::array<bool, 256> _parameterHeldKeys{};
	std::array<bool, 256> _parameterInheritedKeys{};
	uint32_t _parameterHeldButtons = 0;
	bool _BuildFonts() noexcept;
	SmallVector<ImWchar> _BuildFontUI(std::wstring_view language, const std::vector<uint8_t>& fontData) noexcept;
	void _BuildFontIcons(const char* fontPath) noexcept;

	struct _EffectDrawInfo {
		std::string label;
		const EffectDesc* desc = nullptr;
		std::span<const float> passTimings;
		float totalTime = 0.0f;
		uint32_t subFrames = 1;
		bool isExternal = false;
		bool isEstimated = false;
	};

	bool _DrawTimingItem(
		int& itemId,
		const char* text,
		const ImColor* color,
		float time,
		bool isExpanded = false,
		float scale = 1.0f
	) const noexcept;

	int _DrawEffectTimings(
		int& itemId,
		const _EffectDrawInfo& drawInfo,
		bool showPasses,
		std::span<const ImColor> colors,
		bool singleEffect,
		float scale = 1.0f
	) const noexcept;

	bool _DrawTimelineItem(
		int& itemId,
		ImU32 color,
		float scale,
		std::string_view name,
		float time,
		float effectsTotalTime,
		bool selected = false
	);

	bool _DrawToolbar(uint32_t fps, int& itemId) noexcept;
	void _DrawToolbarDockHints(const ToolbarGeometry& geometry) noexcept;

	bool _DrawProfiler(const EffectsProfilerSnapshot& profile, uint32_t fps, int& itemId) noexcept;
	bool _BeginProfilerWindow() noexcept;
	bool _DrawProfilerHeader(const char* label, bool& expanded) noexcept;
	bool _DrawSettingsGearButton(const char* buttonId, float scale) noexcept;
	bool _DrawProfilerGraphs(const EffectsProfilerSnapshot& profile) noexcept;
	void _DrawProfilerGraph(const ProfilerHistory::Plot& plot, int metric, bool available) noexcept;
	bool _DrawEffectParameters(int& itemId) noexcept;
	void _InitEffectParameterValues() noexcept;
	void _SyncEffectParameterValues() noexcept;
	std::vector<EffectOption> _BuildDraftEffectOptions(bool restoreStartupSizing = false) const noexcept;
	bool _RequestEffectParameters(EffectParametersRequestKind kind, bool restoreStartupSizing = false) noexcept;

	const std::string& _GetResourceString(const std::wstring_view& key) noexcept;

	std::string _FormatFrameRate(uint32_t fps) const noexcept;
	float _CalcToolbarAlpha() const noexcept;
	float _CalcComparisonStatusAlpha() const noexcept;
	void _ShowComparisonStatus(bool original) noexcept;
	void _ApplyPassThroughToggle(bool target) noexcept;

	void _ClearStatesIfNoVisibleWindow() noexcept;
	void _FlushDirtyOverlaySettings() noexcept;
	POINT _CurrentCursorPos() const noexcept;
	bool _IsPointerOverInteractive(POINT cursorPos) const noexcept;
	bool _NeedsInteractiveGpuTelemetry() const noexcept;
	bool _NeedsProactiveGpuTelemetry() const noexcept;
	void _SyncGpuTelemetryActive() const noexcept;
	uint32_t _GpuHeadroomToastMaxShows() const noexcept;
	bool _IsGpuHeadroomToastEligible() const noexcept;
	float _CalcGpuToastAlpha(std::chrono::steady_clock::time_point now) const noexcept;
	void _PollGpuHeadroomToast(std::chrono::steady_clock::time_point now) const noexcept;
	bool _DrawGpuHeadroomToast() noexcept;
	void _DismissGpuHeadroomHints() noexcept;
	void _ResetGpuHeadroomHintStates() noexcept;
	GpuTelemetryMonitor& _GpuTelemetry() const noexcept {
		return _sharedGpuTelemetry ? *_sharedGpuTelemetry : _gpuTelemetry;
	}

	OverlayOptions* _overlayOptions = nullptr;
	ImGuiStyle _baseStyle{};
	float _dpiScale = 1.0f;

	ImFont* _fontUI = nullptr; // 普通 UI 文字
	ImFont* _fontMonoNumbers = nullptr; // 普通 UI 文字，但数字部分是等宽的，只支持 ASCII
	ImFont* _fontIcons = nullptr; // 图标字体

	std::chrono::steady_clock::time_point _lastUpdateTime{};
	std::chrono::steady_clock::time_point _lastDrawTime{};
	std::chrono::steady_clock::time_point _lastProfilerDrawTime{};
	uint64_t _profilerGeneration = 0;
	std::array<float, 3> _profilerGraphMax{};
	PresentationProfilerSnapshot _profilerOutputProfile{};
	bool _profilerTimingKnown = false;
	bool _profilerWindowLayoutInitialized = false;
	bool _profilerWindowLayoutDirty = false;
	bool _profilerSettingsDirty = false;
	bool _lastProfilerCompactHud = false;
	bool _lastProfilerClickThrough = false;
	float _lastProfilerLockedHeight = -1.0f;
	ImVec2 _profilerViewport{};
	ImVec2 _profilerViewportOrigin{};
	OverlayWindowRect _profilerWindowRect{};
	// (总计时间, 帧数)
	SmallVector<std::pair<float, uint32_t>, 0> _effectTimingsStatistics;
	SmallVector<float> _lastestAvgEffectTimings;
	std::chrono::steady_clock::time_point _lastExternalTimingsUpdateTime{};
	SmallVector<std::pair<float, uint32_t>, 0> _externalTimingsStatistics;
	SmallVector<float> _latestAvgExternalTimings;
	std::pair<float, uint32_t> _opticalFlowTimingStatistics{};
	float _latestAvgOpticalFlowTiming = 0.0f;
	OpticalFlowMethod _lastOpticalFlowMethod = OpticalFlowMethod::None;

	SmallVector<uint32_t> _timelineColors;
	std::vector<std::vector<EffectParameterDesc>> _localizedEffectParameters;
	std::vector<EffectOption> _startupEffectOptions;
	std::vector<std::vector<float>> _startupEffectParameterValues;
	std::vector<std::vector<float>> _appliedEffectParameterValues;
	EffectParameterSessionState::Snapshot _parameterSessionSnapshot;
	std::vector<std::vector<float>> _draftEffectParameterValues;
	std::map<size_t, OKLabEditorState> _oklabEditors;
	std::map<size_t, std::pair<int, int>> _dlssnrTabs;
	std::map<size_t, bool> _hdrBridgeAdvancedExpanded;
	std::optional<OverlaySessionState> _pendingRestoredSession;
	uint64_t _lastDlssNrRevision = 0;
	ParameterPanelAnchor _parameterHoverAnchor;
	std::vector<std::vector<float>> _submittedEffectParameterValues;
	std::vector<EffectOption> _submittedEffectOptions;
	FrameRefreshSettings _startupFrameRefresh;
	FrameRefreshSettings _draftFrameRefresh;
	FrameRefreshSettings _submittedFrameRefresh;
	bool _startupRtssContentSync = false;
	bool _draftRtssContentSync = false;
	bool _submittedRtssContentSync = false;
	std::shared_ptr<EffectParametersSaveState> _effectParametersSaveState;
	uint64_t _effectParametersRevision = 0;
	uint64_t _lastEffectParametersSaveResult = 0;

	struct {
		std::string gpuName;
	} _hardwareInfo;
	mutable GpuTelemetryMonitor _gpuTelemetry;
	GpuTelemetryMonitor* _sharedGpuTelemetry = nullptr;
	std::function<void()> _onGpuTelemetryActiveChanged;
	mutable std::optional<bool> _lastSyncedTelemetryNeeded;
	mutable bool _lastSyncedTelemetryProactiveOnly = false;
	bool _hasHeavyAiOrFgEffect = false;
	bool _hasDlssNrAdaptiveEffect = false;
	std::optional<std::chrono::steady_clock::time_point> _highGpuUsageSince;
	std::chrono::steady_clock::time_point _profilerHintDeadline{};
	bool _highGpuHeadroomHintActive = false;
	mutable std::optional<std::chrono::steady_clock::time_point> _gpuToastHighLoadSince;
	mutable std::chrono::steady_clock::time_point _gpuToastStarted{};
	mutable std::chrono::steady_clock::time_point _gpuToastVisibleUntil{};
	mutable std::chrono::steady_clock::time_point _gpuToastCooldownUntil{};
	mutable std::chrono::steady_clock::time_point _lastGpuToastPollTime{};
	float _lastGpuToastAlpha = 0.0f;
	mutable uint32_t _gpuToastShowCount = 0;

	ImGuiImpl _imguiImpl;
	bool _isHdrOverlay = false;
	bool _lastDrawHadGeometry = false;
	bool _hasPreparedFrame = false;
	bool _preparedNeedRedraw = false;
	bool _preparedNeedsLayoutFollowUp = false;
	bool _preparedOldProfilerVisible = false;

	uint32_t _lastFPS = std::numeric_limits<uint32_t>::max();
	std::string _lastFrameRateText;
	float _lastToolbarAlpha = -1.0f;
	int _lastToolbarGpuUsage = -1;
	float _parameterPanelOpacity = 0.92f;
	std::string _activeParameterTabId;
	bool _restoreParameterTab = false;
	int _profilerSelectedIdx = -1;
	std::chrono::steady_clock::time_point _comparisonStatusStarted{};
	float _lastComparisonStatusAlpha = 0.0f;
	bool _comparisonStatusOriginal = false;
	std::optional<bool> _pendingPassThroughToggle;

	bool _isToolbarVisible = false;
	bool _isFirstFrame = true;
	bool _isToolbarPinned = false;
	bool _isCursorOnCaptionArea = false;
	bool _isToolbarItemActive = false;
	bool _lastPointerOverInteractive = false;
	POINT _lastInteractiveCursorPos{ LONG_MIN, LONG_MIN };
	ToolbarPlacement _toolbarPlacement;
	bool _isToolbarDragHovered = false;
	std::optional<ImVec4> _stagedToolbarRect, _presentedToolbarRect;
	std::vector<ImVec4> _stagedToolbarButtons, _presentedToolbarButtons;
	bool _isProfilerVisible = false;
	bool _isEffectParametersVisible = false;
	bool _scalingModeSwitchPending = false;
	bool _isEffectParameterInputActive = false;
	bool _overlayDirty = true;
	bool _effectParametersInitialized = false;
	bool _effectParametersWindowLayoutInitialized = false;
	bool _effectParametersWindowLayoutDirty = false;
	ImVec2 _effectParametersViewport{};
	ImVec2 _effectParametersViewportOrigin{};
	OverlayWindowRect _effectParametersWindowRect{};
	EffectParameterResetGesture _parameterResetGesture;
#ifdef _DEBUG
	bool _isDemoWindowVisible = false;
#endif
};

}
