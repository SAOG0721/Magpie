#pragma once
#include "HomeViewModel.g.h"
#include "Event.h"

namespace winrt::Magpie::implementation {

struct HomeViewModel : HomeViewModelT<HomeViewModel>, wil::notify_property_changed_base<HomeViewModel> {
	HomeViewModel();
	bool ShowDlssNrStatus() const;
	hstring DlssNrStatusSummary() const;
	void OpenDlssNrEffects();
	bool ShowRecentIssue() const noexcept;
	void ShowRecentIssue(bool value);
	hstring RecentIssueSummary() const noexcept;
	MUXC::InfoBarSeverity RecentIssueSeverity() const noexcept;
	bool HasRecentIssueAction() const noexcept;
	hstring RecentIssueActionText() const;
	bool ShowIssueHistory() const noexcept;
	void InvokeRecentIssueAction();
	fire_and_forget ShowRecentIssueDetails() noexcept;

	hstring TimerDescription() const noexcept;
	bool IsTimerOn() const noexcept;
	double TimerProgressRingValue() const noexcept;
	hstring TimerLabelText() const noexcept;
	bool IsNotRunning() const noexcept;

	hstring TimerButtonText(bool windowedMode) const noexcept;
	hstring TimerButtonTooltip(bool windowedMode) const noexcept;
	void ToggleTimerFullscreen() const noexcept;
	void ToggleTimerWindowed() const noexcept;

	uint32_t Delay() const noexcept;
	void Delay(uint32_t value);
	hstring DelayText() const noexcept;

	bool ShowUpdateCard() const noexcept {
		return _showUpdateCard;
	}
	void ShowUpdateCard(bool value) noexcept;
	hstring UpdateCardTitle() const noexcept;
	bool IsAutoCheckForUpdates() const noexcept;
	void IsAutoCheckForUpdates(bool value) noexcept;
	void ReleaseNotes();
	void RemindMeLater();

private:
	void _ScalingService_IsTimerOnChanged(bool value, bool windowedMode);
	void _ScalingService_TimerTick(double);
	void _ScalingService_IsScalingChanged(bool);
	void _ToggleTimer(bool windowedMode) const noexcept;

	::Magpie::Event<bool, bool>::EventRevoker _isTimerOnRevoker;
	::Magpie::Event<>::EventRevoker _issueChangedRevoker;
	::Magpie::Event<double>::EventRevoker _timerTickRevoker;
	::Magpie::Event<bool>::EventRevoker _isScalingChangedRevoker;
	::Magpie::Event<bool>::EventRevoker _isShowOnHomePageChangedRevoker;

	bool _showUpdateCard = false;
};

}
