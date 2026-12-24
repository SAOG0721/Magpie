#pragma once
#include "FrameGuidanceProvider.h"

#if !defined(MAGPIE_HAVE_LAMINAR_OPTICAL_FLOW)
#ifdef MP_ENABLE_LAMINAR_OPTICAL_FLOW
#define MAGPIE_HAVE_LAMINAR_OPTICAL_FLOW 1
#else
#define MAGPIE_HAVE_LAMINAR_OPTICAL_FLOW 0
#endif
#endif

namespace Magpie {

// Cross-vendor pure D3D11 SM 5.0 optical-flow provider wrapping Project Laminar.
class LaminarOpticalFlowProvider final : public IMotionVectorProvider {
public:
	struct Impl;

	explicit LaminarOpticalFlowProvider(
		OpticalFlowMethod method = OpticalFlowMethod::LaminarDis,
		LaminarOpticalFlowQuality quality = LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY);
	LaminarOpticalFlowProvider(const LaminarOpticalFlowProvider&) = delete;
	LaminarOpticalFlowProvider& operator=(const LaminarOpticalFlowProvider&) = delete;
	~LaminarOpticalFlowProvider() override;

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
	// 仅在 MAGPIE_HAVE_LAMINAR_OPTICAL_FLOW 构建中使用；无外部 Laminar 的构建里避免未使用警告
	[[maybe_unused]] OpticalFlowMethod _method;
	[[maybe_unused]] LaminarOpticalFlowQuality _quality;
	[[maybe_unused]] bool _timingEnabled = false;
	std::unique_ptr<Impl> _impl;
};

}
