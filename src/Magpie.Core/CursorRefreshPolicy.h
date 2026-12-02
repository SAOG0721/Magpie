#pragma once
#include "include/CursorRefreshSettings.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace Magpie {

struct CursorContentIdentity {
	uint64_t frameId = 0;
	uint64_t captureSequence = 0;
	uint64_t resourceGeneration = 0;
	bool operator==(const CursorContentIdentity&) const noexcept = default;
};

struct CursorVisualState {
	uintptr_t handle = 0;
	int32_t x = 0, y = 0;
	bool captured = false;
	bool toolbarMove = false;
	bool suppressed = false;
	bool interactive = false;

	bool SameImage(const CursorVisualState& other) const noexcept {
		return handle == other.handle && (!handle || (x == other.x && y == other.y));
	}
};

// Frontend-owned. Draw prepares a snapshot; only a successful presentation
// commits it. Redrawing cached pixels never postpones the cursor deadline.
class CursorRefreshPolicy {
public:
	using Clock = std::chrono::steady_clock;
	using Duration = std::chrono::nanoseconds;
	void Configure(CursorRefreshSettings settings, double displayRate) noexcept {
		*this = {};
		_settings = settings;
		SetDisplayRate(displayRate);
	}
	void Disable() noexcept {
		*this = {};
		_enabled = false;
		_independentOverlay = false;
	}
	bool IsEnabled() const noexcept { return _enabled; }
	void SetDisplayRate(double displayRate) noexcept {
		if (!_enabled) return;
		if (!(displayRate >= 1.0 && displayRate <= 1000.0)) displayRate = 60.0;
		_displayRate = displayRate;
		const double smoothRate = std::min<double>(
			_settings.automaticRefreshRate ? _displayRate :
				CursorRefreshSettings::ValidateRate(_settings.minimumRefreshRate), _displayRate);
		_smoothInterval = std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::duration<double>(1.0 / smoothRate));
		const double sharedFgActiveRate = std::min<double>(60.0, _displayRate);
		_sharedFgActiveInterval = std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::duration<double>(1.0 / sharedFgActiveRate));
		_interval = _smoothInterval;
	}
	void SetSharedSwapChainFrameGen(bool sharedFg) noexcept {
		if (!_enabled) return;
		_sharedSwapChainFg = sharedFg;
	}
	void SetIndependentOverlay(bool value) noexcept {
		if (!_enabled) return;
		_independentOverlay = value;
		if (value) {
			_availableOriginal = {};
			_committedOriginal = {};
			_pendingOriginal = {};
		}
	}
	void ResetVisual() noexcept {
		if (!_enabled) return;
		_started = _hasPublished = _prepared = false;
		_published = {};
	}
	void ObserveContent(CursorContentIdentity identity, bool generated) noexcept {
		if (!_enabled || _independentOverlay) return;
		// Generated images may carry the same capture ID as the later original.
		if (!generated && identity.frameId) {
			if (identity != _availableOriginal) {
				_lastContentTime = Clock::now();
			}
			_availableOriginal = identity;
		}
	}
	bool HasNewOriginal() const noexcept {
		if (!_enabled || _independentOverlay) return false;
		return _availableOriginal.frameId && _availableOriginal != _committedOriginal;
	}
	bool NeedsRedraw(const CursorVisualState& state, Clock::time_point now) const noexcept {
		if (!_enabled) return false;
		return Changed(state) && CanPublish(state, now);
	}
	bool MinimumDue(const CursorVisualState& state, Clock::time_point now) const noexcept {
		if (!_enabled) return false;
		return Changed(state) && _settings.minimumRefreshEnabled &&
			(!_started || now - _lastPublished >= _CurrentInterval(now));
	}
	bool Transition(const CursorVisualState& state) const noexcept {
		if (!_enabled) return false;
		// Visibility and cursor ownership must not leave a stale or double cursor.
		return !_hasPublished || bool(state.handle) != bool(_published.handle) ||
			state.captured != _published.captured || state.toolbarMove != _published.toolbarMove ||
			state.suppressed != _published.suppressed;
	}
	CursorVisualState Prepare(const CursorVisualState& state, Clock::time_point now) noexcept {
		if (!_enabled) return {};
		_pending = CanPublish(state, now) ? state : _published;
		_pendingOriginal = _availableOriginal;
		_prepared = true;
		return _pending;
	}
	bool Changed(const CursorVisualState& state) const noexcept {
		if (!_enabled) return false;
		return !_hasPublished || !state.SameImage(_published) || Transition(state);
	}
	std::chrono::nanoseconds SmoothInterval() const noexcept { return _smoothInterval; }
	bool Presented(bool success, Clock::time_point now) noexcept {
		if (!_enabled) return false;
		if (!_prepared) return false;
		_prepared = false;
		if (!success) return false;
		const bool changed = Changed(_pending);
		if (changed) {
			const auto curInterval = _CurrentInterval(now);
			if (_started && curInterval > std::chrono::nanoseconds::zero() &&
				now >= _lastPublished + curInterval && now - _lastPublished < curInterval * 2) {
				_lastPublished += curInterval;
			} else {
				_lastPublished = now;
			}
			_started = true;
		}
		_published = _pending;
		_hasPublished = true;
		_committedOriginal = _pendingOriginal;
		return changed;
	}
	// XeSS can successfully submit content without changing its independent UI
	// surface. Consume an unchanged original so a later mouse move cannot use it.
	void AcknowledgeUnchangedOriginal(const CursorVisualState& state) noexcept {
		if (!_enabled) return;
		if (_hasPublished && !Changed(state)) _committedOriginal = _availableOriginal;
	}
	std::optional<Duration> RemainingUntilDue(const CursorVisualState& current, Clock::time_point now) const noexcept {
		if (!_enabled || !Changed(current)) {
			return std::nullopt;
		}
		if (Transition(current) || MinimumDue(current, now)) {
			return Duration::zero();
		}
		if (!_independentOverlay && HasNewOriginal()) {
			return Duration::zero();
		}
		if (!_settings.minimumRefreshEnabled) {
			return std::nullopt;
		}
		if (!_started) {
			return Duration::zero();
		}
		const auto deadline = _lastPublished + _CurrentInterval(now);
		return now >= deadline ? Duration::zero() : std::chrono::duration_cast<Duration>(deadline - now);
	}
	std::chrono::nanoseconds PollInterval(Clock::time_point now) const noexcept {
		if (!_enabled) return std::chrono::nanoseconds::max();
		const auto curInterval = _CurrentInterval(now);
		auto interval = std::min(curInterval, std::chrono::nanoseconds(std::chrono::milliseconds(8)));
		if (_settings.minimumRefreshEnabled && _started) {
			const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
				_lastPublished + curInterval - now);
			if (remaining <= std::chrono::nanoseconds::zero()) {
				return std::chrono::nanoseconds::zero();
			}
			interval = std::min(interval, remaining);
		}
		return interval;
	}
private:
	std::chrono::nanoseconds _CurrentInterval(Clock::time_point /*now*/) const noexcept {
		return _smoothInterval;
	}
	bool CanPublish(const CursorVisualState& state, Clock::time_point now) const noexcept {
		if (_independentOverlay) {
			return state.interactive || Transition(state) || MinimumDue(state, now) ||
				(!_settings.minimumRefreshEnabled && !_settings.preferOriginalFrames);
		}
		return state.interactive || Transition(state) || !_settings.preferOriginalFrames || HasNewOriginal() ||
			MinimumDue(state, now);
	}
	CursorRefreshSettings _settings;
	CursorContentIdentity _availableOriginal{}, _committedOriginal{}, _pendingOriginal{};
	CursorVisualState _published{}, _pending{};
	Clock::time_point _lastPublished{};
	Clock::time_point _lastContentTime{};
	double _displayRate = 60.0;
	bool _sharedSwapChainFg = false;
	bool _independentOverlay = false;
	std::chrono::nanoseconds _interval{ 8'333'333 };
	std::chrono::nanoseconds _smoothInterval{ 8'333'333 };
	std::chrono::nanoseconds _sharedFgActiveInterval{ 16'666'666 };
	bool _enabled = true;
	bool _hasPublished = false, _started = false, _prepared = false;
};

}
