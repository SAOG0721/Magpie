#pragma once
#include "ProfilePage.g.h"
#include "ProfileViewModel.h"

namespace winrt::Magpie::implementation {

struct ProfilePage : ProfilePageT<ProfilePage> {
	void OnNavigatedTo(Navigation::NavigationEventArgs const& args);

	winrt::Magpie::ProfileViewModel ViewModel() const noexcept {
		return *_viewModel;
	}

	void ComboBox_DropDownOpened(IInspectable const& sender, IInspectable const&);
	void ScalingModeFlyout_Opening(IInspectable const& sender, IInspectable const&);
	void ScalingModeListView_ItemClick(IInspectable const& sender, Controls::ItemClickEventArgs const& args);

	void PairEditor_Loaded(IInspectable const& sender, RoutedEventArgs const&);
	void PairEditor_SizeChanged(IInspectable const& sender, SizeChangedEventArgs const&);

	void NumberBox_Loaded(IInspectable const& sender, RoutedEventArgs const&);

	void InitialWindowedScaleFactorComboBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&);

	void CursorScalingComboBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&);

	void LaunchParametersTextBox_KeyDown(IInspectable const&, Input::KeyRoutedEventArgs const& args);

	void ProfileRenameMenuItem_Click(IInspectable const&, RoutedEventArgs const&);
	void ProfileDeleteMenuItem_Click(IInspectable const&, RoutedEventArgs const&);
	void ProfileRenameTextBox_Loaded(IInspectable const& sender, RoutedEventArgs const&);

private:
	void _UpdatePairEditor(Grid const& grid);
	com_ptr<ProfileViewModel> _viewModel;
};

}

BASIC_FACTORY(ProfilePage)
