#pragma once
#include "Event.h"
#include "ScalingRuntime.h"
#include "EffectParameterPersistence.h"
#include "ScalingOptions.h"
#include "SourceWindowRelations.h"
#include <atomic>
#include <span>
#include <variant>

namespace Magpie {
class ScalingRuntime;
struct ScalingOptions;
struct EffectParametersRequest;
struct SwitchScalingModeRequest;
enum class ToolbarDock : uint8_t;
}

namespace Magpie {

struct Profile;

using ManualCaptureSource = std::variant<SessionWindowIdentity, std::wstring>;

enum class ManualCaptureBlockReason {
	None,
	WindowUnavailable,
	DisplayUnavailable,
	NoEffectGroup,
	EmptyEffectGroup,
	ConflictingFrameGen,
	UnknownEffect,
	HdrInvalid,
	WindowedBlockedBy3DGameMode,
	WindowedBlockedByDesktopDuplication,
	WindowedMaximized,
	SelfCaptureUnsupported,
	Busy
};

struct RegionCropOverride {
	Cropping cropping{};
	HWND trackedChildHwnd = nullptr;
};

struct ManualCaptureOptions {
	std::wstring_view outputDisplayId;
	std::optional<bool> windowedOverride;
	std::optional<bool> preferredWindowed;
	std::optional<int> scalingModeOverride;
	std::optional<RegionCropOverride> regionOverride;
};

struct ManualCapturePreview {
	std::wstring profileName;
	std::wstring effectGroup;
	std::wstring outputDisplay;
	int resolvedScalingMode = -1;
	bool windowed = false;
	bool canUseWindowed = true;
	bool canUseFullscreen = true;
	bool valid = false;
	ManualCaptureBlockReason blockReason = ManualCaptureBlockReason::None;
};

struct ActiveManualCaptureInfo {
	bool active = false;
	bool stopping = false;
	bool isDisplay = false;
	bool windowed = false;
	std::wstring sourceName;
	std::wstring effectGroup;
	std::wstring outputDisplay;
};

class ScalingService {
public:
	static ScalingService& Get() noexcept;

	ScalingService(const ScalingService&) = delete;
	ScalingService(ScalingService&&) = delete;

	~ScalingService();

	void Initialize();

	void Uninitialize();

	void StartTimer(bool windowedMode);

	void StopTimer();

	bool IsTimerOn() const noexcept {
		return _curCountdownSeconds > 0;
	}

	bool IsTimerOn(bool windowedMode) const noexcept {
		return IsTimerOn() && windowedMode == _isCurCountdownWindowedMode;
	}

	double TimerProgress() const noexcept {
		return SecondsLeft() / _curCountdownSeconds;
	}

	double SecondsLeft() const noexcept;

	bool IsScaling() const noexcept;
	ManualCapturePreview PreviewManualCapture(
		const ManualCaptureSource& source, const ManualCaptureOptions& options = {}) const;
	ManualCapturePreview PreviewManualCapture(
		const ManualCaptureSource& source, std::wstring_view outputDisplayId) const {
		return PreviewManualCapture(source, ManualCaptureOptions{ .outputDisplayId = outputDisplayId });
	}
	bool StartManualCapture(const ManualCaptureSource& source, const ManualCaptureOptions& options = {});
	bool StartManualCapture(const ManualCaptureSource& source, std::wstring_view outputDisplayId) {
		return StartManualCapture(source, ManualCaptureOptions{ .outputDisplayId = outputDisplayId });
	}
	bool IsManualCaptureActive() const noexcept { return _isManualCaptureActive; }
	ActiveManualCaptureInfo ManualCaptureInfo() const;
	void StopManualCapture();

	// 强制重新检查前台窗口
	void CheckForeground();
	void OnTaskSwitch();
	void MainUIChanged(HWND window);
	void UpdateScreenshotContent(ScreenshotContent content);
	void EffectParameterEdited(uint32_t modeIdx, uint32_t effectIdx,
		const std::string& parameter, float value);
	void RetryConfigurationSave(std::function<void(bool)> completed);

	Event<bool, bool> IsTimerOnChanged;
	Event<double> TimerTick;
	Event<bool> IsScalingChanged;

private:
	ScalingService() = default;

	void _ShortcutService_ShortcutPressed(winrt::Magpie::ShortcutAction action);

	void _CountDownTimer_Tick(winrt::DispatcherQueueTimer const&, winrt::IInspectable const&);

	void _CheckForegroundTimer_Tick(winrt::DispatcherQueueTimer const&, winrt::IInspectable const&);

	void _ScalingRuntime_StateChanged(ScalingState value);

	void _ScaleForegroundWindow(bool windowedMode);

	bool _StartScale(HWND hWnd, const Profile& profile, bool windowedMode, bool force,
		std::optional<MonitorCaptureTarget> monitorCapture = {},
		std::optional<OverlaySessionState> initialOverlayState = {},
		StartupReason startupReason = StartupReason::InitialStart,
		std::wstring_view startupTargetLabel = {},
		std::optional<RegionCropOverride> regionOverride = {});

	ScalingError _StartScaleImpl(HWND hWnd, const Profile& profile, bool windowedMode, bool force,
		std::optional<MonitorCaptureTarget> monitorCapture,
		std::optional<OverlaySessionState> initialOverlayState = {},
		StartupReason startupReason = StartupReason::InitialStart,
		std::wstring_view startupTargetLabel = {},
		std::optional<RegionCropOverride> regionOverride = {});
	uint64_t _BeginScalingLoading(
		StartupReason reason,
		const RECT& monitorRect,
		std::span<const EffectOption> effects,
		std::wstring_view targetLabel = {}
	) noexcept;
	void _SaveToolbarDock(std::weak_ptr<const uint8_t> profileIdentity,
		bool windowed, ToolbarDock dock, uint32_t runId);
	void _SyncActiveRtssSession(const Profile& profile);
	void _HandleEffectParametersRequest(
		ScalingOptions&& sessionOptions,
		EffectParametersRequest&& request
	);
	void _HandleSwitchScalingModeRequest(
		ScalingOptions&& sessionOptions,
		SwitchScalingModeRequest&& request
	);

	struct PendingLiveModeSwitch {
		bool active = false;
		bool isRollback = false;
		bool isMonitorCapture = false;
		bool preserveOriginalProfile = false;
		bool windowedMode = false;
		HWND hwndSource = nullptr;
		std::optional<MonitorCaptureTarget> monitorCapture;
		std::weak_ptr<const uint8_t> profileIdentity;
		int previousScalingModeIdx = -1;
		std::wstring previousScalingModeName;
		int targetScalingModeIdx = -1;
		std::wstring targetScalingModeName;
		OverlaySessionState overlayState;
		ActiveManualCaptureInfo manualCaptureBackup;
		std::optional<RegionCropOverride> regionOverride;
	};
	PendingLiveModeSwitch _pendingLiveModeSwitch;

	std::optional<ScalingRuntime> _scalingRuntime;

	winrt::DispatcherQueueTimer _countDownTimer{ nullptr };
	winrt::DispatcherQueueTimer _checkForegroundTimer{ nullptr };

	Event<winrt::Magpie::ShortcutAction>::EventRevoker _shortcutActivatedRevoker;
	Event<winrt::Magpie::ShortcutAction>::EventRevoker _toolbarShortcutsChangedRevoker;
	Event<Profile&>::EventRevoker _frameSyncChangedRevoker;
	Event<Profile&>::EventRevoker _rtssChangedRevoker;
	Event<uint32_t, uint32_t>::EventRevoker _scalingModeMovedRevoker;
	std::weak_ptr<const uint8_t> _activeFrameSyncProfile;
	int _activeSessionRuntimeModeIdx = -1;
	int _activeSessionCurrentModeIdx = -1;
	struct CachedContentTarget {
		HWND source = nullptr;
		bool fixed = false;
		double baseRate = 0.0;
		bool constrained = false;
	};
	uint64_t _activeRtssSession = 0;
	std::optional<CachedContentTarget> _lastContentTarget;

	std::chrono::steady_clock::time_point _timerStartTimePoint;

	uint32_t _curCountdownSeconds = 0;
	bool _isCurCountdownWindowedMode = false;

	HWND _hwndCurSrc = NULL;
	std::atomic<uint64_t> _startupSessionId = 0;
	std::atomic<uint64_t> _activeStartupSessionId = 0;
	bool _isManualCaptureActive = false;
	bool _isManualMonitorCapture = false;
	bool _isManualCaptureScalingModeOverridden = false;
	ActiveManualCaptureInfo _activeManualCapture;
	std::optional<RegionCropOverride> _activeRegionCropOverride;
	// Task switching requires an explicit user start, even for automatic profiles.
	bool _isAutoScaleSuspended = false;
	struct TaskSwitchResumeTarget {
		HWND hwnd = nullptr;
		DWORD processId = 0;
		std::weak_ptr<const uint8_t> profileIdentity;
		std::optional<int> scalingModeOverride;
		std::optional<RegionCropOverride> regionOverride;
		bool isWindowedMode = false;
		bool wasManualCapture = false;
		ActiveManualCaptureInfo manualCaptureInfo;
		std::chrono::steady_clock::time_point focusedSince{};
	};
	std::optional<TaskSwitchResumeTarget> _taskSwitchResumeTarget;
	std::chrono::steady_clock::time_point _taskSwitchLossSince{};
	// 1. 避免重复检查同一个窗口
	// 2. 用户使用热键退出全屏后暂时阻止该窗口自动放大
	HWND _hwndChecked = NULL;
	struct PendingEffectParametersSave {
		std::shared_ptr<EffectParametersSaveState> state;
		uint64_t revision;
	};
	void _ScheduleEffectParametersSave(const EffectParametersRequest& request);
	void _FlushEffectParametersSaves(bool synchronous = false);
	winrt::DispatcherQueueTimer _effectParametersSaveTimer{ nullptr };
	std::vector<PendingEffectParametersSave> _pendingEffectParametersSaves;
	std::vector<std::weak_ptr<EffectParametersSaveState>> _parameterSaveStates;
	std::chrono::steady_clock::time_point _firstEffectParametersEdit{};
};

}
