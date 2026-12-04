#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <string>
#include <vector>

namespace Magpie {

enum class DetectedElementSource : uint8_t {
	TopLevelWindow = 0,
	UiaElement = 1,
	ChildWindow = 2
};

enum class TargetBlockReason : uint8_t {
	None = 0,
	ForbiddenSystemWindow,
	HigherIntegrityLevel,
	TooSmall
};

struct DetectedRegionCandidate {
	RECT screenRect{};
	HWND rootHwnd = nullptr;
	HWND childHwnd = nullptr; // Non-null only for real WS_CHILD HWND
	DetectedElementSource source = DetectedElementSource::TopLevelWindow;
	std::wstring label;
	std::wstring processName;
	TargetBlockReason blockReason = TargetBlockReason::None;
};

struct PointDetectionResult {
	POINT queryPoint{};
	HWND rootHwnd = nullptr;
	std::wstring windowTitle;
	std::wstring processName;
	TargetBlockReason windowBlockReason = TargetBlockReason::None;
	std::vector<DetectedRegionCandidate> candidates; // Deduplicated, area ascending (innermost first)
};

inline int64_t RectArea(const RECT& r) noexcept {
	const int64_t w = std::max<int64_t>(0, int64_t(r.right) - r.left);
	const int64_t h = std::max<int64_t>(0, int64_t(r.bottom) - r.top);
	return w * h;
}

inline bool RectsNearlyEqual(const RECT& a, const RECT& b, int tolerancePx = 2) noexcept {
	return std::abs(a.left - b.left) <= tolerancePx &&
		std::abs(a.top - b.top) <= tolerancePx &&
		std::abs(a.right - b.right) <= tolerancePx &&
		std::abs(a.bottom - b.bottom) <= tolerancePx;
}

inline bool RectContainsRect(const RECT& outer, const RECT& inner, int tolerancePx = 4) noexcept {
	return inner.left >= outer.left - tolerancePx &&
		inner.top >= outer.top - tolerancePx &&
		inner.right <= outer.right + tolerancePx &&
		inner.bottom <= outer.bottom + tolerancePx;
}

inline int SourcePriority(DetectedElementSource source) noexcept {
	switch (source) {
	case DetectedElementSource::ChildWindow:
		return 3;
	case DetectedElementSource::UiaElement:
		return 2;
	case DetectedElementSource::TopLevelWindow:
	default:
		return 1;
	}
}

inline std::vector<DetectedRegionCandidate> BuildMergedCandidateStack(
	const RECT& rootBounds,
	std::vector<DetectedRegionCandidate> rawCandidates,
	int minSize = 64,
	int dedupTolerancePx = 4
) {
	std::vector<DetectedRegionCandidate> filtered;
	filtered.reserve(rawCandidates.size());

	for (auto& cand : rawCandidates) {
		RECT clamped{
			std::max(rootBounds.left, cand.screenRect.left),
			std::max(rootBounds.top, cand.screenRect.top),
			std::min(rootBounds.right, cand.screenRect.right),
			std::min(rootBounds.bottom, cand.screenRect.bottom)
		};
		const int w = clamped.right - clamped.left;
		const int h = clamped.bottom - clamped.top;
		if (w <= 0 || h <= 0) {
			continue;
		}
		if (w < minSize || h < minSize) {
			if (cand.source == DetectedElementSource::TopLevelWindow) {
				cand.screenRect = clamped;
				if (cand.blockReason == TargetBlockReason::None) {
					cand.blockReason = TargetBlockReason::TooSmall;
				}
				filtered.push_back(std::move(cand));
			}
			continue;
		}
		cand.screenRect = clamped;
		filtered.push_back(std::move(cand));
	}

	// Sort by area ascending, breaking ties by source priority descending
	// (ChildWindow > UiaElement > TopLevelWindow).
	std::stable_sort(filtered.begin(), filtered.end(), [](const DetectedRegionCandidate& a, const DetectedRegionCandidate& b) {
		const int64_t areaA = RectArea(a.screenRect);
		const int64_t areaB = RectArea(b.screenRect);
		if (areaA != areaB) {
			return areaA < areaB;
		}
		return SourcePriority(a.source) > SourcePriority(b.source);
	});

	std::vector<DetectedRegionCandidate> merged;
	merged.reserve(filtered.size());
	for (auto& cand : filtered) {
		bool replacedOrSkipped = false;
		for (auto& existing : merged) {
			if (RectsNearlyEqual(existing.screenRect, cand.screenRect, dedupTolerancePx)) {
				// Prefer ChildWindow over UiaElement over TopLevelWindow so dynamic child HWND tracking is retained.
				if (SourcePriority(cand.source) > SourcePriority(existing.source)) {
					existing = std::move(cand);
				}
				replacedOrSkipped = true;
				break;
			}
		}
		if (!replacedOrSkipped) {
			merged.push_back(std::move(cand));
		}
	}

	// Re-sort strictly by area ascending after possible replacements.
	std::stable_sort(merged.begin(), merged.end(), [](const DetectedRegionCandidate& a, const DetectedRegionCandidate& b) {
		return RectArea(a.screenRect) < RectArea(b.screenRect);
	});

	return merged;
}

enum class HoverRefineDecision : uint8_t {
	AcceptRefined = 0,
	KeepCurrentStable = 1
};

struct HoverRefineResolution {
	HoverRefineDecision decision = HoverRefineDecision::AcceptRefined;
	size_t selectedIndex = 0;
};

inline HoverRefineResolution ResolveHoverRefinement(
	const std::vector<DetectedRegionCandidate>& refined,
	POINT pt,
	bool hasCurrent,
	const RECT& currentRect,
	bool userPinnedLevel,
	int dedupTolerancePx = 4
) noexcept {
	if (refined.empty()) {
		return { HoverRefineDecision::KeepCurrentStable, 0 };
	}
	const bool ptInside = pt.x >= currentRect.left && pt.x < currentRect.right &&
		pt.y >= currentRect.top && pt.y < currentRect.bottom;
	if (!hasCurrent || !ptInside) {
		return { HoverRefineDecision::AcceptRefined, 0 };
	}

	if (userPinnedLevel) {
		for (size_t i = 0; i < refined.size(); ++i) {
			if (RectsNearlyEqual(refined[i].screenRect, currentRect, dedupTolerancePx)) {
				return { HoverRefineDecision::AcceptRefined, i };
			}
		}
		return { HoverRefineDecision::KeepCurrentStable, 0 };
	}

	const RECT& innermost = refined[0].screenRect;
	const int64_t curArea = RectArea(currentRect);
	const int64_t innerArea = RectArea(innermost);

	if (RectsNearlyEqual(innermost, currentRect, dedupTolerancePx)) {
		return { HoverRefineDecision::AcceptRefined, 0 };
	}

	// Strictly smaller nested control inside currentRect -> allow smooth drill-in.
	if (curArea > 0 && innerArea > 0 &&
		innerArea * 100 < curArea * 92 &&
		RectContainsRect(currentRect, innermost, dedupTolerancePx)) {
		return { HoverRefineDecision::AcceptRefined, 0 };
	}

	// Enclosing outer container (e.g. cursor grazed a transparent overlay/gap) -> stay stable on currentRect.
	if (innerArea >= curArea && RectContainsRect(innermost, currentRect, dedupTolerancePx)) {
		for (size_t i = 0; i < refined.size(); ++i) {
			if (RectsNearlyEqual(refined[i].screenRect, currentRect, dedupTolerancePx)) {
				return { HoverRefineDecision::AcceptRefined, i };
			}
		}
		return { HoverRefineDecision::KeepCurrentStable, 0 };
	}

	// Overlapping sibling: only switch if strictly smaller, otherwise keep current stable.
	if (curArea > 0 && innerArea * 100 < curArea * 92) {
		return { HoverRefineDecision::AcceptRefined, 0 };
	}
	return { HoverRefineDecision::KeepCurrentStable, 0 };
}

inline std::wstring FormatAspectRatio(int width, int height) {
	if (width <= 0 || height <= 0) {
		return L"";
	}
	const double ratio = double(width) / double(height);
	struct KnownRatio {
		double value;
		const wchar_t* label;
	};
	static constexpr KnownRatio known[] = {
		{ 16.0 / 9.0, L"16:9" },
		{ 16.0 / 10.0, L"16:10" },
		{ 4.0 / 3.0, L"4:3" },
		{ 21.0 / 9.0, L"21:9" },
		{ 64.0 / 27.0, L"21:9" },
		{ 43.0 / 18.0, L"21:9" },
		{ 32.0 / 9.0, L"32:9" },
		{ 3.0 / 2.0, L"3:2" },
		{ 5.0 / 4.0, L"5:4" },
		{ 1.0, L"1:1" },
		{ 9.0 / 16.0, L"9:16" }
	};
	for (const auto& k : known) {
		if (std::abs(ratio - k.value) < 0.015) {
			return k.label;
		}
	}

	const int g = std::gcd(width, height);
	const int rw = width / g;
	const int rh = height / g;
	if (rw <= 32 && rh <= 32) {
		return std::to_wstring(rw) + L":" + std::to_wstring(rh);
	}

	wchar_t buf[32]{};
	swprintf_s(buf, L"%.2f:1", ratio);
	return buf;
}

inline RECT SnapRectEdgesToCandidates(
	RECT rect,
	const std::vector<RECT>& snapTargets,
	int thresholdPx = 6
) noexcept {
	if (thresholdPx <= 0 || snapTargets.empty()) {
		return rect;
	}

	auto snapCoord = [thresholdPx](LONG value, auto extractCoord, const std::vector<RECT>& targets) noexcept -> LONG {
		LONG best = value;
		int bestDist = thresholdPx + 1;
		for (const RECT& t : targets) {
			const LONG c = extractCoord(t);
			const int dist = std::abs(int(value - c));
			if (dist < bestDist) {
				bestDist = dist;
				best = c;
			}
		}
		return best;
	};

	const LONG snappedLeft = snapCoord(rect.left, [](const RECT& r) noexcept { return r.left; }, snapTargets);
	const LONG snappedRight = snapCoord(rect.right, [](const RECT& r) noexcept { return r.right; }, snapTargets);
	const LONG snappedTop = snapCoord(rect.top, [](const RECT& r) noexcept { return r.top; }, snapTargets);
	const LONG snappedBottom = snapCoord(rect.bottom, [](const RECT& r) noexcept { return r.bottom; }, snapTargets);

	if (snappedRight > snappedLeft) {
		rect.left = snappedLeft;
		rect.right = snappedRight;
	}
	if (snappedBottom > snappedTop) {
		rect.top = snappedTop;
		rect.bottom = snappedBottom;
	}
	return rect;
}

} // namespace Magpie
