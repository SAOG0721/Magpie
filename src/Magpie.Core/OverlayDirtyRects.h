#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Magpie {

struct OverlayDirtyRectPlan {
	std::vector<RECT> dirtyRects;
	bool useFullFrame = false;
};

inline OverlayDirtyRectPlan CoalesceOverlayDirtyRects(
	std::span<const RECT> current,
	std::span<const RECT> previous,
	LONG width,
	LONG height,
	size_t maxRects = 8
) noexcept {
	OverlayDirtyRectPlan plan;
	if (width <= 0 || height <= 0) {
		plan.useFullFrame = true;
		return plan;
	}

	constexpr LONG PAD = 2;
	std::vector<RECT> rects;
	rects.reserve(current.size() + previous.size());

	auto appendRects = [&](std::span<const RECT> src) {
		for (const RECT& raw : src) {
			if (raw.right <= raw.left || raw.bottom <= raw.top) {
				continue;
			}
			const LONG clampedLeft = (std::max)(LONG{ 0 }, (std::min)(raw.left, width));
			const LONG clampedTop = (std::max)(LONG{ 0 }, (std::min)(raw.top, height));
			const LONG clampedRight = (std::max)(LONG{ 0 }, (std::min)(raw.right, width));
			const LONG clampedBottom = (std::max)(LONG{ 0 }, (std::min)(raw.bottom, height));
			if (clampedRight <= clampedLeft || clampedBottom <= clampedTop) {
				continue;
			}
			const RECT padded{
				clampedLeft > PAD ? clampedLeft - PAD : LONG{ 0 },
				clampedTop > PAD ? clampedTop - PAD : LONG{ 0 },
				(width - clampedRight) > PAD ? clampedRight + PAD : width,
				(height - clampedBottom) > PAD ? clampedBottom + PAD : height
			};
			if (padded.right > padded.left && padded.bottom > padded.top) {
				rects.push_back(padded);
			}
		}
	};

	appendRects(current);
	appendRects(previous);

	if (rects.empty()) {
		return plan;
	}

	if (maxRects == 0) {
		plan.useFullFrame = true;
		return plan;
	}

	auto overlapsOrAdjacent = [](const RECT& a, const RECT& b) noexcept -> bool {
		const bool xOverlap = a.left < b.right && b.left < a.right;
		const bool yOverlap = a.top < b.bottom && b.top < a.bottom;
		const bool xTouch = a.left <= b.right && b.left <= a.right;
		const bool yTouch = a.top <= b.bottom && b.top <= a.bottom;
		return (xOverlap && yTouch) || (xTouch && yOverlap);
	};

	auto rectUnion = [](const RECT& a, const RECT& b) noexcept -> RECT {
		return RECT{
			(std::min)(a.left, b.left),
			(std::min)(a.top, b.top),
			(std::max)(a.right, b.right),
			(std::max)(a.bottom, b.bottom)
		};
	};

	auto rectArea = [](const RECT& r) noexcept -> int64_t {
		return static_cast<int64_t>(r.right - r.left) * static_cast<int64_t>(r.bottom - r.top);
	};

	auto mergeOverlappingOrAdjacent = [&]() noexcept {
		bool merged = true;
		while (merged) {
			merged = false;
			for (size_t i = 0; i < rects.size() && !merged; ++i) {
				for (size_t j = i + 1; j < rects.size(); ++j) {
					if (overlapsOrAdjacent(rects[i], rects[j])) {
						rects[i] = rectUnion(rects[i], rects[j]);
						rects.erase(rects.begin() + static_cast<ptrdiff_t>(j));
						merged = true;
						break;
					}
				}
			}
		}
	};

	mergeOverlappingOrAdjacent();

	while (rects.size() > maxRects) {
		size_t bestI = 0;
		size_t bestJ = 1;
		int64_t bestIncrease = (std::numeric_limits<int64_t>::max)();

		for (size_t i = 0; i < rects.size(); ++i) {
			const int64_t areaI = rectArea(rects[i]);
			for (size_t j = i + 1; j < rects.size(); ++j) {
				const RECT mergedRect = rectUnion(rects[i], rects[j]);
				const int64_t increase = rectArea(mergedRect) - (areaI + rectArea(rects[j]));
				if (increase < bestIncrease) {
					bestIncrease = increase;
					bestI = i;
					bestJ = j;
				}
			}
		}

		rects[bestI] = rectUnion(rects[bestI], rects[bestJ]);
		rects.erase(rects.begin() + static_cast<ptrdiff_t>(bestJ));
		mergeOverlappingOrAdjacent();
	}

	int64_t totalArea = 0;
	for (const RECT& r : rects) {
		totalArea += rectArea(r);
	}

	const int64_t frameArea = static_cast<int64_t>(width) * static_cast<int64_t>(height);
	if (totalArea * 5 > frameArea * 3) {
		plan.useFullFrame = true;
		return plan;
	}

	plan.dirtyRects = std::move(rects);
	return plan;
}

}
