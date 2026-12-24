// Real D3D11 GPU verification for LaminarOpticalFlowProvider and MotionVectorRequest arbitration.
#include "pch.h"
#define private public
#include "DeviceResources.h"
#undef private
#include "LaminarOpticalFlowProvider.h"
#include "Logger.h"
#include "MotionVectorRequest.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Magpie;

namespace {

static int gChecks = 0;

void Require(bool condition, const std::string& message) {
	++gChecks;
	if (!condition) {
		throw std::runtime_error(message);
	}
}

void CheckHr(HRESULT hr, const char* op) {
	if (FAILED(hr)) {
		char buf[160]{};
		std::snprintf(buf, sizeof(buf), "%s failed (HRESULT=0x%08lx)", op, static_cast<unsigned long>(hr));
		throw std::runtime_error(buf);
	}
}

double DecodeHalf(uint16_t h) noexcept {
	const int sign = (h & 0x8000u) ? -1 : 1;
	const uint32_t exp = (h >> 10) & 31u;
	const uint32_t mant = h & 1023u;
	if (exp == 31u) {
		return mant ? std::numeric_limits<double>::quiet_NaN()
			: sign * std::numeric_limits<double>::infinity();
	}
	if (exp == 0u) {
		return sign * std::ldexp(static_cast<double>(mant), -24);
	}
	return sign * std::ldexp(1.0 + static_cast<double>(mant) / 1024.0, static_cast<int>(exp) - 15);
}

uint16_t EncodeHalf(float f) noexcept {
	uint32_t x = 0;
	std::memcpy(&x, &f, sizeof(x));
	const uint32_t sign = (x >> 16) & 0x8000u;
	int32_t exp = static_cast<int32_t>((x >> 23) & 0xffu) - 127 + 15;
	uint32_t mant = x & 0x007fffffu;
	if (exp <= 0) return static_cast<uint16_t>(sign);
	if (exp >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
	return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

// Synthetic scene: rich textured static background + moving textured foreground box (+shiftX px/frame)
// in the lower half, producing clear static regions, known foreground motion, and a disocclusion wake.
struct ScenePixelRgb {
	float r, g, b;
};

ScenePixelRgb SampleScene(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t frameIdx, int shiftPerFrame = 6) noexcept {
	const int boxW = static_cast<int>(w / 4);
	const int boxH = static_cast<int>(h / 3);
	const int boxY0 = static_cast<int>(h / 2);
	const int boxX0 = static_cast<int>(w / 5) + static_cast<int>(frameIdx) * shiftPerFrame;
	const bool inBox = static_cast<int>(x) >= boxX0 && static_cast<int>(x) < boxX0 + boxW &&
		static_cast<int>(y) >= boxY0 && static_cast<int>(y) < boxY0 + boxH;
	if (inBox) {
		const float lx = static_cast<float>(static_cast<int>(x) - boxX0);
		const float ly = static_cast<float>(static_cast<int>(y) - boxY0);
		const float checker = (((static_cast<int>(lx) / 7) ^ (static_cast<int>(ly) / 7)) & 1) ? 0.85f : 0.20f;
		const float r = std::clamp(0.55f + 0.35f * std::sin(lx * 0.29f) * std::cos(ly * 0.23f) + 0.1f * checker, 0.05f, 0.98f);
		const float g = std::clamp(0.25f + 0.45f * checker, 0.05f, 0.95f);
		const float b = std::clamp(0.75f - 0.35f * std::cos((lx + ly) * 0.19f), 0.05f, 0.98f);
		return { r, g, b };
	}
	// Static richly textured background.
	const float fx = static_cast<float>(x);
	const float fy = static_cast<float>(y);
	const float pat = (((x / 11u) ^ (y / 13u)) & 1u) ? 0.22f : 0.0f;
	const float r = std::clamp(0.30f + 0.25f * std::sin(fx * 0.17f + fy * 0.07f) + pat, 0.04f, 0.92f);
	const float g = std::clamp(0.35f + 0.25f * std::cos(fx * 0.11f - fy * 0.19f) + pat * 0.7f, 0.04f, 0.92f);
	const float b = std::clamp(0.28f + 0.22f * std::sin(fx * 0.23f - fy * 0.13f) + pat * 0.5f, 0.04f, 0.92f);
	return { r, g, b };
}

winrt::com_ptr<ID3D11Texture2D> CreateSceneTexture(
	ID3D11Device* device,
	FrameGuidanceExtent extent,
	DXGI_FORMAT format,
	uint32_t frameIdx,
	UINT bindFlags = D3D11_BIND_SHADER_RESOURCE,
	float hdrScale = 1.0f
) {
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = extent.width;
	desc.Height = extent.height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = bindFlags;

	winrt::com_ptr<ID3D11Texture2D> tex;
	const size_t count = static_cast<size_t>(extent.width) * extent.height;

	if (format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM) {
		std::vector<uint32_t> data(count);
		for (uint32_t y = 0; y < extent.height; ++y) {
			for (uint32_t x = 0; x < extent.width; ++x) {
				const auto c = SampleScene(x, y, extent.width, extent.height, frameIdx);
				const uint32_t r = static_cast<uint32_t>(std::lround(std::clamp(c.r, 0.0f, 1.0f) * 255.0f));
				const uint32_t g = static_cast<uint32_t>(std::lround(std::clamp(c.g, 0.0f, 1.0f) * 255.0f));
				const uint32_t b = static_cast<uint32_t>(std::lround(std::clamp(c.b, 0.0f, 1.0f) * 255.0f));
				data[static_cast<size_t>(y) * extent.width + x] = (format == DXGI_FORMAT_B8G8R8A8_UNORM)
					? (0xff000000u | (r << 16) | (g << 8) | b)
					: (0xff000000u | (b << 16) | (g << 8) | r);
			}
		}
		D3D11_SUBRESOURCE_DATA init{ data.data(), extent.width * 4u, 0 };
		CheckHr(device->CreateTexture2D(&desc, &init, tex.put()), "Create 8-bit scene texture");
		return tex;
	}

	if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
		std::vector<uint16_t> data(count * 4);
		for (uint32_t y = 0; y < extent.height; ++y) {
			for (uint32_t x = 0; x < extent.width; ++x) {
				const auto c = SampleScene(x, y, extent.width, extent.height, frameIdx);
				const size_t idx = (static_cast<size_t>(y) * extent.width + x) * 4;
				data[idx + 0] = EncodeHalf(c.r * hdrScale);
				data[idx + 1] = EncodeHalf(c.g * hdrScale);
				data[idx + 2] = EncodeHalf(c.b * hdrScale);
				data[idx + 3] = EncodeHalf(1.0f);
			}
		}
		D3D11_SUBRESOURCE_DATA init{ data.data(), extent.width * 8u, 0 };
		CheckHr(device->CreateTexture2D(&desc, &init, tex.put()), "Create RGBA16F scene texture");
		return tex;
	}

	if (format == DXGI_FORMAT_R10G10B10A2_UNORM) {
		std::vector<uint32_t> data(count);
		for (uint32_t y = 0; y < extent.height; ++y) {
			for (uint32_t x = 0; x < extent.width; ++x) {
				const auto c = SampleScene(x, y, extent.width, extent.height, frameIdx);
				// Approximate PQ-encoded signal in [0.1, 0.75]
				const uint32_t r = static_cast<uint32_t>(std::lround(std::clamp(0.15f + 0.55f * c.r, 0.0f, 1.0f) * 1023.0f));
				const uint32_t g = static_cast<uint32_t>(std::lround(std::clamp(0.15f + 0.55f * c.g, 0.0f, 1.0f) * 1023.0f));
				const uint32_t b = static_cast<uint32_t>(std::lround(std::clamp(0.15f + 0.55f * c.b, 0.0f, 1.0f) * 1023.0f));
				data[static_cast<size_t>(y) * extent.width + x] = (3u << 30) | (b << 20) | (g << 10) | r;
			}
		}
		D3D11_SUBRESOURCE_DATA init{ data.data(), extent.width * 4u, 0 };
		CheckHr(device->CreateTexture2D(&desc, &init, tex.put()), "Create R10G10B10A2 scene texture");
		return tex;
	}

	throw std::runtime_error("Unsupported format in CreateSceneTexture");
}

struct FlowStats {
	uint32_t nonFinite = 0;
	double maxAbs = 0.0;
	double fgMeanX = 0.0;
	double bgMeanMag = 0.0;
};

FlowStats ReadAndAnalyzeFlow(
	ID3D11Device* device,
	ID3D11DeviceContext* context,
	ID3D11Texture2D* tex,
	FrameGuidanceExtent extent,
	uint32_t frameIdx
) {
	D3D11_TEXTURE2D_DESC desc{};
	tex->GetDesc(&desc);
	Require(desc.Width == extent.width && desc.Height == extent.height, "Flow extent mismatch");
	Require(desc.Format == DXGI_FORMAT_R16G16_FLOAT, "Flow format must be R16G16_FLOAT");
	Require((desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED) != 0 &&
		(desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) != 0,
		"Flow texture must be SHARED | SHARED_NTHANDLE");

	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.MiscFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	winrt::com_ptr<ID3D11Texture2D> staging;
	CheckHr(device->CreateTexture2D(&desc, nullptr, staging.put()), "Create flow staging");
	context->CopyResource(staging.get(), tex);

	D3D11_MAPPED_SUBRESOURCE mapped{};
	CheckHr(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped), "Map flow staging");

	FlowStats stats{};
	const int boxW = static_cast<int>(extent.width / 4);
	const int boxH = static_cast<int>(extent.height / 3);
	const int boxY0 = static_cast<int>(extent.height / 2);
	const int boxX0 = static_cast<int>(extent.width / 5) + static_cast<int>(frameIdx) * 6;
	double fgSumX = 0.0;
	uint64_t fgCnt = 0;
	double bgSumMag = 0.0;
	uint64_t bgCnt = 0;

	for (uint32_t y = 0; y < extent.height; ++y) {
		const auto* row = reinterpret_cast<const uint16_t*>(
			static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
		for (uint32_t x = 0; x < extent.width; ++x) {
			const double vx = DecodeHalf(row[x * 2 + 0]);
			const double vy = DecodeHalf(row[x * 2 + 1]);
			if (!std::isfinite(vx) || !std::isfinite(vy)) {
				++stats.nonFinite;
				continue;
			}
			stats.maxAbs = std::max(stats.maxAbs, std::max(std::abs(vx), std::abs(vy)));
			if (static_cast<int>(x) >= boxX0 + 8 && static_cast<int>(x) < boxX0 + boxW - 8 &&
				static_cast<int>(y) >= boxY0 + 8 && static_cast<int>(y) < boxY0 + boxH - 8) {
				fgSumX += vx;
				++fgCnt;
			} else if (y >= 8 && y < extent.height / 2 - 8 && x >= 8 && x < extent.width - 8) {
				bgSumMag += std::hypot(vx, vy);
				++bgCnt;
			}
		}
	}
	context->Unmap(staging.get(), 0);
	stats.fgMeanX = fgCnt ? fgSumX / static_cast<double>(fgCnt) : 0.0;
	stats.bgMeanMag = bgCnt ? bgSumMag / static_cast<double>(bgCnt) : 0.0;
	return stats;
}

struct ConfidenceStats {
	uint8_t minVal = 255;
	uint8_t maxVal = 0;
	double mean = 0.0;
	uint32_t zeroCount = 0;
	uint32_t fullCount = 0;
};

ConfidenceStats ReadAndAnalyzeConfidence(
	ID3D11Device* device,
	ID3D11DeviceContext* context,
	ID3D11Texture2D* tex,
	FrameGuidanceExtent extent
) {
	D3D11_TEXTURE2D_DESC desc{};
	tex->GetDesc(&desc);
	Require(desc.Width == extent.width && desc.Height == extent.height, "Confidence extent mismatch");
	Require(desc.Format == DXGI_FORMAT_R8_UNORM, "Confidence format must be R8_UNORM");
	// Explicit Magpie Issue #85 guard: pure RTV|SRV shared texture, zero R8_UNORM UAV writes.
	Require((desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0,
		"Confidence texture must have D3D11_BIND_RENDER_TARGET");
	Require((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0,
		"Confidence texture must have D3D11_BIND_SHADER_RESOURCE");
	Require((desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) == 0,
		"Confidence texture must NOT bind D3D11_BIND_UNORDERED_ACCESS (Issue #85)");
	Require((desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE)) ==
		(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE),
		"Confidence texture must be SHARED | SHARED_NTHANDLE");

	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.MiscFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	winrt::com_ptr<ID3D11Texture2D> staging;
	CheckHr(device->CreateTexture2D(&desc, nullptr, staging.put()), "Create confidence staging");
	context->CopyResource(staging.get(), tex);

	D3D11_MAPPED_SUBRESOURCE mapped{};
	CheckHr(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped), "Map confidence staging");

	ConfidenceStats stats{};
	double sum = 0.0;
	const uint64_t total = static_cast<uint64_t>(extent.width) * extent.height;
	for (uint32_t y = 0; y < extent.height; ++y) {
		const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch;
		for (uint32_t x = 0; x < extent.width; ++x) {
			const uint8_t v = row[x];
			stats.minVal = std::min(stats.minVal, v);
			stats.maxVal = std::max(stats.maxVal, v);
			sum += static_cast<double>(v) / 255.0;
			if (v == 0) ++stats.zeroCount;
			if (v == 255) ++stats.fullCount;
		}
	}
	context->Unmap(staging.get(), 0);
	stats.mean = sum / static_cast<double>(total);
	return stats;
}

FrameGuidanceFrame MakeFrame(
	uint64_t frameId,
	ID3D11Texture2D* color,
	FrameGuidanceExtent extent,
	ColorDescription colorDesc = {},
	uint64_t captureSeq = 1,
	uint64_t generation = 1
) noexcept {
	FrameGuidanceFrame f{};
	f.frameId = frameId;
	f.captureSequence = captureSeq;
	f.resourceGeneration = generation;
	f.timestamp100ns = static_cast<int64_t>(frameId * 166667);
	f.sourceExtent = extent;
	f.validRegion = FrameGuidanceRegion::Full(extent);
	f.color = color;
	f.colorDescription = colorDesc;
	return f;
}

void TestArbitrationContract() {
	Require(IsLaminarOpticalFlowMethod(OpticalFlowMethod::LaminarDis), "LaminarDis must be Laminar");
	Require(IsLaminarOpticalFlowMethod(OpticalFlowMethod::LaminarCpmLk), "LaminarCpmLk must be Laminar");
	Require(!IsLaminarOpticalFlowMethod(OpticalFlowMethod::None), "None is not Laminar");
	Require(!IsLaminarOpticalFlowMethod(OpticalFlowMethod::Amd), "Amd is not Laminar");
	Require(!IsLaminarOpticalFlowMethod(OpticalFlowMethod::Nvidia), "Nvidia is not Laminar");

	FrameGuidanceRequirements req{};
	const auto amdHigh = MotionVectorRequest::Amd(AmdOpticalFlowMode::HigherQuality);
	const auto nvHigh = MotionVectorRequest::Nvidia(NvidiaOpticalFlowQuality::HighestQuality);
	const auto cpmPerf = MotionVectorRequest::LaminarCpmLk(LaminarOpticalFlowQuality::Performance);
	const auto cpmQual = MotionVectorRequest::LaminarCpmLk(LaminarOpticalFlowQuality::Quality);
	const auto disPerf = MotionVectorRequest::LaminarDis(LaminarOpticalFlowQuality::Performance);
	const auto disBal = MotionVectorRequest::LaminarDis(LaminarOpticalFlowQuality::Balanced);
	const auto disQual = MotionVectorRequest::LaminarDis(LaminarOpticalFlowQuality::Quality);

	req.Add(amdHigh);
	Require(req.PreferredMotion() == amdHigh, "AMD only");
	req.Add(nvHigh);
	Require(req.PreferredMotion() == nvHigh, "Nvidia > AMD");
	req.Add(cpmPerf);
	Require(req.PreferredMotion() == cpmPerf, "LaminarCpmLk > Nvidia");
	req.Add(cpmQual);
	Require(req.PreferredMotion() == cpmQual, "LaminarCpmLk Quality > Performance");
	req.Add(disPerf);
	Require(req.PreferredMotion() == disPerf, "LaminarDis > LaminarCpmLk");
	req.Add(disBal);
	Require(req.PreferredMotion() == disBal, "LaminarDis Balanced > Performance");
	req.Add(disQual);
	Require(req.PreferredMotion() == disQual, "LaminarDis Quality > Balanced");

	const auto resolved = req.Resolved();
	int count = 0;
	resolved.ForEachMotion([&](MotionVectorRequest m) {
		++count;
		Require(m == disQual, "Resolved must retain only highest priority LaminarDis");
	});
	Require(count == 1, "Resolved must have single motion provider");
	std::cout << "[PASS] MotionVectorRequest / FrameGuidanceRequirements arbitration (LaminarDis > LaminarCpmLk > Nvidia > Amd)\n";
}

void TestAllSixSolverQualityCombinations(DeviceResources& resources) {
	const FrameGuidanceExtent extent{ 320, 180 };
	const std::array<OpticalFlowMethod, 2> methods{
		OpticalFlowMethod::LaminarDis,
		OpticalFlowMethod::LaminarCpmLk
	};
	const std::array<LaminarOpticalFlowQuality, 3> qualities{
		LaminarOpticalFlowQuality::Performance,
		LaminarOpticalFlowQuality::Balanced,
		LaminarOpticalFlowQuality::Quality
	};

	for (const auto method : methods) {
		for (const auto quality : qualities) {
			LaminarOpticalFlowProvider provider(method, quality);
			provider.SetTimingEnabled(true);
			Require(provider.Initialize(resources, extent), "Initialize failed for solver/quality combination");
			Require(provider.InitializationError() == OpticalFlowInitializationError::None, "Init error must be None");

			MotionVectorProviderOutput out{};
			ID3D11Texture2D* firstConfidenceTex = nullptr;
			for (uint32_t i = 0; i < 8; ++i) {
				auto color = CreateSceneTexture(resources.GetD3DDevice(), extent, DXGI_FORMAT_B8G8R8A8_UNORM, i);
				const auto frame = MakeFrame(i + 1, color.get(), extent);
				Require(provider.BeginFrame(frame, out), "BeginFrame failed");
				Require(out.motion.metadata.sync.fence == nullptr && out.motion.metadata.sync.value == 0,
					"Laminar must produce native D3D11 zero-sync output");
				Require(out.confidence.metadata.sync.fence == nullptr && out.confidence.metadata.sync.value == 0,
					"Laminar confidence must produce native D3D11 zero-sync output");

				const bool isReset = (i == 0);
				Require(out.motion.metadata.requiresHistoryReset == isReset, "Unexpected requiresHistoryReset");
				Require(out.motion.metadata.isZero == isReset, "Unexpected motion isZero");
				Require(out.confidence.metadata.requiresHistoryReset == isReset, "Unexpected confidence requiresHistoryReset");
				Require(out.confidence.metadata.isZero == isReset, "Unexpected confidence isZero");
				Require(out.motionPair.valid == !isReset, "Unexpected motionPair.valid");
				if (!isReset) {
					Require(out.motionPair.currentFrameId == i + 1 && out.motionPair.previousFrameId == i,
						"Unexpected motionPair frame IDs");
				}
				if (i == 0) {
					firstConfidenceTex = out.confidence.texture;
				} else {
					Require(out.confidence.texture == firstConfidenceTex,
						"Steady-state frames must reuse the cached RTV confidence texture");
				}

				if (i == 0 || i == 1 || i == 5) {
					const auto flow = ReadAndAnalyzeFlow(
						resources.GetD3DDevice(), resources.GetD3DDC(), out.motion.texture, extent, i);
					const auto conf = ReadAndAnalyzeConfidence(
						resources.GetD3DDevice(), resources.GetD3DDC(), out.confidence.texture, extent);
					Require(flow.nonFinite == 0, "NaN/Inf detected in flow");
					if (isReset) {
						Require(flow.maxAbs == 0.0, "Reset frame must output zero flow");
						Require(conf.minVal == 0 && conf.maxVal == 0,
							"First/reset frame must output all-zero (0.0f) RTV confidence");
					} else {
						Require(conf.minVal == 255 && conf.maxVal == 255,
							"Normal/steady-state frame must output constant 255 (1.0f) RTV confidence");
						if (i == 5) {
							Require(flow.fgMeanX < -3.0 && flow.fgMeanX > -9.5,
								"Foreground flow X did not track +6px translation");
							Require(flow.bgMeanMag < 0.75, "Static textured background flow drift too high");
							std::printf("[PASS] Combo method=%u quality=%u fgVx=%.2f bgMag=%.3f conf=[%u..%u] mean=%.2f\n",
								static_cast<unsigned>(method), static_cast<unsigned>(quality),
								flow.fgMeanX, flow.bgMeanMag, conf.minVal, conf.maxVal, conf.mean);
						}
					}
				}
			}
			// Drain completed GPU timestamp queries.
			resources.GetD3DDC()->Flush();
			Sleep(15);
			auto drainColor = CreateSceneTexture(resources.GetD3DDevice(), extent, DXGI_FORMAT_B8G8R8A8_UNORM, 8);
			Require(provider.BeginFrame(MakeFrame(9, drainColor.get(), extent), out), "Drain BeginFrame failed");
			const double gpuMs = provider.LastGpuMilliseconds();
			const uint64_t samples = provider.LastGpuSampleCount();
			Require(samples > 0 && std::isfinite(gpuMs) && gpuMs > 0.0,
				"SetTimingEnabled(true) did not produce non-zero GPU timing samples");
			std::printf("       GPU timing: samples=%llu mean=%.4f ms\n",
				static_cast<unsigned long long>(samples), gpuMs);
		}
	}
}

void TestColorFormatsAndHdr(DeviceResources& resources) {
	const FrameGuidanceExtent extent{ 256, 144 };
	struct FormatCase {
		const char* name;
		DXGI_FORMAT format;
		HdrTransferFunction transfer;
		DXGI_COLOR_SPACE_TYPE colorSpace;
		float sdrWhiteNits;
		float hdrScale;
		UINT bindFlags;
	};
	const std::array<FormatCase, 6> cases{{
		{ "SDR_RGBA8", DXGI_FORMAT_R8G8B8A8_UNORM, HdrTransferFunction::SRGB, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, 80.0f, 1.0f, D3D11_BIND_SHADER_RESOURCE },
		{ "SDR_BGRA8", DXGI_FORMAT_B8G8R8A8_UNORM, HdrTransferFunction::SRGB, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, 80.0f, 1.0f, D3D11_BIND_SHADER_RESOURCE },
		{ "scRGB_RGBA16F_203nits", DXGI_FORMAT_R16G16B16A16_FLOAT, HdrTransferFunction::Linear, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, 203.0f, 3.5f, D3D11_BIND_SHADER_RESOURCE },
		{ "scRGB_RGBA16F_80nits", DXGI_FORMAT_R16G16B16A16_FLOAT, HdrTransferFunction::Linear, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, 80.0f, 2.0f, D3D11_BIND_SHADER_RESOURCE },
		{ "PQ_HDR10_R10G10B10A2", DXGI_FORMAT_R10G10B10A2_UNORM, HdrTransferFunction::PQ, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, 203.0f, 1.0f, D3D11_BIND_SHADER_RESOURCE },
		{ "NonSRV_CopyFallback_BGRA8", DXGI_FORMAT_B8G8R8A8_UNORM, HdrTransferFunction::SRGB, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, 80.0f, 1.0f, D3D11_BIND_RENDER_TARGET }
	}};

	for (const auto& c : cases) {
		LaminarOpticalFlowProvider provider(OpticalFlowMethod::LaminarDis, LaminarOpticalFlowQuality::Balanced);
		Require(provider.Initialize(resources, extent), std::string("Init failed for ") + c.name);
		ColorDescription desc{};
		desc.transfer = c.transfer;
		desc.dxgiColorSpace = c.colorSpace;
		desc.sdrWhiteNits = c.sdrWhiteNits;

		MotionVectorProviderOutput out{};
		for (uint32_t i = 0; i < 4; ++i) {
			auto tex = CreateSceneTexture(resources.GetD3DDevice(), extent, c.format, i, c.bindFlags, c.hdrScale);
			Require(provider.BeginFrame(MakeFrame(i + 1, tex.get(), extent, desc), out),
				std::string("BeginFrame failed for ") + c.name);
		}
		const auto flow = ReadAndAnalyzeFlow(resources.GetD3DDevice(), resources.GetD3DDC(), out.motion.texture, extent, 3);
		const auto conf = ReadAndAnalyzeConfidence(resources.GetD3DDevice(), resources.GetD3DDC(), out.confidence.texture, extent);
		Require(flow.nonFinite == 0, std::string("NaN/Inf in flow for ") + c.name);
		Require(flow.fgMeanX < -2.5 && flow.fgMeanX > -9.5, std::string("Bad fg flow for ") + c.name);
		Require(!out.confidence.metadata.isZero, std::string("Normal frame confidence isZero must be false for ") + c.name);
		Require(conf.minVal == 255 && conf.maxVal == 255, std::string("Normal frame confidence must be 255 (1.0f) for ") + c.name);
		std::printf("[PASS] Format %-26s fgVx=%.2f bgMag=%.3f conf=[%u..%u]\n",
			c.name, flow.fgMeanX, flow.bgMeanMag, conf.minVal, conf.maxVal);
	}
}

void TestResetAndResize(DeviceResources& resources) {
	FrameGuidanceExtent extent{ 256, 144 };
	LaminarOpticalFlowProvider provider(OpticalFlowMethod::LaminarCpmLk, LaminarOpticalFlowQuality::Balanced);
	Require(provider.Initialize(resources, extent), "Init failed for Reset/Resize test");

	MotionVectorProviderOutput out{};
	for (uint32_t i = 0; i < 3; ++i) {
		auto tex = CreateSceneTexture(resources.GetD3DDevice(), extent, DXGI_FORMAT_B8G8R8A8_UNORM, i);
		Require(provider.BeginFrame(MakeFrame(i + 1, tex.get(), extent), out), "Pre-reset BeginFrame failed");
	}
	Require(!out.motion.metadata.requiresHistoryReset && out.motionPair.valid, "Expected steady state before Reset");

	// Explicit Reset()
	provider.Reset(FrameGuidanceResetReason::SceneChange);
	auto texReset = CreateSceneTexture(resources.GetD3DDevice(), extent, DXGI_FORMAT_B8G8R8A8_UNORM, 3);
	Require(provider.BeginFrame(MakeFrame(4, texReset.get(), extent), out), "Post-reset BeginFrame failed");
	Require(out.motion.metadata.requiresHistoryReset && out.motion.metadata.isZero && !out.motionPair.valid,
		"Reset frame must flag requiresHistoryReset and invalid motionPair");
	Require(out.confidence.metadata.requiresHistoryReset && out.confidence.metadata.isZero,
		"Reset frame confidence metadata must flag requiresHistoryReset and isZero");
	Require(out.motion.metadata.resetReason == FrameGuidanceResetReason::SceneChange, "Reset reason lost");
	{
		const auto flow = ReadAndAnalyzeFlow(resources.GetD3DDevice(), resources.GetD3DDC(), out.motion.texture, extent, 3);
		const auto conf = ReadAndAnalyzeConfidence(resources.GetD3DDevice(), resources.GetD3DDC(), out.confidence.texture, extent);
		Require(flow.nonFinite == 0 && flow.maxAbs == 0.0, "Post-reset flow must be zero");
		Require(conf.minVal == 0 && conf.maxVal == 0, "Post-reset confidence must be all zero (0.0f)");
	}
	// Recover after reset
	auto texAfterReset = CreateSceneTexture(resources.GetD3DDevice(), extent, DXGI_FORMAT_B8G8R8A8_UNORM, 4);
	Require(provider.BeginFrame(MakeFrame(5, texAfterReset.get(), extent), out), "Post-reset recovery failed");
	Require(!out.motion.metadata.requiresHistoryReset && out.motionPair.valid && out.motionPair.previousFrameId == 4,
		"Post-reset recovery did not restore valid motionPair");
	Require(!out.confidence.metadata.isZero, "Post-reset recovery confidence isZero must be false");
	{
		const auto recConf = ReadAndAnalyzeConfidence(resources.GetD3DDevice(), resources.GetD3DDC(), out.confidence.texture, extent);
		Require(recConf.minVal == 255 && recConf.maxVal == 255, "Post-reset recovery confidence must return to 255 (1.0f)");
	}

	// Resize() to odd dimensions
	extent = { 417, 235 };
	Require(provider.Resize(extent), "Resize to 417x235 failed");
	for (uint32_t i = 0; i < 3; ++i) {
		auto tex = CreateSceneTexture(resources.GetD3DDevice(), extent, DXGI_FORMAT_B8G8R8A8_UNORM, i);
		Require(provider.BeginFrame(MakeFrame(10 + i, tex.get(), extent, {}, 1, 2), out), "Post-resize BeginFrame failed");
		if (i == 0) {
			Require(out.motion.metadata.requiresHistoryReset &&
				out.motion.metadata.resetReason == FrameGuidanceResetReason::Resize &&
				!out.motionPair.valid, "First frame after Resize must reset with Resize reason");
			Require(out.confidence.metadata.isZero, "First frame after Resize must set confidence.metadata.isZero");
			const auto resizeZeroConf = ReadAndAnalyzeConfidence(resources.GetD3DDevice(), resources.GetD3DDC(), out.confidence.texture, extent);
			Require(resizeZeroConf.minVal == 0 && resizeZeroConf.maxVal == 0, "First frame after Resize must output all-zero confidence");
		}
	}
	const auto resizedFlow = ReadAndAnalyzeFlow(resources.GetD3DDevice(), resources.GetD3DDC(), out.motion.texture, extent, 2);
	const auto resizedConf = ReadAndAnalyzeConfidence(resources.GetD3DDevice(), resources.GetD3DDC(), out.confidence.texture, extent);
	Require(resizedFlow.nonFinite == 0 && resizedFlow.fgMeanX < -2.5, "Resized 417x235 flow invalid");
	Require(!out.confidence.metadata.isZero && resizedConf.minVal == 255 && resizedConf.maxVal == 255,
		"Resized 417x235 steady confidence must be 255 (1.0f)");

	// Below minimum dimension (<32x32) fails cleanly with CapabilityUnsupported
	Require(!provider.Resize({ 16, 16 }), "16x16 Resize should fail cleanly");
	Require(provider.InitializationError() == OpticalFlowInitializationError::CapabilityUnsupported,
		"Too-small extent must report CapabilityUnsupported");

	std::printf("[PASS] Reset() + Resize(417x235 odd) + min-extent guard fgVx=%.2f conf=[%u..%u]\n",
		resizedFlow.fgMeanX, resizedConf.minVal, resizedConf.maxVal);
}

} // namespace

int main() {
	try {
		winrt::init_apartment();
		Logger::Get().Initialize(spdlog::level::warn, L"LaminarOpticalFlowProviderTests.log", 4000000, 1);

		TestArbitrationContract();

		DeviceResources resources;
		CheckHr(CreateDXGIFactory2(0, IID_PPV_ARGS(resources._dxgiFactory.put())), "CreateDXGIFactory2");
		winrt::com_ptr<IDXGIAdapter1> chosen;
		DXGI_ADAPTER_DESC1 chosenDesc{};
		for (UINT i = 0;; ++i) {
			winrt::com_ptr<IDXGIAdapter1> adapter;
			if (resources._dxgiFactory->EnumAdapters1(i, adapter.put()) == DXGI_ERROR_NOT_FOUND) break;
			DXGI_ADAPTER_DESC1 desc{};
			CheckHr(adapter->GetDesc1(&desc), "GetDesc1");
			if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
			chosen = adapter;
			chosenDesc = desc;
			break;
		}
		Require(chosen != nullptr, "No hardware DXGI adapter found");
		resources._graphicsAdapter = chosen.as<IDXGIAdapter4>();

		winrt::com_ptr<ID3D11Device> dev;
		winrt::com_ptr<ID3D11DeviceContext> ctx;
		CheckHr(D3D11CreateDevice(chosen.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
			nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, ctx.put()), "D3D11CreateDevice");
		resources._d3dDevice = dev.as<ID3D11Device5>();
		resources._d3dDC = ctx.as<ID3D11DeviceContext4>();
		std::wcout << L"ADAPTER " << chosenDesc.Description << L"\n";

		TestAllSixSolverQualityCombinations(resources);
		TestColorFormatsAndHdr(resources);
		TestResetAndResize(resources);

		CheckHr(resources.GetD3DDevice()->GetDeviceRemovedReason(), "DeviceRemovedReason");
		Logger::Get().Flush();
		std::printf("PASS LaminarOpticalFlowProviderTests (%d checks)\n", gChecks);
		return 0;
	} catch (const std::exception& ex) {
		std::fprintf(stderr, "FAIL LaminarOpticalFlowProviderTests: %s\n", ex.what());
		Logger::Get().Flush();
		return 1;
	}
}
