#pragma once
#include "SmallVector.h"
#include "ProfilerHistory.h"
#include "FrameGuidanceTypes.h"
#include <array>
#include <chrono>
#include <span>

namespace Magpie {

class DeviceResources;

struct EffectsProfilerSnapshot {
	SmallVector<float> passTimings;
	SmallVector<float> externalEffectTimings;
	SmallVector<uint32_t> externalEffectSubFrames;
	SmallVector<uint8_t> externalEffectEstimated;
	float opticalFlowTimeMs = 0.0f;
	OpticalFlowMethod opticalFlowMethod = OpticalFlowMethod::None;
	ProfilerHistory history;
	ProfilerHistory::Time sampleTime{};
	uint64_t generation = 0;
	bool gpuAvailable = false;
	bool partial = false;
};

class EffectsProfiler {
public:
	EffectsProfiler() = default;

	EffectsProfiler(const EffectsProfiler&) = delete;
	EffectsProfiler(EffectsProfiler&&) = delete;

	void Start(ID3D11Device* d3dDevice, uint32_t passCount, bool partial = false, uint32_t effectCount = 0) noexcept;

	void Stop() noexcept;

	bool IsProfiling() const noexcept;

	void SetPassCount(ID3D11Device* d3dDevice, uint32_t passCount, bool partial = false, uint32_t effectCount = 0) noexcept;
	void OnFrame(ID3D11Device* device, uint64_t captureSequence, uint64_t resourceGeneration,
		bool isNewCaptureFrame) noexcept;
	void SetSuspended(ID3D11Device* device, bool suspended) noexcept;

	void SetExternalEffectTiming(uint32_t effectIndex, float gpuMs, uint32_t subFrames = 1, bool estimated = false) noexcept;
	void SetOpticalFlowTiming(OpticalFlowMethod method, float gpuMs) noexcept;
	void SetPostPassTimings(uint32_t startPassIndex, std::span<const float> passTimings) noexcept;

	void OnBeginEffects(ID3D11DeviceContext* d3dDC) noexcept;

	void OnEndPass(ID3D11DeviceContext* d3dDC, bool executed = true) noexcept;

	void OnEndEffects(ID3D11DeviceContext* d3dDC) noexcept;

	void QueryTimings(ID3D11DeviceContext* d3dDC) noexcept;
	void Poll(ID3D11DeviceContext* d3dDC) noexcept;

	// 从前端线程调用
	EffectsProfilerSnapshot GetSnapshot() noexcept;

private:
	struct QuerySlot {
		winrt::com_ptr<ID3D11Query> disjoint;
		winrt::com_ptr<ID3D11Query> start;
		std::vector<winrt::com_ptr<ID3D11Query>> passes;
		std::vector<uint8_t> executed;
		std::chrono::steady_clock::time_point submitted{};
		ProfilerHistory::Time frameTime{};
		uint64_t traceFrame = 0;
		int64_t traceTick = 0;
	};
	void _Disable(const char* operation, HRESULT hr) noexcept;
	bool _ReadQuery(ID3D11DeviceContext* d3dDC, ID3D11Query* query,
		void* data, UINT size, std::chrono::steady_clock::time_point submitted) noexcept;

	void _PublishHistory(ProfilerHistory::Time now, bool force = false) noexcept;
	void _ClearQueries() noexcept;
	EffectsProfilerSnapshot _snapshot;
	wil::srwlock _timingsLock;
	ProfilerHistory _history;
	ProfilerHistory::Time _frameTime{}, _lastPublished{};
	uint64_t _generation = 0, _captureSequence = 0, _resourceGeneration = 0;
	uint32_t _requestedPassCount = 0;
	uint32_t _requestedEffectCount = 0;
	bool _enabled = false, _partial = false, _contextSet = false;

	SmallVector<float> _externalEffectTimings;
	SmallVector<uint32_t> _externalEffectSubFrames;
	SmallVector<uint8_t> _externalEffectEstimated;
	SmallVector<float> _postPassTimings;
	uint32_t _postPassStart = 0;
	float _opticalFlowTimeMs = 0.0f;
	OpticalFlowMethod _opticalFlowMethod = OpticalFlowMethod::None;

	// Backend-owned FIFO. Busy slots skip samples instead of blocking rendering.
	std::array<QuerySlot, 3> _slots;
	uint32_t _passCount = 0;
	uint32_t _readSlot = 0;
	uint32_t _writeSlot = 0;
	uint32_t _pendingCount = 0;
	uint64_t _skippedSamples = 0;
	bool _recording = false;
	uint32_t _curPass = 0;
};

}
