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
#include "ProfileScalingModePicker.h"
#include "ProfileService.h"
#include "RegionPickerService.h"
#include "RootPage.h"
#include "ScalingMode.h"
#include "ScalingService.h"
#include "SourceWindowRelations.h"
#include "StrHelper.h"
#include "Win32Helper.h"
#include "WindowHelper.h"
#include "WrapPanel.h"
#include "XamlHelper.h"
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <unordered_map>
#include <winrt/Windows.UI.h>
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
	std::wstring displayBadgeNumber;
};

static std::wstring StripTrailingColon(std::wstring_view text) {
	while (!text.empty() && (text.back() == L':' || text.back() == L'：' || text.back() == L' ')) {
		text.remove_suffix(1);
	}
	return std::wstring(text);
}

static FrameworkElement FindNamedVisualChild(DependencyObject const& root, std::wstring_view name) {
	if (!root) return nullptr;
	const int count = Media::VisualTreeHelper::GetChildrenCount(root);
	for (int i = 0; i < count; ++i) {
		auto child = Media::VisualTreeHelper::GetChild(root, i);
		if (auto fe = child.try_as<FrameworkElement>(); fe && fe.Name() == name) {
			return fe;
		}
		if (auto found = FindNamedVisualChild(child, name)) {
			return found;
		}
	}
	return nullptr;
}

static std::wstring FormatRefreshRate(double hz) {
	if (!std::isfinite(hz) || hz <= 0.5) return {};
	if (std::abs(hz - std::round(hz)) < 0.15) {
		return fmt::format(L"{:.0f} Hz", std::round(hz));
	}
	return fmt::format(L"{:.2f} Hz", hz);
}

static std::wstring ExtractDisplayNumberLabel(std::wstring_view gdiDeviceName, size_t fallbackIndex) {
	constexpr std::wstring_view gdiPrefix = LR"(\\.\DISPLAY)";
	if (gdiDeviceName.starts_with(gdiPrefix)) {
		std::wstring suffix(gdiDeviceName.substr(gdiPrefix.size()));
		if (!suffix.empty()) return suffix;
	}
	return std::to_wstring(fallbackIndex + 1);
}

class DisplayIdentifyOverlay {
public:
	~DisplayIdentifyOverlay() noexcept {
		Dismiss();
	}

	void Show(const std::vector<Win32Helper::DisplayMonitorInfo>& monitors) {
		Dismiss();
		if (monitors.empty()) return;

		_EnsureClass();

		for (size_t i = 0; i < monitors.size(); ++i) {
			const auto& monitor = monitors[i];
			MONITORINFO mi{ sizeof(mi) };
			if (!GetMonitorInfoW(monitor.handle, &mi)) continue;

			UINT dpiX = USER_DEFAULT_SCREEN_DPI, dpiY = USER_DEFAULT_SCREEN_DPI;
			if (FAILED(GetDpiForMonitor(monitor.handle, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) || dpiX == 0) {
				dpiX = USER_DEFAULT_SCREEN_DPI;
			}
			const double scale = dpiX / double(USER_DEFAULT_SCREEN_DPI);

			const int pxW = int(std::lround(268.0 * scale));
			const int pxH = int(std::lround(112.0 * scale));
			const int margin = int(std::lround(32.0 * scale));
			const int x = mi.rcWork.left + margin;
			const int y = std::max<int>(mi.rcWork.top + margin, mi.rcWork.bottom - pxH - margin);

			const SIZE size = Win32Helper::GetSizeOfRect(monitor.rect);
			std::wstring subtitle = fmt::format(L"{} × {}", size.cx, size.cy);
			const std::wstring hzText = FormatRefreshRate(monitor.refreshRateHz);
			if (!hzText.empty()) {
				subtitle += L"  ·  " + hzText;
			}

			BadgeInfo info;
			info.number = ExtractDisplayNumberLabel(monitor.gdiDeviceName, i);
			info.title = monitor.friendlyName;
			info.subtitle = std::move(subtitle);
			info.scale = scale;

			HWND hwnd = CreateWindowExW(
				WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_LAYERED,
				CLASS_NAME,
				L"",
				WS_POPUP,
				x, y, pxW, pxH,
				nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
			if (!hwnd) continue;

			constexpr DWM_WINDOW_CORNER_PREFERENCE cornerPref = DWMWCP_ROUND;
			if (FAILED(DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref)))) {
				const int r = int(std::lround(16.0 * scale));
				if (HRGN rgn = CreateRoundRectRgn(0, 0, pxW + 1, pxH + 1, r, r)) {
					SetWindowRgn(hwnd, rgn, FALSE);
				}
			}
			SetLayeredWindowAttributes(hwnd, 0, 240, LWA_ALPHA);

			_badges().emplace(hwnd, std::move(info));
			_windows.push_back(hwnd);
			ShowWindow(hwnd, SW_SHOWNOACTIVATE);
			UpdateWindow(hwnd);
		}

		if (!_timer) {
			_timer = App::Get().Dispatcher().CreateTimer();
			_timer.Interval(std::chrono::milliseconds(2500));
			_timer.IsRepeating(false);
			_timer.Tick([this](auto const&, auto const&) {
				Dismiss();
			});
		} else {
			_timer.Stop();
		}
		_timer.Start();
	}

	void Dismiss() noexcept {
		if (_timer) {
			_timer.Stop();
		}
		for (HWND hwnd : _windows) {
			_badges().erase(hwnd);
			if (IsWindow(hwnd)) {
				DestroyWindow(hwnd);
			}
		}
		_windows.clear();
	}

private:
	struct BadgeInfo {
		std::wstring number;
		std::wstring title;
		std::wstring subtitle;
		double scale = 1.0;
	};

	static constexpr const wchar_t* CLASS_NAME = L"Magpie_DisplayIdentifyBadge";

	static std::unordered_map<HWND, BadgeInfo>& _badges() noexcept {
		static std::unordered_map<HWND, BadgeInfo> map;
		return map;
	}

	static void _EnsureClass() noexcept {
		static const ATOM atom = []() -> ATOM {
			WNDCLASSEXW wc{};
			wc.cbSize = sizeof(wc);
			wc.lpfnWndProc = &_WndProc;
			wc.hInstance = GetModuleHandleW(nullptr);
			wc.lpszClassName = CLASS_NAME;
			return RegisterClassExW(&wc);
		}();
		(void)atom;
	}

	static LRESULT CALLBACK _WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
		if (msg == WM_PAINT) {
			PAINTSTRUCT ps{};
			HDC hdc = BeginPaint(hwnd, &ps);
			if (hdc) {
				RECT rc{};
				GetClientRect(hwnd, &rc);
				const auto it = _badges().find(hwnd);
				const double scale = it != _badges().end() ? it->second.scale : 1.0;

				// Dark acrylic-inspired Win11 card background & border
				if (HBRUSH bgBrush = CreateSolidBrush(RGB(28, 28, 34))) {
					FillRect(hdc, &rc, bgBrush);
					DeleteObject(bgBrush);
				}
				if (HPEN borderPen = CreatePen(PS_SOLID, std::max(1, int(std::lround(scale))), RGB(86, 92, 108))) {
					HGDIOBJ oldPen = SelectObject(hdc, borderPen);
					HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
					Rectangle(hdc, 0, 0, rc.right, rc.bottom);
					SelectObject(hdc, oldBrush);
					SelectObject(hdc, oldPen);
					DeleteObject(borderPen);
				}

				if (it != _badges().end()) {
					const auto& info = it->second;
					SetBkMode(hdc, TRANSPARENT);
					const int padX = int(std::lround(18.0 * scale));
					const int badgeW = int(std::lround(68.0 * scale));
					const int accentBarW = int(std::lround(4.0 * scale));

					// Left accent bar
					RECT accentRect{
						int(std::lround(10.0 * scale)),
						int(std::lround(18.0 * scale)),
						int(std::lround(10.0 * scale)) + accentBarW,
						rc.bottom - int(std::lround(18.0 * scale))
					};
					if (HBRUSH accentBrush = CreateSolidBrush(RGB(96, 205, 255))) {
						FillRect(hdc, &accentRect, accentBrush);
						DeleteObject(accentBrush);
					}

					auto drawSingleLine = [&](const std::wstring& text, const RECT& r, bool center) {
						SIZE textSize{};
						if (!GetTextExtentPoint32W(hdc, text.c_str(), int(text.size()), &textSize)) return;
						std::wstring clipped = text;
						const int maxW = std::max<int>(1, r.right - r.left);
						if (!center && textSize.cx > maxW && clipped.size() > 1) {
							while (clipped.size() > 1) {
								clipped.pop_back();
								std::wstring cand = clipped + L"\u2026";
								SIZE cs{};
								if (GetTextExtentPoint32W(hdc, cand.c_str(), int(cand.size()), &cs) && cs.cx <= maxW) {
									clipped = std::move(cand);
									textSize = cs;
									break;
								}
							}
						}
						const int x = center ? (r.left + (maxW - textSize.cx) / 2) : r.left;
						const int y = r.top + (r.bottom - r.top - textSize.cy) / 2;
						ExtTextOutW(hdc, x, y, ETO_CLIPPED, &r, clipped.c_str(), UINT(clipped.size()), nullptr);
					};

					// Large bold number (1, 2, 3...)
					if (HFONT numFont = CreateFontW(
						-int(std::lround(46.0 * scale)), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
						DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						DEFAULT_PITCH | FF_SWISS, L"Segoe UI Variable Display")) {
						HGDIOBJ oldFont = SelectObject(hdc, numFont);
						SetTextColor(hdc, RGB(255, 255, 255));
						RECT numRect{ padX, 0, padX + badgeW, rc.bottom };
						drawSingleLine(info.number, numRect, true);
						SelectObject(hdc, oldFont);
						DeleteObject(numFont);
					}

					const int textLeft = padX + badgeW + int(std::lround(10.0 * scale));
					const int textRight = rc.right - int(std::lround(16.0 * scale));
					const int midY = rc.bottom / 2;

					if (HFONT titleFont = CreateFontW(
						-int(std::lround(16.0 * scale)), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
						DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						DEFAULT_PITCH | FF_SWISS, L"Segoe UI")) {
						HGDIOBJ oldFont = SelectObject(hdc, titleFont);
						SetTextColor(hdc, RGB(245, 247, 250));
						RECT titleRect{ textLeft, int(std::lround(22.0 * scale)), textRight, midY + int(std::lround(2.0 * scale)) };
						drawSingleLine(info.title, titleRect, false);
						SelectObject(hdc, oldFont);
						DeleteObject(titleFont);
					}

					if (HFONT subFont = CreateFontW(
						-int(std::lround(13.0 * scale)), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
						DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						DEFAULT_PITCH | FF_SWISS, L"Segoe UI")) {
						HGDIOBJ oldFont = SelectObject(hdc, subFont);
						SetTextColor(hdc, RGB(180, 188, 204));
						RECT subRect{ textLeft, midY + int(std::lround(6.0 * scale)), textRight, rc.bottom - int(std::lround(18.0 * scale)) };
						drawSingleLine(info.subtitle, subRect, false);
						SelectObject(hdc, oldFont);
						DeleteObject(subFont);
					}
				}
				EndPaint(hwnd, &ps);
				return 0;
			}
		} else if (msg == WM_ERASEBKGND) {
			return 1;
		} else if (msg == WM_NCDESTROY) {
			_badges().erase(hwnd);
		}
		return DefWindowProcW(hwnd, msg, wParam, lParam);
	}

	std::vector<HWND> _windows;
	DispatcherQueueTimer _timer{ nullptr };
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
	const auto monitors = Win32Helper::GetDisplayMonitors();
	for (size_t i = 0; i < monitors.size(); ++i) {
		const auto& monitor = monitors[i];
		const std::wstring badgeNum = ExtractDisplayNumberLabel(monitor.gdiDeviceName, i);
		const std::wstring label = L"#" + badgeNum;
		const SIZE size = Win32Helper::GetSizeOfRect(monitor.rect);
		std::wstring detail = fmt::format(L"{}  ·  {} × {}", label, size.cx, size.cy);
		const std::wstring hzText = FormatRefreshRate(monitor.refreshRateHz);
		if (!hzText.empty()) {
			detail += L"  ·  " + hzText;
		}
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
			monitor.deviceId,
			badgeNum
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
	_regionPickerStateChanged = RegionPickerService::Get().IsActiveChanged(auto_revoke,
		[this](bool) { _UpdateCaptureSourceCard(); });
	_UpdateCaptureSourceCard();
}

void HomePage::_UpdateCaptureSourceCard() {
	const auto loader = ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID);
	const auto& service = ScalingService::Get();
	const auto info = service.ManualCaptureInfo();
	const bool busy = service.IsScaling();
	const bool pickerActive = RegionPickerService::Get().IsActive();
	if (auto regionBtn = RegionPickButton()) {
		regionBtn.IsEnabled(!busy && !info.active && !pickerActive);
	}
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

void HomePage::RegionPickButton_Click(IInspectable const&, RoutedEventArgs const&) {
	auto& service = ScalingService::Get();
	if (service.IsScaling() || service.IsManualCaptureActive() || ContentDialogHelper::IsAnyDialogOpen()) {
		return;
	}
	RegionPickerService::Get().StartPickForScaling();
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

		auto& settings = AppSettings::Get();
		bool isDisplayTab = allWindows.empty();
		HWND selectedHwnd = nullptr;
		std::wstring selectedDisplayId = settings.LastMonitorCaptureSourceId();
		bool followSameDisplay = settings.LastMonitorCaptureSameDisplay();
		std::wstring selectedOutputDisplayId = settings.LastMonitorCaptureOutputId();
		std::optional<bool> windowedOverride;
		std::optional<bool> preferredWindowed = settings.LastWindowCaptureWindowed();
		bool suppressSelection = false;
		bool suppressModeToggle = false;
		bool suppressSearch = false;
		bool activatedByDoubleClick = false;
		auto generation = std::make_shared<uint32_t>(0);
		DisplayIdentifyOverlay identifyOverlay;
		auto dismissIdentify = wil::scope_exit([&identifyOverlay] { identifyOverlay.Dismiss(); });

		auto lookupAppBrush = [](std::wstring_view key, Media::Brush fallback = nullptr) -> Media::Brush {
			if (const auto app = Application::Current()) {
				if (const auto res = app.Resources().TryLookup(box_value(hstring(key))).try_as<Media::Brush>()) {
					return res;
				}
			}
			return fallback;
		};
		const Media::Brush transparentBrush = Media::SolidColorBrush(Windows::UI::Colors::Transparent());
		const Media::Brush controlFillDefault = lookupAppBrush(L"ControlFillColorDefaultBrush",
			lookupAppBrush(L"SubtleFillColorSecondaryBrush", transparentBrush));
		const Media::Brush controlFillSecondary = lookupAppBrush(L"ControlFillColorSecondaryBrush", transparentBrush);
		const Media::Brush controlStrokeDefault = lookupAppBrush(L"ControlStrokeColorDefaultBrush", transparentBrush);
		const Media::Brush badgeBgBrush = lookupAppBrush(L"SubtleFillColorSecondaryBrush", transparentBrush);

		Button windowsTab, displaysTab;
		auto styleSegmentedTab = [&](Button const& tab, bool selected) {
			tab.BorderThickness(Thickness{ selected ? 1.0 : 0.0 });
			tab.BorderBrush(selected ? controlStrokeDefault : transparentBrush);
			tab.Background(selected ? controlFillDefault : transparentBrush);
			tab.CornerRadius(CornerRadiusHelper::FromUniformRadius(4));
			tab.Padding(Thickness{ 12, 5, 12, 5 });
			tab.MinWidth(0);
			tab.MinHeight(30);
			tab.FontWeight(selected ? Windows::UI::Text::FontWeights::SemiBold() : Windows::UI::Text::FontWeights::Normal());
			tab.Opacity(selected ? 1.0 : 0.78);
		};
		auto updateTabTexts = [&]() {
			windowsTab.Content(box_value(hstring(fmt::format(L"{} ({})",
				std::wstring_view(loader.GetString(L"Home_CaptureSource_Windows")), allWindows.size()))));
			displaysTab.Content(box_value(hstring(fmt::format(L"{} ({})",
				std::wstring_view(loader.GetString(L"Home_CaptureSource_Displays")), allDisplays.size()))));
		};
		updateTabTexts();

		StackPanel tabStrip;
		tabStrip.Orientation(Orientation::Horizontal);
		tabStrip.Spacing(2);
		tabStrip.Children().Append(windowsTab);
		tabStrip.Children().Append(displaysTab);

		Border segmentedPillBorder;
		segmentedPillBorder.CornerRadius(CornerRadiusHelper::FromUniformRadius(6));
		segmentedPillBorder.Padding(Thickness{ 3, 3, 3, 3 });
		segmentedPillBorder.BorderThickness(Thickness{ 1 });
		segmentedPillBorder.Background(controlFillSecondary);
		segmentedPillBorder.BorderBrush(controlStrokeDefault);
		segmentedPillBorder.HorizontalAlignment(HorizontalAlignment::Left);
		segmentedPillBorder.Child(tabStrip);

		Button identifyButton;
		StackPanel identifyContent;
		identifyContent.Orientation(Orientation::Horizontal);
		identifyContent.Spacing(6);
		identifyContent.VerticalAlignment(VerticalAlignment::Center);
		FontIcon identifyIcon;
		identifyIcon.Glyph(L"\uE7F4");
		identifyIcon.FontSize(14);
		identifyIcon.VerticalAlignment(VerticalAlignment::Center);
		TextBlock identifyText;
		identifyText.Text(loader.GetString(L"Home_CaptureSource_Identify"));
		identifyText.VerticalAlignment(VerticalAlignment::Center);
		identifyContent.Children().Append(identifyIcon);
		identifyContent.Children().Append(identifyText);
		identifyButton.Content(identifyContent);
		identifyButton.MinHeight(36);
		identifyButton.Padding(Thickness{ 12, 6, 12, 6 });
		ToolTipService::SetToolTip(identifyButton, box_value(loader.GetString(L"Home_CaptureSource_Identify")));

		Button refreshButton;
		FontIcon refreshIcon;
		refreshIcon.Glyph(L"\uE72C");
		refreshIcon.FontSize(14);
		refreshButton.Content(refreshIcon);
		refreshButton.Width(36);
		refreshButton.Height(36);
		refreshButton.Padding(Thickness{ 0 });
		ToolTipService::SetToolTip(refreshButton, box_value(loader.GetString(L"Home_CaptureSource_Refresh")));
		Automation::AutomationProperties::SetName(refreshButton, loader.GetString(L"Home_CaptureSource_Refresh"));

		StackPanel actionBar;
		actionBar.Orientation(Orientation::Horizontal);
		actionBar.Spacing(6);
		actionBar.VerticalAlignment(VerticalAlignment::Center);
		actionBar.Children().Append(identifyButton);
		actionBar.Children().Append(refreshButton);

		Grid topRowGrid;
		topRowGrid.ColumnSpacing(12);
		ColumnDefinition tcol0, tcol1;
		tcol0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
		tcol1.Width(GridLengthHelper::Auto());
		topRowGrid.ColumnDefinitions().Append(tcol0);
		topRowGrid.ColumnDefinitions().Append(tcol1);
		Grid::SetColumn(segmentedPillBorder, 0);
		Grid::SetColumn(actionBar, 1);
		topRowGrid.Children().Append(segmentedPillBorder);
		topRowGrid.Children().Append(actionBar);

		TextBox searchBox;
		searchBox.HorizontalAlignment(HorizontalAlignment::Stretch);
		searchBox.ContextFlyout(winrt::Magpie::TextMenuFlyout());

		auto updateTabHeaderState = [&]() {
			styleSegmentedTab(windowsTab, !isDisplayTab);
			styleSegmentedTab(displaysTab, isDisplayTab);
			identifyButton.Visibility(isDisplayTab ? Visibility::Visible : Visibility::Collapsed);
			identifyButton.IsEnabled(!allDisplays.empty());
			searchBox.PlaceholderText(loader.GetString(isDisplayTab
				? L"Home_CaptureSource_SearchDisplaysPlaceholder"
				: L"Home_CaptureSource_SearchPlaceholder"));
		};
		updateTabHeaderState();

		StackPanel headerPanel;
		headerPanel.Spacing(8);
		headerPanel.Children().Append(topRowGrid);
		headerPanel.Children().Append(searchBox);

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

		// Window mode controls (Column 1 on Windows tab)
		TextBlock windowModeLabel;
		windowModeLabel.Text(hstring(StripTrailingColon(loader.GetString(L"Home_CaptureSource_LaunchMode"))));
		windowModeLabel.FontSize(14);
		windowModeLabel.Margin(Thickness{ 0, 0, 0, 8 });
		RadioButton fullscreenRadio, windowedRadio;
		fullscreenRadio.GroupName(L"CaptureMode");
		windowedRadio.GroupName(L"CaptureMode");
		fullscreenRadio.MinWidth(0);
		windowedRadio.MinWidth(0);
		fullscreenRadio.Content(box_value(loader.GetString(L"Home_CaptureSource_Fullscreen")));
		windowedRadio.Content(box_value(loader.GetString(L"Home_CaptureSource_Windowed")));

		winrt::Magpie::WrapPanel windowRadiosPanel;
		windowRadiosPanel.HorizontalSpacing(12);
		windowRadiosPanel.VerticalSpacing(4);
		windowRadiosPanel.Children().Append(fullscreenRadio);
		windowRadiosPanel.Children().Append(windowedRadio);

		TextBlock windowOutputText;
		windowOutputText.FontSize(12);
		windowOutputText.Opacity(0.72);
		windowOutputText.TextWrapping(TextWrapping::Wrap);
		windowOutputText.MaxLines(2);
		windowOutputText.TextTrimming(TextTrimming::CharacterEllipsis);
		windowOutputText.Margin(Thickness{ 0, 4, 0, 0 });
		windowOutputText.Visibility(Visibility::Collapsed);
		Automation::AutomationProperties::SetLiveSetting(windowOutputText, Automation::Peers::AutomationLiveSetting::Polite);

		StackPanel windowLaunchPanel;
		windowLaunchPanel.VerticalAlignment(VerticalAlignment::Top);
		windowLaunchPanel.Children().Append(windowModeLabel);
		windowLaunchPanel.Children().Append(windowRadiosPanel);
		windowLaunchPanel.Children().Append(windowOutputText);

		// Shared Effect group selector (Column 0 on both tabs)
		const hstring noneText = loader.GetString(L"Profile_General_ScalingMode_None");
		const hstring emptyModeText = loader.GetString(L"Profile_General_ScalingMode_Empty");
		const hstring jumpToGroupTip = loader.GetString(L"Profile_General_ScalingMode_JumpToGroup");
		const hstring jumpToListTip = loader.GetString(L"Profile_General_ScalingMode_JumpToList");
		const auto& scalingModes = settings.ScalingModes();

		TextBlock effectGroupLabel;
		effectGroupLabel.Text(loader.GetString(L"Home_CaptureSource_EffectGroup"));
		effectGroupLabel.FontSize(14);
		effectGroupLabel.Margin(Thickness{ 0, 0, 0, 4 });

		TextBlock effectGroupButtonText;
		effectGroupButtonText.TextTrimming(TextTrimming::CharacterEllipsis);
		effectGroupButtonText.VerticalAlignment(VerticalAlignment::Center);

		FontIcon effectGroupChevron;
		effectGroupChevron.Glyph(L"\uE70D");
		effectGroupChevron.FontSize(10);
		effectGroupChevron.Opacity(0.8);
		effectGroupChevron.VerticalAlignment(VerticalAlignment::Center);

		Grid effectGroupButtonContent;
		effectGroupButtonContent.ColumnSpacing(8);
		ColumnDefinition egBtnCol0, egBtnCol1;
		egBtnCol0.Width(GridLengthHelper::FromValueAndType(1.0, GridUnitType::Star));
		egBtnCol1.Width(GridLengthHelper::Auto());
		effectGroupButtonContent.ColumnDefinitions().Append(egBtnCol0);
		effectGroupButtonContent.ColumnDefinitions().Append(egBtnCol1);
		Grid::SetColumn(effectGroupButtonText, 0);
		Grid::SetColumn(effectGroupChevron, 1);
		effectGroupButtonContent.Children().Append(effectGroupButtonText);
		effectGroupButtonContent.Children().Append(effectGroupChevron);

		ListView effectGroupListView;
		effectGroupListView.SelectionMode(ListViewSelectionMode::Single);
		effectGroupListView.IsItemClickEnabled(true);
		effectGroupListView.MaxHeight(320);
		effectGroupListView.MinWidth(280);
		effectGroupListView.MaxWidth(440);

		Flyout effectGroupFlyout;
		effectGroupFlyout.Placement(Controls::Primitives::FlyoutPlacementMode::BottomEdgeAlignedLeft);
		effectGroupFlyout.Content(effectGroupListView);

		Button effectGroupButton;
		effectGroupButton.HorizontalAlignment(HorizontalAlignment::Stretch);
		effectGroupButton.HorizontalContentAlignment(HorizontalAlignment::Stretch);
		effectGroupButton.Padding(Thickness{ 11, 5, 11, 6 });
		effectGroupButton.Content(effectGroupButtonContent);
		effectGroupButton.Flyout(effectGroupFlyout);

		FontIcon jumpEffectGroupIcon;
		jumpEffectGroupIcon.Glyph(L"\uE8A7");
		jumpEffectGroupIcon.FontSize(14);

		Button jumpEffectGroupButton;
		jumpEffectGroupButton.MinWidth(34);
		jumpEffectGroupButton.VerticalAlignment(VerticalAlignment::Stretch);
		jumpEffectGroupButton.Padding(Thickness{ 8, 0, 8, 0 });
		jumpEffectGroupButton.Content(jumpEffectGroupIcon);

		Grid effectGroupRow;
		effectGroupRow.ColumnSpacing(8);
		effectGroupRow.HorizontalAlignment(HorizontalAlignment::Stretch);
		ColumnDefinition egRowCol0, egRowCol1;
		egRowCol0.Width(GridLengthHelper::FromValueAndType(1.0, GridUnitType::Star));
		egRowCol1.Width(GridLengthHelper::Auto());
		effectGroupRow.ColumnDefinitions().Append(egRowCol0);
		effectGroupRow.ColumnDefinitions().Append(egRowCol1);
		Grid::SetColumn(effectGroupButton, 0);
		Grid::SetColumn(jumpEffectGroupButton, 1);
		effectGroupRow.Children().Append(effectGroupButton);
		effectGroupRow.Children().Append(jumpEffectGroupButton);

		int displayScalingModeIdx = -1;
		const std::wstring& lastModeName = settings.LastMonitorCaptureScalingModeName();
		if (!lastModeName.empty()) {
			for (size_t i = 0; i < scalingModes.size(); ++i) {
				if (scalingModes[i].name == lastModeName) {
					displayScalingModeIdx = static_cast<int>(i);
					break;
				}
			}
		}
		if (displayScalingModeIdx < 0) {
			const int defaultScalingMode = ProfileService::Get().DefaultProfile().scalingMode;
			if (defaultScalingMode >= 0 && size_t(defaultScalingMode) < scalingModes.size()) {
				displayScalingModeIdx = defaultScalingMode;
			} else if (!scalingModes.empty()) {
				displayScalingModeIdx = 0;
			}
		}
		std::optional<int> windowScalingModeOverride;
		int selectedEffectGroupIdx = -1;
		bool jumpToScalingModesRequested = false;
		std::optional<uint32_t> jumpToScalingModeIdx;

		auto updateEffectGroupVisuals = [&]() {
			const bool valid = selectedEffectGroupIdx >= 0 &&
				static_cast<size_t>(selectedEffectGroupIdx) < scalingModes.size();
			effectGroupButtonText.Text(valid ? hstring(scalingModes[selectedEffectGroupIdx].name) : noneText);
			effectGroupButtonText.Opacity(valid ? 1.0 : 0.65);
			effectGroupButton.IsEnabled(!scalingModes.empty());
			const hstring& jumpTip = valid ? jumpToGroupTip : jumpToListTip;
			ToolTipService::SetToolTip(jumpEffectGroupButton, box_value(jumpTip));
			Automation::AutomationProperties::SetName(jumpEffectGroupButton, jumpTip);
		};

		auto syncEffectGroupPicker = [&]() {
			if (isDisplayTab) {
				selectedEffectGroupIdx =
					displayScalingModeIdx >= 0 && size_t(displayScalingModeIdx) < scalingModes.size()
					? displayScalingModeIdx : -1;
			} else {
				int targetIdx = -1;
				if (windowScalingModeOverride) {
					targetIdx = *windowScalingModeOverride;
				} else if (selectedHwnd) {
					if (const Profile* prof = ProfileService::Get().GetProfileForWindow(selectedHwnd, false)) {
						targetIdx = prof->scalingMode;
					}
				}
				selectedEffectGroupIdx =
					targetIdx >= 0 && size_t(targetIdx) < scalingModes.size() ? targetIdx : -1;
			}
			updateEffectGroupVisuals();
		};

		ComboBox outputCombo;
		outputCombo.Header(box_value(loader.GetString(L"Home_CaptureSource_OutputDisplay")));
		outputCombo.HorizontalAlignment(HorizontalAlignment::Stretch);
		const auto outputOpened = outputCombo.DropDownOpened(auto_revoke,
			[](const auto& s, const auto&) { ControlHelper::ComboBox_DropDownOpened(s); });

		const std::wstring sameDisplayTag(loader.GetString(L"Home_CaptureSource_SameDisplayTag"));
		auto formatFullDisplayLabel = [&](const CaptureSourceRow& display) -> std::wstring {
			std::wstring full = std::wstring(display.name) + L" · " + std::wstring(display.detail);
			if (!selectedDisplayId.empty() && display.displayId == selectedDisplayId && !sameDisplayTag.empty()) {
				full += L" (" + sameDisplayTag + L")";
			}
			return full;
		};
		auto populateOutputCombo = [&]() {
			outputCombo.Items().Clear();
			for (const auto& display : allDisplays) {
				std::wstring compactLabel = L"#" + display.displayBadgeNumber + L" · " + std::wstring(display.name);
				if (!selectedDisplayId.empty() && display.displayId == selectedDisplayId && !sameDisplayTag.empty()) {
					compactLabel += L" (" + sameDisplayTag + L")";
				}
				ComboBoxItem item;
				item.Content(box_value(hstring(compactLabel)));
				ToolTipService::SetToolTip(item, box_value(hstring(formatFullDisplayLabel(display))));
				outputCombo.Items().Append(item);
			}
			if (allDisplays.empty()) {
				selectedOutputDisplayId.clear();
				return;
			}
			const std::wstring& targetId = followSameDisplay ? selectedDisplayId : selectedOutputDisplayId;
			int selIdx = -1;
			if (!targetId.empty()) {
				for (size_t i = 0; i < allDisplays.size(); ++i) {
					if (allDisplays[i].displayId == targetId) {
						selIdx = static_cast<int>(i);
						break;
					}
				}
			}
			if (selIdx < 0 && !selectedDisplayId.empty()) {
				for (size_t i = 0; i < allDisplays.size(); ++i) {
					if (allDisplays[i].displayId == selectedDisplayId) {
						selIdx = static_cast<int>(i);
						followSameDisplay = true;
						break;
					}
				}
			}
			if (selIdx < 0) {
				selIdx = 0;
			}
			outputCombo.SelectedIndex(selIdx);
			selectedOutputDisplayId = allDisplays[selIdx].displayId;
		};
		populateOutputCombo();

		TextBlock effectChainPreviewText;
		effectChainPreviewText.FontSize(12);
		effectChainPreviewText.Opacity(0.72);
		effectChainPreviewText.TextWrapping(TextWrapping::Wrap);
		effectChainPreviewText.MaxLines(2);
		effectChainPreviewText.TextTrimming(TextTrimming::CharacterEllipsis);
		effectChainPreviewText.Visibility(Visibility::Collapsed);

		StackPanel effectGroupPanel;
		effectGroupPanel.Spacing(4);
		effectGroupPanel.Children().Append(effectGroupLabel);
		effectGroupPanel.Children().Append(effectGroupRow);
		effectGroupPanel.Children().Append(effectChainPreviewText);

		outputCombo.VerticalAlignment(VerticalAlignment::Top);

		Grid optionsGrid;
		optionsGrid.ColumnSpacing(12);
		optionsGrid.RowSpacing(8);
		ColumnDefinition dcol0, dcol1;
		dcol0.Width(GridLengthHelper::FromValueAndType(1.2, GridUnitType::Star));
		dcol1.Width(GridLengthHelper::FromValueAndType(1.0, GridUnitType::Star));
		optionsGrid.ColumnDefinitions().Append(dcol0);
		optionsGrid.ColumnDefinitions().Append(dcol1);
		RowDefinition drow0, drow1;
		drow0.Height(GridLengthHelper::Auto());
		drow1.Height(GridLengthHelper::Auto());
		optionsGrid.RowDefinitions().Append(drow0);
		optionsGrid.RowDefinitions().Append(drow1);
		Grid::SetColumn(effectGroupPanel, 0);
		Grid::SetRow(effectGroupPanel, 0);
		Grid::SetColumn(outputCombo, 1);
		Grid::SetRow(outputCombo, 0);
		Grid::SetColumn(windowLaunchPanel, 1);
		Grid::SetRow(windowLaunchPanel, 0);
		optionsGrid.Children().Append(effectGroupPanel);
		optionsGrid.Children().Append(outputCombo);
		optionsGrid.Children().Append(windowLaunchPanel);

		MUXC::InfoBar blockerInfoBar;
		blockerInfoBar.IsClosable(false);
		blockerInfoBar.Severity(MUXC::InfoBarSeverity::Warning);
		blockerInfoBar.IsOpen(false);
		blockerInfoBar.Visibility(Visibility::Collapsed);

		StackPanel content;
		content.Spacing(12);
		content.Children().Append(headerPanel);
		content.Children().Append(listContainer);
		content.Children().Append(optionsGrid);
		content.Children().Append(blockerInfoBar);

		ScrollViewer contentScroll;
		contentScroll.HorizontalScrollMode(ScrollMode::Disabled);
		contentScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
		contentScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
		contentScroll.ZoomMode(ZoomMode::Disabled);
		contentScroll.Content(content);

		ContentDialog dialog;
		dialog.XamlRoot(xamlRoot);
		dialog.Language(Language());
		dialog.RequestedTheme(ActualTheme());
		dialog.Title(box_value(loader.GetString(L"Home_CaptureSource/Header")));
		dialog.Content(contentScroll);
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
				if (outIdx >= 0 && size_t(outIdx) < allDisplays.size()) {
					opts.outputDisplayId = allDisplays[outIdx].displayId;
				}
				const int modeIdx = selectedEffectGroupIdx;
				if (modeIdx >= 0 && size_t(modeIdx) < scalingModes.size()) {
					opts.scalingModeOverride = modeIdx;
				}
			} else {
				opts.windowedOverride = windowedOverride;
				opts.preferredWindowed = preferredWindowed;
				opts.scalingModeOverride = windowScalingModeOverride;
			}
			return opts;
		};

		auto updateListHeight = [&]() {
			const double dialogMaxH = std::clamp(xamlRoot.Size().Height - 32.0, 240.0, 900.0);
			const bool stackedOptions = content.Width() < 520.0;
			const double footerBudget = stackedOptions ? 188.0 : (!isDisplayTab && content.Width() < 460.0 ? 144.0 : 108.0);
			const double infoBarBudget = blockerInfoBar.IsOpen() ? 68.0 : 0.0;
			const double reserved = 176.0 + 86.0 + 36.0 + footerBudget + infoBarBudget;
			listContainer.Height(std::clamp(dialogMaxH - reserved, 110.0, 500.0));
		};

		auto updateOptionsLayout = [&]() {
			const bool stacked = content.Width() < 520.0;
			if (stacked) {
				dcol0.Width(GridLengthHelper::FromValueAndType(1.0, GridUnitType::Star));
				dcol1.Width(GridLengthHelper::FromPixels(0));
				Grid::SetColumn(effectGroupPanel, 0);
				Grid::SetRow(effectGroupPanel, 0);
				Grid::SetColumn(outputCombo, 0);
				Grid::SetRow(outputCombo, 1);
				Grid::SetColumn(windowLaunchPanel, 0);
				Grid::SetRow(windowLaunchPanel, 1);
			} else {
				dcol0.Width(GridLengthHelper::FromValueAndType(1.2, GridUnitType::Star));
				dcol1.Width(GridLengthHelper::FromValueAndType(1.0, GridUnitType::Star));
				Grid::SetColumn(effectGroupPanel, 0);
				Grid::SetRow(effectGroupPanel, 0);
				Grid::SetColumn(outputCombo, 1);
				Grid::SetRow(outputCombo, 0);
				Grid::SetColumn(windowLaunchPanel, 1);
				Grid::SetRow(windowLaunchPanel, 0);
			}
		};

		auto setTextToolTipIfChanged = [](DependencyObject const& target, std::optional<hstring> text) {
			const winrt::IInspectable existing = ToolTipService::GetToolTip(target);
			if (!text || text->empty()) {
				if (existing != nullptr) {
					ToolTipService::SetToolTip(target, nullptr);
				}
				return;
			}
			if (existing && existing.try_as<hstring>() == *text) {
				return;
			}
			ToolTipService::SetToolTip(target, box_value(*text));
		};

		auto updatePreview = [&]() {
			const ManualCaptureSource* source = currentSource();
			optionsGrid.Visibility(source ? Visibility::Visible : Visibility::Collapsed);
			outputCombo.Visibility(isDisplayTab && source ? Visibility::Visible : Visibility::Collapsed);
			windowLaunchPanel.Visibility(!isDisplayTab && source ? Visibility::Visible : Visibility::Collapsed);

			if (source) {
				const int modeIdx = selectedEffectGroupIdx;
				if (modeIdx >= 0 && size_t(modeIdx) < scalingModes.size()) {
					const std::wstring chain = FormatScalingModeEffects(scalingModes[modeIdx].effects);
					if (!chain.empty()) {
						effectChainPreviewText.Text(hstring(chain));
						effectChainPreviewText.Visibility(Visibility::Visible);
						setTextToolTipIfChanged(effectGroupButton, hstring(scalingModes[modeIdx].name + L"\n" + chain));
					} else {
						effectChainPreviewText.Text(emptyModeText);
						effectChainPreviewText.Visibility(Visibility::Visible);
						setTextToolTipIfChanged(effectGroupButton, hstring(scalingModes[modeIdx].name + L"\n" + std::wstring(emptyModeText)));
					}
				} else {
					effectChainPreviewText.Visibility(Visibility::Collapsed);
					setTextToolTipIfChanged(effectGroupButton, std::nullopt);
				}

				if (isDisplayTab) {
					const int outIdx = outputCombo.SelectedIndex();
					if (outIdx >= 0 && size_t(outIdx) < allDisplays.size()) {
						setTextToolTipIfChanged(outputCombo, hstring(formatFullDisplayLabel(allDisplays[outIdx])));
					} else {
						setTextToolTipIfChanged(outputCombo, std::nullopt);
					}
				}
			} else {
				effectChainPreviewText.Visibility(Visibility::Collapsed);
			}

			if (!source) {
				blockerInfoBar.IsOpen(false);
				blockerInfoBar.Visibility(Visibility::Collapsed);
				windowOutputText.Visibility(Visibility::Collapsed);
				dialog.IsPrimaryButtonEnabled(false);
				updateListHeight();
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
				blockerInfoBar.Visibility(Visibility::Visible);
				blockerInfoBar.IsOpen(true);
				windowOutputText.Visibility(Visibility::Collapsed);
			} else {
				blockerInfoBar.IsOpen(false);
				blockerInfoBar.Visibility(Visibility::Collapsed);
				if (isDisplayTab) {
					windowOutputText.Visibility(Visibility::Collapsed);
				} else {
					std::wstring outputText(loader.GetString(preview.windowed ? L"Home_CaptureSource_Windowed" : L"Home_CaptureSource_Fullscreen"));
					if (!preview.outputDisplay.empty()) outputText += L"  ->  " + preview.outputDisplay;
					const hstring fullOutput(fmt::format(L"{}: {}",
						std::wstring_view(loader.GetString(L"Home_CaptureSource_Output")), outputText));
					windowOutputText.Text(fullOutput);
					setTextToolTipIfChanged(windowOutputText, fullOutput);
					windowOutputText.Visibility(Visibility::Visible);
				}
			}
			updateListHeight();
		};

		auto clearListTooltips = [&listView]() {
			for (const auto& entry : listView.Items()) {
				if (const auto dep = entry.try_as<DependencyObject>()) {
					if (ToolTipService::GetToolTip(dep) != nullptr) {
						ToolTipService::SetToolTip(dep, nullptr);
					}
				}
			}
		};

		auto clearListItems = wil::scope_exit([&listView, &clearListTooltips] {
			clearListTooltips();
			listView.Items().Clear();
		});

		auto rebuildList = [&]() {
			suppressSelection = true;
			const uint32_t gen = ++(*generation);
			clearListTooltips();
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
				rowGrid.ColumnSpacing(12);
				rowGrid.Padding(Thickness{ 4, 6, 12, 6 });
				ColumnDefinition rc0, rc1;
				rc0.Width(GridLengthHelper::FromPixels(isDisplayTab ? 28.0 : 24.0));
				rc1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
				rowGrid.ColumnDefinitions().Append(rc0);
				rowGrid.ColumnDefinitions().Append(rc1);

				Border iconHost;
				iconHost.VerticalAlignment(VerticalAlignment::Center);
				if (isDisplayTab) {
					iconHost.Width(26);
					iconHost.Height(26);
					iconHost.CornerRadius(CornerRadiusHelper::FromUniformRadius(4));
					iconHost.Background(badgeBgBrush);
					iconHost.BorderThickness(Thickness{ 1 });
					iconHost.BorderBrush(controlStrokeDefault);
					TextBlock numBlock;
					numBlock.Text(hstring(row.displayBadgeNumber));
					numBlock.FontSize(13);
					numBlock.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
					numBlock.HorizontalAlignment(HorizontalAlignment::Center);
					numBlock.VerticalAlignment(VerticalAlignment::Center);
					iconHost.Child(numBlock);
				} else {
					iconHost.Width(20);
					iconHost.Height(20);
					FontIcon fallbackIcon;
					fallbackIcon.Glyph(L"\uE737");
					fallbackIcon.FontSize(16);
					iconHost.Child(fallbackIcon);
					if (row.hwnd) {
						LoadWindowIconAsync(row.hwnd, iconHost, gen, generation, isLight, dpi);
					}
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
				item.DoubleTapped([&](const auto&, const auto&) {
					if (const auto* source = currentSource()) {
						if (service.PreviewManualCapture(*source, currentOptions()).valid) {
							activatedByDoubleClick = true;
							dialog.Hide();
						}
					}
				});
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
				if (isDisplayTab) {
					selectedDisplayId = filteredRows[restoreIdx]->displayId;
					populateOutputCombo();
				} else {
					const HWND prevHwnd = selectedHwnd;
					selectedHwnd = filteredRows[restoreIdx]->hwnd;
					if (prevHwnd != selectedHwnd) {
						windowedOverride.reset();
						windowScalingModeOverride.reset();
					}
				}
			}
			syncEffectGroupPicker();
			suppressSelection = false;
			updatePreview();
		};

		FrameworkElement dialogBackground{ nullptr };
		const auto sizeDialog = [&](const auto&, const auto&) {
			const double rootW = xamlRoot.Size().Width;
			const double rootH = xamlRoot.Size().Height;
			const double dialogMaxW = std::clamp(rootW - 48.0, 320.0, 800.0);
			const double dialogMaxH = std::clamp(rootH - 32.0, 240.0, 900.0);
			dialog.Resources().Insert(box_value(L"ContentDialogMaxWidth"), box_value(dialogMaxW));
			dialog.Resources().Insert(box_value(L"ContentDialogMaxHeight"), box_value(dialogMaxH));
			if (dialogBackground) {
				dialogBackground.MaxWidth(dialogMaxW);
				dialogBackground.MaxHeight(dialogMaxH);
			}
			content.Width(std::max(272.0, dialogMaxW - 56.0));
			updateOptionsLayout();
			updateListHeight();
		};
		const auto dialogOpenedRevoker = dialog.Opened(auto_revoke, [&](const auto&, const auto&) {
			dialogBackground = FindNamedVisualChild(dialog, L"BackgroundElement");
			sizeDialog(nullptr, nullptr);
		});

		auto clearSearchIfNeeded = [&]() {
			if (!searchBox.Text().empty()) {
				suppressSearch = true;
				searchBox.Text(L"");
				suppressSearch = false;
			}
		};

		const auto winTabRevoker = windowsTab.Click(auto_revoke, [&](const auto&, const auto&) {
			if (!isDisplayTab) return;
			isDisplayTab = false;
			identifyOverlay.Dismiss();
			clearSearchIfNeeded();
			updateTabHeaderState();
			windowedOverride.reset();
			windowScalingModeOverride.reset();
			rebuildList();
		});
		const auto dispTabRevoker = displaysTab.Click(auto_revoke, [&](const auto&, const auto&) {
			if (isDisplayTab) return;
			isDisplayTab = true;
			clearSearchIfNeeded();
			updateTabHeaderState();
			rebuildList();
		});
		const auto identifyRevoker = identifyButton.Click(auto_revoke, [&](const auto&, const auto&) {
			identifyOverlay.Show(Win32Helper::GetDisplayMonitors());
		});
		const auto searchRevoker = searchBox.TextChanged(auto_revoke, [&](const auto&, const auto&) {
			if (!suppressSearch) rebuildList();
		});
		const auto refreshRevoker = refreshButton.Click(auto_revoke, [&](const auto&, const auto&) {
			allWindows = GetCaptureWindows();
			allDisplays = GetCaptureDisplays();
			updateTabTexts();
			updateTabHeaderState();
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
						populateOutputCombo();
						suppressSelection = false;
					}
				} else {
					selectedHwnd = filteredRows[idx]->hwnd;
					windowedOverride.reset();
					windowScalingModeOverride.reset();
					syncEffectGroupPicker();
				}
			}
			updatePreview();
		});
		const auto fullRevoker = fullscreenRadio.Checked(auto_revoke, [&](const auto&, const auto&) {
			if (suppressModeToggle) return;
			windowedOverride = false;
			preferredWindowed = false;
			updatePreview();
		});
		const auto winRevoker = windowedRadio.Checked(auto_revoke, [&](const auto&, const auto&) {
			if (suppressModeToggle) return;
			windowedOverride = true;
			preferredWindowed = true;
			updatePreview();
		});
		const auto effectFlyoutOpeningRevoker = effectGroupFlyout.Opening(auto_revoke, [&](const auto&, const auto&) {
			const double rootH = static_cast<double>(xamlRoot.Size().Height);
			if (rootH > 0.0) {
				effectGroupListView.MaxHeight(std::clamp(rootH * 0.5, 160.0, 360.0));
			}
			std::vector<ScalingModePickerEntry> entries;
			entries.reserve(scalingModes.size());
			for (const auto& sm : scalingModes) {
				const std::wstring chain = FormatScalingModeEffects(sm.effects);
				entries.push_back({ hstring(sm.name), chain.empty() ? emptyModeText : hstring(chain) });
			}
			PopulateScalingModePickerList(effectGroupListView, entries, selectedEffectGroupIdx);
			XamlHelper::UpdateThemeOfXamlPopups(xamlRoot, ActualTheme());
		});
		const auto effectListClickRevoker = effectGroupListView.ItemClick(auto_revoke, [&](const auto&, Controls::ItemClickEventArgs const& args) {
			if (const std::optional<int> idx = ResolveClickedScalingModeIndex(effectGroupListView.Items(), args.ClickedItem());
				idx && *idx >= 0 && static_cast<size_t>(*idx) < scalingModes.size()) {
				selectedEffectGroupIdx = *idx;
				if (isDisplayTab) {
					displayScalingModeIdx = *idx;
				} else {
					windowScalingModeOverride = *idx;
				}
				updateEffectGroupVisuals();
				updatePreview();
			}
			effectGroupFlyout.Hide();
		});
		const auto jumpRevoker = jumpEffectGroupButton.Click(auto_revoke, [&](const auto&, const auto&) {
			jumpToScalingModesRequested = true;
			if (selectedEffectGroupIdx >= 0 && static_cast<size_t>(selectedEffectGroupIdx) < scalingModes.size()) {
				jumpToScalingModeIdx = static_cast<uint32_t>(selectedEffectGroupIdx);
			} else {
				jumpToScalingModeIdx.reset();
			}
			effectGroupFlyout.Hide();
			identifyOverlay.Dismiss();
			dialog.Hide();
		});
		const auto outputRevoker = outputCombo.SelectionChanged(auto_revoke, [&](const auto&, const auto&) {
			if (!suppressSelection) {
				const int outIdx = outputCombo.SelectedIndex();
				if (outIdx >= 0 && size_t(outIdx) < allDisplays.size()) {
					selectedOutputDisplayId = allDisplays[outIdx].displayId;
					followSameDisplay = (selectedOutputDisplayId == selectedDisplayId);
				}
				updatePreview();
			}
		});
		const auto rootRevoker = xamlRoot.Changed(auto_revoke, sizeDialog);

		sizeDialog(nullptr, nullptr);
		rebuildList();

		const auto result = co_await ContentDialogHelper::ShowAsync(dialog);
		if (jumpToScalingModesRequested) {
			if (const auto& rootPage = App::Get().RootPage()) {
				if (jumpToScalingModeIdx) {
					rootPage->NavigateToScalingMode(*jumpToScalingModeIdx);
				} else {
					rootPage->NavigateToScalingModes();
				}
			}
			co_return;
		}
		if (result != ContentDialogResult::Primary && !activatedByDoubleClick) co_return;
		const ManualCaptureSource* source = currentSource();
		const ManualCaptureOptions opts = currentOptions();
		const ManualCapturePreview launchPreview = source
			? service.PreviewManualCapture(*source, opts)
			: ManualCapturePreview{};
		if (source && service.StartManualCapture(*source, opts)) {
			if (isDisplayTab) {
				std::wstring modeName;
				if (opts.scalingModeOverride && *opts.scalingModeOverride >= 0 &&
					size_t(*opts.scalingModeOverride) < scalingModes.size()) {
					modeName = scalingModes[*opts.scalingModeOverride].name;
				}
				AppSettings::Get().SetLastMonitorCapture(
					selectedDisplayId,
					std::wstring(opts.outputDisplayId),
					opts.outputDisplayId == selectedDisplayId,
					std::move(modeName));
			} else if (windowedOverride.has_value()) {
				AppSettings::Get().SetLastWindowCaptureWindowed(*windowedOverride);
			} else if (preferredWindowed.has_value()) {
				AppSettings::Get().SetLastWindowCaptureWindowed(*preferredWindowed);
			} else if (launchPreview.canUseWindowed) {
				AppSettings::Get().SetLastWindowCaptureWindowed(launchPreview.windowed);
			}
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
