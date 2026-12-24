#pragma once
#include "RootPage.h"
#include "XamlWindow.h"

namespace Magpie {

class MainWindow final : public XamlWindowT<MainWindow, winrt::com_ptr<winrt::Magpie::implementation::RootPage>> {
	using base_type = XamlWindowT<MainWindow, winrt::com_ptr<winrt::Magpie::implementation::RootPage>>;
	friend WindowBaseT<MainWindow>;
public:
	bool Create(bool startMinimized = false) noexcept;

	void Show() const noexcept;

	bool IsPlacementReady() const noexcept {
		return _isPlacementReady;
	}

protected:
	LRESULT _MessageHandler(UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

private:
	std::pair<POINT, SIZE> _CreateWindow() noexcept;

	void _UpdateTheme() noexcept;

	static LRESULT CALLBACK _TitleBarWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

	LRESULT _TitleBarMessageHandler(UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

	void _ResizeTitleBarWindow() noexcept;

	MultithreadEvent<bool>::EventRevoker _appThemeChangedRevoker;

	wil::unique_hwnd _hwndTitleBar;
	HWND _hwndMaximizeButton = NULL;
	bool _trackingMouse = false;

	bool _smoothResizedEnabled = false;
	bool _isPlacementReady = false;
};

}
