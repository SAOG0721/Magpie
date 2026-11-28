#pragma once
#include "HomePage.g.h"
#include "HomeViewModel.h"
#include "Event.h"

namespace winrt::Magpie::implementation {

struct HomePage : HomePageT<HomePage> {
	void InitializeComponent();

	fire_and_forget CaptureSourceButton_Click(IInspectable const&, RoutedEventArgs const&);

	void TimerSlider_Loaded(IInspectable const& sender, RoutedEventArgs const&) const;

	winrt::Magpie::HomeViewModel ViewModel() const noexcept {
		return *_viewModel;
	}

	void NumberBox_Loaded(IInspectable const& sender, RoutedEventArgs const&) const;

	void ComboBox_DropDownOpened(IInspectable const& sender, IInspectable const&) const;

	void InfoBar_SizeChanged(IInspectable const& sender, SizeChangedEventArgs const&) const;

private:
	void _UpdateCaptureSourceCard();

	com_ptr<HomeViewModel> _viewModel = make_self<HomeViewModel>();
	::Magpie::Event<bool>::EventRevoker _captureSourceStateChanged;
};

}

BASIC_FACTORY(HomePage)
