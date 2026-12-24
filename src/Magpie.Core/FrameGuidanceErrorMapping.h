#pragma once
#include "MotionVectorRequest.h"

namespace Magpie {

enum class ScalingError;

template<typename ScalingErrorT>
struct FrameGuidanceInitFailure {
	ScalingErrorT error;
	const char* context;
};

template<typename ScalingErrorT = ScalingError>
constexpr FrameGuidanceInitFailure<ScalingErrorT> MapFrameGuidanceInitFailure(
	OpticalFlowMethod method,
	OpticalFlowInitializationError error,
	bool nvidiaProviderAvailable,
	bool amdProviderAvailable
) noexcept {
	if (method == OpticalFlowMethod::None) {
		return {
			ScalingErrorT::EffectResourceFailed,
			"Frame guidance zero-resource initialization"
		};
	}
	if (method == OpticalFlowMethod::Nvidia) {
		if (error == OpticalFlowInitializationError::ProviderUnavailable && !nvidiaProviderAvailable) {
			return {
				ScalingErrorT::OpticalFlowProviderUnavailable,
				"Optical flow initialization"
			};
		}
		return {
			error == OpticalFlowInitializationError::QualityUnsupported ?
				ScalingErrorT::NvidiaOpticalFlowQualityUnsupported :
				error == OpticalFlowInitializationError::InteropFailed ?
				ScalingErrorT::OpticalFlowInteropFailed :
				ScalingErrorT::NvidiaOpticalFlowUnsupported,
			"Optical flow initialization"
		};
	}
	if (method == OpticalFlowMethod::Amd) {
		if (error == OpticalFlowInitializationError::ProviderUnavailable && !amdProviderAvailable) {
			return {
				ScalingErrorT::OpticalFlowProviderUnavailable,
				"Optical flow initialization"
			};
		}
		return {
			error == OpticalFlowInitializationError::InteropFailed ?
				ScalingErrorT::OpticalFlowInteropFailed :
				ScalingErrorT::AmdOpticalFlowUnsupported,
			"Optical flow initialization"
		};
	}
	return {
		ScalingErrorT::OpticalFlowProviderUnavailable,
		"Optical flow initialization"
	};
}

}
