#include "pch.h"
#include "ScalingModesPage.h"
#include "EffectCatalog.h"
#include "EffectHelper.h"
#include "EffectsService.h"
#include "EffectPickerLayout.h"
#include "ScalingModeEffectItem.h"
#include "HdrEffectCapability.h"
#include "App.h"
#include "CommonSharedConstants.h"
#include "MainWindow.h"
#include "XamlHelper.h"
#include <shellscalingapi.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.h>
using namespace ::Magpie;
using namespace winrt;
using namespace Windows::UI::Xaml::Controls::Primitives;
using namespace Windows::UI::Xaml::Input;
using Windows::UI::Xaml::Automation::AutomationProperties;
namespace winrt::Magpie::implementation {
namespace {
template <typename T>
T TryLookupAppResource(const FrameworkElement& element, std::wstring_view key) {
	const auto boxed = box_value(hstring(key));
	if (const auto local = element.Resources().TryLookup(boxed)) {
		if (auto typed = local.try_as<T>()) return typed;
	}
	if (const auto app = Application::Current()) {
		if (const auto global = app.Resources().TryLookup(boxed)) {
			if (auto typed = global.try_as<T>()) return typed;
		}
	}
	return nullptr;
}
Brush GetPickerSelectedBrush(const FrameworkElement& element) {
	if (auto brush = TryLookupAppResource<Brush>(element, L"SubtleFillColorSecondaryBrush")) {
		return brush;
	}
	return Windows::UI::Xaml::Media::SolidColorBrush(Windows::UI::Color{ 24, 128, 128, 128 });
}
std::wstring PickerString(std::wstring_view key) {
	try {
		return std::wstring(ResourceLoader::GetForCurrentView(CommonSharedConstants::APP_RESOURCE_MAP_ID)
			.GetString(hstring(key)));
	} catch (...) {
		return {};
	}
}
std::wstring PickerEffectCount(std::wstring_view name, size_t count) {
	return std::wstring(name) + PickerString(L"EffectPicker_NameSeparator") +
		std::to_wstring(count) + PickerString(L"EffectPicker_EffectCountSuffix");
}
TextBlock PickerText(std::wstring_view text, double size = 13, bool singleLine = false) {
	TextBlock block;
	block.Text(text);
	block.FontSize(size);
	block.TextWrapping(singleLine ? TextWrapping::NoWrap : TextWrapping::Wrap);
	if (singleLine) {
		block.MaxLines(1);
		block.TextTrimming(TextTrimming::CharacterEllipsis);
	}
	return block;
}
enum class PickerBadgeTone {
	Gold,
	Blue,
	Green,
	SoftGreen,
	Teal,
	Neutral
};
Border MakePickerBadge(ResourceDictionary const& resources, std::wstring_view text, PickerBadgeTone tone) {
	const wchar_t* borderKey = L"EffectPickerBadgeNeutralBorderStyle";
	const wchar_t* textKey = L"EffectPickerBadgeNeutralTextStyle";
	switch (tone) {
	case PickerBadgeTone::Gold:
		borderKey = L"EffectPickerBadgeGoldBorderStyle";
		textKey = L"EffectPickerBadgeGoldTextStyle";
		break;
	case PickerBadgeTone::Blue:
		borderKey = L"EffectPickerBadgeBlueBorderStyle";
		textKey = L"EffectPickerBadgeBlueTextStyle";
		break;
	case PickerBadgeTone::Green:
		borderKey = L"EffectPickerBadgeGreenBorderStyle";
		textKey = L"EffectPickerBadgeGreenTextStyle";
		break;
	case PickerBadgeTone::SoftGreen:
		borderKey = L"EffectPickerBadgeSoftGreenBorderStyle";
		textKey = L"EffectPickerBadgeSoftGreenTextStyle";
		break;
	case PickerBadgeTone::Teal:
		borderKey = L"EffectPickerBadgeTealBorderStyle";
		textKey = L"EffectPickerBadgeTealTextStyle";
		break;
	default:
		break;
	}
	Border badge;
	if (auto styleObj = resources.TryLookup(box_value(borderKey))) {
		badge.Style(styleObj.as<Windows::UI::Xaml::Style>());
	} else {
		badge.CornerRadius({4, 4, 4, 4});
		badge.Padding({6, 1, 6, 2});
		badge.VerticalAlignment(VerticalAlignment::Center);
	}
	TextBlock label;
	label.Text(text);
	if (auto styleObj = resources.TryLookup(box_value(textKey))) {
		label.Style(styleObj.as<Windows::UI::Xaml::Style>());
	} else {
		label.FontSize(10);
		label.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
	}
	badge.Child(label);
	return badge;
}
bool NeedsNvidiaRtxBadge(std::wstring_view id) noexcept {
	return id.starts_with(L"DLSS") || id.starts_with(L"NvidiaVFX\\") || id.starts_with(L"RTXVideo\\");
}
ScrollViewer PickerScroll(UIElement const &content) {
	ScrollViewer scroll;
	scroll.Content(content);
	scroll.HorizontalScrollMode(ScrollMode::Disabled);
	scroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
	scroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
	scroll.ZoomMode(ZoomMode::Disabled);
	scroll.IsTabStop(false);
	return scroll;
}
void Row(Grid const &grid, double height, GridUnitType type) {
	RowDefinition row;
	row.Height({height, type});
	grid.RowDefinitions().Append(row);
}
void Column(Grid const &grid, double width, GridUnitType type) {
	ColumnDefinition column;
	column.Width({width, type});
	grid.ColumnDefinitions().Append(column);
}
} // namespace
Button ScalingModesPage::_EffectPickerButton(UIElement const& content) {
	Button button;
	button.Style(Resources().Lookup(box_value(L"EffectPickerButtonStyle")).as<Windows::UI::Xaml::Style>());
	button.Content(content);
	return button;
}
void ScalingModesPage::_SizeEffectPicker(Button const& anchor) {
	const auto& window = App::Get().MainWindow();
	const auto center = anchor.TransformToVisual(XamlRoot().Content()).TransformPoint(
		{float(anchor.ActualWidth() / 2), float(anchor.ActualHeight() / 2)});
	const auto monitor = MonitorFromPoint(window.XamlRootPointToScreen(center), MONITOR_DEFAULTTONEAREST);
	MONITORINFO info{sizeof(info)};
	check_bool(GetMonitorInfo(monitor, &info));
	UINT dpiX = window.CurrentDpi(), dpiY = dpiX;
	GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
	// Windowed XAML popups still use their owning XamlRoot's rasterization scale.
	// The greater scale also bounds the first show across a mixed-DPI seam.
	const double scale = std::max(dpiX / 96.0, XamlRoot().RasterizationScale());
	const auto size = EffectPickerSize(info.rcWork.right - info.rcWork.left,
		info.rcWork.bottom - info.rcWork.top, scale);
	_pickerRoot.Width(size.Width); _pickerRoot.Height(size.Height);
	_pickerRoot.ColumnDefinitions().GetAt(0).Width({std::min(size.Width * 0.4,
		size.Width < 560 ? 160.0 : 220.0), GridUnitType::Pixel});
	_pickerRoot.RowDefinitions().GetAt(1).Height({EffectPickerDetailHeight(size.Height), GridUnitType::Pixel});
}
void ScalingModesPage::_BuildEffectPicker() {
	_pickerRows.clear();
	_pickerEntries.clear();
	_pickerCategories.clear();
	_pickerLetters.clear();
	const auto weak = get_weak();
	const auto &catalog = EffectCatalog::Get();
	for (const auto &effect : EffectsService::Get().Effects()) {
		if (RTXVideoStrength(effect.name) >= 0 || effect.name == L"RTXVideo\\RTXVideo_Denoise")
			continue;
		EffectPickerEntry entry;
		if (const auto metadata = catalog.Find(effect.name))
			entry = *metadata;
		else {
			entry.id = effect.name;
			entry.name = EffectHelper::GetDisplayName(effect.name);
			entry.category = L"custom";
			entry.summary = PickerString(L"EffectPicker_CustomSummary");
			entry.details = PickerString(L"EffectPicker_CustomDetails");
			entry.searchText = NormalizeEffectSearch(effect.name);
		}
		_pickerEntries.push_back(std::move(entry));
	}
	auto layout = MakeEffectPickerLayout();
	_pickerRoot = layout.root;
	_pickerCategoryPane = layout.categories;
	_pickerListPane = layout.list;
	_pickerDetailPane = layout.details;

	Grid detailRoot;
	Row(detailRoot, 1, GridUnitType::Star);
	Row(detailRoot, 1, GridUnitType::Auto);

	_pickerDetailContent = StackPanel();
	_pickerDetailContent.Spacing(6);
	_pickerDetailTitle = PickerText(PickerString(L"EffectPicker_GettingStarted"), 15);
	_pickerDetailTitle.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
	_pickerDetails = PickerText(PickerString(L"EffectPicker_GettingStartedDescription"), 12);
	_pickerDetails.IsTextSelectionEnabled(true);
	_pickerDetailContent.Children().Append(_pickerDetailTitle);
	_pickerDetailContent.Children().Append(_pickerDetails);
	_pickerDetailScroll = PickerScroll(_pickerDetailContent);
	_pickerDetailArea = Grid();
	Row(_pickerDetailArea, 1, GridUnitType::Star);
	Row(_pickerDetailArea, 1, GridUnitType::Auto);
	_pickerDetailArea.Children().Append(_pickerDetailScroll);
	_pickerDetailHint = PickerText(PickerString(L"EffectPicker_DetailScrollHint"), 10, true);
	_pickerDetailHint.HorizontalAlignment(HorizontalAlignment::Right);
	_pickerDetailHint.Margin({0, 4, 0, 0});
	_pickerDetailHint.Opacity(0.7);
	_pickerDetailHint.IsHitTestVisible(false);
	_pickerDetailHint.Visibility(Visibility::Collapsed);
	Grid::SetRow(_pickerDetailHint, 1);
	_pickerDetailArea.Children().Append(_pickerDetailHint);
	detailRoot.Children().Append(_pickerDetailArea);

	Grid detailFooter;
	detailFooter.Margin({0, 8, 0, 0});
	Column(detailFooter, 1, GridUnitType::Auto);
	Column(detailFooter, 1, GridUnitType::Star);
	Column(detailFooter, 1, GridUnitType::Auto);

	_pickerKeepOpen = CheckBox();
	_pickerKeepOpen.MinWidth(0);
	_pickerKeepOpen.Content(box_value(PickerString(L"EffectPicker_KeepOpen")));
	_pickerKeepOpen.VerticalAlignment(VerticalAlignment::Center);
	detailFooter.Children().Append(_pickerKeepOpen);

	_pickerAddStatus = PickerText(L"", 11, true);
	_pickerAddStatus.Opacity(0.8);
	_pickerAddStatus.Margin({12, 0, 12, 0});
	_pickerAddStatus.VerticalAlignment(VerticalAlignment::Center);
	_pickerAddStatus.HorizontalAlignment(HorizontalAlignment::Right);
	Grid::SetColumn(_pickerAddStatus, 1);
	detailFooter.Children().Append(_pickerAddStatus);

	_pickerAddButton = Button();
	if (auto accentStyle = TryLookupAppResource<Windows::UI::Xaml::Style>(*this, L"AccentButtonStyle")) {
		_pickerAddButton.Style(accentStyle);
	}
	_pickerAddButton.Content(box_value(PickerString(L"EffectPicker_AddButton")));
	_pickerAddButton.MinWidth(84);
	_pickerAddButton.IsEnabled(false);
	_pickerAddButton.Click([weak](auto const&, auto const&) {
		if (auto page = weak.get(); page && !page->_pickerSelectedEffectId.empty()) {
			page->_AddPickedEffect(page->_pickerSelectedEffectId);
		}
	});
	Grid::SetColumn(_pickerAddButton, 2);
	detailFooter.Children().Append(_pickerAddButton);

	Grid::SetRow(detailFooter, 1);
	detailRoot.Children().Append(detailFooter);
	_pickerDetailPane.Child(detailRoot);

	for (const FrameworkElement element : {FrameworkElement(_pickerDetailArea), FrameworkElement(_pickerDetailContent)}) {
		element.SizeChanged([weak](auto const&, auto const&) {
			if (auto page = weak.get()) page->_QueueEffectPickerDetailsHint();
		});
	}
	// Receive the wheel even when a nested ScrollViewer has handled its normal
	// input. Ctrl is reserved for details; all picker ScrollViewers disable zoom.
	_pickerRoot.AddHandler(UIElement::PointerWheelChangedEvent(),
		box_value(PointerEventHandler{get_weak(), &ScalingModesPage::_EffectPickerPointerWheelChanged}), true);
	StackPanel categories;
	// Spacing belongs to visible row containers, including collapsed categories.
	auto addCategory = [&](std::wstring name, std::wstring category, std::wstring subcategory,
						   std::wstring description, int parent, bool hasChildren) {
		const size_t index = _pickerCategories.size();
		PickerCategoryRow row;
		row.name = name;
		row.category = category;
		row.subcategory = subcategory;
		row.description = description;
		row.parent = parent;
		row.hasChildren = hasChildren;

		Grid rowContent;
		Column(rowContent, hasChildren ? 28 : 14, GridUnitType::Pixel);
		Column(rowContent, 1, GridUnitType::Star);

		if (hasChildren) {
			row.toggleButton = _EffectPickerButton(nullptr);
			row.toggleButton.Padding({6, 8, 6, 8});
			row.toggleButton.HorizontalAlignment(HorizontalAlignment::Stretch);
			row.toggleButton.VerticalAlignment(VerticalAlignment::Stretch);
			row.icon = MakeEffectPickerToggleIcon(row.toggleButton);
			row.toggleButton.Content(row.icon.root);
			AutomationProperties::SetName(row.toggleButton, name);
			row.toggleButton.Click([weak, index](auto const&, auto const&) {
				if (auto page = weak.get()) {
					page->_SetEffectCategoryExpanded(index, !page->_pickerCategories[index].expanded);
				}
			});
			rowContent.Children().Append(row.toggleButton);
		}

		row.button = _EffectPickerButton(nullptr);
		row.button.Padding({4, 8, 6, 8});
		Grid label;
		Column(label, 1, GridUnitType::Star);
		Column(label, 1, GridUnitType::Auto);
		label.Children().Append(PickerText(name, 12, true));
		const auto count = std::ranges::count_if(_pickerEntries, [&](const auto &effect) {
			return MatchesEffectCategory(effect, category, subcategory);
		});
		auto number = PickerText(std::to_wstring(count), 10);
		number.Opacity(0.65);
		number.Margin({5, 0, 0, 0});
		number.VerticalAlignment(VerticalAlignment::Center);
		Grid::SetColumn(number, 1);
		label.Children().Append(number);
		row.button.Content(label);
		Grid::SetColumn(row.button, 1);
		rowContent.Children().Append(row.button);

		AutomationProperties::SetName(row.button, PickerEffectCount(name, count));
		AutomationProperties::SetHelpText(row.button, description);
		row.button.Click([weak, index](auto const &, auto const &) {
			if (auto page = weak.get()) {
				const auto &item = page->_pickerCategories[index];
				if (item.hasChildren && !item.expanded) {
					page->_SetEffectCategoryExpanded(index, true);
				}
				page->_ChooseEffectCategory(item.category, item.subcategory, item.description);
			}
		});
		auto show = [weak, index](auto const &, auto const &) {
			if (auto page = weak.get()) {
				const auto &item = page->_pickerCategories[index];
				page->_SetEffectPickerDetails(item.name, item.description);
			}
		};
		row.button.GotFocus(show);
		row.button.KeyDown([weak, index](auto const &, KeyRoutedEventArgs const &args) {
			const auto page = weak.get();
			if (!page)
				return;
			auto &rows = page->_pickerCategories;
			auto &item = rows[index];
			const auto key = args.Key();
			if (key == VirtualKey::Right && item.hasChildren) {
				if (!item.expanded)
					page->_SetEffectCategoryExpanded(index, true);
				else if (index + 1 < rows.size())
					rows[index + 1].button.Focus(FocusState::Keyboard);
				args.Handled(true);
			} else if (key == VirtualKey::Left) {
				if (item.hasChildren && item.expanded)
					page->_SetEffectCategoryExpanded(index, false);
				else if (item.parent >= 0)
					rows[item.parent].button.Focus(FocusState::Keyboard);
				args.Handled(true);
			} else if (key == VirtualKey::Down || key == VirtualKey::Up) {
				const int step = key == VirtualKey::Down ? 1 : -1;
				for (int i = int(index) + step; i >= 0 && i < int(rows.size()); i += step)
					if (rows[i].container.Visibility() == Visibility::Visible) {
						rows[i].button.Focus(FocusState::Keyboard);
						break;
					}
				args.Handled(true);
			}
		});
		Grid rowLayout;
		rowLayout.Children().Append(rowContent);
		row.container = Border();
		row.container.Style(Resources().Lookup(box_value(L"EffectPickerCategoryStyle")).as<Windows::UI::Xaml::Style>());
		SetEffectPickerRowMargin(row.container);
		row.selectionMark = Resources().Lookup(box_value(L"EffectPickerSelectionMark")).as<DataTemplate>().LoadContent().as<FrameworkElement>();
		row.selectionMark.IsHitTestVisible(false);
		rowLayout.Children().Append(row.selectionMark);
		row.container.Child(rowLayout);
		if (parent >= 0) {
			SetEffectPickerRowMargin(row.container, 13);
			row.container.BorderThickness({1, 0, 0, 0});
			row.container.Visibility(Visibility::Collapsed);
		}
		categories.Children().Append(row.container);
		_pickerCategories.push_back(std::move(row));
	};
	auto addDivider = [&]() {
		Border divider;
		divider.Height(1);
		divider.Margin({8, 4, 8, 4});
		if (auto brush = TryLookupAppResource<Brush>(*this, L"DividerStrokeColorDefaultBrush")) {
			divider.Background(brush);
		} else {
			divider.Background(Windows::UI::Xaml::Media::SolidColorBrush(Windows::UI::Color{32, 128, 128, 128}));
		}
		categories.Children().Append(divider);
	};
	addCategory(PickerString(L"EffectPicker_GettingStarted"), L"first_try", L"",
		PickerString(L"EffectPicker_GettingStartedDescription"), -1,
				false);
	addCategory(PickerString(L"EffectPicker_Advanced"), L"advanced", L"",
		PickerString(L"EffectPicker_AdvancedDescription"), -1, false);
	addCategory(PickerString(L"EffectPicker_All"), L"", L"",
		PickerString(L"EffectPicker_AllDescription"), -1, false);
	addDivider();
	for (const auto &category : catalog.Categories()) {
		const int parent = int(_pickerCategories.size());
		addCategory(category.name, category.id, L"", category.description, -1,
					!category.subcategories.empty());
		for (const auto &[name, description] : category.subcategories)
			addCategory(name, category.id, name, description, parent, false);
	}
	addDivider();
	addCategory(PickerString(L"EffectPicker_CustomCategory"), L"custom", L"",
		PickerString(L"EffectPicker_CustomCategoryDescription"), -1, false);
	_pickerCategoryScroll = PickerScroll(categories);
	_pickerCategoryPane.Child(_pickerCategoryScroll);
	Grid right;
	Row(right, 1, GridUnitType::Auto);
	Row(right, 1, GridUnitType::Auto);
	Row(right, 1, GridUnitType::Star);
	_pickerListPane.Child(right);
	_pickerSearch = TextBox();
	_pickerSearch.FontSize(13);
	_pickerSearch.ContextFlyout(winrt::Magpie::TextMenuFlyout());
	_pickerSearch.PlaceholderText(PickerString(L"EffectPicker_SearchPlaceholder"));
	AutomationProperties::SetName(_pickerSearch, PickerString(L"EffectPicker_SearchAutomationName"));
	right.Children().Append(_pickerSearch);
	_pickerCount = PickerText(L"", 11);
	_pickerCount.Margin({2, 7, 0, 7});
	_pickerCount.Opacity(0.7);
	Grid::SetRow(_pickerCount, 1);
	right.Children().Append(_pickerCount);
	Grid resultsArea;
	Column(resultsArea, 1, GridUnitType::Star);
	Column(resultsArea, 1, GridUnitType::Auto);
	Grid::SetRow(resultsArea, 2);
	right.Children().Append(resultsArea);
	_pickerResults = StackPanel();
	_pickerListScroll = PickerScroll(_pickerResults);
	resultsArea.Children().Append(_pickerListScroll);
	Grid letters;
	letters.VerticalAlignment(VerticalAlignment::Top);
	Column(letters, 18, GridUnitType::Pixel);
	const auto letterStyle = Resources().Lookup(box_value(L"EffectPickerLetterButtonStyle"))
		.as<Windows::UI::Xaml::Style>();
	for (int i = 0; i < 27; ++i) {
		Row(letters, 18, GridUnitType::Pixel);
		const std::wstring name(1, i == 26 ? L'#' : wchar_t(L'A' + i));
		Button button;
		button.Style(letterStyle);
		button.Content(box_value(name));
		AutomationProperties::SetName(button, PickerString(L"EffectPicker_JumpTo") + name);
		button.Click([weak, i](auto const&, auto const&) {
			if (auto page = weak.get()) page->_JumpEffectPickerLetter(i);
		});
		button.KeyDown([weak, i](auto const&, KeyRoutedEventArgs const& args) {
			const auto page = weak.get();
			if (!page) return;
			const auto key = args.Key();
			const int step = key == VirtualKey::Down ? 1 : key == VirtualKey::Up ? -1 : 0;
			if (!step) return;
			for (int next = i + step; next >= 0 && next < 27; next += step) {
				if (page->_pickerLetters[next].IsEnabled()) {
					page->_pickerLetters[next].Focus(FocusState::Keyboard);
					break;
				}
			}
			args.Handled(true);
		});
		Grid::SetRow(button, i);
		letters.Children().Append(button);
		_pickerLetters.push_back(button);
	}
	// Keep one column even on a constrained monitor: scroll the narrow index
	// instead of changing its reading order or opening a second letter panel.
	_pickerIndexScroll = PickerScroll(letters);
	_pickerIndexScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
	_pickerIndexScroll.Margin({6, 0, 0, 0});
	Grid::SetColumn(_pickerIndexScroll, 1);
	AutomationProperties::SetName(_pickerIndexScroll, PickerString(L"EffectPicker_AlphabetIndexAutomationName"));
	resultsArea.Children().Append(_pickerIndexScroll);

	if (!_pickerSearchTimer) {
		_pickerSearchTimer = App::Get().Dispatcher().CreateTimer();
		_pickerSearchTimer.Interval(std::chrono::milliseconds(100));
		_pickerSearchTimer.IsRepeating(false);
		_pickerSearchTimer.Tick([weak](auto const&, auto const&) {
			if (const auto page = weak.get()) {
				page->_RefreshEffectPicker();
			}
		});
	}
	_pickerSearch.TextChanged([weak](auto const &, auto const &) {
		if (const auto page = weak.get(); page && !page->_pickerChangingCategory) {
			if (page->_pickerSearchTimer) {
				page->_pickerSearchTimer.Stop();
				page->_pickerSearchTimer.Start();
			} else {
				page->_RefreshEffectPicker();
			}
		}
	});
	_pickerSearch.KeyDown([weak](auto const&, KeyRoutedEventArgs const& args) {
		const auto page = weak.get();
		if (!page) return;
		const auto key = args.Key();
		if (key == VirtualKey::Down) {
			if (!page->_pickerRows.empty()) {
				page->_pickerRows.front().button.Focus(FocusState::Keyboard);
				args.Handled(true);
			}
		} else if (key == VirtualKey::Enter) {
			if (page->_pickerSearchTimer && page->_pickerSearchTimer.IsRunning()) {
				page->_pickerSearchTimer.Stop();
				page->_RefreshEffectPicker();
			}
			for (const auto& row : page->_pickerRows) {
				if (!row.entry.IsFamily()) {
					page->_AddPickedEffect(row.entry.effectId);
					args.Handled(true);
					return;
				}
			}
			if (!page->_pickerRows.empty() && page->_pickerRows.front().entry.IsFamily()) {
				page->_ToggleEffectFamily(page->_pickerRows.front().entry.key);
				args.Handled(true);
			}
		} else if (key == VirtualKey::Escape && !page->_pickerSearch.Text().empty()) {
			page->_pickerSearch.Text(L"");
			args.Handled(true);
		}
	});
	_pickerCategoryPane.Style(Resources().Lookup(box_value(L"EffectPickerCategoryPaneStyle")).as<Windows::UI::Xaml::Style>());
	_pickerListPane.Style(Resources().Lookup(box_value(L"EffectPickerPaneStyle")).as<Windows::UI::Xaml::Style>());
	_pickerDetailPane.Style(Resources().Lookup(box_value(L"EffectPickerDetailPaneStyle")).as<Windows::UI::Xaml::Style>());
	_UpdateEffectPickerColors();
	_effectPicker = Flyout();
	_effectPicker.ShouldConstrainToRootBounds(false);
	_effectPicker.Content(_pickerRoot);
	_effectPicker.FlyoutPresenterStyle(Resources().Lookup(box_value(L"EffectPickerPresenterStyle")).as<Windows::UI::Xaml::Style>());
	_effectPicker.Opened([weak](auto const &, auto const &) {
		if (auto page = weak.get()) {
			if (page->_pickerAddStatus) page->_pickerAddStatus.Text(L"");
			page->_pickerSearch.Focus(FocusState::Programmatic);
			page->_QueueEffectPickerDetailsHint();
		}
	});
	_effectPicker.Closed([weak](auto const &, auto const &) {
		if (auto page = weak.get()) {
			if (page->_pickerSearchTimer) page->_pickerSearchTimer.Stop();
			page->_pickerMode = nullptr;
			page->_pickerSelectedKey.clear();
			page->_pickerSelectedEffectId.clear();
		}
	});
}
void ScalingModesPage::_SetEffectCategoryExpanded(size_t index, bool expanded) {
	if (index >= _pickerCategories.size() || !_pickerCategories[index].hasChildren)
		return;
	auto &item = _pickerCategories[index];
	const double anchorTop = item.container.TransformToVisual(_pickerCategoryScroll).TransformPoint({0, 0}).Y;
	const auto focused = FocusManager::GetFocusedElement(XamlRoot()).try_as<DependencyObject>();
	bool focusHidden = false;
	item.expanded = expanded;
	item.icon.Expanded(expanded);
	for (auto &child : _pickerCategories) {
		if (child.parent == int(index)) {
			focusHidden |= !expanded && focused && XamlHelper::ContainsControl(child.container, focused);
			child.container.Visibility(expanded ? Visibility::Visible : Visibility::Collapsed);
		}
	}
	if (focusHidden) item.button.Focus(FocusState::Keyboard);
	_pickerRoot.UpdateLayout();
	const double moved = item.container.TransformToVisual(_pickerCategoryScroll).TransformPoint({0, 0}).Y - anchorTop;
	_pickerCategoryScroll.ChangeView(nullptr, std::max(0.0, _pickerCategoryScroll.VerticalOffset() + moved), nullptr, true);
	_UpdateEffectPickerColors();
}
void ScalingModesPage::_UpdateEffectPickerColors() {
	const bool searching = _pickerSearch && !NormalizeEffectSearch(_pickerSearch.Text()).empty();
	for (auto& item : _pickerCategories) {
		const bool selected = !searching && item.category == _pickerCategory && item.subcategory == _pickerSubcategory;
		const bool hiddenSelection = !searching && item.hasChildren && !item.expanded &&
			item.category == _pickerCategory && !_pickerSubcategory.empty();
		item.container.Style(Resources().Lookup(box_value(selected || hiddenSelection
			? L"EffectPickerSelectedCategoryStyle" : L"EffectPickerCategoryStyle")).as<Windows::UI::Xaml::Style>());
		item.selectionMark.Visibility(selected || hiddenSelection ? Visibility::Visible : Visibility::Collapsed);
		std::wstring status = selected ? PickerString(L"EffectPicker_Selected") :
			hiddenSelection ? PickerString(L"EffectPicker_ChildSelected") : L"";
		if (item.hasChildren) {
			if (!status.empty()) status += PickerString(L"EffectPicker_NameSeparator");
			status += PickerString(item.expanded ? L"EffectPicker_Expanded" : L"EffectPicker_Collapsed");
		}
		AutomationProperties::SetItemStatus(item.button, status);
	}
}
void ScalingModesPage::_ChooseEffectCategory(std::wstring category, std::wstring subcategory,
											 std::wstring description) {
	(void)description;
	_pickerCategory = std::move(category);
	_pickerSubcategory = std::move(subcategory);
	_pickerSelectedKey.clear();
	_pickerSelectedEffectId.clear();
	if (_pickerAddStatus) _pickerAddStatus.Text(L"");
	if (_pickerSearchTimer) _pickerSearchTimer.Stop();
	_pickerChangingCategory = true;
	_pickerSearch.Text(L"");
	_pickerChangingCategory = false;
	_RefreshEffectPicker();
}
void ScalingModesPage::_RefreshEffectPicker(std::wstring anchor) {
	double anchorTop = 0;
	Windows::UI::Xaml::FocusState anchorFocus = FocusState::Programmatic;
	for (const auto& row : _pickerRows) {
		if (row.entry.key == anchor) {
			anchorTop = row.button.TransformToVisual(_pickerResults).TransformPoint({0, 0}).Y
				- _pickerListScroll.VerticalOffset();
			if (row.button.FocusState() == FocusState::Keyboard) anchorFocus = FocusState::Keyboard;
			break;
		}
	}
	const std::wstring query(_pickerSearch.Text());
	const bool searching = !NormalizeEffectSearch(query).empty();
	if (_pickerLastQuery != query) {
		_pickerSearchCollapsedFamilies.clear();
		_pickerLastQuery = query;
	}
	const auto tree = BuildEffectPickerTree(_pickerEntries, _pickerCategory, _pickerSubcategory,
		query, _pickerExpandedFamilies, _pickerSearchCollapsedFamilies);
	_pickerResults.Children().Clear();
	_pickerRows.clear();
	_pickerLetterTargets.fill({});
	const auto weak = get_weak();

	auto countAdded = [&](std::wstring_view effectId) -> size_t {
		if (!_pickerMode || effectId.empty()) return 0;
		size_t total = 0;
		for (const auto& item : _pickerMode.Effects()) {
			if (const auto fx = item.try_as<winrt::Magpie::ScalingModeEffectItem>()) {
				if (get_self<ScalingModeEffectItem>(fx)->EffectId() == effectId) ++total;
			}
		}
		return total;
	};

	const Brush selectedBrush = GetPickerSelectedBrush(*this);
	const auto transparentBrush = Windows::UI::Xaml::Media::SolidColorBrush(Windows::UI::Colors::Transparent());

	size_t topLevelCount = 0;
	for (const auto& entry : tree.rows) {
		PickerRow row;
		row.entry = entry;

		const auto problem = !entry.IsFamily() && _pickerMode
			? get_self<ScalingModeItem>(_pickerMode)->EffectAddProblem(hstring(entry.effectId)) : hstring{};
		const size_t addedCount = countAdded(entry.effectId);

		Grid rowFrame;
		Column(rowFrame, 1, GridUnitType::Star);
		Column(rowFrame, 1, GridUnitType::Auto);

		row.button = _EffectPickerButton(nullptr);
		Grid content;
		Column(content, 20, GridUnitType::Pixel);
		Column(content, 1, GridUnitType::Star);
		if (entry.IsFamily()) {
			auto icon = MakeEffectPickerToggleIcon(row.button);
			icon.Expanded(entry.expanded);
			icon.root.VerticalAlignment(VerticalAlignment::Top);
			icon.root.Margin({0, 4, 6, 0});
			content.Children().Append(icon.root);
		}
		StackPanel text;
		Grid labelRow;
		Column(labelRow, 1, GridUnitType::Star);
		Column(labelRow, 1, GridUnitType::Auto);
		auto name = PickerText(entry.name, 13, true);
		name.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
		name.VerticalAlignment(VerticalAlignment::Center);
		labelRow.Children().Append(name);
		StackPanel badgesPanel;
		badgesPanel.Orientation(Orientation::Horizontal);
		badgesPanel.Spacing(4);
		badgesPanel.Margin({6, 0, 0, 0});
		badgesPanel.VerticalAlignment(VerticalAlignment::Center);
		if (entry.IsFamily()) {
			auto count = PickerText(std::to_wstring(entry.count), 10);
			count.Opacity(0.7);
			count.VerticalAlignment(VerticalAlignment::Center);
			badgesPanel.Children().Append(count);
			AutomationProperties::SetItemStatus(row.button,
				PickerString(entry.expanded ? L"EffectPicker_Expanded" : L"EffectPicker_Collapsed"));
		} else {
			const auto resources = Resources();
			if (!problem.empty()) {
				badgesPanel.Children().Append(MakePickerBadge(
					resources,
					PickerString(L"EffectPicker_ConflictBadge"),
					PickerBadgeTone::Gold));
			} else if (addedCount > 0) {
				std::wstring addedLabel = PickerString(L"EffectPicker_AddedBadge");
				if (addedCount > 1) addedLabel += L" ×" + std::to_wstring(addedCount);
				badgesPanel.Children().Append(MakePickerBadge(
					resources,
					addedLabel,
					PickerBadgeTone::Blue));
			} else if (entry.firstTry) {
				badgesPanel.Children().Append(MakePickerBadge(
					resources,
					PickerString(L"EffectPicker_RecommendedBadge"),
					PickerBadgeTone::Green));
			} else if (!entry.recommendation.empty() &&
				(entry.level == L"advanced" || entry.level == L"diagnostic")) {
				badgesPanel.Children().Append(MakePickerBadge(
					resources,
					entry.recommendation,
					PickerBadgeTone::Neutral));
			}
			if (NeedsNvidiaRtxBadge(entry.effectId)) {
				badgesPanel.Children().Append(MakePickerBadge(
					resources,
					L"NVIDIA RTX",
					PickerBadgeTone::SoftGreen));
			}
			const auto hdrCap = ClassifyEffectHdrCapability(std::wstring_view(entry.effectId));
			if (hdrCap == EffectHdrCapability::NativeHdr) {
				badgesPanel.Children().Append(MakePickerBadge(
					resources,
					PickerString(L"EffectPicker_HdrNativeBadge"),
					PickerBadgeTone::Teal));
			} else if (hdrCap == EffectHdrCapability::SdrOnly) {
				badgesPanel.Children().Append(MakePickerBadge(
					resources,
					PickerString(L"EffectPicker_SdrOnlyBadge"),
					PickerBadgeTone::Gold));
			}
		}
		if (badgesPanel.Children().Size() > 0) {
			Grid::SetColumn(badgesPanel, 1);
			labelRow.Children().Append(badgesPanel);
		}
		text.Children().Append(labelRow);
		if (!entry.summary.empty()) {
			auto summary = PickerText(entry.summary, 11, true);
			summary.Opacity(0.75); summary.Margin({0, 3, 0, 0});
			text.Children().Append(summary);
		}
		Grid::SetColumn(text, 1);
		content.Children().Append(text);
		row.button.Content(content);
		AutomationProperties::SetName(row.button,
			entry.IsFamily() ? PickerEffectCount(entry.name, entry.count) : entry.name);
		AutomationProperties::SetHelpText(row.button, problem.empty() ? hstring(entry.summary) : problem);

		row.button.GotFocus([weak, key = entry.key](auto const&, auto const&) {
			if (auto page = weak.get()) page->_SelectEffectPickerRow(key);
		});
		row.button.Click([weak, key = entry.key, isFamily = entry.IsFamily()](auto const&, auto const&) {
			if (auto page = weak.get()) {
				if (isFamily) page->_ToggleEffectFamily(key);
				else page->_SelectEffectPickerRow(key);
			}
		});
		if (!entry.IsFamily()) {
			row.button.DoubleTapped([weak, id = entry.effectId](auto const&, auto const&) {
				if (auto page = weak.get()) page->_AddPickedEffect(id);
			});
		}
		row.button.KeyDown([weak, key = entry.key](auto const&, KeyRoutedEventArgs const& args) {
			if (auto page = weak.get()) page->_EffectPickerRowKeyDown(key, args);
		});

		rowFrame.Children().Append(row.button);

		if (!entry.IsFamily()) {
			Button quickAdd;
			quickAdd.Padding({8, 4, 8, 4});
			quickAdd.MinWidth(30);
			quickAdd.MinHeight(30);
			quickAdd.Margin({4, 0, 4, 0});
			quickAdd.VerticalAlignment(VerticalAlignment::Center);
			quickAdd.Background(transparentBrush);
			quickAdd.BorderThickness({0, 0, 0, 0});
			FontIcon plusIcon;
			plusIcon.Glyph(L"\uE710");
			plusIcon.FontSize(12);
			quickAdd.Content(plusIcon);
			ToolTipService::SetToolTip(quickAdd, box_value(PickerString(L"EffectPicker_AddButton")));
			AutomationProperties::SetName(quickAdd, PickerString(L"EffectPicker_AddButton") + L" " + entry.name);
			quickAdd.Click([weak, id = entry.effectId](auto const&, auto const&) {
				if (auto page = weak.get()) page->_AddPickedEffect(id);
			});
			Grid::SetColumn(quickAdd, 1);
			rowFrame.Children().Append(quickAdd);
		}

		row.container = Border();
		row.container.CornerRadius({4, 4, 4, 4});
		SetEffectPickerRowMargin(row.container, entry.depth * 14.0);
		row.container.Background(_pickerSelectedKey == entry.key ? selectedBrush : transparentBrush);
		row.container.Child(rowFrame);

		if (entry.depth == 0) {
			++topLevelCount;
			auto& target = _pickerLetterTargets[EffectPickerLetter(entry.name)];
			if (target.empty()) target = entry.key;
		}
		_pickerResults.Children().Append(row.container);
		_pickerRows.push_back(std::move(row));
	}
	std::wstring scope = PickerString(searching ? L"EffectPicker_SearchAllCategories" : L"EffectPicker_All");
	if (!searching && anchor.empty()) {
		for (const auto& item : _pickerCategories) {
			if (item.category != _pickerCategory || item.subcategory != _pickerSubcategory) continue;
			scope = item.parent >= 0 ? _pickerCategories[item.parent].name + L" › " + item.name : item.name;
			const std::wstring detailText = tree.effectCount > 0
				? item.description + L"\n\n" + PickerString(L"EffectPicker_SelectHint")
				: item.description;
			_SetEffectPickerDetails(item.name, detailText);
			break;
		}
	} else if (!searching) {
		for (const auto& item : _pickerCategories)
			if (item.category == _pickerCategory && item.subcategory == _pickerSubcategory)
				scope = item.parent >= 0 ? _pickerCategories[item.parent].name + L" › " + item.name : item.name;
	}
	_pickerCount.Text(scope + L" · " + std::to_wstring(tree.effectCount));
	if (!tree.effectCount) {
		_pickerSelectedKey.clear();
		_pickerSelectedEffectId.clear();
		if (searching) {
			_SetEffectPickerDetails(PickerString(L"EffectPicker_NoMatches"),
				PickerString(L"EffectPicker_NoMatchesDescription"));
		}
	} else if (searching && anchor.empty()) {
		_SelectEffectPickerRow(_pickerRows.front().entry.key);
	} else if (!anchor.empty()) {
		_SelectEffectPickerRow(anchor);
	}
	_UpdateEffectPickerActionBar();
	_UpdateEffectPickerColors();
	_UpdateEffectPickerIndex(!searching && topLevelCount >= 20);
	_pickerRoot.UpdateLayout();
	if (anchor.empty()) {
		_pickerListScroll.ChangeView(nullptr, 0.0, nullptr, true);
		_pickerDetailScroll.ChangeView(nullptr, 0.0, nullptr, true);
	} else {
		for (const auto& row : _pickerRows) {
			if (row.entry.key != anchor) continue;
			row.button.Focus(anchorFocus);
			const double top = row.container.TransformToVisual(_pickerResults).TransformPoint({0, 0}).Y;
			_pickerListScroll.ChangeView(nullptr, std::max(0.0, top - anchorTop), nullptr, true);
			break;
		}
	}
}

void ScalingModesPage::_SelectEffectPickerRow(std::wstring_view key) {
	_pickerSelectedKey = key;
	_pickerSelectedEffectId.clear();
	const Brush selectedBrush = GetPickerSelectedBrush(*this);
	const auto transparentBrush = Windows::UI::Xaml::Media::SolidColorBrush(Windows::UI::Colors::Transparent());
	for (const auto& row : _pickerRows) {
		const bool match = row.entry.key == key;
		if (row.container) row.container.Background(match ? selectedBrush : transparentBrush);
		if (match && !row.entry.IsFamily()) _pickerSelectedEffectId = row.entry.effectId;
	}
	_ShowEffectPickerDetails(key);
	_UpdateEffectPickerActionBar();
}

void ScalingModesPage::_UpdateEffectPickerActionBar() {
	if (!_pickerAddButton) return;
	if (_pickerSelectedEffectId.empty() || !_pickerMode) {
		_pickerAddButton.IsEnabled(false);
		return;
	}
	const auto problem = get_self<ScalingModeItem>(_pickerMode)->EffectAddProblem(hstring(_pickerSelectedEffectId));
	_pickerAddButton.IsEnabled(problem.empty());
}

void ScalingModesPage::_ShowEffectPickerDetails(std::wstring_view key) {
	const auto it = std::ranges::find(_pickerRows, key, [](const auto& row) { return std::wstring_view(row.entry.key); });
	if (it == _pickerRows.end()) return;
	const auto& row = it->entry;
	std::wstring text = row.summary;
	if (!row.IsFamily()) {
		const auto entry = std::ranges::find(_pickerEntries, row.effectId, &EffectPickerEntry::id);
		if (entry != _pickerEntries.end()) text = entry->details;
		if (_pickerMode) {
			const auto problem = get_self<ScalingModeItem>(_pickerMode)->EffectAddProblem(hstring(row.effectId));
			if (!problem.empty()) text = std::wstring(problem) + L"\n\n" + text;
		}
		if (ClassifyEffectHdrCapability(std::wstring_view(row.effectId)) == EffectHdrCapability::SdrOnly) {
			const auto hdrNote = PickerString(L"EffectPicker_HdrUnsupportedDetailNote");
			if (!hdrNote.empty()) {
				text += L"\n\n" + hdrNote;
			}
		}
	}
	_SetEffectPickerDetails(row.name, text);
}

void ScalingModesPage::_SetEffectPickerDetails(std::wstring_view title, std::wstring_view text) {
	if (std::wstring_view(_pickerDetailTitle.Text()) == title && std::wstring_view(_pickerDetails.Text()) == text) return;
	_pickerDetailTitle.Text(title);
	_pickerDetails.Text(text);
	_pickerDetailScroll.ChangeView(nullptr, 0.0, nullptr, true);
	_QueueEffectPickerDetailsHint();
}

void ScalingModesPage::_QueueEffectPickerDetailsHint() {
	if (_pickerDetailsHintQueued || !_pickerMode) return;
	_pickerDetailsHintQueued = true;
	if (!DispatcherQueue::GetForCurrentThread().TryEnqueue(DispatcherQueuePriority::Low, [weak = get_weak()] {
		if (auto page = weak.get()) {
			page->_pickerDetailsHintQueued = false;
			if (page->_pickerMode && page->_pickerRoot && page->_pickerRoot.IsLoaded())
				page->_UpdateEffectPickerDetailsHint();
		}
	})) _pickerDetailsHintQueued = false;
}

void ScalingModesPage::_UpdateEffectPickerDetailsHint() {
	const bool overflow = EffectPickerDetailsOverflow(
		std::max(_pickerDetailScroll.ExtentHeight(), _pickerDetailContent.ActualHeight()),
		_pickerDetailArea.ActualHeight());
	_pickerDetailHint.Visibility(overflow ? Visibility::Visible : Visibility::Collapsed);
}

void ScalingModesPage::_EffectPickerPointerWheelChanged(IInspectable const&, PointerRoutedEventArgs const& args) {
	if (!_pickerMode) return;
	const auto properties = args.GetCurrentPoint(_pickerRoot).Properties();
	if (!IsEffectPickerDetailsWheel(
		(args.KeyModifiers() & Windows::System::VirtualKeyModifiers::Control) != Windows::System::VirtualKeyModifiers::None,
		properties.IsHorizontalMouseWheel(), properties.MouseWheelDelta())) return;
	// Consume Ctrl+wheel at both ends and for short descriptions too, so it
	// never falls through to the page or changes the current browsing position.
	args.Handled(true);
	_pickerDetailScroll.ChangeView(nullptr, EffectPickerDetailsWheelOffset(
		_pickerDetailScroll.VerticalOffset(), _pickerDetailScroll.ScrollableHeight(), properties.MouseWheelDelta()),
		nullptr, true);
}

void ScalingModesPage::_ToggleEffectFamily(std::wstring_view key) {
	const auto it = std::ranges::find(_pickerRows, key, [](const auto& row) { return std::wstring_view(row.entry.key); });
	if (it == _pickerRows.end() || !it->entry.IsFamily()) return;
	const auto stableKey = it->entry.key;
	const bool searching = !NormalizeEffectSearch(_pickerSearch.Text()).empty();
	auto& states = searching ? _pickerSearchCollapsedFamilies : _pickerExpandedFamilies;
	if (searching ? it->entry.expanded : !it->entry.expanded) states.insert(stableKey);
	else states.erase(stableKey);
	_RefreshEffectPicker(stableKey);
}

void ScalingModesPage::_EffectPickerRowKeyDown(std::wstring_view key, KeyRoutedEventArgs const& args) {
	const auto it = std::ranges::find(_pickerRows, key, [](const auto& row) { return std::wstring_view(row.entry.key); });
	if (it == _pickerRows.end()) return;
	const size_t index = size_t(it - _pickerRows.begin());
	const auto entry = it->entry;
	const auto pressed = args.Key();
	if (pressed == VirtualKey::Enter) {
		args.Handled(true);
		if (entry.IsFamily()) _ToggleEffectFamily(entry.key);
		else _AddPickedEffect(entry.effectId);
	} else if (pressed == VirtualKey::Down || pressed == VirtualKey::Up) {
		const int next = int(index) + (pressed == VirtualKey::Down ? 1 : -1);
		if (next >= 0 && next < int(_pickerRows.size())) _pickerRows[next].button.Focus(FocusState::Keyboard);
		args.Handled(true);
	} else if (pressed == VirtualKey::Right && entry.IsFamily()) {
		if (!entry.expanded) _ToggleEffectFamily(entry.key);
		else if (index + 1 < _pickerRows.size()) _pickerRows[index + 1].button.Focus(FocusState::Keyboard);
		args.Handled(true);
	} else if (pressed == VirtualKey::Left) {
		if (entry.IsFamily() && entry.expanded) _ToggleEffectFamily(entry.key);
		else for (const auto& row : _pickerRows)
			if (row.entry.key == entry.parent) { row.button.Focus(FocusState::Keyboard); break; }
		args.Handled(true);
	}
	// Space uses Button's normal press/release Click behavior, including families.
}

void ScalingModesPage::_UpdateEffectPickerIndex(bool showRail) {
	if (_pickerIndexScroll) {
		_pickerIndexScroll.Visibility(showRail ? Visibility::Visible : Visibility::Collapsed);
	}
	for (int i = 0; i < 27; ++i) {
		_pickerLetters[i].IsEnabled(!_pickerLetterTargets[i].empty());
	}
}

void ScalingModesPage::_JumpEffectPickerLetter(int letter) {
	if (letter < 0 || letter >= 27 || _pickerLetterTargets[letter].empty()) return;
	_pickerRoot.UpdateLayout();
	for (const auto& row : _pickerRows) {
		if (row.entry.key != _pickerLetterTargets[letter]) continue;
		row.button.Focus(FocusState::Keyboard);
		const double top = row.container.TransformToVisual(_pickerResults).TransformPoint({0, 0}).Y;
		_pickerListScroll.ChangeView(nullptr, top, nullptr, true);
		break;
	}
}

void ScalingModesPage::_AddPickedEffect(std::wstring_view id) {
	if (!_pickerMode) return;
	const auto entry = std::ranges::find(_pickerEntries, id, [](const auto& effect) { return std::wstring_view(effect.id); });
	if (entry == _pickerEntries.end()) return;
	const auto mode = _pickerMode;
	const hstring stableId(entry->id);
	if (!get_self<ScalingModeItem>(mode)->EffectAddProblem(stableId).empty()) {
		_SelectEffectPickerRow(L"effect:" + entry->id);
		return;
	}
	const bool keepOpen = _pickerKeepOpen && _pickerKeepOpen.IsChecked() && _pickerKeepOpen.IsChecked().Value();
	if (keepOpen) {
		get_self<ScalingModeItem>(mode)->AddEffect(stableId);
		if (_pickerAddStatus) {
			_pickerAddStatus.Text(PickerString(L"EffectPicker_AddedStatus") + L" · " + entry->name);
		}
		_RefreshEffectPicker(L"effect:" + entry->id);
		return;
	}
	_pickerMode = nullptr;
	_effectPicker.Hide();
	get_self<ScalingModeItem>(mode)->AddEffect(stableId);
}

} // namespace winrt::Magpie::implementation
