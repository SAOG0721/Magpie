#include "pch.h"
#include "ScalingOptions.h"
#include "Logger.h"
#include "StrHelper.h"

namespace Magpie {

static std::string LogParameters(const phmap::flat_hash_map<std::string, float>& params) noexcept {
	std::string result;

	if (params.empty()) {
		result = "无";
	} else {
		for (const auto& pair : params) {
			result.append(fmt::format("\n\t\t\t\t{}: {}", pair.first, pair.second));
		}
	}
	
	return result;
}

static std::string LogEffects(const std::vector<EffectOption>& effects) noexcept {
	std::string result;
	for (const EffectOption& effect : effects) {
		result.append(fmt::format(R"(
		{}
			scalingType: {}
			scale: {},{}
			parameters: {})",
			effect.name,
			(int)effect.scalingType,
			effect.scale.first, effect.scale.second,
			LogParameters(effect.parameters)
		));
	}
	return result;
}

void ScalingOptions::Log() const noexcept {
	Logger::Get().Info(fmt::format(R"(缩放选项
	IsWindowedMode: {}
	IsDebugMode: {}
	IsBenchmarkMode: {}
	IsTopmostDisabled: {}
	IsFP16Disabled: {}
	IsEffectCacheDisabled: {}
	IsFontCacheDisabled: {}
	IsSaveEffectSources: {}
	IsWarningsAreErrors: {}
	IsStatisticsForDynamicDetectionEnabled: {}
	IsInlineParams: {}
	IsTouchSupportEnabled: {}
	IsAllowScalingMaximized: {}
	IsSimulateExclusiveFullscreen: {}
	Is3DGameMode: {}
	IsCaptureTitleBar: {}
	IsAdjustCursorSpeed: {}
	IsDirectFlipDisabled: {}
	IsHdrCompatibilityEnabled: {}
	cropping: {},{},{},{}
	cropTargetChildHwnd: {:#x}
	graphicsCardId:
		idx: {}
		venderId: {}
		deviceId: {}
	minFrameRate: {}
	maxFrameRate: {}
	frontEdgeSync: {}
	frontEdgeSyncFrameRate: {}
	frameSyncMode: {}
	simpleFrameRefresh: {}
	vrr: {}
	syncMode: {}
	targetFrameQueue: {}
	gpuPriority: {}
	cpuPriority: {}
	publicationBufferMode: {}
	cursorScaling: {}
	cursorPreferOriginalFrames: {}
	cursorMinimumRefreshEnabled: {}
	cursorMinimumRefreshRate: {}
	captureMethod: {}
	multiMonitorUsage: {}
	preferredMonitorId: {}
	cursorInterpolationMode: {}
	duplicateFrameDetectionMode: {}
	fullscreenInitialToolbarState: {}
	windowedInitialToolbarState: {}
	screenshotsDir: {}
	effects: {})",
		IsWindowedMode(),
		IsDebugMode(),
		IsBenchmarkMode(),
		IsTopmostDisabled(),
		IsFP16Disabled(),
		IsEffectCacheDisabled(),
		IsFontCacheDisabled(),
		IsSaveEffectSources(),
		IsWarningsAreErrors(),
		IsStatisticsForDynamicDetectionEnabled(),
		IsInlineParams(),
		IsTouchSupportEnabled(),
		IsAllowScalingMaximized(),
		IsSimulateExclusiveFullscreen(),
		Is3DGameMode(),
		IsCaptureTitleBar(),
		IsAdjustCursorSpeed(),
		IsDirectFlipDisabled(),
		IsHdrCompatibilityEnabled(),
		cropping.Left, cropping.Top, cropping.Right, cropping.Bottom,
		reinterpret_cast<uintptr_t>(cropTargetChildHwnd),
		graphicsCardId.idx,
		graphicsCardId.vendorId,
		graphicsCardId.deviceId,
		minFrameRate,
		maxFrameRate.has_value() ? *maxFrameRate : 0.0f,
		isFrontEdgeSyncEnabled,
		frontEdgeSyncFrameRate,
		static_cast<uint32_t>(frameSyncMode),
		isSimpleFrameRefresh,
		isVRREnabled,
		static_cast<uint32_t>(syncMode),
		targetFrameQueue,
		static_cast<uint32_t>(gpuPriority),
		static_cast<uint32_t>(cpuPriority),
		static_cast<uint32_t>(publicationBufferMode),
		cursorScaling,
		cursorRefresh.preferOriginalFrames,
		cursorRefresh.minimumRefreshEnabled,
		cursorRefresh.minimumRefreshRate,
		(int)captureMethod,
		(int)multiMonitorUsage,
		StrHelper::UTF16ToUTF8(preferredMonitorId),
		(int)cursorInterpolationMode,
		(int)duplicateFrameDetectionMode,
		(int)fullscreenInitialToolbarState,
		(int)windowedInitialToolbarState,
		StrHelper::UTF16ToUTF8(screenshotsDir.native()),
		LogEffects(effects)
	));
}

}
