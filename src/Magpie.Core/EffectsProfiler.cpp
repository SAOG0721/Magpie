#include "pch.h"
#include "EffectsProfiler.h"
#include "Logger.h"
#include "FrameTrace.h"

namespace Magpie {

void EffectsProfiler::Start(ID3D11Device* d3dDevice, uint32_t passCount, bool partial, uint32_t effectCount) noexcept {
	if (IsProfiling()) return;
	_enabled = true;
	_partial = partial;
	_requestedPassCount = passCount;
	_requestedEffectCount = effectCount;
	_contextSet = false;
	++_generation;
	{
		auto lock = _timingsLock.lock_exclusive();
		_externalEffectTimings.assign(effectCount, 0.0f);
		_externalEffectSubFrames.assign(effectCount, 1u);
		_externalEffectEstimated.assign(effectCount, 0u);
		_postPassTimings.clear();
		_postPassStart = 0;
		_opticalFlowTimeMs = 0.0f;
		_opticalFlowMethod = OpticalFlowMethod::None;
	}
	_history.Reset(ProfilerHistory::Clock::now());
	_PublishHistory(ProfilerHistory::Clock::now(), true);
	if (!passCount) {
		_Disable("Effects profiler: no passes", E_INVALIDARG);
		return;
	}
	for (QuerySlot& slot : _slots) {
		slot.passes.resize(passCount);
		slot.executed.resize(passCount);
		D3D11_QUERY_DESC desc{ .Query = D3D11_QUERY_TIMESTAMP_DISJOINT };
		HRESULT hr = d3dDevice->CreateQuery(&desc, slot.disjoint.put());
		if (FAILED(hr)) {
			_Disable("Effects profiler: create disjoint query", hr);
			return;
		}
		desc.Query = D3D11_QUERY_TIMESTAMP;
		hr = d3dDevice->CreateQuery(&desc, slot.start.put());
		if (FAILED(hr)) {
			_Disable("Effects profiler: create start query", hr);
			return;
		}
		for (auto& query : slot.passes) {
			hr = d3dDevice->CreateQuery(&desc, query.put());
			if (FAILED(hr)) {
				_Disable("Effects profiler: create pass query", hr);
				return;
			}
		}
	}
	_passCount = passCount;
	_PublishHistory(ProfilerHistory::Clock::now(), true);
	Logger::Get().Info(fmt::format("Effects profiler started: passes={} querySlots={}",
		passCount, _slots.size()));
}

void EffectsProfiler::Stop() noexcept {
	if (_passCount) Logger::Get().Info(fmt::format(
		"Effects profiler stopped: skippedSamples={} pending={}", _skippedSamples, _pendingCount));
	_ClearQueries();
	_enabled = false;
	_history = {};
	++_generation;
	auto lock = _timingsLock.lock_exclusive();
	_externalEffectTimings.clear();
	_externalEffectSubFrames.clear();
	_externalEffectEstimated.clear();
	_postPassTimings.clear();
	_postPassStart = 0;
	_opticalFlowTimeMs = 0.0f;
	_opticalFlowMethod = OpticalFlowMethod::None;
	_snapshot = {};
	_snapshot.generation = _generation;
}

void EffectsProfiler::_ClearQueries() noexcept {
	_slots = {};
	_passCount = _readSlot = _writeSlot = _pendingCount = _curPass = 0;
	_skippedSamples = 0;
	_recording = false;
}

bool EffectsProfiler::IsProfiling() const noexcept {
	return _enabled;
}

void EffectsProfiler::SetPassCount(ID3D11Device* d3dDevice, uint32_t passCount, bool partial, uint32_t effectCount) noexcept {
	if (!IsProfiling()) return;
	// Called between frames. Retire old queries rather than resize pending slots
	// whose timestamps still describe the previous effect chain.
	Stop();
	Start(d3dDevice, passCount, partial, effectCount);
}

void EffectsProfiler::OnFrame(ID3D11Device* device, uint64_t captureSequence, uint64_t resourceGeneration,
	bool isNewCaptureFrame) noexcept {
	if (!_enabled) return;
	if (_contextSet && (_captureSequence != captureSequence || _resourceGeneration != resourceGeneration))
		SetPassCount(device, _requestedPassCount, _partial, _requestedEffectCount);
	_contextSet = true;
	_captureSequence = captureSequence;
	_resourceGeneration = resourceGeneration;
	_frameTime = ProfilerHistory::Clock::now();
	// Reprocessing an old capture still has effect work, but is not a new input.
	if (isNewCaptureFrame) _history.Frame(_frameTime);
	else _history.Observe(_frameTime);
	_PublishHistory(_frameTime);
}

void EffectsProfiler::SetSuspended(ID3D11Device* device, bool suspended) noexcept {
	if (!_enabled || suspended == _history.Suspended()) return;
	if (!suspended) SetPassCount(device, _requestedPassCount, _partial, _requestedEffectCount);
	_history.Suspend(suspended, ProfilerHistory::Clock::now());
	_PublishHistory(ProfilerHistory::Clock::now(), true);
}

void EffectsProfiler::SetExternalEffectTiming(uint32_t effectIndex, float gpuMs, uint32_t subFrames, bool estimated) noexcept {
	if (!_enabled) return;
	if (!std::isfinite(gpuMs) || gpuMs < 0.0f) return;
	auto lock = _timingsLock.lock_exclusive();
	if (effectIndex >= _externalEffectTimings.size()) {
		const size_t nextSize = effectIndex + 1;
		_externalEffectTimings.resize(nextSize, 0.0f);
		_externalEffectSubFrames.resize(nextSize, 1u);
		_externalEffectEstimated.resize(nextSize, 0u);
	}
	_externalEffectTimings[effectIndex] = gpuMs;
	_externalEffectSubFrames[effectIndex] = std::max(1u, subFrames);
	_externalEffectEstimated[effectIndex] = estimated ? 1u : 0u;
}

void EffectsProfiler::SetOpticalFlowTiming(OpticalFlowMethod method, float gpuMs) noexcept {
	if (!_enabled) return;
	if (!std::isfinite(gpuMs) || gpuMs < 0.0f) return;
	auto lock = _timingsLock.lock_exclusive();
	_opticalFlowMethod = method;
	_opticalFlowTimeMs = gpuMs;
}

void EffectsProfiler::SetPostPassTimings(uint32_t startPassIndex, std::span<const float> passTimings) noexcept {
	if (!_enabled || passTimings.empty()) return;
	auto lock = _timingsLock.lock_exclusive();
	_postPassStart = startPassIndex;
	_postPassTimings.assign(passTimings.begin(), passTimings.end());
}

void EffectsProfiler::_PublishHistory(ProfilerHistory::Time now, bool force) noexcept {
	if (!force && now - _lastPublished < ProfilerHistory::BucketDuration) return;
	_lastPublished = now;
	auto lock = _timingsLock.lock_exclusive();
	_snapshot.history = _history;
	_snapshot.generation = _generation;
	_snapshot.partial = _partial;
	_snapshot.gpuAvailable = _passCount != 0;
}

void EffectsProfiler::OnBeginEffects(ID3D11DeviceContext* d3dDC) noexcept {
	QueryTimings(d3dDC);
	if (!_passCount) return;
	if (_pendingCount == _slots.size()) {
		FrameTrace::Mark(FrameTrace::Event::GpuSampleSkipped,
			static_cast<int64_t>(_skippedSamples + 1), _pendingCount);
		if (++_skippedSamples == 1) Logger::Get().Info(
			"Effects profiler query slots busy; skipping samples while effects continue");
		return;
	}
	QuerySlot& slot = _slots[_writeSlot];
	slot.frameTime = _frameTime;
	// Query completion may be polled while a different capture is current.
	// Retain the input identity and CPU submission point with the query itself.
	slot.traceFrame = FrameTrace::Frame();
	slot.traceTick = FrameTrace::Tick();
	d3dDC->Begin(slot.disjoint.get());
	d3dDC->End(slot.start.get());
	_recording = true;
	_curPass = 0;
}

void EffectsProfiler::OnEndPass(ID3D11DeviceContext* d3dDC, bool executed) noexcept {
	if (!_recording) return;
	QuerySlot& slot = _slots[_writeSlot];
	if (_curPass >= _passCount) {
		d3dDC->End(slot.disjoint.get());
		_Disable("Effects profiler: more passes than expected", E_UNEXPECTED);
		return;
	}
	slot.executed[_curPass] = executed;
	d3dDC->End(slot.passes[_curPass++].get());
}

void EffectsProfiler::OnEndEffects(ID3D11DeviceContext* d3dDC) noexcept {
	if (!_recording) return;
	QuerySlot& slot = _slots[_writeSlot];
	d3dDC->End(slot.disjoint.get());
	_recording = false;
	if (_curPass != _passCount) {
		FrameTrace::Record(FrameTrace::Event::GpuSampleInvalid, slot.traceTick, slot.traceTick,
			slot.traceFrame, 2, E_UNEXPECTED);
		_Disable("Effects profiler: fewer passes than expected", E_UNEXPECTED);
		return;
	}
	slot.submitted = std::chrono::steady_clock::now();
	++_pendingCount;
	_writeSlot = (_writeSlot + 1) % uint32_t(_slots.size());
	// Normal texture publication submits these commands. GetData never flushes
	// or waits; incomplete results remain in the slot for subsequent polls.
}

void EffectsProfiler::_Disable(const char* operation, HRESULT hr) noexcept {
	for (uint32_t n = 0; n < _pendingCount; ++n) {
		const QuerySlot& slot = _slots[(_readSlot + n) % uint32_t(_slots.size())];
		FrameTrace::Record(FrameTrace::Event::GpuSampleInvalid, slot.traceTick, slot.traceTick,
			slot.traceFrame, 2, hr);
	}
	if (_recording) {
		const QuerySlot& slot = _slots[_writeSlot];
		FrameTrace::Record(FrameTrace::Event::GpuSampleInvalid, slot.traceTick, slot.traceTick,
			slot.traceFrame, 2, hr);
	}
	Logger::Get().ComError(operation, hr);
	Logger::Get().Warn("Effects GPU timing disabled for this profiling session; effects continue");
	_ClearQueries();
	{
		auto lock = _timingsLock.lock_exclusive();
		_snapshot.passTimings.clear();
	}
	_PublishHistory(ProfilerHistory::Clock::now(), true);
}

bool EffectsProfiler::_ReadQuery(ID3D11DeviceContext* d3dDC, ID3D11Query* query,
	void* data, UINT size, std::chrono::steady_clock::time_point submitted) noexcept {
	if (_history.Suspended()) return false;
	const HRESULT hr = d3dDC->GetData(query, data, size, D3D11_ASYNC_GETDATA_DONOTFLUSH);
	if (hr == S_OK) return true;
	if (hr == S_FALSE) {
		if (std::chrono::steady_clock::now() - submitted >= 5s) {
			_Disable("Effects profiler: GPU query timeout", HRESULT_FROM_WIN32(ERROR_TIMEOUT));
		}
	} else {
		_Disable("Effects profiler: GetData failed", FAILED(hr) ? hr : E_UNEXPECTED);
	}
	return false;
}

void EffectsProfiler::QueryTimings(ID3D11DeviceContext* d3dDC) noexcept {
	// At most three samples per call. A single incomplete query returns at once.
	while (_pendingCount) {
		QuerySlot& slot = _slots[_readSlot];
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
		if (!_ReadQuery(d3dDC, slot.disjoint.get(), &disjoint, sizeof(disjoint), slot.submitted)) return;
		if (!disjoint.Disjoint) {
			if (!disjoint.Frequency) {
				_Disable("Effects profiler: zero timestamp frequency", E_UNEXPECTED);
				return;
			}
			uint64_t previous = 0;
			if (!_ReadQuery(d3dDC, slot.start.get(), &previous, sizeof(previous), slot.submitted)) return;
			SmallVector<float> timings;
			timings.resize(_passCount);
			const double toMs = 1000.0 / double(disjoint.Frequency);
			double total = 0;
			for (uint32_t i = 0; i < _passCount; ++i) {
				uint64_t timestamp = 0;
				if (!_ReadQuery(d3dDC, slot.passes[i].get(), &timestamp, sizeof(timestamp), slot.submitted)) return;
				if (timestamp < previous) {
					_Disable("Effects profiler: non-monotonic timestamp", E_UNEXPECTED);
					return;
				}
				timings[i] = slot.executed[i] ? float(double(timestamp - previous) * toMs) : 0.0f;
				total += timings[i];
				previous = timestamp;
			}
			// Fold post-VFG D3D11 passes, external FG GPU timings, and optical flow GPU time into total.
			SmallVector<float> extTimings;
			SmallVector<uint32_t> extSubFrames;
			SmallVector<uint8_t> extEstimated;
			float flowMs = 0.0f;
			OpticalFlowMethod flowMethod = OpticalFlowMethod::None;
			{
				auto lock = _timingsLock.lock_shared();
				if (!_postPassTimings.empty() && _postPassStart < _passCount) {
					const uint32_t count = std::min<uint32_t>(
						static_cast<uint32_t>(_postPassTimings.size()), _passCount - _postPassStart);
					for (uint32_t k = 0; k < count; ++k) {
						if (timings[_postPassStart + k] <= 1e-3f && _postPassTimings[k] > 0.0f) {
							timings[_postPassStart + k] = _postPassTimings[k];
							total += _postPassTimings[k];
						}
					}
				}
				extTimings = _externalEffectTimings;
				extSubFrames = _externalEffectSubFrames;
				extEstimated = _externalEffectEstimated;
				flowMs = _opticalFlowTimeMs;
				flowMethod = _opticalFlowMethod;
			}
			for (float ext : extTimings) {
				if (ext > 0.0f) total += ext;
			}
			if (flowMs > 0.0f) total += flowMs;
			_history.Effects(slot.frameTime, total);
			// GPU elapsed values are payloads on CPU submission markers. Their
			// clocks have no calibrated mapping onto the CPU execution timeline.
			FrameTrace::Record(FrameTrace::Event::GpuEffectsSample, slot.traceTick, slot.traceTick,
				slot.traceFrame, static_cast<int64_t>(total * 1'000'000.0), _partial);
			for (uint32_t i = 0; i < _passCount; ++i) {
				FrameTrace::Record(FrameTrace::Event::GpuPassSample, slot.traceTick, slot.traceTick,
					slot.traceFrame, i, static_cast<int64_t>(double(timings[i]) * 1'000'000.0));
			}
			_PublishHistory(ProfilerHistory::Clock::now());
			// All GPU queries and aggregation are outside the frontend lock.
			auto lock = _timingsLock.lock_exclusive();
			_snapshot.passTimings = std::move(timings);
			_snapshot.externalEffectTimings = std::move(extTimings);
			_snapshot.externalEffectSubFrames = std::move(extSubFrames);
			_snapshot.externalEffectEstimated = std::move(extEstimated);
			_snapshot.opticalFlowTimeMs = flowMs;
			_snapshot.opticalFlowMethod = flowMethod;
			_snapshot.sampleTime = slot.frameTime;
		} else {
			FrameTrace::Record(FrameTrace::Event::GpuSampleInvalid, slot.traceTick, slot.traceTick,
				slot.traceFrame, 1);
		}
		// Completed disjoint samples are invalid but their slots can be reused.
		--_pendingCount;
		_readSlot = (_readSlot + 1) % uint32_t(_slots.size());
	}
}

void EffectsProfiler::Poll(ID3D11DeviceContext* d3dDC) noexcept {
	if (!_enabled) return;
	QueryTimings(d3dDC);
	const auto now = ProfilerHistory::Clock::now();
	_history.Observe(now);
	_PublishHistory(now);
}

EffectsProfilerSnapshot EffectsProfiler::GetSnapshot() noexcept {
	auto lock = _timingsLock.lock_exclusive();
	EffectsProfilerSnapshot result;
	result.passTimings = std::move(_snapshot.passTimings);
	_snapshot.passTimings.clear();
	result.externalEffectTimings = _snapshot.externalEffectTimings.empty() ? _externalEffectTimings : _snapshot.externalEffectTimings;
	result.externalEffectSubFrames = _snapshot.externalEffectSubFrames.empty() ? _externalEffectSubFrames : _snapshot.externalEffectSubFrames;
	result.externalEffectEstimated = _snapshot.externalEffectEstimated.empty() ? _externalEffectEstimated : _snapshot.externalEffectEstimated;
	result.opticalFlowTimeMs = _snapshot.opticalFlowTimeMs > 0.0f ? _snapshot.opticalFlowTimeMs : _opticalFlowTimeMs;
	result.opticalFlowMethod = _snapshot.opticalFlowMethod != OpticalFlowMethod::None ? _snapshot.opticalFlowMethod : _opticalFlowMethod;
	result.history = _snapshot.history;
	result.sampleTime = _snapshot.sampleTime;
	result.generation = _snapshot.generation;
	result.gpuAvailable = _snapshot.gpuAvailable;
	result.partial = _snapshot.partial;
	return result;
}

}
