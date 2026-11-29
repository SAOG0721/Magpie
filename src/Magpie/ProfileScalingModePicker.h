#pragma once
#include <optional>
#include <string>
#include <vector>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>

namespace Magpie {

struct ScalingModePickerEntry {
	winrt::hstring title;
	winrt::hstring subtitle;
};

inline void PopulateScalingModePickerList(
	winrt::Windows::UI::Xaml::Controls::ListView const& listView,
	std::vector<ScalingModePickerEntry> const& entries,
	int selectedIdx)
{
	using namespace winrt;
	using namespace Windows::UI::Xaml;
	using namespace Windows::UI::Xaml::Controls;

	listView.Items().Clear();
	for (size_t i = 0; i < entries.size(); ++i) {
		const int idx = static_cast<int>(i);
		const auto& entry = entries[i];

		StackPanel panel;
		panel.Spacing(2);
		panel.Padding(Thickness{ 0, 4, 0, 4 });
		panel.Tag(box_value(idx));

		TextBlock titleBlock;
		titleBlock.Text(entry.title);
		titleBlock.TextTrimming(TextTrimming::CharacterEllipsis);
		titleBlock.FontWeight(idx == selectedIdx
			? Windows::UI::Text::FontWeights::SemiBold()
			: Windows::UI::Text::FontWeights::Normal());
		panel.Children().Append(titleBlock);

		if (!entry.subtitle.empty()) {
			TextBlock subBlock;
			subBlock.Text(entry.subtitle);
			subBlock.FontSize(12);
			subBlock.Opacity(0.68);
			subBlock.TextTrimming(TextTrimming::CharacterEllipsis);
			panel.Children().Append(subBlock);
		}

		ListViewItem item;
		item.HorizontalContentAlignment(HorizontalAlignment::Stretch);
		item.Content(panel);
		item.Tag(box_value(idx));
		const hstring tip = entry.subtitle.empty()
			? entry.title
			: hstring(std::wstring(entry.title) + L"\n" + std::wstring(entry.subtitle));
		ToolTipService::SetToolTip(item, box_value(tip));
		listView.Items().Append(item);
	}

	if (selectedIdx >= 0 && static_cast<uint32_t>(selectedIdx) < listView.Items().Size()) {
		listView.SelectedIndex(selectedIdx);
		listView.ScrollIntoView(listView.Items().GetAt(static_cast<uint32_t>(selectedIdx)));
	} else {
		listView.SelectedIndex(-1);
	}
}

inline std::optional<int> ResolveClickedScalingModeIndex(
	winrt::Windows::UI::Xaml::Controls::ItemCollection const& items,
	winrt::Windows::Foundation::IInspectable const& clicked)
{
	if (!items || !clicked) {
		return std::nullopt;
	}

	const uint32_t count = items.Size();
	uint32_t directIdx = 0;
	if (items.IndexOf(clicked, directIdx) && directIdx < count) {
		return static_cast<int>(directIdx);
	}

	// When ListViewItem containers are appended directly to ListView.Items,
	// ItemClickEventArgs.ClickedItem returns ListViewItem.Content (e.g. StackPanel)
	// rather than the ListViewItem itself.
	for (uint32_t i = 0; i < count; ++i) {
		const auto entry = items.GetAt(i);
		if (entry == clicked) {
			return static_cast<int>(i);
		}
		if (const auto listViewItem = entry.try_as<winrt::Windows::UI::Xaml::Controls::ListViewItem>();
			listViewItem && listViewItem.Content() == clicked) {
			return static_cast<int>(i);
		}
	}

	if (const auto elem = clicked.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
		if (const auto tag = elem.Tag().try_as<int>();
			tag && *tag >= 0 && static_cast<uint32_t>(*tag) < count) {
			return *tag;
		}
	}

	return std::nullopt;
}

}
