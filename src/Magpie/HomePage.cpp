#include "pch.h"
#include "HomePage.h"
#if __has_include("HomePage.g.cpp")
#include "HomePage.g.cpp"
#endif
#include "CommonSharedConstants.h"
#include "ContentDialogHelper.h"
#include "ControlHelper.h"
#include "ScalingService.h"
#include "SourceWindowRelations.h"
#include "Win32Helper.h"
#include "WindowHelper.h"
#include "XamlHelper.h"
#include <dwmapi.h>

using namespace ::Magpie;

namespace winrt::Magpie::implementation {

namespace {

struct CaptureSourceRow {
	ManualCaptureSource source;
	hstring name;
	hstring detail;
};

std::vector<CaptureSourceRow> GetCaptureWindows() {
	std::vector<HWND> windows;
	EnumWindows([](HWND window, LPARAM data) -> BOOL {
		const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
		if (IsWindowVisible(window) && !IsIconic(window) &&
			!(style & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE))) {
			reinterpret_cast<std::vector<HWND>*>(data)->push_back(window);
		}
		return TRUE;
	}, reinterpret_cast<LPARAM>(&windows));
	std::vector<CaptureSourceRow> rows;
	for (HWND window : windows) {
		const auto identity = RegisterSessionWindow(window);
		if (!identity.Matches() || identity.pid == GetCurrentProcessId()) continue;

		DWORD cloaked = 0;
		DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
		if (cloaked || WindowHelper::IsForbiddenSystemWindow(window)) continue;

		const std::wstring title = Win32Helper::GetWindowTitle(window);
		if (title.empty()) continue;
		rows.push_back({ identity, hstring(title), hstring(Win32Helper::GetWindowExeName(window)) });
	}
	std::stable_sort(rows.begin(), rows.end(), [](const CaptureSourceRow& left, const CaptureSourceRow& right) {
		return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | NORM_IGNOREWIDTH | NORM_LINGUISTIC_CASING,
			left.name.c_str(), int(left.name.size()), right.name.c_str(), int(right.name.size()),
			nullptr, nullptr, 0) == CSTR_LESS_THAN;
	});
	return rows;
}

std::vector<CaptureSourceRow> GetCaptureDisplays() {
	std::vector<CaptureSourceRow> rows;
	for (const auto& monitor : Win32Helper::GetDisplayMonitors()) {
		constexpr std::wstring_view gdiPrefix = LR"(\\.\DISPLAY)";
		const std::wstring_view device = monitor.gdiDeviceName;
		const std::wstring label = device.starts_with(gdiPrefix)
			? L"#" + std::wstring(device.substr(gdiPrefix.size())) : std::wstring(device);
		const SIZE size = Win32Helper::GetSizeOfRect(monitor.rect);
		rows.push_back({ monitor.deviceId, hstring(monitor.friendlyName),
			hstring(fmt::format(L"{}  ·  {} × {}", label, size.cx, size.cy)) });
	}
	return rows;
}

PivotItem CaptureSourceTab(const ListView& list, const std::vector<CaptureSourceRow>& rows,
	const hstring& title, const hstring& unavailable) {
	PivotItem tab;
	tab.Header(box_value(title));
	if (rows.empty()) {
		TextBlock message;
		message.Text(unavailable);
		message.TextWrapping(TextWrapping::Wrap);
		tab.Content(message);
		return tab;
	}

	list.SelectionMode(ListViewSelectionMode::Single);
	Automation::AutomationProperties::SetName(list, title);
	for (const auto& row : rows) {
		StackPanel label;
		TextBlock name;
		name.Text(row.name);
		name.TextTrimming(TextTrimming::CharacterEllipsis);
		label.Children().Append(name);
		if (!row.detail.empty()) {
			TextBlock detail;
			detail.Text(row.detail);
			detail.TextTrimming(TextTrimming::CharacterEllipsis);
			detail.FontSize(12);
			detail.Opacity(0.75);
			label.Children().Append(detail);
		}
		ListViewItem item;
		item.HorizontalContentAlignment(HorizontalAlignment::Stretch);
		item.Content(label);
		const hstring caption = row.detail.empty() ? row.name : row.name + L" · " + row.detail;
		Automation::AutomationProperties::SetName(item, caption);
		ToolTipService::SetToolTip(item, box_value(caption));
		list.Items().Append(item);
	}
	tab.Content(list);
	return tab;
}

}

void HomePage::InitializeComponent() {
	HomePageT::InitializeComponent();
	_captureSourceStateChanged = ScalingService::Get().IsScalingChanged(auto_revoke,
		[this](bool) { _UpdateCaptureSourceCard(); });
	_UpdateCaptureSourceCard();
}

void HomePage::_UpdateCaptureSourceCard() {
	const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const auto& service = ScalingService::Get();
	const bool manual = service.IsManualCaptureActive();
	const bool busy = service.IsScaling();
	CaptureSourceButton().Content(box_value(loader.GetString(manual ? L"Home_CaptureSource_Stop" : L"Home_CaptureSource_Choose")));
	CaptureSourceButton().IsEnabled(manual || !busy);
	CaptureSourceCard().Description(box_value(loader.GetString(manual ? L"Home_CaptureSource_Running" :
		(busy ? L"Home_CaptureSource_Busy" : L"Home_CaptureSource_Description"))));
}

fire_and_forget HomePage::CaptureSourceButton_Click(IInspectable const&, RoutedEventArgs const&) {
	const auto lifetime = get_strong();
	try {
		auto& service = ScalingService::Get();
		if (service.IsManualCaptureActive()) {
			service.StopManualCapture();
			_UpdateCaptureSourceCard();
			co_return;
		}
		const auto xamlRoot = XamlRoot();
		if (service.IsScaling() || !xamlRoot || ContentDialogHelper::IsAnyDialogOpen()) co_return;
		_UpdateCaptureSourceCard();

		const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
		const auto windows = GetCaptureWindows();
		const auto displays = GetCaptureDisplays();
		ListView windowList, displayList;
		Pivot picker;
		picker.Items().Append(CaptureSourceTab(windowList, windows, loader.GetString(L"Home_CaptureSource_Windows"),
			loader.GetString(L"Home_CaptureSource_NoWindows")));
		picker.Items().Append(CaptureSourceTab(displayList, displays, loader.GetString(L"Home_CaptureSource_Displays"),
			loader.GetString(L"Home_CaptureSource_NoDisplays")));
		picker.SelectedIndex(windows.empty() ? 1 : 0);

		ComboBox output;
		output.Header(box_value(loader.GetString(L"Home_CaptureSource_OutputDisplay")));
		output.HorizontalAlignment(HorizontalAlignment::Stretch);
		output.Items().Append(box_value(loader.GetString(L"Home_CaptureSource_Auto")));
		for (const auto& display : displays) {
			output.Items().Append(box_value(display.name + L" · " + display.detail));
		}
		output.SelectedIndex(0);
		const auto outputOpened = output.DropDownOpened(auto_revoke,
			[](const auto& sender, const auto&) { ControlHelper::ComboBox_DropDownOpened(sender); });

		TextBlock summary;
		summary.TextWrapping(TextWrapping::Wrap);
		Automation::AutomationProperties::SetLiveSetting(summary, Automation::Peers::AutomationLiveSetting::Polite);
		StackPanel content;
		content.Spacing(10);
		content.Children().Append(picker);
		content.Children().Append(output);
		content.Children().Append(summary);
		ScrollViewer viewport;
		viewport.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
		viewport.Content(content);

		ContentDialog dialog;
		dialog.XamlRoot(xamlRoot);
		dialog.Language(Language());
		dialog.RequestedTheme(ActualTheme());
		dialog.Title(box_value(loader.GetString(L"Home_CaptureSource/Header")));
		dialog.Content(viewport);
		dialog.CloseButtonText(loader.GetString(L"ShortcutDialog_Cancel"));
		dialog.PrimaryButtonText(loader.GetString(L"Home_CaptureSource_Enable"));
		dialog.DefaultButton(ContentDialogButton::Primary);

		const auto selectedSource = [&]() -> const ManualCaptureSource* {
			const bool displayTab = picker.SelectedIndex() == 1;
			const int index = displayTab ? displayList.SelectedIndex() : windowList.SelectedIndex();
			const auto& rows = displayTab ? displays : windows;
			return index >= 0 && size_t(index) < rows.size() ? &rows[index].source : nullptr;
		};
		const auto outputId = [&]() -> std::wstring_view {
			const int index = output.SelectedIndex();
			if (picker.SelectedIndex() != 1 || index <= 0 || size_t(index) > displays.size()) return {};
			return std::get<std::wstring>(displays[index - 1].source);
		};
		const auto update = [&](const auto&, const auto&) {
			const ManualCaptureSource* source = selectedSource();
			const ManualCapturePreview preview = source ? service.PreviewManualCapture(*source, outputId()) : ManualCapturePreview{};
			output.Visibility(source && picker.SelectedIndex() == 1 && displays.size() > 1
				? Visibility::Visible : Visibility::Collapsed);
			summary.Visibility(source ? Visibility::Visible : Visibility::Collapsed);
			dialog.IsPrimaryButtonEnabled(preview.valid && !service.IsScaling() && !service.IsManualCaptureActive());
			if (!source) return;
			if (!preview.valid) {
				summary.Text(loader.GetString(L"Home_CaptureSource_Unavailable"));
				return;
			}
			std::wstring outputText(loader.GetString(preview.windowed ? L"Home_CaptureSource_Windowed" : L"Home_CaptureSource_Fullscreen"));
			if (!preview.outputDisplay.empty()) outputText += L" · " + preview.outputDisplay;
			summary.Text(hstring(fmt::format(L"{}  ·  {}\n{}  ·  {}",
				loader.GetString(L"Home_CaptureSource_EffectGroup").c_str(), preview.effectGroup,
				loader.GetString(L"Home_CaptureSource_Output").c_str(), outputText)));
		};
		const auto resize = [&](const auto&, const auto&) {
			const double height = xamlRoot.Size().Height;
			picker.Height(std::clamp(height - 246.0, 100.0, 250.0));
			viewport.MaxHeight(std::clamp(height - 120.0, 140.0, 440.0));
		};
		const auto windowChanged = windowList.SelectionChanged(auto_revoke, update);
		const auto displayChanged = displayList.SelectionChanged(auto_revoke, update);
		const auto outputChanged = output.SelectionChanged(auto_revoke, update);
		const auto tabChanged = picker.SelectionChanged(auto_revoke, update);
		const auto rootChanged = xamlRoot.Changed(auto_revoke, resize);
		update(nullptr, nullptr);
		resize(nullptr, nullptr);

		if (co_await ContentDialogHelper::ShowAsync(dialog) != ContentDialogResult::Primary) co_return;
		const ManualCaptureSource* source = selectedSource();
		if (source && service.StartManualCapture(*source, outputId())) {
			_UpdateCaptureSourceCard();
		} else {
			CaptureSourceCard().Description(box_value(loader.GetString(L"Home_CaptureSource_StartFailed")));
		}
	} catch (...) {
		Logger::Get().Error("Failed to select a manual capture source");
	}
}

void HomePage::TimerSlider_Loaded(IInspectable const& sender, RoutedEventArgs const&) const {
	// 修正 Slider 中 Tooltip 的主题
	XamlHelper::UpdateThemeOfTooltips(sender.try_as<DependencyObject>(), ActualTheme());
}

void HomePage::NumberBox_Loaded(IInspectable const& sender, RoutedEventArgs const&) const {
	ControlHelper::NumberBox_Loaded(sender);
}

void HomePage::ComboBox_DropDownOpened(IInspectable const& sender, IInspectable const&) const {
	ControlHelper::ComboBox_DropDownOpened(sender);
}

void HomePage::InfoBar_SizeChanged(IInspectable const& sender, SizeChangedEventArgs const&) const {
	// 修复 InfoBar 中 Tooltip 的主题
	XamlHelper::UpdateThemeOfTooltips(sender.try_as<DependencyObject>(), ActualTheme());
}

}
