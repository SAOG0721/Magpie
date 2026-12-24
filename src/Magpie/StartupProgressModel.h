#pragma once
#include "StartupProgress.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace Magpie {

struct StartupEffectPlanInput {
	std::string_view name;
	bool usesAmdOpticalFlow = false;
	bool usesNvidiaOpticalFlow = false;
};

inline float StartupStageWeight(StartupStage stage) noexcept {
	switch (stage) {
	case StartupStage::ParameterRestart: return 8.0f;
	case StartupStage::SwitchEffectGroup: return 10.0f;
	case StartupStage::SwitchRollback: return 10.0f;
	case StartupStage::ToggleWindowedMode: return 8.0f;
	case StartupStage::SourceReposition: return 8.0f;
	case StartupStage::GraphicsInit: return 6.0f;
	case StartupStage::XeSSFG: return 22.0f;
	case StartupStage::FSR3FG: return 20.0f;
	case StartupStage::NvidiaRuntime: return 8.0f;
	case StartupStage::CaptureInit: return 5.0f;
	case StartupStage::ShaderCompile: return 14.0f;
	case StartupStage::DLSSNR: return 38.0f;
	case StartupStage::DLSSSR: return 24.0f;
	case StartupStage::XeSSSR: return 26.0f;
	case StartupStage::FSRUpscaler: return 12.0f;
	case StartupStage::FSR4Upscaler: return 22.0f;
	case StartupStage::NvidiaVfx: return 28.0f;
	case StartupStage::DLSSFG: return 24.0f;
	case StartupStage::NvidiaVfxFG: return 28.0f;
	case StartupStage::FrayxelFG: return 16.0f;
	case StartupStage::AmdOpticalFlow: return 10.0f;
	case StartupStage::NvidiaOpticalFlow: return 10.0f;
	case StartupStage::OverlayFonts: return 6.0f;
	case StartupStage::FirstFrameWarmup: return 12.0f;
	default: return 0.0f;
	}
}

inline uint32_t StartupStageMessageCount(StartupStage stage) noexcept {
	switch (stage) {
	case StartupStage::ParameterRestart: return 4;
	case StartupStage::SwitchEffectGroup: return 4;
	case StartupStage::SwitchRollback: return 3;
	case StartupStage::ToggleWindowedMode: return 3;
	case StartupStage::SourceReposition: return 3;
	case StartupStage::GraphicsInit: return 4;
	case StartupStage::XeSSFG: return 4;
	case StartupStage::FSR3FG: return 4;
	case StartupStage::NvidiaRuntime: return 3;
	case StartupStage::CaptureInit: return 3;
	case StartupStage::ShaderCompile: return 5;
	case StartupStage::DLSSNR: return 6;
	case StartupStage::DLSSSR: return 5;
	case StartupStage::XeSSSR: return 4;
	case StartupStage::FSRUpscaler: return 3;
	case StartupStage::FSR4Upscaler: return 4;
	case StartupStage::NvidiaVfx: return 5;
	case StartupStage::DLSSFG: return 4;
	case StartupStage::NvidiaVfxFG: return 4;
	case StartupStage::FrayxelFG: return 4;
	case StartupStage::AmdOpticalFlow: return 3;
	case StartupStage::NvidiaOpticalFlow: return 3;
	case StartupStage::OverlayFonts: return 3;
	case StartupStage::FirstFrameWarmup: return 4;
	default: return 1;
	}
}

inline const wchar_t* StartupStageKeyPrefix(StartupStage stage) noexcept {
	switch (stage) {
	case StartupStage::ParameterRestart: return L"Loading_ParameterRestart";
	case StartupStage::SwitchEffectGroup: return L"Loading_SwitchEffectGroup";
	case StartupStage::SwitchRollback: return L"Loading_SwitchRollback";
	case StartupStage::ToggleWindowedMode: return L"Loading_ToggleWindowedMode";
	case StartupStage::SourceReposition: return L"Loading_SourceReposition";
	case StartupStage::GraphicsInit: return L"Loading_GraphicsInit";
	case StartupStage::XeSSFG: return L"Loading_XeSSFG";
	case StartupStage::FSR3FG: return L"Loading_FSR3FG";
	case StartupStage::NvidiaRuntime: return L"Loading_NvidiaRuntime";
	case StartupStage::CaptureInit: return L"Loading_CaptureInit";
	case StartupStage::ShaderCompile: return L"Loading_ShaderCompile";
	case StartupStage::DLSSNR: return L"Loading_DLSSNR";
	case StartupStage::DLSSSR: return L"Loading_DLSSSR";
	case StartupStage::XeSSSR: return L"Loading_XeSSSR";
	case StartupStage::FSRUpscaler: return L"Loading_FSRUpscaler";
	case StartupStage::FSR4Upscaler: return L"Loading_FSR4Upscaler";
	case StartupStage::NvidiaVfx: return L"Loading_NvidiaVfx";
	case StartupStage::DLSSFG: return L"Loading_DLSSFG";
	case StartupStage::NvidiaVfxFG: return L"Loading_NvidiaVfxFG";
	case StartupStage::FrayxelFG: return L"Loading_FrayxelFG";
	case StartupStage::AmdOpticalFlow: return L"Loading_AmdOpticalFlow";
	case StartupStage::NvidiaOpticalFlow: return L"Loading_NvidiaOpticalFlow";
	case StartupStage::OverlayFonts: return L"Loading_OverlayFonts";
	case StartupStage::FirstFrameWarmup: return L"Loading_FirstFrameWarmup";
	default: return L"Loading_GraphicsInit";
	}
}

inline std::wstring StartupStageResourceKey(StartupStage stage, uint32_t msgIndex) {
	const uint32_t count = StartupStageMessageCount(stage);
	const uint32_t idx = count > 0 ? (msgIndex % count) : 0;
	std::wstring key(StartupStageKeyPrefix(stage));
	key.push_back(L'_');
	key += std::to_wstring(idx);
	return key;
}

inline constexpr uint32_t STARTUP_FALLBACK_MESSAGE_COUNT = 3;

inline std::wstring StartupFallbackResourceKey(StartupStage stage, uint32_t msgIndex) {
	const uint32_t idx = msgIndex % STARTUP_FALLBACK_MESSAGE_COUNT;
	if (stage == StartupStage::SwitchEffectGroup) {
		return L"Loading_SwitchEffectGroupFallback_" + std::to_wstring(idx);
	}
	if (stage == StartupStage::SwitchRollback) {
		return L"Loading_SwitchRollbackFallback_" + std::to_wstring(idx);
	}
	return StartupStageResourceKey(stage, msgIndex);
}

inline bool IsXeSSFrameGenerationEffectName(std::string_view name) noexcept {
	return name == "XeSSFG\\XeSS_FrameGeneration" ||
		name == "XeSSFG\\XeSS_FrameGeneration_x2_ZeroMV" ||
		name == "XeSSFG\\XeSS_MultiFrameGeneration_ZeroMV";
}

inline bool IsFSR3FrameGenerationEffectName(std::string_view name) noexcept {
	return name == "FSR3FG\\FSR3_FrameGeneration";
}

inline bool IsDLSSFrameGenerationEffectName(std::string_view name) noexcept {
	return name == "DLSSFG\\DLSS_FrameGeneration";
}

inline bool IsNvidiaVfxFrameGenerationEffectName(std::string_view name) noexcept {
	return name == "NvidiaVFX\\VFG";
}

inline bool IsFrayxelFrameGenerationEffectName(std::string_view name) noexcept {
	return name == "FrayxelFG\\Frayxel_FrameGeneration";
}

inline StartupStage StartupReasonOpeningStage(StartupReason reason) noexcept {
	switch (reason) {
	case StartupReason::ParameterRestart: return StartupStage::ParameterRestart;
	case StartupReason::SwitchEffectGroup: return StartupStage::SwitchEffectGroup;
	case StartupReason::SwitchRollback: return StartupStage::SwitchRollback;
	case StartupReason::ToggleWindowedMode: return StartupStage::ToggleWindowedMode;
	case StartupReason::SourceReposition: return StartupStage::SourceReposition;
	default: return StartupStage::COUNT;
	}
}

struct StartupStageSpan {
	StartupStage stage = StartupStage::GraphicsInit;
	float start = 0.0f;
	float end = 0.0f;
};

struct StartupProgressPlan {
	static constexpr float MAX_PRE_COMPLETE_PROGRESS = 0.98f;

	std::vector<StartupStageSpan> spans;

	static StartupProgressPlan Build(
		std::span<const StartupEffectPlanInput> effects,
		StartupReason reason = StartupReason::InitialStart
	) {
		std::vector<StartupStage> stages;
		stages.reserve(effects.size() + 9);
		if (const StartupStage opening = StartupReasonOpeningStage(reason);
			opening != StartupStage::COUNT) {
			stages.push_back(opening);
		}
		stages.push_back(StartupStage::GraphicsInit);

		bool hasXeSSFG = false;
		bool hasFSR3FG = false;
		bool hasNvidiaRuntime = false;
		bool hasDLSSFG = false;
		bool hasNvidiaVfxFG = false;
		bool hasFrayxelFG = false;
		bool hasAmdOF = false;
		bool hasNvidiaOF = false;
		std::vector<StartupStage> nativeStages;

		for (const auto& ef : effects) {
			if (IsXeSSFrameGenerationEffectName(ef.name)) hasXeSSFG = true;
			if (IsFSR3FrameGenerationEffectName(ef.name)) hasFSR3FG = true;
			if (IsDLSSFrameGenerationEffectName(ef.name)) hasDLSSFG = true;
			if (IsNvidiaVfxFrameGenerationEffectName(ef.name)) hasNvidiaVfxFG = true;
			if (IsFrayxelFrameGenerationEffectName(ef.name)) hasFrayxelFG = true;
			if (EffectRequiresNvidiaRuntimeStartup(ef.name)) hasNvidiaRuntime = true;
			if (ef.usesAmdOpticalFlow) hasAmdOF = true;
			if (ef.usesNvidiaOpticalFlow) hasNvidiaOF = true;
			if (const StartupStage native = ClassifyNativeEffectStartupStage(ef.name);
				native != StartupStage::COUNT) {
				nativeStages.push_back(native);
			}
		}

		if (hasFSR3FG) stages.push_back(StartupStage::FSR3FG);
		if (hasXeSSFG) stages.push_back(StartupStage::XeSSFG);
		if (hasNvidiaRuntime) stages.push_back(StartupStage::NvidiaRuntime);
		stages.push_back(StartupStage::CaptureInit);
		if (!effects.empty()) stages.push_back(StartupStage::ShaderCompile);
		for (StartupStage native : nativeStages) {
			stages.push_back(native);
		}
		if (hasDLSSFG) stages.push_back(StartupStage::DLSSFG);
		if (hasNvidiaVfxFG) stages.push_back(StartupStage::NvidiaVfxFG);
		if (hasFrayxelFG) stages.push_back(StartupStage::FrayxelFG);
		if (hasNvidiaOF) {
			stages.push_back(StartupStage::NvidiaOpticalFlow);
		} else if (hasAmdOF) {
			stages.push_back(StartupStage::AmdOpticalFlow);
		}
		stages.push_back(StartupStage::FirstFrameWarmup);

		float totalWeight = 0.0f;
		for (StartupStage stage : stages) {
			totalWeight += StartupStageWeight(stage);
		}
		if (totalWeight <= 0.0f) {
			totalWeight = 1.0f;
		}

		StartupProgressPlan plan;
		plan.spans.reserve(stages.size());
		float cursor = 0.0f;
		for (size_t i = 0; i < stages.size(); ++i) {
			const float w = StartupStageWeight(stages[i]) / totalWeight * MAX_PRE_COMPLETE_PROGRESS;
			const float next = (i + 1 == stages.size()) ? MAX_PRE_COMPLETE_PROGRESS : (cursor + w);
			plan.spans.push_back(StartupStageSpan{ stages[i], cursor, next });
			cursor = next;
		}
		return plan;
	}
};

class StartupProgressController {
public:
	static constexpr float FADE_IN_SEC = 0.11f;
	static constexpr float COMPLETE_ZIP_SEC = 0.09f;
	static constexpr float COMPLETE_HOLD_SEC = 0.04f;
	static constexpr float FADE_OUT_SEC = 0.14f;
	static constexpr float MESSAGE_ROTATE_SEC = 1.65f;
	static constexpr float MESSAGE_FADE_SEC = 0.22f;
	static constexpr float SHIMMER_PERIOD_SEC = 1.50f;
	static constexpr float CREEP_TAU_SEC = 2.20f;
	static constexpr float CREEP_MAX_FRACTION = 0.90f;

	void Begin(uint64_t sessionId, StartupProgressPlan plan, uint64_t randomSeed = 0) noexcept {
		_sessionId = sessionId;
		_rngState = randomSeed != 0 ? randomSeed : (sessionId ^ 0xA0761D6478BD642FULL);
		if (_rngState == 0) {
			_rngState = 1;
		}
		_plan = std::move(plan);
		if (_plan.spans.empty()) {
			_plan = StartupProgressPlan::Build({});
		}
		_active = true;
		_finished = false;
		_completing = false;
		_completeElapsedSec = 0.0f;
		_fadeInElapsedSec = 0.0f;
		_cardOpacity = 0.0f;
		_cardOffsetYDip = 4.0f;
		_shimmerPhase = 0.0f;

		_spanCursor = 0;
		_currentStage = _plan.spans[0].stage;
		_stageStart = _plan.spans[0].start;
		_stageEnd = _plan.spans[0].end;
		_targetFloor = _stageStart;
		_displayedProgress = std::max(0.02f, _stageStart);
		_stageElapsedSec = 0.0f;

		_step = 0;
		_total = 0;
		_messageIndex = _PickInitialMessageIndex(_currentStage);
		_messageElapsedSec = 0.0f;
		_hasPreviousMessage = false;
		_previousStage = _currentStage;
		_previousMessageIndex = _messageIndex;
		_previousStep = 0;
		_previousTotal = 0;
		_messageFadeProgress = 1.0f;
	}

	bool OnEvent(const StartupProgressEvent& ev) noexcept {
		if (!_active || _finished || ev.sessionId != _sessionId) {
			return false;
		}
		if (ev.stage == StartupStage::Cancelled) {
			_active = false;
			_finished = true;
			_completing = false;
			_cardOpacity = 0.0f;
			return true;
		}
		if (ev.stage == StartupStage::Completed) {
			if (!_completing) {
				_completing = true;
				_completeElapsedSec = 0.0f;
				_completeStartProgress = _displayedProgress;
				_targetFloor = 1.0f;
			}
			return true;
		}
		if (_completing) {
			return false;
		}

		// Same-stage sub-progress update (e.g. ShaderCompile compiledCount / effectCount)
		if (ev.stage == _currentStage && ev.stage == StartupStage::ShaderCompile) {
			_step = ev.step;
			_total = ev.total;
			if (ev.total > 0) {
				const float frac = std::clamp(float(ev.step) / float(ev.total), 0.0f, 1.0f);
				const float subTarget = _stageStart + (_stageEnd - _stageStart) * frac;
				_targetFloor = std::max(_targetFloor, subTarget);
			}
			return true;
		}

		// Find matching span at or ahead of current cursor
		size_t matchedIdx = _plan.spans.size();
		for (size_t i = _spanCursor; i < _plan.spans.size(); ++i) {
			if (_plan.spans[i].stage == ev.stage) {
				matchedIdx = i;
				break;
			}
		}

		if (matchedIdx < _plan.spans.size()) {
			_spanCursor = matchedIdx + 1;
			_stageStart = std::max(_targetFloor, _plan.spans[matchedIdx].start);
			_stageEnd = std::max(_stageStart, _plan.spans[matchedIdx].end);
			_targetFloor = _stageStart;
		} else {
			// Dynamic unscheduled stage (e.g. cold OverlayFonts): keep monotonic progress
			_stageStart = std::max(_targetFloor, _displayedProgress);
			_stageEnd = std::min(StartupProgressPlan::MAX_PRE_COMPLETE_PROGRESS,
				std::max(_stageStart, _stageStart + 0.05f));
			_targetFloor = _stageStart;
		}

		if (ev.stage != _currentStage || ev.step != _step || ev.total != _total) {
			const uint32_t nextIdx = (ev.stage != _currentStage) ? _PickInitialMessageIndex(ev.stage) : _messageIndex;
			_TriggerMessageTransition(ev.stage, nextIdx, ev.step, ev.total);
		}
		_stageElapsedSec = 0.0f;
		if (ev.stage == StartupStage::ShaderCompile && ev.total > 0) {
			const float frac = std::clamp(float(ev.step) / float(ev.total), 0.0f, 1.0f);
			_targetFloor = std::max(_targetFloor, _stageStart + (_stageEnd - _stageStart) * frac);
		}
		return true;
	}

	void Tick(float dtSec) noexcept {
		if (!_active || _finished) {
			return;
		}
		dtSec = std::clamp(dtSec, 0.0f, 0.1f);

		_shimmerPhase = std::fmod(_shimmerPhase + dtSec / SHIMMER_PERIOD_SEC, 1.0f);

		if (_messageFadeProgress < 1.0f) {
			_messageFadeProgress = std::min(1.0f, _messageFadeProgress + dtSec / MESSAGE_FADE_SEC);
			if (_messageFadeProgress >= 1.0f) {
				_hasPreviousMessage = false;
			}
		}

		if (_completing) {
			_completeElapsedSec += dtSec;
			if (_completeElapsedSec <= COMPLETE_ZIP_SEC) {
				const float t = std::clamp(_completeElapsedSec / COMPLETE_ZIP_SEC, 0.0f, 1.0f);
				const float eased = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
				_displayedProgress = _completeStartProgress + (1.0f - _completeStartProgress) * eased;
				_cardOpacity = 1.0f;
				_cardOffsetYDip = 0.0f;
			} else if (_completeElapsedSec <= COMPLETE_ZIP_SEC + COMPLETE_HOLD_SEC) {
				_displayedProgress = 1.0f;
				_cardOpacity = 1.0f;
				_cardOffsetYDip = 0.0f;
			} else {
				_displayedProgress = 1.0f;
				const float fadeT = std::clamp(
					(_completeElapsedSec - COMPLETE_ZIP_SEC - COMPLETE_HOLD_SEC) / FADE_OUT_SEC,
					0.0f, 1.0f);
				_cardOpacity = 1.0f - fadeT * fadeT;
				_cardOffsetYDip = 3.0f * fadeT;
				if (fadeT >= 1.0f) {
					_active = false;
					_finished = true;
					_cardOpacity = 0.0f;
				}
			}
			return;
		}

		if (_fadeInElapsedSec < FADE_IN_SEC) {
			_fadeInElapsedSec = std::min(FADE_IN_SEC, _fadeInElapsedSec + dtSec);
			const float t = _fadeInElapsedSec / FADE_IN_SEC;
			const float eased = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
			_cardOpacity = eased;
			_cardOffsetYDip = 4.0f * (1.0f - eased);
		} else {
			_cardOpacity = 1.0f;
			_cardOffsetYDip = 0.0f;
		}

		_stageElapsedSec += dtSec;
		const float spanLen = std::max(0.0f, _stageEnd - _stageStart);
		const float creepTarget = _stageStart + spanLen * CREEP_MAX_FRACTION * (1.0f - std::exp(-_stageElapsedSec / CREEP_TAU_SEC));
		const float goal = std::clamp(std::max(_targetFloor, creepTarget), 0.0f, StartupProgressPlan::MAX_PRE_COMPLETE_PROGRESS);
		if (goal > _displayedProgress) {
			const float alpha = 1.0f - std::exp(-dtSec * 10.0f);
			_displayedProgress = std::min(goal, _displayedProgress + (goal - _displayedProgress) * alpha);
		}

		const uint32_t msgCount = StartupStageMessageCount(_currentStage);
		if (msgCount > 1) {
			_messageElapsedSec += dtSec;
			if (_messageElapsedSec >= MESSAGE_ROTATE_SEC) {
				_messageElapsedSec -= MESSAGE_ROTATE_SEC;
				const uint32_t nextIdx = _PickRotatedMessageIndex(_currentStage, _messageIndex);
				_TriggerMessageTransition(_currentStage, nextIdx, _step, _total);
			}
		}
	}

	uint64_t SessionId() const noexcept { return _sessionId; }
	bool IsActive() const noexcept { return _active; }
	bool IsFinished() const noexcept { return _finished; }
	bool IsCompleting() const noexcept { return _completing; }
	StartupStage CurrentStage() const noexcept { return _currentStage; }
	StartupStage PreviousStage() const noexcept { return _previousStage; }
	uint32_t MessageIndex() const noexcept { return _messageIndex; }
	uint32_t PreviousMessageIndex() const noexcept { return _previousMessageIndex; }
	uint32_t Step() const noexcept { return _step; }
	uint32_t Total() const noexcept { return _total; }
	uint32_t PreviousStep() const noexcept { return _previousStep; }
	uint32_t PreviousTotal() const noexcept { return _previousTotal; }
	float DisplayedProgress() const noexcept { return _displayedProgress; }
	float CardOpacity() const noexcept { return _cardOpacity; }
	float CardOffsetYDip() const noexcept { return _cardOffsetYDip; }
	float MessageFadeProgress() const noexcept { return _messageFadeProgress; }
	bool HasPreviousMessage() const noexcept { return _hasPreviousMessage; }
	float ShimmerPhase() const noexcept { return _shimmerPhase; }

private:
	uint64_t _NextRandomUint64() noexcept {
		uint64_t z = (_rngState += 0x9E3779B97F4A7C15ULL);
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31);
	}

	uint32_t _PickInitialMessageIndex(StartupStage stage) noexcept {
		const uint32_t count = StartupStageMessageCount(stage);
		return count > 1 ? static_cast<uint32_t>(_NextRandomUint64() % count) : 0u;
	}

	uint32_t _PickRotatedMessageIndex(StartupStage stage, uint32_t currentIdx) noexcept {
		const uint32_t count = StartupStageMessageCount(stage);
		if (count <= 1) {
			return 0u;
		}
		const uint32_t offset = 1u + static_cast<uint32_t>(_NextRandomUint64() % (count - 1u));
		return (currentIdx + offset) % count;
	}

	void _TriggerMessageTransition(StartupStage nextStage, uint32_t nextMsgIndex, uint32_t nextStep, uint32_t nextTotal) noexcept {
		_previousStage = _currentStage;
		_previousMessageIndex = _messageIndex;
		_previousStep = _step;
		_previousTotal = _total;
		_hasPreviousMessage = true;
		_messageFadeProgress = 0.0f;

		_currentStage = nextStage;
		_messageIndex = nextMsgIndex;
		_step = nextStep;
		_total = nextTotal;
		_messageElapsedSec = 0.0f;
	}

	uint64_t _sessionId = 0;
	uint64_t _rngState = 0x9E3779B97F4A7C15ULL;
	StartupProgressPlan _plan;
	size_t _spanCursor = 0;

	bool _active = false;
	bool _finished = true;
	bool _completing = false;

	StartupStage _currentStage = StartupStage::GraphicsInit;
	StartupStage _previousStage = StartupStage::GraphicsInit;
	uint32_t _messageIndex = 0;
	uint32_t _previousMessageIndex = 0;
	uint32_t _step = 0;
	uint32_t _total = 0;
	uint32_t _previousStep = 0;
	uint32_t _previousTotal = 0;
	bool _hasPreviousMessage = false;
	float _messageFadeProgress = 1.0f;

	float _stageStart = 0.0f;
	float _stageEnd = 0.1f;
	float _targetFloor = 0.0f;
	float _displayedProgress = 0.0f;
	float _completeStartProgress = 0.0f;

	float _fadeInElapsedSec = 0.0f;
	float _completeElapsedSec = 0.0f;
	float _stageElapsedSec = 0.0f;
	float _messageElapsedSec = 0.0f;
	float _shimmerPhase = 0.0f;
	float _cardOpacity = 0.0f;
	float _cardOffsetYDip = 0.0f;
};

inline POINT ComputeOverlayPlacement(
	const RECT& monitorRect,
	int windowWidthPx,
	int windowHeightPx,
	int marginPx
) noexcept {
	const int monW = monitorRect.right - monitorRect.left;
	const int monH = monitorRect.bottom - monitorRect.top;
	const int rawX = monitorRect.left + (monW - windowWidthPx) / 2;
	const int rawY = monitorRect.top + (monH * 3) / 4 - windowHeightPx / 2;

	const int minX = static_cast<int>(monitorRect.left) + marginPx;
	const int maxX = std::max(minX, static_cast<int>(monitorRect.right) - marginPx - windowWidthPx);
	const int minY = static_cast<int>(monitorRect.top) + marginPx;
	const int maxY = std::max(minY, static_cast<int>(monitorRect.bottom) - marginPx - windowHeightPx);

	return POINT{
		std::clamp(rawX, minX, maxX),
		std::clamp(rawY, minY, maxY)
	};
}

} // namespace Magpie
