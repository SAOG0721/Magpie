#include "pch.h"
#include "ProfilePage.h"
#if __has_include("ProfilePage.g.cpp")
#include "ProfilePage.g.cpp"
#endif
#include "App.h"
#include "AppSettings.h"
#include "CommonSharedConstants.h"
#include "ControlHelper.h"
#include "Profile.h"
#include "ProfileScalingModePicker.h"
#include "ScalingMode.h"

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

void ProfilePage::ScalingModeFlyout_Opening(IInspectable const&, IInspectable const&) {
	if (!_viewModel) return;
	const auto listView = ScalingModeListView();
	if (auto root = XamlRoot()) {
		const double rootH = static_cast<double>(root.Size().Height);
		if (rootH > 0.0) {
			listView.MaxHeight(std::clamp(rootH * 0.55, 160.0, 420.0));
		}
	}
	listView.Items().Clear();

	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const int selectedIdx = _viewModel->ScalingMode();

	auto addItem = [&](int idx, hstring const& title, hstring const& subtitle) {
		StackPanel panel;
		panel.Spacing(2);
		panel.Padding(Thickness{ 0, 4, 0, 4 });
		panel.Tag(box_value(idx));

		TextBlock titleBlock;
		titleBlock.Text(title);
		titleBlock.TextTrimming(TextTrimming::CharacterEllipsis);
		titleBlock.FontWeight(idx == selectedIdx
			? Windows::UI::Text::FontWeights::SemiBold()
			: Windows::UI::Text::FontWeights::Normal());
		panel.Children().Append(titleBlock);

		if (!subtitle.empty()) {
			TextBlock subBlock;
			subBlock.Text(subtitle);
			subBlock.FontSize(12);
			subBlock.Opacity(0.68);
			subBlock.TextTrimming(TextTrimming::CharacterEllipsis);
			panel.Children().Append(subBlock);
		}

		ListViewItem item;
		item.HorizontalContentAlignment(HorizontalAlignment::Stretch);
		item.Content(panel);
		item.Tag(box_value(idx));
		const hstring tip = subtitle.empty() ? title : hstring(std::wstring(title) + L"\n" + std::wstring(subtitle));
		ToolTipService::SetToolTip(item, box_value(tip));
		listView.Items().Append(item);
	};

	addItem(0, loader.GetString(L"Profile_General_ScalingMode_None"), hstring{});
	const hstring emptyText = loader.GetString(L"Profile_General_ScalingMode_Empty");
	const auto& modes = AppSettings::Get().ScalingModes();
	for (size_t i = 0; i < modes.size(); ++i) {
		const std::wstring chain = FormatScalingModeEffects(modes[i].effects);
		addItem(static_cast<int>(i + 1), hstring(modes[i].name), chain.empty() ? emptyText : hstring(chain));
	}

	if (selectedIdx >= 0 && static_cast<uint32_t>(selectedIdx) < listView.Items().Size()) {
		listView.SelectedIndex(selectedIdx);
		listView.ScrollIntoView(listView.Items().GetAt(selectedIdx));
	}
}

void ProfilePage::ScalingModeListView_ItemClick(IInspectable const&, Controls::ItemClickEventArgs const& args) {
	if (!_viewModel) return;
	const auto listView = ScalingModeListView();
	if (const std::optional<int> idx = ResolveClickedScalingModeIndex(listView.Items(), args.ClickedItem())) {
		_viewModel->ScalingMode(*idx);
	}
	ScalingModeFlyout().Hide();
}

void ProfilePage::_UpdatePairEditor(Grid const& grid) {
	if (grid.ActualWidth() <= 0 || grid.Children().Size() < 2) return;
	auto mode = grid.Children().GetAt(0).try_as<FrameworkElement>();
	auto number = grid.Children().GetAt(1).try_as<FrameworkElement>();
	if (!mode || !number) return;
	const bool visible = number.Visibility() == Visibility::Visible;
	const double column = Resources().TryLookup(box_value(L"ProfileControlColumnWidth")).try_as<double>().value_or(280.0);
	const double numberWidth = Resources().TryLookup(box_value(L"ProfileNumberColumnWidth")).try_as<double>().value_or(116.0);
	const double gap = Resources().TryLookup(box_value(L"ProfileControlGap")).try_as<double>().value_or(8.0);
	const bool stacked = visible && grid.ActualWidth() + 0.5 < column;
	if (grid.ColumnDefinitions().Size() >= 2) {
		grid.ColumnDefinitions().GetAt(1).Width(GridLengthHelper::FromPixels(visible && !stacked ? gap : 0));
	}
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
	auto control = sender.try_as<IControlProtected>();
	auto input = control ? control.GetTemplateChild(L"InputBox").try_as<TextBox>() : nullptr;
	if (!input) return;
	input.MinWidth(0);
	input.ApplyTemplate();
	if (auto inputControl = input.try_as<IControlProtected>()) {
		if (auto clear = inputControl.GetTemplateChild(L"DeleteButton").try_as<Button>()) {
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
}

void ProfilePage::InitialWindowedScaleFactorComboBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&) {
	if (!_viewModel) return;
	if (InitialWindowedScaleFactorFromSelectedIndex(_viewModel->InitialWindowedScaleFactor()) ==
		InitialWindowedScaleFactor::Custom)
	{
		CustomInitialWindowedScaleFactorEditor().Visibility(Visibility::Visible);
	} else {
		CustomInitialWindowedScaleFactorEditor().Visibility(Visibility::Collapsed);
	}
}

void ProfilePage::CursorScalingComboBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&) {
	if (!_viewModel) return;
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

static void QueueShowProfileAttachedFlyout(
	IInspectable const& sender,
	com_ptr<ProfilePage> page) {
	FrameworkElement menuItem = sender.try_as<FrameworkElement>();
	if (!menuItem || !page) return;
	FlyoutBase flyout = FlyoutBase::GetAttachedFlyout(menuItem);
	if (!flyout) return;
	App::Get().Dispatcher().TryEnqueue(
		Windows::System::DispatcherQueuePriority::Low,
		[flyout, weakPage = page->get_weak()]() {
			try {
				auto self = weakPage.get();
				if (!self) return;
				auto target = self->ProfileMoreButton();
				if (target && target.IsLoaded()) {
					flyout.ShowAt(target);
				}
			} catch (...) {
				// Page or target button may have unloaded before the queued callback ran.
			}
		});
}

void ProfilePage::ProfileRenameMenuItem_Click(IInspectable const& sender, RoutedEventArgs const&) {
	QueueShowProfileAttachedFlyout(sender, get_strong());
}

void ProfilePage::ProfileDeleteMenuItem_Click(IInspectable const& sender, RoutedEventArgs const&) {
	QueueShowProfileAttachedFlyout(sender, get_strong());
}

void ProfilePage::ProfileRenameTextBox_Loaded(IInspectable const& sender, RoutedEventArgs const&) {
	if (auto textBox = sender.try_as<TextBox>()) {
		textBox.Focus(FocusState::Programmatic);
		textBox.SelectAll();
	}
}

}
