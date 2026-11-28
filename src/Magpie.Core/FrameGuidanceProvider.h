#pragma once
#include "FrameGuidanceTypes.h"

namespace Magpie {

class DeviceResources;

class IMotionVectorProvider {
public:
	virtual ~IMotionVectorProvider() = default;

	virtual bool Initialize(
		DeviceResources& resources,
		FrameGuidanceExtent sourceExtent
	) noexcept = 0;
	virtual bool BeginFrame(
		const FrameGuidanceFrame& frame,
		MotionVectorProviderOutput& output
	) noexcept = 0;
	virtual void Reset(FrameGuidanceResetReason reason) noexcept = 0;
	virtual bool Resize(FrameGuidanceExtent sourceExtent) noexcept = 0;
	virtual OpticalFlowInitializationError InitializationError() const noexcept {
		return OpticalFlowInitializationError::ProviderUnavailable;
	}
	// Returns >= 0.0 when the provider tracks its own GPU timing directly, or
	// < 0.0 to fall back to FrameGuidanceService's outer D3D11 timing query.
	virtual double LastGpuMilliseconds() const noexcept { return -1.0; }
	virtual uint64_t LastGpuSampleCount() const noexcept { return 0; }
};

}
