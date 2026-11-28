#include "pch.h"
#include "ProfilePage.h"
#if __has_include("ProfilePage.g.cpp")
#include "ProfilePage.g.cpp"
#endif
#include "App.h"
#include "ControlHelper.h"
#include "Profile.h"

using namespace ::Magpie;
using namespace winrt;
using namespace Windows::UI::Xaml::Controls::Primitives;
using namespace Windows::UI::Xaml::Input;

namespace winrt::Magpie::implementation {

void ProfilePage::OnNavigatedTo(Navigation::NavigationEventArgs const& args) {
	int profileIdx = args.Parameter().try_as<int>().value();
	_viewModel = make_self<ProfileViewModel>(profileIdx);
}

void ProfilePage::ComboBox_DropDownOpened(IInspectable const& sender, IInspectable const&) {
	ControlHelper::ComboBox_DropDownOpened(sender);
}

void ProfilePage::_UpdatePairEditor(Grid const& grid) {
	if (grid.ActualWidth() <= 0) return;
	auto mode = grid.Children().GetAt(0).as<FrameworkElement>();
	auto number = grid.Children().GetAt(1).as<FrameworkElement>();
	const bool visible = number.Visibility() == Visibility::Visible;
	const double column = Resources().Lookup(box_value(L"ProfileControlColumnWidth")).as<double>();
	const double numberWidth = Resources().Lookup(box_value(L"ProfileNumberColumnWidth")).as<double>();
	const double gap = Resources().Lookup(box_value(L"ProfileControlGap")).as<double>();
	const bool stacked = visible && grid.ActualWidth() + 0.5 < column;
	grid.ColumnDefinitions().GetAt(1).Width(GridLengthHelper::FromPixels(visible && !stacked ? gap : 0));
	Grid::SetColumnSpan(mode, stacked ? 3 : 1);
	Grid::SetRow(number, stacked ? 1 : 0);
	Grid::SetColumn(number, stacked ? 0 : 2);
	Grid::SetColumnSpan(number, stacked ? 3 : 1);
	number.Width(stacked ? grid.ActualWidth() : numberWidth);
	number.Margin(Thickness{ 0, stacked ? gap : 0.0, 0, 0 });
}

void ProfilePage::PairEditor_Loaded(IInspectable const& sender, RoutedEventArgs const&) {
	auto grid = sender.as<Grid>();
	if (!grid.Tag()) {
		grid.Tag(box_value(true));
		grid.Children().GetAt(1).RegisterPropertyChangedCallback(UIElement::VisibilityProperty(),
			[weak = get_weak(), weakGrid = make_weak(grid)](DependencyObject const&, DependencyProperty const&) {
				if (auto page = weak.get()) {
					if (auto pair = weakGrid.get()) page->_UpdatePairEditor(pair);
				}
			});
	}
	_UpdatePairEditor(grid);
}

void ProfilePage::PairEditor_SizeChanged(IInspectable const& sender, SizeChangedEventArgs const&) {
	_UpdatePairEditor(sender.as<Grid>());
}

void ProfilePage::NumberBox_Loaded(IInspectable const& sender, RoutedEventArgs const&) {
	ControlHelper::NumberBox_Loaded(sender);
	auto input = sender.as<IControlProtected>().GetTemplateChild(L"InputBox").as<TextBox>();
	input.MinWidth(0);
	input.ApplyTemplate();
	if (auto clear = input.as<IControlProtected>().GetTemplateChild(L"DeleteButton").try_as<Button>()) {
		clear.MinWidth(24);
		clear.Width(24);
		clear.Padding(Thickness{ 0 });
		if (auto grid = VisualTreeHelper::GetParent(clear).try_as<Grid>()) {
			const auto column = Grid::GetColumn(clear);
			if (uint32_t(column) < grid.ColumnDefinitions().Size()) {
				grid.ColumnDefinitions().GetAt(column).MinWidth(24);
			}
		}
	}
}

void ProfilePage::InitialWindowedScaleFactorComboBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&) {
	if (InitialWindowedScaleFactorFromSelectedIndex(_viewModel->InitialWindowedScaleFactor()) ==
		InitialWindowedScaleFactor::Custom)
	{
		CustomInitialWindowedScaleFactorEditor().Visibility(Visibility::Visible);
	} else {
		CustomInitialWindowedScaleFactorEditor().Visibility(Visibility::Collapsed);
	}
}

void ProfilePage::CursorScalingComboBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&) {
	if ((CursorScaling)_viewModel->CursorScaling() == CursorScaling::Custom) {
		CustomCursorScalingEditor().Visibility(Visibility::Visible);
	} else {
		CustomCursorScalingEditor().Visibility(Visibility::Collapsed);
	}
}

void ProfilePage::LaunchParametersTextBox_KeyDown(IInspectable const&, Input::KeyRoutedEventArgs const& args) {
	if (args.Key() == VirtualKey::Enter) {
		Focus(FocusState::Pointer);
	}
}

static void ShowMoreFlyoutDeferred(const com_ptr<ProfilePage>& page, const wchar_t* key) {
	if (!page) return;
	auto moreButton = page->ProfileMoreButton();
	if (!moreButton || !moreButton.IsLoaded()) return;
	if (auto flyout = moreButton.Resources().TryLookup(box_value(key)).try_as<Flyout>()) {
		flyout.ShowAt(moreButton);
	}
}

void ProfilePage::ProfileRenameMenuItem_Click(IInspectable const&, RoutedEventArgs const&) {
	App::Get().Dispatcher().TryEnqueue([weak = get_weak()] {
		ShowMoreFlyoutDeferred(weak.get(), L"ProfileRenameFlyout");
	});
}

void ProfilePage::ProfileDeleteMenuItem_Click(IInspectable const&, RoutedEventArgs const&) {
	App::Get().Dispatcher().TryEnqueue([weak = get_weak()] {
		ShowMoreFlyoutDeferred(weak.get(), L"ProfileDeleteFlyout");
	});
}

void ProfilePage::ProfileRenameTextBox_Loaded(IInspectable const& sender, RoutedEventArgs const&) {
	if (auto textBox = sender.try_as<TextBox>()) {
		textBox.Focus(FocusState::Programmatic);
		textBox.SelectAll();
	}
}

}
