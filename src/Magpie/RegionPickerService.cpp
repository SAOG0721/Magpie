#include "pch.h"
#include "RegionPickerService.h"
#include "App.h"
#include "AppSettings.h"
#include "Logger.h"
#include "MainWindow.h"
#include "Profile.h"
#include "ProfileService.h"
#include "ScalingService.h"
#include "SourceWindowRelations.h"

using namespace winrt::Magpie::implementation;

namespace Magpie {

void RegionPickerService::Initialize() noexcept {
	_initialized = true;
}

void RegionPickerService::Uninitialize() noexcept {
	Cancel();
	_initialized = false;
}

void RegionPickerService::Cancel() noexcept {
	const bool wasActive = IsActive();
	_pendingProfileLaunch = false;
	_overlay.Cancel();
	_RestoreHiddenMainWindow();
	if (wasActive && !IsActive()) {
		IsActiveChanged.Invoke(false);
	}
}

void RegionPickerService::_RestoreHiddenMainWindow() noexcept {
	HWND hwnd = _hiddenMainWindow;
	const bool wasMaximized = _hiddenMainWindowWasMaximized;
	_hiddenMainWindow = nullptr;
	_hiddenMainWindowWasMaximized = false;

	if (!hwnd || !IsWindow(hwnd)) {
		return;
	}
	if (hwnd != App::Get().MainWindow().Handle()) {
		return;
	}
	ShowWindow(hwnd, wasMaximized ? SW_SHOWMAXIMIZED : SW_SHOW);
	SetForegroundWindow(hwnd);
}

bool RegionPickerService::StartPickForScaling() noexcept {
	if (!_initialized || IsActive()) {
		return false;
	}
	auto& scaling = ScalingService::Get();
	if (scaling.IsScaling() || scaling.IsManualCaptureActive()) {
		return false;
	}
	scaling.StopTimer();

	RegionPickRequest req;
	req.mode = RegionPickMode::Scaling;

	const bool started = _overlay.Start(std::move(req), [this](RegionPickResult result) {
		IsActiveChanged.Invoke(false);
		if (!result.confirmed || !result.rootHwnd || !IsWindow(result.rootHwnd)) {
			return;
		}

		ManualCaptureOptions opts;
		opts.windowedOverride = result.windowed;
		if (result.scalingModeIdx >= 0) {
			opts.scalingModeOverride = result.scalingModeIdx;
		}
		opts.regionOverride = RegionCropOverride{
			.cropping = result.cropping,
			.trackedChildHwnd = result.trackedChildHwnd
		};

		if (!ScalingService::Get().StartManualCapture(RegisterSessionWindow(result.rootHwnd), opts)) {
			Logger::Get().Warn("RegionPickerService StartManualCapture failed");
		}
	});

	if (started) {
		IsActiveChanged.Invoke(true);
	}
	return started;
}

bool RegionPickerService::StartPickForProfileCropping(std::weak_ptr<const uint8_t> profileIdentity) noexcept {
	if (!_initialized || IsActive()) {
		return false;
	}

	auto& scaling = ScalingService::Get();
	if (scaling.IsScaling() || scaling.IsManualCaptureActive()) {
		return false;
	}
	scaling.StopTimer();

	Profile* targetProfile = ProfileService::Get().FindProfileByIdentity(profileIdentity);
	if (!targetProfile) {
		return false;
	}

	RegionPickRequest req;
	req.mode = RegionPickMode::ProfileCropping;
	req.targetProfileIdentity = profileIdentity;
	req.targetProfileName = targetProfile->name;
	req.targetProfileIsDefault = (targetProfile == &ProfileService::Get().DefaultProfile());
	req.targetProfileCaptureTitleBar = targetProfile->IsCaptureTitleBar() &&
		targetProfile->captureMethod != CaptureMethod::GDI &&
		targetProfile->captureMethod != CaptureMethod::DwmSharedSurface;

	HWND hwndMain = App::Get().MainWindow().Handle();
	if (hwndMain && IsWindow(hwndMain) && IsWindowVisible(hwndMain) && !IsIconic(hwndMain)) {
		_hiddenMainWindow = hwndMain;
		_hiddenMainWindowWasMaximized = IsZoomed(hwndMain) != FALSE;
		ShowWindow(hwndMain, SW_HIDE);
	}

	_pendingProfileLaunch = true;
	IsActiveChanged.Invoke(true);

	// Defer 1 dispatcher tick after hiding MainWindow so DWM removes it before L1 snapshot.
	App::Get().Dispatcher().TryEnqueue([this, req = std::move(req), profileIdentity]() mutable {
		if (!_pendingProfileLaunch) {
			return;
		}
		_pendingProfileLaunch = false;

		if (ScalingService::Get().IsScaling() || ScalingService::Get().IsManualCaptureActive()) {
			_RestoreHiddenMainWindow();
			IsActiveChanged.Invoke(false);
			return;
		}

		const bool started = _overlay.Start(std::move(req), [this, profileIdentity](RegionPickResult result) {
			// Restore MainWindow BEFORE calling SaveAsync() so AppSettings::_UpdateWindowPlacement
			// never records a hidden placement over _isMainWindowMaximized.
			_RestoreHiddenMainWindow();
			if (result.confirmed) {
				ProfileService::Get().ApplyProfileCropping(profileIdentity, result.cropping, true);
			}
			IsActiveChanged.Invoke(false);
		});

		if (!started) {
			_RestoreHiddenMainWindow();
			IsActiveChanged.Invoke(false);
		}
	});

	return true;
}

} // namespace Magpie
