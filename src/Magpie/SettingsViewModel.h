#pragma once
#include "SettingsViewModel.g.h"
#include "Event.h"

namespace winrt::Magpie::implementation {

struct SettingsViewModel : SettingsViewModelT<SettingsViewModel>,
                           wil::notify_property_changed_base<SettingsViewModel> {
	SettingsViewModel();

	IVector<IInspectable> Languages() const;

	int Language() const noexcept;
	void Language(int value);

	bool RequireRestart() const noexcept;
	void Restart() const;

	int Theme() const noexcept;
	void Theme(int value);

	bool IsRunAtStartup() const noexcept;
	void IsRunAtStartup(bool value);

	bool IsPortableMode() const noexcept;
	void IsPortableMode(bool value);

	fire_and_forget OpenConfigLocation() const noexcept;

	bool IsShowNotifyIcon() const noexcept;
	void IsShowNotifyIcon(bool value);

	bool IsSmoothMotionCompatibilityMode() const noexcept;
	void IsSmoothMotionCompatibilityMode(bool value);

	bool IsProcessElevated() const noexcept;

	bool IsAlwaysRunAsAdmin() const noexcept;
	void IsAlwaysRunAsAdmin(bool value);

	hstring InitialToolbarStateDescription() const noexcept;
	int FullscreenInitialToolbarState() const noexcept;
	void FullscreenInitialToolbarState(int value);
	int WindowedInitialToolbarState() const noexcept;
	void WindowedInitialToolbarState(int value);

	hstring ScreenshotSaveDirectory() const noexcept;
	int ScreenshotContent() const noexcept;
	void ScreenshotContent(int value);
	void OpenScreenshotSaveDirectory() const noexcept;
	fire_and_forget ChangeScreenshotSaveDirectory() noexcept;

	hstring RtssProgramStatus() const;
	hstring RtssSelfStatus() const;
	hstring RtssManagementResult() const;
	bool ShowRtssManagementResult() const;
	bool ShowRtssDownload() const;
	bool CanRecheckRtss() const;
	bool CanLaunchRtss() const;
	bool CanInitializeMagpie() const;
	bool CanLaunchAfterburner() const;
	hstring RtssLaunchText() const;
	hstring RtssInitializeText() const;
	hstring AfterburnerLaunchText() const;
	void RefreshRtss();
	void LaunchRtss();
	void InitializeMagpieRtss();
	void LaunchAfterburner();

	bool IsTouchSupportEnabled() const noexcept;
	fire_and_forget IsTouchSupportEnabled(bool value);
	Uri TouchSupportLearnMoreUrl() const noexcept;
	bool IsShowTouchSupportInfoBar() const noexcept;

	bool IsInlineParams() const noexcept;
	void IsInlineParams(bool value);

	bool IsDeveloperMode() const noexcept;
	void IsDeveloperMode(bool value);

	void LocateMagpieLogs() noexcept;
	void LocateTouchHelperLogs() noexcept;
	void LocateUpdaterLogs() noexcept;

	bool IsDebugMode() const noexcept;
	void IsDebugMode(bool value);

	bool IsBenchmarkMode() const noexcept;
	void IsBenchmarkMode(bool value);

	bool IsTopmostDisabled() const noexcept;
	void IsTopmostDisabled(bool value);

	bool IsEffectCacheDisabled() const noexcept;
	void IsEffectCacheDisabled(bool value);

	bool IsFontCacheDisabled() const noexcept;
	void IsFontCacheDisabled(bool value);

	bool IsSaveEffectSources() const noexcept;
	void IsSaveEffectSources(bool value);

	bool IsWarningsAreErrors() const noexcept;
	void IsWarningsAreErrors(bool value);

	bool IsFP16Disabled() const noexcept;
	void IsFP16Disabled(bool value);

	bool IsStatisticsForDynamicDetectionEnabled() const noexcept;
	void IsStatisticsForDynamicDetectionEnabled(bool value);

private:
	void _NotifyRtssChanged();

	::Magpie::Event<>::EventRevoker _rtssStatusRevoker;
};

}
