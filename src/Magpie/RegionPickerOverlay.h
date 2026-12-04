#pragma once
#include <winrt/Magpie.h>
#include "ElementDetector.h"
#include "ScalingOptions.h"
#include "ScalingService.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Magpie {

enum class RegionPickMode : uint8_t {
	Scaling = 0,
	ProfileCropping = 1
};

struct RegionPickRequest {
	RegionPickMode mode = RegionPickMode::Scaling;
	std::weak_ptr<const uint8_t> targetProfileIdentity;
	std::wstring targetProfileName;
	bool targetProfileIsDefault = true;
	bool targetProfileCaptureTitleBar = false;
};

struct RegionPickResult {
	bool confirmed = false;
	HWND rootHwnd = nullptr;
	HWND trackedChildHwnd = nullptr;
	RECT selectedScreenRect{};
	Cropping cropping{};
	bool windowed = false;
	int scalingModeIdx = -1;
};

class RegionPickerOverlay {
public:
	struct RectF {
		float left = 0.0f;
		float top = 0.0f;
		float right = 0.0f;
		float bottom = 0.0f;
	};

	RegionPickerOverlay();
	~RegionPickerOverlay() noexcept;

	RegionPickerOverlay(const RegionPickerOverlay&) = delete;
	RegionPickerOverlay& operator=(const RegionPickerOverlay&) = delete;

	bool IsActive() const noexcept {
		return _active;
	}

	bool Start(RegionPickRequest request, std::function<void(RegionPickResult)> onCompleted) noexcept;
	void Cancel() noexcept;

private:
	struct GraphicsState;

	enum class State : uint8_t {
		Inactive = 0,
		HoverDetect,
		DragSelecting,
		AdjustConfirm
	};

	enum class DragHandle : uint8_t {
		None = 0,
		Move,
		Left,
		Right,
		Top,
		Bottom,
		TopLeft,
		TopRight,
		BottomLeft,
		BottomRight
	};

	enum class ToolbarButton : uint8_t {
		None = 0,
		ModeDropdown,
		Fullscreen,
		Windowed,
		Confirm,
		Reselect,
		Close,
		DropdownItem
	};

	struct ToolbarLayout {
		size_t monitorIdx = 0;
		RectF barRect{};
		RectF modeDropdownBtn{};
		RectF modeWellRect{};
		RectF fullscreenBtn{};
		RectF windowedBtn{};
		RectF confirmBtn{};
		RectF cancelBtn{};
		RectF closeBtn{};
		float divider1X = 0.0f;
		float divider2X = 0.0f;

		bool dropdownOpen = false;
		RectF dropdownRect{};
		std::vector<RectF> dropdownItemRects;
		int dropdownScrollOffset = 0;
		int dropdownMaxVisible = 8;
		float dropdownItemHeight = 30.0f;
	};

	struct LocalizedStrings {
		std::wstring hintHover;
		std::wstring hintAdjust;
		std::wstring btnStart;
		std::wstring btnApplyCrop;
		std::wstring btnFullscreen;
		std::wstring btnWindowed;
		std::wstring btnReselect;
		std::wstring noEffectGroup;
		std::wstring blockForbidden;
		std::wstring blockHigherIL;
		std::wstring blockTooSmall;
		std::wstring blockNoWindow;
		std::wstring blockWindowedUnavailable;
		std::wstring warnProfileMismatch;
		std::wstring cropInsetsFormat;
		std::wstring fontName;
		std::wstring iconFontName;
	};

	static constexpr UINT WM_APP_UIA_RESULT = WM_APP + 0x110;
	static constexpr UINT WM_APP_LL_MOUSEMOVE = WM_APP + 0x111;
	static constexpr UINT WM_APP_LL_LBUTTONDOWN = WM_APP + 0x112;
	static constexpr UINT WM_APP_LL_LBUTTONUP = WM_APP + 0x113;
	static constexpr UINT WM_APP_LL_RBUTTONUP = WM_APP + 0x114;
	static constexpr UINT WM_APP_LL_MOUSEWHEEL = WM_APP + 0x115;
	static constexpr UINT WM_APP_LL_KEYDOWN = WM_APP + 0x116;
	static constexpr UINT_PTR RENDER_TIMER_ID = 1;
	static constexpr UINT RENDER_COALESCE_INTERVAL_MS = 16;

	static LRESULT CALLBACK _OverlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
	static LRESULT CALLBACK _LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept;
	static LRESULT CALLBACK _LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept;

	LRESULT _HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

	bool _InitGraphics() noexcept;
	void _ReleaseGraphics() noexcept;
	bool _CreateMonitorOverlays() noexcept;
	void _ShowMonitorOverlays() noexcept;
	void _DestroyMonitorOverlays() noexcept;

	bool _InstallLowLevelHooks() noexcept;
	void _UninstallLowLevelHooks() noexcept;
	void _SetOverlaysInteractive(bool interactive, HWND focusHwnd = nullptr) noexcept;

	void _LoadLocalizedStrings() noexcept;
	void _EnterHoverDetect(bool renderNow = true) noexcept;
	void _EnterAdjustConfirm(HWND rootHwnd, RECT selectedRect, HWND childHwnd) noexcept;
	void _Finish(RegionPickResult result) noexcept;

	void _FlushPendingLowLevelMouseMove() noexcept;
	void _UpdateDragRect(POINT pt) noexcept;
	void _OnHoverMouseMove(POINT pt) noexcept;
	void _OnHoverWheelOrTab(int delta) noexcept;
	void _OnHoverLButtonDown(POINT pt) noexcept;
	void _OnHoverLButtonUp(POINT pt) noexcept;
	void _OnUiaResult(uint64_t generation) noexcept;

	void _RefreshConfirmPreview() noexcept;
	void _UpdateToolbarLayout() noexcept;
	ToolbarButton _HitTestToolbar(size_t monIdx, float lx, float ly, int* outDropdownIdx = nullptr) const noexcept;
	DragHandle _HitTestHandle(POINT screenPt) const noexcept;
	void _ApplyHandleDrag(POINT screenPt) noexcept;
	void _ApplyNudge(int dx, int dy, bool resize) noexcept;
	bool _ExecuteToolbarAction(ToolbarButton btn, int dropdownIdx) noexcept;
	void _TryConfirm() noexcept;

	void _ComputeActiveRenderTarget(bool& outHasHighlight, RECT& outActiveRect, size_t& outActiveMonIdx) const noexcept;
	void _RequestRenderAll(bool immediate = false) noexcept;
	void _RequestRenderMonitor(size_t monIdx, bool immediate = false) noexcept;
	void _ScheduleRender(bool immediate) noexcept;
	void _FlushDirtyRenders() noexcept;
	void _StartRenderTimer() noexcept;
	void _StopRenderTimer() noexcept;
	void _OnRenderTimer() noexcept;
	bool _RenderMonitor(size_t monIdx) noexcept;
	size_t _FindMonitorForRect(const RECT& r) const noexcept;
	size_t _FindMonitorForHwnd(HWND hWnd) const noexcept;
	bool _ComputeCurrentCropping(Cropping& outCropping, RECT* outClamped = nullptr) const noexcept;

	static RegionPickerOverlay* s_activeInstance;

	bool _active = false;
	State _state = State::Inactive;
	RegionPickRequest _request;
	std::function<void(RegionPickResult)> _onCompleted;
	LocalizedStrings _strings;

	ElementDetector _detector;
	uint64_t _hoverGeneration = 0;
	PointDetectionResult _hoverResult;
	size_t _hoverCandidateIdx = 0;
	bool _hoverUserPinnedLevel = false;
	bool _hoverHasUiaRefined = false;
	POINT _lastUiaRequestPt{ LONG_MIN, LONG_MIN };
	bool _lButtonDownInHover = false;
	POINT _dragAnchor{};
	RECT _dragCurrentRect{};
	std::vector<RECT> _dragSnapTargets;
	std::wstring _transientWarning;

	HWND _lockedRootHwnd = nullptr;
	HWND _lockedChildHwnd = nullptr;
	RECT _lockedBaseSrcRect{};
	RECT _lockedRect{};
	std::wstring _lockedProcessName;
	std::wstring _lockedWindowTitle;
	bool _lockedProfileMismatch = false;

	int _selectedScalingModeIdx = -1;
	bool _selectedWindowed = false;
	ManualCapturePreview _confirmPreview;
	ToolbarLayout _toolbar;
	POINT _confirmHoverScreenPt{};
	bool _hasConfirmHoverPt = false;
	ToolbarButton _pressedToolbarBtn = ToolbarButton::None;
	int _pressedDropdownIdx = -1;
	ToolbarButton _lastHoveredToolbarBtn = ToolbarButton::None;
	int _lastHoveredDropdownIdx = -1;
	bool _lastHoveringDisabledWindowed = false;

	DragHandle _activeDragHandle = DragHandle::None;
	POINT _adjustDragStartPt{};
	RECT _adjustDragStartRect{};
	HWND _captureHwnd = nullptr;

	std::atomic<bool> _llMouseMovePending{ false };
	std::atomic<uint64_t> _llMouseMovePackedPt{ 0 };
	bool _renderTimerActive = false;
	std::chrono::steady_clock::time_point _lastRenderTime{};

	wil::unique_hhook _mouseHook;
	wil::unique_hhook _keyboardHook;
	bool _shortcutHookPaused = false;

	std::unique_ptr<GraphicsState> _gfx;
};

} // namespace Magpie
