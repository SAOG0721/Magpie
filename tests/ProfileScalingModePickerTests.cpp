// Real XAML Islands regression test for ProfilePage and Capture Source effect group ListView picker.
#define NOMINMAX
#include <windows.h>
#undef GetCurrentTime
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Automation.Peers.h>
#include <winrt/Windows.UI.Xaml.Automation.Provider.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>

#include "../src/Magpie/ProfileScalingModePicker.h"

#include <cassert>
#include <iostream>
#include <optional>
#include <vector>

using namespace winrt;
using namespace Windows::Foundation;
using namespace Windows::UI::Xaml;
using namespace Windows::UI::Xaml::Automation::Peers;
using namespace Windows::UI::Xaml::Automation::Provider;
using namespace Windows::UI::Xaml::Controls;
using namespace Windows::UI::Xaml::Hosting;

namespace {

void PumpMessages() {
	MSG msg{};
	while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
}

LRESULT CALLBACK HiddenHostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int main() {
	init_apartment(apartment_type::single_threaded);
	auto manager = WindowsXamlManager::InitializeForCurrentThread();

	WNDCLASSW wc{};
	wc.lpfnWndProc = HiddenHostWndProc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"MagpieProfileScalingModePickerTestHost";
	RegisterClassW(&wc);

	// Hidden host window: enters the live XAML visual tree without showing any window.
	HWND host = CreateWindowExW(
		0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
		0, 0, 480, 420, nullptr, nullptr, wc.hInstance, nullptr);
	assert(host != nullptr);

	DesktopWindowXamlSource source;
	auto native = source.as<IDesktopWindowXamlSourceNative2>();
	check_hresult(native->AttachToWindow(host));
	HWND island = nullptr;
	check_hresult(native->get_WindowHandle(&island));
	SetWindowPos(island, nullptr, 0, 0, 480, 420, SWP_NOZORDER | SWP_NOACTIVATE);

	ListView listView;
	listView.SelectionMode(ListViewSelectionMode::Single);
	listView.IsItemClickEnabled(true);
	listView.Width(360);
	listView.Height(360);

	int clickCount = 0;
	bool lastOldIndexOfMatched = true;
	bool lastClickedIsContent = false;
	std::optional<int> lastResolvedIdx;
	int expectedIdxForCheck = -1;

	listView.ItemClick([&](IInspectable const&, ItemClickEventArgs const& args) {
		++clickCount;
		const auto clicked = args.ClickedItem();
		uint32_t dummy = 0;
		lastOldIndexOfMatched = listView.Items().IndexOf(clicked, dummy);
		lastResolvedIdx = Magpie::ResolveClickedScalingModeIndex(listView.Items(), clicked);
		if (expectedIdxForCheck >= 0 && static_cast<uint32_t>(expectedIdxForCheck) < listView.Items().Size()) {
			const auto container = listView.Items().GetAt(static_cast<uint32_t>(expectedIdxForCheck)).as<ListViewItem>();
			lastClickedIsContent = (clicked == container.Content());
		} else {
			lastClickedIsContent = false;
		}
	});

	source.Content(listView);

	auto layoutList = [&]() {
		listView.Measure({ 480.0f, 420.0f });
		listView.Arrange({ 0.0f, 0.0f, 480.0f, 420.0f });
		listView.UpdateLayout();
		PumpMessages();
	};

	auto invokeAndAssert = [&](int targetIdx) {
		const int beforeCount = clickCount;
		expectedIdxForCheck = targetIdx;
		lastOldIndexOfMatched = true;
		lastClickedIsContent = false;
		lastResolvedIdx.reset();

		const auto container = listView.Items().GetAt(static_cast<uint32_t>(targetIdx)).as<ListViewItem>();
		auto peer = FrameworkElementAutomationPeer::CreatePeerForElement(container);
		assert(peer != nullptr);
		auto invokePattern = peer.GetPattern(PatternInterface::Invoke);
		assert(invokePattern != nullptr);
		invokePattern.as<IInvokeProvider>().Invoke();
		PumpMessages();

		assert(clickCount == beforeCount + 1);
		// Proves the old items.IndexOf(args.ClickedItem(), idx) always failed on real XAML
		// because ClickedItem is the unwrapped StackPanel content, not the ListViewItem.
		assert(!lastOldIndexOfMatched);
		assert(lastClickedIsContent);
		assert(lastResolvedIdx.has_value() && *lastResolvedIdx == targetIdx);
	};

	// 1. Profile mode: leading "None" item (empty subtitle) + effect groups with subtitles.
	const std::vector<Magpie::ScalingModePickerEntry> profileEntries{
		{ L"None", hstring{} },
		{ L"Group A", L"DLSS SR -> RCAS" },
		{ L"Group B", L"FSR3 -> Sharp" },
	};
	Magpie::PopulateScalingModePickerList(listView, profileEntries, 1);
	layoutList();

	assert(listView.Items().Size() == 3);
	assert(listView.SelectedIndex() == 1);

	{
		const auto noneItem = listView.Items().GetAt(0).as<ListViewItem>();
		const auto nonePanel = noneItem.Content().as<StackPanel>();
		assert(nonePanel.Children().Size() == 1);
		assert(unbox_value<hstring>(ToolTipService::GetToolTip(noneItem)) == L"None");

		const auto groupAItem = listView.Items().GetAt(1).as<ListViewItem>();
		const auto groupAPanel = groupAItem.Content().as<StackPanel>();
		assert(groupAPanel.Children().Size() == 2);
		assert(groupAPanel.Children().GetAt(0).as<TextBlock>().FontWeight().Weight ==
			Windows::UI::Text::FontWeights::SemiBold().Weight);
		assert(unbox_value<hstring>(ToolTipService::GetToolTip(groupAItem)) == L"Group A\nDLSS SR -> RCAS");
	}

	for (int targetIdx : { 2, 0, 1, 1 }) {
		invokeAndAssert(targetIdx);
	}

	// Direct unit cases for ResolveClickedScalingModeIndex.
	assert(!Magpie::ResolveClickedScalingModeIndex(listView.Items(), nullptr).has_value());

	StackPanel unrelatedPanel;
	assert(!Magpie::ResolveClickedScalingModeIndex(listView.Items(), unrelatedPanel).has_value());

	for (int i = 0; i < 3; ++i) {
		const auto container = listView.Items().GetAt(static_cast<uint32_t>(i));
		const auto resolved = Magpie::ResolveClickedScalingModeIndex(listView.Items(), container);
		assert(resolved.has_value() && *resolved == i);
	}

	// 2. Capture Source mode: no "None" item, initially unselected (selectedIdx == -1), then selected.
	const std::vector<Magpie::ScalingModePickerEntry> captureEntries{
		{ L"Video / 2D / Gal Upscaling (RTX 20–50)", L"VSR -> Anime4K" },
		{ L"OKLab Color Adjustment (Universal)", L"No effects in this group" },
	};
	Magpie::PopulateScalingModePickerList(listView, captureEntries, -1);
	layoutList();

	assert(listView.Items().Size() == 2);
	assert(listView.SelectedIndex() == -1);
	invokeAndAssert(0);

	Magpie::PopulateScalingModePickerList(listView, captureEntries, 0);
	layoutList();
	assert(listView.SelectedIndex() == 0);
	invokeAndAssert(1);

	// 3. ListView containing direct non-ListViewItem elements.
	ListView directList;
	TextBlock direct0, direct1;
	direct0.Text(L"Direct 0");
	direct1.Text(L"Direct 1");
	directList.Items().Append(direct0);
	directList.Items().Append(direct1);
	assert(Magpie::ResolveClickedScalingModeIndex(directList.Items(), direct0) == 0);
	assert(Magpie::ResolveClickedScalingModeIndex(directList.Items(), direct1) == 1);

	source.Close();
	DestroyWindow(host);
	manager.Close();

	std::cout << "PASS: ProfileScalingModePickerTests (Profile + Capture Source XAML ItemClick + direct/edge cases)\n";
	return 0;
}
