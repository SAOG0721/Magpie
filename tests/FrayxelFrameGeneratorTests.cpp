#include "pch.h"
#include "FrayxelFrameGenerator.h"
#include "FrayxelFGParameters.h"
#include "AdaptiveFrameScheduler.h"
#include "EffectParameterRules.h"
#include "HdrEffectCapability.h"
#include "StartupProgress.h"
#include "FrameGenerationParameters.h"
#include <frayxel_rt_d3d11.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

using namespace Magpie;

namespace {

int g_failures = 0;

void Check(bool condition, const char* expr, int line) {
	if (!condition) {
		std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
		++g_failures;
	}
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

// IEEE-754 float <-> half conversion for FP16 scRGB test scenes and readback.
uint16_t FloatToHalf(float value) noexcept {
	uint32_t bits = 0;
	std::memcpy(&bits, &value, sizeof(bits));
	const uint32_t sign = (bits >> 16) & 0x8000u;
	const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
	const uint32_t mant = bits & 0x007FFFFFu;
	if (exp <= 0) {
		if (exp < -10) return static_cast<uint16_t>(sign);
		const uint32_t m = (mant | 0x00800000u) >> (1 - exp);
		return static_cast<uint16_t>(sign | ((m + 0x00001000u) >> 13));
	}
	if (exp >= 31) {
		return static_cast<uint16_t>(sign | 0x7C00u);
	}
	return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | ((mant + 0x00001000u) >> 13));
}

float HalfToFloat(uint16_t h) noexcept {
	const uint32_t s = (h & 0x8000u) != 0u ? 1u : 0u;
	const uint32_t e = (h >> 10) & 0x1Fu;
	const uint32_t f = h & 0x03FFu;
	if (e == 0u) {
		return std::ldexp(static_cast<float>(f), -24) * (s ? -1.0f : 1.0f);
	}
	if (e == 31u) {
		if (f != 0u) return std::numeric_limits<float>::quiet_NaN();
		return s ? -std::numeric_limits<float>::infinity() : std::numeric_limits<float>::infinity();
	}
	return std::ldexp(static_cast<float>(1024u + f), static_cast<int>(e) - 25) * (s ? -1.0f : 1.0f);
}

struct DevicePair {
	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	std::string adapterName;
};

bool CreateTestDevice(D3D_DRIVER_TYPE driverType, UINT flags, DevicePair& out) {
	out = {};
	const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	D3D_FEATURE_LEVEL actual{};
	const HRESULT hr = D3D11CreateDevice(
		nullptr, driverType, nullptr, flags,
		levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
		out.device.put(), &actual, out.context.put());
	if (FAILED(hr) || !out.device || !out.context) {
		return false;
	}
	winrt::com_ptr<IDXGIDevice> dxgiDevice = out.device.try_as<IDXGIDevice>();
	if (dxgiDevice) {
		winrt::com_ptr<IDXGIAdapter> adapter;
		if (SUCCEEDED(dxgiDevice->GetAdapter(adapter.put())) && adapter) {
			DXGI_ADAPTER_DESC desc{};
			if (SUCCEEDED(adapter->GetDesc(&desc))) {
				const int needed = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
				if (needed > 1) {
					out.adapterName.resize(static_cast<size_t>(needed - 1));
					WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, out.adapterName.data(), needed, nullptr, nullptr);
				}
			}
		}
	}
	if (out.adapterName.empty()) {
		out.adapterName = driverType == D3D_DRIVER_TYPE_WARP ? "WARP" : "Hardware";
	}
	return true;
}

winrt::com_ptr<ID3D11Texture2D> CreateSdrBarTexture(
	ID3D11Device* device,
	uint32_t width,
	uint32_t height,
	DXGI_FORMAT format,
	int barCenterX,
	bool bgraOrder
) {
	std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4u, 0u);
	const int barHalfW = std::max(6, static_cast<int>(width) / 14);
	for (uint32_t y = 0; y < height; ++y) {
		for (uint32_t x = 0; x < width; ++x) {
			uint8_t r = static_cast<uint8_t>(20u + (x * 40u) / width);
			uint8_t g = static_cast<uint8_t>(25u + (y * 40u) / height);
			uint8_t b = 30u;
			if (std::abs(static_cast<int>(x) - barCenterX) <= barHalfW &&
				y >= height / 6u && y <= (height * 5u) / 6u) {
				r = 240u;
				g = 40u;
				b = 20u;
			}
			const size_t idx = (size_t(y) * width + x) * 4u;
			if (bgraOrder) {
				pixels[idx + 0] = b;
				pixels[idx + 1] = g;
				pixels[idx + 2] = r;
				pixels[idx + 3] = 255u;
			} else {
				pixels[idx + 0] = r;
				pixels[idx + 1] = g;
				pixels[idx + 2] = b;
				pixels[idx + 3] = 255u;
			}
		}
	}
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = 1u;
	desc.ArraySize = 1u;
	desc.Format = format;
	desc.SampleDesc.Count = 1u;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA init{};
	init.pSysMem = pixels.data();
	init.SysMemPitch = width * 4u;

	winrt::com_ptr<ID3D11Texture2D> tex;
	const HRESULT hr = device->CreateTexture2D(&desc, &init, tex.put());
	CHECK(SUCCEEDED(hr) && tex != nullptr);
	return tex;
}

winrt::com_ptr<ID3D11Texture2D> CreateSolidColorSdrTexture(
	ID3D11Device* device,
	uint32_t width,
	uint32_t height,
	uint8_t r,
	uint8_t g,
	uint8_t b
) {
	std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4u, 255u);
	for (uint32_t y = 0; y < height; ++y) {
		for (uint32_t x = 0; x < width; ++x) {
			const size_t idx = (size_t(y) * width + x) * 4u;
			const uint8_t checker = (((x / 8u) + (y / 8u)) & 1u) ? 20u : 0u;
			pixels[idx + 0] = static_cast<uint8_t>(std::min<int>(255, int(r) + checker));
			pixels[idx + 1] = static_cast<uint8_t>(std::min<int>(255, int(g) + checker));
			pixels[idx + 2] = static_cast<uint8_t>(std::min<int>(255, int(b) + checker));
			pixels[idx + 3] = 255u;
		}
	}
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = 1u;
	desc.ArraySize = 1u;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1u;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA init{};
	init.pSysMem = pixels.data();
	init.SysMemPitch = width * 4u;

	winrt::com_ptr<ID3D11Texture2D> tex;
	const HRESULT hr = device->CreateTexture2D(&desc, &init, tex.put());
	CHECK(SUCCEEDED(hr) && tex != nullptr);
	return tex;
}

winrt::com_ptr<ID3D11Texture2D> CreateHdrBarTexture(
	ID3D11Device* device,
	uint32_t width,
	uint32_t height,
	int barCenterX
) {
	std::vector<uint16_t> pixels(size_t(width) * size_t(height) * 4u, 0u);
	const int barHalfW = std::max(6, static_cast<int>(width) / 14);
	for (uint32_t y = 0; y < height; ++y) {
		for (uint32_t x = 0; x < width; ++x) {
			float r = 0.05f + 0.05f * (static_cast<float>(x) / static_cast<float>(width));
			float g = 0.05f + 0.05f * (static_cast<float>(y) / static_cast<float>(height));
			float b = 0.06f;
			if (std::abs(static_cast<int>(x) - barCenterX) <= barHalfW &&
				y >= height / 6u && y <= (height * 5u) / 6u) {
				r = 2.5f;
				g = 0.45f;
				b = 0.10f;
			}
			const size_t idx = (size_t(y) * width + x) * 4u;
			pixels[idx + 0] = FloatToHalf(r);
			pixels[idx + 1] = FloatToHalf(g);
			pixels[idx + 2] = FloatToHalf(b);
			pixels[idx + 3] = FloatToHalf(1.0f);
		}
	}
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = 1u;
	desc.ArraySize = 1u;
	desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	desc.SampleDesc.Count = 1u;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA init{};
	init.pSysMem = pixels.data();
	init.SysMemPitch = width * 8u;

	winrt::com_ptr<ID3D11Texture2D> tex;
	const HRESULT hr = device->CreateTexture2D(&desc, &init, tex.put());
	CHECK(SUCCEEDED(hr) && tex != nullptr);
	return tex;
}

struct SdrReadbackStats {
	bool ok = false;
	double meanDiffZero = 0.0;
	double redCentroidX = 0.0;
	uint8_t maxRed = 0;
	uint8_t blueAtMaxRed = 255;
	std::vector<uint8_t> rgba;
};

SdrReadbackStats ReadbackSdrRgba8(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex) {
	SdrReadbackStats stats{};
	if (!tex) return stats;
	D3D11_TEXTURE2D_DESC desc{};
	tex->GetDesc(&desc);
	if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) return stats;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> staging;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.put()))) return stats;
	ctx->CopyResource(staging.get(), tex);
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) return stats;

	stats.rgba.resize(size_t(desc.Width) * size_t(desc.Height) * 4u);
	double weightedX = 0.0;
	double totalWeight = 0.0;
	double sumRgb = 0.0;
	for (uint32_t y = 0; y < desc.Height; ++y) {
		const uint8_t* srcRow = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
		uint8_t* dstRow = stats.rgba.data() + size_t(y) * desc.Width * 4u;
		std::memcpy(dstRow, srcRow, size_t(desc.Width) * 4u);
		for (uint32_t x = 0; x < desc.Width; ++x) {
			const uint8_t r = srcRow[x * 4u + 0u];
			const uint8_t g = srcRow[x * 4u + 1u];
			const uint8_t b = srcRow[x * 4u + 2u];
			sumRgb += double(r) + double(g) + double(b);
			if (r > stats.maxRed) {
				stats.maxRed = r;
				stats.blueAtMaxRed = b;
			}
			if (r > 140u && r > b + 80u) {
				const double w = double(r - b);
				weightedX += double(x) * w;
				totalWeight += w;
			}
		}
	}
	ctx->Unmap(staging.get(), 0);
	stats.meanDiffZero = sumRgb / (double(desc.Width) * double(desc.Height) * 3.0);
	stats.redCentroidX = totalWeight > 0.0 ? (weightedX / totalWeight) : -1.0;
	stats.ok = true;
	return stats;
}

struct HdrReadbackStats {
	bool ok = false;
	bool allFinite = true;
	float maxRed = -1e30f;
	double redCentroidX = -1.0;
};

HdrReadbackStats ReadbackHdrFp16(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex) {
	HdrReadbackStats stats{};
	if (!tex) return stats;
	D3D11_TEXTURE2D_DESC desc{};
	tex->GetDesc(&desc);
	if (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return stats;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> staging;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.put()))) return stats;
	ctx->CopyResource(staging.get(), tex);
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) return stats;

	double weightedX = 0.0;
	double totalWeight = 0.0;
	for (uint32_t y = 0; y < desc.Height; ++y) {
		const uint16_t* row = reinterpret_cast<const uint16_t*>(
			static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch);
		for (uint32_t x = 0; x < desc.Width; ++x) {
			const float r = HalfToFloat(row[x * 4u + 0u]);
			const float g = HalfToFloat(row[x * 4u + 1u]);
			const float b = HalfToFloat(row[x * 4u + 2u]);
			const float a = HalfToFloat(row[x * 4u + 3u]);
			if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) || !std::isfinite(a)) {
				stats.allFinite = false;
			}
			if (r > stats.maxRed) stats.maxRed = r;
			if (r > 1.0f) {
				weightedX += double(x) * double(r);
				totalWeight += double(r);
			}
		}
	}
	ctx->Unmap(staging.get(), 0);
	stats.redCentroidX = totalWeight > 0.0 ? (weightedX / totalWeight) : -1.0;
	stats.ok = true;
	return stats;
}

double MeanAbsDiff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
	if (a.size() != b.size() || a.empty()) return 0.0;
	double sum = 0.0;
	for (size_t i = 0; i < a.size(); ++i) {
		sum += std::abs(int(a[i]) - int(b[i]));
	}
	return sum / double(a.size());
}

void RunPolicyAndHeaderTests() {
	std::printf("[Policy] Checking v0.8.3 FrayxelFGParameters, HdrEffectCapability, StartupProgress, FrameGenerationParameters...\n");
	static_assert(FRAYXEL_FG_EFFECT_NAME == "FrayxelFG\\Frayxel_FrameGeneration");
	static_assert(GetFrayxelPresetCapabilities(FrayxelQualityPreset::Standard) ==
		FrayxelPresetCapabilities{ true, true, true, true, true });
	static_assert(GetFrayxelPresetCapabilities(FrayxelQualityPreset::Balanced) ==
		FrayxelPresetCapabilities{ true, false, true, true, true });
	static_assert(GetFrayxelPresetCapabilities(FrayxelQualityPreset::Performance) ==
		FrayxelPresetCapabilities{ false, false, false, false, false });
	static_assert(GetFrayxelPresetCapabilities(FrayxelQualityPreset::Standard).fullPrecisionLuma);
	static_assert(!GetFrayxelPresetCapabilities(FrayxelQualityPreset::Balanced).fullPrecisionLuma);
	static_assert(!GetFrayxelPresetCapabilities(FrayxelQualityPreset::Performance).fullPrecisionLuma);

	CHECK(NormalizeFrayxelMultiplier(0) == 2u);
	CHECK(NormalizeFrayxelMultiplier(3) == 3u);
	CHECK(NormalizeFrayxelMultiplier(6) == 4u);
	CHECK(NormalizeFrayxelQualityPreset(0) == FrayxelQualityPreset::Standard);
	CHECK(NormalizeFrayxelQualityPreset(1) == FrayxelQualityPreset::Balanced);
	CHECK(NormalizeFrayxelQualityPreset(2) == FrayxelQualityPreset::Performance);
	CHECK(NormalizeFrayxelQualityPreset(99u) == FrayxelQualityPreset::Balanced);
	CHECK(NormalizeFrayxelGenerationMode(1) == FrayxelGenerationMode::Adaptive);
	CHECK(NormalizeFrayxelAdaptiveTargetSource(1) == FrayxelAdaptiveTargetSource::CustomFps);
	CHECK(NormalizeFrayxelRefreshRatio(95) == 95u);
	CHECK(NormalizeFrayxelAdaptiveTargetFps(144) == 144u);
	CHECK(std::abs(ComputeFrayxelAdaptiveTargetFps(
		FrayxelAdaptiveTargetSource::DisplayRefreshRatio, 95, 120, 144.0) - 136.8) < 1e-6);

	CHECK(ClassifyEffectHdrCapability(FRAYXEL_FG_EFFECT_NAME) == EffectHdrCapability::NativeHdr);
	CHECK(ClassifyEffectHdrCapability(FRAYXEL_FG_EFFECT_NAME_W) == EffectHdrCapability::NativeHdr);
	CHECK(static_cast<uint8_t>(StartupStage::FrayxelFG) < static_cast<uint8_t>(StartupStage::COUNT));
	CHECK(!EffectRequiresNvidiaRuntimeStartup(FRAYXEL_FG_EFFECT_NAME));
	CHECK(ClassifyNativeEffectStartupStage(FRAYXEL_FG_EFFECT_NAME) == StartupStage::COUNT);

	struct MockEffect {
		std::string name;
		std::unordered_map<std::string, float> parameters;
	};
	MockEffect ef{ std::string(FRAYXEL_FG_EFFECT_NAME), { {"duplicateFrameFiltering", 1.0f}, {"generationMode", 1.0f} } };
	CHECK(NormalizeFrameGenerationParameters(ef));
	CHECK(ef.parameters.find("duplicateFrameFiltering") == ef.parameters.end());
	CHECK(ef.parameters.at("generationMode") == 1.0f);
}

void RunGpuSuiteForDriver(D3D_DRIVER_TYPE driverType, const char* label, const std::wstring& dllPath) {
	DevicePair dev{};
	const bool created = CreateTestDevice(driverType, D3D11_CREATE_DEVICE_BGRA_SUPPORT, dev);
	CHECK(created);
	if (!created) return;
	std::printf("\n=== [%s] Adapter: %s ===\n", label, dev.adapterName.c_str());

	// 1. Missing DLL failure test
	{
		auto tex = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 40, false);
		FrayxelFrameGenerator fg;
		const std::wstring badPath = L"C:\\nonexistent_frayxel_dir_12345\\frayxel_gpu.dll";
		const bool ok = fg.Initialize(dev.device.get(), dev.context.get(), tex.get(),
			{ 2u, FrayxelQualityPreset::Balanced }, badPath);
		CHECK(!ok);
		CHECK(!fg.LastError().empty());
		std::printf("  [%s] Missing DLL rejected cleanly: %s\n", label, fg.LastError().c_str());
	}

	// 2. v0.8.3 SINGLETHREADED D3D11 device support + bit-exact parity vs multi-threaded!
	{
		DevicePair stDev{};
		const bool stCreated = CreateTestDevice(
			driverType, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED, stDev);
		CHECK(stCreated);
		if (stCreated) {
			auto mt1 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 44, false);
			auto mt2 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 68, false);
			auto st1 = CreateSdrBarTexture(stDev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 44, false);
			auto st2 = CreateSdrBarTexture(stDev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 68, false);

			FrayxelFrameGenerator fgMt, fgSt;
			CHECK(fgMt.Initialize(dev.device.get(), dev.context.get(), mt1.get(), { 2u, FrayxelQualityPreset::Balanced }, dllPath));
			CHECK(fgSt.Initialize(stDev.device.get(), stDev.context.get(), st1.get(), { 2u, FrayxelQualityPreset::Balanced }, dllPath));

			// Verify v0.8.3 version, caps, and fxPrepareD3D11
			CHECK(fgSt.RuntimeVersion() == 0x00080003u);
			const uint32_t expectedCaps = FXRT_CAP_FLOW | FXRT_CAP_PHASES | FXRT_CAP_BALANCED |
				FXRT_CAP_PREPARE | FXRT_CAP_SCENE_CUT | FXRT_CAP_SKIP_TIMING;
			CHECK((fgSt.RuntimeCaps() & expectedCaps) == expectedCaps);
			CHECK(fgSt.IsPrepared());
			CHECK(fgSt.SupportsPhases());

			SdrReadbackStats mtOut{}, stOut{};
			CHECK(fgMt.Draw(mt1.get(), 1u, 100'000'000ull, [](ID3D11Texture2D*) { return true; }));
			CHECK(fgMt.Draw(mt2.get(), 2u, 116'666'667ull, [&](ID3D11Texture2D* t) {
				mtOut = ReadbackSdrRgba8(dev.device.get(), dev.context.get(), t);
				return true;
			}));
			CHECK(fgSt.Draw(st1.get(), 1u, 100'000'000ull, [](ID3D11Texture2D*) { return true; }));
			CHECK(fgSt.Draw(st2.get(), 2u, 116'666'667ull, [&](ID3D11Texture2D* t) {
				stOut = ReadbackSdrRgba8(stDev.device.get(), stDev.context.get(), t);
				return true;
			}));
			CHECK(mtOut.ok && stOut.ok);
			CHECK(mtOut.rgba == stOut.rgba);
			CHECK(fgMt.Drain() && fgSt.Drain());
			std::printf("  [%s] v0.8.3 SINGLETHREADED == MT bit-exact + fxGetVersion=0x%08x + fxPrepareD3D11: PASS\n",
				label, fgSt.RuntimeVersion());
		}
	}

	// 3. FXRT_SKIP_TIMING wired to SetProfilerEnabled + async fxPollSceneCutD3D11
	{
		auto f1 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 44, false);
		auto f2 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 52, false);
		auto cutFrame = CreateSolidColorSdrTexture(dev.device.get(), 160, 120, 10, 220, 200);

		FrayxelFrameGenerator fg;
		CHECK(fg.Initialize(dev.device.get(), dev.context.get(), f1.get(), { 2u, FrayxelQualityPreset::Balanced }, dllPath));

		// With profiler OFF, FXRT_SKIP_TIMING suppresses timestamp collection
		fg.SetProfilerEnabled(false);
		CHECK(fg.Draw(f1.get(), 1u, 100'000'000ull, [](ID3D11Texture2D*) { return true; }));
		CHECK(fg.Draw(f2.get(), 2u, 116'666'667ull, [](ID3D11Texture2D*) { return true; }));
		CHECK(fg.Drain());
		CHECK(fg.LastGpuMilliseconds() == 0.0f);
		CHECK(fg.SceneCutSamples() >= 1u);

		// Turn profiler ON + feed a hard scene cut
		fg.SetProfilerEnabled(true);
		CHECK(fg.Draw(cutFrame.get(), 3u, 133'333'333ull, [](ID3D11Texture2D*) { return true; }));
		CHECK(fg.Draw(f1.get(), 4u, 150'000'000ull, [](ID3D11Texture2D*) { return true; }));
		CHECK(fg.Drain());
		CHECK(std::isfinite(fg.LastGpuMilliseconds()) && fg.LastGpuMilliseconds() >= 0.0f);
		CHECK(fg.SceneCutCount() >= 1u);
		std::printf("  [%s] FXRT_SKIP_TIMING + async fxPollSceneCutD3D11 (cuts=%llu, samples=%llu, gpuMs=%.3f): PASS\n",
			label, static_cast<unsigned long long>(fg.SceneCutCount()),
			static_cast<unsigned long long>(fg.SceneCutSamples()), fg.LastGpuMilliseconds());
	}

	// 4. Full Preset (Standard/Balanced/Performance) x Multiplier (2x/3x/4x) matrix on SDR RGBA8
	const FrayxelQualityPreset presets[] = {
		FrayxelQualityPreset::Standard,
		FrayxelQualityPreset::Balanced,
		FrayxelQualityPreset::Performance
	};
	const uint32_t multipliers[] = { 2u, 3u, 4u };
	for (FrayxelQualityPreset preset : presets) {
		for (uint32_t mult : multipliers) {
			auto f1 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 44, false);
			auto f2 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 68, false);
			auto f3 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 92, false);

			FrayxelFrameGenerator fg;
			fg.SetProfilerEnabled(true);
			CHECK(fg.Initialize(dev.device.get(), dev.context.get(), f1.get(), { mult, preset }, dllPath));
			CHECK(fg.OutputFormat() == DXGI_FORMAT_R8G8B8A8_UNORM);
			CHECK(fg.IsWarmupRequired());

			uint32_t f1Gen = 0;
			CHECK(fg.Draw(f1.get(), 1u, 100'000'000ull, [&](ID3D11Texture2D*) { ++f1Gen; return true; }));
			CHECK(f1Gen == 0u);
			CHECK(!fg.IsWarmupRequired());

			std::vector<SdrReadbackStats> f2Stats;
			CHECK(fg.Draw(f2.get(), 2u, 116'666'667ull, [&](ID3D11Texture2D* genTex) {
				f2Stats.push_back(ReadbackSdrRgba8(dev.device.get(), dev.context.get(), genTex));
				return true;
			}));
			CHECK(f2Stats.size() == mult - 1u);
			for (size_t i = 0; i < f2Stats.size(); ++i) {
				CHECK(f2Stats[i].ok && f2Stats[i].meanDiffZero > 10.0);
				CHECK(f2Stats[i].redCentroidX > 44.0 && f2Stats[i].redCentroidX < 68.0);
				if (i > 0) {
					CHECK(f2Stats[i].redCentroidX > f2Stats[i - 1].redCentroidX);
					CHECK(MeanAbsDiff(f2Stats[i].rgba, f2Stats[i - 1].rgba) > 0.1);
				}
			}

			uint32_t f3Gen = 0;
			CHECK(fg.Draw(f3.get(), 3u, 133'333'333ull, [&](ID3D11Texture2D*) { ++f3Gen; return true; }));
			CHECK(f3Gen == mult - 1u);
			CHECK(fg.Drain());
		}
	}
	std::printf("  [%s] SDR RGBA8 3x3 preset/multiplier matrix (9/9): PASS\n", label);

	// 5. Adaptive Target-FPS DrawPhases (count=0 history-only, arbitrary 1/2/3/5 phases, live target switch)
	{
		auto f1 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 36, false);
		auto f2 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 60, false);
		auto f3 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 84, false);
		auto f4 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 108, false);

		FrayxelFrameGenerationSettings adaptiveSettings{
			.multiplier = 2u,
			.qualityPreset = FrayxelQualityPreset::Balanced,
			.generationMode = FrayxelGenerationMode::Adaptive,
			.adaptiveTargetSource = FrayxelAdaptiveTargetSource::DisplayRefreshRatio,
			.adaptiveRefreshRatio = 95u,
			.adaptiveTargetFps = 120u
		};
		FrayxelFrameGenerator fg;
		CHECK(fg.Initialize(dev.device.get(), dev.context.get(), f1.get(), adaptiveSettings, dllPath));
		CHECK(fg.IsAdaptive());
		CHECK(fg.IsPrepared());

		// Warmup via count=0 history-only snapshot
		uint32_t gen = 0;
		CHECK(fg.DrawPhases(f1.get(), 1u, 100'000'000ull, {}, [&](ID3D11Texture2D*) { ++gen; return true; }));
		CHECK(gen == 0u && !fg.IsWarmupRequired());

		// Passthrough history-only update (count=0) MUST NOT drop history or require warmup
		CHECK(fg.DrawPhases(f2.get(), 2u, 108'000'000ull, {}, [&](ID3D11Texture2D*) { ++gen; return true; }));
		CHECK(gen == 0u && !fg.IsWarmupRequired());

		// Non-uniform 3 arbitrary phases in (0, 1) immediately after count=0 (zero warmup drop!)
		const std::array<float, 3> p3{ 0.19f, 0.53f, 0.81f };
		std::vector<SdrReadbackStats> p3Stats;
		CHECK(fg.DrawPhases(f3.get(), 3u, 124'666'667ull, p3, [&](ID3D11Texture2D* t) {
			p3Stats.push_back(ReadbackSdrRgba8(dev.device.get(), dev.context.get(), t));
			return true;
		}));
		CHECK(p3Stats.size() == 3u);
		CHECK(p3Stats[0].ok && p3Stats[1].ok && p3Stats[2].ok);
		CHECK(p3Stats[0].redCentroidX > 60.0 && p3Stats[2].redCentroidX < 84.0);
		CHECK(p3Stats[1].redCentroidX > p3Stats[0].redCentroidX);
		CHECK(p3Stats[2].redCentroidX > p3Stats[1].redCentroidX);

		// Maximum 5 arbitrary phases (6x ceiling)
		const std::array<float, 5> p5{ 0.15f, 0.32f, 0.50f, 0.68f, 0.85f };
		std::vector<SdrReadbackStats> p5Stats;
		CHECK(fg.DrawPhases(f4.get(), 4u, 166'333'333ull, p5, [&](ID3D11Texture2D* t) {
			p5Stats.push_back(ReadbackSdrRgba8(dev.device.get(), dev.context.get(), t));
			return true;
		}));
		CHECK(p5Stats.size() == 5u);
		for (size_t i = 1; i < p5Stats.size(); ++i) {
			CHECK(p5Stats[i].ok && p5Stats[i].redCentroidX > p5Stats[i - 1].redCentroidX);
		}

		// Live adaptive target update
		CHECK(fg.ApplyAdaptiveTarget(FrayxelAdaptiveTargetSource::CustomFps, 90u, 144u));
		CHECK(fg.Settings().adaptiveTargetSource == FrayxelAdaptiveTargetSource::CustomFps);
		CHECK(fg.Settings().adaptiveRefreshRatio == 90u);
		CHECK(fg.Settings().adaptiveTargetFps == 144u);
		CHECK(std::abs(fg.Settings().ResolveAdaptiveTargetFps(120.0) - 144.0) < 1e-6);

		// End-to-end scheduler + DrawPhases integration (73 FPS -> 120 FPS)
		AdaptiveFrameScheduler sched;
		fg.RequestHistoryReset();
		uint32_t totalOut = 0;
		for (int i = 0; i < 8; ++i) {
			auto frameTex = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 32 + i * 10, false);
			const double dt = i == 0 ? 0.0 : (1.0 / 73.0);
			const auto plan = sched.PlanNextPair({ dt, 120.0, 144.0, true, fg.IsWarmupRequired() });
			uint32_t genCount = 0;
			CHECK(fg.DrawPhases(frameTex.get(), uint64_t(100 + i), uint64_t(200'000'000ull + i * 13'698'630ull),
				std::span<const float>(plan.times.data(), plan.phaseCount),
				[&](ID3D11Texture2D*) { ++genCount; return true; }));
			if (i > 0) CHECK(genCount == plan.phaseCount);
			totalOut += genCount + (plan.emitRealCurrent ? 1u : 0u);
		}
		CHECK(totalOut >= 10u);
		CHECK(fg.Drain());
		std::printf("  [%s] Adaptive DrawPhases (0/3/5 phases + live target + scheduler E2E, outs=%u): PASS\n",
			label, totalOut);
	}

	// 6. SDR BGRA8 input -> RGBA8 output (zero R/B channel swap)
	{
		auto f1 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_B8G8R8A8_UNORM, 44, true);
		auto f2 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_B8G8R8A8_UNORM, 68, true);

		FrayxelFrameGenerator fg;
		CHECK(fg.Initialize(dev.device.get(), dev.context.get(), f1.get(), { 2u, FrayxelQualityPreset::Balanced }, dllPath));
		CHECK(fg.OutputFormat() == DXGI_FORMAT_R8G8B8A8_UNORM);
		CHECK(fg.Draw(f1.get(), 1u, 100'000'000ull, [](ID3D11Texture2D*) { return true; }));

		SdrReadbackStats outStats{};
		CHECK(fg.Draw(f2.get(), 2u, 116'666'667ull, [&](ID3D11Texture2D* genTex) {
			outStats = ReadbackSdrRgba8(dev.device.get(), dev.context.get(), genTex);
			return true;
		}));
		CHECK(outStats.ok && outStats.maxRed > 180u && outStats.blueAtMaxRed < 60u);
		CHECK(outStats.redCentroidX > 44.0 && outStats.redCentroidX < 68.0);
		CHECK(fg.Drain());
		std::printf("  [%s] SDR BGRA8 -> RGBA8 (maxR=%u, bAtMaxR=%u, cx=%.1f): PASS\n",
			label, outStats.maxRed, outStats.blueAtMaxRed, outStats.redCentroidX);
	}

	// 7. HDR linear scRGB FP16 (FXRT_SCRGB)
	{
		auto f1 = CreateHdrBarTexture(dev.device.get(), 160, 120, 44);
		auto f2 = CreateHdrBarTexture(dev.device.get(), 160, 120, 68);

		FrayxelFrameGenerator fg;
		CHECK(fg.Initialize(dev.device.get(), dev.context.get(), f1.get(), { 3u, FrayxelQualityPreset::Balanced }, dllPath));
		CHECK(fg.OutputFormat() == DXGI_FORMAT_R16G16B16A16_FLOAT);
		CHECK(fg.IsPrepared());
		CHECK(fg.Draw(f1.get(), 1u, 100'000'000ull, [](ID3D11Texture2D*) { return true; }));

		std::vector<HdrReadbackStats> hdrStats;
		CHECK(fg.Draw(f2.get(), 2u, 116'666'667ull, [&](ID3D11Texture2D* genTex) {
			hdrStats.push_back(ReadbackHdrFp16(dev.device.get(), dev.context.get(), genTex));
			return true;
		}));
		CHECK(hdrStats.size() == 2u);
		for (size_t i = 0; i < hdrStats.size(); ++i) {
			CHECK(hdrStats[i].ok && hdrStats[i].allFinite && hdrStats[i].maxRed > 1.5f);
			CHECK(hdrStats[i].redCentroidX > 44.0 && hdrStats[i].redCentroidX < 68.0);
		}
		CHECK(hdrStats[1].redCentroidX > hdrStats[0].redCentroidX);
		CHECK(fg.Drain());
		std::printf("  [%s] HDR scRGB FP16 3x (maxR=%.2f/%.2f, cx=%.1f->%.1f): PASS\n",
			label, hdrStats[0].maxRed, hdrStats[1].maxRed, hdrStats[0].redCentroidX, hdrStats[1].redCentroidX);
	}

	// 8. Reset, Live Preset Switch, Resize (SDR + SDR->HDR) & FreeLibrary unload
	{
		auto s1 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 40, false);
		auto s2 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 60, false);
		auto s3 = CreateSdrBarTexture(dev.device.get(), 160, 120, DXGI_FORMAT_R8G8B8A8_UNORM, 80, false);

		FrayxelFrameGenerator fg;
		CHECK(fg.Initialize(dev.device.get(), dev.context.get(), s1.get(), { 2u, FrayxelQualityPreset::Balanced }, dllPath));
		CHECK(fg.Draw(s1.get(), 1u, 0ull, [](ID3D11Texture2D*) { return true; }));
		uint32_t gen = 0;
		CHECK(fg.Draw(s2.get(), 2u, 0ull, [&](ID3D11Texture2D*) { ++gen; return true; }));
		CHECK(gen == 1u);

		fg.RequestHistoryReset();
		CHECK(fg.IsWarmupRequired());
		gen = 0;
		CHECK(fg.Draw(s2.get(), 3u, 0ull, [&](ID3D11Texture2D*) { ++gen; return true; }));
		CHECK(gen == 0u);
		CHECK(fg.Draw(s3.get(), 4u, 0ull, [&](ID3D11Texture2D*) { ++gen; return true; }));
		CHECK(gen == 1u);

		for (FrayxelQualityPreset nextPreset : { FrayxelQualityPreset::Performance, FrayxelQualityPreset::Standard, FrayxelQualityPreset::Balanced }) {
			CHECK(fg.ApplyQualityPreset(nextPreset));
			CHECK(fg.QualityPreset() == nextPreset && fg.IsPrepared() && fg.IsWarmupRequired());
			gen = 0;
			CHECK(fg.Draw(s1.get(), 10u, 0ull, [&](ID3D11Texture2D*) { ++gen; return true; }));
			CHECK(gen == 0u);
			CHECK(fg.Draw(s2.get(), 11u, 0ull, [&](ID3D11Texture2D*) { ++gen; return true; }));
			CHECK(gen == 1u);
		}

		auto r1 = CreateSdrBarTexture(dev.device.get(), 256, 192, DXGI_FORMAT_R8G8B8A8_UNORM, 60, false);
		auto r2 = CreateSdrBarTexture(dev.device.get(), 256, 192, DXGI_FORMAT_R8G8B8A8_UNORM, 90, false);
		CHECK(fg.Resize(dev.device.get(), dev.context.get(), r1.get()));
		CHECK(fg.OutputWidth() == 256u && fg.OutputHeight() == 192u && fg.IsPrepared());
		gen = 0;
		CHECK(fg.Draw(r1.get(), 20u, 0ull, [&](ID3D11Texture2D*) { ++gen; return true; }));
		CHECK(gen == 0u);
		CHECK(fg.Draw(r2.get(), 21u, 0ull, [&](ID3D11Texture2D*) { ++gen; return true; }));
		CHECK(gen == 1u);

		auto h1 = CreateHdrBarTexture(dev.device.get(), 192, 144, 50);
		auto h2 = CreateHdrBarTexture(dev.device.get(), 192, 144, 74);
		CHECK(fg.Resize(dev.device.get(), dev.context.get(), h1.get()));
		CHECK(fg.OutputFormat() == DXGI_FORMAT_R16G16B16A16_FLOAT && fg.IsPrepared());
		gen = 0;
		CHECK(fg.Draw(h1.get(), 30u, 0ull, [&](ID3D11Texture2D*) { ++gen; return true; }));
		CHECK(gen == 0u);
		CHECK(fg.Draw(h2.get(), 31u, 0ull, [&](ID3D11Texture2D* outTex) {
			auto hs = ReadbackHdrFp16(dev.device.get(), dev.context.get(), outTex);
			CHECK(hs.ok && hs.allFinite && hs.maxRed > 1.5f);
			++gen;
			return true;
		}));
		CHECK(gen == 1u);
		CHECK(fg.Drain());
	}
	CHECK(GetModuleHandleW(L"frayxel_gpu.dll") == nullptr);
	std::printf("  [%s] Reset / Live Preset / Resize (SDR+HDR) / FreeLibrary unload: PASS\n", label);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
	if (argc < 2) {
		std::fprintf(stderr, "Usage: FrayxelFrameGeneratorTests.exe <path-to-frayxel_gpu.dll>\n");
		return 2;
	}
	const std::wstring dllPath = argv[1];
	if (!std::filesystem::is_regular_file(dllPath)) {
		std::fprintf(stderr, "Runtime DLL not found: %ls\n", dllPath.c_str());
		return 2;
	}

	RunPolicyAndHeaderTests();
	RunGpuSuiteForDriver(D3D_DRIVER_TYPE_HARDWARE, "HARDWARE", dllPath);
	RunGpuSuiteForDriver(D3D_DRIVER_TYPE_WARP, "WARP", dllPath);

	if (g_failures != 0) {
		std::fprintf(stderr, "\nFrayxelFrameGeneratorTests FAILED (%d assertion failures)\n", g_failures);
		return 1;
	}
	std::printf("\nFrayxelFrameGeneratorTests ALL PASSED (0 failures)\n");
	return 0;
}
