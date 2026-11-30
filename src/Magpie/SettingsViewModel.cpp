#include "pch.h"
#include "SettingsViewModel.h"
#if __has_include("SettingsViewModel.g.cpp")
#include "SettingsViewModel.g.cpp"
#endif
#include "App.h"
#include "AppSettings.h"
#include "AutoStartHelper.h"
#include "CommonSharedConstants.h"
#include "FileDialogHelper.h"
#include "LocalizationService.h"
#include "Logger.h"
#include "RtssService.h"
#include "ScalingService.h"
#include "StrHelper.h"
#include "TouchHelper.h"
#include "Win32Helper.h"

using namespace Magpie;

namespace winrt::Magpie::implementation {

SettingsViewModel::SettingsViewModel() {
	_rtssStatusRevoker = RtssService::Get().StatusChanged(auto_revoke, [this] {
		_NotifyRtssChanged();
	});
}

IVector<IInspectable> SettingsViewModel::Languages() const {
	std::span<const wchar_t*> tags = LocalizationService::Get().SupportedLanguages();

	std::vector<IInspectable> languages;
	languages.reserve(tags.size() + 1);

	ResourceLoader resourceLoader =
		ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	languages.push_back(box_value(resourceLoader.GetString(L"Settings_General_Language_System")));
	for (const wchar_t* tag : tags) {
		Windows::Globalization::Language language(tag);
		languages.push_back(box_value(language.NativeName()));
	}
	return single_threaded_vector(std::move(languages));
}

int SettingsViewModel::Language() const noexcept {
	return AppSettings::Get().Language() + 1;
}

void SettingsViewModel::Language(int value) {
	if (value < 0) {
		return;
	}

	AppSettings::Get().Language(value - 1);
	RaisePropertyChanged(L"Language");
	RaisePropertyChanged(L"RequireRestart");
}

bool SettingsViewModel::RequireRestart() const noexcept {
	static int initLanguage = AppSettings::Get().Language();
	return AppSettings::Get().Language() != initLanguage;
}

void SettingsViewModel::Restart() const {
	App::Get().Restart();
}

int SettingsViewModel::Theme() const noexcept {
	switch (AppSettings::Get().Theme()) {
	case AppTheme::System:
		return 0;
	case AppTheme::Light:
		return 1;
	case AppTheme::Dark:
		return 2;
	default:
		return 0;
	}
}

void SettingsViewModel::Theme(int value) {
	if (value < 0) {
		return;
	}

	AppTheme theme;
	switch (value) {
	case 1:
		theme = AppTheme::Light;
		break;
	case 2:
		theme = AppTheme::Dark;
		break;
	default:
		theme = AppTheme::System;
		break;
	}

	AppSettings::Get().Theme(theme);
	RaisePropertyChanged(L"Theme");
}

bool SettingsViewModel::IsRunAtStartup() const noexcept {
	return AutoStartHelper::IsAutoStartEnabled(AutoStartHelper::Scope::CurrentUser);
}

void SettingsViewModel::IsRunAtStartup(bool value) {
	if (value) {
		AutoStartHelper::EnableAutoStart(
			AppSettings::Get().IsAlwaysRunAsAdmin() && Win32Helper::CanElevateAsCurrentUser(),
			AutoStartHelper::Scope::CurrentUser
		);
	} else {
		AutoStartHelper::DisableAutoStart();
	}

	RaisePropertyChanged(L"IsRunAtStartup");
}

bool SettingsViewModel::IsPortableMode() const noexcept {
	return AppSettings::Get().IsPortableMode();
}

void SettingsViewModel::IsPortableMode(bool value) {
	AppSettings& settings = AppSettings::Get();

	if (settings.IsPortableMode() == value) {
		return;
	}

	settings.IsPortableMode(value);
	RaisePropertyChanged(L"IsPortableMode");
}

fire_and_forget SettingsViewModel::OpenConfigLocation() const noexcept {
	std::filesystem::path configPath =
		AppSettings::Get().ConfigDir() / CommonSharedConstants::CONFIG_FILENAME;
	co_await resume_background();
	Win32Helper::OpenFolderAndSelectFile(configPath.c_str());
}

bool SettingsViewModel::IsShowNotifyIcon() const noexcept {
	return AppSettings::Get().IsShowNotifyIcon();
}

void SettingsViewModel::IsShowNotifyIcon(bool value) {
	AppSettings::Get().IsShowNotifyIcon(value);
	RaisePropertyChanged(L"IsShowNotifyIcon");
}

bool SettingsViewModel::IsSmoothMotionCompatibilityMode() const noexcept {
	return AppSettings::Get().IsSmoothMotionCompatibilityMode();
}

void SettingsViewModel::IsSmoothMotionCompatibilityMode(bool value) {
	AppSettings& settings = AppSettings::Get();
	if (settings.IsSmoothMotionCompatibilityMode() == value) {
		return;
	}

	settings.IsSmoothMotionCompatibilityMode(value);
	RaisePropertyChanged(L"IsSmoothMotionCompatibilityMode");
}

bool SettingsViewModel::IsProcessElevated() const noexcept {
	return Win32Helper::IsProcessElevated();
}

bool SettingsViewModel::IsAlwaysRunAsAdmin() const noexcept {
	return AppSettings::Get().IsAlwaysRunAsAdmin();
}

void SettingsViewModel::IsAlwaysRunAsAdmin(bool value) {
	AppSettings& settings = AppSettings::Get();
	if (settings.IsAlwaysRunAsAdmin() == value) {
		return;
	}
	settings.IsAlwaysRunAsAdmin(value);
	RaisePropertyChanged(L"IsAlwaysRunAsAdmin");
}

hstring SettingsViewModel::InitialToolbarStateDescription() const noexcept {
	static constexpr std::array STATE_STRING_IDS = {
		L"Home_Toolbar_InitialState_Off/Content",
		L"Home_Toolbar_InitialState_AlwaysShow/Content",
		L"Home_Toolbar_InitialState_AutoHide/Content"
	};

	const ToolbarState fullscreenInitialState =
		AppSettings::Get().FullscreenInitialToolbarState();
	const ToolbarState windowedInitialState =
		AppSettings::Get().WindowedInitialToolbarState();

	const ResourceLoader resourceLoader =
		ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	if (fullscreenInitialState == windowedInitialState) {
		return resourceLoader.GetString(STATE_STRING_IDS[(uint32_t)fullscreenInitialState]);
	} else {
		return hstring(StrHelper::Concat(
			resourceLoader.GetString(STATE_STRING_IDS[(uint32_t)fullscreenInitialState]),
			L" | ",
			resourceLoader.GetString(STATE_STRING_IDS[(uint32_t)windowedInitialState]))
		);
	}
}

int SettingsViewModel::FullscreenInitialToolbarState() const noexcept {
	return (int)AppSettings::Get().FullscreenInitialToolbarState();
}

void SettingsViewModel::FullscreenInitialToolbarState(int value) {
	if (value < 0) {
		return;
	}

	const ToolbarState state = (ToolbarState)value;
	AppSettings& settings = AppSettings::Get();
	if (settings.FullscreenInitialToolbarState() == state) {
		return;
	}

	settings.FullscreenInitialToolbarState(state);
	RaisePropertyChanged(L"FullscreenInitialToolbarState");
	RaisePropertyChanged(L"InitialToolbarStateDescription");
}

int SettingsViewModel::WindowedInitialToolbarState() const noexcept {
	return (int)AppSettings::Get().WindowedInitialToolbarState();
}

void SettingsViewModel::WindowedInitialToolbarState(int value) {
	if (value < 0) {
		return;
	}

	const ToolbarState state = (ToolbarState)value;
	AppSettings& settings = AppSettings::Get();
	if (settings.WindowedInitialToolbarState() == state) {
		return;
	}

	settings.WindowedInitialToolbarState(state);
	RaisePropertyChanged(L"WindowedInitialToolbarState");
	RaisePropertyChanged(L"InitialToolbarStateDescription");
}

int SettingsViewModel::ScreenshotContent() const noexcept {
	return static_cast<int>(AppSettings::Get().ScreenshotContent());
}

void SettingsViewModel::ScreenshotContent(int value) {
	if (value < 0 || value > 2) return;
	auto& settings = AppSettings::Get();
	const auto content = NormalizeScreenshotContent(static_cast<uint32_t>(value));
	if (content == settings.ScreenshotContent()) return;
	settings.ScreenshotContent(content);
	ScalingService::Get().UpdateScreenshotContent(content);
	RaisePropertyChanged(L"ScreenshotContent");
}

hstring SettingsViewModel::ScreenshotSaveDirectory() const noexcept {
	return hstring(AppSettings::Get().ScreenshotsDir().native());
}

void SettingsViewModel::OpenScreenshotSaveDirectory() const noexcept {
	const std::filesystem::path saveDir = AppSettings::Get().ScreenshotsDir();
	if (Win32Helper::CreateDir(saveDir.native(), true)) {
		Win32Helper::ShellOpen(saveDir.c_str());
	}
}

fire_and_forget SettingsViewModel::ChangeScreenshotSaveDirectory() noexcept {
	const ResourceLoader resourceLoader =
		ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const hstring titleStr = resourceLoader.GetString(L"Dialog_SetlectScreenshotSaveDirectory_Title");
	const std::filesystem::path oldValue = AppSettings::Get().ScreenshotsDir();
	auto weakThis = get_weak();

	co_await resume_background();

	com_ptr<IFileOpenDialog> pickFolderDialog =
		try_create_instance<IFileOpenDialog>(CLSID_FileOpenDialog);
	if (!pickFolderDialog) {
		Logger::Get().Error("创建 FileSaveDialog 失败");
		co_return;
	}

	pickFolderDialog->SetTitle(titleStr.c_str());

	if (!oldValue.empty()) {
		const std::filesystem::path parentDir = oldValue.parent_path();
		com_ptr<IShellItem> shellItem;
		HRESULT hr = SHCreateItemFromParsingName(
			parentDir.empty() ? oldValue.c_str() : parentDir.c_str(),
			nullptr,
			IID_PPV_ARGS(&shellItem)
		);
		if (SUCCEEDED(hr)) {
			pickFolderDialog->SetFolder(shellItem.get());
		} else {
			Logger::Get().ComError("SHCreateItemFromParsingName 失败", hr);
		}
	}

	std::optional<std::filesystem::path> screenshotDir =
		FileDialogHelper::OpenFileDialog(pickFolderDialog.get(), FOS_PICKFOLDERS);
	if (!screenshotDir || screenshotDir->empty() || *screenshotDir == oldValue) {
		co_return;
	}

	co_await App::Get().Dispatcher();

	if (weakThis.get()) {
		AppSettings::Get().ScreenshotsDir(*screenshotDir);
		RaisePropertyChanged(L"ScreenshotSaveDirectory");
	}
}

void SettingsViewModel::_NotifyRtssChanged() {
	for (const auto* prop : {
		L"RtssProgramStatus", L"RtssSelfStatus", L"RtssManagementResult",
		L"ShowRtssManagementResult", L"ShowRtssDownload", L"CanRecheckRtss",
		L"CanLaunchRtss", L"CanInitializeMagpie", L"CanLaunchAfterburner",
		L"RtssLaunchText", L"RtssInitializeText", L"AfterburnerLaunchText"
	}) {
		RaisePropertyChanged(prop);
	}
}

hstring SettingsViewModel::RtssProgramStatus() const {
	const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const auto& service = RtssService::Get();
	const auto s = service.InventoryStatus();
	const bool checking = service.IsRechecking() || s.state == RtssState::Checking;
	std::wstring text;
	text += loader.GetString(checking ? L"Rtss_Inventory_Checking" :
		s.rtss.executable.empty() ? L"Rtss_Inventory_Missing" : s.rtss.running ? L"Rtss_Inventory_Running" : L"Rtss_Inventory_Stopped");
	if (!checking && !s.rtss.executable.empty() && !s.failureStage.empty()) {
		text += L" · ";
		text += loader.GetString(s.failureStage);
	}
	return hstring(text);
}

hstring SettingsViewModel::RtssSelfStatus() const {
	const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const auto& service = RtssService::Get();
	return loader.GetString(service.IsInitializingMagpie() ? L"Rtss_Inventory_Initializing" :
		service.MagpieInitialization() == RtssInitializationState::Initialized ? L"Rtss_Inventory_Unlimited" :
		service.MagpieInitialization() == RtssInitializationState::Uninitialized ? L"Rtss_Inventory_Uninitialized" : L"Rtss_Inventory_Unknown");
}

hstring SettingsViewModel::RtssManagementResult() const {
	const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const auto& service = RtssService::Get();
	const auto s = service.ManagementStatus();
	if (!s.selfInitialization && !s.manualOperation) return {};
	const wchar_t* key = L"Rtss_Management_Failed";
	if (s.selfInitialization) {
		if (s.state == RtssState::MagpieInitialized || s.state == RtssState::MagpieAlreadyUnlimited) key = L"Rtss_Status_MagpieInitialized";
		else if (service.IsInitializingMagpie()) key = L"Rtss_Status_InitializingMagpie";
	} else {
		const bool afterburner = s.profile == L"MSI Afterburner";
		key = s.state == RtssState::ToolStarted ? L"Rtss_Management_Started" :
			s.state == RtssState::StartingTool ? (afterburner ? L"Rtss_Status_StartingAfterburner" : L"Rtss_Status_StartingTool") :
			afterburner ? L"Rtss_Status_AfterburnerStartFailed" : L"Rtss_Management_LaunchFailed";
	}
	std::wstring text = s.profile;
	if (!text.empty()) text += L" · ";
	text += loader.GetString(key);
	if (s.profileSaved) { text += L" · "; text += loader.GetString(L"Rtss_ProfileSaved"); }
	if (!s.failureStage.empty()) { text += L" · "; text += loader.GetString(s.failureStage); }
	return hstring(text);
}

bool SettingsViewModel::ShowRtssManagementResult() const { return !RtssManagementResult().empty(); }
bool SettingsViewModel::ShowRtssDownload() const {
	const auto s = RtssService::Get().InventoryStatus();
	return !RtssService::Get().IsRechecking() && s.state != RtssState::Checking && s.rtss.executable.empty();
}
bool SettingsViewModel::CanRecheckRtss() const {
	const auto& service = RtssService::Get();
	return !service.IsRechecking() && !service.IsLaunching() && !service.IsInitializingMagpie() && !service.IsPreparing();
}
bool SettingsViewModel::CanLaunchRtss() const {
	const auto s = RtssService::Get().InventoryStatus();
	return !s.rtss.executable.empty() && !s.rtss.running && CanRecheckRtss();
}
bool SettingsViewModel::CanInitializeMagpie() const {
	const auto s = RtssService::Get().InventoryStatus();
	return s.initializeReady && CanRecheckRtss();
}
bool SettingsViewModel::CanLaunchAfterburner() const {
	const auto s = RtssService::Get().InventoryStatus();
	return !s.afterburner.executable.empty() && !s.afterburner.running && CanRecheckRtss();
}
hstring SettingsViewModel::RtssLaunchText() const {
	const auto s = RtssService::Get().InventoryStatus();
	return ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID).GetString(
		s.rtss.executable.empty() ? L"Rtss_LaunchRtssMissing" :
		s.rtss.running ? L"Rtss_LaunchRtssRunning" : L"Rtss_LaunchRtss");
}
hstring SettingsViewModel::RtssInitializeText() const {
	return ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID).GetString(
		RtssService::Get().IsInitializingMagpie() ? L"Rtss_InitializingMagpie" : L"Rtss_InitializeMagpie");
}
hstring SettingsViewModel::AfterburnerLaunchText() const {
	const auto s = RtssService::Get().InventoryStatus();
	return ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID).GetString(
		s.afterburner.executable.empty() ? L"Rtss_LaunchAfterburnerMissing" :
		s.afterburner.running ? L"Rtss_LaunchAfterburnerRunning" : L"Rtss_LaunchAfterburner");
}
void SettingsViewModel::RefreshRtss() { if (CanRecheckRtss()) RtssService::Get().Recheck(false); }
void SettingsViewModel::LaunchRtss() { RtssService::Get().Launch(false); }
void SettingsViewModel::InitializeMagpieRtss() { if (CanInitializeMagpie()) RtssService::Get().InitializeMagpie(); }
void SettingsViewModel::LaunchAfterburner() { RtssService::Get().Launch(true); }

bool SettingsViewModel::IsTouchSupportEnabled() const noexcept {
	return TouchHelper::IsTouchSupportEnabled();
}

fire_and_forget SettingsViewModel::IsTouchSupportEnabled(bool value) {
	if (IsTouchSupportEnabled() == value) {
		co_return;
	}

	auto weakThis = get_weak();
	co_await resume_background();
	TouchHelper::IsTouchSupportEnabled(value);
	co_await App::Get().Dispatcher();

	if (weakThis.get()) {
		RaisePropertyChanged(L"IsTouchSupportEnabled");
		RaisePropertyChanged(L"IsShowTouchSupportInfoBar");
	}
}

Uri SettingsViewModel::TouchSupportLearnMoreUrl() const noexcept {
	if (LocalizationService::Get().Language() == L"zh-hans"sv) {
		return Uri(L"https://github.com/SAOG0721/Magpie/blob/experimental/docs/%E5%85%B3%E4%BA%8E%E8%A7%A6%E6%8E%A7%E6%94%AF%E6%8C%81.md");
	} else {
		return Uri(L"https://github.com/SAOG0721/Magpie/blob/experimental/docs/About%20touch%20support.md");
	}
}

bool SettingsViewModel::IsShowTouchSupportInfoBar() const noexcept {
	return !Win32Helper::IsProcessElevated() && IsTouchSupportEnabled();
}

bool SettingsViewModel::IsInlineParams() const noexcept {
	return AppSettings::Get().IsInlineParams();
}

void SettingsViewModel::IsInlineParams(bool value) {
	AppSettings& settings = AppSettings::Get();
	if (settings.IsInlineParams() == value) return;
	settings.IsInlineParams(value);
	RaisePropertyChanged(L"IsInlineParams");
}

bool SettingsViewModel::IsDeveloperMode() const noexcept {
	return AppSettings::Get().IsDeveloperMode();
}

void SettingsViewModel::IsDeveloperMode(bool value) {
	AppSettings& settings = AppSettings::Get();
	if (settings.IsDeveloperMode() == value) return;

	settings.IsDeveloperMode(value);
	RaisePropertyChanged(L"IsDeveloperMode");
	if (!value) {
		for (const auto* property : {
			L"IsDebugMode", L"IsBenchmarkMode", L"IsTopmostDisabled",
			L"IsEffectCacheDisabled", L"IsFontCacheDisabled", L"IsSaveEffectSources",
			L"IsWarningsAreErrors", L"IsStatisticsForDynamicDetectionEnabled", L"IsFP16Disabled"
		}) {
			RaisePropertyChanged(property);
		}
	}
}

void SettingsViewModel::LocateMagpieLogs() noexcept {
	const auto path = Win32Helper::GetExePath().parent_path() / CommonSharedConstants::LOGS_DIR;
	Win32Helper::ShellOpen(path.c_str());
}

static fire_and_forget LocateTempLogs(const wchar_t* logName) noexcept {
	std::wstring path(MAX_PATH + 1, L'\0');
	const DWORD len = GetTempPath(MAX_PATH + 2, path.data());
	if (len <= 0) co_return;
	path.resize(len);
	if (!path.ends_with(L'\\')) path.push_back(L'\\');
	path.append(logName);
	if (!Win32Helper::FileExists(path.c_str())) co_return;
	co_await resume_background();
	Win32Helper::OpenFolderAndSelectFile(path.c_str());
}

void SettingsViewModel::LocateTouchHelperLogs() noexcept {
	LocateTempLogs(CommonSharedConstants::TOUCH_HELPER_LOG_NAME);
}

void SettingsViewModel::LocateUpdaterLogs() noexcept {
	LocateTempLogs(CommonSharedConstants::UPDATER_LOG_NAME);
}

bool SettingsViewModel::IsDebugMode() const noexcept { return AppSettings::Get().IsDebugMode(); }
void SettingsViewModel::IsDebugMode(bool value) {
	if (AppSettings::Get().IsDebugMode() == value) return;
	AppSettings::Get().IsDebugMode(value);
	RaisePropertyChanged(L"IsDebugMode");
}

bool SettingsViewModel::IsBenchmarkMode() const noexcept { return AppSettings::Get().IsBenchmarkMode(); }
void SettingsViewModel::IsBenchmarkMode(bool value) {
	if (AppSettings::Get().IsBenchmarkMode() == value) return;
	AppSettings::Get().IsBenchmarkMode(value);
	RaisePropertyChanged(L"IsBenchmarkMode");
}

bool SettingsViewModel::IsTopmostDisabled() const noexcept { return AppSettings::Get().IsTopmostDisabled(); }
void SettingsViewModel::IsTopmostDisabled(bool value) {
	if (AppSettings::Get().IsTopmostDisabled() == value) return;
	AppSettings::Get().IsTopmostDisabled(value);
	RaisePropertyChanged(L"IsTopmostDisabled");
}

bool SettingsViewModel::IsEffectCacheDisabled() const noexcept { return AppSettings::Get().IsEffectCacheDisabled(); }
void SettingsViewModel::IsEffectCacheDisabled(bool value) {
	if (AppSettings::Get().IsEffectCacheDisabled() == value) return;
	AppSettings::Get().IsEffectCacheDisabled(value);
	RaisePropertyChanged(L"IsEffectCacheDisabled");
}

bool SettingsViewModel::IsFontCacheDisabled() const noexcept { return AppSettings::Get().IsFontCacheDisabled(); }
void SettingsViewModel::IsFontCacheDisabled(bool value) {
	if (AppSettings::Get().IsFontCacheDisabled() == value) return;
	AppSettings::Get().IsFontCacheDisabled(value);
	RaisePropertyChanged(L"IsFontCacheDisabled");
}

bool SettingsViewModel::IsSaveEffectSources() const noexcept { return AppSettings::Get().IsSaveEffectSources(); }
void SettingsViewModel::IsSaveEffectSources(bool value) {
	if (AppSettings::Get().IsSaveEffectSources() == value) return;
	AppSettings::Get().IsSaveEffectSources(value);
	RaisePropertyChanged(L"IsSaveEffectSources");
}

bool SettingsViewModel::IsWarningsAreErrors() const noexcept { return AppSettings::Get().IsWarningsAreErrors(); }
void SettingsViewModel::IsWarningsAreErrors(bool value) {
	if (AppSettings::Get().IsWarningsAreErrors() == value) return;
	AppSettings::Get().IsWarningsAreErrors(value);
	RaisePropertyChanged(L"IsWarningsAreErrors");
}

bool SettingsViewModel::IsFP16Disabled() const noexcept { return AppSettings::Get().IsFP16Disabled(); }
void SettingsViewModel::IsFP16Disabled(bool value) {
	if (AppSettings::Get().IsFP16Disabled() == value) return;
	AppSettings::Get().IsFP16Disabled(value);
	RaisePropertyChanged(L"IsFP16Disabled");
}

bool SettingsViewModel::IsStatisticsForDynamicDetectionEnabled() const noexcept {
	return AppSettings::Get().IsStatisticsForDynamicDetectionEnabled();
}
void SettingsViewModel::IsStatisticsForDynamicDetectionEnabled(bool value) {
	if (AppSettings::Get().IsStatisticsForDynamicDetectionEnabled() == value) return;
	AppSettings::Get().IsStatisticsForDynamicDetectionEnabled(value);
	RaisePropertyChanged(L"IsStatisticsForDynamicDetectionEnabled");
}

}
