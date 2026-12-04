#include "pch.h"
#include "ElementDetector.h"
#include "Logger.h"
#include "Win32Helper.h"
#include "WindowHelper.h"
#include <UIAutomation.h>
#include <dwmapi.h>

namespace Magpie {

static constexpr int MIN_PICK_REGION_SIZE = 64;

static std::wstring FriendlyControlTypeName(CONTROLTYPEID) {
	// Return empty for unnamed generic wrapper nodes (Pane/Group/Custom/etc.)
	// so the compact HUD info chip stays uncluttered.
	return {};
}

static std::wstring StripExeExtension(std::wstring name) {
	if (name.size() > 4) {
		const std::wstring_view tail(name.data() + name.size() - 4, 4);
		if (_wcsicmp(tail.data(), L".exe") == 0) {
			name.resize(name.size() - 4);
		}
	}
	return name;
}

static bool IsWindowCloaked(HWND hwnd) noexcept {
	DWORD cloaked = 0;
	return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

ElementDetector::~ElementDetector() noexcept {
	StopAsyncWorker();
}

void ElementDetector::CaptureWindowSnapshot(DWORD selfPid) noexcept {
	_windows.clear();
	const DWORD currentIL = Win32Helper::GetCurrentProcessIntegrityLevel();

	struct EnumContext {
		std::vector<SnapshotWindow>* windows;
		DWORD selfPid;
		DWORD currentIL;
	};
	EnumContext ctx{ &_windows, selfPid, currentIL };

	EnumWindows([](HWND hWnd, LPARAM lParam) noexcept -> BOOL {
		auto* c = reinterpret_cast<EnumContext*>(lParam);
		if (!IsWindowVisible(hWnd) || IsIconic(hWnd) || IsWindowCloaked(hWnd)) {
			return TRUE;
		}

		DWORD pid = 0;
		GetWindowThreadProcessId(hWnd, &pid);
		if (pid == 0 || pid == c->selfPid) {
			return TRUE;
		}

		const LONG_PTR exStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
		if (exStyle & WS_EX_TRANSPARENT) {
			return TRUE;
		}
		if ((exStyle & WS_EX_TOOLWINDOW) && (exStyle & WS_EX_NOACTIVATE)) {
			return TRUE;
		}

		RECT frameRect{};
		if (FAILED(DwmGetWindowAttribute(hWnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frameRect, sizeof(frameRect)))) {
			if (!GetWindowRect(hWnd, &frameRect)) {
				return TRUE;
			}
		}
		if (frameRect.right <= frameRect.left || frameRect.bottom <= frameRect.top) {
			return TRUE;
		}

		const std::wstring className = Win32Helper::GetWindowClassName(hWnd);
		if (className == L"Xaml_WindowedPopupClass" || className == L"Windows.UI.Core.CoreWindow") {
			// Skip transient XAML popups; ApplicationFrameWindow hosts UWP apps.
			if (className == L"Xaml_WindowedPopupClass") {
				return TRUE;
			}
		}

		SnapshotWindow win;
		win.rootHwnd = hWnd;
		win.frameRect = frameRect;
		win.className = className;
		win.title = Win32Helper::GetWindowTitle(hWnd);
		win.exeName = StripExeExtension(Win32Helper::GetWindowExeName(hWnd));
		win.isChromium = className.starts_with(L"Chrome_WidgetWin_");

		if (WindowHelper::IsForbiddenSystemWindow(hWnd)) {
			win.blockReason = TargetBlockReason::ForbiddenSystemWindow;
		} else {
			DWORD winIL = 0;
			if (Win32Helper::GetWindowIntegrityLevel(hWnd, winIL) && winIL > c->currentIL) {
				win.blockReason = TargetBlockReason::HigherIntegrityLevel;
			}
		}

		RECT baseRect{};
		if (WindowHelper::CalcBaseSourceRect(hWnd, false, baseRect)) {
			win.baseSrcRect = baseRect;
		} else {
			win.baseSrcRect = frameRect;
		}

		if (win.blockReason == TargetBlockReason::None) {
			struct ChildEnumContext {
				SnapshotWindow* parent;
			};
			ChildEnumContext childCtx{ &win };
			EnumChildWindows(hWnd, [](HWND child, LPARAM childParam) noexcept -> BOOL {
				auto* cc = reinterpret_cast<ChildEnumContext*>(childParam);
				if (!IsWindowVisible(child)) {
					return TRUE;
				}
				const LONG_PTR style = GetWindowLongPtrW(child, GWL_STYLE);
				if (!(style & WS_CHILD)) {
					return TRUE;
				}
				const LONG_PTR childEx = GetWindowLongPtrW(child, GWL_EXSTYLE);
				if (childEx & WS_EX_TRANSPARENT) {
					return TRUE;
				}

				RECT rc{};
				if (!GetWindowRect(child, &rc)) {
					return TRUE;
				}
				RECT clipped{
					std::max(cc->parent->frameRect.left, rc.left),
					std::max(cc->parent->frameRect.top, rc.top),
					std::min(cc->parent->frameRect.right, rc.right),
					std::min(cc->parent->frameRect.bottom, rc.bottom)
				};
				if (clipped.right - clipped.left < MIN_PICK_REGION_SIZE ||
					clipped.bottom - clipped.top < MIN_PICK_REGION_SIZE) {
					return TRUE;
				}

				SnapshotChild sc;
				sc.hwnd = child;
				sc.screenRect = clipped;
				sc.className = Win32Helper::GetWindowClassName(child);
				cc->parent->children.push_back(std::move(sc));
				return TRUE;
			}, reinterpret_cast<LPARAM>(&childCtx));
		}

		c->windows->push_back(std::move(win));
		return TRUE;
	}, reinterpret_cast<LPARAM>(&ctx));
}

void ElementDetector::StartAsyncWorker(HWND notifyHwnd, UINT notifyMsg) noexcept {
	StopAsyncWorker();
	{
		std::lock_guard lock(_mutex);
		_notifyHwnd = notifyHwnd;
		_notifyMsg = notifyMsg;
		_stopRequested = false;
		_hasPendingQuery = false;
		_hasReadyResult = false;
		_warmedChromiumWindows.clear();
	}
	try {
		_workerThread = std::thread(&ElementDetector::_WorkerLoop, this);
	} catch (...) {
		Logger::Get().Error("Failed to start UIA worker thread");
	}
}

void ElementDetector::StopAsyncWorker() noexcept {
	{
		std::lock_guard lock(_mutex);
		_stopRequested = true;
		_hasPendingQuery = false;
		_hasReadyResult = false;
	}
	_cv.notify_all();
	if (_workerThread.joinable()) {
		_workerThread.join();
	}
	std::lock_guard lock(_mutex);
	_notifyHwnd = nullptr;
	_notifyMsg = 0;
}

const ElementDetector::SnapshotWindow* ElementDetector::_FindSnapshotWindow(HWND rootHwnd) const noexcept {
	for (const auto& w : _windows) {
		if (w.rootHwnd == rootHwnd) {
			return &w;
		}
	}
	return nullptr;
}

bool ElementDetector::FindRootWindowAtPoint(
	POINT pt,
	HWND& outRootHwnd,
	RECT& outBaseSrcRect,
	std::wstring* outProcessName,
	std::wstring* outTitle,
	TargetBlockReason* outBlockReason
) const noexcept {
	for (const auto& w : _windows) {
		if (PtInRect(&w.frameRect, pt)) {
			outRootHwnd = w.rootHwnd;
			outBaseSrcRect = w.baseSrcRect;
			if (outProcessName) *outProcessName = w.exeName;
			if (outTitle) *outTitle = w.title;
			if (outBlockReason) *outBlockReason = w.blockReason;
			return true;
		}
	}
	outRootHwnd = nullptr;
	outBaseSrcRect = {};
	return false;
}

std::vector<RECT> ElementDetector::GetSnapRectsForWindow(HWND rootHwnd) const {
	std::vector<RECT> result;
	const SnapshotWindow* w = _FindSnapshotWindow(rootHwnd);
	if (!w) {
		return result;
	}
	result.push_back(w->baseSrcRect);
	result.push_back(w->frameRect);
	for (const auto& ch : w->children) {
		result.push_back(ch.screenRect);
	}
	return result;
}

PointDetectionResult ElementDetector::QueryInstant(POINT pt) const noexcept {
	PointDetectionResult result;
	result.queryPoint = pt;

	const SnapshotWindow* hit = nullptr;
	for (const auto& w : _windows) {
		if (PtInRect(&w.frameRect, pt)) {
			hit = &w;
			break;
		}
	}
	if (!hit) {
		return result;
	}

	result.rootHwnd = hit->rootHwnd;
	result.windowTitle = hit->title;
	result.processName = hit->exeName;
	result.windowBlockReason = hit->blockReason;

	std::vector<DetectedRegionCandidate> raw;
	raw.reserve(hit->children.size() + 2);

	if (hit->blockReason == TargetBlockReason::None) {
		for (const auto& ch : hit->children) {
			if (!PtInRect(&ch.screenRect, pt)) {
				continue;
			}
			DetectedRegionCandidate c;
			c.screenRect = ch.screenRect;
			c.rootHwnd = hit->rootHwnd;
			c.childHwnd = ch.hwnd;
			c.source = DetectedElementSource::ChildWindow;
			c.processName = hit->exeName;
			c.label = ch.className.empty() ? L"Control" : ch.className;
			raw.push_back(std::move(c));
		}
	}

	// Add client/base source rect (often strips native titlebar & borders).
	{
		DetectedRegionCandidate c;
		c.screenRect = hit->baseSrcRect;
		c.rootHwnd = hit->rootHwnd;
		c.source = DetectedElementSource::TopLevelWindow;
		c.processName = hit->exeName;
		c.label = hit->title.empty() ? hit->exeName : hit->title;
		c.blockReason = hit->blockReason;
		raw.push_back(std::move(c));
	}

	// Add outer extended frame rect as coarsest candidate if distinct from baseSrcRect.
	if (!RectsNearlyEqual(hit->frameRect, hit->baseSrcRect, 2)) {
		DetectedRegionCandidate c;
		c.screenRect = hit->frameRect;
		c.rootHwnd = hit->rootHwnd;
		c.source = DetectedElementSource::TopLevelWindow;
		c.processName = hit->exeName;
		c.label = hit->title.empty() ? hit->exeName : hit->title;
		c.blockReason = hit->blockReason;
		raw.push_back(std::move(c));
	}

	result.candidates = BuildMergedCandidateStack(hit->frameRect, std::move(raw), MIN_PICK_REGION_SIZE, 4);
	return result;
}

void ElementDetector::RequestAsyncRefine(POINT pt, HWND expectedRootHwnd, uint64_t generation) noexcept {
	std::lock_guard lock(_mutex);
	if (_stopRequested) {
		return;
	}
	_pendingPoint = pt;
	_pendingRootHwnd = expectedRootHwnd;
	_pendingGeneration = generation;
	_pendingIsWarmupRetry = false;
	_hasPendingQuery = true;
	_cv.notify_one();
}

bool ElementDetector::ConsumeAsyncResult(uint64_t expectedGeneration, PointDetectionResult& outResult) noexcept {
	std::lock_guard lock(_mutex);
	if (!_hasReadyResult || _readyGeneration != expectedGeneration) {
		return false;
	}
	outResult = std::move(_readyResult);
	_hasReadyResult = false;
	return true;
}

void ElementDetector::_WorkerLoop() noexcept {
	const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool coInitialized = SUCCEEDED(coHr);
	if (!coInitialized && coHr != RPC_E_CHANGED_MODE) {
		Logger::Get().ComError("ElementDetector CoInitializeEx failed", coHr);
		return;
	}
	auto coCleanup = wil::scope_exit([coInitialized]() noexcept {
		if (coInitialized) {
			CoUninitialize();
		}
	});

	winrt::com_ptr<IUIAutomation> automation;
	HRESULT hr = CoCreateInstance(
		__uuidof(CUIAutomation8),
		nullptr,
		CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(automation.put())
	);
	if (FAILED(hr) || !automation) {
		hr = CoCreateInstance(
			__uuidof(CUIAutomation),
			nullptr,
			CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(automation.put())
		);
	}
	if (FAILED(hr) || !automation) {
		Logger::Get().ComError("Failed to create IUIAutomation instance", hr);
		return;
	}

	if (auto automation2 = automation.try_as<IUIAutomation2>()) {
		(void)automation2->put_ConnectionTimeout(400);
		(void)automation2->put_TransactionTimeout(400);
	}

	winrt::com_ptr<IUIAutomationCacheRequest> cacheReq;
	if (FAILED(automation->CreateCacheRequest(cacheReq.put())) || !cacheReq) {
		return;
	}
	(void)cacheReq->AddProperty(UIA_BoundingRectanglePropertyId);
	(void)cacheReq->AddProperty(UIA_ControlTypePropertyId);
	(void)cacheReq->AddProperty(UIA_NamePropertyId);
	(void)cacheReq->AddProperty(UIA_ClassNamePropertyId);
	(void)cacheReq->AddProperty(UIA_NativeWindowHandlePropertyId);
	(void)cacheReq->put_TreeScope(TreeScope_Element);

	winrt::com_ptr<IUIAutomationTreeWalker> walker;
	if (FAILED(automation->get_ControlViewWalker(walker.put())) || !walker) {
		return;
	}

	while (true) {
		POINT pt{};
		HWND expectedRoot = nullptr;
		uint64_t generation = 0;
		bool isWarmupRetry = false;
		HWND notifyHwnd = nullptr;
		UINT notifyMsg = 0;

		{
			std::unique_lock lock(_mutex);
			_cv.wait(lock, [this]() { return _stopRequested || _hasPendingQuery; });
			if (_stopRequested) {
				break;
			}
			while (!_stopRequested && _hasPendingQuery) {
				const auto debounceMs = _pendingIsWarmupRetry ? std::chrono::milliseconds(150) : std::chrono::milliseconds(65);
				const uint64_t seenGen = _pendingGeneration;
				const bool interrupted = _cv.wait_for(lock, debounceMs, [this, seenGen]() {
					return _stopRequested || !_hasPendingQuery || _pendingGeneration != seenGen;
				});
				if (_stopRequested || !_hasPendingQuery) {
					break;
				}
				if (!interrupted) {
					// Full trailing debounce window elapsed without newer cursor movement.
					break;
				}
			}
			if (_stopRequested) {
				break;
			}
			if (!_hasPendingQuery) {
				continue;
			}
			pt = _pendingPoint;
			expectedRoot = _pendingRootHwnd;
			generation = _pendingGeneration;
			isWarmupRetry = _pendingIsWarmupRetry;
			notifyHwnd = _notifyHwnd;
			notifyMsg = _notifyMsg;
			_hasPendingQuery = false;
		}

		if (!expectedRoot || !IsWindow(expectedRoot)) {
			continue;
		}

		const SnapshotWindow* snap = _FindSnapshotWindow(expectedRoot);
		if (!snap || snap->blockReason != TargetBlockReason::None) {
			continue;
		}

		winrt::com_ptr<IUIAutomationElement> elem;
		hr = automation->ElementFromPointBuildCache(pt, cacheReq.get(), elem.put());
		if (FAILED(hr) || !elem) {
			continue;
		}

		std::vector<DetectedRegionCandidate> uiaCandidates;
		winrt::com_ptr<IUIAutomationElement> cur = elem;
		bool matchedExpectedRoot = false;
		size_t fineElementCount = 0;

		for (int depth = 0; depth < 12 && cur; ++depth) {
			UIA_HWND nativeHwndVal = nullptr;
			if (SUCCEEDED(cur->get_CachedNativeWindowHandle(&nativeHwndVal)) && nativeHwndVal) {
				const HWND nativeHwnd = reinterpret_cast<HWND>(nativeHwndVal);
				const HWND anc = GetAncestor(nativeHwnd, GA_ROOT);
				if (anc == expectedRoot) {
					matchedExpectedRoot = true;
				} else if (anc && anc != expectedRoot) {
					// Hit a different top-level window (e.g. popup above or mismatch).
					uiaCandidates.clear();
					break;
				}
			}

			RECT rc{};
			if (SUCCEEDED(cur->get_CachedBoundingRectangle(&rc)) &&
				rc.right > rc.left && rc.bottom > rc.top &&
				PtInRect(&rc, pt)) {
				// Stop if we walked out to the desktop root (much larger than window).
				const RECT clipped{
					std::max(snap->frameRect.left, rc.left),
					std::max(snap->frameRect.top, rc.top),
					std::min(snap->frameRect.right, rc.right),
					std::min(snap->frameRect.bottom, rc.bottom)
				};
				if (clipped.right - clipped.left >= MIN_PICK_REGION_SIZE &&
					clipped.bottom - clipped.top >= MIN_PICK_REGION_SIZE) {
					CONTROLTYPEID typeId = UIA_CustomControlTypeId;
					(void)cur->get_CachedControlType(&typeId);

					wil::unique_bstr bstrName;
					std::wstring label;
					if (SUCCEEDED(cur->get_CachedName(bstrName.put())) && bstrName && bstrName.get()[0] != L'\0') {
						label.assign(bstrName.get());
						if (label == snap->title || label == snap->exeName) {
							label.clear();
						} else if (label.size() > 28) {
							size_t cut = 27;
							if (cut > 0 && label[cut - 1] >= 0xD800 && label[cut - 1] <= 0xDBFF) {
								--cut;
							}
							label.resize(cut);
							label.push_back(L'\x2026');
						}
					} else {
						label = FriendlyControlTypeName(typeId);
					}

					DetectedRegionCandidate cand;
					cand.screenRect = clipped;
					cand.rootHwnd = expectedRoot;
					cand.source = DetectedElementSource::UiaElement;
					cand.processName = snap->exeName;
					cand.label = std::move(label);

					// Check if this UIA node actually wraps a known WS_CHILD HWND.
					if (nativeHwndVal) {
						const HWND nh = reinterpret_cast<HWND>(nativeHwndVal);
						if (nh != expectedRoot && IsChild(expectedRoot, nh) && (GetWindowLongPtrW(nh, GWL_STYLE) & WS_CHILD)) {
							cand.childHwnd = nh;
							cand.source = DetectedElementSource::ChildWindow;
						}
					}

					if (!RectsNearlyEqual(clipped, snap->frameRect, 4) &&
						!RectsNearlyEqual(clipped, snap->baseSrcRect, 4)) {
						++fineElementCount;
					}
					uiaCandidates.push_back(std::move(cand));
				}
			}

			winrt::com_ptr<IUIAutomationElement> parent;
			if (FAILED(walker->GetParentElementBuildCache(cur.get(), cacheReq.get(), parent.put())) || !parent) {
				break;
			}
			cur = std::move(parent);
		}

		if (!matchedExpectedRoot && uiaCandidates.empty()) {
			continue;
		}

		// Merge L1 instant candidates with L2 UIA candidates.
		PointDetectionResult merged = QueryInstant(pt);
		if (merged.rootHwnd != expectedRoot) {
			continue;
		}
		std::vector<DetectedRegionCandidate> combined = std::move(merged.candidates);
		combined.insert(combined.end(),
			std::make_move_iterator(uiaCandidates.begin()),
			std::make_move_iterator(uiaCandidates.end()));
		merged.candidates = BuildMergedCandidateStack(snap->frameRect, std::move(combined), MIN_PICK_REGION_SIZE, 4);

		bool scheduleChromiumRetry = false;
		{
			std::lock_guard lock(_mutex);
			if (_stopRequested) {
				break;
			}
			if (_hasPendingQuery && _pendingGeneration != generation) {
				// Newer cursor position already queued; skip posting stale result.
				continue;
			}

			if (snap->isChromium && !isWarmupRetry && fineElementCount == 0 &&
				_warmedChromiumWindows.insert(expectedRoot).second) {
				scheduleChromiumRetry = true;
				_pendingPoint = pt;
				_pendingRootHwnd = expectedRoot;
				_pendingGeneration = generation;
				_pendingIsWarmupRetry = true;
				_hasPendingQuery = true;
			}

			_readyGeneration = generation;
			_readyResult = std::move(merged);
			_hasReadyResult = true;
		}

		if (notifyHwnd && IsWindow(notifyHwnd)) {
			PostMessageW(notifyHwnd, notifyMsg, 0, static_cast<LPARAM>(generation));
		}
		if (scheduleChromiumRetry) {
			_cv.notify_one();
		}
	}
}

} // namespace Magpie
