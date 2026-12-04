#define NOMINMAX
#include "SourceWindowGeometry.h"
#include "RegionPickerGeometry.h"
#include <cassert>
#include <iostream>

using namespace Magpie;

static void TestComputeCroppingFromScreenRect() {
	// 1. PotPlayer 1940x1160 outer base rect with 1920x1080 inner video child rect.
	const RECT base{ 100, 50, 2040, 1210 };
	const RECT video{ 110, 82, 2030, 1162 };
	float l = 0, t = 0, r = 0, b = 0;
	RECT clamped{};
	assert(ComputeCroppingFromScreenRect(base, video, 64, l, t, r, b, &clamped));
	assert(l == 10.0f && t == 32.0f && r == 10.0f && b == 48.0f);
	assert(clamped.left == 110 && clamped.top == 82 && clamped.right == 2030 && clamped.bottom == 1162);
	assert(clamped.right - clamped.left == 1920 && clamped.bottom - clamped.top == 1080);

	// 2. Out-of-bounds free drag clamps strictly inside baseSrcRect.
	const RECT overDrag{ 50, 10, 2100, 1300 };
	assert(ComputeCroppingFromScreenRect(base, overDrag, 64, l, t, r, b, &clamped));
	assert(l == 0.0f && t == 0.0f && r == 0.0f && b == 0.0f);
	assert(clamped.left == base.left && clamped.right == base.right);

	// 3. Reject regions smaller than 64x64.
	const RECT tiny{ 200, 200, 263, 300 };
	assert(!ComputeCroppingFromScreenRect(base, tiny, 64, l, t, r, b));
	const RECT exactMin{ 200, 200, 264, 264 };
	assert(ComputeCroppingFromScreenRect(base, exactMin, 64, l, t, r, b));

	// 4. Multi-monitor negative screen coordinates.
	const RECT negBase{ -2560, -1440, 0, 0 };
	const RECT negVideo{ -2240, -1260, -320, -180 };
	assert(ComputeCroppingFromScreenRect(negBase, negVideo, 64, l, t, r, b, &clamped));
	assert(l == 320.0f && t == 180.0f && r == 320.0f && b == 180.0f);
	assert(clamped.right - clamped.left == 1920 && clamped.bottom - clamped.top == 1080);
}

static void TestBuildMergedCandidateStack() {
	const RECT rootBounds{ 100, 50, 2040, 1210 };
	HWND rootHwnd = reinterpret_cast<HWND>(0x1000);
	HWND videoChild = reinterpret_cast<HWND>(0x2000);

	std::vector<DetectedRegionCandidate> raw;
	// Top-level window
	raw.push_back(DetectedRegionCandidate{
		.screenRect = rootBounds,
		.rootHwnd = rootHwnd,
		.source = DetectedElementSource::TopLevelWindow,
		.label = L"PotPlayer"
	});
	// UIA element matching the same 1920x1080 video rect within 1px
	raw.push_back(DetectedRegionCandidate{
		.screenRect = { 111, 82, 2030, 1161 },
		.rootHwnd = rootHwnd,
		.source = DetectedElementSource::UiaElement,
		.label = L"Pane"
	});
	// Real Win32 WS_CHILD video HWND — must win dedup over UIA to preserve childHwnd!
	raw.push_back(DetectedRegionCandidate{
		.screenRect = { 110, 82, 2030, 1162 },
		.rootHwnd = rootHwnd,
		.childHwnd = videoChild,
		.source = DetectedElementSource::ChildWindow,
		.label = L"PotPlayerDirect3D"
	});
	// Sub-64px button must be filtered out
	raw.push_back(DetectedRegionCandidate{
		.screenRect = { 120, 1170, 150, 1200 },
		.rootHwnd = rootHwnd,
		.source = DetectedElementSource::UiaElement,
		.label = L"PlayButton"
	});

	const auto stack = BuildMergedCandidateStack(rootBounds, std::move(raw), 64, 2);
	assert(stack.size() == 2);
	// Innermost first: video child HWND
	assert(stack[0].source == DetectedElementSource::ChildWindow);
	assert(stack[0].childHwnd == videoChild);
	assert(stack[0].screenRect.right - stack[0].screenRect.left == 1920);
	// Coarsest last: top-level window
	assert(stack[1].source == DetectedElementSource::TopLevelWindow);
	assert(stack[1].childHwnd == nullptr);
}

static void TestAspectAndSnap() {
	assert(FormatAspectRatio(1920, 1080) == L"16:9");
	assert(FormatAspectRatio(2560, 1080) == L"21:9");
	assert(FormatAspectRatio(1024, 768) == L"4:3");
	assert(FormatAspectRatio(1000, 1000) == L"1:1");

	const std::vector<RECT> targets = { RECT{ 110, 82, 2030, 1162 } };
	const RECT nearEdge{ 114, 78, 2026, 1165 };
	const RECT snapped = SnapRectEdgesToCandidates(nearEdge, targets, 6);
	assert(snapped.left == 110 && snapped.top == 82 && snapped.right == 2030 && snapped.bottom == 1162);

	const RECT farEdge{ 130, 100, 2000, 1140 };
	const RECT unsnapped = SnapRectEdgesToCandidates(farEdge, targets, 6);
	assert(unsnapped.left == 130 && unsnapped.top == 100 && unsnapped.right == 2000 && unsnapped.bottom == 1140);
}

static void TestHoverRefinementStability() {
	const RECT chromeWin{ 0, 0, 2560, 1392 };
	const RECT bilibiliVideo{ 205, 293, 1899, 1246 }; // 1694x953
	const RECT innerPip{ 1500, 950, 1880, 1200 };     // 380x250 nested control inside video
	const POINT insideVideo{ 900, 700 };
	const POINT insidePip{ 1650, 1050 };
	const POINT outsideVideo{ 2200, 700 };

	auto makeCand = [](RECT r, DetectedElementSource src) {
		DetectedRegionCandidate c;
		c.screenRect = r;
		c.source = src;
		return c;
	};

	// 1. Cursor stays inside video and UIA returns video within 4px -> AcceptRefined at index 0.
	{
		std::vector<DetectedRegionCandidate> refined = {
			makeCand({ 206, 293, 1899, 1245 }, DetectedElementSource::UiaElement),
			makeCand(chromeWin, DetectedElementSource::TopLevelWindow)
		};
		const auto res = ResolveHoverRefinement(refined, insideVideo, true, bilibiliVideo, false, 4);
		assert(res.decision == HoverRefineDecision::AcceptRefined && res.selectedIndex == 0);
	}

	// 2. Cursor stays inside video, UIA grazes overlay gap and only hits outer Chrome Document -> KeepCurrentStable!
	{
		std::vector<DetectedRegionCandidate> refined = {
			makeCand(chromeWin, DetectedElementSource::TopLevelWindow)
		};
		const auto res = ResolveHoverRefinement(refined, insideVideo, true, bilibiliVideo, false, 4);
		assert(res.decision == HoverRefineDecision::KeepCurrentStable);
	}

	// 3. Cursor rests on a strictly smaller nested control inside video -> smooth drill-in!
	{
		std::vector<DetectedRegionCandidate> refined = {
			makeCand(innerPip, DetectedElementSource::UiaElement),
			makeCand(bilibiliVideo, DetectedElementSource::UiaElement),
			makeCand(chromeWin, DetectedElementSource::TopLevelWindow)
		};
		const auto res = ResolveHoverRefinement(refined, insidePip, true, bilibiliVideo, false, 4);
		assert(res.decision == HoverRefineDecision::AcceptRefined && res.selectedIndex == 0);
	}

	// 4. User manually pinned video level via Wheel/Tab -> stays locked on video even over innerPip!
	{
		std::vector<DetectedRegionCandidate> refined = {
			makeCand(innerPip, DetectedElementSource::UiaElement),
			makeCand(bilibiliVideo, DetectedElementSource::UiaElement),
			makeCand(chromeWin, DetectedElementSource::TopLevelWindow)
		};
		const auto res = ResolveHoverRefinement(refined, insidePip, true, bilibiliVideo, true, 4);
		assert(res.decision == HoverRefineDecision::AcceptRefined && res.selectedIndex == 1);

		// Once cursor moves outside pinned video rect -> freely switches to new area (index 0).
		const RECT sidebarCard{ 1950, 300, 2500, 800 };
		std::vector<DetectedRegionCandidate> refinedOut = {
			makeCand(sidebarCard, DetectedElementSource::UiaElement),
			makeCand(chromeWin, DetectedElementSource::TopLevelWindow)
		};
		const auto resOut = ResolveHoverRefinement(refinedOut, outsideVideo, true, bilibiliVideo, true, 4);
		assert(resOut.decision == HoverRefineDecision::AcceptRefined && resOut.selectedIndex == 0);
	}

	// 5. 4px default dedup merges 3px-apart nested web divs cleanly.
	{
		std::vector<DetectedRegionCandidate> raw = {
			makeCand({ 205, 293, 1899, 1246 }, DetectedElementSource::UiaElement),
			makeCand({ 208, 295, 1897, 1244 }, DetectedElementSource::UiaElement),
			makeCand(chromeWin, DetectedElementSource::TopLevelWindow)
		};
		const auto stack = BuildMergedCandidateStack(chromeWin, std::move(raw));
		assert(stack.size() == 2);
	}
}

int main() {
	TestComputeCroppingFromScreenRect();
	TestBuildMergedCandidateStack();
	TestAspectAndSnap();
	TestHoverRefinementStability();
	std::cout << "PASS: RegionPickerTests (cropping, candidate merge/dedup, aspect, magnetic snap, hover stability)\n";
	return 0;
}
