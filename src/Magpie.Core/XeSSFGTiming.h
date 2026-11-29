#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>

namespace Magpie {
struct XeSSFGSourceSample {
    // sequence identifies a capture session, not an individual frame. It stays
    // constant until capture is interrupted; frameId advances within a session.
    uint64_t frameId = 0, sequence = 0, generation = 0;
    int64_t timestamp100ns = 0;
};
class XeSSFGTiming {
public:
    struct Estimate { double sourceMs = 0, submitMs = 0, fedMs = 0; bool reset = false, captured = false; };
    Estimate Submit(XeSSFGSourceSample current, double nowMs, double previousExtraWaitMs, double minPeriodMs = 0.0) noexcept {
        Estimate result;
        result.submitMs = _lastSubmit > 0 ? nowMs - _lastSubmit : 0;
        result.reset = !_previous.frameId || current.generation != _previous.generation ||
            current.sequence != _previous.sequence || current.frameId <= _previous.frameId ||
            result.submitMs >= 500 || result.submitMs < 0 ||
            (current.timestamp100ns > 0 && _previous.timestamp100ns > 0 &&
                current.timestamp100ns <= _previous.timestamp100ns);
        if (result.reset) _count = _position = 0;
        if (!result.reset && current.timestamp100ns > 0 && _previous.timestamp100ns > 0) {
            result.sourceMs = static_cast<double>(current.timestamp100ns - _previous.timestamp100ns) / 10000.0;
            // Reject known skipped submissions. Consecutive accepted frame IDs
            // do NOT prove consecutive produced frames: WGC can drain its pool
            // and keep only the newest. This measures accepted capture cadence,
            // not a backpressure-free game-frame render time.
            result.captured = current.frameId == _previous.frameId + 1 &&
                result.sourceMs >= 0.125 && result.sourceMs < 500;
        }
        // Only our measured extra waits inside the previous synchronous Present
        // belong wholly to this submit-to-submit interval. When the previous
        // synchronous Present blocked inside our own pacing wait, WGC capture
        // was also paused behind _frameSyncUsesSharedSlot and may have drained
        // intermediate game frames, so sourceMs is no longer backpressure-free.
        // Cap captured samples at the unwaited submit interval to break upward
        // pacing latches while preserving clean sourceMs when Present is async.
        const double unwaitedMs = result.submitMs -
            std::clamp(previousExtraWaitMs, 0.0, std::max(0.0, result.submitMs));
        const bool backpressured = previousExtraWaitMs >= 0.5;
        const double sample = result.captured
            ? (backpressured ? std::min(result.sourceMs, unwaitedMs) : result.sourceMs)
            : unwaitedMs;
        if (!result.reset && std::isfinite(sample) && sample >= 0.125 && sample < 500) {
            _samples[_position] = sample;
            _position = (_position + 1) % _samples.size();
            _count = std::min(_count + 1, _samples.size());
        }
        auto sorted = _samples;
        std::sort(sorted.begin(), sorted.begin() + _count);
        // During bootstrap use the shortest of the first two observations, so
        // one slow startup interval does not dominate. From three observations
        // onward use a symmetric trimmed mean so bimodal non-divisor cadences
        // (e.g. 40 FPS @ 60/120 Hz) converge to their true mean period while
        // rejecting transient spikes.
        if (_count == 0) {
            result.fedMs = 0;
        } else if (_count < 3) {
            result.fedMs = sorted[0];
        } else {
            const size_t trim = _count >= 8 ? 2 : 1;
            double sum = 0.0;
            for (size_t i = trim; i < _count - trim; ++i) sum += sorted[i];
            result.fedMs = sum / static_cast<double>(_count - 2 * trim);
        }
        if (result.fedMs > 0.0 && std::isfinite(minPeriodMs) && minPeriodMs > 0.0 && minPeriodMs < 500.0) {
            result.fedMs = std::max(result.fedMs, minPeriodMs);
        }
        _previous = current;
        _lastSubmit = nowMs;
        return result;
    }
    void Reset() noexcept { *this = {}; }
private:
    XeSSFGSourceSample _previous{};
    double _lastSubmit = 0;
    std::array<double, 12> _samples{};
    size_t _position = 0, _count = 0;
};
}
