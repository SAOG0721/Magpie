#pragma once
#include "FrameGuidanceProvider.h"

namespace Magpie {

// One Renderer-owned D3D11 NVOF session. The NVIDIA driver DLL is resolved at
// runtime; the application never links or redistributes nvofapi64.dll.
class NvidiaOpticalFlowProvider final : public IMotionVectorProvider {
public:
	struct Impl;

	explicit NvidiaOpticalFlowProvider(
		NvidiaOpticalFlowQuality quality = NvidiaOpticalFlowQuality::Balanced);
	NvidiaOpticalFlowProvider(const NvidiaOpticalFlowProvider&) = delete;
	NvidiaOpticalFlowProvider& operator=(
		const NvidiaOpticalFlowProvider&) = delete;
	~NvidiaOpticalFlowProvider() override;

	bool Initialize(
		DeviceResources& resources,
		FrameGuidanceExtent sourceExtent
	) noexcept override;
	bool BeginFrame(
		const FrameGuidanceFrame& frame,
		MotionVectorProviderOutput& output
	) noexcept override;
	void Reset(FrameGuidanceResetReason reason) noexcept override;
	bool Resize(FrameGuidanceExtent sourceExtent) noexcept override;
	OpticalFlowInitializationError InitializationError() const noexcept override;
	double LastGpuMilliseconds() const noexcept override;
	uint64_t LastGpuSampleCount() const noexcept override;
	void SetTimingEnabled(bool enabled) noexcept;

private:
	// 仅在 MP_ENABLE_NVIDIA_OPTICAL_FLOW 构建中使用；无 SDK 的 CI 构建里 ClangCL -Werror 会报未使用
	[[maybe_unused]] NvidiaOpticalFlowQuality _quality;
	[[maybe_unused]] bool _timingEnabled = false;
	std::unique_ptr<Impl> _impl;
};

}
