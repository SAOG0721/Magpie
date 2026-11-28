#include "pch.h"
#include "HomeViewModel.h"
#if __has_include("HomeViewModel.g.cpp")
#include "HomeViewModel.g.cpp"
#endif
#include "AppSettings.h"
#include "ScalingService.h"
#include "Win32Helper.h"
#include "StrHelper.h"
#include "UpdateService.h"
#include "CommonSharedConstants.h"
#include "App.h"
#include "RootPage.h"
#include "Logger.h"
#include "ErrorService.h"
#include "ContentDialogHelper.h"
#include <winrt/Windows.ApplicationModel.DataTransfer.h>

using namespace Magpie;

namespace winrt::Magpie::implementation {

HomeViewModel::HomeViewModel() {
	_issueChangedRevoker = ErrorService::Get().Changed(auto_revoke, [this] {
		RaisePropertyChanged(L"ShowDlssNrStatus");
		RaisePropertyChanged(L"DlssNrStatusSummary");
		RaisePropertyChanged(L"ShowRecentIssue");
		RaisePropertyChanged(L"RecentIssueSummary");
		RaisePropertyChanged(L"RecentIssueSeverity");
		RaisePropertyChanged(L"ShowIssueHistory");
	});
	ScalingService& ScalingService = ScalingService::Get();

	_isScalingChangedRevoker = ScalingService.IsScalingChanged(
		auto_revoke, std::bind_front(&HomeViewModel::_ScalingService_IsScalingChanged, this));
	_isTimerOnRevoker = ScalingService.IsTimerOnChanged(
		auto_revoke, std::bind_front(&HomeViewModel::_ScalingService_IsTimerOnChanged, this));
	_timerTickRevoker = ScalingService.TimerTick(
		auto_revoke, std::bind_front(&HomeViewModel::_ScalingService_TimerTick, this));

	UpdateService& updateService = UpdateService::Get();
	_showUpdateCard = updateService.IsShowOnHomePage();
	_isShowOnHomePageChangedRevoker = updateService.IsShowOnHomePageChanged(
		auto_revoke,
		[this](bool value) {
			if (value) {
				ShowUpdateCard(true);
			}
		}
	);
}

bool HomeViewModel::ShowDlssNrStatus() const { return !ErrorService::Get().DlssNrSummary().empty(); }
hstring HomeViewModel::DlssNrStatusSummary() const { return hstring(ErrorService::Get().DlssNrSummary()); }
void HomeViewModel::OpenDlssNrEffects() {
	if (const auto root = App::Get().RootPage()) {
		auto context = ErrorService::Get().DlssNrContext();
		if (const auto session = ErrorService::Get().DlssNrSession()) {
			const auto snapshot = session->Read();
			for (uint32_t i = 0; i < snapshot.effects.size(); ++i) if (snapshot.effects[i].Failed()) { context.effectIndex = i; break; }
		}
		root->NavigateToIssueEffects(context);
	}
}

bool HomeViewModel::ShowRecentIssue() const noexcept {
	return ErrorService::Get().IsIssueVisible();
}

void HomeViewModel::ShowRecentIssue(bool value) {
	if (!value) ErrorService::Get().DismissIssue();
}

hstring HomeViewModel::RecentIssueSummary() const noexcept {
	return ErrorService::Get().Summary();
}

MUXC::InfoBarSeverity HomeViewModel::RecentIssueSeverity() const noexcept {
	return ErrorService::Get().IsInformational() ? MUXC::InfoBarSeverity::Informational : MUXC::InfoBarSeverity::Warning;
}

bool HomeViewModel::ShowIssueHistory() const noexcept {
	return ErrorService::Get().HasIssue() && !ErrorService::Get().IsIssueVisible();
}

fire_and_forget HomeViewModel::ShowRecentIssueDetails() noexcept {
	try {
		if (!ErrorService::Get().HasIssue() || ContentDialogHelper::IsAnyDialogOpen()) co_return;
		const auto root = App::Get().RootPage();
		if (!root) co_return;
		const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
		// Capture the issue the user opened, even if another failure arrives.
		const hstring details = ErrorService::Get().Details();
		const IssueAction action = ErrorService::Get().Action();
		const IssueContext issueContext = ErrorService::Get().Context();
		TextBox text;
		text.Text(details);
		text.IsReadOnly(true);
		text.AcceptsReturn(true);
		text.TextWrapping(TextWrapping::Wrap);
		text.MaxHeight(400);
		ScrollViewer::SetVerticalScrollBarVisibility(text, ScrollBarVisibility::Auto);
		ContentDialog dialog;
		dialog.XamlRoot(root->XamlRoot());
		dialog.RequestedTheme(root->ActualTheme());
		dialog.Title(box_value(loader.GetString(L"ErrorDetails_Title")));
		StackPanel content;
		content.Spacing(12);

		TextBlock actionStatus;
		actionStatus.TextWrapping(TextWrapping::Wrap);
		if (action != IssueAction::None) {
			Button remedy;
			const wchar_t* actionKey = action == IssueAction::RetrySave ? L"ErrorDetails_RetrySave" :
				action == IssueAction::Profile ? L"ErrorDetails_OpenProfile" :
				action == IssueAction::Effects ? L"ErrorDetails_OpenEffects" :
				action == IssueAction::ProgramDirectory ? L"DlssNr_OpenDirectory" :
				action == IssueAction::RecoveryGuide ? L"DlssNr_OpenGuide" : L"ErrorDetails_OpenConfigDirectory";
			remedy.Content(box_value(loader.GetString(actionKey)));
			remedy.Click([action, issueContext, weakDialog = make_weak(dialog), weakRoot = root->get_weak(), loader,
				weakStatus = make_weak(actionStatus)](const IInspectable& sender, const RoutedEventArgs&) {
				const auto dialog = weakDialog.get();
				const auto root = weakRoot.get();
				const auto actionStatus = weakStatus.get();
				if (!dialog || !root || !actionStatus) return;
				const auto remedy = sender.as<Button>();
				if (action == IssueAction::RetrySave) {
					const uint64_t issueRevision = ErrorService::Get().Revision();
					remedy.IsEnabled(false);
					actionStatus.Text(loader.GetString(L"ErrorDetails_Saving"));
					ScalingService::Get().RetryConfigurationSave([issueRevision, weakButton = make_weak(remedy), weakStatus, loader](bool succeeded) {
						App::Get().Dispatcher().TryEnqueue([issueRevision, weakButton, weakStatus, loader, succeeded] {
							if (succeeded) ErrorService::Get().SavedSuccessfully(issueRevision);
							if (auto status = weakStatus.get()) status.Text(loader.GetString(succeeded ? L"ErrorDetails_SaveSucceeded" : L"ErrorDetails_SaveStillFailed"));
							if (auto button = weakButton.get()) button.IsEnabled(!succeeded);
						});
					});
				} else if (action == IssueAction::Profile) {
					if (root->NavigateToIssueProfile(issueContext.profileName, issueContext.profilePath, issueContext.profileClass)) dialog.Hide();
					else actionStatus.Text(loader.GetString(L"ErrorDetails_ProfileChanged"));
				} else if (action == IssueAction::Effects) {
					dialog.Hide();
					root->NavigateToIssueEffects(issueContext);
				} else if (action == IssueAction::ProgramDirectory || action == IssueAction::RecoveryGuide) {
					const auto directory = Win32Helper::GetExePath().parent_path();
					const auto path = action == IssueAction::RecoveryGuide ? directory / L"DLSSNR-TROUBLESHOOTING.md" : directory;
					if (!Win32Helper::ShellOpen(path.c_str())) actionStatus.Text(hstring(
						std::wstring(loader.GetString(L"DlssNr_OpenFailed")) + L"\n" + path.native()));
				} else if (!Win32Helper::ShellOpen(AppSettings::Get().ConfigDir().c_str())) {
					actionStatus.Text(hstring(std::wstring(loader.GetString(L"ErrorDetails_OpenConfigFailed")) + L"\n" + AppSettings::Get().ConfigDir().native()));
				}
			});
			content.Children().Append(remedy);
			content.Children().Append(actionStatus);
		}
		if (issueContext.dlssNrStatus) {
			if (action != IssueAction::Profile && issueContext.hasProfile && issueContext.dlssNrStatus->failure.reason == DlssNrReason::UnsupportedAdapter) {
				Button profile;
				profile.Content(box_value(loader.GetString(L"ErrorDetails_OpenProfile")));
				profile.Click([weakRoot = root->get_weak(), weakDialog = make_weak(dialog), weakStatus = make_weak(actionStatus), issueContext, loader](const IInspectable&, const RoutedEventArgs&) {
					if (const auto root = weakRoot.get()) {
						if (root->NavigateToIssueProfile(issueContext.profileName, issueContext.profilePath, issueContext.profileClass)) {
							if (const auto dialog = weakDialog.get()) dialog.Hide();
						} else if (const auto status = weakStatus.get()) status.Text(loader.GetString(L"ErrorDetails_ProfileChanged"));
					}
				});
				content.Children().Append(profile);
			}
			if (action != IssueAction::Effects) {
				Button effects;
				effects.Content(box_value(loader.GetString(L"ErrorDetails_OpenEffects")));
				effects.Click([weakRoot = root->get_weak(), weakDialog = make_weak(dialog), issueContext](const IInspectable&, const RoutedEventArgs&) {
					if (const auto root = weakRoot.get()) {
						if (const auto dialog = weakDialog.get()) dialog.Hide();
						root->NavigateToIssueEffects(issueContext);
					}
				});
				content.Children().Append(effects);
			}
			for (const bool guide : { false, true }) {
				if ((guide && action == IssueAction::RecoveryGuide) || (!guide && action == IssueAction::ProgramDirectory)) continue;
				Button button;
				button.Content(box_value(loader.GetString(guide ? L"DlssNr_OpenGuide" : L"DlssNr_OpenDirectory")));
				button.Click([guide, weakStatus = make_weak(actionStatus), loader](const IInspectable&, const RoutedEventArgs&) {
					const auto directory = Win32Helper::GetExePath().parent_path();
					const auto path = guide ? directory / L"DLSSNR-TROUBLESHOOTING.md" : directory;
					if (!Win32Helper::ShellOpen(path.c_str())) if (auto status = weakStatus.get())
						status.Text(hstring(std::wstring(loader.GetString(L"DlssNr_OpenFailed")) + L"\n" + path.native()));
				});
				content.Children().Append(button);
			}
		}
		content.Children().Append(text);
		ScrollViewer viewport;
		viewport.MaxHeight(480);
		viewport.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
		viewport.Content(content);
		dialog.Content(viewport);
		dialog.PrimaryButtonText(loader.GetString(L"ErrorDetails_Copy"));
		dialog.SecondaryButtonText(loader.GetString(L"ErrorDetails_OpenLogs"));
		dialog.CloseButtonText(loader.GetString(L"ErrorDetails_Close"));
		dialog.DefaultButton(ContentDialogButton::Close);
		dialog.PrimaryButtonClick([details, loader](const ContentDialog& sender, const ContentDialogButtonClickEventArgs& args) {
			args.Cancel(true);
			try {
				Windows::ApplicationModel::DataTransfer::DataPackage data;
				data.SetText(details);
				Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(data);
				sender.PrimaryButtonText(loader.GetString(L"ErrorDetails_Copied"));
			} catch (...) {
				sender.Title(box_value(loader.GetString(L"ErrorDetails_CopyFailed")));
			}
		});
		dialog.SecondaryButtonClick([loader](const ContentDialog& sender, const ContentDialogButtonClickEventArgs& args) {
			args.Cancel(true);
			const auto path = Win32Helper::GetExePath().parent_path() / CommonSharedConstants::LOGS_DIR;
			if (!Win32Helper::ShellOpen(path.c_str())) {
				sender.Title(box_value(loader.GetString(L"ErrorDetails_OpenLogsFailed")));
			}
		});
		co_await ContentDialogHelper::ShowAsync(dialog);
	} catch (...) {
		Logger::Get().Error("Unable to open error details dialog");
	}
}

hstring HomeViewModel::TimerDescription() const noexcept {
	ResourceLoader resourceLoader =
		ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	hstring fmtStr = resourceLoader.GetString(L"Home_Activation_Timer_Description");
	return hstring(fmt::format(
		fmt::runtime(std::wstring_view(fmtStr)),
		AppSettings::Get().CountdownSeconds()
	));
}

bool HomeViewModel::IsTimerOn() const noexcept {
	return ScalingService::Get().IsTimerOn();
}

double HomeViewModel::TimerProgressRingValue() const noexcept {
	ScalingService& ScalingService = ScalingService::Get();
	return ScalingService.IsTimerOn() ? ScalingService.TimerProgress() : 1.0f;
}

hstring HomeViewModel::TimerLabelText() const noexcept {
	ScalingService& ScalingService = ScalingService::Get();
	return to_hstring((int)std::ceil(ScalingService.SecondsLeft()));
}

bool HomeViewModel::IsNotRunning() const noexcept {
	const auto& scaling = ScalingService::Get();
	return !scaling.IsScaling() && !scaling.IsManualCaptureActive();
}

hstring HomeViewModel::TimerButtonText(bool windowedMode) const noexcept {
	ResourceLoader resourceLoader =
		ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	if (ScalingService::Get().IsTimerOn(windowedMode)) {
		return resourceLoader.GetString(L"Home_Activation_Timer_Cancel");
	}
	return resourceLoader.GetString(windowedMode
		? L"Home_Activation_Timer_StartWindowed"
		: L"Home_Activation_Timer_StartFullscreen");
}

hstring HomeViewModel::TimerButtonTooltip(bool windowedMode) const noexcept {
	ResourceLoader resourceLoader =
		ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	if (ScalingService::Get().IsTimerOn(windowedMode)) {
		return resourceLoader.GetString(L"Home_Activation_Timer_Cancel");
	}
	return resourceLoader.GetString(windowedMode
		? L"Home_Activation_Timer_WindowedTooltip"
		: L"Home_Activation_Timer_FullscreenTooltip");
}

void HomeViewModel::ToggleTimerFullscreen() const noexcept {
	_ToggleTimer(false);
}

void HomeViewModel::ToggleTimerWindowed() const noexcept {
	_ToggleTimer(true);
}

uint32_t HomeViewModel::Delay() const noexcept {
	return AppSettings::Get().CountdownSeconds();
}

void HomeViewModel::Delay(uint32_t value) {
	AppSettings::Get().CountdownSeconds(value);
	RaisePropertyChanged(L"Delay");
	RaisePropertyChanged(L"DelayText");
	RaisePropertyChanged(L"TimerDescription");
}

hstring HomeViewModel::DelayText() const noexcept {
	return App::Get().DoubleFormatter().FormatDouble(Delay());
}

void HomeViewModel::ShowUpdateCard(bool value) noexcept {
	_showUpdateCard = value;
	if (!value) {
		UpdateService::Get().IsShowOnHomePage(false);
	}

	RaisePropertyChanged(L"ShowUpdateCard");
	RaisePropertyChanged(L"UpdateCardTitle");
}

hstring HomeViewModel::UpdateCardTitle() const noexcept {
	UpdateService& updateService = UpdateService::Get();
	if (updateService.Status() < UpdateStatus::Available) {
		return {};
	}

	ResourceLoader resourceLoader =
		ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	hstring titleFmt = resourceLoader.GetString(L"About_Version_UpdateCard_Title");
	return hstring(fmt::format(fmt::runtime(std::wstring_view(titleFmt)), updateService.Tag()));
}

bool HomeViewModel::IsAutoCheckForUpdates() const noexcept {
	return AppSettings::Get().IsAutoCheckForUpdates();
}

void HomeViewModel::IsAutoCheckForUpdates(bool value) noexcept {
	AppSettings::Get().IsAutoCheckForUpdates(value);
}

void HomeViewModel::ReleaseNotes() {
	Win32Helper::ShellOpen(UpdateService::Get().ReleasePage().c_str());
}

void HomeViewModel::RemindMeLater() {
	ShowUpdateCard(false);
}

void HomeViewModel::_ScalingService_IsTimerOnChanged(bool value, bool) {
	if (!value) {
		RaisePropertyChanged(L"TimerProgressRingValue");
	}

	RaisePropertyChanged(L"TimerProgressRingValue");
	RaisePropertyChanged(L"TimerLabelText");
	RaisePropertyChanged(L"TimerButtonText");
	RaisePropertyChanged(L"TimerButtonTooltip");
	RaisePropertyChanged(L"IsTimerOn");
}

void HomeViewModel::_ScalingService_TimerTick(double) {
	RaisePropertyChanged(L"TimerProgressRingValue");
	RaisePropertyChanged(L"TimerLabelText");
}

void HomeViewModel::_ScalingService_IsScalingChanged(bool) {
	RaisePropertyChanged(L"IsNotRunning");
}

void HomeViewModel::_ToggleTimer(bool windowedMode) const noexcept {
	ScalingService& scalingService = ScalingService::Get();
	if (scalingService.IsTimerOn(windowedMode)) {
		scalingService.StopTimer();
	} else {
		scalingService.StartTimer(windowedMode);
	}
}

}
