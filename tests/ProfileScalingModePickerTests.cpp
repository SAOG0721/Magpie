// Real XAML Islands regression test for ProfilePage effect group ListView ItemClick resolution.
#define NOMINMAX
#include <windows.h>
#undef GetCurrentTime
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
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

	std::vector<ListViewItem> containers;
	std::vector<StackPanel> panels;

	auto addItem = [&](int idx, hstring const& title, hstring const& subtitle) {
		StackPanel panel;
		panel.Spacing(2);
		panel.Tag(box_value(idx));

		TextBlock titleBlock;
		titleBlock.Text(title);
		panel.Children().Append(titleBlock);

		if (!subtitle.empty()) {
			TextBlock subBlock;
			subBlock.Text(subtitle);
			panel.Children().Append(subBlock);
		}

		ListViewItem item;
		item.HorizontalContentAlignment(HorizontalAlignment::Stretch);
		item.Content(panel);
		item.Tag(box_value(idx));

		listView.Items().Append(item);
		containers.push_back(item);
		panels.push_back(panel);
	};

	addItem(0, L"None", hstring{});
	addItem(1, L"Group A", L"DLSS SR -> RCAS");
	addItem(2, L"Group B", L"FSR3 -> Sharp");
	listView.SelectedIndex(1);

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
		if (expectedIdxForCheck >= 0 && static_cast<size_t>(expectedIdxForCheck) < panels.size()) {
			lastClickedIsContent = (clicked == panels[expectedIdxForCheck]);
		} else {
			lastClickedIsContent = false;
		}
	});

	source.Content(listView);
	listView.Measure({ 480.0f, 420.0f });
	listView.Arrange({ 0.0f, 0.0f, 480.0f, 420.0f });
	listView.UpdateLayout();
	PumpMessages();

	// Exercise real ItemClick on different items and on the already-selected item.
	for (int targetIdx : { 2, 0, 1, 1 }) {
		const int beforeCount = clickCount;
		expectedIdxForCheck = targetIdx;
		lastOldIndexOfMatched = true;
		lastClickedIsContent = false;
		lastResolvedIdx.reset();

		auto peer = FrameworkElementAutomationPeer::CreatePeerForElement(containers[targetIdx]);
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
	}

	// Direct unit cases for ResolveClickedScalingModeIndex.
	assert(!Magpie::ResolveClickedScalingModeIndex(listView.Items(), nullptr).has_value());

	StackPanel unrelatedPanel;
	assert(!Magpie::ResolveClickedScalingModeIndex(listView.Items(), unrelatedPanel).has_value());

	// Direct ListViewItem container passed as clicked item.
	for (int i = 0; i < 3; ++i) {
		const auto resolved = Magpie::ResolveClickedScalingModeIndex(listView.Items(), containers[i]);
		assert(resolved.has_value() && *resolved == i);
	}

	// ListView containing direct non-ListViewItem elements.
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

	std::cout << "PASS: ProfileScalingModePickerTests (real XAML ItemClick + direct/edge cases)\n";
	return 0;
}
