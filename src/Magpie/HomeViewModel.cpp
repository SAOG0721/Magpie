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
		RaisePropertyChanged(L"HasRecentIssueAction");
		RaisePropertyChanged(L"RecentIssueActionText");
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

static const wchar_t* ActionLabelKey(IssueAction action) noexcept {
	switch (action) {
	case IssueAction::RetrySave: return L"ErrorDetails_RetrySave";
	case IssueAction::Profile: return L"ErrorDetails_OpenProfile";
	case IssueAction::Effects: return L"ErrorDetails_OpenEffects";
	case IssueAction::ProgramDirectory: return L"DlssNr_OpenDirectory";
	case IssueAction::RecoveryGuide: return L"DlssNr_OpenGuide";
	case IssueAction::RestartMagpie: return L"ErrorDetails_RestartMagpie";
	case IssueAction::ConfigurationDirectory: return L"ErrorDetails_OpenConfigDirectory";
	default: return nullptr;
	}
}

bool HomeViewModel::HasRecentIssueAction() const noexcept {
	return ErrorService::Get().Action() != IssueAction::None;
}

hstring HomeViewModel::RecentIssueActionText() const {
	const wchar_t* key = ActionLabelKey(ErrorService::Get().Action());
	if (!key) return {};
	return ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID).GetString(key);
}

bool HomeViewModel::ShowIssueHistory() const noexcept {
	return ErrorService::Get().HasIssue() && !ErrorService::Get().IsIssueVisible();
}

void HomeViewModel::InvokeRecentIssueAction() {
	const auto& service = ErrorService::Get();
	const IssueAction action = service.Action();
	if (action == IssueAction::None) return;
	const auto root = App::Get().RootPage();
	const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const IssueContext& ctx = service.Context();
	if (action == IssueAction::RetrySave) {
		const uint64_t issueRevision = service.Revision();
		ScalingService::Get().RetryConfigurationSave([issueRevision](bool succeeded) {
			App::Get().Dispatcher().TryEnqueue([issueRevision, succeeded] {
				if (succeeded) ErrorService::Get().SavedSuccessfully(issueRevision);
			});
		});
	} else if (action == IssueAction::Profile) {
		if (!root || !root->NavigateToIssueProfile(ctx.profileName, ctx.profilePath, ctx.profileClass)) {
			ShowRecentIssueDetails();
		}
	} else if (action == IssueAction::Effects) {
		if (root) root->NavigateToIssueEffects(ctx);
	} else if (action == IssueAction::ProgramDirectory || action == IssueAction::RecoveryGuide) {
		const auto directory = Win32Helper::GetExePath().parent_path();
		const auto path = action == IssueAction::RecoveryGuide ? directory / L"DLSSNR-TROUBLESHOOTING.md" : directory;
		if (!Win32Helper::ShellOpen(path.c_str())) ShowRecentIssueDetails();
	} else if (action == IssueAction::RestartMagpie) {
		AppSettings::Get().Save();
		App::Get().Restart(false, nullptr);
	} else if (!Win32Helper::ShellOpen(AppSettings::Get().ConfigDir().c_str())) {
		ShowRecentIssueDetails();
	}
}

fire_and_forget HomeViewModel::ShowRecentIssueDetails() noexcept {
	try {
		if (!ErrorService::Get().HasIssue() || ContentDialogHelper::IsAnyDialogOpen()) co_return;
		const auto root = App::Get().RootPage();
		if (!root) co_return;
		const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
		// Capture the issue the user opened, even if another failure arrives.
		const auto& errorService = ErrorService::Get();
		const hstring details = errorService.Details();
		const hstring headlineText = errorService.Headline().empty() ? errorService.Summary() : errorService.Headline();
		const hstring stepsText = errorService.Steps();
		const hstring technicalText = errorService.TechnicalDetails().empty() ? details : errorService.TechnicalDetails();
		const IssueAction action = errorService.Action();
		const IssueContext issueContext = errorService.Context();

		const auto xamlRoot = root->XamlRoot();
		ContentDialog dialog;
		dialog.XamlRoot(xamlRoot);
		dialog.RequestedTheme(root->ActualTheme());
		dialog.Title(box_value(loader.GetString(L"ErrorDetails_Title")));
		dialog.Resources().Insert(box_value(L"ContentDialogMaxWidth"),
			box_value(std::clamp(static_cast<double>(xamlRoot.Size().Width) - 48.0, 320.0, 560.0)));

		StackPanel content;
		content.Spacing(12);

		TextBlock headlineBlock;
		headlineBlock.Text(headlineText);
		headlineBlock.FontSize(16);
		headlineBlock.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
		headlineBlock.TextWrapping(TextWrapping::Wrap);
		headlineBlock.IsTextSelectionEnabled(true);
		content.Children().Append(headlineBlock);

		if (!stepsText.empty()) {
			TextBlock stepsBlock;
			stepsBlock.Text(stepsText);
			stepsBlock.TextWrapping(TextWrapping::Wrap);
			stepsBlock.IsTextSelectionEnabled(true);
			content.Children().Append(stepsBlock);
		}

		TextBlock actionStatus;
		actionStatus.TextWrapping(TextWrapping::Wrap);
		actionStatus.Visibility(Visibility::Collapsed);

		StackPanel actionButtons;
		actionButtons.Orientation(Orientation::Horizontal);
		actionButtons.Spacing(8);

		auto setActionStatus = [weakStatus = make_weak(actionStatus)](const hstring& msg) {
			if (const auto status = weakStatus.get()) {
				status.Text(msg);
				status.Visibility(msg.empty() ? Visibility::Collapsed : Visibility::Visible);
			}
		};

		bool hasButtons = false;
		if (const wchar_t* actionKey = ActionLabelKey(action)) {
			Button remedy;
			remedy.Content(box_value(loader.GetString(actionKey)));
			if (const auto resources = Application::Current().Resources()) {
				if (auto accentStyle = resources.TryLookup(box_value(L"AccentButtonStyle")).try_as<Style>()) {
					remedy.Style(accentStyle);
				}
			}
			remedy.Click([action, issueContext, weakDialog = make_weak(dialog), weakRoot = root->get_weak(), loader,
				setActionStatus](const IInspectable& sender, const RoutedEventArgs&) {
				const auto dialog = weakDialog.get();
				const auto root = weakRoot.get();
				if (!dialog || !root) return;
				const auto remedy = sender.as<Button>();
				if (action == IssueAction::RetrySave) {
					const uint64_t issueRevision = ErrorService::Get().Revision();
					remedy.IsEnabled(false);
					setActionStatus(loader.GetString(L"ErrorDetails_Saving"));
					ScalingService::Get().RetryConfigurationSave([issueRevision, weakButton = make_weak(remedy), setActionStatus, loader](bool succeeded) {
						App::Get().Dispatcher().TryEnqueue([issueRevision, weakButton, setActionStatus, loader, succeeded] {
							if (succeeded) ErrorService::Get().SavedSuccessfully(issueRevision);
							setActionStatus(loader.GetString(succeeded ? L"ErrorDetails_SaveSucceeded" : L"ErrorDetails_SaveStillFailed"));
							if (auto button = weakButton.get()) button.IsEnabled(!succeeded);
						});
					});
				} else if (action == IssueAction::Profile) {
					if (root->NavigateToIssueProfile(issueContext.profileName, issueContext.profilePath, issueContext.profileClass)) dialog.Hide();
					else setActionStatus(loader.GetString(L"ErrorDetails_ProfileChanged"));
				} else if (action == IssueAction::Effects) {
					dialog.Hide();
					root->NavigateToIssueEffects(issueContext);
				} else if (action == IssueAction::ProgramDirectory || action == IssueAction::RecoveryGuide) {
					const auto directory = Win32Helper::GetExePath().parent_path();
					const auto path = action == IssueAction::RecoveryGuide ? directory / L"DLSSNR-TROUBLESHOOTING.md" : directory;
					if (!Win32Helper::ShellOpen(path.c_str())) setActionStatus(hstring(
						std::wstring(loader.GetString(L"DlssNr_OpenFailed")) + L"\n" + path.native()));
				} else if (action == IssueAction::RestartMagpie) {
					dialog.Hide();
					AppSettings::Get().Save();
					App::Get().Restart(false, nullptr);
				} else if (!Win32Helper::ShellOpen(AppSettings::Get().ConfigDir().c_str())) {
					setActionStatus(hstring(std::wstring(loader.GetString(L"ErrorDetails_OpenConfigFailed")) + L"\n" + AppSettings::Get().ConfigDir().native()));
				}
			});
			actionButtons.Children().Append(remedy);
			hasButtons = true;
		}
		if (issueContext.dlssNrStatus) {
			if (action != IssueAction::Profile && issueContext.hasProfile && issueContext.dlssNrStatus->failure.reason == DlssNrReason::UnsupportedAdapter) {
				Button profile;
				profile.Content(box_value(loader.GetString(L"ErrorDetails_OpenProfile")));
				profile.Click([weakRoot = root->get_weak(), weakDialog = make_weak(dialog), setActionStatus, issueContext, loader](const IInspectable&, const RoutedEventArgs&) {
					if (const auto root = weakRoot.get()) {
						if (root->NavigateToIssueProfile(issueContext.profileName, issueContext.profilePath, issueContext.profileClass)) {
							if (const auto dialog = weakDialog.get()) dialog.Hide();
						} else setActionStatus(loader.GetString(L"ErrorDetails_ProfileChanged"));
					}
				});
				actionButtons.Children().Append(profile);
				hasButtons = true;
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
				actionButtons.Children().Append(effects);
				hasButtons = true;
			}
			for (const bool guide : { false, true }) {
				if ((guide && action == IssueAction::RecoveryGuide) || (!guide && action == IssueAction::ProgramDirectory)) continue;
				Button button;
				button.Content(box_value(loader.GetString(guide ? L"DlssNr_OpenGuide" : L"DlssNr_OpenDirectory")));
				button.Click([guide, setActionStatus, loader](const IInspectable&, const RoutedEventArgs&) {
					const auto directory = Win32Helper::GetExePath().parent_path();
					const auto path = guide ? directory / L"DLSSNR-TROUBLESHOOTING.md" : directory;
					if (!Win32Helper::ShellOpen(path.c_str()))
						setActionStatus(hstring(std::wstring(loader.GetString(L"DlssNr_OpenFailed")) + L"\n" + path.native()));
				});
				actionButtons.Children().Append(button);
				hasButtons = true;
			}
		}
		if (hasButtons) {
			ScrollViewer buttonScroller;
			buttonScroller.HorizontalScrollBarVisibility(ScrollBarVisibility::Auto);
			buttonScroller.VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);
			buttonScroller.Content(actionButtons);
			content.Children().Append(buttonScroller);
			content.Children().Append(actionStatus);
		}

		TextBox text;
		text.Text(technicalText);
		text.IsReadOnly(true);
		text.ContextFlyout(winrt::Magpie::TextMenuFlyout());
		text.AcceptsReturn(true);
		text.TextWrapping(TextWrapping::Wrap);
		text.FontFamily(FontFamily(L"Consolas"));
		text.FontSize(12);
		text.MaxHeight(260);
		ScrollViewer::SetVerticalScrollBarVisibility(text, ScrollBarVisibility::Auto);

		MUXC::Expander techExpander;
		techExpander.Header(box_value(loader.GetString(L"ErrorDetails_TechnicalDetailsHeader")));
		techExpander.IsExpanded(false);
		techExpander.HorizontalAlignment(HorizontalAlignment::Stretch);
		techExpander.HorizontalContentAlignment(HorizontalAlignment::Stretch);
		techExpander.Content(text);
		content.Children().Append(techExpander);

		ScrollViewer viewport;
		viewport.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
		viewport.Content(content);
		auto updateErrorDialogSize = [&](const auto&, const auto&) {
			const double rootW = xamlRoot.Size().Width;
			const double rootH = xamlRoot.Size().Height;
			const double maxW = std::clamp(rootW - 48.0, 320.0, 560.0);
			dialog.Resources().Insert(box_value(L"ContentDialogMaxWidth"), box_value(maxW));
			viewport.MaxHeight(std::max(140.0, rootH - 220.0));
		};
		updateErrorDialogSize(nullptr, nullptr);
		const auto rootChangedRevoker = xamlRoot.Changed(auto_revoke, updateErrorDialogSize);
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
