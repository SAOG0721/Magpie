#include "FrameGuidanceErrorMapping.h"
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace Magpie {
enum class ScalingError {
	EffectResourceFailed,
	OpticalFlowProviderUnavailable,
	NvidiaOpticalFlowUnsupported,
	NvidiaOpticalFlowQualityUnsupported,
	AmdOpticalFlowUnsupported,
	OpticalFlowInteropFailed
};
}

using namespace Magpie;

static int gChecks = 0;

static void Check(bool condition, const char* message) {
	++gChecks;
	if (!condition) {
		throw std::runtime_error(message);
	}
}

static void CheckFailure(
	OpticalFlowMethod method,
	OpticalFlowInitializationError initError,
	bool nvidiaAvailable,
	bool amdAvailable,
	ScalingError expectedError,
	std::string_view expectedContext,
	const char* label,
	bool laminarAvailable = false
) {
	const auto actual = MapFrameGuidanceInitFailure(
		method, initError, nvidiaAvailable, amdAvailable, laminarAvailable);
	if (actual.error != expectedError || std::string_view(actual.context) != expectedContext) {
		throw std::runtime_error(std::string("Mismatch for ") + label);
	}
	++gChecks;
}

static std::string ReadFileText(const char* path) {
	std::ifstream file(path, std::ios::binary);
	if (!file) {
		throw std::runtime_error(std::string("Unable to read ") + path);
	}
	std::ostringstream buffer;
	buffer << file.rdbuf();
	return buffer.str();
}

int main(int argc, char** argv) {
	// 1. Zero-provider / invalid-extent init failures (method == None) must NEVER
	//    be reported as MP-014 (OpticalFlowProviderUnavailable) or "Optical flow initialization".
	for (const auto err : {
		OpticalFlowInitializationError::None,
		OpticalFlowInitializationError::ProviderUnavailable,
		OpticalFlowInitializationError::CapabilityUnsupported,
		OpticalFlowInitializationError::QualityUnsupported,
		OpticalFlowInitializationError::InteropFailed
	}) {
		for (const bool nv : { false, true }) {
			for (const bool amd : { false, true }) {
				CheckFailure(
					OpticalFlowMethod::None, err, nv, amd,
					ScalingError::EffectResourceFailed,
					"Frame guidance zero-resource initialization",
					"ZeroProviderFailure");
			}
		}
	}

	// 2. Build-disabled optical flow providers must report MP-014 (OpticalFlowProviderUnavailable).
	CheckFailure(
		OpticalFlowMethod::Nvidia, OpticalFlowInitializationError::ProviderUnavailable,
		false, true,
		ScalingError::OpticalFlowProviderUnavailable,
		"Optical flow initialization",
		"NvidiaBuildDisabled");
	CheckFailure(
		OpticalFlowMethod::Amd, OpticalFlowInitializationError::ProviderUnavailable,
		true, false,
		ScalingError::OpticalFlowProviderUnavailable,
		"Optical flow initialization",
		"AmdBuildDisabled");

	// 3. Compiled-in NVOF provider returning ProviderUnavailable (e.g. non-NVIDIA GPU /
	//    missing nvofapi64.dll / old driver at NvidiaOpticalFlowProvider.cpp:825) must keep
	//    reporting MP-015 (NvidiaOpticalFlowUnsupported), not "unavailable in this build".
	CheckFailure(
		OpticalFlowMethod::Nvidia, OpticalFlowInitializationError::ProviderUnavailable,
		true, true,
		ScalingError::NvidiaOpticalFlowUnsupported,
		"Optical flow initialization",
		"NvidiaRuntimeUnavailable");
	CheckFailure(
		OpticalFlowMethod::Nvidia, OpticalFlowInitializationError::CapabilityUnsupported,
		true, true,
		ScalingError::NvidiaOpticalFlowUnsupported,
		"Optical flow initialization",
		"NvidiaCapabilityUnsupported");
	CheckFailure(
		OpticalFlowMethod::Nvidia, OpticalFlowInitializationError::QualityUnsupported,
		true, true,
		ScalingError::NvidiaOpticalFlowQualityUnsupported,
		"Optical flow initialization",
		"NvidiaQualityUnsupported");
	CheckFailure(
		OpticalFlowMethod::Nvidia, OpticalFlowInitializationError::InteropFailed,
		true, true,
		ScalingError::OpticalFlowInteropFailed,
		"Optical flow initialization",
		"NvidiaInteropFailed");

	// 4. Compiled-in AMD OF provider error mapping.
	CheckFailure(
		OpticalFlowMethod::Amd, OpticalFlowInitializationError::CapabilityUnsupported,
		true, true,
		ScalingError::AmdOpticalFlowUnsupported,
		"Optical flow initialization",
		"AmdCapabilityUnsupported");
	CheckFailure(
		OpticalFlowMethod::Amd, OpticalFlowInitializationError::InteropFailed,
		true, true,
		ScalingError::OpticalFlowInteropFailed,
		"Optical flow initialization",
		"AmdInteropFailed");

	// 5. Laminar OF (DIS++ & CPM-LK) build-disabled and runtime error mapping.
	for (const auto method : { OpticalFlowMethod::LaminarDis, OpticalFlowMethod::LaminarCpmLk }) {
		CheckFailure(
			method, OpticalFlowInitializationError::ProviderUnavailable,
			true, true,
			ScalingError::OpticalFlowProviderUnavailable,
			"Laminar optical flow failed to initialize",
			"LaminarBuildDisabled",
			false);
		CheckFailure(
			method, OpticalFlowInitializationError::ProviderUnavailable,
			true, true,
			ScalingError::EffectResourceFailed,
			"Laminar optical flow failed to initialize",
			"LaminarRuntimeUnavailable",
			true);
		CheckFailure(
			method, OpticalFlowInitializationError::CapabilityUnsupported,
			true, true,
			ScalingError::EffectResourceFailed,
			"Laminar optical flow failed to initialize",
			"LaminarCapabilityUnsupported",
			true);
		CheckFailure(
			method, OpticalFlowInitializationError::QualityUnsupported,
			true, true,
			ScalingError::EffectResourceFailed,
			"Laminar optical flow failed to initialize",
			"LaminarQualityUnsupported",
			true);
		CheckFailure(
			method, OpticalFlowInitializationError::InteropFailed,
			true, true,
			ScalingError::OpticalFlowInteropFailed,
			"Laminar optical flow failed to initialize",
			"LaminarInteropFailed",
			true);
	}

	// 6. Unknown method defensive fallback.
	CheckFailure(
		static_cast<OpticalFlowMethod>(99), OpticalFlowInitializationError::None,
		true, true,
		ScalingError::OpticalFlowProviderUnavailable,
		"Optical flow initialization",
		"UnknownMethodFallback");

	// 7. Verify Renderer.cpp wires MapFrameGuidanceInitFailure with compile-time availability flags.
	if (argc >= 2) {
		const std::string renderer = ReadFileText(argv[1]);
		Check(renderer.find("#include \"FrameGuidanceErrorMapping.h\"") != std::string::npos,
			"Renderer.cpp missing FrameGuidanceErrorMapping.h include");
		Check(renderer.find("MapFrameGuidanceInitFailure(") != std::string::npos,
			"Renderer.cpp does not call MapFrameGuidanceInitFailure");
		Check(renderer.find("NVIDIA_OPTICAL_FLOW_AVAILABLE") != std::string::npos &&
			renderer.find("AMD_OPTICAL_FLOW_AVAILABLE") != std::string::npos &&
			renderer.find("LAMINAR_OPTICAL_FLOW_AVAILABLE") != std::string::npos,
			"Renderer.cpp missing compile-time provider availability flags");
		Check(renderer.find("_backendInitContext = failure.context;") != std::string::npos,
			"Renderer.cpp does not assign failure.context");
		Check(renderer.find("_backendInitContext = \"Optical flow initialization\";") == std::string::npos,
			"Renderer.cpp still hardcodes Optical flow initialization context");
	}

	std::printf("PASS FrameGuidanceErrorMappingTests (%d checks)\n", gChecks);
	return 0;
}
