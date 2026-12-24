#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <ShellScalingApi.h>
#include <cassert>
#include <cmath>
#include <iostream>
#include <string>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shcore.lib")

namespace winrt {
struct Point {
	float X = 0.0f;
	float Y = 0.0f;
};
struct Size {
	float Width = -1.0f;
	float Height = -1.0f;
};
}

namespace Magpie {

struct Logger {
	static Logger& Get() {
		static Logger instance;
		return instance;
	}
	void Win32Error(const char*) noexcept {}
};

struct MainWindow {
	HWND Handle() const noexcept { return _hwnd; }
	bool IsPlacementReady() const noexcept { return _isPlacementReady; }
	HWND _hwnd = nullptr;
	bool _isPlacementReady = false;
};

namespace implementation {
struct App {
	static App& Get() {
		static App instance;
		return instance;
	}
	Magpie::MainWindow& MainWindow() noexcept { return _mainWindow; }
	Magpie::MainWindow _mainWindow;
};
} // namespace implementation

struct AppSettings {
	winrt::Point _mainWindowCenter{};
	winrt::Size _mainWindowSizeInDips{ -1.0f, -1.0f };
	bool _isMainWindowMaximized = false;

	void _UpdateWindowPlacement() noexcept;
};

#include "UpdateWindowPlacement.inc"

} // namespace Magpie

namespace {

using namespace Magpie;

AppSettings g_settings;

LRESULT CALLBACK TestWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	if (msg == WM_DESTROY) {
		// Mirror MainWindow::_MessageHandler(WM_DESTROY):
		// Win32 has already cleared WS_VISIBLE before WM_DESTROY arrives.
		assert(!IsWindowVisible(hWnd));
		g_settings._UpdateWindowPlacement();
		implementation::App::Get().MainWindow()._isPlacementReady = false;
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

HWND CreateTestWindow(const wchar_t* className, int x, int y, int w, int h) {
	HWND hwnd = CreateWindowExW(
		0, className, L"PlacementTest", WS_OVERLAPPEDWINDOW,
		x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	assert(hwnd != nullptr);
	auto& mw = implementation::App::Get().MainWindow();
	mw._hwnd = hwnd;
	mw._isPlacementReady = false;
	return hwnd;
}

void CloseAndVerifyDestroyed(HWND hwnd) {
	SendMessageW(hwnd, WM_CLOSE, 0, 0);
	assert(!IsWindow(hwnd));
	implementation::App::Get().MainWindow()._hwnd = nullptr;
}

} // namespace

int main() {
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	const wchar_t* className = L"MagpieMainWindowPlacementTestClass";
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = TestWndProc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = className;
	assert(RegisterClassExW(&wc) != 0);

	auto& mw = implementation::App::Get().MainWindow();

	// 1. Normal window closed via WM_CLOSE -> WM_DESTROY must clear _isMainWindowMaximized (true -> false)
	//    and persist final normal rect.
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = true;
		HWND h = CreateTestWindow(className, 140, 130, 720, 480);
		ShowWindow(h, SW_SHOWNORMAL);
		mw._isPlacementReady = true;
		CloseAndVerifyDestroyed(h);
		assert(!g_settings._isMainWindowMaximized);
		assert(g_settings._mainWindowSizeInDips.Width > 0.0f);
		assert(g_settings._mainWindowSizeInDips.Height > 0.0f);
	}

	// 2. Maximized window closed via WM_CLOSE -> WM_DESTROY must set _isMainWindowMaximized (false -> true).
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = false;
		HWND h = CreateTestWindow(className, 150, 140, 700, 460);
		ShowWindow(h, SW_SHOWMAXIMIZED);
		mw._isPlacementReady = true;
		CloseAndVerifyDestroyed(h);
		assert(g_settings._isMainWindowMaximized);
		assert(g_settings._mainWindowSizeInDips.Width > 0.0f);
	}

	// 3. Maximized -> SW_HIDE (RegionPickerService temporary hide) must preserve maximized=true on Save.
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = false;
		HWND h = CreateTestWindow(className, 160, 150, 680, 440);
		ShowWindow(h, SW_SHOWMAXIMIZED);
		mw._isPlacementReady = true;
		ShowWindow(h, SW_HIDE);
		assert(!IsWindowVisible(h));
		g_settings._UpdateWindowPlacement();
		assert(g_settings._isMainWindowMaximized);
		DestroyWindow(h);
		mw._hwnd = nullptr;
	}

	// 4. Normal -> SW_HIDE must record maximized=false on Save.
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = true;
		HWND h = CreateTestWindow(className, 160, 150, 680, 440);
		ShowWindow(h, SW_SHOWNORMAL);
		mw._isPlacementReady = true;
		ShowWindow(h, SW_HIDE);
		g_settings._UpdateWindowPlacement();
		assert(!g_settings._isMainWindowMaximized);
		DestroyWindow(h);
		mw._hwnd = nullptr;
	}

	// 5. Maximized -> Minimized -> WM_DESTROY must preserve maximized=true via WPF_RESTORETOMAXIMIZED.
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = false;
		HWND h = CreateTestWindow(className, 170, 160, 660, 420);
		ShowWindow(h, SW_SHOWMAXIMIZED);
		ShowWindow(h, SW_MINIMIZE);
		mw._isPlacementReady = true;
		CloseAndVerifyDestroyed(h);
		assert(g_settings._isMainWindowMaximized);
	}

	// 6. Normal -> Minimized -> WM_DESTROY must update maximized to false.
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = true;
		HWND h = CreateTestWindow(className, 180, 170, 660, 420);
		ShowWindow(h, SW_SHOWNORMAL);
		ShowWindow(h, SW_MINIMIZE);
		mw._isPlacementReady = true;
		CloseAndVerifyDestroyed(h);
		assert(!g_settings._isMainWindowMaximized);
	}

	// 7. Maximized -> Restored to Normal -> Minimized -> WM_DESTROY must update maximized to false.
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = true;
		HWND h = CreateTestWindow(className, 190, 180, 660, 420);
		ShowWindow(h, SW_SHOWMAXIMIZED);
		ShowWindow(h, SW_RESTORE);
		ShowWindow(h, SW_MINIMIZE);
		mw._isPlacementReady = true;
		CloseAndVerifyDestroyed(h);
		assert(!g_settings._isMainWindowMaximized);
	}

	// 8. Pre-Loaded (!IsPlacementReady) Save or early Destroy must NOT clobber saved maximized/rect.
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = true;
		g_settings._mainWindowCenter = { 777.0f, 555.0f };
		g_settings._mainWindowSizeInDips = { 980.0f, 690.0f };
		HWND h = CreateTestWindow(className, 100, 100, 600, 400);
		// Simulate early SaveAsync() before Content()->Loaded finishes.
		assert(!mw.IsPlacementReady());
		g_settings._UpdateWindowPlacement();
		assert(g_settings._isMainWindowMaximized);
		assert(std::fabs(g_settings._mainWindowCenter.X - 777.0f) < 0.01f);
		assert(std::fabs(g_settings._mainWindowSizeInDips.Width - 980.0f) < 0.01f);
		// Simulate App::Quit() before Loaded completes.
		DestroyWindow(h);
		mw._hwnd = nullptr;
		assert(g_settings._isMainWindowMaximized);
		assert(std::fabs(g_settings._mainWindowCenter.X - 777.0f) < 0.01f);
		assert(std::fabs(g_settings._mainWindowSizeInDips.Width - 980.0f) < 0.01f);
	}

	// 9. MainWindow::Create() maximized animation trick -> WM_DESTROY preserves maximized=true & normal rect.
	{
		g_settings = AppSettings{};
		g_settings._isMainWindowMaximized = true;
		HWND h = CreateTestWindow(className, 150, 150, 700, 500);
		WINDOWPLACEMENT wp{ sizeof(wp) };
		assert(GetWindowPlacement(h, &wp));
		HMONITOR hMon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
		MONITORINFO mi{ sizeof(mi) };
		assert(GetMonitorInfoW(hMon, &mi));
		SetWindowPos(h, nullptr, mi.rcWork.left, mi.rcWork.top,
			mi.rcWork.right - mi.rcWork.left, mi.rcWork.bottom - mi.rcWork.top, SWP_SHOWWINDOW);
		// Mid-trick Save must still be blocked while !IsPlacementReady.
		g_settings._UpdateWindowPlacement();
		assert(g_settings._isMainWindowMaximized);
		wp.showCmd = SW_SHOWMAXIMIZED;
		assert(SetWindowPlacement(h, &wp));
		mw._isPlacementReady = true;
		CloseAndVerifyDestroyed(h);
		assert(g_settings._isMainWindowMaximized);
		UINT dpi = 96;
		UINT dpiY = 96;
		if (FAILED(GetDpiForMonitor(hMon, MDT_EFFECTIVE_DPI, &dpi, &dpiY)) || dpi == 0) {
			dpi = 96;
		}
		const float expectedW = 700.0f / (dpi / 96.0f);
		assert(std::fabs(g_settings._mainWindowSizeInDips.Width - expectedW) < 2.0f);
	}

	std::cout << "PASS: MainWindow placement persistence across WM_DESTROY, SW_HIDE, SW_MINIMIZE, and pre-Loaded guard\n";
	return 0;
}
