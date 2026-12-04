#pragma once

namespace Magpie {

struct WindowHelper {
	static bool IsStartMenu(HWND hWnd) noexcept;

	static bool IsScreenCaptureOverlayWindow(HWND hWnd) noexcept;

	static bool IsForbiddenSystemWindow(HWND hwndSrc) noexcept;

	static bool CalcBaseSourceRect(HWND hWnd, bool captureTitleBar, RECT& outBaseSrcRect) noexcept;
};

}
