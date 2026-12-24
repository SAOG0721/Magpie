#pragma once
#include "FrayxelFGParameters.h"
#include <d3d11.h>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace Magpie {

// Path A software frame generator backed by Frayxel v0.8.3+ D3D11 runtime
// (frayxel_gpu.dll loaded dynamically via LoadLibraryExW on FXRT_ABI_V2).
// Supports SDR (RGBA8/BGRA8 -> RGBA8) and HDR (linear scRGB FP16 -> FP16),
// both Fixed (2x-4x) and Adaptive Target-FPS (0..5 arbitrary phases/pair).
class FrayxelFrameGenerator {
public:
	using PublishCallback = std::function<bool(ID3D11Texture2D*)>;

	FrayxelFrameGenerator();
	FrayxelFrameGenerator(const FrayxelFrameGenerator&) = delete;
	FrayxelFrameGenerator& operator=(const FrayxelFrameGenerator&) = delete;
	~FrayxelFrameGenerator();

	bool Initialize(
		ID3D11Device* device,
		ID3D11DeviceContext* deviceContext,
		ID3D11Texture2D* input,
		const FrayxelFrameGenerationSettings& settings,
		std::wstring_view runtimeDllPathOverride = {}
	) noexcept;

	bool Resize(
		ID3D11Device* device,
		ID3D11DeviceContext* deviceContext,
		ID3D11Texture2D* input
	) noexcept;

	bool ApplyQualityPreset(FrayxelQualityPreset preset) noexcept;
	bool ApplyAdaptiveTarget(
		FrayxelAdaptiveTargetSource source,
		uint32_t refreshRatio,
		uint32_t customFps
	) noexcept;

	bool Draw(
		ID3D11Texture2D* input,
		uint64_t frameId,
		uint64_t timestampNs,
		const PublishCallback& publishGeneratedFrame
	) noexcept;

	bool DrawPhases(
		ID3D11Texture2D* input,
		uint64_t frameId,
		uint64_t timestampNs,
		std::span<const float> phaseTimes,
		const PublishCallback& publishGeneratedFrame
	) noexcept;

	void RequestHistoryReset() noexcept;
	void SetProfilerEnabled(bool enabled) noexcept;
	bool Drain() noexcept;

	const FrayxelFrameGenerationSettings& Settings() const noexcept {
		return _settings;
	}
	uint32_t Multiplier() const noexcept { return _settings.multiplier; }
	FrayxelQualityPreset QualityPreset() const noexcept { return _settings.qualityPreset; }
	bool IsAdaptive() const noexcept { return _settings.IsAdaptive(); }
	DXGI_FORMAT OutputFormat() const noexcept;
	uint32_t OutputWidth() const noexcept;
	uint32_t OutputHeight() const noexcept;
	uint32_t RuntimeVersion() const noexcept;
	uint32_t RuntimeCaps() const noexcept;
	bool IsPrepared() const noexcept;
	bool SupportsPhases() const noexcept;
	float LastGpuMilliseconds() const noexcept;
	uint32_t LastGeneratedCount() const noexcept;
	uint64_t SceneCutCount() const noexcept;
	uint64_t SceneCutSamples() const noexcept;
	bool IsWarmupRequired() const noexcept;
	const std::string& LastError() const noexcept { return _lastError; }

private:
	struct Impl;
	// Only used when MP_ENABLE_FRAYXEL_FG is enabled; guard ClangCL -Werror unused-private-field.
	[[maybe_unused]] std::unique_ptr<Impl> _impl;
	FrayxelFrameGenerationSettings _settings{};
	[[maybe_unused]] bool _profilerEnabled = false;
	std::string _lastError;
};

} // namespace Magpie
