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

static void SetWrappedComboBoxItemToolTip(ComboBoxItem const& container, hstring const& text) {
	if (text.empty()) {
		ToolTipService::SetToolTip(container, nullptr);
		return;
	}
	TextBlock textBlock;
	textBlock.Text(text);
	textBlock.TextWrapping(TextWrapping::Wrap);
	textBlock.MaxWidth(328);
	ToolTip tip;
	tip.MaxWidth(360);
	tip.Content(textBlock);
	ToolTipService::SetToolTip(container, tip);
}

struct ComboComparisonEntry {
	std::wstring title;
	std::wstring description;
	bool isSelected = false;
};

static std::wstring ExtractComboItemLabel(IInspectable const& item) {
	if (!item) return {};
	if (auto str = item.try_as<hstring>()) {
		return std::wstring(*str);
	}
	if (auto comboItem = item.try_as<ComboBoxItem>()) {
		if (auto str = comboItem.Content().try_as<hstring>()) {
			return std::wstring(*str);
		}
	}
	return {};
}

static std::wstring ExtractElementToolTipText(DependencyObject const& elem) {
	if (!elem) return {};
	const IInspectable raw = ToolTipService::GetToolTip(elem);
	if (!raw) return {};
	if (auto str = raw.try_as<hstring>()) {
		return std::wstring(*str);
	}
	if (auto tip = raw.try_as<ToolTip>()) {
		const IInspectable content = tip.Content();
		if (auto str = content.try_as<hstring>()) {
			return std::wstring(*str);
		}
		if (auto tb = content.try_as<TextBlock>()) {
			return std::wstring(tb.Text());
		}
	}
	return {};
}

static const wchar_t* CaptureMethodTipKey(std::wstring_view label) noexcept {
	if (label == L"Graphics Capture") return L"Profile_CaptureMethod_GraphicsCapture_Tip";
	if (label == L"Desktop Duplication") return L"Profile_CaptureMethod_DesktopDuplication_Tip";
	if (label == L"GDI") return L"Profile_CaptureMethod_GDI_Tip";
	if (label == L"DwmSharedSurface") return L"Profile_CaptureMethod_DwmSharedSurface_Tip";
	return nullptr;
}

static Windows::UI::Color ResolveComparisonAccentColor(ElementTheme theme) noexcept {
	const bool isLight = theme == ElementTheme::Light;
	try {
		Windows::UI::ViewManagement::UISettings uiSettings;
		return uiSettings.GetColorValue(
			isLight
				? Windows::UI::ViewManagement::UIColorType::AccentDark1
				: Windows::UI::ViewManagement::UIColorType::AccentLight2);
	} catch (...) {
		return isLight
			? Windows::UI::Color{ 255, 0, 103, 192 }
			: Windows::UI::Color{ 255, 76, 194, 255 };
	}
}

static StackPanel BuildComparisonToolTipContent(
	std::span<const ComboComparisonEntry> entries,
	ElementTheme theme) {
	StackPanel root;
	root.Spacing(7);
	root.MaxWidth(388);

	const SolidColorBrush accentBrush(ResolveComparisonAccentColor(theme));

	for (const auto& entry : entries) {
		if (entry.title.empty() && entry.description.empty()) continue;

		StackPanel itemPanel;
		itemPanel.Spacing(2);

		if (entry.isSelected) {
			Grid headerGrid;
			ColumnDefinition dotCol;
			dotCol.Width(GridLengthHelper::Auto());
			ColumnDefinition titleCol;
			titleCol.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
			headerGrid.ColumnDefinitions().Append(dotCol);
			headerGrid.ColumnDefinitions().Append(titleCol);

			Shapes::Ellipse dot;
			dot.Width(6);
			dot.Height(6);
			dot.Fill(accentBrush);
			dot.VerticalAlignment(VerticalAlignment::Center);
			dot.Margin(Thickness{ 0, 1, 6, 0 });
			Grid::SetColumn(dot, 0);
			headerGrid.Children().Append(dot);

			TextBlock titleBlock;
			titleBlock.Text(entry.title);
			titleBlock.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
			titleBlock.TextWrapping(TextWrapping::Wrap);
			titleBlock.MaxWidth(374);
			Grid::SetColumn(titleBlock, 1);
			headerGrid.Children().Append(titleBlock);

			itemPanel.Children().Append(headerGrid);
		} else {
			TextBlock titleBlock;
			titleBlock.Text(entry.title);
			titleBlock.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
			titleBlock.Opacity(0.92);
			titleBlock.TextWrapping(TextWrapping::Wrap);
			titleBlock.MaxWidth(388);
			itemPanel.Children().Append(titleBlock);
		}

		if (!entry.description.empty()) {
			TextBlock descBlock;
			descBlock.Text(entry.description);
			descBlock.FontSize(12);
			descBlock.Opacity(0.78);
			descBlock.TextWrapping(TextWrapping::Wrap);
			descBlock.MaxWidth(entry.isSelected ? 374.0 : 388.0);
			if (entry.isSelected) {
				descBlock.Margin(Thickness{ 12, 0, 0, 0 });
			}
			itemPanel.Children().Append(descBlock);
		}

		root.Children().Append(itemPanel);
	}

	return root;
}

void ProfilePage::_RefreshComboBoxComparisonToolTip(ComboBox const& combo, bool forceRebuild) {
	if (!combo) return;
	const uint32_t count = combo.Items().Size();
	if (count == 0) return;

	const int32_t selectedIdx = combo.SelectedIndex();
	const ElementTheme theme = ActualTheme();
	const uintptr_t key = reinterpret_cast<uintptr_t>(get_abi(combo));
	auto existingTip = ToolTipService::GetToolTip(combo).try_as<ToolTip>();

	if (!forceRebuild && existingTip) {
		if (const auto it = _comboTipStates.find(key); it != _comboTipStates.end()) {
			if (it->second.selectedIndex == selectedIdx &&
				it->second.itemCount == count &&
				it->second.theme == theme) {
				return;
			}
		}
	}

	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	std::vector<ComboComparisonEntry> entries;

	if (combo == CaptureMethodComboBox()) {
		entries.reserve(count);
		for (uint32_t i = 0; i < count; ++i) {
			std::wstring label = ExtractComboItemLabel(combo.Items().GetAt(i));
			const wchar_t* tipKey = CaptureMethodTipKey(label);
			if (!tipKey) continue;
			entries.push_back({
				std::move(label),
				std::wstring(loader.GetString(tipKey)),
				static_cast<int32_t>(i) == selectedIdx
			});
		}
	} else if (combo == MultimonitorComboBox()) {
		const std::wstring unavailableSuffix = fmt::format(
			L" ({})", loader.GetString(L"Profile_General_Multimonitor_Unavailable").c_str());
		static constexpr const wchar_t* FIXED_KEYS[3] = {
			L"Profile_Multimonitor_Closest_Tip",
			L"Profile_Multimonitor_Intersected_Tip",
			L"Profile_Multimonitor_All_Tip"
		};
		const uint32_t fixedCount = std::min<uint32_t>(count, 3u);
		for (uint32_t i = 0; i < fixedCount; ++i) {
			entries.push_back({
				ExtractComboItemLabel(combo.Items().GetAt(i)),
				std::wstring(loader.GetString(FIXED_KEYS[i])),
				static_cast<int32_t>(i) == selectedIdx
			});
		}
		if (count > 3) {
			if (selectedIdx >= 3 && static_cast<uint32_t>(selectedIdx) < count) {
				std::wstring label = ExtractComboItemLabel(combo.Items().GetAt(static_cast<uint32_t>(selectedIdx)));
				const bool isUnavailable = std::wstring_view(label).ends_with(unavailableSuffix);
				entries.push_back({
					std::move(label),
					std::wstring(loader.GetString(
						isUnavailable ? L"Profile_Multimonitor_Unavailable_Tip" : L"Profile_Multimonitor_Specific_Tip")),
					true
				});
			} else {
				entries.push_back({
					std::wstring(loader.GetString(L"Profile_Multimonitor_Specific_GroupTitle")),
					std::wstring(loader.GetString(L"Profile_Multimonitor_Specific_Tip")),
					false
				});
			}
		}
	} else if (combo == GraphicsCardComboBox()) {
		const std::wstring noneLabel(loader.GetString(L"Profile_General_GraphicsCard_None"));
		const std::wstring autoLabel(loader.GetString(L"Profile_General_GraphicsCard_Auto"));
		const std::wstring unavailableLabel(loader.GetString(L"Profile_General_GraphicsCard_Unavailable"));
		const std::wstring firstLabel = ExtractComboItemLabel(combo.Items().GetAt(0));
		if (count == 1 && firstLabel == noneLabel) {
			entries.push_back({
				firstLabel,
				std::wstring(loader.GetString(L"Profile_GraphicsCard_None_Tip")),
				true
			});
		} else {
			if (firstLabel == autoLabel) {
				entries.push_back({
					firstLabel,
					std::wstring(loader.GetString(L"Profile_GraphicsCard_Auto_Tip")),
					selectedIdx == 0
				});
			}
			if (count > 1) {
				if (selectedIdx >= 1 && static_cast<uint32_t>(selectedIdx) < count) {
					std::wstring label = ExtractComboItemLabel(combo.Items().GetAt(static_cast<uint32_t>(selectedIdx)));
					const wchar_t* tipKey = (label == unavailableLabel)
						? L"Profile_GraphicsCard_Unavailable_Tip"
						: L"Profile_GraphicsCard_Adapter_Tip";
					entries.push_back({
						std::move(label),
						std::wstring(loader.GetString(tipKey)),
						true
					});
				} else {
					entries.push_back({
						std::wstring(loader.GetString(L"Profile_GraphicsCard_Adapter_GroupTitle")),
						std::wstring(loader.GetString(L"Profile_GraphicsCard_Adapter_Tip")),
						false
					});
				}
			}
		}
	} else if (combo == InitialWindowedScaleFactorComboBox()) {
		if (count >= 8) {
			auto appendInlineItem = [&](uint32_t idx) {
				if (auto item = combo.Items().GetAt(idx).try_as<ComboBoxItem>()) {
					entries.push_back({
						ExtractComboItemLabel(item),
						ExtractElementToolTipText(item),
						selectedIdx == static_cast<int32_t>(idx)
					});
				}
			};
			appendInlineItem(0);
			const bool isPreset = selectedIdx >= 1 && selectedIdx <= 6;
			std::wstring presetTitle = isPreset
				? fmt::format(L"{} (1x\u20133x)", ExtractComboItemLabel(combo.Items().GetAt(static_cast<uint32_t>(selectedIdx))))
				: std::wstring(L"1x \u2013 3x");
			entries.push_back({
				std::move(presetTitle),
				std::wstring(loader.GetString(L"Profile_WindowedScale_Preset_Tip")),
				isPreset
			});
			appendInlineItem(7);
		}
	} else if (combo == CursorScalingComboBox()) {
		if (count >= 8) {
			auto appendInlineItem = [&](uint32_t idx) {
				if (auto item = combo.Items().GetAt(idx).try_as<ComboBoxItem>()) {
					entries.push_back({
						ExtractComboItemLabel(item),
						ExtractElementToolTipText(item),
						selectedIdx == static_cast<int32_t>(idx)
					});
				}
			};
			appendInlineItem(2);
			const bool isPreset = (selectedIdx == 0 || selectedIdx == 1 || (selectedIdx >= 3 && selectedIdx <= 5));
			std::wstring presetTitle = isPreset
				? fmt::format(L"{} (0.5x\u20132x)", ExtractComboItemLabel(combo.Items().GetAt(static_cast<uint32_t>(selectedIdx))))
				: std::wstring(L"0.5x \u2013 2x");
			entries.push_back({
				std::move(presetTitle),
				std::wstring(loader.GetString(L"Profile_CursorScale_Preset_Tip")),
				isPreset
			});
			appendInlineItem(6);
			appendInlineItem(7);
		}
	} else if (combo == DestAlignmentComboBox()) {
		if (count >= 9) {
			if (auto centerItem = combo.Items().GetAt(4).try_as<ComboBoxItem>()) {
				entries.push_back({
					ExtractComboItemLabel(centerItem),
					ExtractElementToolTipText(centerItem),
					selectedIdx == 4
				});
			}
			if (selectedIdx >= 0 && selectedIdx < static_cast<int32_t>(count) && selectedIdx != 4) {
				if (auto selItem = combo.Items().GetAt(static_cast<uint32_t>(selectedIdx)).try_as<ComboBoxItem>()) {
					entries.push_back({
						ExtractComboItemLabel(selItem),
						ExtractElementToolTipText(selItem),
						true
					});
				}
			} else {
				entries.push_back({
					std::wstring(loader.GetString(L"Profile_DestAlignment_Edges_GroupTitle")),
					std::wstring(loader.GetString(L"Profile_DestAlignment_Edges_GroupTip")),
					false
				});
			}
		}
	} else {
		entries.reserve(count);
		for (uint32_t i = 0; i < count; ++i) {
			if (auto item = combo.Items().GetAt(i).try_as<ComboBoxItem>()) {
				std::wstring tipText = ExtractElementToolTipText(item);
				if (tipText.empty()) continue;
				entries.push_back({
					ExtractComboItemLabel(item),
					std::move(tipText),
					static_cast<int32_t>(i) == selectedIdx
				});
			}
		}
	}

	if (entries.empty()) return;

	StackPanel content = BuildComparisonToolTipContent(entries, theme);
	if (existingTip) {
		existingTip.MaxWidth(420);
		existingTip.RequestedTheme(theme);
		existingTip.Content(content);
	} else {
		ToolTip tip;
		tip.MaxWidth(420);
		tip.RequestedTheme(theme);
		tip.Content(content);
		ToolTipService::SetToolTip(combo, tip);
	}

	_comboTipStates[key] = ComboTipCacheState{ selectedIdx, count, theme };
}

void ProfilePage::ComboBox_Loaded(IInspectable const& sender, RoutedEventArgs const&) {
	if (const auto combo = sender.try_as<ComboBox>()) {
		_RefreshComboBoxComparisonToolTip(combo, true);
	}
}

void ProfilePage::ComboBox_PointerEntered(IInspectable const& sender, Input::PointerRoutedEventArgs const&) {
	if (const auto combo = sender.try_as<ComboBox>()) {
		if (combo.IsDropDownOpen()) return;
		_RefreshComboBoxComparisonToolTip(combo, false);
		if (auto tip = ToolTipService::GetToolTip(combo).try_as<ToolTip>()) {
			tip.IsEnabled(true);
		}
	}
}

void ProfilePage::ComboBox_DropDownClosed(IInspectable const& sender, IInspectable const&) {
	if (const auto combo = sender.try_as<ComboBox>()) {
		_RefreshComboBoxComparisonToolTip(combo, true);
		if (auto tip = ToolTipService::GetToolTip(combo).try_as<ToolTip>()) {
			tip.IsEnabled(true);
		}
	}
}

void ProfilePage::ComboBox_DropDownOpened(IInspectable const& sender, IInspectable const&) {
	if (const auto combo = sender.try_as<ComboBox>()) {
		if (auto tip = ToolTipService::GetToolTip(combo).try_as<ToolTip>()) {
			tip.IsOpen(false);
			tip.IsEnabled(false);
		}

		const bool isCapture = combo == CaptureMethodComboBox();
		const bool isMultimonitor = !isCapture && combo == MultimonitorComboBox();
		const bool isGraphicsCard = !isCapture && !isMultimonitor && combo == GraphicsCardComboBox();
		const bool isWindowedScale = !isCapture && !isMultimonitor && !isGraphicsCard && combo == InitialWindowedScaleFactorComboBox();
		const bool isCursorScale = !isCapture && !isMultimonitor && !isGraphicsCard && !isWindowedScale && combo == CursorScalingComboBox();

		if (isCapture || isMultimonitor || isGraphicsCard || isWindowedScale || isCursorScale) {
			combo.UpdateLayout();
			const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
			const uint32_t count = combo.Items().Size();

			if (isCapture) {
				for (uint32_t i = 0; i < count; ++i) {
					const auto container = combo.ContainerFromIndex(i).try_as<ComboBoxItem>();
					const auto label = combo.Items().GetAt(i).try_as<hstring>();
					if (!container || !label) continue;
					if (const wchar_t* key = CaptureMethodTipKey(*label)) {
						SetWrappedComboBoxItemToolTip(container, loader.GetString(key));
					}
				}
			} else if (isMultimonitor) {
				const std::wstring unavailableSuffix = fmt::format(
					L" ({})", loader.GetString(L"Profile_General_Multimonitor_Unavailable").c_str());
				for (uint32_t i = 0; i < count; ++i) {
					const auto container = combo.ContainerFromIndex(i).try_as<ComboBoxItem>();
					if (!container) continue;
					const wchar_t* key = nullptr;
					if (i == 0) key = L"Profile_Multimonitor_Closest_Tip";
					else if (i == 1) key = L"Profile_Multimonitor_Intersected_Tip";
					else if (i == 2) key = L"Profile_Multimonitor_All_Tip";
					else {
						const auto label = combo.Items().GetAt(i).try_as<hstring>();
						const bool isUnavailable = label && std::wstring_view(*label).ends_with(unavailableSuffix);
						key = isUnavailable ? L"Profile_Multimonitor_Unavailable_Tip" : L"Profile_Multimonitor_Specific_Tip";
					}
					SetWrappedComboBoxItemToolTip(container, loader.GetString(key));
				}
			} else if (isGraphicsCard) {
				const hstring noneLabel = loader.GetString(L"Profile_General_GraphicsCard_None");
				const hstring autoLabel = loader.GetString(L"Profile_General_GraphicsCard_Auto");
				const hstring unavailableLabel = loader.GetString(L"Profile_General_GraphicsCard_Unavailable");
				for (uint32_t i = 0; i < count; ++i) {
					const auto container = combo.ContainerFromIndex(i).try_as<ComboBoxItem>();
					const auto label = combo.Items().GetAt(i).try_as<hstring>();
					if (!container || !label) continue;
					const wchar_t* key = L"Profile_GraphicsCard_Adapter_Tip";
					if (*label == noneLabel) key = L"Profile_GraphicsCard_None_Tip";
					else if (i == 0 && *label == autoLabel) key = L"Profile_GraphicsCard_Auto_Tip";
					else if (*label == unavailableLabel) key = L"Profile_GraphicsCard_Unavailable_Tip";
					SetWrappedComboBoxItemToolTip(container, loader.GetString(key));
				}
			} else if (isWindowedScale || isCursorScale) {
				const hstring presetTip = loader.GetString(
					isWindowedScale ? L"Profile_WindowedScale_Preset_Tip" : L"Profile_CursorScale_Preset_Tip");
				for (uint32_t i = 0; i < count; ++i) {
					if (!combo.Items().GetAt(i).try_as<hstring>()) continue;
					if (const auto container = combo.ContainerFromIndex(i).try_as<ComboBoxItem>()) {
						SetWrappedComboBoxItemToolTip(container, presetTip);
					}
				}
			}
		}
	}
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

	const auto loader = ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const int selectedIdx = _viewModel->ScalingMode();
	const hstring emptyText = loader.GetString(L"Profile_General_ScalingMode_Empty");
	const auto& modes = AppSettings::Get().ScalingModes();

	std::vector<ScalingModePickerEntry> entries;
	entries.reserve(modes.size() + 1);
	entries.push_back({ loader.GetString(L"Profile_General_ScalingMode_None"), hstring{} });
	for (const auto& mode : modes) {
		const std::wstring chain = FormatScalingModeEffects(mode.effects);
		entries.push_back({ hstring(mode.name), chain.empty() ? emptyText : hstring(chain) });
	}

	PopulateScalingModePickerList(listView, entries, selectedIdx);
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
