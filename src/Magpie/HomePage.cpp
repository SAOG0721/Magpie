#include "pch.h"
#include "HomePage.h"
#if __has_include("HomePage.g.cpp")
#include "HomePage.g.cpp"
#endif
#include "App.h"
#include "AppSettings.h"
#include "AppXReader.h"
#include "CommonSharedConstants.h"
#include "ContentDialogHelper.h"
#include "ControlHelper.h"
#include "IconHelper.h"
#include "MainWindow.h"
#include "ProfileService.h"
#include "ScalingMode.h"
#include "ScalingService.h"
#include "SourceWindowRelations.h"
#include "StrHelper.h"
#include "Win32Helper.h"
#include "WindowHelper.h"
#include "XamlHelper.h"
#include <dwmapi.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>

using namespace ::Magpie;
using namespace winrt::Windows::Graphics::Imaging;
using namespace winrt::Windows::UI::Xaml::Media::Imaging;

namespace winrt::Magpie::implementation {

namespace {

struct CaptureSourceRow {
	ManualCaptureSource source;
	hstring name;
	hstring detail;
	hstring searchBlob;
	bool isPrimary = false;
	HWND hwnd = nullptr;
	std::wstring displayId;
};

static std::wstring BuildLowerSearch(std::wstring_view a, std::wstring_view b) {
	std::wstring combined(a);
	combined.push_back(L' ');
	combined.append(b);
	StrHelper::ToLowerCase(combined);
	return combined;
}

std::vector<CaptureSourceRow> GetCaptureWindows() {
	const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const hstring defaultProfileName = loader.GetString(L"Root_Defaults/Content");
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

		const std::wstring exe = Win32Helper::GetWindowExeName(window);
		const Profile* profile = ProfileService::Get().GetProfileForWindow(window, false);
		const std::wstring profileLabel = (profile && !profile->name.empty())
			? profile->name : std::wstring(defaultProfileName);
		const std::wstring detail = exe.empty()
			? profileLabel
			: fmt::format(L"{}  ·  {}", exe, profileLabel);

		rows.push_back({
			identity,
			hstring(title),
			hstring(detail),
			hstring(BuildLowerSearch(title, exe)),
			false,
			window,
			{}
		});
	}
	std::stable_sort(rows.begin(), rows.end(), [](const CaptureSourceRow& left, const CaptureSourceRow& right) {
		return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | NORM_IGNOREWIDTH | NORM_LINGUISTIC_CASING,
			left.name.c_str(), int(left.name.size()), right.name.c_str(), int(right.name.size()),
			nullptr, nullptr, 0) == CSTR_LESS_THAN;
	});
	return rows;
}

std::vector<CaptureSourceRow> GetCaptureDisplays() {
	const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const hstring primaryBadge = loader.GetString(L"Home_CaptureSource_PrimaryBadge");
	std::vector<CaptureSourceRow> rows;
	for (const auto& monitor : Win32Helper::GetDisplayMonitors()) {
		constexpr std::wstring_view gdiPrefix = LR"(\\.\DISPLAY)";
		const std::wstring_view device = monitor.gdiDeviceName;
		const std::wstring label = device.starts_with(gdiPrefix)
			? L"#" + std::wstring(device.substr(gdiPrefix.size())) : std::wstring(device);
		const SIZE size = Win32Helper::GetSizeOfRect(monitor.rect);
		std::wstring detail = fmt::format(L"{}  ·  {} × {}", label, size.cx, size.cy);
		if (monitor.isPrimary) {
			detail += L"  ·  ";
			detail += primaryBadge;
		}
		rows.push_back({
			monitor.deviceId,
			hstring(monitor.friendlyName),
			hstring(detail),
			hstring(BuildLowerSearch(monitor.friendlyName, detail)),
			monitor.isPrimary,
			nullptr,
			monitor.deviceId
		});
	}
	return rows;
}

fire_and_forget LoadWindowIconAsync(HWND hwnd, Border iconHost, uint32_t generation,
	std::shared_ptr<uint32_t> activeGeneration, bool isLightTheme, uint32_t dpi) {
	if (!hwnd || !iconHost) co_return;
	auto weakHost = make_weak(iconHost);
	co_await resume_background();

	if (generation != *activeGeneration) co_return;

	SoftwareBitmap iconBitmap{ nullptr };
	const uint32_t iconSize = static_cast<uint32_t>(std::lround(20.0 * dpi / double(USER_DEFAULT_SCREEN_DPI)));
	AppXReader appxReader;
	if (appxReader.Initialize(hwnd)) {
		auto uwpIcon = appxReader.GetIcon(iconSize, isLightTheme, true);
		if (uwpIcon.index() == 1) {
			iconBitmap = std::get<1>(uwpIcon);
		}
	} else {
		iconBitmap = IconHelper::ExtractIconFormWnd(hwnd, iconSize);
	}

	if (!iconBitmap || generation != *activeGeneration) co_return;

	co_await App::Get().Dispatcher();
	if (generation != *activeGeneration) co_return;
	if (auto host = weakHost.get()) {
		SoftwareBitmapSource source;
		co_await source.SetBitmapAsync(iconBitmap);
		if (generation != *activeGeneration) co_return;
		MUXC::ImageIcon image;
		image.Width(20);
		image.Height(20);
		image.Source(source);
		host.Child(image);
	}
}

hstring BlockReasonText(const ResourceLoader& loader, ManualCaptureBlockReason reason) {
	const wchar_t* key = L"Home_CaptureSource_Unavailable";
	switch (reason) {
	case ManualCaptureBlockReason::WindowUnavailable: key = L"Home_CaptureSource_Block_WindowUnavailable"; break;
	case ManualCaptureBlockReason::DisplayUnavailable: key = L"Home_CaptureSource_Block_DisplayUnavailable"; break;
	case ManualCaptureBlockReason::NoEffectGroup: key = L"Home_CaptureSource_Block_NoEffectGroup"; break;
	case ManualCaptureBlockReason::EmptyEffectGroup: key = L"Home_CaptureSource_Block_EmptyEffectGroup"; break;
	case ManualCaptureBlockReason::ConflictingFrameGen: key = L"Home_CaptureSource_Block_ConflictingFrameGen"; break;
	case ManualCaptureBlockReason::UnknownEffect: key = L"Home_CaptureSource_Block_UnknownEffect"; break;
	case ManualCaptureBlockReason::HdrInvalid: key = L"Home_CaptureSource_Block_HdrInvalid"; break;
	case ManualCaptureBlockReason::WindowedBlockedBy3DGameMode: key = L"Home_CaptureSource_Block_Windowed3D"; break;
	case ManualCaptureBlockReason::WindowedBlockedByDesktopDuplication: key = L"Home_CaptureSource_Block_WindowedDda"; break;
	case ManualCaptureBlockReason::WindowedMaximized: key = L"Home_CaptureSource_Block_WindowedMaximized"; break;
	case ManualCaptureBlockReason::SelfCaptureUnsupported: key = L"Home_CaptureSource_Block_SelfCapture"; break;
	case ManualCaptureBlockReason::Busy: key = L"Home_CaptureSource_Busy"; break;
	default: break;
	}
	return loader.GetString(key);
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
	const auto info = service.ManualCaptureInfo();
	const bool busy = service.IsScaling();
	if (info.stopping) {
		CaptureSourceButton().Content(box_value(loader.GetString(L"Home_CaptureSource_Stopping")));
		CaptureSourceButton().IsEnabled(false);
		CaptureSourceCard().Description(box_value(loader.GetString(L"Home_CaptureSource_StoppingDesc")));
	} else if (info.active) {
		CaptureSourceButton().Content(box_value(loader.GetString(L"Home_CaptureSource_Stop")));
		CaptureSourceButton().IsEnabled(true);
		const std::wstring modeText = info.isDisplay
			? std::wstring(loader.GetString(L"Home_CaptureSource_Displays"))
			: std::wstring(loader.GetString(info.windowed ? L"Home_CaptureSource_Windowed" : L"Home_CaptureSource_Fullscreen"));
		std::wstring desc = fmt::format(L"{}  ·  {}  ·  {}", info.sourceName, modeText, info.effectGroup);
		if (!info.outputDisplay.empty()) {
			desc += L"  ->  " + info.outputDisplay;
		}
		CaptureSourceCard().Description(box_value(hstring(desc)));
	} else {
		CaptureSourceButton().Content(box_value(loader.GetString(L"Home_CaptureSource_Choose")));
		CaptureSourceButton().IsEnabled(!busy);
		CaptureSourceCard().Description(box_value(loader.GetString(
			busy ? L"Home_CaptureSource_Busy" : L"Home_CaptureSource_Description")));
	}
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
		std::vector<CaptureSourceRow> allWindows = GetCaptureWindows();
		std::vector<CaptureSourceRow> allDisplays = GetCaptureDisplays();
		std::vector<const CaptureSourceRow*> filteredRows;

		bool isDisplayTab = allWindows.empty();
		HWND selectedHwnd = nullptr;
		std::wstring selectedDisplayId;
		std::optional<bool> windowedOverride;
		bool suppressSelection = false;
		bool suppressModeToggle = false;
		bool activatedByDoubleClick = false;
		auto generation = std::make_shared<uint32_t>(0);

		Primitives::ToggleButton windowsTab, displaysTab;
		windowsTab.Content(box_value(hstring(fmt::format(L"{} ({})",
			std::wstring_view(loader.GetString(L"Home_CaptureSource_Windows")), allWindows.size()))));
		displaysTab.Content(box_value(hstring(fmt::format(L"{} ({})",
			std::wstring_view(loader.GetString(L"Home_CaptureSource_Displays")), allDisplays.size()))));
		windowsTab.IsChecked(!isDisplayTab);
		displaysTab.IsChecked(isDisplayTab);

		StackPanel tabStrip;
		tabStrip.Orientation(Orientation::Horizontal);
		tabStrip.Spacing(4);
		tabStrip.Children().Append(windowsTab);
		tabStrip.Children().Append(displaysTab);

		TextBox searchBox;
		searchBox.PlaceholderText(loader.GetString(L"Home_CaptureSource_SearchPlaceholder"));
		searchBox.MinWidth(160);
		searchBox.HorizontalAlignment(HorizontalAlignment::Stretch);

		Button refreshButton;
		FontIcon refreshIcon;
		refreshIcon.Glyph(L"\uE72C");
		refreshIcon.FontSize(14);
		refreshButton.Content(refreshIcon);
		refreshButton.Width(34);
		refreshButton.Height(32);
		refreshButton.Padding(Thickness{ 0 });
		ToolTipService::SetToolTip(refreshButton, box_value(loader.GetString(L"Home_CaptureSource_Refresh")));
		Automation::AutomationProperties::SetName(refreshButton, loader.GetString(L"Home_CaptureSource_Refresh"));

		Grid headerGrid;
		headerGrid.ColumnSpacing(8);
		ColumnDefinition col0, col1, col2;
		col0.Width(GridLengthHelper::Auto());
		col1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
		col2.Width(GridLengthHelper::Auto());
		headerGrid.ColumnDefinitions().Append(col0);
		headerGrid.ColumnDefinitions().Append(col1);
		headerGrid.ColumnDefinitions().Append(col2);
		Grid::SetColumn(tabStrip, 0);
		Grid::SetColumn(searchBox, 1);
		Grid::SetColumn(refreshButton, 2);
		headerGrid.Children().Append(tabStrip);
		headerGrid.Children().Append(searchBox);
		headerGrid.Children().Append(refreshButton);

		ListView listView;
		listView.SelectionMode(ListViewSelectionMode::Single);
		listView.BorderThickness(Thickness{ 1 });
		if (auto borderBrush = Application::Current().Resources().TryLookup(box_value(L"CardStrokeColorDefaultBrush")).try_as<Media::Brush>()) {
			listView.BorderBrush(borderBrush);
		}
		listView.CornerRadius(CornerRadiusHelper::FromUniformRadius(4));

		TextBlock emptyText;
		emptyText.TextWrapping(TextWrapping::Wrap);
		emptyText.HorizontalAlignment(HorizontalAlignment::Center);
		emptyText.VerticalAlignment(VerticalAlignment::Center);
		emptyText.Opacity(0.7);
		emptyText.Visibility(Visibility::Collapsed);

		Grid listContainer;
		listContainer.Children().Append(listView);
		listContainer.Children().Append(emptyText);

		// Window mode controls
		TextBlock windowModeLabel;
		windowModeLabel.Text(loader.GetString(L"Home_CaptureSource_LaunchMode"));
		windowModeLabel.VerticalAlignment(VerticalAlignment::Center);
		RadioButton fullscreenRadio, windowedRadio;
		fullscreenRadio.GroupName(L"CaptureMode");
		windowedRadio.GroupName(L"CaptureMode");
		fullscreenRadio.Content(box_value(loader.GetString(L"Home_CaptureSource_Fullscreen")));
		windowedRadio.Content(box_value(loader.GetString(L"Home_CaptureSource_Windowed")));

		StackPanel windowModePanel;
		windowModePanel.Orientation(Orientation::Horizontal);
		windowModePanel.Spacing(12);
		windowModePanel.Children().Append(windowModeLabel);
		windowModePanel.Children().Append(fullscreenRadio);
		windowModePanel.Children().Append(windowedRadio);

		// Display options: Effect group + Output display
		ComboBox effectGroupCombo;
		effectGroupCombo.Header(box_value(loader.GetString(L"Home_CaptureSource_EffectGroup")));
		effectGroupCombo.HorizontalAlignment(HorizontalAlignment::Stretch);
		const auto& scalingModes = AppSettings::Get().ScalingModes();
		for (const auto& sm : scalingModes) {
			effectGroupCombo.Items().Append(box_value(hstring(sm.name)));
		}
		const int defaultScalingMode = ProfileService::Get().DefaultProfile().scalingMode;
		if (defaultScalingMode >= 0 && size_t(defaultScalingMode) < scalingModes.size()) {
			effectGroupCombo.SelectedIndex(defaultScalingMode);
		} else if (!scalingModes.empty()) {
			effectGroupCombo.SelectedIndex(0);
		}
		const auto effectComboOpened = effectGroupCombo.DropDownOpened(auto_revoke,
			[](const auto& s, const auto&) { ControlHelper::ComboBox_DropDownOpened(s); });

		ComboBox outputCombo;
		outputCombo.Header(box_value(loader.GetString(L"Home_CaptureSource_OutputDisplay")));
		outputCombo.HorizontalAlignment(HorizontalAlignment::Stretch);
		const auto outputOpened = outputCombo.DropDownOpened(auto_revoke,
			[](const auto& s, const auto&) { ControlHelper::ComboBox_DropDownOpened(s); });

		auto populateOutputCombo = [&]() {
			outputCombo.Items().Clear();
			outputCombo.Items().Append(box_value(loader.GetString(L"Home_CaptureSource_Auto")));
			for (const auto& display : allDisplays) {
				outputCombo.Items().Append(box_value(display.name + L" · " + display.detail));
			}
			outputCombo.SelectedIndex(0);
		};
		populateOutputCombo();

		Grid displayOptionsGrid;
		displayOptionsGrid.ColumnSpacing(12);
		ColumnDefinition dcol0, dcol1;
		dcol0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
		dcol1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
		displayOptionsGrid.ColumnDefinitions().Append(dcol0);
		displayOptionsGrid.ColumnDefinitions().Append(dcol1);
		Grid::SetColumn(effectGroupCombo, 0);
		Grid::SetColumn(outputCombo, 1);
		displayOptionsGrid.Children().Append(effectGroupCombo);
		displayOptionsGrid.Children().Append(outputCombo);

		MUXC::InfoBar blockerInfoBar;
		blockerInfoBar.IsClosable(false);
		blockerInfoBar.Severity(MUXC::InfoBarSeverity::Warning);
		blockerInfoBar.IsOpen(false);

		TextBlock summaryText;
		summaryText.TextWrapping(TextWrapping::Wrap);
		summaryText.Opacity(0.85);
		Automation::AutomationProperties::SetLiveSetting(summaryText, Automation::Peers::AutomationLiveSetting::Polite);

		StackPanel content;
		content.Spacing(12);
		content.Children().Append(headerGrid);
		content.Children().Append(listContainer);
		content.Children().Append(windowModePanel);
		content.Children().Append(displayOptionsGrid);
		content.Children().Append(blockerInfoBar);
		content.Children().Append(summaryText);

		ContentDialog dialog;
		dialog.XamlRoot(xamlRoot);
		dialog.Language(Language());
		dialog.RequestedTheme(ActualTheme());
		dialog.Title(box_value(loader.GetString(L"Home_CaptureSource/Header")));
		dialog.Content(content);
		dialog.CloseButtonText(loader.GetString(L"ShortcutDialog_Cancel"));
		dialog.PrimaryButtonText(loader.GetString(L"Home_CaptureSource_Enable"));
		dialog.DefaultButton(ContentDialogButton::Primary);

		auto currentSource = [&]() -> const ManualCaptureSource* {
			const int idx = listView.SelectedIndex();
			return (idx >= 0 && size_t(idx) < filteredRows.size()) ? &filteredRows[idx]->source : nullptr;
		};
		auto currentOptions = [&]() -> ManualCaptureOptions {
			ManualCaptureOptions opts{};
			if (isDisplayTab) {
				const int outIdx = outputCombo.SelectedIndex();
				if (outIdx > 0 && size_t(outIdx - 1) < allDisplays.size()) {
					opts.outputDisplayId = allDisplays[outIdx - 1].displayId;
				}
				const int modeIdx = effectGroupCombo.SelectedIndex();
				if (modeIdx >= 0 && size_t(modeIdx) < scalingModes.size()) {
					opts.scalingModeOverride = modeIdx;
				}
			} else {
				opts.windowedOverride = windowedOverride;
			}
			return opts;
		};

		auto updatePreview = [&]() {
			const ManualCaptureSource* source = currentSource();
			windowModePanel.Visibility(!isDisplayTab && source ? Visibility::Visible : Visibility::Collapsed);
			displayOptionsGrid.Visibility(isDisplayTab && source ? Visibility::Visible : Visibility::Collapsed);

			if (!source) {
				blockerInfoBar.IsOpen(false);
				summaryText.Visibility(Visibility::Collapsed);
				dialog.IsPrimaryButtonEnabled(false);
				return;
			}

			const ManualCapturePreview preview = service.PreviewManualCapture(*source, currentOptions());
			if (!isDisplayTab) {
				suppressModeToggle = true;
				fullscreenRadio.IsEnabled(preview.canUseFullscreen);
				windowedRadio.IsEnabled(preview.canUseWindowed);
				fullscreenRadio.IsChecked(!preview.windowed);
				windowedRadio.IsChecked(preview.windowed);
				suppressModeToggle = false;
			}

			dialog.IsPrimaryButtonEnabled(preview.valid && !service.IsScaling() && !service.IsManualCaptureActive());
			if (!preview.valid) {
				blockerInfoBar.Title(BlockReasonText(loader, preview.blockReason));
				blockerInfoBar.IsOpen(true);
				summaryText.Visibility(Visibility::Collapsed);
			} else {
				blockerInfoBar.IsOpen(false);
				summaryText.Visibility(Visibility::Visible);
				std::wstring outputText(loader.GetString(preview.windowed ? L"Home_CaptureSource_Windowed" : L"Home_CaptureSource_Fullscreen"));
				if (!preview.outputDisplay.empty()) outputText += L"  ->  " + preview.outputDisplay;
				summaryText.Text(hstring(fmt::format(L"{}: {}  ·  {}: {}",
					std::wstring_view(loader.GetString(L"Home_CaptureSource_EffectGroup")), preview.effectGroup,
					std::wstring_view(loader.GetString(L"Home_CaptureSource_Output")), outputText)));
			}
		};

		auto rebuildList = [&]() {
			suppressSelection = true;
			const uint32_t gen = ++(*generation);
			listView.Items().Clear();
			filteredRows.clear();

			std::wstring query(searchBox.Text());
			StrHelper::Trim(query);
			StrHelper::ToLowerCase(query);

			const auto& sourceRows = isDisplayTab ? allDisplays : allWindows;
			const bool isLight = App::Get().IsLightTheme();
			const uint32_t dpi = App::Get().MainWindow().CurrentDpi();

			int restoreIdx = -1;
			for (const auto& row : sourceRows) {
				if (!query.empty() && std::wstring_view(row.searchBlob).find(query) == std::wstring_view::npos) {
					continue;
				}
				const int rowIdx = static_cast<int>(filteredRows.size());
				filteredRows.push_back(&row);
				if ((!isDisplayTab && row.hwnd == selectedHwnd) ||
					(isDisplayTab && !selectedDisplayId.empty() && row.displayId == selectedDisplayId)) {
					restoreIdx = rowIdx;
				}

				Grid rowGrid;
				rowGrid.ColumnSpacing(10);
				rowGrid.Padding(Thickness{ 0, 4, 0, 4 });
				ColumnDefinition rc0, rc1;
				rc0.Width(GridLengthHelper::FromPixels(24));
				rc1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
				rowGrid.ColumnDefinitions().Append(rc0);
				rowGrid.ColumnDefinitions().Append(rc1);

				Border iconHost;
				iconHost.Width(20);
				iconHost.Height(20);
				iconHost.VerticalAlignment(VerticalAlignment::Center);
				FontIcon fallbackIcon;
				fallbackIcon.Glyph(isDisplayTab ? L"\uE7F4" : L"\uE737");
				fallbackIcon.FontSize(16);
				iconHost.Child(fallbackIcon);
				if (!isDisplayTab && row.hwnd) {
					LoadWindowIconAsync(row.hwnd, iconHost, gen, generation, isLight, dpi);
				}

				StackPanel textPanel;
				textPanel.Spacing(2);
				TextBlock titleBlock;
				titleBlock.Text(row.name);
				titleBlock.TextTrimming(TextTrimming::CharacterEllipsis);
				TextBlock detailBlock;
				detailBlock.Text(row.detail);
				detailBlock.TextTrimming(TextTrimming::CharacterEllipsis);
				detailBlock.FontSize(12);
				detailBlock.Opacity(0.75);
				textPanel.Children().Append(titleBlock);
				textPanel.Children().Append(detailBlock);

				Grid::SetColumn(iconHost, 0);
				Grid::SetColumn(textPanel, 1);
				rowGrid.Children().Append(iconHost);
				rowGrid.Children().Append(textPanel);

				ListViewItem item;
				item.HorizontalContentAlignment(HorizontalAlignment::Stretch);
				item.Content(rowGrid);
				const hstring caption = row.name + L" · " + row.detail;
				Automation::AutomationProperties::SetName(item, caption);
				ToolTipService::SetToolTip(item, box_value(caption));
				listView.Items().Append(item);
			}

			if (filteredRows.empty()) {
				emptyText.Text(loader.GetString(!query.empty()
					? L"Home_CaptureSource_NoMatches"
					: (isDisplayTab ? L"Home_CaptureSource_NoDisplays" : L"Home_CaptureSource_NoWindows")));
				emptyText.Visibility(Visibility::Visible);
			} else {
				emptyText.Visibility(Visibility::Collapsed);
				if (restoreIdx < 0) restoreIdx = 0;
				listView.SelectedIndex(restoreIdx);
				if (isDisplayTab) selectedDisplayId = filteredRows[restoreIdx]->displayId;
				else selectedHwnd = filteredRows[restoreIdx]->hwnd;
			}
			suppressSelection = false;
			updatePreview();
		};

		const auto sizeDialog = [&](const auto&, const auto&) {
			const double height = xamlRoot.Size().Height;
			const double width = xamlRoot.Size().Width;
			content.Width(std::clamp(width - 96.0, 360.0, 520.0));
			listContainer.Height(std::clamp(height - 320.0, 180.0, 280.0));
		};

		const auto winTabRevoker = windowsTab.Click(auto_revoke, [&](const auto&, const auto&) {
			if (!isDisplayTab) { windowsTab.IsChecked(true); return; }
			isDisplayTab = false;
			windowsTab.IsChecked(true);
			displaysTab.IsChecked(false);
			windowedOverride.reset();
			rebuildList();
		});
		const auto dispTabRevoker = displaysTab.Click(auto_revoke, [&](const auto&, const auto&) {
			if (isDisplayTab) { displaysTab.IsChecked(true); return; }
			isDisplayTab = true;
			windowsTab.IsChecked(false);
			displaysTab.IsChecked(true);
			outputCombo.SelectedIndex(0);
			rebuildList();
		});
		const auto searchRevoker = searchBox.TextChanged(auto_revoke, [&](const auto&, const auto&) {
			rebuildList();
		});
		const auto refreshRevoker = refreshButton.Click(auto_revoke, [&](const auto&, const auto&) {
			allWindows = GetCaptureWindows();
			allDisplays = GetCaptureDisplays();
			windowsTab.Content(box_value(hstring(fmt::format(L"{} ({})",
				std::wstring_view(loader.GetString(L"Home_CaptureSource_Windows")), allWindows.size()))));
			displaysTab.Content(box_value(hstring(fmt::format(L"{} ({})",
				std::wstring_view(loader.GetString(L"Home_CaptureSource_Displays")), allDisplays.size()))));
			suppressSelection = true;
			populateOutputCombo();
			suppressSelection = false;
			rebuildList();
		});
		const auto selRevoker = listView.SelectionChanged(auto_revoke, [&](const auto&, const auto&) {
			if (suppressSelection) return;
			const int idx = listView.SelectedIndex();
			if (idx >= 0 && size_t(idx) < filteredRows.size()) {
				if (isDisplayTab) {
					if (selectedDisplayId != filteredRows[idx]->displayId) {
						selectedDisplayId = filteredRows[idx]->displayId;
						suppressSelection = true;
						outputCombo.SelectedIndex(0); // auto-reset output display when changing source display
						suppressSelection = false;
					}
				} else {
					selectedHwnd = filteredRows[idx]->hwnd;
					windowedOverride.reset();
				}
			}
			updatePreview();
		});
		const auto dblRevoker = listView.DoubleTapped(auto_revoke, [&](const auto&, const auto&) {
			if (const auto* source = currentSource()) {
				if (service.PreviewManualCapture(*source, currentOptions()).valid) {
					activatedByDoubleClick = true;
					dialog.Hide();
				}
			}
		});
		const auto fullRevoker = fullscreenRadio.Checked(auto_revoke, [&](const auto&, const auto&) {
			if (suppressModeToggle) return;
			windowedOverride = false;
			updatePreview();
		});
		const auto winRevoker = windowedRadio.Checked(auto_revoke, [&](const auto&, const auto&) {
			if (suppressModeToggle) return;
			windowedOverride = true;
			updatePreview();
		});
		const auto effectRevoker = effectGroupCombo.SelectionChanged(auto_revoke, [&](const auto&, const auto&) {
			if (!suppressSelection) updatePreview();
		});
		const auto outputRevoker = outputCombo.SelectionChanged(auto_revoke, [&](const auto&, const auto&) {
			if (!suppressSelection) updatePreview();
		});
		const auto rootRevoker = xamlRoot.Changed(auto_revoke, sizeDialog);

		sizeDialog(nullptr, nullptr);
		rebuildList();

		const auto result = co_await ContentDialogHelper::ShowAsync(dialog);
		if (result != ContentDialogResult::Primary && !activatedByDoubleClick) co_return;
		const ManualCaptureSource* source = currentSource();
		if (source && service.StartManualCapture(*source, currentOptions())) {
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

void HomePage::InfoBar_SizeChanged(IInspectable const& sender, SizeChangedEventArgs const&) const {
	// 修复 InfoBar 中 Tooltip 的主题
	XamlHelper::UpdateThemeOfTooltips(sender.try_as<DependencyObject>(), ActualTheme());
}

}
