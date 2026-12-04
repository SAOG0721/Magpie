#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>

namespace Magpie {

inline bool IsValidSourceCropping(double left, double top, double right, double bottom,
	double width, double height, double minSize) noexcept {
	return std::isfinite(left) && std::isfinite(top) && std::isfinite(right) && std::isfinite(bottom) &&
		left >= 0 && top >= 0 && right >= 0 && bottom >= 0 &&
		width - left - right >= minSize && height - top - bottom >= minSize;
}

inline bool ComputeCroppingFromScreenRect(
	const RECT& baseSrcRect,
	const RECT& targetScreenRect,
	int minSize,
	float& outLeft,
	float& outTop,
	float& outRight,
	float& outBottom,
	RECT* outClampedRect = nullptr
) noexcept {
	if (minSize <= 0 || baseSrcRect.right <= baseSrcRect.left || baseSrcRect.bottom <= baseSrcRect.top) {
		return false;
	}

	const RECT clamped{
		std::max(baseSrcRect.left, targetScreenRect.left),
		std::max(baseSrcRect.top, targetScreenRect.top),
		std::min(baseSrcRect.right, targetScreenRect.right),
		std::min(baseSrcRect.bottom, targetScreenRect.bottom)
	};
	if (clamped.right - clamped.left < minSize || clamped.bottom - clamped.top < minSize) {
		return false;
	}

	const double left = double(clamped.left) - baseSrcRect.left;
	const double top = double(clamped.top) - baseSrcRect.top;
	const double right = double(baseSrcRect.right) - clamped.right;
	const double bottom = double(baseSrcRect.bottom) - clamped.bottom;
	const double width = double(baseSrcRect.right) - baseSrcRect.left;
	const double height = double(baseSrcRect.bottom) - baseSrcRect.top;
	if (!IsValidSourceCropping(left, top, right, bottom, width, height, double(minSize))) {
		return false;
	}

	outLeft = static_cast<float>(left);
	outTop = static_cast<float>(top);
	outRight = static_cast<float>(right);
	outBottom = static_cast<float>(bottom);
	if (outClampedRect) {
		*outClampedRect = clamped;
	}
	return true;
}

// These are uncropped, physical screen coordinates. Use the monitor bounds,
// not its work area or the future scaling window's position and size.
inline bool SourceWindowCoversMonitor(
	const RECT& frameRect, const RECT& clientRect, const RECT& monitorRect
) noexcept {
	if (monitorRect.left >= monitorRect.right || monitorRect.top >= monitorRect.bottom) {
		return false;
	}
	const auto covers = [&monitorRect](const RECT& rect) noexcept {
		return rect.left <= monitorRect.left && rect.top <= monitorRect.top &&
			rect.right >= monitorRect.right && rect.bottom >= monitorRect.bottom;
	};
	return covers(frameRect) || covers(clientRect);
}

}
