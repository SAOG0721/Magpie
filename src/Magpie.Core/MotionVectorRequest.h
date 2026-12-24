#pragma once
#include <cstdint>

namespace Magpie {

enum class OpticalFlowMethod : uint8_t {
	None = 0,
	Amd = 1,
	Nvidia = 2,
	LaminarDis = 3,
	LaminarCpmLk = 4
};

inline constexpr bool IsLaminarOpticalFlowMethod(OpticalFlowMethod method) noexcept {
	return method == OpticalFlowMethod::LaminarDis ||
		method == OpticalFlowMethod::LaminarCpmLk;
}

enum class LaminarOpticalFlowQuality : uint8_t {
	Performance = 0,
	Balanced = 1,
	Quality = 2
};

inline constexpr uint8_t LAMINAR_OPTICAL_FLOW_MAX_QUALITY =
	static_cast<uint8_t>(LaminarOpticalFlowQuality::Quality);

inline constexpr LaminarOpticalFlowQuality LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY =
	LaminarOpticalFlowQuality::Quality;

enum class NvidiaOpticalFlowQuality : uint8_t {
	None = 0,
	Performance = 1,
	Balanced = 2,
	Quality = 3,
	HighQuality = 4,
	HighestQuality = 5
};

inline constexpr uint8_t NVIDIA_OPTICAL_FLOW_MAX_QUALITY =
	static_cast<uint8_t>(NvidiaOpticalFlowQuality::HighestQuality);

enum class AmdOpticalFlowMode : uint8_t {
	Performance = 0,
	Quality = 1,
	HigherQuality = 2
};

inline constexpr uint8_t AMD_OPTICAL_FLOW_MAX_QUALITY =
	static_cast<uint8_t>(AmdOpticalFlowMode::HigherQuality);

enum class OpticalFlowInitializationError : uint8_t {
	None,
	ProviderUnavailable,
	QualityUnsupported,
	CapabilityUnsupported,
	InteropFailed
};

struct MotionVectorRequest {
	OpticalFlowMethod method = OpticalFlowMethod::None;
	uint8_t quality = 0;

	static MotionVectorRequest Nvidia(
		NvidiaOpticalFlowQuality quality
	) noexcept {
		return quality == NvidiaOpticalFlowQuality::None ? MotionVectorRequest{} :
			MotionVectorRequest{ OpticalFlowMethod::Nvidia,
				static_cast<uint8_t>(quality) };
	}

	static MotionVectorRequest Amd(AmdOpticalFlowMode mode) noexcept {
		return { OpticalFlowMethod::Amd, static_cast<uint8_t>(mode) };
	}

	static MotionVectorRequest LaminarDis(
		LaminarOpticalFlowQuality quality
	) noexcept {
		return { OpticalFlowMethod::LaminarDis, static_cast<uint8_t>(quality) };
	}

	static MotionVectorRequest LaminarCpmLk(
		LaminarOpticalFlowQuality quality
	) noexcept {
		return { OpticalFlowMethod::LaminarCpmLk, static_cast<uint8_t>(quality) };
	}

	bool operator==(const MotionVectorRequest&) const noexcept = default;
};

// Retain requested configurations for diagnostics, then select one shared
// provider: LaminarDis first, LaminarCpmLk second, NVOF third, AMD fourth;
// highest REQUESTED quality within each method.
struct FrameGuidanceRequirements {
 bool zero = false;
 uint8_t laminarDisMask = 0;
 uint8_t laminarCpmLkMask = 0;
 uint8_t nvidiaMask = 0;
 uint8_t amdMask = 0;

 bool HasMotion() const noexcept {
  return laminarDisMask || laminarCpmLkMask || nvidiaMask || amdMask;
 }
 bool Any() const noexcept { return zero || HasMotion(); }
 void Add(MotionVectorRequest request) noexcept {
  if (request.method == OpticalFlowMethod::LaminarDis && request.quality <= LAMINAR_OPTICAL_FLOW_MAX_QUALITY)
   laminarDisMask |= uint8_t(1u << request.quality);
  else if (request.method == OpticalFlowMethod::LaminarCpmLk && request.quality <= LAMINAR_OPTICAL_FLOW_MAX_QUALITY)
   laminarCpmLkMask |= uint8_t(1u << request.quality);
  else if (request.method == OpticalFlowMethod::Nvidia && request.quality >= 1 && request.quality <= NVIDIA_OPTICAL_FLOW_MAX_QUALITY)
   nvidiaMask |= uint8_t(1u << request.quality);
  else if (request.method == OpticalFlowMethod::Amd && request.quality <= AMD_OPTICAL_FLOW_MAX_QUALITY)
   amdMask |= uint8_t(1u << request.quality);
 }
 void Merge(const FrameGuidanceRequirements& other) noexcept {
  zero |= other.zero;
  laminarDisMask |= other.laminarDisMask;
  laminarCpmLkMask |= other.laminarCpmLkMask;
  nvidiaMask |= other.nvidiaMask;
  amdMask |= other.amdMask;
 }
 bool Contains(MotionVectorRequest request) const noexcept {
  FrameGuidanceRequirements one;
  one.Add(request);
  return one.HasMotion() &&
   (laminarDisMask & one.laminarDisMask) == one.laminarDisMask &&
   (laminarCpmLkMask & one.laminarCpmLkMask) == one.laminarCpmLkMask &&
   (nvidiaMask & one.nvidiaMask) == one.nvidiaMask &&
   (amdMask & one.amdMask) == one.amdMask;
 }
 template<class F> void ForEachMotion(F&& visit) const {
  for (uint8_t q = 0; q <= LAMINAR_OPTICAL_FLOW_MAX_QUALITY; ++q)
   if (laminarDisMask & (1u << q)) visit(MotionVectorRequest::LaminarDis(static_cast<LaminarOpticalFlowQuality>(q)));
  for (uint8_t q = 0; q <= LAMINAR_OPTICAL_FLOW_MAX_QUALITY; ++q)
   if (laminarCpmLkMask & (1u << q)) visit(MotionVectorRequest::LaminarCpmLk(static_cast<LaminarOpticalFlowQuality>(q)));
  for (uint8_t q = 1; q <= NVIDIA_OPTICAL_FLOW_MAX_QUALITY; ++q)
   if (nvidiaMask & (1u << q)) visit(MotionVectorRequest::Nvidia(static_cast<NvidiaOpticalFlowQuality>(q)));
  for (uint8_t q = 0; q <= AMD_OPTICAL_FLOW_MAX_QUALITY; ++q)
   if (amdMask & (1u << q)) visit(MotionVectorRequest::Amd(static_cast<AmdOpticalFlowMode>(q)));
 }
 MotionVectorRequest FirstMotion() const noexcept {
  MotionVectorRequest result;
  ForEachMotion([&](MotionVectorRequest request) {
   if (result.method == OpticalFlowMethod::None) result = request;
  });
  return result;
 }
 MotionVectorRequest PreferredMotion() const noexcept {
  for (int q = LAMINAR_OPTICAL_FLOW_MAX_QUALITY; q >= 0; --q)
   if (laminarDisMask & (1u << q)) return { OpticalFlowMethod::LaminarDis, static_cast<uint8_t>(q) };
  for (int q = LAMINAR_OPTICAL_FLOW_MAX_QUALITY; q >= 0; --q)
   if (laminarCpmLkMask & (1u << q)) return { OpticalFlowMethod::LaminarCpmLk, static_cast<uint8_t>(q) };
  for (int q = NVIDIA_OPTICAL_FLOW_MAX_QUALITY; q >= 1; --q)
   if (nvidiaMask & (1u << q)) return { OpticalFlowMethod::Nvidia, static_cast<uint8_t>(q) };
  for (int q = AMD_OPTICAL_FLOW_MAX_QUALITY; q >= 0; --q)
   if (amdMask & (1u << q)) return { OpticalFlowMethod::Amd, static_cast<uint8_t>(q) };
  return {};
 }
 FrameGuidanceRequirements Resolved() const noexcept {
  FrameGuidanceRequirements result{ .zero = zero };
  result.Add(PreferredMotion());
  return result;
 }
 static MotionVectorRequest ResolveConsumer(MotionVectorRequest requested,
  MotionVectorRequest selected) noexcept {
  return requested.method == OpticalFlowMethod::None ? MotionVectorRequest{} : selected;
 }
 bool operator==(const FrameGuidanceRequirements&) const noexcept = default;
};

}
