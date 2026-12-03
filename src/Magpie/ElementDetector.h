#pragma once
#include "RegionPickerGeometry.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace Magpie {

class ElementDetector {
public:
	ElementDetector() = default;
	~ElementDetector() noexcept;

	ElementDetector(const ElementDetector&) = delete;
	ElementDetector& operator=(const ElementDetector&) = delete;

	// Builds the L1 Win32 Z-order top-level + child HWND snapshot synchronously (<3ms).
	void CaptureWindowSnapshot(DWORD selfPid = GetCurrentProcessId()) noexcept;

	// Starts the background MTA UIA worker thread (idempotent).
	void StartAsyncWorker(HWND notifyHwnd, UINT notifyMsg) noexcept;

	// Stops and joins the background UIA worker cleanly.
	void StopAsyncWorker() noexcept;

	// Zero-latency L1 query at screen point pt.
	PointDetectionResult QueryInstant(POINT pt) const noexcept;

	// Finds the top-most allowed root window under pt (from L1 snapshot) and its base source rect.
	bool FindRootWindowAtPoint(POINT pt, HWND& outRootHwnd, RECT& outBaseSrcRect,
		std::wstring* outProcessName = nullptr, std::wstring* outTitle = nullptr,
		TargetBlockReason* outBlockReason = nullptr) const noexcept;

	// Collects snap target rects belonging to rootHwnd from the L1 snapshot.
	std::vector<RECT> GetSnapRectsForWindow(HWND rootHwnd) const;

	// Schedules a debounced background UIA refinement for pt; posts notifyMsg(0, generation) on completion.
	void RequestAsyncRefine(POINT pt, HWND expectedRootHwnd, uint64_t generation) noexcept;

	// Retrieves the latest completed UIA refinement if its generation matches.
	bool ConsumeAsyncResult(uint64_t expectedGeneration, PointDetectionResult& outResult) noexcept;

private:
	struct SnapshotChild {
		HWND hwnd = nullptr;
		RECT screenRect{};
		std::wstring className;
	};

	struct SnapshotWindow {
		HWND rootHwnd = nullptr;
		RECT frameRect{};
		RECT baseSrcRect{};
		std::wstring title;
		std::wstring exeName;
		std::wstring className;
		bool isChromium = false;
		TargetBlockReason blockReason = TargetBlockReason::None;
		std::vector<SnapshotChild> children;
	};

	const SnapshotWindow* _FindSnapshotWindow(HWND rootHwnd) const noexcept;
	void _WorkerLoop() noexcept;

	std::vector<SnapshotWindow> _windows;

	HWND _notifyHwnd = nullptr;
	UINT _notifyMsg = 0;

	std::thread _workerThread;
	std::mutex _mutex;
	std::condition_variable _cv;
	bool _stopRequested = false;

	bool _hasPendingQuery = false;
	POINT _pendingPoint{};
	HWND _pendingRootHwnd = nullptr;
	uint64_t _pendingGeneration = 0;
	bool _pendingIsWarmupRetry = false;

	bool _hasReadyResult = false;
	uint64_t _readyGeneration = 0;
	PointDetectionResult _readyResult;

	std::unordered_set<HWND> _warmedChromiumWindows;
};

} // namespace Magpie
