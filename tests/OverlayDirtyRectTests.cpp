#include "../src/Magpie.Core/OverlayDirtyRects.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool cond, const char* expr, int line) {
	if (!cond) {
		std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
		++g_failures;
	}
}

#define EXPECT(cond) Expect((cond), #cond, __LINE__)

bool RectEquals(const RECT& a, const RECT& b) {
	return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool RectContains(const RECT& outer, const RECT& inner) {
	return outer.left <= inner.left && outer.top <= inner.top &&
		outer.right >= inner.right && outer.bottom >= inner.bottom;
}

bool RectsDisjoint(const std::vector<RECT>& rects) {
	for (size_t i = 0; i < rects.size(); ++i) {
		for (size_t j = i + 1; j < rects.size(); ++j) {
			const RECT& a = rects[i];
			const RECT& b = rects[j];
			if (a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom) {
				return false;
			}
		}
	}
	return true;
}

bool CoveredByAny(const std::vector<RECT>& rects, const RECT& target) {
	for (const RECT& r : rects) {
		if (RectContains(r, target)) {
			return true;
		}
	}
	return false;
}

void TestEmptyCurrentAndPrevious() {
	const auto plan = Magpie::CoalesceOverlayDirtyRects({}, {}, 1920, 1080);
	EXPECT(!plan.useFullFrame);
	EXPECT(plan.dirtyRects.empty());
}

void TestCursorMoveFarApart() {
	const std::array<RECT, 1> prev{ RECT{ 100, 100, 132, 132 } };
	const std::array<RECT, 1> curr{ RECT{ 1200, 700, 1232, 732 } };
	const auto plan = Magpie::CoalesceOverlayDirtyRects(curr, prev, 1920, 1080);
	EXPECT(!plan.useFullFrame);
	EXPECT(plan.dirtyRects.size() == 2);
	EXPECT(RectsDisjoint(plan.dirtyRects));

	const RECT expectedCurr{ 1198, 698, 1234, 734 };
	const RECT expectedPrev{ 98, 98, 134, 134 };
	const bool matchesEitherOrder =
		(RectEquals(plan.dirtyRects[0], expectedCurr) && RectEquals(plan.dirtyRects[1], expectedPrev)) ||
		(RectEquals(plan.dirtyRects[0], expectedPrev) && RectEquals(plan.dirtyRects[1], expectedCurr));
	EXPECT(matchesEitherOrder);
}

void TestOverlappingAndAdjacentMerge() {
	// Overlapping pair
	{
		const std::array<RECT, 1> curr{ RECT{ 100, 100, 140, 140 } };
		const std::array<RECT, 1> prev{ RECT{ 120, 110, 160, 150 } };
		const auto plan = Magpie::CoalesceOverlayDirtyRects(curr, prev, 1920, 1080);
		EXPECT(!plan.useFullFrame);
		EXPECT(plan.dirtyRects.size() == 1);
		EXPECT(RectEquals(plan.dirtyRects[0], RECT{ 98, 98, 162, 152 }));
	}
	// Strictly adjacent after +2 pad: [100,100,120,120] -> [98,98,122,122], [124,100,144,120] -> [122,98,146,122]
	{
		const std::array<RECT, 2> curr{
			RECT{ 100, 100, 120, 120 },
			RECT{ 124, 100, 144, 120 }
		};
		const auto plan = Magpie::CoalesceOverlayDirtyRects(curr, {}, 1920, 1080);
		EXPECT(!plan.useFullFrame);
		EXPECT(plan.dirtyRects.size() == 1);
		EXPECT(RectEquals(plan.dirtyRects[0], RECT{ 98, 98, 146, 122 }));
	}
}

void TestOutOfBoundsNegativeAndDegenerate() {
	const std::array<RECT, 6> curr{
		RECT{ -100, -100, -10, -10 },     // completely negative -> drop
		RECT{ 1920, 0, 2000, 50 },        // completely right of screen -> drop
		RECT{ 50, 50, 50, 100 },          // zero width -> drop
		RECT{ 80, 90, 70, 80 },           // inverted -> drop
		RECT{ -10, -5, 20, 15 },          // partially top-left -> clamp to [0,0,20,15], pad to [0,0,22,17]
		RECT{ 1910, 1070, 1950, 1100 }    // partially bottom-right -> clamp to [1910,1070,1920,1080], pad to [1908,1068,1920,1080]
	};
	const auto plan = Magpie::CoalesceOverlayDirtyRects(curr, {}, 1920, 1080);
	EXPECT(!plan.useFullFrame);
	EXPECT(plan.dirtyRects.size() == 2);
	EXPECT(RectsDisjoint(plan.dirtyRects));

	const RECT expectedTL{ 0, 0, 22, 17 };
	const RECT expectedBR{ 1908, 1068, 1920, 1080 };
	const bool matches =
		(RectEquals(plan.dirtyRects[0], expectedTL) && RectEquals(plan.dirtyRects[1], expectedBR)) ||
		(RectEquals(plan.dirtyRects[0], expectedBR) && RectEquals(plan.dirtyRects[1], expectedTL));
	EXPECT(matches);

	// All invalid -> empty, useFullFrame == false
	const std::array<RECT, 3> allBad{
		RECT{ -20, -20, 0, 0 },
		RECT{ 10, 10, 10, 10 },
		RECT{ 1920, 1080, 1930, 1090 }
	};
	const auto emptyPlan = Magpie::CoalesceOverlayDirtyRects(allBad, {}, 1920, 1080);
	EXPECT(!emptyPlan.useFullFrame);
	EXPECT(emptyPlan.dirtyRects.empty());

	// Non-positive dimensions -> useFullFrame == true
	const auto badDims = Magpie::CoalesceOverlayDirtyRects({}, {}, 0, 1080);
	EXPECT(badDims.useFullFrame);
	EXPECT(badDims.dirtyRects.empty());
}

void TestCoalesceOverMaxRects() {
	std::vector<RECT> originals;
	// 12 disjoint small 20x20 rects arranged in a 4x3 grid well separated across 1920x1080.
	for (LONG row = 0; row < 3; ++row) {
		for (LONG col = 0; col < 4; ++col) {
			const LONG x = 50 + col * 450;
			const LONG y = 50 + row * 320;
			originals.push_back(RECT{ x, y, x + 20, y + 20 });
		}
	}
	const auto plan = Magpie::CoalesceOverlayDirtyRects(originals, {}, 1920, 1080, 8);
	EXPECT(!plan.useFullFrame);
	EXPECT(!plan.dirtyRects.empty());
	EXPECT(plan.dirtyRects.size() <= 8);
	EXPECT(RectsDisjoint(plan.dirtyRects));
	for (const RECT& orig : originals) {
		EXPECT(CoveredByAny(plan.dirtyRects, orig));
	}
}

void TestOver60PercentTriggersFullFrame() {
	// 1000 x 1000 = 1,000,000 px.
	// Rect covering 700 x 900 = 630,000 px (63% > 60%) -> useFullFrame == true.
	const std::array<RECT, 1> big{ RECT{ 100, 50, 800, 950 } };
	const auto bigPlan = Magpie::CoalesceOverlayDirtyRects(big, {}, 1000, 1000);
	EXPECT(bigPlan.useFullFrame);
	EXPECT(bigPlan.dirtyRects.empty());

	// Exact 60% boundary after clamping/padding: [0, 0, 600, 1000] with PAD=2 would expand right to 602 (60.2% > 60%).
	// So use [0, 0, 598, 1000] -> padded [0, 0, 600, 1000] = 600,000 px = exactly 60.0% -> NOT > 60%.
	const std::array<RECT, 1> exact60{ RECT{ 0, 0, 598, 1000 } };
	const auto exactPlan = Magpie::CoalesceOverlayDirtyRects(exact60, {}, 1000, 1000);
	EXPECT(!exactPlan.useFullFrame);
	EXPECT(exactPlan.dirtyRects.size() == 1);
	EXPECT(RectEquals(exactPlan.dirtyRects[0], RECT{ 0, 0, 600, 1000 }));
}

void TestDormantTransitionClearsPrevious() {
	const std::array<RECT, 1> prev{ RECT{ 500, 300, 564, 364 } };
	const auto plan = Magpie::CoalesceOverlayDirtyRects({}, prev, 1920, 1080);
	EXPECT(!plan.useFullFrame);
	EXPECT(plan.dirtyRects.size() == 1);
	EXPECT(RectEquals(plan.dirtyRects[0], RECT{ 498, 298, 566, 366 }));
}

} // namespace

int main() {
	TestEmptyCurrentAndPrevious();
	TestCursorMoveFarApart();
	TestOverlappingAndAdjacentMerge();
	TestOutOfBoundsNegativeAndDegenerate();
	TestCoalesceOverMaxRects();
	TestOver60PercentTriggersFullFrame();
	TestDormantTransitionClearsPrevious();

	if (g_failures != 0) {
		std::fprintf(stderr, "OverlayDirtyRectTests FAILED (%d failure(s))\n", g_failures);
		return EXIT_FAILURE;
	}
	std::printf("OverlayDirtyRectTests PASSED\n");
	return EXIT_SUCCESS;
}
