#include "pch.h"
#include "App.h"
#include "AppSettings.h"
#include "CommonSharedConstants.h"
#include "EffectsService.h"
#include "ErrorService.h"
#include "Logger.h"
#include "MainWindow.h"
#include "RootPage.h"
#include "ProfileService.h"
#include "ProfileIdentity.h"
#include "DLSSNRDetailParameters.h"
#include "ScalingMode.h"
#include "ScalingModesService.h"
#include "ScalingService.h"
#include "RegionPickerService.h"
#include "SourceWindowGeometry.h"
#include "SourceWindowRelations.h"
#include "RtssService.h"
#include "StrHelper.h"
#include "ShortcutService.h"
#include "ToastService.h"
#include "TouchHelper.h"
#include "Win32Helper.h"
#include "WindowHelper.h"
#include <dwmapi.h>

using namespace winrt::Magpie::implementation;
using namespace winrt;

using winrt::Magpie::ShortcutAction;

namespace Magpie {

void ScalingService::MainUIChanged(HWND window) {
	if (_scalingRuntime) _scalingRuntime->UpdateMainUI(RegisterSessionWindow(window));
}

void ScalingService::UpdateScreenshotContent(ScreenshotContent content) {
	if (_scalingRuntime) _scalingRuntime->UpdateScreenshotContent(content);
}

static int RemapIndexAfterMove(int idx, uint32_t fromIdx, uint32_t toIdx) noexcept {
	if (idx < 0) return idx;
	const uint32_t u = static_cast<uint32_t>(idx);
	if (u == fromIdx) return static_cast<int>(toIdx);
	if (fromIdx < toIdx && u > fromIdx && u <= toIdx) return static_cast<int>(u - 1);
	if (toIdx < fromIdx && u >= toIdx && u < fromIdx) return static_cast<int>(u + 1);
	return idx;
}

static int ResolveScalingModeIndex(const std::vector<ScalingMode>& modes, int hintIdx, std::wstring_view name) noexcept {
	if (hintIdx >= 0 && static_cast<size_t>(hintIdx) < modes.size() && modes[hintIdx].name == name) {
		return hintIdx;
	}
	if (!name.empty()) {
		for (size_t i = 0; i < modes.size(); ++i) {
			if (modes[i].name == name) return static_cast<int>(i);
		}
	}
	return -1;
}

static ToolbarShortcutLabels GetToolbarShortcutLabels() {
	const auto& settings = AppSettings::Get();
	auto label = [&](ShortcutAction action) {
		return StrHelper::UTF16ToUTF8(settings.GetShortcut(action).ToString());
	};
	return {
		.profiler = label(ShortcutAction::Profiler),
		.parameters = label(ShortcutAction::EffectParameters),
		.screenshot = label(ShortcutAction::Screenshot),
		.pin = label(ShortcutAction::ToolbarPin),
		.comparison = label(ShortcutAction::Comparison),
		.fullscreen = label(ShortcutAction::Scale),
		.windowed = label(ShortcutAction::WindowedModeScale)
	};
}

struct ActiveRtssSessionBaseline {
	std::weak_ptr<const uint8_t> profileIdentity;
	RtssSettings effectiveRtss;
	bool isMonitorCapture = false;
	bool preferredGlobalScope = false;
};
static ActiveRtssSessionBaseline g_activeRtssBaseline;

static bool HasNonToggleRtssPolicyChange(const Profile& profile, bool isMonitorCapture) noexcept {
	if (isMonitorCapture) return false;
	const auto current = EffectiveRtssSettings(profile.rtss, false);
	const auto activeOwner = g_activeRtssBaseline.profileIdentity.lock();
	if (!activeOwner || activeOwner != profile.runtimeIdentity || g_activeRtssBaseline.isMonitorCapture) {
		return false;
	}
	const auto& baseline = g_activeRtssBaseline.effectiveRtss;
	return current.scope != RtssScope::None && baseline.scope != RtssScope::None &&
		(current.scope != baseline.scope || current.exitPolicy != baseline.exitPolicy);
}

static SessionPerformanceSettings MakeSessionPerformanceSettings(
	const Profile& profile, bool isMonitorCapture
) noexcept {
	const bool rtssContentSync = !isMonitorCapture &&
		EffectiveRtssSettings(profile.rtss, false).scope != RtssScope::None;
	return SessionPerformanceSettings{
		profile.frameRefresh,
		rtssContentSync,
		profile.gpuPriority,
		profile.cpuPriority,
		profile.publicationBufferMode,
		profile.duplicateFrameDetectionMode
	};
}

ScalingService& ScalingService::Get() noexcept {
	static ScalingService instance;
	return instance;
}

ScalingService::~ScalingService() {}

void ScalingService::Initialize() {
	_scalingRuntime.emplace();
	_scalingRuntime->StateChanged(
		std::bind_front(&ScalingService::_ScalingRuntime_StateChanged, this));

	const DispatcherQueue& dispatcher = App::Get().Dispatcher();
	RtssService::Get().Initialize(dispatcher);

	_countDownTimer = dispatcher.CreateTimer();
	_countDownTimer.Interval(25ms);
	_countDownTimer.Tick({ this, &ScalingService::_CountDownTimer_Tick });

	_checkForegroundTimer = dispatcher.CreateTimer();
	_checkForegroundTimer.Interval(50ms);
	_checkForegroundTimer.Tick({ this, &ScalingService::_CheckForegroundTimer_Tick });
	_checkForegroundTimer.Start();

	_shortcutActivatedRevoker = ShortcutService::Get().ShortcutActivated(
		auto_revoke, std::bind_front(&ScalingService::_ShortcutService_ShortcutPressed, this));
	_toolbarShortcutsChangedRevoker = AppSettings::Get().ShortcutChanged(auto_revoke, [this](ShortcutAction) {
		if (_scalingRuntime) _scalingRuntime->UpdateToolbarShortcutLabels(GetToolbarShortcutLabels());
	});
	_frameSyncChangedRevoker = ProfileService::Get().FrameRefreshChanged(auto_revoke, [this](const Profile& profile) {
		if (_activeFrameSyncProfile.lock() != profile.runtimeIdentity) return;
		if (_scalingRuntime) {
			_SyncActiveRtssSession(profile);
			const auto perf = MakeSessionPerformanceSettings(profile, g_activeRtssBaseline.isMonitorCapture);
			const bool policyChanged = HasNonToggleRtssPolicyChange(profile, g_activeRtssBaseline.isMonitorCapture);
			_scalingRuntime->UpdateSessionPerformanceSettings(perf, std::nullopt, policyChanged);
		}
	});
	_rtssChangedRevoker = ProfileService::Get().RtssSettingsChanged(auto_revoke, [this](const Profile& profile) {
		if (_activeFrameSyncProfile.lock() == profile.runtimeIdentity && _scalingRuntime) {
			const auto effectiveRtss = EffectiveRtssSettings(profile.rtss, false);
			if (!g_activeRtssBaseline.isMonitorCapture && effectiveRtss.scope != RtssScope::None) {
				g_activeRtssBaseline.preferredGlobalScope = (effectiveRtss.scope == RtssScope::Global);
			}
			_SyncActiveRtssSession(profile);
			const auto perf = MakeSessionPerformanceSettings(profile, g_activeRtssBaseline.isMonitorCapture);
			const bool policyChanged = HasNonToggleRtssPolicyChange(profile, g_activeRtssBaseline.isMonitorCapture);
			_scalingRuntime->UpdateSessionPerformanceSettings(perf, std::nullopt, policyChanged);
		}
	});
	_scalingModeMovedRevoker = ScalingModesService::Get().ScalingModeMoved(auto_revoke, [this](uint32_t fromIdx, uint32_t toIdx) {
		_activeSessionCurrentModeIdx = RemapIndexAfterMove(_activeSessionCurrentModeIdx, fromIdx, toIdx);
		if (_pendingLiveModeSwitch.active) {
			_pendingLiveModeSwitch.previousScalingModeIdx = RemapIndexAfterMove(_pendingLiveModeSwitch.previousScalingModeIdx, fromIdx, toIdx);
			_pendingLiveModeSwitch.targetScalingModeIdx = RemapIndexAfterMove(_pendingLiveModeSwitch.targetScalingModeIdx, fromIdx, toIdx);
		}
		if (_taskSwitchResumeTarget && _taskSwitchResumeTarget->scalingModeOverride) {
			_taskSwitchResumeTarget->scalingModeOverride = RemapIndexAfterMove(*_taskSwitchResumeTarget->scalingModeOverride, fromIdx, toIdx);
		}
	});

	// 立即检查前台窗口
	_CheckForegroundTimer_Tick(nullptr, nullptr);
}

void ScalingService::Uninitialize() {
	if (!_scalingRuntime) {
		return;
	}

	_checkForegroundTimer.Stop();
	_countDownTimer.Stop();
	RtssService::Get().End();
	_activeRtssSession = 0;
	_lastContentTarget.reset();
	g_activeRtssBaseline = {};
	_frameSyncChangedRevoker.Revoke();
	_rtssChangedRevoker.Revoke();
	_scalingModeMovedRevoker.Revoke();
	_toolbarShortcutsChangedRevoker.Revoke();
	_scalingRuntime.reset();
	RtssService::Get().Uninitialize();
	// The runtime destructor drains UI requests before this final flush.
	_FlushEffectParametersSaves(true);
	// Also wait for any snapshot already being written in the background. The
	// newest synchronous revision includes requests drained during shutdown.
	AppSettings::Get().Save();

	_shortcutActivatedRevoker.Revoke();
}

void ScalingService::StartTimer(bool windowedMode) {
	if (_isManualCaptureActive) return;
	_curCountdownSeconds = AppSettings::Get().CountdownSeconds();
	_isCurCountdownWindowedMode = windowedMode;
	_timerStartTimePoint = std::chrono::steady_clock::now();
	// 如果计时器已经启动会被重置，这正是我们想要的
	_countDownTimer.Start();
	IsTimerOnChanged.Invoke(true, windowedMode);
}

void ScalingService::StopTimer() {
	if (_curCountdownSeconds == 0) {
		return;
	}

	_curCountdownSeconds = 0;
	_countDownTimer.Stop();
	IsTimerOnChanged.Invoke(false, _isCurCountdownWindowedMode);
}

double ScalingService::SecondsLeft() const noexcept {
	using namespace std::chrono;

	if (!IsTimerOn()) {
		return std::numeric_limits<double>::max();
	}

	// DispatcherTimer 误差很大，因此我们自己计算剩余时间
	auto now = steady_clock::now();
	int msLeft = (int)duration_cast<milliseconds>(_timerStartTimePoint + seconds(_curCountdownSeconds) - now).count();
	return msLeft / 1000.0;
}

bool ScalingService::IsScaling() const noexcept {
	// 等待状态视为未缩放
	return _scalingRuntime->State() == ScalingState::Scaling;
}

struct ManualCaptureResolution {
	ManualCapturePreview preview;
	const Profile* profile = nullptr;
	std::optional<MonitorCaptureTarget> monitorCapture;
};

static std::wstring DescribeOutput(const Win32Helper::DisplayMonitorInfo& display) {
	const std::wstring& name = display.gdiDeviceName;
	const size_t separator = name.find_last_of(L'\\');
	return fmt::format(L"{} ({})", display.friendlyName,
		separator == std::wstring::npos ? name : std::wstring_view(name).substr(separator + 1));
}

static ManualCaptureResolution ResolveManualCapture(
	const ManualCaptureSource& source, const ManualCaptureOptions& options
) {
	ManualCaptureResolution result;
	auto& settings = AppSettings::Get();
	std::wstring sourceName;
	bool isDisplay = false;
	if (const auto* window = std::get_if<SessionWindowIdentity>(&source)) {
		const HWND hwnd = window->window;
		if (!window->Matches() || !IsWindowVisible(hwnd) || IsIconic(hwnd) ||
			WindowHelper::IsForbiddenSystemWindow(hwnd) || Win32Helper::IsWindowHung(hwnd) ||
			!MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL)) {
			result.preview.blockReason = ManualCaptureBlockReason::WindowUnavailable;
			return result;
		}

		result.profile = ProfileService::Get().GetProfileForWindow(hwnd, false);
		const Profile& profile = *result.profile;
		sourceName = Win32Helper::GetWindowTitle(hwnd);
		result.preview.profileName = profile.name;

		bool isMaximized = IsZoomed(hwnd);
		if (!isMaximized) {
			if (const HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL)) {
				MONITORINFO mi{ .cbSize = sizeof(mi) };
				RECT frameRect{}, clientRect{};
				if (GetMonitorInfoW(hMon, &mi) &&
					SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frameRect, sizeof(frameRect))) &&
					Win32Helper::GetClientScreenRect(hwnd, clientRect) &&
					SourceWindowCoversMonitor(frameRect, clientRect, mi.rcMonitor)) {
					isMaximized = true;
				}
			}
		}
		const bool blockedBy3d = profile.Is3DGameMode();
		const bool blockedByDda = profile.captureMethod == CaptureMethod::DesktopDuplication;
		result.preview.canUseWindowed = !isMaximized && !blockedBy3d && !blockedByDda;
		result.preview.canUseFullscreen = true;

		const std::optional<bool> preferredWindowed = options.preferredWindowed.has_value()
			? options.preferredWindowed
			: AppSettings::Get().LastWindowCaptureWindowed();
		const bool defaultWindowed = result.preview.canUseWindowed && (
			preferredWindowed.has_value()
				? *preferredWindowed
				: (profile.autoScale != AutoScale::Fullscreen &&
				   (profile.autoScale == AutoScale::Windowed || profile.multiMonitorUsage == MultiMonitorUsage::Closest)));
		result.preview.windowed = options.windowedOverride.value_or(defaultWindowed);

		if (result.preview.windowed && !result.preview.canUseWindowed) {
			result.preview.blockReason = blockedBy3d ? ManualCaptureBlockReason::WindowedBlockedBy3DGameMode :
				blockedByDda ? ManualCaptureBlockReason::WindowedBlockedByDesktopDuplication :
				ManualCaptureBlockReason::WindowedMaximized;
			return result;
		}

		if (!result.preview.windowed && profile.multiMonitorUsage != MultiMonitorUsage::All &&
			profile.multiMonitorUsage != MultiMonitorUsage::Intersected) {
			const auto displays = Win32Helper::GetDisplayMonitors();
			const auto* output = profile.multiMonitorUsage == MultiMonitorUsage::Specific
				? Win32Helper::FindDisplayMonitor(displays, profile.preferredMonitorId) : nullptr;
			if (!output) {
				const HMONITOR closest = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
				const auto found = std::ranges::find(displays, closest, &Win32Helper::DisplayMonitorInfo::handle);
				if (found != displays.end()) output = &*found;
			}
			if (output) result.preview.outputDisplay = DescribeOutput(*output);
		}
	} else {
		isDisplay = true;
		const auto displays = Win32Helper::GetDisplayMonitors();
		const auto* input = Win32Helper::FindDisplayMonitor(displays, std::get<std::wstring>(source));
		if (!input) {
			result.preview.blockReason = ManualCaptureBlockReason::DisplayUnavailable;
			return result;
		}
		sourceName = input->friendlyName;
		result.profile = &ProfileService::Get().DefaultProfile();
		result.preview.canUseWindowed = false;
		result.preview.canUseFullscreen = true;
		result.preview.windowed = false;

		const auto* output = Win32Helper::FindDisplayMonitor(displays, options.outputDisplayId);
		if (!options.outputDisplayId.empty() && !output) {
			result.preview.blockReason = ManualCaptureBlockReason::DisplayUnavailable;
			return result;
		}
		if (!output) {
			if (Win32Helper::GetOSVersion().Is20H1OrNewer()) {
				output = input;
			} else {
				const auto canProject = [input](const Win32Helper::DisplayMonitorInfo& display) {
					return !Win32Helper::IsRectOverlap(input->rect, display.rect);
				};
				const auto other = std::ranges::find_if(displays, canProject);
				output = other == displays.end() ? input : &*other;
			}
		}
		if (Win32Helper::IsRectOverlap(input->rect, output->rect) &&
			!Win32Helper::GetOSVersion().Is20H1OrNewer()) {
			result.preview.blockReason = ManualCaptureBlockReason::SelfCaptureUnsupported;
			return result;
		}
		result.preview.outputDisplay = DescribeOutput(*output);
		result.monitorCapture = MonitorCaptureTarget{ input->deviceId, output->deviceId };
	}

	const auto& modes = settings.ScalingModes();
	const int group = options.scalingModeOverride.value_or(result.profile->scalingMode);
	result.preview.resolvedScalingMode = group;
	if (group < 0 || size_t(group) >= modes.size()) {
		result.preview.blockReason = ManualCaptureBlockReason::NoEffectGroup;
		return result;
	}
	const auto& mode = modes[group];
	result.preview.effectGroup = mode.name;
	if (mode.hdrMigrationInvalid) {
		result.preview.blockReason = ManualCaptureBlockReason::HdrInvalid;
		return result;
	}
	if (mode.effects.empty()) {
		result.preview.blockReason = ManualCaptureBlockReason::EmptyEffectGroup;
		return result;
	}
	for (const EffectItem& effect : mode.effects) {
		if (effect.isRecoveryInvalid || !EffectsService::Get().GetEffect(effect.name)) {
			result.preview.blockReason = ManualCaptureBlockReason::UnknownEffect;
			return result;
		}
	}
	if (ValidateFrameGenerationChain(mode.effects).HasConflict()) {
		result.preview.blockReason = ManualCaptureBlockReason::ConflictingFrameGen;
		return result;
	}

	result.preview.valid = true;
	return result;
}

ManualCapturePreview ScalingService::PreviewManualCapture(
	const ManualCaptureSource& source, const ManualCaptureOptions& options
) const {
	auto preview = ResolveManualCapture(source, options).preview;
	if (_scalingRuntime && (_isManualCaptureActive || _scalingRuntime->State() != ScalingState::Idle)) {
		preview.valid = false;
		preview.blockReason = ManualCaptureBlockReason::Busy;
	}
	return preview;
}

bool ScalingService::StartManualCapture(const ManualCaptureSource& source, const ManualCaptureOptions& options) {
	if (!_scalingRuntime || _isManualCaptureActive || _scalingRuntime->State() != ScalingState::Idle) return false;
	auto request = ResolveManualCapture(source, options);
	if (!request.preview.valid) return false;
	const auto* identity = std::get_if<SessionWindowIdentity>(&source);
	const HWND window = identity ? identity->window : nullptr;
	if (identity && !identity->Matches()) return false;

	Profile effectiveProfile = *request.profile;
	effectiveProfile.scalingMode = request.preview.resolvedScalingMode;

	std::wstring sourceName;
	if (window) {
		sourceName = Win32Helper::GetWindowTitle(window);
	} else {
		const auto displays = Win32Helper::GetDisplayMonitors();
		if (const auto* input = Win32Helper::FindDisplayMonitor(displays, std::get<std::wstring>(source))) {
			sourceName = DescribeOutput(*input);
		} else {
			sourceName = std::get<std::wstring>(source);
		}
	}

	_taskSwitchResumeTarget.reset();
	_taskSwitchLossSince = {};
	_isManualCaptureActive = true;
	_isManualMonitorCapture = request.monitorCapture.has_value();
	_isManualCaptureScalingModeOverridden = !_isManualMonitorCapture &&
		options.scalingModeOverride.has_value() &&
		*options.scalingModeOverride != request.profile->scalingMode;
	_activeRegionCropOverride = _isManualMonitorCapture ? std::nullopt : options.regionOverride;
	_activeManualCapture = ActiveManualCaptureInfo{
		.active = true,
		.stopping = false,
		.isDisplay = _isManualMonitorCapture,
		.windowed = request.preview.windowed,
		.sourceName = std::move(sourceName),
		.effectGroup = request.preview.effectGroup,
		.outputDisplay = request.preview.outputDisplay
	};
	StopTimer();
	if (window) SetForegroundWindow(window);
	if (!_StartScale(window, effectiveProfile, request.preview.windowed, false,
		std::move(request.monitorCapture), {}, StartupReason::InitialStart, {}, _activeRegionCropOverride)) {
		_isManualCaptureActive = false;
		_isManualMonitorCapture = false;
		_isManualCaptureScalingModeOverridden = false;
		_activeRegionCropOverride.reset();
		_activeManualCapture = {};
		return false;
	}
	IsScalingChanged.Invoke(IsScaling());
	return true;
}

ActiveManualCaptureInfo ScalingService::ManualCaptureInfo() const {
	auto info = _activeManualCapture;
	info.stopping = _scalingRuntime && _scalingRuntime->State() == ScalingState::Stopping;
	return info;
}

void ScalingService::StopManualCapture() {
	_pendingLiveModeSwitch = {};
	_taskSwitchResumeTarget.reset();
	_taskSwitchLossSince = {};
	if (!_isManualCaptureActive || !_scalingRuntime) return;
	if (_scalingRuntime->State() == ScalingState::Idle) {
		_isManualCaptureActive = false;
		_isManualMonitorCapture = false;
		_isManualCaptureScalingModeOverridden = false;
		_activeManualCapture = {};
		IsScalingChanged.Invoke(false);
		return;
	}
	_scalingRuntime->Stop();
	IsScalingChanged.Invoke(false);
}

void ScalingService::CheckForeground() {
	_hwndChecked = NULL;
	_CheckForegroundTimer_Tick(nullptr, nullptr);
}

void ScalingService::OnTaskSwitch() {
	auto& settings = AppSettings::Get();
	const Profile* activeProfile = FindProfileByIdentity(
		settings.DefaultProfile(), settings.Profiles(), _activeFrameSyncProfile);
	if (!activeProfile || !activeProfile->isStopEffectsOnTaskSwitchEnabled) return;
	if (_isManualMonitorCapture) return;
	const HWND srcWindow = _hwndCurSrc;
	if (!_scalingRuntime || !_scalingRuntime->StopForTaskSwitch()) return;
	_taskSwitchLossSince = {};
	DWORD pid = 0;
	if (srcWindow && IsWindow(srcWindow) && GetWindowThreadProcessId(srcWindow, &pid) && pid != 0) {
		_taskSwitchResumeTarget = TaskSwitchResumeTarget{
			.hwnd = srcWindow,
			.processId = pid,
			.profileIdentity = _activeFrameSyncProfile,
			.scalingModeOverride = (_isManualCaptureScalingModeOverridden && _activeSessionCurrentModeIdx >= 0)
				? std::optional<int>(_activeSessionCurrentModeIdx) : std::nullopt,
			.regionOverride = _activeRegionCropOverride,
			.isWindowedMode = false,
			.wasManualCapture = _isManualCaptureActive,
			.manualCaptureInfo = _activeManualCapture,
			.focusedSince = {}
		};
	}
	StopTimer();
	Logger::Get().Info("Task switch: paused fullscreen effects; will auto-resume when returning to the source window");
}

void ScalingService::_ShortcutService_ShortcutPressed(ShortcutAction action) {
	switch (action) {
	case ShortcutAction::Scale:
	case ShortcutAction::WindowedModeScale:
	{
		if (RegionPickerService::Get().IsActive()) {
			break;
		}
		_pendingLiveModeSwitch = {};
		_taskSwitchResumeTarget.reset();
		_taskSwitchLossSince = {};
		const bool isWindowdMode = action == ShortcutAction::WindowedModeScale;

		const ScalingState state = _scalingRuntime->State();
		if (_isManualCaptureActive && (_isManualMonitorCapture || state == ScalingState::Waiting)) {
			StopManualCapture();
			break;
		}
		if (state == ScalingState::Scaling) {
			_scalingRuntime->ToggleScaling(isWindowdMode);
		} else if (state == ScalingState::Starting) {
			// A repeated hotkey during initialization means cancel this run. The
			// runtime generation prevents the queued stop from affecting a later run.
			_scalingRuntime->Stop();
		} else if (state == ScalingState::Stopping) {
			return;
		} else {
			_ScaleForegroundWindow(isWindowdMode);
		}

		break;
	}
	case ShortcutAction::Profiler:
		_scalingRuntime->InvokeOverlayAction(OverlayAction::Profiler);
		break;
	case ShortcutAction::EffectParameters:
		_scalingRuntime->InvokeOverlayAction(OverlayAction::EffectParameters);
		break;
	case ShortcutAction::Screenshot:
		_scalingRuntime->InvokeOverlayAction(OverlayAction::Screenshot);
		break;
	case ShortcutAction::ToolbarPin:
		_scalingRuntime->InvokeOverlayAction(OverlayAction::ToolbarPin);
		break;
	case ShortcutAction::Comparison:
		_scalingRuntime->InvokeOverlayAction(OverlayAction::Comparison);
		break;
	case ShortcutAction::RegionScale:
	{
		auto& picker = RegionPickerService::Get();
		if (picker.IsActive()) {
			picker.Cancel();
		} else if (_scalingRuntime && _scalingRuntime->State() == ScalingState::Idle && !_isManualCaptureActive) {
			picker.StartPickForScaling();
		} else {
			Logger::Get().Info("RegionScale shortcut ignored while scaling is active");
		}
		break;
	}
	case ShortcutAction::Toolbar:
	{
		_scalingRuntime->SwitchToolbarState();
		break;
	}
	default:
		break;
	}
}

void ScalingService::_CountDownTimer_Tick(winrt::DispatcherQueueTimer const&, winrt::IInspectable const&) {
	const double timeLeft = SecondsLeft();

	// 剩余时间在 10 ms 以内计时结束
	if (timeLeft < 0.01) {
		StopTimer();
		_ScaleForegroundWindow(_isCurCountdownWindowedMode);
		return;
	}

	TimerTick.Invoke(timeLeft);
}

static IssueContext MakeIssueContext(HWND window, const Profile& profile) {
	IssueContext result;
	result.hasProfile = true;
	result.profileName = profile.name;
	result.profilePath = profile.pathRule;
	result.profileClass = profile.classNameRule;
	result.captureMethod = profile.captureMethod;
	const auto& modes = AppSettings::Get().ScalingModes();
	if (profile.scalingMode >= 0 && static_cast<size_t>(profile.scalingMode) < modes.size()) {
		result.scalingModeName = modes[profile.scalingMode].name;
		result.scalingModeIdentity = modes[profile.scalingMode].runtimeIdentity;
		for (const auto& effect : modes[profile.scalingMode].effects) {
			result.effectNames.push_back(effect.name);
			result.effectIdentities.push_back(effect.runtimeIdentity);
		}
	}
	wchar_t title[512]{};
	GetWindowTextW(window, title, static_cast<int>(std::size(title)));
	result.windowTitle = title;
	return result;
}

static bool IsPopupWindow(HWND hwndPopup, HWND hwndOwner) noexcept {
	// 检查所有者关系
	{
		HWND hwndCur = hwndPopup;
		while (bool(hwndCur = GetWindowOwner(hwndCur))) {
			if (hwndCur == hwndOwner) {
				return true;
			}
		}
	}

	// 有些游戏不用所有者关系来实现弹窗，而是将主窗口禁用，做到和模态弹窗差不多的效果。
	// 这不可能准确检测，只能尽可能增加限制以减少误判，我们检查三个条件：
	//
	// 1. 主窗口处于禁用状态
	// 2. 两个窗口位于同一个进程
	// 3. 主窗口没有传统意义的弹窗

	if (IsWindowEnabled(hwndOwner)) {
		return false;
	}

	DWORD pid1 = 0;
	DWORD pid2 = 0;
	if (!QueryWindowThreadProcessId(hwndPopup, pid1) ||
		!QueryWindowThreadProcessId(hwndOwner, pid2) || pid1 != pid2) {
		return false;
	}

	// The scaling output and its input helpers are owned by the source on the
	// native path; they are not application modal popups.
	return !EnabledSourcePopup(hwndOwner,
		FindWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME, nullptr));
}

static bool IsReadyForScaling(HWND hwndFore) noexcept {
	// GH#1148
	// 有些游戏刚启动时将窗口创建在屏幕外，初始化完成后再移到屏幕内
	if (!MonitorFromWindow(hwndFore, MONITOR_DEFAULTTONULL)) {
		return false;
	}

	// GH#1200
	// 有些游戏加载时不响应消息，应等待加载完成
	return !Win32Helper::IsWindowHung(hwndFore);
}

void ScalingService::_CheckForegroundTimer_Tick(winrt::DispatcherQueueTimer const&, winrt::IInspectable const&) {
	if (RegionPickerService::Get().IsActive()) {
		return;
	}
	const HWND hwndFore = Win32Helper::GetRealForegroundWindow();
	const auto now = std::chrono::steady_clock::now();

	// Auto-pause on genuine foreground loss to another app when stopEffectsOnTaskSwitch is enabled.
	if (_hwndCurSrc && _scalingRuntime && _scalingRuntime->State() == ScalingState::Scaling &&
		!_scalingRuntime->IsSessionWindowedMode() && !_isManualMonitorCapture) {
		auto& settings = AppSettings::Get();
		const Profile* activeProfile = FindProfileByIdentity(
			settings.DefaultProfile(), settings.Profiles(), _activeFrameSyncProfile);
		if (activeProfile && activeProfile->isStopEffectsOnTaskSwitchEnabled) {
			DWORD forePid = 0;
			if (hwndFore) GetWindowThreadProcessId(hwndFore, &forePid);
			const bool isOwnProcess = forePid == GetCurrentProcessId();
			const bool isOtherApp = hwndFore && hwndFore != _hwndCurSrc &&
				!isOwnProcess && !IsPopupWindow(hwndFore, _hwndCurSrc) &&
				!WindowHelper::IsScreenCaptureOverlayWindow(hwndFore);
			if (isOtherApp) {
				if (_taskSwitchLossSince == std::chrono::steady_clock::time_point{}) {
					_taskSwitchLossSince = now;
				} else if (now - _taskSwitchLossSince >= std::chrono::milliseconds(150)) {
					OnTaskSwitch();
					return;
				}
			} else {
				_taskSwitchLossSince = {};
			}
		}
	} else {
		_taskSwitchLossSince = {};
	}

	// Auto-resume after task-switch pause once the user returns to the same verified source window.
	if (_taskSwitchResumeTarget && (!IsScaling()) &&
		(!_scalingRuntime || _scalingRuntime->State() == ScalingState::Idle)) {
		auto& target = *_taskSwitchResumeTarget;
		DWORD currentPid = 0;
		if (!target.hwnd || !IsWindow(target.hwnd) ||
			!GetWindowThreadProcessId(target.hwnd, &currentPid) || currentPid != target.processId) {
			_taskSwitchResumeTarget.reset();
		} else if (hwndFore == target.hwnd && !IsIconic(target.hwnd) && IsReadyForScaling(target.hwnd)) {
			if (target.focusedSince == std::chrono::steady_clock::time_point{}) {
				target.focusedSince = now;
			} else if (now - target.focusedSince >= std::chrono::milliseconds(400)) {
				auto& settings = AppSettings::Get();
				const Profile* profile = FindProfileByIdentity(
					settings.DefaultProfile(), settings.Profiles(), target.profileIdentity);
				if (!profile) {
					profile = ProfileService::Get().GetProfileForWindow(target.hwnd, false);
				}
				const HWND resumeHwnd = target.hwnd;
				const bool resumeWindowed = target.isWindowedMode;
				const std::optional<int> resumeOverride = target.scalingModeOverride;
				const std::optional<RegionCropOverride> resumeRegion = target.regionOverride;
				const bool resumeManualCapture = target.wasManualCapture;
				const ActiveManualCaptureInfo resumeManualInfo = target.manualCaptureInfo;
				_taskSwitchResumeTarget.reset();
				if (profile) {
					Logger::Get().Info("Task switch: source window regained focus; auto-resuming scaling");
					Profile effectiveProfile = *profile;
					if (resumeOverride && *resumeOverride >= 0 &&
						static_cast<size_t>(*resumeOverride) < settings.ScalingModes().size()) {
						effectiveProfile.scalingMode = *resumeOverride;
						_isManualCaptureScalingModeOverridden = true;
					}
					_activeRegionCropOverride = resumeRegion;
					if (resumeManualCapture) {
						_isManualCaptureActive = true;
						_activeManualCapture = resumeManualInfo;
					}
					if (!_StartScale(resumeHwnd, effectiveProfile, resumeWindowed, false,
						{}, {}, StartupReason::InitialStart, {}, resumeRegion)) {
						_activeRegionCropOverride.reset();
						if (resumeManualCapture) {
							_isManualCaptureActive = false;
							_activeManualCapture = {};
						}
					}
				}
				return;
			}
		} else {
			target.focusedSince = {};
		}
	}

	if (_isAutoScaleSuspended || _isManualCaptureActive) return;
	if (!hwndFore || hwndFore == _hwndChecked) {
		return;
	}

	if (hwndFore != _hwndCurSrc) {
		// 检查自动缩放
		const Profile* profile = ProfileService::Get().GetProfileForWindow(hwndFore, true);
		// 正在缩放窗口时禁止自动缩放它的弹窗
		if (profile && !(_hwndCurSrc && IsPopupWindow(hwndFore, _hwndCurSrc))) {
			// 如果窗口处于某种中间状态则跳过此次检查
			if (!IsReadyForScaling(hwndFore)) {
				return;
			}

			// 自动缩放可以终止当前缩放
			_StartScale(hwndFore, *profile, profile->autoScale == AutoScale::Windowed, true);
		}
	}

	// 避免重复检查
	_hwndChecked = hwndFore;
}

void ScalingService::_ScalingRuntime_StateChanged(ScalingState value) {
	App::Get().Dispatcher().TryEnqueue([this, value]() {
		if (!_scalingRuntime || _scalingRuntime->State() != value) return;
		if (value == ScalingState::Idle || value == ScalingState::Stopping) {
			RtssService::Get().End();
			_activeRtssSession = 0;
			if (const uint64_t activeId = _activeStartupSessionId.load(std::memory_order_acquire); activeId != 0) {
				ToastService::Get().EndScalingLoading(activeId, false);
			}
		}
		bool shouldRestartForSmoothMotion = false;

		if (value == ScalingState::Scaling) {
			StopTimer();
			if (_pendingLiveModeSwitch.active) {
				auto completed = std::move(_pendingLiveModeSwitch);
				_pendingLiveModeSwitch = {};
				if (!completed.isRollback) {
					auto& settings = AppSettings::Get();
					const auto& modes = settings.ScalingModes();
					const int resolvedTargetIdx = ResolveScalingModeIndex(modes, completed.targetScalingModeIdx, completed.targetScalingModeName);
					if (_isManualCaptureActive) {
						_activeManualCapture.effectGroup = completed.targetScalingModeName;
					}
					if (completed.isMonitorCapture) {
						if (completed.monitorCapture) {
							settings.SetLastMonitorCapture(
								completed.monitorCapture->sourceDeviceId,
								completed.monitorCapture->outputDeviceId,
								completed.monitorCapture->sourceDeviceId == completed.monitorCapture->outputDeviceId,
								completed.targetScalingModeName);
						}
					} else if (!completed.preserveOriginalProfile) {
						if (Profile* targetProfile = FindProfileByIdentity(
							settings.DefaultProfile(), settings.Profiles(), completed.profileIdentity)) {
							if (resolvedTargetIdx >= 0 && targetProfile->scalingMode != resolvedTargetIdx) {
								targetProfile->scalingMode = resolvedTargetIdx;
								settings.SaveAsync();
								ProfileService::Get().ScalingModeChanged.Invoke(*targetProfile);
							}
						}
					}
				}
			}
		} else if (value == ScalingState::Idle) {
			if (_pendingLiveModeSwitch.active) {
				if (!_pendingLiveModeSwitch.isRollback) {
					auto rollback = _pendingLiveModeSwitch;
					_pendingLiveModeSwitch.isRollback = true;
					auto& settings = AppSettings::Get();
					const auto& modes = settings.ScalingModes();
					Profile* targetProfile = FindProfileByIdentity(
						settings.DefaultProfile(), settings.Profiles(), rollback.profileIdentity);
					const bool sourceValid = rollback.isMonitorCapture ||
						(rollback.hwndSource && IsWindow(rollback.hwndSource));
					const int resolvedPrevIdx = ResolveScalingModeIndex(modes, rollback.previousScalingModeIdx, rollback.previousScalingModeName);
					if (targetProfile && sourceValid && resolvedPrevIdx >= 0) {
						if (rollback.manualCaptureBackup.active) {
							_isManualCaptureActive = true;
							_isManualMonitorCapture = rollback.isMonitorCapture;
							_activeManualCapture = rollback.manualCaptureBackup;
						}
						_activeRegionCropOverride = rollback.regionOverride;
						Profile prevProfile = *targetProfile;
						prevProfile.scalingMode = resolvedPrevIdx;
						Logger::Get().Warn(fmt::format(
							"Live scaling mode switch to '{}' failed; rolling back to '{}'",
							StrHelper::UTF16ToUTF8(rollback.targetScalingModeName),
							StrHelper::UTF16ToUTF8(rollback.previousScalingModeName)));
						if (_StartScale(rollback.isMonitorCapture ? nullptr : rollback.hwndSource,
							prevProfile, rollback.windowedMode, true,
							rollback.monitorCapture, rollback.overlayState,
							StartupReason::SwitchRollback, rollback.previousScalingModeName,
							rollback.regionOverride)) {
							return;
						}
					}
				}
				_pendingLiveModeSwitch = {};
			}
			_FlushEffectParametersSaves();
			shouldRestartForSmoothMotion = !_isAutoScaleSuspended && _hwndCurSrc &&
				AppSettings::Get().IsSmoothMotionCompatibilityMode();

			// 缩放结束后源窗口位于前台则不要检查自动缩放，用户可能刚通过快捷键或
			// 工具栏终止缩放。_CheckForegroundTimer_Tick 也实现了类似功能，但它
			// 的触发频率较低，容易错过时机。
			const HWND foreground = Win32Helper::GetRealForegroundWindow();
			if (_isManualCaptureActive || foreground == _hwndCurSrc) {
				_hwndChecked = foreground;
			}

			// 缩放结束后清空 _hwndCurSrc，等待状态下则保留
			_hwndCurSrc = NULL;
			_activeRtssSession = 0;
			_lastContentTarget.reset();
			g_activeRtssBaseline = {};
			_isManualCaptureActive = false;
			_isManualMonitorCapture = false;
			_isManualCaptureScalingModeOverridden = false;
			_activeRegionCropOverride.reset();
			_activeSessionRuntimeModeIdx = -1;
			_activeSessionCurrentModeIdx = -1;
			_activeManualCapture = {};
		} else if (value == ScalingState::Stopping) {
			_activeManualCapture.stopping = true;
		}

		IsScalingChanged.Invoke(value == ScalingState::Scaling);

		if (shouldRestartForSmoothMotion) {
			Logger::Get().Info("Smooth Motion 兼容模式：缩放结束后重启 Magpie");
			AppSettings::Get().Save();
			App::Get().RestartForSmoothMotion();
		}
	});
}

void ScalingService::_ScaleForegroundWindow(bool windowedMode) {
	const HWND hWnd = Win32Helper::GetRealForegroundWindow();
	if (!hWnd) {
		return;
	}

	const Profile& profile = *ProfileService::Get().GetProfileForWindow(hWnd, false);
	_StartScale(hWnd, profile, windowedMode, false);
}

bool ScalingService::_StartScale(HWND hWnd, const Profile& profile, bool windowedMode, bool force,
	std::optional<MonitorCaptureTarget> monitorCapture,
	std::optional<OverlaySessionState> initialOverlayState,
	StartupReason startupReason,
	std::wstring_view startupTargetLabel,
	std::optional<RegionCropOverride> regionOverride) {
	assert(bool(hWnd) != monitorCapture.has_value());

	const bool isMonitorCapture = monitorCapture.has_value();
	const ScalingError error = _StartScaleImpl(hWnd, profile, windowedMode, force,
		std::move(monitorCapture), std::move(initialOverlayState),
		startupReason, startupTargetLabel, std::move(regionOverride));
	if (error != ScalingError::NoError) {
		std::string context;
		const auto& modes = AppSettings::Get().ScalingModes();
		if (profile.scalingMode >= 0 && static_cast<size_t>(profile.scalingMode) < modes.size()) {
			const auto& effects = modes[profile.scalingMode].effects;
			for (size_t i = 0; i < effects.size(); ++i) {
				if ((error == ScalingError::ScalingModeUnknownEffect &&
					(effects[i].isRecoveryInvalid || !EffectsService::Get().GetEffect(effects[i].name))) ||
					(error == ScalingError::ConflictingFrameGenerationEffects &&
						ClassifyFrameGenerationEffect(effects[i].name) != FrameGenerationEffectKind::None)) {
					if (!context.empty()) context += '\n';
					context += fmt::format("#{} {}", i + 1, StrHelper::UTF16ToUTF8(effects[i].name));
				}
			}
		}
		auto issue = MakeIssueContext(hWnd, profile);
		if (isMonitorCapture) issue.captureMethod = CaptureMethod::GraphicsCapture;
		ErrorService::Get().Report(error, std::move(context), hWnd, 0, std::move(issue));
	}
	return error == ScalingError::NoError;
}

void ScalingService::_SaveToolbarDock(std::weak_ptr<const uint8_t> profileIdentity,
	bool windowed, ToolbarDock dock, uint32_t runId) {
	// Run and identity checks happen on the settings/UI thread. Never retain a
	// Profile pointer or vector index across the asynchronous handoff.
	if (!_scalingRuntime || _scalingRuntime->State() != ScalingState::Scaling ||
		_scalingRuntime->RunId() != runId) return;
	const auto identity = profileIdentity.lock();
	if (!identity) return;
	auto& settings = AppSettings::Get();
	Profile* target = nullptr;
	if (settings.DefaultProfile().runtimeIdentity == identity) {
		target = &settings.DefaultProfile();
	} else {
		for (auto& profile : settings.Profiles()) {
			if (profile.runtimeIdentity == identity) { target = &profile; break; }
		}
	}
	if (!target) return;
	auto& current = target->toolbarDocks.ForMode(windowed);
	dock = SanitizeToolbarDock(uint32_t(dock));
	if (current == dock) return;
	current = dock;
	settings.SaveAsync();
}

uint64_t ScalingService::_BeginScalingLoading(
	StartupReason reason,
	const RECT& monitorRect,
	std::span<const EffectOption> effects,
	std::wstring_view targetLabel
) noexcept {
	try {
		std::vector<StartupEffectPlanInput> planInputs;
		planInputs.reserve(effects.size());
		for (const auto& ef : effects) {
			bool usesAmdOF = false;
			bool usesNvidiaOF = false;
			bool usesLaminarOF = false;
			if (auto it = ef.parameters.find("opticalFlowMethod"); it != ef.parameters.end()) {
				const int method = static_cast<int>(std::lround(it->second));
				if (method == 1) usesAmdOF = true;
				else if (method == 2) usesNvidiaOF = true;
				else if (method == 3 || method == 4) usesLaminarOF = true;
			} else if (IsFSR3FrameGenerationEffectName(ef.name)) {
				usesAmdOF = true;
			}
			if (!usesAmdOF && !usesNvidiaOF && !usesLaminarOF && IsDLSSFrameGenerationEffectName(ef.name)) {
				if (auto pIt = ef.parameters.find("renderPreset"); pIt != ef.parameters.end() &&
					static_cast<int>(std::lround(pIt->second)) == 3) {
					usesAmdOF = true;
				}
			}
			planInputs.push_back(StartupEffectPlanInput{ ef.name, usesAmdOF, usesNvidiaOF, usesLaminarOF });
		}
		const uint64_t startupSessionId = _startupSessionId.fetch_add(1, std::memory_order_relaxed) + 1;
		_activeStartupSessionId.store(startupSessionId, std::memory_order_release);
		ToastService::Get().BeginScalingLoading(
			startupSessionId,
			monitorRect,
			StartupProgressPlan::Build(planInputs, reason),
			std::wstring(targetLabel));
		return startupSessionId;
	} catch (...) {
		return 0;
	}
}

ScalingError ScalingService::_StartScaleImpl(HWND hWnd, const Profile& profile, bool windowedMode, bool force,
	std::optional<MonitorCaptureTarget> monitorCapture,
	std::optional<OverlaySessionState> initialOverlayState,
	StartupReason startupReason,
	std::wstring_view startupTargetLabel,
	std::optional<RegionCropOverride> regionOverride) {
	// ScalingRuntime::Start 会检查是否正在缩放，这里提前检查以避免无效操作
	if (!force && _scalingRuntime->State() == ScalingState::Scaling) {
		return ScalingError::NoError;
	}

	if (hWnd && WindowHelper::IsForbiddenSystemWindow(hWnd)) {
		return ScalingError::NoError;
	}

	if (profile.scalingMode < 0 || static_cast<uint32_t>(profile.scalingMode) >=
		ScalingModesService::Get().GetScalingModeCount()) {
		return ScalingError::ScalingModeNotSelected;
	}

	const ScalingMode& scalingMode =
		ScalingModesService::Get().GetScalingMode(profile.scalingMode);
	if (scalingMode.hdrMigrationInvalid) {
		Logger::Get().Error("Invalid HDR trial configuration retained for recovery");
		return ScalingError::HdrComponentInvalidParameters;
	}
	const std::vector<EffectItem>& effects = scalingMode.effects;
	if (effects.empty()) {
		return ScalingError::ScalingModeEmpty;
	} else {
		for (const EffectItem& effect : effects) {
			if (effect.isRecoveryInvalid || !EffectsService::Get().GetEffect(effect.name)) {
				// 存在无法解析的效果
				return ScalingError::ScalingModeUnknownEffect;
			}
		}
	}

	const FrameGenerationChainValidation frameGeneration =
		ValidateFrameGenerationChain(effects);
	if (frameGeneration.HasConflict()) {
		Logger::Get().Error(fmt::format(
			"Scaling mode '{}' contains {} frame-generation effects",
			StrHelper::UTF16ToUTF8(scalingMode.name), frameGeneration.count));
		return ScalingError::ConflictingFrameGenerationEffects;
	}

	if (profile.Is3DGameMode() && windowedMode) {
		return ScalingError::Windowed3DGameMode;
	}
	if (windowedMode && profile.captureMethod == CaptureMethod::DesktopDuplication) {
		return ScalingError::WindowedDesktopDuplication;
	}

	ScalingOptions options;
	options.scalingModeIdx = static_cast<uint32_t>(profile.scalingMode);
	options.scalingModeName = scalingMode.name;
	options.legacyHdrCaptureIntent = scalingMode.legacyHdrCaptureIntent;
	options.initialOverlayState = std::move(initialOverlayState);

	{
		const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
		const auto& allModes = AppSettings::Get().ScalingModes();
		options.availableScalingModes.reserve(allModes.size());
		for (uint32_t idx = 0; idx < allModes.size(); ++idx) {
			const ScalingMode& candidate = allModes[idx];
			LiveScalingModeOption opt;
			opt.index = idx;
			opt.name = candidate.name;
			opt.effectChain = FormatScalingModeEffects(candidate.effects);
			if (candidate.hdrMigrationInvalid) {
				opt.valid = false;
				opt.disabledReason = std::wstring(loader.GetString(L"Home_CaptureSource_Block_HdrInvalid"));
			} else if (candidate.effects.empty()) {
				opt.valid = false;
				opt.disabledReason = std::wstring(loader.GetString(L"Home_CaptureSource_Block_EmptyEffectGroup"));
			} else {
				bool hasUnknown = false;
				for (const EffectItem& effect : candidate.effects) {
					if (effect.isRecoveryInvalid || !EffectsService::Get().GetEffect(effect.name)) {
						hasUnknown = true;
						break;
					}
				}
				if (hasUnknown) {
					opt.valid = false;
					opt.disabledReason = std::wstring(loader.GetString(L"Home_CaptureSource_Block_UnknownEffect"));
				} else if (ValidateFrameGenerationChain(candidate.effects).HasConflict()) {
					opt.valid = false;
					opt.disabledReason = std::wstring(loader.GetString(L"Home_CaptureSource_Block_ConflictingFrameGen"));
				}
			}
			options.availableScalingModes.push_back(std::move(opt));
		}
	}

	options.effects.reserve(effects.size());
	for (const EffectItem& effectItem : effects) {
		options.effects.push_back((EffectOption)effectItem);
	}

	// 尝试启用触控支持
	bool isTouchSupportEnabled = false;
	if (hWnd && !TouchHelper::TryLaunchTouchHelper(isTouchSupportEnabled)) {
		Logger::Get().Error("TryLaunchTouchHelper 失败");
		return ScalingError::TouchSupport;
	}

	options.graphicsCardId = profile.graphicsCardId;
	options.gpuPriority = profile.gpuPriority;
	options.cpuPriority = profile.cpuPriority;
	options.publicationBufferMode = profile.publicationBufferMode;
	options.duplicateFrameDetectionMode = profile.duplicateFrameDetectionMode;
	options.captureMethod = monitorCapture ? CaptureMethod::GraphicsCapture : profile.captureMethod;
	options.monitorCapture = std::move(monitorCapture);
	options.isSimpleFrameRefresh = false;
	ApplyFrameRefreshSettings(options, profile.frameRefresh, false);
	const RtssSettings effectiveRtss = EffectiveRtssSettings(profile.rtss, false);
	options.rtssContentSync = !options.monitorCapture.has_value() &&
		effectiveRtss.scope != RtssScope::None;
	options.rtssGlobalScope = !options.monitorCapture.has_value() &&
		effectiveRtss.scope == RtssScope::Global;
	options.parameterSession = std::make_shared<EffectParameterSessionState>(
		options.effects, options.frameRefresh, options.isSimpleFrameRefresh,
		options.rtssContentSync, options.rtssGlobalScope,
		options.gpuPriority, options.cpuPriority,
		options.publicationBufferMode, options.duplicateFrameDetectionMode);
	options.multiMonitorUsage = profile.multiMonitorUsage;
	options.preferredMonitorId = profile.preferredMonitorId;
	options.destAlignment = profile.destAlignment;
	options.cursorInterpolationMode = profile.cursorInterpolationMode;
	options.flags = profile.scalingFlags;

	options.IsWindowedMode(windowedMode);
	options.IsTouchSupportEnabled(isTouchSupportEnabled);
	if (options.monitorCapture) options.Is3DGameMode(false);

	switch (profile.initialWindowedScaleFactor) {
	case InitialWindowedScaleFactor::Auto:
		options.initialWindowedScaleFactor = 0.0f;
		break;
	case InitialWindowedScaleFactor::x1:
		options.initialWindowedScaleFactor = 1.0f;
		break;
	case InitialWindowedScaleFactor::x1_25:
		options.initialWindowedScaleFactor = 1.25f;
		break;
	case InitialWindowedScaleFactor::x1_5:
		options.initialWindowedScaleFactor = 1.5f;
		break;
	case InitialWindowedScaleFactor::x1_75:
		options.initialWindowedScaleFactor = 1.75f;
		break;
	case InitialWindowedScaleFactor::x2:
		options.initialWindowedScaleFactor = 2.0f;
		break;
	case InitialWindowedScaleFactor::x3:
		options.initialWindowedScaleFactor = 3.0f;
		break;
	case InitialWindowedScaleFactor::Custom:
		options.initialWindowedScaleFactor = profile.customInitialWindowedScaleFactor;
		break;
	default:
		options.initialWindowedScaleFactor = 0.0f;
		break;
	}

	if (hWnd && regionOverride.has_value()) {
		options.cropping = regionOverride->cropping;
		options.cropTargetChildHwnd = regionOverride->trackedChildHwnd;
	} else if (hWnd && profile.isCroppingEnabled) {
		options.cropping = profile.cropping;
	}

	switch (profile.cursorScaling) {
	case CursorScaling::x0_5:
		options.cursorScaling = 0.5f;
		break;
	case CursorScaling::x0_75:
		options.cursorScaling = 0.75f;
		break;
	case CursorScaling::NoScaling:
		options.cursorScaling = 1.0f;
		break;
	case CursorScaling::x1_25:
		options.cursorScaling = 1.25f;
		break;
	case CursorScaling::x1_5:
		options.cursorScaling = 1.5f;
		break;
	case CursorScaling::x2:
		options.cursorScaling = 2.0f;
		break;
	case CursorScaling::Source:
		// 0 或负值表示和源窗口缩放比例相同
		options.cursorScaling = 0.0f;
		break;
	case CursorScaling::Custom:
		options.cursorScaling = profile.customCursorScaling;
		break;
	default:
		options.cursorScaling = 1.0f;
		break;
	}

	if (profile.isAutoHideCursorEnabled) {
		options.autoHideCursorDelay = profile.autoHideCursorDelay;
	}

	options.isParameterFocusSwitchingEnabled = profile.isParameterFocusSwitchingEnabled;
	options.mainUI = RegisterSessionWindow(App::Get().MainWindow().Handle());

	// 应用全局配置
	AppSettings& settings = AppSettings::Get();
	options.toolbarShortcutLabels = GetToolbarShortcutLabels();
	options.IsDeveloperMode(settings.IsDeveloperMode());
	options.IsDebugMode(settings.IsDebugMode());
	options.IsBenchmarkMode(settings.IsBenchmarkMode());
	options.IsTopmostDisabled(settings.IsTopmostDisabled());
	options.IsEffectCacheDisabled(settings.IsEffectCacheDisabled());
	options.IsFontCacheDisabled(settings.IsFontCacheDisabled());
	options.IsSaveEffectSources(settings.IsSaveEffectSources());
	options.IsWarningsAreErrors(settings.IsWarningsAreErrors());
	options.IsAllowScalingMaximized(profile.IsAllowScalingMaximized() || (hWnd && regionOverride.has_value()));
	options.IsSimulateExclusiveFullscreen(hWnd && profile.IsSimulateExclusiveFullscreen());
	options.duplicateFrameDetectionMode = profile.duplicateFrameDetectionMode;
	options.developerDynamicStatsAvailable = settings.IsStatisticsForDynamicDetectionEnabled();
	options.IsStatisticsForDynamicDetectionEnabled(
		settings.IsStatisticsForDynamicDetectionEnabled() &&
		profile.duplicateFrameDetectionMode == DuplicateFrameDetectionMode::Dynamic);
	options.IsInlineParams(settings.IsInlineParams());
	options.IsFP16Disabled(settings.IsFP16Disabled());
	options.frameSyncProfileIdentity = profile.runtimeIdentity;
	_activeFrameSyncProfile = profile.runtimeIdentity;
	g_activeRtssBaseline = {
		profile.runtimeIdentity,
		options.monitorCapture.has_value() ? RtssSettings{} : effectiveRtss,
		options.monitorCapture.has_value(),
		options.rtssGlobalScope
	};
	// ApplyFrameRefreshSettings supplies an explicit, default-off profile VRR
	// request. The dormant global vrr setting remains ignored.

	options.fullscreenInitialToolbarState = settings.FullscreenInitialToolbarState();
	options.windowedInitialToolbarState = settings.WindowedInitialToolbarState();
	options.toolbarDocks = profile.toolbarDocks;
	options.saveToolbarDock = [identity = std::weak_ptr<const uint8_t>(profile.runtimeIdentity)](
		bool windowed, ToolbarDock dock, uint32_t runId) noexcept {
		App::Get().Dispatcher().TryEnqueue([identity, windowed, dock, runId] {
			ScalingService::Get()._SaveToolbarDock(identity, windowed, dock, runId);
		});
	};
	options.screenshotContent = settings.ScreenshotContent();
	options.screenshotsDir = settings.ScreenshotsDir();
	if (options.screenshotsDir.empty()) {
		// 回落到使用当前目录
		options.screenshotsDir = L".";
	}

	options.overlayOptions = settings.OverlayOptions();

	options.showToast = [](HWND hwndTarget, std::wstring_view msg) noexcept {
		if (hwndTarget) ToastService::Get().ShowMessageOnWindow({}, msg, hwndTarget);
		else ToastService::Get().ShowMessageInApp({}, msg);
	};

	IssueContext issueContext = MakeIssueContext(hWnd, profile);
	issueContext.captureMethod = options.captureMethod;
	issueContext.dlssNrSession = options.dlssNrSession;
	ErrorService::Get().BeginScalingSession(options.dlssNrSession, issueContext);
	options.dlssNrStatusChanged = [issueContext](uint32_t runId, uint32_t index, const DlssNrStatus& status) {
		ErrorService::Get().DlssNrStatusChanged(runId, index, status, issueContext);
	};
	options.openDlssNrHelp = [issueContext](uint32_t index) {
		App::Get().Dispatcher().TryEnqueue([issueContext, index] {
			if (issueContext.dlssNrSession != ErrorService::Get().DlssNrSession()) return;
			const auto snapshot = issueContext.dlssNrSession->Read();
			if (index >= snapshot.effects.size()) return;
			IssueContext context = issueContext;
			context.runId = snapshot.runId;
			context.effectIndex = index;
			context.dlssNrStatus = snapshot.effects[index];
			if (context.dlssNrStatus->Failed()) ErrorService::Get().Report(
				context.dlssNrStatus->state == DlssNrState::Stopped ? ScalingError::DlssNrStopped : ScalingError::DlssNrUnavailable,
				{}, nullptr, 0, context);
			App::Get().ShowMainWindow();
			if (const auto root = App::Get().RootPage()) root->NavigateToHome();
		});
	};
	options.showError = [issueContext](HWND target, ScalingError error) noexcept {
		auto context = issueContext;
		context.runId = context.dlssNrSession->Read().runId;
		ErrorService::Get().Report(error, {}, target, 0, std::move(context));
	};
	options.reportErrorDetails = [issueContext](HWND target, ScalingError error, std::string_view context, uint32_t systemError) noexcept {
		auto issue = issueContext;
		issue.runId = issue.dlssNrSession->Read().runId;
		ErrorService::Get().Report(error, std::string(context), target, systemError, std::move(issue));
	};

	options.save = [](const ScalingOptions& options, HWND /*hwndScaling*/) noexcept {
		App::Get().Dispatcher().TryEnqueue(
			[overlayOptions(options.overlayOptions)]() {
				AppSettings::Get().OverlayOptions() = std::move(overlayOptions);
				AppSettings::Get().SaveAsync();
			}
		);
	};
	options.revertEffectParameter = [modeIdx = options.scalingModeIdx, modeName = options.scalingModeName](
		uint32_t effectIdx, const EffectOption& previousEffect, const std::string& parameter, float rejected, float previous) {
		App::Get().Dispatcher().TryEnqueue([modeIdx, modeName, effectIdx, previousEffect, parameter, rejected, previous] {
			auto& modes = AppSettings::Get().ScalingModes();
			const int resolvedIdx = ResolveScalingModeIndex(modes, static_cast<int>(modeIdx), modeName);
			if (resolvedIdx < 0 || effectIdx >= modes[resolvedIdx].effects.size()) return;
			auto& effect = modes[resolvedIdx].effects[effectIdx];
			if (StrHelper::UTF16ToUTF8(effect.name) != previousEffect.name ||
				effect.scale != previousEffect.scale || effect.scalingType != previousEffect.scalingType) return;
			// A later settings/toolbar edit wins over this older failed request.
			if (!RestoreRejectedEffectParameter(effect.parameters, StrHelper::UTF8ToUTF16(parameter), rejected, previous)) return;
			ScalingModesService::Get().EffectParametersChanged.Invoke(static_cast<uint32_t>(resolvedIdx), effectIdx);
			AppSettings::Get().SaveAsync();
		});
	};

	options.requestEffectParameters = [](
		const ScalingOptions& sessionOptions,
		EffectParametersRequest&& request
	) noexcept -> bool {
		// Do not discard edits while a previous request is queued. Each request
		// owns its snapshot; disk writes are coalesced on the UI thread.
		try {
			return App::Get().Dispatcher().TryEnqueue([
				sessionOptions = ScalingOptions(sessionOptions), request = std::move(request)
			]() mutable {
				const auto state = request.saveState;
				const uint64_t revision = request.revision;
				try {
					ScalingService::Get()._HandleEffectParametersRequest(
						std::move(sessionOptions), std::move(request));
				} catch (...) {
					Logger::Get().Error("Effect parameter request failed with an exception");
					state->Complete(revision, EffectParametersSaveError::WriteFailed);
				}
			});
		} catch (...) {
			Logger::Get().Error("Unable to enqueue effect parameter changes");
			return false;
		}
	};

	options.requestSwitchScalingMode = [](
		const ScalingOptions& sessionOptions,
		SwitchScalingModeRequest&& request
	) noexcept -> bool {
		try {
			return App::Get().Dispatcher().TryEnqueue([
				sessionOptions = ScalingOptions(sessionOptions), request = std::move(request)
			]() mutable {
				try {
					ScalingService::Get()._HandleSwitchScalingModeRequest(
						std::move(sessionOptions), std::move(request));
				} catch (...) {
					Logger::Get().Error("Live scaling mode switch failed with an exception");
				}
			});
		} catch (...) {
			Logger::Get().Error("Unable to enqueue live scaling mode switch");
			return false;
		}
	};

	_lastContentTarget.reset();
	_activeRtssSession = 0;
	if (hWnd) {
		_activeRtssSession = RtssService::Get().Begin(hWnd, profile.runtimeIdentity, profile.rtss);
		options.contentTargetChanged = [this](HWND source, bool fixed, double baseRate, bool constrained) {
			App::Get().Dispatcher().TryEnqueue([this, source, fixed, baseRate, constrained] {
				_lastContentTarget = CachedContentTarget{ source, fixed, baseRate, constrained };
				const uint64_t rtssSession = _activeRtssSession;
				RtssService::Get().ContentTargetChanged(rtssSession, source, fixed, baseRate, constrained);
			});
		};
	} else {
		RtssService::Get().End();
	}

	RECT loadingMonitorRect{};
	auto resolveMonitorRect = [&]() noexcept -> RECT {
		const auto displays = Win32Helper::GetDisplayMonitors();
		if (options.monitorCapture) {
			if (const auto* output = Win32Helper::FindDisplayMonitor(displays, options.monitorCapture->outputDeviceId)) {
				return output->rect;
			}
		}
		if (!options.IsWindowedMode() && options.multiMonitorUsage == MultiMonitorUsage::Specific &&
			!options.preferredMonitorId.empty()) {
			if (const auto* preferred = Win32Helper::FindDisplayMonitor(displays, options.preferredMonitorId)) {
				return preferred->rect;
			}
		}
		if (hWnd) {
			if (HMONITOR hMon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST)) {
				MONITORINFO mi{ sizeof(MONITORINFO) };
				if (GetMonitorInfoW(hMon, &mi)) {
					return mi.rcMonitor;
				}
			}
		}
		if (!displays.empty()) {
			return displays[0].rect;
		}
		return RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
	};
	loadingMonitorRect = resolveMonitorRect();

	options.beginStartupProgress = [](
		StartupReason reason,
		const RECT& monitorRect,
		const std::vector<EffectOption>& restartEffects,
		std::wstring_view targetLabel
	) noexcept -> uint64_t {
		return ScalingService::Get()._BeginScalingLoading(reason, monitorRect, restartEffects, targetLabel);
	};
	options.reportStartupProgress = [](const StartupProgressEvent& ev) {
		ToastService::Get().ReportScalingLoadingProgress(ev);
	};
	const uint64_t startupSessionId = _BeginScalingLoading(
		startupReason, loadingMonitorRect, options.effects, startupTargetLabel);
	options.startupSessionId = startupSessionId;

	if (!_scalingRuntime->Start(hWnd, std::move(options), force)) {
		ToastService::Get().EndScalingLoading(startupSessionId, false);
		RtssService::Get().End();
		_activeRtssSession = 0;
		_lastContentTarget.reset();
		g_activeRtssBaseline = {};
		return ScalingError::ScalingFailedGeneral;
	}

	_hwndCurSrc = hWnd;
	_activeSessionRuntimeModeIdx = profile.scalingMode;
	_activeSessionCurrentModeIdx = profile.scalingMode;
	if (!force) _isAutoScaleSuspended = false;
	return ScalingError::NoError;
}

void ScalingService::_ScheduleEffectParametersSave(const EffectParametersRequest& request) {
	if (!_effectParametersSaveTimer) {
		_effectParametersSaveTimer = App::Get().Dispatcher().CreateTimer();
		_effectParametersSaveTimer.IsRepeating(false);
		_effectParametersSaveTimer.Tick([this](auto const&, auto const&) {
			_FlushEffectParametersSaves();
		});
	}
	const auto now = std::chrono::steady_clock::now();
	if (_pendingEffectParametersSaves.empty()) _firstEffectParametersEdit = now;
	auto existing = std::ranges::find(_pendingEffectParametersSaves,
		request.saveState, &PendingEffectParametersSave::state);
	if (existing == _pendingEffectParametersSaves.end()) {
		_pendingEffectParametersSaves.push_back({ request.saveState, request.revision });
	} else {
		existing->revision = request.revision;
	}
	// Save after 300 ms of inactivity, and at least once per second during a drag.
	_effectParametersSaveTimer.Stop();
	if (now - _firstEffectParametersEdit >= std::chrono::seconds(1)) {
		_FlushEffectParametersSaves();
	} else {
		_effectParametersSaveTimer.Interval(std::chrono::milliseconds(300));
		_effectParametersSaveTimer.Start();
	}
}

void ScalingService::EffectParameterEdited(uint32_t modeIdx, uint32_t effectIdx,
	const std::string& parameter, float value) {
	if (!_scalingRuntime || (!IsScaling() && _scalingRuntime->State() != ScalingState::Starting)) return;
	const auto& modes = AppSettings::Get().ScalingModes();
	if (modeIdx >= modes.size() || effectIdx >= modes[modeIdx].effects.size()) return;
	const uint32_t runtimeModeIdx = (_activeSessionCurrentModeIdx >= 0 &&
		modeIdx == static_cast<uint32_t>(_activeSessionCurrentModeIdx) &&
		_activeSessionRuntimeModeIdx >= 0)
		? static_cast<uint32_t>(_activeSessionRuntimeModeIdx) : modeIdx;
	_scalingRuntime->UpdateEffectParameterFromSettings(runtimeModeIdx, modes[modeIdx].name,
		effectIdx, static_cast<EffectOption>(modes[modeIdx].effects[effectIdx]), parameter, value);
}

void ScalingService::RetryConfigurationSave(std::function<void(bool)> completed) {
	// Capture only failed revisions. A newer edit/conflict must keep its own result.
	std::vector<std::pair<std::shared_ptr<EffectParametersSaveState>, uint64_t>> failed;
	for (const auto& weak : _parameterSaveStates) {
		if (auto state = weak.lock()) {
			const auto result = state->result.load(std::memory_order_acquire);
			if ((result & 7) == static_cast<uint64_t>(EffectParametersSaveError::WriteFailed))
				failed.emplace_back(std::move(state), result);
		}
	}
	AppSettings::Get().SaveAsync([failed = std::move(failed), completed = std::move(completed)](bool succeeded) {
		if (succeeded) {
			for (const auto& [state, result] : failed) {
				auto expected = result;
				state->result.compare_exchange_strong(expected, result & ~uint64_t(7), std::memory_order_acq_rel);
			}
		}
		if (completed) completed(succeeded);
	});
}

void ScalingService::_FlushEffectParametersSaves(bool synchronous) {
	if (_effectParametersSaveTimer) _effectParametersSaveTimer.Stop();
	if (_pendingEffectParametersSaves.empty()) return;
	auto pending = std::exchange(_pendingEffectParametersSaves, {});
	auto complete = [pending = std::move(pending)](bool succeeded) noexcept {
		for (const auto& item : pending) {
			item.state->Complete(item.revision, succeeded ?
				EffectParametersSaveError::None : EffectParametersSaveError::WriteFailed);
		}
	};
	if (synchronous) {
		complete(AppSettings::Get().Save());
	} else {
		AppSettings::Get().SaveAsync(std::move(complete));
	}
}

void ScalingService::_SyncActiveRtssSession(const Profile& profile) {
	if (!_scalingRuntime) return;
	const ScalingState state = _scalingRuntime->State();
	if (state != ScalingState::Scaling && state != ScalingState::Starting) return;
	if (_activeFrameSyncProfile.lock() != profile.runtimeIdentity) return;
	if (g_activeRtssBaseline.isMonitorCapture || !_hwndCurSrc) return;

	const RtssSettings desired = EffectiveRtssSettings(profile.rtss, false);
	const RtssSettings& baseline = g_activeRtssBaseline.effectiveRtss;
	if (desired.scope == RtssScope::None) {
		if (baseline.scope != RtssScope::None || _activeRtssSession != 0) {
			RtssService::Get().End();
			_activeRtssSession = 0;
		}
		g_activeRtssBaseline.effectiveRtss = {};
		return;
	}

	g_activeRtssBaseline.preferredGlobalScope = (desired.scope == RtssScope::Global);
	const bool needsStart = _activeRtssSession == 0 ||
		baseline.scope != desired.scope ||
		baseline.exitPolicy != desired.exitPolicy ||
		baseline.rateMode != desired.rateMode;
	if (needsStart) {
		_activeRtssSession = RtssService::Get().Begin(_hwndCurSrc, profile.runtimeIdentity, profile.rtss);
		if (_lastContentTarget) {
			const auto& target = *_lastContentTarget;
			RtssService::Get().ContentTargetChanged(
				_activeRtssSession, target.source, target.fixed, target.baseRate, target.constrained);
		}
	}
	g_activeRtssBaseline.effectiveRtss = desired;
}

void ScalingService::_HandleEffectParametersRequest(
	ScalingOptions&& sessionOptions,
	EffectParametersRequest&& request
) {
	std::erase_if(_parameterSaveStates, [](const auto& state) { return state.expired(); });
	if (std::ranges::none_of(_parameterSaveStates, [&](const auto& state) { return state.lock() == request.saveState; }))
		_parameterSaveStates.push_back(request.saveState);
	auto fail = [&](EffectParametersSaveError error) noexcept {
		request.saveState->Complete(request.revision, error);
		if (error == EffectParametersSaveError::Conflict) {
			ErrorService::Get().Report(ScalingError::EffectParameterConflict,
				StrHelper::UTF16ToUTF8(sessionOptions.scalingModeName), request.hwndScaling);
		}
	};
	const bool restart = request.kind == EffectParametersRequestKind::SaveAndRestart;
	if ((request.saveState->result.load(std::memory_order_acquire) & 7) ==
		static_cast<uint64_t>(EffectParametersSaveError::Conflict)) {
		fail(EffectParametersSaveError::Conflict);
		return;
	}
	// Persist already submitted edits even if scaling has just stopped. Only
	// restarting needs live HWNDs and the same scaling run.
	if (restart) {
		if (!_scalingRuntime || _scalingRuntime->State() != ScalingState::Scaling ||
			request.scalingRunId != _scalingRuntime->RunId()) {
			fail(EffectParametersSaveError::SessionExpired);
			return;
		}
		const bool isMonitorCapture = sessionOptions.monitorCapture.has_value();
		if (!IsWindow(request.hwndScaling) ||
			(!isMonitorCapture && (!IsWindow(request.hwndSource) || request.hwndSource != _hwndCurSrc))) {
			fail(EffectParametersSaveError::SourceUnavailable);
			return;
		}
	}

	auto& settings = AppSettings::Get();
	Profile* frameSyncProfile = FindProfileByIdentity(settings.DefaultProfile(), settings.Profiles(),
		sessionOptions.frameSyncProfileIdentity);
	if (!frameSyncProfile) { fail(EffectParametersSaveError::SessionExpired); return; }
	FrameRefreshSettings mergedFrameRefresh = frameSyncProfile->frameRefresh;
	if (!MergeFrameRefreshSettings(mergedFrameRefresh, request.previousFrameRefresh, request.frameRefresh)) {
		fail(EffectParametersSaveError::Conflict);
		return;
	}
	const bool isMonitorCaptureSession = sessionOptions.monitorCapture.has_value();
	const bool currentRtssSync = !isMonitorCaptureSession &&
		EffectiveRtssSettings(frameSyncProfile->rtss, false).scope != RtssScope::None;
	bool nextRtssSync = currentRtssSync;
	bool rtssChanged = false;
	if (!isMonitorCaptureSession && request.rtssContentSync != request.previousRtssContentSync) {
		if (currentRtssSync != request.previousRtssContentSync &&
			currentRtssSync != request.rtssContentSync) {
			fail(EffectParametersSaveError::Conflict);
			return;
		}
		nextRtssSync = request.rtssContentSync;
		rtssChanged = (nextRtssSync != currentRtssSync);
	}
	GpuPriorityMode mergedGpuPriority = frameSyncProfile->gpuPriority;
	CpuPriorityMode mergedCpuPriority = frameSyncProfile->cpuPriority;
	PublicationBufferMode mergedPublicationBufferMode = frameSyncProfile->publicationBufferMode;
	DuplicateFrameDetectionMode mergedDuplicateFrameDetectionMode = frameSyncProfile->duplicateFrameDetectionMode;
	bool performanceChanged = false;
	if (request.hasPerformanceFields) {
		auto mergeField = [&](auto& current, auto prev, auto next) -> bool {
			if (next == prev) return true;
			if (current != prev && current != next) return false;
			if (current != next) {
				current = next;
				performanceChanged = true;
			}
			return true;
		};
		if (!mergeField(mergedGpuPriority, request.previousGpuPriority, request.gpuPriority) ||
			!mergeField(mergedCpuPriority, request.previousCpuPriority, request.cpuPriority) ||
			!mergeField(mergedPublicationBufferMode, request.previousPublicationBufferMode, request.publicationBufferMode) ||
			!mergeField(mergedDuplicateFrameDetectionMode, request.previousDuplicateFrameDetectionMode, request.duplicateFrameDetectionMode)) {
			fail(EffectParametersSaveError::Conflict);
			return;
		}
	}
	std::vector<ScalingMode>& modes = settings.ScalingModes();
	const int resolvedModeIdx = ResolveScalingModeIndex(modes, static_cast<int>(sessionOptions.scalingModeIdx), sessionOptions.scalingModeName);
	if (resolvedModeIdx < 0) {
		fail(EffectParametersSaveError::Conflict);
		return;
	}
	ScalingMode& mode = modes[resolvedModeIdx];
	if (mode.hdrMigrationInvalid || mode.legacyHdrCaptureIntent != sessionOptions.legacyHdrCaptureIntent) {
		fail(EffectParametersSaveError::SessionExpired); return;
	}
	if (mode.effects.size() != sessionOptions.effects.size() ||
		request.effects.size() != mode.effects.size() ||
		request.previousEffects.size() != mode.effects.size()) {
		fail(EffectParametersSaveError::Conflict);
		return;
	}

	auto merged = mode.effects;
	for (size_t i = 0; i < merged.size(); ++i) {
		EffectItem& destination = merged[i];
		const EffectOption& session = sessionOptions.effects[i];
		if (StrHelper::UTF16ToUTF8(destination.name) != session.name ||
			request.effects[i].name != session.name ||
			request.previousEffects[i].name != session.name ||
			!MergeEffectScalingChanges(destination, request.previousEffects[i], request.effects[i])) {
			fail(EffectParametersSaveError::Conflict);
			return;
		}
		phmap::flat_hash_map<std::wstring, float> before, after;
		for (const auto& [name, value] : request.previousEffects[i].parameters) {
			before[StrHelper::UTF8ToUTF16(name)] = value;
		}
		for (const auto& [name, value] : request.effects[i].parameters) {
			after[StrHelper::UTF8ToUTF16(name)] = value;
		}
		if (destination.name == L"DLSSNR\\DLSSNR_AI_Filter") {
			NormalizeDLSSNRDetailParameters(before);
			NormalizeDLSSNRDetailParameters(after);
			NormalizeDLSSNRDetailParameters(destination.parameters);
		}
		if (!MergeEffectParameterChanges(destination.parameters, before, after)) {
			fail(EffectParametersSaveError::Conflict);
			return;
		}
		NormalizeFrameGenerationParameters(destination);
	}
	mode.effects = std::move(merged);
	const bool frameRefreshChanged = frameSyncProfile->frameRefresh != mergedFrameRefresh;
	if (frameRefreshChanged) {
		frameSyncProfile->frameRefresh = mergedFrameRefresh;
	}
	if (performanceChanged) {
		const bool dupChanged = frameSyncProfile->duplicateFrameDetectionMode != mergedDuplicateFrameDetectionMode;
		frameSyncProfile->gpuPriority = mergedGpuPriority;
		frameSyncProfile->cpuPriority = mergedCpuPriority;
		frameSyncProfile->publicationBufferMode = mergedPublicationBufferMode;
		frameSyncProfile->duplicateFrameDetectionMode = mergedDuplicateFrameDetectionMode;
		if (dupChanged && mergedDuplicateFrameDetectionMode != DuplicateFrameDetectionMode::Dynamic) {
			auto& profiles = ProfileService::Get();
			bool anyDynamic = profiles.DefaultProfile().duplicateFrameDetectionMode == DuplicateFrameDetectionMode::Dynamic;
			for (uint32_t i = 0; !anyDynamic && i < profiles.GetProfileCount(); ++i) {
				anyDynamic = profiles.GetProfile(i).duplicateFrameDetectionMode == DuplicateFrameDetectionMode::Dynamic;
			}
			if (!anyDynamic) {
				settings.IsStatisticsForDynamicDetectionEnabled(false);
			}
		}
	}
	if (rtssChanged) {
		const bool sameActiveProfile = g_activeRtssBaseline.profileIdentity.lock() == frameSyncProfile->runtimeIdentity &&
			!g_activeRtssBaseline.isMonitorCapture;
		if (nextRtssSync) {
			if (frameSyncProfile->rtss.scope == RtssScope::None) {
				const bool useGlobal = sameActiveProfile
					? g_activeRtssBaseline.preferredGlobalScope
					: (sessionOptions.parameterSession
						? sessionOptions.parameterSession->PreferredRtssGlobalScope()
						: sessionOptions.rtssGlobalScope);
				frameSyncProfile->rtss.scope = useGlobal ? RtssScope::Global : RtssScope::Target;
			}
		} else {
			if (frameSyncProfile->rtss.scope != RtssScope::None) {
				const bool isGlobal = frameSyncProfile->rtss.scope == RtssScope::Global;
				if (sameActiveProfile) g_activeRtssBaseline.preferredGlobalScope = isGlobal;
				if (sessionOptions.parameterSession) sessionOptions.parameterSession->PreferredRtssGlobalScope(isGlobal);
			}
			frameSyncProfile->rtss.scope = RtssScope::None;
		}
		frameSyncProfile->rtss.rateMode = RtssRateMode::ContentSync;
	}
	_SyncActiveRtssSession(*frameSyncProfile);
	if (frameRefreshChanged || performanceChanged) {
		ProfileService::Get().FrameRefreshChanged.Invoke(*frameSyncProfile);
	}
	if (rtssChanged) {
		ProfileService::Get().RtssSettingsChanged.Invoke(*frameSyncProfile);
	}
	const SessionPerformanceSettings desiredPerf{
		mergedFrameRefresh,
		!isMonitorCaptureSession && nextRtssSync,
		frameSyncProfile->gpuPriority,
		frameSyncProfile->cpuPriority,
		frameSyncProfile->publicationBufferMode,
		frameSyncProfile->duplicateFrameDetectionMode
	};
	if (sessionOptions.parameterSession) {
		const bool policyChanged = HasNonToggleRtssPolicyChange(*frameSyncProfile, isMonitorCaptureSession);
		sessionOptions.parameterSession->DesiredPerformance(
			desiredPerf, std::nullopt, policyChanged, true);
	}
	for (uint32_t i = 0; i < mode.effects.size(); ++i) {
		ScalingModesService::Get().EffectParametersChanged.Invoke(static_cast<uint32_t>(resolvedModeIdx), i);
	}
	if (!restart) {
		_ScheduleEffectParametersSave(request);
		return;
	}

	// Keep the edited settings on failure so the next edit can retry. Never
	// announce success through a throwing ResourceLoader/Toast callback.
	_FlushEffectParametersSaves(true);
	if (!AppSettings::Get().Save()) {
		fail(EffectParametersSaveError::WriteFailed);
		return;
	}
	request.saveState->Complete(request.revision, EffectParametersSaveError::None);
	EffectParameterSessionState::Snapshot refreshSnapshot;
	if (sessionOptions.parameterSession) sessionOptions.parameterSession->ReadIfChanged(refreshSnapshot);
	if (refreshSnapshot.refreshPolicyChanged) {
		// Rebuild all session options when an immutable refresh policy changed.
		Profile effectiveProfile = *frameSyncProfile;
		effectiveProfile.scalingMode = resolvedModeIdx;
		if (sessionOptions.monitorCapture.has_value()) {
			_StartScale(nullptr, effectiveProfile, sessionOptions.IsWindowedMode(), true,
				sessionOptions.monitorCapture, request.overlayState, StartupReason::ParameterRestart);
		} else {
			_StartScale(request.hwndSource, effectiveProfile, sessionOptions.IsWindowedMode(), true,
				{}, request.overlayState, StartupReason::ParameterRestart, {}, _activeRegionCropOverride);
		}
		return;
	}
	std::vector<EffectOption> effects;
	for (const EffectItem& item : mode.effects) effects.push_back(static_cast<EffectOption>(item));
	if (!_scalingRuntime->RestartWithEffectParameters(request.hwndSource,
		request.hwndScaling, request.scalingRunId, std::move(effects), desiredPerf)) {
		fail(EffectParametersSaveError::SessionExpired);
	}
}

void ScalingService::_HandleSwitchScalingModeRequest(
	ScalingOptions&& sessionOptions,
	SwitchScalingModeRequest&& request
) {
	if (!_scalingRuntime || _scalingRuntime->State() != ScalingState::Scaling ||
		request.scalingRunId != _scalingRuntime->RunId() || _pendingLiveModeSwitch.active) {
		return;
	}
	const bool isMonitorCapture = sessionOptions.monitorCapture.has_value();
	if (!IsWindow(request.hwndScaling) ||
		(!isMonitorCapture && (!IsWindow(request.hwndSource) || request.hwndSource != _hwndCurSrc))) {
		return;
	}

	_FlushEffectParametersSaves(true);

	auto& settings = AppSettings::Get();
	Profile* targetProfile = FindProfileByIdentity(
		settings.DefaultProfile(), settings.Profiles(), sessionOptions.frameSyncProfileIdentity);
	if (!targetProfile) return;

	const auto& modes = settings.ScalingModes();
	const int resolvedTargetIdx = ResolveScalingModeIndex(modes, static_cast<int>(request.targetScalingModeIdx), request.targetScalingModeName);
	if (resolvedTargetIdx < 0) {
		return;
	}
	const int resolvedPrevIdx = ResolveScalingModeIndex(modes, static_cast<int>(sessionOptions.scalingModeIdx), sessionOptions.scalingModeName);

	Profile effectiveProfile = *targetProfile;
	effectiveProfile.scalingMode = resolvedTargetIdx;

	_pendingLiveModeSwitch = PendingLiveModeSwitch{
		.active = true,
		.isRollback = false,
		.isMonitorCapture = isMonitorCapture,
		.preserveOriginalProfile = isMonitorCapture || _isManualCaptureScalingModeOverridden,
		.windowedMode = sessionOptions.IsWindowedMode(),
		.hwndSource = isMonitorCapture ? nullptr : request.hwndSource,
		.monitorCapture = sessionOptions.monitorCapture,
		.profileIdentity = sessionOptions.frameSyncProfileIdentity,
		.previousScalingModeIdx = resolvedPrevIdx >= 0 ? resolvedPrevIdx : static_cast<int>(sessionOptions.scalingModeIdx),
		.previousScalingModeName = sessionOptions.scalingModeName,
		.targetScalingModeIdx = resolvedTargetIdx,
		.targetScalingModeName = request.targetScalingModeName,
		.overlayState = request.overlayState,
		.manualCaptureBackup = _activeManualCapture,
		.regionOverride = _activeRegionCropOverride
	};

	if (!_StartScale(
		isMonitorCapture ? nullptr : request.hwndSource,
		effectiveProfile,
		sessionOptions.IsWindowedMode(),
		true,
		sessionOptions.monitorCapture,
		request.overlayState,
		StartupReason::SwitchEffectGroup,
		request.targetScalingModeName,
		_activeRegionCropOverride)) {
		_pendingLiveModeSwitch = {};
	}
}

}
