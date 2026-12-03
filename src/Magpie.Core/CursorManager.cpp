#include "pch.h"
#include "FrameTrace.h"
#include "CursorManager.h"
#include "Logger.h"
#include "Renderer.h"
#include "ScalingOptions.h"
#include "ScalingWindow.h"
#include "Win32Helper.h"
#include <dwmapi.h>
#include <magnification.h>

namespace Magpie {

// 将源窗口的光标位置映射到缩放后的光标位置。当光标位于源窗口之外，与源窗口的距离不会缩放。
// 对于光标，第一个像素映射到第一个像素，最后一个像素映射到最后一个像素，因此光标区域的缩放
// 倍率和窗口缩放倍率不同！
static POINT SrcToScaling(POINT pt, bool skipBorder) noexcept {
	const Renderer& renderer = ScalingWindow::Get().Renderer();
	const RECT& srcRect = renderer.SrcRect();
	const RECT& destRect = renderer.DestRect();
	const RECT& rendererRect = ScalingWindow::Get().RendererRect();

	POINT result{};

	if (pt.x >= srcRect.right) {
		result.x = (skipBorder ? rendererRect.right : destRect.right) + pt.x - srcRect.right;
	} else if (pt.x < srcRect.left) {
		result.x = (skipBorder ? rendererRect.left : destRect.left) + pt.x - srcRect.left;
	} else {
		double pos = double(pt.x - srcRect.left) / (srcRect.right - srcRect.left - 1);
		result.x = std::lround(pos * (destRect.right - destRect.left - 1)) + destRect.left;
	}

	if (pt.y >= srcRect.bottom) {
		result.y = (skipBorder ? rendererRect.bottom : destRect.bottom) + pt.y - srcRect.bottom;
	} else if (pt.y < srcRect.top) {
		result.y = (skipBorder ? rendererRect.top : destRect.top) + pt.y - srcRect.top;
	} else {
		double pos = double(pt.y - srcRect.top) / (srcRect.bottom - srcRect.top - 1);
		result.y = std::lround(pos * (destRect.bottom - destRect.top - 1)) + destRect.top;
	}

	return result;
}

enum class RoundMethod {
	Round,
	Floor,
	Ceil
};

static POINT ScalingToSrc(POINT pt, RoundMethod roundType = RoundMethod::Round) noexcept {
	const Renderer& renderer = ScalingWindow::Get().Renderer();
	const RECT& srcRect = renderer.SrcRect();
	const RECT& destRect = renderer.DestRect();

	const SIZE srcSize = Win32Helper::GetSizeOfRect(srcRect);
	const SIZE destSize = Win32Helper::GetSizeOfRect(destRect);

	POINT result = { srcRect.left, srcRect.top };

	if (pt.x >= destRect.right) {
		result.x += srcSize.cx + pt.x - destRect.right;
	} else if (pt.x < destRect.left) {
		result.x += pt.x - destRect.left;
	} else {
		double pos = double(pt.x - destRect.left) / (destSize.cx - 1);
		double delta = pos * (srcSize.cx - 1);

		if (roundType == RoundMethod::Round) {
			result.x += std::lround(delta);
		} else if (roundType == RoundMethod::Floor) {
			result.x += (LONG)std::floor(delta);
		} else {
			result.x += (LONG)std::ceil(delta);
		}
	}

	if (pt.y >= destRect.bottom) {
		result.y += srcSize.cy + pt.y - destRect.bottom;
	} else if (pt.y < destRect.top) {
		result.y += pt.y - destRect.top;
	} else {
		double pos = double(pt.y - destRect.top) / (destSize.cy - 1);
		double delta = pos * (srcSize.cy - 1);

		if (roundType == RoundMethod::Round) {
			result.y += std::lround(delta);
		} else if (roundType == RoundMethod::Floor) {
			result.y += (LONG)std::floor(delta);
		} else {
			result.y += (LONG)std::ceil(delta);
		}
	}

	return result;
}

CursorManager::CursorManager() :
	_lifetime(std::make_shared<ScalingSessionLifetime>(ScalingWindow::RunId())),
	_avoidChromiumOcclusion(ScalingWindow::Get().AvoidChromiumOcclusion()),
	_layeredAlpha(_avoidChromiumOcclusion ? 254 : 255) {}

CursorManager::~CursorManager() noexcept {
	BeginShutdown();
	ReleasePendingCursorReposition();
}

void CursorManager::Update() noexcept {
	FrameTrace::Scope traceCursor(FrameTrace::Event::CursorUpdate);
	_UpdateCursorState();
	_UpdateCursorPos();
}

void CursorManager::OnScalingPosChanged() noexcept {
	_InvalidateOcclusionCache();
	if (_isUnderCapture && !ScalingWindow::Get().SrcTracker().IsMoving()) {
		// 确保光标的缩放后位置不变
		_ReliableSetCursorPos(ScalingToSrc(_cursorPos));
	}

	_lastCompletedHitTestId = _nextHitTestId++;
	_lastCompletedHitTestPos.x = std::numeric_limits<LONG>::max();
	_lastCompletedHitTestResult = HTNOWHERE;
}

void CursorManager::OnSrcStartMove() noexcept {
	_InvalidateOcclusionCache();
	if (!_isUnderCapture) {
		return;
	}

	// 以防 _UpdateCursorState 错过时机没有设置 _localCursorPosOnMoving。
	// 源窗口自己实现拖拽逻辑或标题栏上右键然后立刻左键可能遇到这种情况。
	if (_localCursorPosOnMoving.x == std::numeric_limits<LONG>::max()) {
		const RECT& rendererRect = ScalingWindow::Get().RendererRect();
		_localCursorPosOnMoving.x = _cursorPos.x - rendererRect.left;
		_localCursorPosOnMoving.y = _cursorPos.y - rendererRect.top;
	}

	// 源窗口移动时临时还原光标移动速度
	_RestoreCursorSpeed();
}

void CursorManager::OnSrcEndMove() noexcept {
	_InvalidateOcclusionCache();
	if (!_isUnderCapture) {
		return;
	}

	_localCursorPosOnMoving.x = std::numeric_limits<LONG>::max();

	_AdjustCursorSpeed();
}

void CursorManager::OnStartMove() noexcept {
	_InvalidateOcclusionCache();
	if (_isUnderCapture) {
		return;
	}

	const RECT& rendererRect = ScalingWindow::Get().RendererRect();
	_localCursorPosOnMoving.x = _cursorPos.x - rendererRect.left;
	_localCursorPosOnMoving.y = _cursorPos.y - rendererRect.top;
}

void CursorManager::OnEndResizeMove() noexcept {
	_InvalidateOcclusionCache();
	_localCursorPosOnMoving.x = std::numeric_limits<LONG>::max();
}

void CursorManager::OnSrcRectChanged() noexcept {
	_InvalidateOcclusionCache();
	_ClearHitTestResult();
}

void CursorManager::OnDisplayChanged() noexcept {
	_monitorRectsCachedAt = {};
	_InvalidateOcclusionCache();
}

bool CursorManager::IsCursorStationary(std::chrono::milliseconds threshold) const noexcept {
	return _lastCursorMoveTime != std::chrono::steady_clock::time_point{} &&
		!_cursorReposition &&
		_sizeCursorStartTime == std::chrono::steady_clock::time_point{} &&
		(std::chrono::steady_clock::now() - _lastCursorMoveTime) >= threshold;
}

void CursorManager::_RecordObservedCursor() noexcept {
	if (_cursorPos != _lastObservedCursorPos || _hCursor != _lastObservedCursorHandle) {
		_lastObservedCursorPos = _cursorPos;
		_lastObservedCursorHandle = _hCursor;
		_lastCursorMoveTime = std::chrono::steady_clock::now();
	}
}

void CursorManager::IsCursorOnOverlay(bool value) noexcept {
	if (_isOnOverlay == value) {
		return;
	}
	_isOnOverlay = value;
	_InvalidateOcclusionCache();

	_UpdateCursorState();
	_UpdateCursorPos();
}

void CursorManager::IsCursorCapturedOnOverlay(bool value) noexcept {
	if (_isCapturedOnOverlay == value) {
		return;
	}
	_isCapturedOnOverlay = value;
	_InvalidateOcclusionCache();

	_UpdateCursorState();
	_UpdateCursorPos();
}

void CursorManager::_ShowSystemCursor(bool show, bool onDestory) {
	if (ScalingWindow::Get().Options().IsDebugMode()) {
		return;
	}

	if (_isSystemCursorShown == show) {
		return;
	}

	static const auto showSystemCursor =
		Win32Helper::LoadSystemFunction<void WINAPI(BOOL)>(L"user32.dll", "ShowSystemCursor");

	if (showSystemCursor) {
		showSystemCursor((BOOL)show);
		_isSystemCursorShown = show;
	} else {
		// 获取 ShowSystemCursor 失败则回落到 Magnification API
		static bool initialized = []() {
			if (!MagInitialize()) {
				Logger::Get().Win32Error("MagInitialize 失败");
				return false;
			}

			return true;
		}();

		if (initialized) {
			MagShowSystemCursor(show);
			_isSystemCursorShown = show;
		}
	}

	ScalingWindow::Get().Renderer().OnCursorVisibilityChanged(show, onDestory);
}

void CursorManager::_AdjustCursorSpeed() noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();
	if (!options.IsAdjustCursorSpeed() || options.IsDebugMode() || IsNativeHardwareCursorActive()) {
		return;
	}

	if (!SystemParametersInfo(SPI_GETMOUSESPEED, 0, &_originCursorSpeed, 0)) {
		Logger::Get().Win32Error("获取光标移速失败");
		return;
	}

	// 鼠标加速默认打开
	bool isMouseAccelerationOn = true;
	{
		std::array<INT, 3> values{};
		if (SystemParametersInfo(SPI_GETMOUSE, 0, values.data(), 0)) {
			isMouseAccelerationOn = values[2];
		} else {
			Logger::Get().Win32Error("检索鼠标加速失败");
		}
	}

	const Renderer& renderer = ScalingWindow::Get().Renderer();
	const SIZE srcSize = Win32Helper::GetSizeOfRect(renderer.SrcRect());
	const SIZE destSize = Win32Helper::GetSizeOfRect(renderer.DestRect());
	const double scale = ((double)destSize.cx / srcSize.cx + (double)destSize.cy / srcSize.cy) / 2;

	INT newSpeed = 0;

	// “提高指针精确度”（鼠标加速）打开时光标移速的调整为线性，否则为非线性
	// 参见 https://liquipedia.net/counterstrike/Mouse_Settings#Windows_Sensitivity
	if (isMouseAccelerationOn) {
		newSpeed = std::clamp((INT)lround(_originCursorSpeed / scale), 1, 20);
	} else {
		static constexpr std::array<double, 20> SENSITIVITIES = {
			0.03125, 0.0625, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875,
			1.0, 1.25, 1.5, 1.75, 2, 2.25, 2.5, 2.75, 3, 3.25, 3.5
		};

		_originCursorSpeed = std::clamp(_originCursorSpeed, 1, 20);
		double newSensitivity = SENSITIVITIES[static_cast<size_t>(_originCursorSpeed) - 1] / scale;

		auto it = std::lower_bound(SENSITIVITIES.begin(), SENSITIVITIES.end(),
			newSensitivity - FLOAT_EPSILON<double>);
		newSpeed = INT(it - SENSITIVITIES.begin()) + 1;

		if (it != SENSITIVITIES.begin() && it != SENSITIVITIES.end()) {
			// 找到两侧最接近的数值
			if (std::abs(*it - newSensitivity) > std::abs(*(it - 1) - newSensitivity)) {
				--newSpeed;
			}
		}
	}

	if (!SystemParametersInfo(SPI_SETMOUSESPEED, 0, (PVOID)(intptr_t)newSpeed, 0)) {
		Logger::Get().Win32Error("设置光标移速失败");
	}
}

void CursorManager::_RestoreCursorSpeed() noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();
	if (!options.IsAdjustCursorSpeed() || options.IsDebugMode()) {
		return;
	}

	if (_originCursorSpeed != 0) {
		SystemParametersInfo(SPI_SETMOUSESPEED, 0, (PVOID)(intptr_t)_originCursorSpeed, 0);
		_originCursorSpeed = 0;
	}
}

// SetCursorPos 无法可靠移动光标，虽然调用之后立刻查询光标位置没有问题，但经过一段时
// 间后再次查询会发现光标位置又回到了设置之前。这可能是因为 OS 异步处理硬件输入队列，
// SetCursorPos 时队列中仍有旧事件尚未处理。
// 
// Hold the point clip for the same 8 ms without stopping presentation or input
// dispatch. The timer owns no input state: completion checks the retained session
// before touching this, and every restore first verifies that our point clip is
// still installed. A successor request or another application's clip wins.
void CursorManager::_ReliableSetCursorPos(POINT pos) noexcept {
	if (_lifetime->IsStopping()) return;
	FrameTrace::Scope traceRequest(FrameTrace::Event::CursorRepositionRequest, _cursorRepositionId + 1, _isUnderCapture);
	if (_cursorReposition) _nextCursorReposition = pos;
	_FinishCursorReposition(FrameTrace::CursorRepositionReason::Superseded);
	if (_cursorReposition) return; // A failed USER32 restore will be retried.
	_nextCursorReposition.reset();

	const uint64_t id = ++_cursorRepositionId;
	RECT originClip{};
	if (!GetClipCursor(&originClip)) {
		FrameTrace::Mark(FrameTrace::Event::CursorRepositionCancel, id,
			int64_t(FrameTrace::CursorRepositionReason::ClipQueryFailed));
		SetCursorPos(pos.x, pos.y);
		_RefreshCursorShapeAsync(id, pos);
		return;
	}

	winrt::DispatcherQueueTimer timer{ nullptr };
	try {
		// Establish the cleanup progress source before acquiring a point clip.
		// Tick runs on this dispatcher, so it cannot enter before this call
		// returns to the message pump and the request has been installed.
		timer = _CreateCursorRepositionTimer(id);
	} catch (...) {
		FrameTrace::Mark(FrameTrace::Event::CursorRepositionCancel, id,
			int64_t(FrameTrace::CursorRepositionReason::TimerUnavailable));
		SetCursorPos(pos.x, pos.y);
		_RefreshCursorShapeAsync(id, pos);
		return;
	}

	const RECT pointClip{ pos.x, pos.y, pos.x + 1, pos.y + 1 };
	if (!ClipCursor(&pointClip)) {
		try { timer.Stop(); } catch (...) {}
		FrameTrace::Mark(FrameTrace::Event::CursorRepositionCancel, id,
			int64_t(FrameTrace::CursorRepositionReason::ClipSetFailed));
		SetCursorPos(pos.x, pos.y);
		_RefreshCursorShapeAsync(id, pos);
		return;
	}

	_cursorReposition.emplace(CursorReposition{
		.id = id, .pos = pos, .pointClip = pointClip, .restoreClip = originClip,
		.restoreManaged = _lastClip.left != std::numeric_limits<LONG>::max() && originClip == _lastRealClip,
		.deadline = std::chrono::steady_clock::now() + 8ms,
		.traceStart = FrameTrace::Tick(), .traceFrame = FrameTrace::Frame(), .timer = std::move(timer)
	});
}

winrt::DispatcherQueueTimer CursorManager::_CreateCursorRepositionTimer(uint64_t id) {
	auto timer = ScalingWindow::Dispatcher().CreateTimer();
	timer.Interval(8ms);
	// Retry transient USER32 errors while active; shutdown hands the request to
	// ScalingWindow's explicit retirement progress path instead of this callback.
	timer.IsRepeating(true);
	timer.Tick([this, lifetime = _lifetime, id](auto const&, auto const&) {
		if (!lifetime->IsCurrent(ScalingWindow::RunId())) return;
		auto& window = ScalingWindow::Get();
		if (!window || window.TryGetCursorManager() != this) return;
		_CompleteCursorReposition(id);
	});
	try { timer.Start(); }
	catch (...) { try { timer.Stop(); } catch (...) {} throw; }
	return timer;
}

bool CursorManager::ReleasePendingCursorReposition() noexcept {
	++_cursorRepositionId; // Also invalidates a shape query already in flight.
	_nextCursorReposition.reset();
	_nextCursorShape.reset();
	if (!_FinishCursorRepositionForShutdown()) return false;
	if (_cursorShutdownInputReleased) return true;
	_ShowSystemCursor(true, true);
	_RestoreClipCursor();
	if (_isUnderCapture) {
		POINT cursorPos{};
		if (GetCursorPos(&cursorPos)) {
			_StopCapture(cursorPos, true);
			if (!_ReliableSetCursorPosOnDestroy(cursorPos)) return false;
		} else {
			Logger::Get().Win32Error("GetCursorPos 失败");
			_RestoreClipCursor();
		}
	}
	_cursorShutdownInputReleased = true;
	return true;
}

bool CursorManager::_FinishCursorRepositionForShutdown() noexcept {
	if (!_cursorReposition) return true;
	if (std::chrono::steady_clock::now() < _nextCursorCleanupAttempt) return false;
	// Bounded, non-sleeping recovery after the owner cut. A failure retains both
	// the request and the CursorManager through CompletePendingDestroy; the runtime
	// services that retirement path even when no cursor Update/render occurs.
	constexpr uint32_t MAX_CLEANUP_ATTEMPTS = 4;
	for (uint32_t attempt = 0; attempt < MAX_CLEANUP_ATTEMPTS && _cursorReposition; ++attempt) {
		_FinishCursorReposition(FrameTrace::CursorRepositionReason::Shutdown);
	}
	if (!_cursorReposition) {
		_nextCursorCleanupAttempt = {};
		_cursorCleanupFailureReported = false;
		return true;
	}
	try { if (_cursorReposition->timer) _cursorReposition->timer.Stop(); } catch (...) {}
	_nextCursorCleanupAttempt = std::chrono::steady_clock::now() + 100ms;
	if (!_cursorCleanupFailureReported) {
		Logger::Get().Error("Cursor clip cleanup failed; retain retirement input state and retry after 100 ms");
		_cursorCleanupFailureReported = true;
	}
	return false;
}

bool CursorManager::_FinishCursorReposition(FrameTrace::CursorRepositionReason reason) noexcept {
	if (!_cursorReposition) return true;
	auto& request = *_cursorReposition;
	RECT currentClip{};
	if (!GetClipCursor(&currentClip)) {
		FrameTrace::Mark(FrameTrace::Event::CursorRepositionWait, request.id,
			int64_t(FrameTrace::CursorRepositionReason::ClipQueryFailed));
		return false;
	}
	const bool owned = currentClip == request.pointClip;
	if (owned && !ClipCursor(request.restoreDefault ? nullptr : &request.restoreClip)) {
		FrameTrace::Mark(FrameTrace::Event::CursorRepositionWait, request.id,
			int64_t(FrameTrace::CursorRepositionReason::ClipSetFailed));
		return false;
	}
	if (owned && request.restoreManaged) {
		_lastClip = request.restoreClip;
		GetClipCursor(&_lastRealClip);
	} else {
		_lastClip = { std::numeric_limits<LONG>::max() };
	}
	if (!owned) {
		reason = FrameTrace::CursorRepositionReason::ExternalClip;
		_nextCursorReposition.reset();
	}
	FrameTrace::Record(FrameTrace::Event::CursorRepositionWait, request.traceStart, FrameTrace::Tick(),
		request.traceFrame, request.id, int64_t(reason));
	FrameTrace::Mark(reason == FrameTrace::CursorRepositionReason::Completed ?
		FrameTrace::Event::CursorRepositionComplete : FrameTrace::Event::CursorRepositionCancel,
		request.id, int64_t(reason));
	try {
		if (request.timer) request.timer.Stop();
	} catch (...) {} // A queued callback is harmless after resetting the request.
	_cursorReposition.reset();
	return owned;
}

void CursorManager::_CompleteCursorReposition(uint64_t id) noexcept {
	if (!_cursorReposition || _cursorReposition->id != id || _lifetime->IsStopping()) return;
	if (std::chrono::steady_clock::now() < _cursorReposition->deadline) {
		// The timer was started before acquiring the point clip. An unusually
		// prompt first tick must still preserve the full hold without adding a
		// second 8 ms interval.
		try { if (_cursorReposition->timer) _cursorReposition->timer.Interval(1ms); } catch (...) {}
		return;
	}
	const POINT pos = _cursorReposition->pos;
	if (_FinishCursorReposition(FrameTrace::CursorRepositionReason::Completed)) {
		if (_nextCursorReposition) {
			const POINT next = *_nextCursorReposition;
			_nextCursorReposition.reset();
			_ReliableSetCursorPos(next);
		} else {
			_RefreshCursorShapeAsync(id, pos);
		}
	}
}

bool CursorManager::_DeferClipCursor(const RECT* clipRect) noexcept {
	if (!_cursorReposition) return false;
	_CompleteCursorReposition(_cursorReposition->id);
	if (!_cursorReposition) return false;
	RECT currentClip{};
	if (!GetClipCursor(&currentClip)) return true;
	if (currentClip != _cursorReposition->pointClip) {
		_FinishCursorReposition(FrameTrace::CursorRepositionReason::ExternalClip);
		return _cursorReposition.has_value();
	}
	if (clipRect) {
		_cursorReposition->restoreClip = *clipRect;
		_cursorReposition->restoreDefault = false;
		_cursorReposition->restoreManaged = true;
	} else if (_cursorReposition->restoreManaged) {
		_cursorReposition->restoreDefault = true;
		_cursorReposition->restoreManaged = false;
	}
	return true;
}

winrt::fire_and_forget CursorManager::_RefreshCursorShapeAsync(uint64_t id, POINT pos) noexcept {
	const auto lifetime = _lifetime;
	if (!lifetime->IsCurrent(ScalingWindow::RunId()) || !_isUnderCapture) co_return;
	if (_isCursorShapeInFlight) {
		_nextCursorShape = CursorShapeRequest{ id, pos };
		co_return;
	}
	_nextCursorShape.reset();
	_isCursorShapeInFlight = true;
	const auto dispatcher = ScalingWindow::Dispatcher();
	for (;;) {
		const HWND hwndSrc = ScalingWindow::Get().SrcTracker().Handle();
		const int64_t traceStart = FrameTrace::Tick();
		const uint64_t traceFrame = FrameTrace::Frame();
		FrameTrace::Mark(FrameTrace::Event::CursorShapeRequest, id);
		co_await winrt::resume_background();
		HWND hwndChild = nullptr;
		const int16_t area = Win32Helper::AdvancedWindowHitTest(hwndSrc, pos, 10, &hwndChild);
		if (lifetime->IsStopping()) co_return;
		try {
			co_await dispatcher;
		} catch (...) {
			co_return;
		}
		if (!lifetime->IsCurrent(ScalingWindow::RunId())) co_return;
		auto& window = ScalingWindow::Get();
		if (!window || window.TryGetCursorManager() != this) co_return;
		FrameTrace::Record(FrameTrace::Event::CursorShapeComplete, traceStart, FrameTrace::Tick(),
			traceFrame, id, area);
		POINT currentPos{};
		auto reason = FrameTrace::CursorRepositionReason::Completed;
		if (id != _cursorRepositionId) reason = FrameTrace::CursorRepositionReason::Superseded;
		else if (!_isUnderCapture) reason = FrameTrace::CursorRepositionReason::CaptureEnded;
		else if (window.SrcTracker().Handle() != hwndSrc || !IsWindow(hwndSrc) || !IsWindow(hwndChild) ||
			(hwndChild != hwndSrc && !IsChild(hwndSrc, hwndChild)))
			reason = FrameTrace::CursorRepositionReason::SourceChanged;
		else if (!GetCursorPos(&currentPos) || currentPos != pos)
			reason = FrameTrace::CursorRepositionReason::CursorMoved;
		if (reason == FrameTrace::CursorRepositionReason::Completed) {
			// Keep the source top-level handle in wParam, but address the child
			// selected by the hit test, as required by affected source windows.
			PostMessage(hwndChild, WM_SETCURSOR, (WPARAM)hwndSrc, MAKELPARAM(area, WM_MOUSEMOVE));
		} else {
			FrameTrace::Mark(FrameTrace::Event::CursorShapeCancel, id, int64_t(reason));
		}
		if (!_nextCursorShape || !_isUnderCapture) break;
		id = _nextCursorShape->id;
		pos = _nextCursorShape->pos;
		_nextCursorShape.reset();
	}
	_isCursorShapeInFlight = false;
}

bool CursorManager::_ReliableSetCursorPosOnDestroy(POINT pos) noexcept {
	RECT originClip{};
	if (!GetClipCursor(&originClip)) { SetCursorPos(pos.x, pos.y); return true; }
	RECT pointClip{ pos.x, pos.y, pos.x + 1, pos.y + 1 };
	if (!ClipCursor(&pointClip)) { SetCursorPos(pos.x, pos.y); return true; }
	// This final coordinate restoration also owns a point clip. Register it in
	// the same retained state before waiting, so a failed restore cannot be lost
	// when the manager would otherwise be destroyed.
	_cursorReposition.emplace(CursorReposition{
		.id = ++_cursorRepositionId, .pos = pos, .pointClip = pointClip, .restoreClip = originClip,
		.restoreManaged = false, .deadline = std::chrono::steady_clock::now() + 8ms,
		.traceStart = FrameTrace::Tick(), .traceFrame = FrameTrace::Frame()
	});
	Sleep(8); // No active presentation path; finish restoring coordinates before destruction.
	return _FinishCursorRepositionForShutdown();
}

winrt::fire_and_forget CursorManager::_SrcHitTestAsync(POINT screenPos) noexcept {
	// Retain the creation-time session, including queries requested during cleanup.
	const auto lifetime = _lifetime;
	if (!lifetime->IsCurrent(ScalingWindow::RunId())) co_return;
	if (_isSrcHitTestInFlight) {
		_nextSrcHitTestPos = screenPos;
		co_return;
	}
	_nextSrcHitTestPos.reset();
	_isSrcHitTestInFlight = true;
	const uint32_t workerEpoch = ++_hitTestWorkerEpoch;
	const auto dispatcher = ScalingWindow::Dispatcher();
	for (;;) {
		const uint32_t id = _nextHitTestId++;
		const auto traceRequest = FrameTrace::Tick();
		FrameTrace::Mark(FrameTrace::Event::HitTestRequest, id);
		const HWND hwndSrc = ScalingWindow::Get().SrcTracker().Handle();

		co_await winrt::resume_background();

		const int16_t area = Win32Helper::AdvancedWindowHitTest(hwndSrc, screenPos, 100);

		if (lifetime->IsStopping()) co_return;
		try {
			co_await dispatcher;
		} catch (...) {
			// The scaling dispatcher may be shutting down while the hit test returns.
			co_return;
		}

		// Check the retained token before touching this; the original cursor manager
		// may already be destroyed, or its address reused by a successor session.
		if (!lifetime->IsCurrent(ScalingWindow::RunId())) co_return;
		auto& window = ScalingWindow::Get();
		if (!window || !window.TryGetRenderer() || window.TryGetCursorManager() != this) co_return;
		FrameTrace::Record(FrameTrace::Event::HitTestComplete, traceRequest, FrameTrace::Tick(),
			FrameTrace::Frame(), id, area);
		if (workerEpoch != _hitTestWorkerEpoch) {
			co_return;
		}
		if (id > _lastCompletedHitTestId) {
			_lastCompletedHitTestId = id;
			_lastCompletedHitTestPos = screenPos;
			if (_lastCompletedHitTestResult != area) {
				_lastCompletedHitTestResult = area;
				// 命中测试变化则立刻重新计算捕获
				_UpdateCursorState();
				_UpdateCursorPos();
				if (workerEpoch != _hitTestWorkerEpoch) {
					co_return;
				}
			}
		}

		if (!_nextSrcHitTestPos) {
			break;
		}
		const POINT nextPos = *_nextSrcHitTestPos;
		_nextSrcHitTestPos.reset();
		if (nextPos == _lastCompletedHitTestPos) {
			break;
		}
		screenPos = nextPos;
	}
	_isSrcHitTestInFlight = false;
}

void CursorManager::_ClearHitTestResult() noexcept {
	_lastCompletedHitTestId = _nextHitTestId++;
	_lastCompletedHitTestPos.x = std::numeric_limits<LONG>::max();
	_lastCompletedHitTestResult = HTNOWHERE;
	_nextSrcHitTestPos.reset();
	_isSrcHitTestInFlight = false;
	++_hitTestWorkerEpoch;
}

static bool PtInWindow(HWND hWnd, POINT pt) noexcept {
	// 检查窗口是否可见
	if (!IsWindowVisible(hWnd)) {
		return false;
	}

	// 检查是否在窗口内
	RECT windowRect;
	if (!GetWindowRect(hWnd, &windowRect) || !PtInRect(&windowRect, pt)) {
		return false;
	}

	// 检查窗口是否对鼠标透明
	if (GetWindowExStyle(hWnd) & WS_EX_TRANSPARENT) {
		return false;
	}

	// 检查窗口是否被冻结。这个调用比较耗时，因此稍晚检查
	{
		UINT isCloaked = 0;
		HRESULT hr = DwmGetWindowAttribute(hWnd, DWMWA_CLOAKED, &isCloaked, sizeof(isCloaked));
		if (SUCCEEDED(hr) && isCloaked) {
			return false;
		}
	}

	// 进一步检查窗口是否对鼠标透明，这比较耗时，因此稍晚检查。除了 WS_EX_TRANSPARENT，还存在两种透明机制:
	// 
	// 1. 分层窗口
	// 2. 使用 SetWindowRgn 自定义形状的窗口
	// 
	// 注意无需考虑 HTTRANSPARENT，它只能作用于子窗口。
	// 
	// 由于前者只能使客户区域透明，ChildWindowFromPointEx 可以完美处理，该接口
	// 也会考虑自定义形状的窗口。反之如果位于非客户区，我们需手动处理后者。
	//
	// 可以参考 ChildWindowFromPointEx 的实现:
	// https://github.com/Blinue/nt5src/blob/daad8a087a4e75422ec96b7911f1df4669989611/Source/XPSP1/NT/windows/core/ntuser/kernel/winwhere.c#L47

	RECT clientRect;
	if (!Win32Helper::GetClientScreenRect(hWnd, clientRect)) {
		// 出错返回 true，因为已经确定光标在窗口内
		return true;
	}

	if (PtInRect(&clientRect, pt)) {
		// 使用 ChildWindowFromPointEx 检查客户区是否透明。
		// 不关心子窗口，因此跳过尽可能多的子窗口以提高性能。
		SetLastError(0);
		if (ChildWindowFromPointEx(
			hWnd,
			{ pt.x - clientRect.left, pt.y - clientRect.top },
			CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT
		)) {
			return true;
		}

		// 如果因权限不足等原因失败则视为不透明
		if (GetLastError() == 0) {
			// 命中了透明像素
			return false;
		}
	}

	// 不在客户区或 ChildWindowFromPointEx 失败则检查窗口区域
	static HRGN hRgn = CreateRectRgn(0, 0, 0, 0);
	const int regionType = GetWindowRgn(hWnd, hRgn);
	if (regionType == SIMPLEREGION || regionType == COMPLEXREGION) {
		if (!PtInRegion(hRgn, pt.x - windowRect.left, pt.y - windowRect.top)) {
			return false;
		}
	}

	return true;
}

// 检测光标位于哪个窗口上，是否检测缩放窗口由 clickThroughHost 指定
static HWND WindowFromPoint(HWND hwndScaling, const RECT& rendererRect, POINT pt, bool clickThroughHost) noexcept {
	struct EnumData {
		HWND result;
		HWND hwndScaling;
		RECT rendererRect;
		POINT pt;
		bool clickThroughHost;
	} data{ NULL, hwndScaling, rendererRect, pt, clickThroughHost };

	EnumWindows([](HWND hWnd, LPARAM lParam) {
		EnumData& data = *(EnumData*)lParam;
		if (hWnd == data.hwndScaling) {
			if (PtInRect(&data.rendererRect, data.pt) && !data.clickThroughHost) {
				data.result = hWnd;
				return FALSE;
			} else {
				return TRUE;
			}
		}

		if (PtInWindow(hWnd, data.pt)) {
			data.result = hWnd;
			return FALSE;
		} else {
			return TRUE;
		}
	}, (LPARAM)&data);

	return data.result;
}

static bool IsEdgeArea(int16_t area) noexcept {
	return area >= HTSIZEFIRST && area <= HTSIZELAST;
}

bool CursorManager::_UpdateParameterCursor() noexcept {
	const Renderer& renderer = ScalingWindow::Get().Renderer();
	POINT point{};
	const bool hasPoint = GetCursorPos(&point);
	const POINT displayedPoint = _isUnderCapture ? SrcToScaling(point, false) : point;
	if (!renderer.IsEditingParameters() && (!hasPoint || !renderer.IsParameterPreviewAt(displayedPoint)))
		return false;
	// Editing, and hovering the bounded preview target, both need the native
	// cursor at the displayed point before USER32 chooses the click's window.
	// This must precede the unconditional 3D-game confinement branch.
	if (_isUnderCapture && hasPoint) {
		_StopCapture(point, true);
		_FinishCursorReposition(FrameTrace::CursorRepositionReason::ParameterInput);
		ClipCursor(nullptr);
		_ReliableSetCursorPos(point);
	}
	_RestoreClipCursor();
	_isCapturedOnForeground = false;
	_shouldDrawCursor = false;
	_ClearHitTestResult();
	_ShowSystemCursor(true);
	return true;
}

void CursorManager::_UpdateCursorState() noexcept {
	// Overlay cleanup still clears its flags, but must not initiate hit tests,
	// cursor capture or renderer work once shutdown has begun.
	if (_lifetime->IsStopping()) return;
	if (_UpdateParameterCursor()) return;
	if (ScalingWindow::Get().IsResizingOrMoving()) {
		_RestoreClipCursor();
		return;
	}

	if (ScalingWindow::Get().SrcTracker().IsMoving()) {
		if (_isUnderCapture) {
			// 防止缩放后光标超出屏幕
			_ClipCursorOnSrcMoving();
		} else {
			_RestoreClipCursor();
		}

		return;
	}

	const ScalingOptions& options = ScalingWindow::Get().Options();
	const Renderer& renderer = ScalingWindow::Get().Renderer();
	const RECT& srcRect = renderer.SrcRect();
	const RECT& destRect = renderer.DestRect();

	// 优先级: 
	// 1. 3D 游戏模式: 每帧都限制一次，不退出捕获，不支持多屏幕
	// 2. 常规: 根据多屏幕限制光标，捕获/取消捕获，支持 UI 和多屏幕

	if (options.Is3DGameMode()) {
		if (_is3DInteractiveSuspended) {
			_RestoreClipCursor();
			_shouldDrawCursor = true;
			return;
		}
		const bool nativeCursor = IsNativeHardwareCursorActive();
		if (!_isUnderCapture) {
			POINT cursorPos;
			GetCursorPos(&cursorPos);
			_StartCapture(cursorPos);
			_ReliableSetCursorPos(cursorPos);

			_shouldDrawCursor = true;
			_ShowSystemCursor(nativeCursor || !_shouldDrawCursor);

			// 缩放窗口始终透明
			HWND hwndScaling = ScalingWindow::Get().Handle();
			_SetScalingWindowTransparent(hwndScaling, GetWindowExStyle(hwndScaling), true);
		} else {
			_ShowSystemCursor(nativeCursor || !_shouldDrawCursor);
		}

		// 开启“在 3D 游戏中限制光标”则每帧都限制一次光标
		_SetClipCursor(srcRect, true);
		return;
	}

	if (_isCapturedOnOverlay) {
		// Parameter controls can extend into the output surface's letterboxing.
		_SetClipCursor(ScalingWindow::Get().RendererRect());
		return;
	}

	const HWND hwndSrc = ScalingWindow::Get().SrcTracker().Handle();

	{
		// 如果前台窗口捕获了光标，应避免在光标移入/移出缩放窗口或叠加层时跳跃。为了解决
		// 前一个问题，此时则将光标限制在前台窗口内，因此不会移出缩放窗口。为了解决后一个
		// 问题，叠加层将不会试图捕获光标。
		_isCapturedOnForeground = false;

		GUITHREADINFO info{ .cbSize = sizeof(info) };
		GetGUIThreadInfo(NULL, &info);

		if (info.hwndCapture &&
			!(info.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)))
		{
			_isCapturedOnForeground = true;

			// 拖拽源窗口时应确保光标位置稳定，为此我们需要确定初始光标位置。但为什么在这
			// 里而不是 OnSrcStartMove 中？虽然很难注意到，但光标在标题栏上轻微移动时不会
			// 触发拖拽，而是移动距离足够或者一段时间后才会触发，这意味着 OnSrcStartMove
			// 中光标可能已经不在初始位置。幸运的是，左键按下后前台窗口会立刻捕获光标，这是
			// 确定初始光标位置的最好时机。
			if (info.hwndCapture == hwndSrc &&
				_localCursorPosOnMoving.x == std::numeric_limits<LONG>::max())
			{
				const RECT& rendererRect = ScalingWindow::Get().RendererRect();
				_localCursorPosOnMoving.x = _cursorPos.x - rendererRect.left;
				_localCursorPosOnMoving.y = _cursorPos.y - rendererRect.top;
			}

			// 如果光标不在缩放窗口内或通过标题栏拖动窗口时不应限制光标
			if (_isUnderCapture && !(info.flags & GUI_INMOVESIZE)) {
				_SetClipCursor(srcRect);
			} else {
				_RestoreClipCursor();
			}

			// 当光标被前台窗口捕获时我们除了限制光标外什么也不做，即光标
			// 可以在缩放窗口上自由移动。
			return;
		}

		// 处理只是点击了标题栏而没有拖动的情况
		if (info.hwndCapture != hwndSrc) {
			_localCursorPosOnMoving.x = std::numeric_limits<LONG>::max();
		}
	}

	const HWND hwndScaling = ScalingWindow::Get().Handle();
	// 复制是特意的，用于检查缩放窗口的位置和尺寸更改
	const RECT rendererRect = ScalingWindow::Get().RendererRect();
	const bool isSrcFocused = ScalingWindow::Get().IsSourceForeground();
	// The parameter panel can occupy letterboxing. Keep that area reachable
	// while it is visible, including the approach before ImGui owns the pointer.
	const bool skipLetterboxing = isSrcFocused && !renderer.IsEffectParametersVisible();
	
	const DWORD style = GetWindowExStyle(hwndScaling);
	const HWND hwndFore = Win32Helper::GetRealForegroundWindow();

	POINT cursorPos;
	if (!GetCursorPos(&cursorPos)) {
		_RestoreClipCursor();
		return;
	}

	bool shouldClearHitTestResult = true;

	const POINT originCursorPos = cursorPos;

	if (_isUnderCapture) {
		///////////////////////////////////////////////////////////
		// 
		// 处于捕获状态
		// --------------------------------------------------------------
		// 					|   缩放位置被遮挡	|     缩放位置未被遮挡
		// --------------------------------------------------------------
		// 实际位置被遮挡	|      退出捕获		| 退出捕获，缩放窗口不透明
		// --------------------------------------------------------------
		// 实际位置未被遮挡	|      退出捕获		|         无操作
		// --------------------------------------------------------------
		// 
		///////////////////////////////////////////////////////////

		HWND hwndCur = _CachedWindowFromPoint(
			hwndScaling, rendererRect, SrcToScaling(cursorPos, skipLetterboxing),
			false, hwndFore, hwndSrc, srcRect, style);
		_shouldDrawCursor = hwndCur == hwndScaling;

		if (_shouldDrawCursor) {
			// 缩放窗口未被遮挡
			bool stopCapture = _isOnOverlay || (!options.Is3DGameMode() && !PtInRect(&srcRect, cursorPos));

			if (!stopCapture) {
				// 检查源窗口是否被遮挡
				hwndCur = _CachedWindowFromPoint(
					hwndScaling, rendererRect, cursorPos,
					true, hwndFore, hwndSrc, srcRect, style);

				stopCapture = hwndCur != hwndSrc &&
					(!IsChild(hwndSrc, hwndCur) || !(GetWindowStyle(hwndCur) & WS_CHILD));

				if (!stopCapture) {
					shouldClearHitTestResult = false;

					if (_lastCompletedHitTestPos != cursorPos) {
						_SrcHitTestAsync(cursorPos);
					}

					stopCapture = IsEdgeArea(_lastCompletedHitTestResult);
					// 窗口模式缩放时可调整大小的区域经常位于缩放窗口边缘，因此使用系统光标
					if (stopCapture) {
						_shouldDrawCursor = !options.IsWindowedMode();
					}
				}
			}

			if (stopCapture) {
				_SetScalingWindowTransparent(hwndScaling, style, false);

				// 源窗口被遮挡或者光标位于叠加层上，这时虽然停止捕获光标，但依然将光标隐藏
				_StopCapture(cursorPos);
			} else {
				_SetScalingWindowTransparent(hwndScaling, style, !_isOnOverlay);
			}
		} else {
			// 缩放窗口被遮挡
			_SetScalingWindowTransparent(hwndScaling, style, false);

			if (!_StopCapture(cursorPos)) {
				_shouldDrawCursor = true;
			}
		}
	} else {
		/////////////////////////////////////////////////////////
		// 
		// 未处于捕获状态
		// -------------------------------------------------------------
		//					|   缩放位置被遮挡	|   缩放位置未被遮挡
		// -------------------------------------------------------------
		// 实际位置被遮挡	|      无操作		|    缩放窗口不透明
		// -------------------------------------------------------------
		// 实际位置未被遮挡	|      无操作		| 开始捕获，缩放窗口透明
		// -------------------------------------------------------------
		// 
		/////////////////////////////////////////////////////////

		HWND hwndCur = _CachedWindowFromPoint(
			hwndScaling, rendererRect, cursorPos,
			false, hwndFore, hwndSrc, srcRect, style);
		_shouldDrawCursor = hwndCur == hwndScaling;

		if (_shouldDrawCursor) {
			// 缩放窗口未被遮挡
			POINT newCursorPos = ScalingToSrc(cursorPos);

			if (PtInRect(&srcRect, newCursorPos)) {
				bool startCapture = !_isOnOverlay;

				if (startCapture) {
					// 检查源窗口是否被遮挡
					hwndCur = _CachedWindowFromPoint(
						hwndScaling, rendererRect, newCursorPos,
						true, hwndFore, hwndSrc, srcRect, style);

					startCapture = hwndCur == hwndSrc ||
						(IsChild(hwndSrc, hwndCur) && (GetWindowStyle(hwndCur) & WS_CHILD));

					if (startCapture) {
						shouldClearHitTestResult = false;

						if (_lastCompletedHitTestPos != newCursorPos) {
							_SrcHitTestAsync(newCursorPos);
						}

						startCapture = !IsEdgeArea(_lastCompletedHitTestResult);
						// 窗口模式缩放时可调整大小的区域经常位于缩放窗口边缘，因此使用系统光标
						if (!startCapture) {
							_shouldDrawCursor = !options.IsWindowedMode();
						}
					}
				}

				if (startCapture) {
					_SetScalingWindowTransparent(hwndScaling, style, true);
					
					_StartCapture(cursorPos);
				} else {
					_SetScalingWindowTransparent(hwndScaling, style, false);
				}
			} else if (skipLetterboxing) {
				// 跳过黑边
				if (_isOnOverlay) {
					// 从内部移到外部，此时有 UI 贴边
					if (newCursorPos.x >= srcRect.right) {
						cursorPos.x += rendererRect.right - destRect.right;
					} else if (newCursorPos.x < srcRect.left) {
						cursorPos.x -= destRect.left - rendererRect.left;
					}

					if (newCursorPos.y >= srcRect.bottom) {
						cursorPos.y += rendererRect.bottom - destRect.bottom;
					} else if (newCursorPos.y < srcRect.top) {
						cursorPos.y -= destRect.top - rendererRect.top;
					}

					if (!MonitorFromPoint(cursorPos, MONITOR_DEFAULTTONULL)) {
						// 目标位置不存在屏幕，则将光标限制在输出区域内
						cursorPos.x = std::clamp(cursorPos.x, destRect.left, destRect.right - 1);
						cursorPos.y = std::clamp(cursorPos.y, destRect.top, destRect.bottom - 1);
					}
				} else {
					// 从外部移到内部
					const POINT clampedPos{
						std::clamp(cursorPos.x, destRect.left, destRect.right - 1),
						std::clamp(cursorPos.y, destRect.top, destRect.bottom - 1)
					};

					if (_CachedWindowFromPoint(
						hwndScaling, rendererRect, clampedPos,
						false, hwndFore, hwndSrc, srcRect, style) == hwndScaling) {
						_SetScalingWindowTransparent(hwndScaling, style, true);

						_StartCapture(cursorPos);
					} else {
						// 要跳跃的位置被遮挡
						_SetScalingWindowTransparent(hwndScaling, style, false);
					}
				}
			} else {
				// Unfocused sources and visible parameter panels allow letterboxing.
				if (!_isOnOverlay && PtInRect(&destRect, cursorPos)) {
					_SetScalingWindowTransparent(hwndScaling, style, true);
					_StartCapture(cursorPos);
				} else {
					_SetScalingWindowTransparent(hwndScaling, style, false);
				}
			}
		}
	}

	if (shouldClearHitTestResult) {
		_ClearHitTestResult();
	}

	// 只要光标缩放后的位置在缩放窗口上，且该位置未被其他窗口遮挡，便可以隐藏光标。
	// 即使当前并未捕获光标也是如此。1:1 独立叠加层下保留原生系统硬件光标。
	const bool nativeCursor = IsNativeHardwareCursorActive();
	_ShowSystemCursor(nativeCursor || !_shouldDrawCursor);

	_ClipCursorForMonitors(cursorPos);

	// SetCursorPos 应在 ClipCursor 之后，否则会受到上一次 ClipCursor 的影响
	if (cursorPos != originCursorPos) {
		_ReliableSetCursorPos(cursorPos);
	}
}

static bool TryGetOccluderRect(
	HWND hWnd,
	const RECT& rectA,
	const RECT* rectB,
	RECT& outRect
) noexcept {
	if (!IsWindowVisible(hWnd)) {
		return false;
	}
	if (!GetWindowRect(hWnd, &outRect)) {
		return false;
	}
	if (!Win32Helper::IsRectOverlap(outRect, rectA) &&
		(!rectB || !Win32Helper::IsRectOverlap(outRect, *rectB))) {
		return false;
	}
	if (GetWindowExStyle(hWnd) & WS_EX_TRANSPARENT) {
		return false;
	}
	UINT isCloaked = 0;
	const HRESULT hr = DwmGetWindowAttribute(hWnd, DWMWA_CLOAKED, &isCloaked, sizeof(isCloaked));
	if (SUCCEEDED(hr) && isCloaked) {
		return false;
	}
	return true;
}

static bool CheckSrcTargetFastPath(HWND hwndSrc, RECT& outBounds) noexcept {
	if (!hwndSrc || !IsWindowVisible(hwndSrc)) {
		return false;
	}
	RECT targetWinRect{};
	if (!GetWindowRect(hwndSrc, &targetWinRect)) {
		return false;
	}
	const DWORD exStyle = GetWindowExStyle(hwndSrc);
	if (exStyle & WS_EX_TRANSPARENT) {
		return false;
	}
	if (exStyle & WS_EX_LAYERED) {
		BYTE alpha = 0;
		DWORD flags = 0;
		if (!GetLayeredWindowAttributes(hwndSrc, nullptr, &alpha, &flags) ||
			!(flags & LWA_ALPHA) || (flags & LWA_COLORKEY) || alpha == 0) {
			return false;
		}
	}
	UINT isCloaked = 0;
	const HRESULT hr = DwmGetWindowAttribute(hwndSrc, DWMWA_CLOAKED, &isCloaked, sizeof(isCloaked));
	if (SUCCEEDED(hr) && isCloaked) {
		return false;
	}
	static HRGN hRgn = CreateRectRgn(0, 0, 0, 0);
	const int regionType = GetWindowRgn(hwndSrc, hRgn);
	if (regionType == SIMPLEREGION || regionType == COMPLEXREGION) {
		return false;
	}
	outBounds = targetWinRect;
	return true;
}

HWND CursorManager::_CachedWindowFromPoint(
	HWND hwndScaling,
	const RECT& rendererRect,
	POINT pt,
	bool clickThroughHost,
	HWND hwndFore,
	HWND hwndSrc,
	const RECT& srcRect,
	DWORD style
) noexcept {
	const auto now = std::chrono::steady_clock::now();
	const bool snapshotValid = _occlusionCache.valid &&
		(now - _occlusionCache.snapshotTimestamp) < std::chrono::milliseconds(200) &&
		_occlusionCache.hwndScaling == hwndScaling &&
		_occlusionCache.rendererRect == rendererRect &&
		_occlusionCache.hwndFore == hwndFore &&
		_occlusionCache.hwndSrc == hwndSrc &&
		_occlusionCache.srcRect == srcRect &&
		_occlusionCache.scalingExStyle == style;

	if (!snapshotValid) {
		_occlusionCache.hwndScaling = hwndScaling;
		_occlusionCache.rendererRect = rendererRect;
		_occlusionCache.hwndFore = hwndFore;
		_occlusionCache.hwndSrc = hwndSrc;
		_occlusionCache.srcRect = srcRect;
		_occlusionCache.scalingExStyle = style;
		_occlusionCache.occludersAboveScaling.clear();
		_occlusionCache.occludersBetweenScalingAndSrc.clear();
		_occlusionCache.scalingTargetFound = false;
		_occlusionCache.srcTargetFound = false;
		_occlusionCache.scalingAboveSrc = true;
		_occlusionCache.srcTargetBounds = srcRect;
		_occlusionCache.snapshotTimestamp = now;
		_occlusionCache.valid = true;
		_occlusionCache.pointCache[0].valid = false;
		_occlusionCache.pointCache[1].valid = false;

		constexpr size_t MAX_GW_STEPS = 128;
		bool fallbackToEnum = false;

		// Walk 1: upward from hwndScaling to top of Z-order.
		if (hwndScaling && IsWindow(hwndScaling)) {
			_occlusionCache.scalingTargetFound = true;
			size_t steps = 0;
			HWND cur = hwndScaling;
			for (;;) {
				SetLastError(0);
				HWND prev = GetWindow(cur, GW_HWNDPREV);
				if (!prev) {
					if (GetLastError() != 0) {
						fallbackToEnum = true;
					}
					break;
				}
				if (++steps > MAX_GW_STEPS) {
					fallbackToEnum = true;
					break;
				}
				RECT windowRect{};
				if (TryGetOccluderRect(prev, rendererRect, &srcRect, windowRect)) {
					_occlusionCache.occludersAboveScaling.push_back(windowRect);
				}
				cur = prev;
			}
		} else {
			fallbackToEnum = true;
		}

		// Walk 2: upward from hwndSrc to hwndScaling (or top of Z-order if hwndSrc is above hwndScaling).
		if (!fallbackToEnum && hwndSrc && IsWindow(hwndSrc)) {
			RECT srcBounds{};
			if (CheckSrcTargetFastPath(hwndSrc, srcBounds)) {
				bool hitScaling = false;
				size_t steps = 0;
				HWND cur = hwndSrc;
				for (;;) {
					SetLastError(0);
					HWND prev = GetWindow(cur, GW_HWNDPREV);
					if (!prev) {
						if (GetLastError() != 0) {
							fallbackToEnum = true;
						}
						break;
					}
					if (prev == hwndScaling) {
						hitScaling = true;
						break;
					}
					if (++steps > MAX_GW_STEPS) {
						fallbackToEnum = true;
						break;
					}
					RECT windowRect{};
					if (TryGetOccluderRect(prev, srcRect, nullptr, windowRect)) {
						_occlusionCache.occludersBetweenScalingAndSrc.push_back(windowRect);
					}
					cur = prev;
				}
				if (!fallbackToEnum) {
					_occlusionCache.srcTargetFound = true;
					_occlusionCache.srcTargetBounds = srcBounds;
					_occlusionCache.scalingAboveSrc = hitScaling;
				}
			}
		}

		if (fallbackToEnum) {
			_occlusionCache.occludersAboveScaling.clear();
			_occlusionCache.occludersBetweenScalingAndSrc.clear();
			_occlusionCache.scalingTargetFound = false;
			_occlusionCache.srcTargetFound = false;
			_occlusionCache.scalingAboveSrc = true;
			_occlusionCache.srcTargetBounds = srcRect;

			struct UnifiedEnumData {
				HWND hwndScaling;
				HWND hwndSrc;
				RECT rendererRect;
				RECT srcRect;
				std::vector<RECT>* occludersAboveScaling;
				std::vector<RECT>* occludersBetweenScalingAndSrc;
				bool scalingTargetFound;
				bool srcTargetFound;
				bool sawSrc;
				bool scalingAboveSrc;
				RECT srcTargetBounds;
			} enumData{
				hwndScaling,
				hwndSrc,
				rendererRect,
				srcRect,
				&_occlusionCache.occludersAboveScaling,
				&_occlusionCache.occludersBetweenScalingAndSrc,
				false,
				false,
				false,
				true,
				srcRect
			};

			EnumWindows([](HWND hWnd, LPARAM lParam) -> BOOL {
				UnifiedEnumData& data = *(UnifiedEnumData*)lParam;
				if (hWnd == data.hwndScaling) {
					data.scalingTargetFound = true;
					if (data.sawSrc || !data.hwndSrc) {
						return FALSE;
					}
					return TRUE;
				}
				if (hWnd == data.hwndSrc) {
					data.sawSrc = true;
					data.scalingAboveSrc = data.scalingTargetFound;
					data.srcTargetFound = CheckSrcTargetFastPath(hWnd, data.srcTargetBounds);
					if (!data.scalingTargetFound) {
						// hwndSrc is above hwndScaling: copy occluders already seen above hwndSrc
						// into occludersBetweenScalingAndSrc so clickThroughHost=true only tests them.
						for (const RECT& r : *data.occludersAboveScaling) {
							if (Win32Helper::IsRectOverlap(r, data.srcRect)) {
								data.occludersBetweenScalingAndSrc->push_back(r);
							}
						}
						RECT windowRect{};
						if (TryGetOccluderRect(hWnd, data.rendererRect, nullptr, windowRect)) {
							data.occludersAboveScaling->push_back(windowRect);
						}
						return TRUE;
					}
					return FALSE;
				}

				if (!data.scalingTargetFound) {
					RECT windowRect{};
					if (TryGetOccluderRect(hWnd, data.rendererRect, data.sawSrc ? nullptr : &data.srcRect, windowRect)) {
						data.occludersAboveScaling->push_back(windowRect);
					}
				} else if (!data.sawSrc) {
					RECT windowRect{};
					if (TryGetOccluderRect(hWnd, data.srcRect, nullptr, windowRect)) {
						data.occludersBetweenScalingAndSrc->push_back(windowRect);
					}
				}
				return TRUE;
			}, (LPARAM)&enumData);

			_occlusionCache.scalingTargetFound = enumData.scalingTargetFound;
			_occlusionCache.srcTargetFound = enumData.srcTargetFound;
			_occlusionCache.scalingAboveSrc = enumData.scalingAboveSrc;
			_occlusionCache.srcTargetBounds = enumData.srcTargetBounds;
		}
	}

	if (!clickThroughHost) {
		if (_occlusionCache.scalingTargetFound && PtInRect(&rendererRect, pt)) {
			bool occluded = false;
			for (const RECT& occluder : _occlusionCache.occludersAboveScaling) {
				if (PtInRect(&occluder, pt)) {
					occluded = true;
					break;
				}
			}
			if (!occluded) {
				return hwndScaling;
			}
		}
	} else {
		if (_occlusionCache.srcTargetFound &&
			PtInRect(&srcRect, pt) &&
			PtInRect(&_occlusionCache.srcTargetBounds, pt)) {
			bool occluded = false;
			if (_occlusionCache.scalingAboveSrc) {
				for (const RECT& occluder : _occlusionCache.occludersAboveScaling) {
					if (PtInRect(&occluder, pt)) {
						occluded = true;
						break;
					}
				}
			}
			if (!occluded) {
				for (const RECT& occluder : _occlusionCache.occludersBetweenScalingAndSrc) {
					if (PtInRect(&occluder, pt)) {
						occluded = true;
						break;
					}
				}
			}
			if (!occluded) {
				return hwndSrc;
			}
		}
	}

	auto& pointEntry = _occlusionCache.pointCache[clickThroughHost ? 1u : 0u];
	if (pointEntry.valid &&
		(now - pointEntry.timestamp) < std::chrono::milliseconds(50) &&
		pointEntry.pt == pt) {
		return pointEntry.result;
	}

	const HWND res = WindowFromPoint(hwndScaling, rendererRect, pt, clickThroughHost);
	pointEntry.pt = pt;
	pointEntry.result = res;
	pointEntry.timestamp = now;
	pointEntry.valid = true;
	return res;
}

static BOOL CALLBACK EnumMonitorProc(HMONITOR, HDC, LPRECT monitorRect, LPARAM data) {
	((SmallVectorImpl<RECT>*)data)->push_back(*monitorRect);
	return TRUE;
}

static BOOL CALLBACK EnumMonitorProcVec(HMONITOR, HDC, LPRECT monitorRect, LPARAM data) {
	((std::vector<RECT>*)data)->push_back(*monitorRect);
	return TRUE;
}

static SmallVector<RECT, 0> ObtainMonitorRects() noexcept {
	SmallVector<RECT, 0> monitorRects;
	if (!EnumDisplayMonitors(NULL, NULL, EnumMonitorProc, (LPARAM)&monitorRects)) {
		Logger::Get().Win32Error("EnumDisplayMonitors 失败");
	}
	return monitorRects;
}

const std::vector<RECT>& CursorManager::_ObtainMonitorRectsCached() noexcept {
	const auto now = std::chrono::steady_clock::now();
	if (!_cachedMonitorRects.empty() &&
		_monitorRectsCachedAt != std::chrono::steady_clock::time_point{} &&
		(now - _monitorRectsCachedAt) < std::chrono::milliseconds(500)) {
		return _cachedMonitorRects;
	}
	_cachedMonitorRects.clear();
	if (!EnumDisplayMonitors(NULL, NULL, EnumMonitorProcVec, (LPARAM)&_cachedMonitorRects)) {
		Logger::Get().Win32Error("EnumDisplayMonitors 失败");
	}
	_monitorRectsCachedAt = now;
	return _cachedMonitorRects;
}

static bool AnyIntersectedMonitor(std::span<const RECT> monitorRects, const RECT& testRect) noexcept {
	for (const RECT& monitorRect : monitorRects) {
		if (Win32Helper::IsRectOverlap(monitorRect, testRect)) {
			return true;
		}
	}
	return false;
}

void CursorManager::_ClipCursorForMonitors(POINT cursorPos) noexcept {
	if (!_shouldDrawCursor) {
		_RestoreClipCursor();
		return;
	}

	const RECT& rendererRect = ScalingWindow::Get().RendererRect();
	const Renderer& renderer = ScalingWindow::Get().Renderer();
	const RECT& srcRect = renderer.SrcRect();
	const RECT& destRect = renderer.DestRect();

	const bool skipLetterboxing = ScalingWindow::Get().IsSourceForeground() && !renderer.IsEffectParametersVisible();

	// 根据当前光标位置的四个方向有无屏幕来确定应该在哪些方向限制光标，但这无法
	// 处理屏幕之间存在间隙的情况。解决办法是 _StopCapture 只在目标位置存在屏幕时才取消捕获，
	// 当光标试图移动到间隙中时将被挡住。如果光标的速度足以跨越间隙，则它依然可以在屏幕间移动。
	const POINT scaledPos = _isUnderCapture ? SrcToScaling(cursorPos, skipLetterboxing) : cursorPos;

	RECT clips{ LONG_MIN, LONG_MIN, LONG_MAX, LONG_MAX };

	const std::vector<RECT>& monitorRects = _ObtainMonitorRectsCached();
	if (!monitorRects.empty()) {
		RECT rect{ LONG_MIN, scaledPos.y, rendererRect.left, scaledPos.y + 1 };

		// left
		if (!AnyIntersectedMonitor(monitorRects, rect)) {
			if (_isUnderCapture) {
				// 已确定缩放窗口左侧无屏幕，计算屏幕左边缘
				LONG minLeft = LONG_MAX;
				for (const RECT& monitorRect : monitorRects) {
					if (monitorRect.top <= scaledPos.y && monitorRect.bottom > scaledPos.y) {
						minLeft = std::min(minLeft, monitorRect.left);
					}
				}

				if (minLeft < destRect.right) {
					// 存在黑边且源窗口位于前台时，应阻止光标进入黑边
					if ((minLeft < destRect.left && skipLetterboxing) || minLeft == destRect.left) {
						clips.left = srcRect.left;
					} else {
						// 将缩放后光标位置限制在屏幕内
						clips.left = ScalingToSrc({ minLeft,scaledPos.y }, RoundMethod::Ceil).x;
					}
				}
			} else if (skipLetterboxing && destRect.left != rendererRect.left) {
				// 源窗口在前台时阻止光标进入黑边
				clips.left = destRect.left;
			}
		}

		// top
		rect = { scaledPos.x, LONG_MIN, scaledPos.x + 1, rendererRect.top };
		if (!AnyIntersectedMonitor(monitorRects, rect)) {
			if (_isUnderCapture) {
				LONG minTop = LONG_MAX;
				for (const RECT& monitorRect : monitorRects) {
					if (monitorRect.left <= scaledPos.x && monitorRect.right > scaledPos.x) {
						minTop = std::min(minTop, monitorRect.top);
					}
				}

				if (minTop < destRect.bottom) {
					if ((minTop < destRect.top && skipLetterboxing) || minTop == destRect.top) {
						clips.top = srcRect.top;
					} else {
						clips.top = ScalingToSrc({ scaledPos.x,minTop }, RoundMethod::Ceil).y;
					}
				}
			} else if (skipLetterboxing && destRect.top != rendererRect.top) {
				clips.top = destRect.top;
			}
		}

		// right
		rect = { rendererRect.right, scaledPos.y, LONG_MAX, scaledPos.y + 1 };
		if (!AnyIntersectedMonitor(monitorRects, rect)) {
			if (skipLetterboxing) {
				clips.right = _isUnderCapture ? srcRect.right : destRect.right;
			} else if (_isUnderCapture && destRect.right == rendererRect.right) {
				clips.right = srcRect.right;
			}

			if (_isUnderCapture) {
				LONG maxRight = LONG_MIN;
				for (const RECT& monitorRect : monitorRects) {
					if (monitorRect.top <= scaledPos.y && monitorRect.bottom > scaledPos.y) {
						maxRight = std::max(maxRight, monitorRect.right);
					}
				}

				if (maxRight > destRect.left) {
					if ((maxRight > destRect.right && skipLetterboxing) || maxRight == destRect.right) {
						clips.right = srcRect.right;
					} else {
						clips.right = ScalingToSrc({ maxRight,scaledPos.y }, RoundMethod::Floor).x;
					}
				}
			} else if (skipLetterboxing && destRect.right != rendererRect.right) {
				clips.right = destRect.right;
			}
		}

		// bottom
		rect = { scaledPos.x, rendererRect.bottom, scaledPos.x + 1, LONG_MAX };
		if (!AnyIntersectedMonitor(monitorRects, rect)) {
			if (_isUnderCapture) {
				LONG maxBottom = LONG_MIN;
				for (const RECT& monitorRect : monitorRects) {
					if (monitorRect.left <= scaledPos.x && monitorRect.right > scaledPos.x) {
						maxBottom = std::max(maxBottom, monitorRect.bottom);
					}
				}

				if (maxBottom > destRect.top) {
					if ((maxBottom > destRect.bottom && skipLetterboxing) || maxBottom == destRect.bottom) {
						clips.bottom = srcRect.bottom;
					} else {
						clips.bottom = ScalingToSrc({ scaledPos.x,maxBottom }, RoundMethod::Floor).y;
					}
				}
			} else if (skipLetterboxing && destRect.bottom != rendererRect.bottom) {
				clips.bottom = destRect.bottom;
			}
		}
	}

	if (clips == RECT{ LONG_MIN, LONG_MIN, LONG_MAX, LONG_MAX }) {
		_RestoreClipCursor();
	} else {
		_SetClipCursor(clips);
	}
}

void CursorManager::_ClipCursorOnSrcMoving() noexcept {
	assert(ScalingWindow::Get().SrcTracker().IsMoving() && _isUnderCapture);
	assert(_localCursorPosOnMoving.x != std::numeric_limits<LONG>::max());

	const RECT& rendererRect = ScalingWindow::Get().RendererRect();
	const POINT scaledPos = {
		_localCursorPosOnMoving.x + rendererRect.left,
		_localCursorPosOnMoving.y + rendererRect.top
	};
	const POINT originPos = ScalingToSrc(scaledPos);

	RECT clips{ LONG_MIN, LONG_MIN, LONG_MAX, LONG_MAX };

	SmallVector<RECT, 0> monitorRects = ObtainMonitorRects();
	if (!monitorRects.empty()) {
		// 移动源窗口时，如果只有一个显示器，应将光标限制在工作矩形内。一旦超出工作矩形，
		// 源窗口将无法继续移动。还需检查窗口样式，以和 OS 保持一致，见
		// https://github.com/Blinue/nt5src/blob/daad8a087a4e75422ec96b7911f1df4669989611/Source/XPSP1/NT/windows/core/ntuser/kernel/movesize.c#L1142
		if (monitorRects.size() == 1) {
			const DWORD exStyle = GetWindowExStyle(ScalingWindow::Get().SrcTracker().Handle());
			if ((exStyle & (WS_EX_TOPMOST | WS_EX_TOOLWINDOW)) == 0) {
				// 获取主显示器句柄，来自 https://devblogs.microsoft.com/oldnewthing/20141106-00/?p=43683
				const HMONITOR hMon = MonitorFromWindow(NULL, MONITOR_DEFAULTTOPRIMARY);
				MONITORINFO mi{ .cbSize = sizeof(MONITORINFO) };
				if (GetMonitorInfo(hMon, &mi)) {
					monitorRects[0] = mi.rcWork;
					clips = mi.rcWork;
				}
			}
		}

		// left
		if (scaledPos.x < originPos.x) {
			LONG minLeft = LONG_MAX;
			for (const RECT& monitorRect : monitorRects) {
				if (monitorRect.top <= scaledPos.y && monitorRect.bottom > scaledPos.y) {
					minLeft = std::min(minLeft, monitorRect.left);
				}
			}
			if (minLeft != LONG_MAX) {
				// 将缩放后位置限制在屏幕内
				clips.left = minLeft + (originPos.x - scaledPos.x);
			}
		}

		// top
		if (scaledPos.y < originPos.y) {
			LONG minTop = LONG_MAX;
			for (const RECT& monitorRect : monitorRects) {
				if (monitorRect.left <= scaledPos.x && monitorRect.right > scaledPos.x) {
					minTop = std::min(minTop, monitorRect.top);
				}
			}
			if (minTop != LONG_MAX) {
				clips.top = minTop + (originPos.y - scaledPos.y);
			}
		}

		// right
		if (scaledPos.x > originPos.x) {
			LONG maxRight = LONG_MIN;
			for (const RECT& monitorRect : monitorRects) {
				if (monitorRect.top <= scaledPos.y && monitorRect.bottom > scaledPos.y) {
					maxRight = std::max(maxRight, monitorRect.right);
				}
			}
			if (maxRight != LONG_MIN) {
				clips.right = maxRight - (scaledPos.x - originPos.x);
			}
		}

		// bottom
		if (scaledPos.y > originPos.y) {
			LONG maxBottom = LONG_MIN;
			for (const RECT& monitorRect : monitorRects) {
				if (monitorRect.left <= scaledPos.x && monitorRect.right > scaledPos.x) {
					maxBottom = std::max(maxBottom, monitorRect.bottom);
				}
			}
			if (maxBottom != LONG_MIN) {
				clips.bottom = maxBottom - (scaledPos.y - originPos.y);
			}
		}
	}

	if (clips == RECT{ LONG_MIN, LONG_MIN, LONG_MAX, LONG_MAX }) {
		_RestoreClipCursor();
	} else {
		_SetClipCursor(clips);
	}
}

bool CursorManager::IsNativeHardwareCursorActive() const noexcept {
	auto& scalingWindow = ScalingWindow::Get();
	const Renderer* rendererPtr = scalingWindow.TryGetRenderer();
	if (!rendererPtr || !rendererPtr->HasIndependentOverlay()) {
		return false;
	}
	const Renderer& renderer = *rendererPtr;
	const ScalingOptions& options = scalingWindow.Options();
	const RECT& srcRect = renderer.SrcRect();
	const RECT& destRect = renderer.DestRect();
	const RECT& rendererRect = scalingWindow.RendererRect();
	if (IsRectEmpty(&srcRect) ||
		!EqualRect(&srcRect, &destRect) ||
		!EqualRect(&destRect, &rendererRect)) {
		return false;
	}
	if (options.cursorScaling >= FLOAT_EPSILON<float> &&
		std::abs(options.cursorScaling - 1.0f) > 1e-3f) {
		return false;
	}
	if (options.autoHideCursorDelay.has_value()) {
		return false;
	}
	if (renderer.VirtualCursorPos().has_value() || _is3DInteractiveSuspended) {
		return false;
	}
	if (scalingWindow.IsResizingOrMoving() || scalingWindow.SrcTracker().IsMoving()) {
		return false;
	}
	if (options.captureMethod == CaptureMethod::DesktopDuplication) {
		return false;
	}
	if (options.captureMethod == CaptureMethod::GraphicsCapture &&
		!Win32Helper::GetOSVersion().Is20H1OrNewer()) {
		return false;
	}
	return true;
}

void CursorManager::Set3DInteractiveSuspended(bool suspended) noexcept {
	if (_is3DInteractiveSuspended == suspended) return;
	_is3DInteractiveSuspended = suspended;
	_InvalidateOcclusionCache();
	if (suspended) {
		_RestoreClipCursor();
		_ShowSystemCursor(false);
		_shouldDrawCursor = true;
	} else {
		Update();
	}
}

void CursorManager::_UpdateCursorPos() noexcept {
	if (_lifetime->IsStopping()) return;
	const Renderer& renderer = ScalingWindow::Get().Renderer();
	if (renderer.IsEditingParameters()) {
		GetCursorPos(&_cursorPos);
		// The host uses the native cursor. Do not also draw a scaled copy.
		_hCursor = nullptr;
		_RecordObservedCursor();
		return;
	}
	if (const auto virtualPos = renderer.VirtualCursorPos()) {
		_cursorPos = *virtualPos;
		_shouldDrawCursor = true;
		_hCursor = renderer.IsOKLabColorPicking()
			? LoadCursor(NULL, IDC_CROSS)
			: renderer.IsToolbarMoveCursor()
				? LoadCursor(NULL, IDC_SIZEALL)
				: LoadCursor(NULL, IDC_ARROW);
		_RecordObservedCursor();
		return;
	}
	if (IsNativeHardwareCursorActive()) {
		_hCursor = NULL;
		if (!GetCursorPos(&_cursorPos)) {
			return;
		}
		_RecordObservedCursor();
		return;
	}
	const bool forceOverlayCursor = _isOnOverlay || _isCapturedOnOverlay || renderer.IsOKLabColorPicking();
	if (_shouldDrawCursor || forceOverlayCursor) {
		CURSORINFO ci{ .cbSize = sizeof(CURSORINFO) };
		if (!GetCursorInfo(&ci)) {
			if (forceOverlayCursor) {
				GetCursorPos(&_cursorPos);
				_hCursor = renderer.IsOKLabColorPicking() ? LoadCursor(NULL, IDC_CROSS) : LoadCursor(NULL, IDC_ARROW);
			} else {
				_hCursor = NULL;
			}
			return;
		}

		if (ci.flags == CURSOR_SHOWING) {
			if (ScalingWindow::Get().Options().IsWindowedMode()) {
				_hCursor = ci.hCursor;
			} else {
				// 全屏模式缩放时我们阻止了源窗口四周可调整尺寸的区域，这使得鼠标从客户区移到边框
				// 的过程中会有一瞬间的闪烁。为了解决这个问题，这里特别处理调整尺寸时的光标形状。
				if (ci.hCursor == _hDiagonalSize1Cursor || ci.hCursor == _hDiagonalSize2Cursor ||
					ci.hCursor == _hHorizontalSizeCursor || ci.hCursor == _hVerticalSizeCursor) {
					if (_hCursor != ci.hCursor) {
						using std::chrono::steady_clock;

						if (_sizeCursorStartTime == steady_clock::time_point{}) {
							_sizeCursorStartTime = steady_clock::now();
						} else {
							// 延迟 50ms 更新以防止闪烁
							if (steady_clock::now() - _sizeCursorStartTime > 50ms) {
								_hCursor = ci.hCursor;
							}
						}
					}
				} else {
					_sizeCursorStartTime = {};
					_hCursor = ci.hCursor;
				}
			}
		} else {
			_hCursor = NULL;
		}

		if (forceOverlayCursor) {
			if (renderer.IsOKLabColorPicking()) {
				_hCursor = LoadCursor(NULL, IDC_CROSS);
			} else if (renderer.IsToolbarMoveCursor()) {
				_hCursor = LoadCursor(NULL, IDC_SIZEALL);
			} else if (!_hCursor) {
				_hCursor = LoadCursor(NULL, IDC_ARROW);
			}
		}

		_cursorPos = ci.ptScreenPos;
	} else {
		_hCursor = NULL;

		// 光标在缩放窗口外也检索光标位置，叠加层可能需要
		if (!GetCursorPos(&_cursorPos)) {
			return;
		}
	}

	// 拖拽源窗口时肯定处于捕获状态
	const bool isSrcMoving = _isUnderCapture && ScalingWindow::Get().SrcTracker().IsMoving();
	// 拖拽缩放窗口时肯定不处于捕获状态而且光标在工具栏上
	const bool isScalingMoving = !_isUnderCapture &&
		ScalingWindow::Get().IsResizingOrMoving() &&
		_localCursorPosOnMoving.x != std::numeric_limits<LONG>::max();
	
	if (isSrcMoving || isScalingMoving) {
		// 拖拽源窗口和缩放窗口时确保光标位置稳定
		const RECT& rendererRect = ScalingWindow::Get().RendererRect();
		_cursorPos.x = _localCursorPosOnMoving.x + rendererRect.left;
		_cursorPos.y = _localCursorPosOnMoving.y + rendererRect.top;
	} else if (_isUnderCapture) {
		_cursorPos = SrcToScaling(_cursorPos, false);
	}
	_RecordObservedCursor();
}

void CursorManager::_StartCapture(POINT& cursorPos) noexcept {
	if (_isUnderCapture) {
		return;
	}
	_InvalidateOcclusionCache();

	const Renderer& renderer = ScalingWindow::Get().Renderer();
	const RECT& destRect = renderer.DestRect();

	// 在以下情况下进入捕获状态:
	// 1. 当前未捕获
	// 2. 光标进入全屏区域
	// 
	// 进入捕获状态时: 
	// 1. 调整光标速度，全局隐藏光标
	// 2. 将光标移到源窗口的对应位置
	//
	// 在有黑边的情况下自动将光标调整到画面内

	_AdjustCursorSpeed();

	// 移动光标位置，应跳过黑边
	cursorPos = ScalingToSrc(POINT{
		std::clamp(cursorPos.x, destRect.left, destRect.right - 1),
		std::clamp(cursorPos.y, destRect.top, destRect.bottom - 1)
	});

	_isUnderCapture = true;
}

bool CursorManager::_StopCapture(POINT& cursorPos, bool onDestroy) noexcept {
	if (!_isUnderCapture) {
		return true;
	}

	// 在以下情况下离开捕获状态:
	// 1. 当前处于捕获状态
	// 2. 光标离开源窗口客户区
	// 3. 目标位置存在屏幕
	//
	// 离开捕获状态时:
	// 1. 还原光标速度，全局显示光标
	// 2. 将光标移到全屏窗口外的对应位置
	//
	// 在有黑边的情况下自动将光标调整到全屏窗口外

	POINT newCursorPos = SrcToScaling(cursorPos, ScalingWindow::Get().IsSourceForeground() &&
		!ScalingWindow::Get().Renderer().IsEffectParametersVisible());

	if (onDestroy || MonitorFromPoint(newCursorPos, MONITOR_DEFAULTTONULL)) {
		cursorPos = newCursorPos;
		_RestoreCursorSpeed();
		_isUnderCapture = false;
		_InvalidateOcclusionCache();
		return true;
	} else {
		// 目标位置不存在屏幕，则将光标限制在源窗口内
		const RECT& srcRect = ScalingWindow::Get().Renderer().SrcRect();

		cursorPos.x = std::clamp(cursorPos.x, srcRect.left, srcRect.right - 1);
		cursorPos.y = std::clamp(cursorPos.y, srcRect.top, srcRect.bottom - 1);

		return false;
	}
}

void CursorManager::_SetClipCursor(const RECT& clipRect, bool is3DGameMode) noexcept {
	if (ScalingWindow::Get().Options().IsDebugMode()) {
		return;
	}
	if (_DeferClipCursor(&clipRect)) return;

	// 限制区域有变化才调用 ClipCursor，因为每次调用 ClipCursor 都会向前台窗口发送
	// WM_MOUSEMOVE 消息，一些程序无法正确处理，如 GH#920 和 GH#927。
	//
	// 曾经尝试过尊重其他程序的裁剪区域（GH#947），和我们的做交集，结果发现不切实际。
	// 一方面我们的场景很复杂，是否捕获光标、源窗口是否在前台、光标位置等都会影响限制
	// 区域，和其他程序协同几乎不可能；另一方面切换窗口后 OS 会自动清空限制区域，很难
	// 遇到需要协同的情况，不值得付出努力。
	if (!is3DGameMode) {
		RECT curClip;
		GetClipCursor(&curClip);

		if (curClip == _lastRealClip && clipRect == _lastClip) {
			return;
		}
	}

	if (ClipCursor(&clipRect)) {
		_lastClip = clipRect;
		GetClipCursor(&_lastRealClip);
	}
}

void CursorManager::_RestoreClipCursor() noexcept {
	if (_DeferClipCursor(nullptr)) return;
	if (_lastClip.left == std::numeric_limits<LONG>::max()) {
		return;
	}

	RECT curClip;
	GetClipCursor(&curClip);

	// 如果其他程序更改了光标限制区域，我们就放弃更改
	if (curClip != _lastRealClip) {
		return;
	}

	if (ClipCursor(nullptr)) {
		_lastClip = { std::numeric_limits<LONG>::max() };
	}
}

void CursorManager::_SetScalingWindowTransparent(HWND hwndScaling, DWORD style, bool transparent) noexcept {
	if (transparent) {
		if (!(style & WS_EX_TRANSPARENT)) {
			SetWindowLong(hwndScaling, GWL_EXSTYLE, style | WS_EX_TRANSPARENT);
			_InvalidateOcclusionCache();
		}
		if (_avoidChromiumOcclusion && _layeredAlpha != 255) {
			if (SetLayeredWindowAttributes(hwndScaling, 0, 255, LWA_ALPHA)) {
				_layeredAlpha = 255;
				_InvalidateOcclusionCache();
			} else {
				Logger::Get().Win32Error("SetLayeredWindowAttributes 失败");
			}
		}
	} else {
		if (_avoidChromiumOcclusion && _layeredAlpha != 254) {
			if (SetLayeredWindowAttributes(hwndScaling, 0, 254, LWA_ALPHA)) {
				_layeredAlpha = 254;
				_InvalidateOcclusionCache();
			} else {
				Logger::Get().Win32Error("SetLayeredWindowAttributes 失败");
			}
		}
		if (style & WS_EX_TRANSPARENT) {
			SetWindowLong(hwndScaling, GWL_EXSTYLE, style & ~WS_EX_TRANSPARENT);
			_InvalidateOcclusionCache();
		}
	}
}

}
