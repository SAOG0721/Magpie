#pragma once
#include "ProfilePage.g.h"
#include "ProfileViewModel.h"
#include <unordered_map>

namespace winrt::Magpie::implementation {

struct ProfilePage : ProfilePageT<ProfilePage> {
	void OnNavigatedTo(Navigation::NavigationEventArgs const& args);

	winrt::Magpie::ProfileViewModel ViewModel() const noexcept {
		return *_viewModel;
	}

	void ComboBox_Loaded(IInspectable const& sender, RoutedEventArgs const&);
	void ComboBox_PointerEntered(IInspectable const& sender, Input::PointerRoutedEventArgs const&);
	void ComboBox_DropDownOpened(IInspectable const& sender, IInspectable const&);
	void ComboBox_DropDownClosed(IInspectable const& sender, IInspectable const&);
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
	struct ComboTipCacheState {
		int32_t selectedIndex = -2;
		uint32_t itemCount = 0;
		ElementTheme theme = ElementTheme::Default;
	};

	void _RefreshComboBoxComparisonToolTip(ComboBox const& combo, bool forceRebuild = false);
	void _UpdatePairEditor(Grid const& grid);
	com_ptr<ProfileViewModel> _viewModel;
	std::unordered_map<uintptr_t, ComboTipCacheState> _comboTipStates;
};

}

BASIC_FACTORY(ProfilePage)
