#pragma once
#include <optional>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>

namespace Magpie {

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
