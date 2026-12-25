// End-to-end tests for Magpie's non-NVIDIA / AMD External DLSSNR runtime path.
// Drives production CreateNativeEffectBackend -> DLSSNRMultiPass -> DLSSNRFilter
// -> DlssNrExternalSession on WARP (VendorId=0x1414) with a real D3D12 mock NGX DLL.
#include "pch.h"
#include "ScalingOptions.h"
#include "NativeEffectBackendFactory.h"
#include "DlssNrRuntime.h"
#include "NgxD3D12Core.h"
#define private public
#include "DeviceResources.h"
#include "DLSSNRFilter.h"
#include "DLSSNRMultiPass.h"
#undef private
#include "Logger.h"
#include "Win32Helper.h"
#include <DirectXPackedVector.h>
#include <d3d12sdklayers.h>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <source_location>
#include <string>
#include <vector>

using namespace Magpie;
namespace fs = std::filesystem;

namespace {

struct MockStats {
	uint32_t initCount = 0;
	uint32_t shutdownCount = 0;
	uint32_t createCount = 0;
	uint32_t evaluateCount = 0;
	uint32_t releaseCount = 0;
	uint32_t liveFeatures = 0;
	uint32_t liveParameters = 0;
	uint32_t lastWidth = 0;
	uint32_t lastHeight = 0;
	int lastPreset = -1;
	int lastStyle = -1;
	float lastIntensity = -1.0f;
	uint32_t sawResourceReleaseCallback = 0;
	uint32_t sawShaderDirEnvAtAttach = 0;
	uint32_t sawModelDirEnvAtAttach = 0;
	uint32_t sawCacheDirEnvAtAttach = 0;
	wchar_t shaderDirAtAttach[512]{};
	wchar_t modelDirAtAttach[512]{};
	wchar_t cacheDirAtAttach[512]{};
};

using SetSinkFn = void(*)(MockStats*);
using GetStatsFn = void(*)(MockStats*);

void Check(HRESULT hr, const std::source_location where = std::source_location::current()) {
	if (FAILED(hr)) {
		std::cerr << "HRESULT failed 0x" << std::hex << static_cast<uint32_t>(hr)
			<< std::dec << " at " << where.file_name() << ':' << where.line() << '\n';
		std::abort();
	}
}

void Require(bool cond, const char* message, const std::source_location where = std::source_location::current()) {
	if (!cond) {
		std::cerr << "FAIL [" << message << "] at " << where.file_name() << ':' << where.line() << '\n';
		Logger::Get().Flush();
		std::abort();
	}
}

struct ScopedEnv {
	std::wstring name;
	std::wstring prev;
	bool hadPrev = false;

	ScopedEnv(const wchar_t* n, const wchar_t* val) : name(n) {
		const DWORD len = GetEnvironmentVariableW(n, nullptr, 0);
		if (len) {
			prev.resize(len);
			const DWORD got = GetEnvironmentVariableW(n, prev.data(), len);
			if (got && got < len) {
				prev.resize(got);
				hadPrev = true;
			}
		}
		SetEnvironmentVariableW(n, val);
	}
	~ScopedEnv() {
		SetEnvironmentVariableW(name.c_str(), hadPrev ? prev.c_str() : nullptr);
	}
};

DeviceResources CreateWarpResources() {
	DeviceResources resources;
	Check(CreateDXGIFactory2(0, IID_PPV_ARGS(resources._dxgiFactory.put())));
	winrt::com_ptr<IDXGIAdapter1> warp;
	Check(resources._dxgiFactory->EnumWarpAdapter(IID_PPV_ARGS(warp.put())));
	resources._graphicsAdapter = warp.as<IDXGIAdapter4>();

	winrt::com_ptr<ID3D11Device> dev;
	winrt::com_ptr<ID3D11DeviceContext> ctx;
	Check(D3D11CreateDevice(
		warp.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
		dev.put(), nullptr, ctx.put()));
	resources._d3dDevice = dev.as<ID3D11Device5>();
	resources._d3dDC = ctx.as<ID3D11DeviceContext4>();
	return resources;
}

winrt::com_ptr<ID3D11Texture2D> CreateSolidRgba8(
	DeviceResources& resources, uint32_t w, uint32_t h,
	uint8_t r, uint8_t g, uint8_t b, uint8_t a
) {
	std::vector<uint8_t> pixels(size_t(w) * h * 4);
	for (size_t i = 0; i < size_t(w) * h; ++i) {
		pixels[i * 4 + 0] = r;
		pixels[i * 4 + 1] = g;
		pixels[i * 4 + 2] = b;
		pixels[i * 4 + 3] = a;
	}
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = w;
	desc.Height = h;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	D3D11_SUBRESOURCE_DATA init{ pixels.data(), w * 4, 0 };
	winrt::com_ptr<ID3D11Texture2D> tex;
	Check(resources.GetD3DDevice()->CreateTexture2D(&desc, &init, tex.put()));
	return tex;
}

winrt::com_ptr<ID3D11Texture2D> CreateSolidFp16(
	DeviceResources& resources, uint32_t w, uint32_t h,
	float r, float g, float b, float a
) {
	using namespace DirectX::PackedVector;
	std::vector<HALF> pixels(size_t(w) * h * 4);
	const HALF hr = XMConvertFloatToHalf(r);
	const HALF hg = XMConvertFloatToHalf(g);
	const HALF hb = XMConvertFloatToHalf(b);
	const HALF ha = XMConvertFloatToHalf(a);
	for (size_t i = 0; i < size_t(w) * h; ++i) {
		pixels[i * 4 + 0] = hr;
		pixels[i * 4 + 1] = hg;
		pixels[i * 4 + 2] = hb;
		pixels[i * 4 + 3] = ha;
	}
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = w;
	desc.Height = h;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	D3D11_SUBRESOURCE_DATA init{ pixels.data(), w * 8, 0 };
	winrt::com_ptr<ID3D11Texture2D> tex;
	Check(resources.GetD3DDevice()->CreateTexture2D(&desc, &init, tex.put()));
	return tex;
}

std::array<float, 4> ReadCenterRgba8(DeviceResources& resources, ID3D11Texture2D* tex) {
	D3D11_TEXTURE2D_DESC desc{};
	tex->GetDesc(&desc);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> staging;
	Check(resources.GetD3DDevice()->CreateTexture2D(&desc, nullptr, staging.put()));
	resources.GetD3DDC()->CopyResource(staging.get(), tex);
	D3D11_MAPPED_SUBRESOURCE map{};
	Check(resources.GetD3DDC()->Map(staging.get(), 0, D3D11_MAP_READ, 0, &map));
	const uint32_t cx = desc.Width / 2, cy = desc.Height / 2;
	const uint8_t* p = static_cast<const uint8_t*>(map.pData) + cy * map.RowPitch + cx * 4;
	std::array<float, 4> out{ p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f };
	resources.GetD3DDC()->Unmap(staging.get(), 0);
	return out;
}

std::array<float, 4> ReadCenterFp16(DeviceResources& resources, ID3D11Texture2D* tex) {
	using namespace DirectX::PackedVector;
	D3D11_TEXTURE2D_DESC desc{};
	tex->GetDesc(&desc);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> staging;
	Check(resources.GetD3DDevice()->CreateTexture2D(&desc, nullptr, staging.put()));
	resources.GetD3DDC()->CopyResource(staging.get(), tex);
	D3D11_MAPPED_SUBRESOURCE map{};
	Check(resources.GetD3DDC()->Map(staging.get(), 0, D3D11_MAP_READ, 0, &map));
	const uint32_t cx = desc.Width / 2, cy = desc.Height / 2;
	const HALF* p = reinterpret_cast<const HALF*>(static_cast<const uint8_t*>(map.pData) + cy * map.RowPitch) + cx * 4;
	std::array<float, 4> out{
		XMConvertHalfToFloat(p[0]), XMConvertHalfToFloat(p[1]),
		XMConvertHalfToFloat(p[2]), XMConvertHalfToFloat(p[3])
	};
	resources.GetD3DDC()->Unmap(staging.get(), 0);
	return out;
}

struct ZeroGuidanceBundle {
	winrt::com_ptr<ID3D11Texture2D> motion;
	winrt::com_ptr<ID3D11Texture2D> depth;
	winrt::com_ptr<ID3D11Texture2D> confidence;

	static ZeroGuidanceBundle Create(DeviceResources& resources, uint32_t w, uint32_t h) {
		ZeroGuidanceBundle b;
		auto makeTex = [&](DXGI_FORMAT fmt, uint32_t bpp, uint8_t fillByte) {
			std::vector<uint8_t> data(size_t(w) * h * bpp, fillByte);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
			d.Format = fmt; d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
			D3D11_SUBRESOURCE_DATA init{ data.data(), w * bpp, 0 };
			winrt::com_ptr<ID3D11Texture2D> t;
			Check(resources.GetD3DDevice()->CreateTexture2D(&d, &init, t.put()));
			return t;
		};
		b.motion = makeTex(DXGI_FORMAT_R16G16_FLOAT, 4, 0);
		b.depth = makeTex(DXGI_FORMAT_R32_FLOAT, 4, 0);
		b.confidence = makeTex(DXGI_FORMAT_R8_UNORM, 1, 255);
		return b;
	}

	FrameGuidanceView MakeView(uint32_t w, uint32_t h, FrameGuidanceFrameId frameId) const {
		FrameGuidanceMetadata meta{};
		meta.frameId = frameId;
		meta.captureSequence = frameId;
		meta.resourceGeneration = 1;
		meta.sourceExtent = { w, h };
		meta.validRegion = { 0, 0, w, h };
		meta.valid = true;
		meta.isZero = true;
		FrameGuidanceView v{};
		v.motion = { motion.get(), DXGI_FORMAT_R16G16_FLOAT, meta };
		v.depth = { depth.get(), DXGI_FORMAT_R32_FLOAT, meta };
		v.confidence = { confidence.get(), DXGI_FORMAT_R8_UNORM, meta };
		return v;
	}
};

EffectOption MakeDlssNrOption(int multiPass = 1, float intensity = 1.0f, int style = 0) {
	EffectOption opt;
	opt.name = "DLSSNR\\DLSSNR_AI_Filter";
	opt.parameters["multiPass"] = static_cast<float>(multiPass);
	opt.parameters["processingMode"] = 0.0f; // EveryFrame
	opt.parameters["inputResolutionPercent"] = 100.0f;
	opt.parameters["resolutionControl"] = 1.0f; // manual
	opt.parameters["opticalFlowMethod"] = 0.0f; // None
	opt.parameters["antiFlicker"] = 0.0f;
	opt.parameters["intensity"] = intensity;
	opt.parameters["style"] = static_cast<float>(style);
	if (multiPass >= 2) {
		opt.parameters["pass2Intensity"] = intensity;
		opt.parameters["pass2Style"] = static_cast<float>(style);
	}
	if (multiPass >= 3) {
		opt.parameters["pass3Intensity"] = intensity;
		opt.parameters["pass3Style"] = static_cast<float>(style);
	}
	return opt;
}

void AttachMockStatsSink(const wchar_t* dllName, MockStats& sink) {
	HMODULE mod = GetModuleHandleW(dllName);
	Require(mod != nullptr, "mock DLL should be loaded");
	auto setSink = reinterpret_cast<SetSinkFn>(GetProcAddress(mod, "MockExternalNgx_SetExternalStatsSink"));
	Require(setSink != nullptr, "MockExternalNgx_SetExternalStatsSink export");
	setSink(&sink);
}

void TestSinglePassLiveResizeAndUnload(DeviceResources& resources, const fs::path& mockDll) {
	std::cout << "[Test 1/4/5/6] Single-pass SDR + Live params + Resize + Clean Shutdown1/FreeLibrary...\n";
	ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", mockDll.c_str());

	NgxD3D12Core ngxCore;
	auto input = CreateSolidRgba8(resources, 64, 64, 102, 102, 102, 255); // ~0.40
	auto output = CreateSolidRgba8(resources, 64, 64, 0, 0, 0, 255);
	auto guidance = ZeroGuidanceBundle::Create(resources, 64, 64);

	MockStats stats{};
	{
		EffectOption opt = MakeDlssNrOption(1, 1.0f, 0);
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", opt, resources, ngxCore, input.get(), output.get(), false);
		Require(res.recognized && res.backend != nullptr && res.error == ScalingError::NoError,
			"CreateNativeEffectBackend single-pass SDR succeeded");
		Require(ngxCore.Device() == nullptr, "NgxD3D12Core must NOT be acquired on non-NVIDIA");

		AttachMockStatsSink(L"mock_external_ngx.dll", stats);
		Require(stats.initCount == 1 && stats.createCount == 1 && stats.liveFeatures == 1, "mock init/create counts");
		Require(stats.sawResourceReleaseCallback == 0, "External runtime must NOT receive NVIDIA ResourceReleaseCallback");

		auto zview1 = guidance.MakeView(64, 64, 1);
		NativeEffectDrawContext ctx1{
			.input = input.get(),
			.output = output.get(),
			.frameId = 1,
			.inputRevision = 1,
			.inputHistoryRevision = 1,
			.isNewCaptureFrame = true,
			.frameGuidance = zview1,
			.zeroFrameGuidance = zview1
		};

		Require(res.backend->Draw(ctx1), "Draw frame 1 succeeded");
		Require(res.backend->IsDlssNrProcessing(), "DLSSNR reports processing active");
		Require(stats.evaluateCount == 1, "EvaluateFeature called once");

		const auto px1 = ReadCenterRgba8(resources, output.get());
		// Input ~0.40 -> expected R ~0.48 (+0.08*1.0), G ~0.44 (+0.04*1), B ~0.38 (-0.02*1.0)
		Require(std::abs(px1[0] - 0.48f) < 0.02f, "Frame 1 R channel matches CS output");
		Require(std::abs(px1[1] - 0.44f) < 0.02f, "Frame 1 G channel matches CS output");
		Require(std::abs(px1[2] - 0.38f) < 0.02f, "Frame 1 B channel matches CS output");

		// Live parameter edit (intensity=2.0, style=2 -> R +0.16, G +0.12, B -0.04)
		opt.parameters["intensity"] = 2.0f;
		opt.parameters["style"] = 2.0f;
		const std::vector<std::string> edited{ "intensity", "style" };
		Require(res.backend->ApplyLiveParameters(opt, edited), "ApplyLiveParameters succeeded");

		auto zview2 = guidance.MakeView(64, 64, 2);
		NativeEffectDrawContext ctx2{
			.input = input.get(),
			.output = output.get(),
			.frameId = 2,
			.inputRevision = 2,
			.inputHistoryRevision = 1,
			.isNewCaptureFrame = true,
			.frameGuidance = zview2,
			.zeroFrameGuidance = zview2
		};
		Require(res.backend->Draw(ctx2), "Draw frame 2 after live edit succeeded");
		Require(stats.evaluateCount == 2, "EvaluateFeature called twice");
		Require(std::abs(stats.lastIntensity - 2.0f) < 1e-4f && stats.lastStyle == 2,
			"Live parameter edits propagated to external runtime");
		const auto px2 = ReadCenterRgba8(resources, output.get());
		Require(std::abs(px2[0] - 0.56f) < 0.02f, "Frame 2 R channel reflects live intensity=2.0");
		Require(std::abs(px2[1] - 0.52f) < 0.02f, "Frame 2 G channel reflects live style=2");

		// Resize 64x64 -> 96x64 (DLSSNRMultiPass::Resize resets _filter -> unloads & reloads DLL cleanly)
		auto input2 = CreateSolidRgba8(resources, 96, 64, 102, 102, 102, 255);
		auto output2 = CreateSolidRgba8(resources, 96, 64, 0, 0, 0, 255);
		auto guidance2 = ZeroGuidanceBundle::Create(resources, 96, 64);
		Require(res.backend->Resize(resources, input2.get(), output2.get()), "Resize 96x64 succeeded");
		Require(stats.shutdownCount == 1 && stats.liveFeatures == 0 && stats.liveParameters == 0,
			"Pre-Resize session shut down cleanly before reloading");
		stats = {};
		AttachMockStatsSink(L"mock_external_ngx.dll", stats);
		Require(stats.lastWidth == 96 && stats.lastHeight == 64, "CreateFeature received resized 96x64 extent");

		auto zview3 = guidance2.MakeView(96, 64, 3);
		NativeEffectDrawContext ctx3{
			.input = input2.get(),
			.output = output2.get(),
			.frameId = 3,
			.inputRevision = 3,
			.inputHistoryRevision = 1,
			.isNewCaptureFrame = true,
			.frameGuidance = zview3,
			.zeroFrameGuidance = zview3
		};
		Require(res.backend->Draw(ctx3), "Draw frame 3 after Resize succeeded");
		const auto px3 = ReadCenterRgba8(resources, output2.get());
		Require(std::abs(px3[0] - 0.56f) < 0.02f, "Resized output R channel valid");
	}

	// Backend destroyed -> Shutdown1 + FreeLibrary must have completed with 0 leaks.
	Require(GetModuleHandleW(L"mock_external_ngx.dll") == nullptr, "External DLL cleanly unloaded via FreeLibrary");
	Require(stats.shutdownCount == 1, "Shutdown1 invoked once on teardown");
	Require(stats.liveFeatures == 0 && stats.liveParameters == 0, "Zero leaked features or parameter blocks");
	std::cout << "  PASS\n";
}

void TestThreePassChain(DeviceResources& resources, const fs::path& mockDll) {
	std::cout << "[Test 2] 3-pass serial chain SDR...\n";
	ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", mockDll.c_str());

	NgxD3D12Core ngxCore;
	auto input = CreateSolidRgba8(resources, 64, 64, 77, 77, 77, 255); // ~0.30
	auto output = CreateSolidRgba8(resources, 64, 64, 0, 0, 0, 255);
	auto guidance = ZeroGuidanceBundle::Create(resources, 64, 64);

	MockStats stats{};
	{
		EffectOption opt = MakeDlssNrOption(3, 1.0f, 0);
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", opt, resources, ngxCore, input.get(), output.get(), false);
		Require(res.recognized && res.backend != nullptr, "3-pass CreateNativeEffectBackend succeeded");
		AttachMockStatsSink(L"mock_external_ngx.dll", stats);
		Require(stats.createCount == 3 && stats.liveFeatures == 3, "3 features created");

		auto zview = guidance.MakeView(64, 64, 1);
		NativeEffectDrawContext ctx{
			.input = input.get(),
			.output = output.get(),
			.frameId = 1,
			.inputRevision = 1,
			.inputHistoryRevision = 1,
			.isNewCaptureFrame = true,
			.frameGuidance = zview,
			.zeroFrameGuidance = zview
		};

		Require(res.backend->Draw(ctx), "3-pass Draw succeeded");
		Require(stats.evaluateCount == 3, "3-pass invoked EvaluateFeature 3 times");
		const auto px = ReadCenterRgba8(resources, output.get());
		// 3 serial passes: 0.30 + 3*0.08 = 0.54 R, 0.30 + 3*0.04 = 0.42 G
		Require(std::abs(px[0] - 0.54f) < 0.03f, "3-pass cumulative R matches 3x delta");
		Require(std::abs(px[1] - 0.42f) < 0.03f, "3-pass cumulative G matches 3x delta");
	}
	Require(GetModuleHandleW(L"mock_external_ngx.dll") == nullptr, "3-pass DLL cleanly unloaded");
	Require(stats.liveFeatures == 0 && stats.liveParameters == 0 && stats.shutdownCount == 1, "3-pass clean teardown");
	std::cout << "  PASS\n";
}

void TestHdrFp16(DeviceResources& resources, const fs::path& mockDll) {
	std::cout << "[Test 3] Native HDR FP16 path...\n";
	ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", mockDll.c_str());

	NgxD3D12Core ngxCore;
	auto input = CreateSolidFp16(resources, 64, 64, 0.5f, 0.5f, 0.5f, 1.0f);
	auto output = CreateSolidFp16(resources, 64, 64, 0.0f, 0.0f, 0.0f, 1.0f);
	auto guidance = ZeroGuidanceBundle::Create(resources, 64, 64);

	MockStats stats{};
	{
		EffectOption opt = MakeDlssNrOption(1, 1.0f, 0);
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", opt, resources, ngxCore, input.get(), output.get(), true);
		Require(res.recognized && res.backend != nullptr, "HDR FP16 CreateNativeEffectBackend succeeded");
		AttachMockStatsSink(L"mock_external_ngx.dll", stats);

		auto zview = guidance.MakeView(64, 64, 1);
		NativeEffectDrawContext ctx{
			.input = input.get(),
			.output = output.get(),
			.frameId = 1,
			.inputRevision = 1,
			.inputHistoryRevision = 1,
			.isNewCaptureFrame = true,
			.frameGuidance = zview,
			.zeroFrameGuidance = zview
		};

		Require(res.backend->Draw(ctx), "HDR FP16 Draw succeeded");
		Require(stats.evaluateCount == 1, "HDR FP16 EvaluateFeature called");
		const auto px = ReadCenterFp16(resources, output.get());
		Require(std::isfinite(px[0]) && std::isfinite(px[1]) && std::isfinite(px[2]), "HDR FP16 pixels finite");
		Require(px[0] > 0.55f && px[2] < 0.49f, "HDR FP16 output measurably enhanced by external CS");
	}
	Require(GetModuleHandleW(L"mock_external_ngx.dll") == nullptr, "HDR FP16 DLL cleanly unloaded");
	Require(stats.liveFeatures == 0 && stats.liveParameters == 0 && stats.shutdownCount == 1, "HDR FP16 clean teardown");
	std::cout << "  PASS\n";
}

void TestAutoExtractAndEnvVars(DeviceResources& resources, const fs::path& exeDir, const fs::path& mockDll, const fs::path& mockExtractor) {
	std::cout << "[Test 7] Atomic first-run weight extraction + pre-DllMain env vars...\n";
	const fs::path amdDir = exeDir / L"dlssnr-amd";
	const fs::path cacheRoot = exeDir / L"auto-extract-cache";
	const fs::path modelDir = cacheRoot / L"models";
	const fs::path markerFile = cacheRoot / L"extractor_calls.txt";
	std::error_code ec;
	fs::remove_all(amdDir, ec);
	fs::remove_all(cacheRoot, ec);
	fs::create_directories(amdDir, ec);

	const fs::path coreDll = amdDir / L"dlssnr_core.dll";
	const fs::path extractorDst = amdDir / L"dlssnr_extract_model.exe";
	const fs::path fakeSourceNvidiaDll = exeDir / L"nvngx_dlssnr.dll";
	fs::copy_file(mockDll, coreDll, fs::copy_options::overwrite_existing);
	fs::copy_file(mockExtractor, extractorDst, fs::copy_options::overwrite_existing);
	{
		std::ofstream f(fakeSourceNvidiaDll, std::ios::binary);
		f << "MOCK_SOURCE_NVIDIA_DLL";
	}

	const auto cleanupFiles = wil::scope_exit([&] {
		std::error_code cec;
		fs::remove_all(amdDir, cec);
		fs::remove_all(cacheRoot, cec);
		fs::remove(fakeSourceNvidiaDll, cec);
	});

	ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", coreDll.c_str());
	ScopedEnv envModel(L"MAGPIE_DLSSNR_AMD_MODEL_DIR", modelDir.c_str());
	ScopedEnv envShader(L"MAGPIE_DLSSNR_AMD_SHADER_DIR", nullptr);
	ScopedEnv envCache(L"MAGPIE_DLSSNR_AMD_CACHE_DIR", nullptr);
	ScopedEnv envMarker(L"MOCK_EXTRACT_LOG_FILE", markerFile.c_str());

	NgxD3D12Core ngxCore;
	auto input = CreateSolidRgba8(resources, 32, 32, 100, 100, 100, 255);
	auto output = CreateSolidRgba8(resources, 32, 32, 0, 0, 0, 255);

	// First run: CC_SMALL_FP8.bin missing -> extractor runs atomically before LoadLibraryExW.
	MockStats stats{};
	{
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", MakeDlssNrOption(), resources, ngxCore, input.get(), output.get(), false);
		Require(res.recognized && res.backend != nullptr, "First run with auto-extract succeeded");
		AttachMockStatsSink(L"dlssnr_core.dll", stats);
		Require(stats.sawShaderDirEnvAtAttach == 1, "MAGPIE_DLSSNR_AMD_SHADER_DIR set BEFORE DllMain");
		Require(stats.sawModelDirEnvAtAttach == 1, "MAGPIE_DLSSNR_AMD_MODEL_DIR set BEFORE DllMain");
		Require(stats.sawCacheDirEnvAtAttach == 1, "MAGPIE_DLSSNR_AMD_CACHE_DIR set BEFORE DllMain");
		Require(fs::is_regular_file(modelDir / L"CC_SMALL_FP8.bin"), "CC_SMALL_FP8.bin committed atomically");

		// Verify no staging temp directories were left behind.
		for (const auto& entry : fs::directory_iterator(modelDir)) {
			Require(entry.path().filename().wstring().rfind(L".extract-tmp-", 0) != 0,
				"Staging directory cleaned up after atomic move");
		}
	}
	Require(GetModuleHandleW(L"dlssnr_core.dll") == nullptr, "dlssnr_core.dll unloaded");

	// Second run: CC_SMALL_FP8.bin already present -> extractor must NOT be invoked again.
	{
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", MakeDlssNrOption(), resources, ngxCore, input.get(), output.get(), false);
		Require(res.recognized && res.backend != nullptr, "Second run reused cached CC_SMALL_FP8.bin");
	}
	{
		std::ifstream in(markerFile);
		std::string line;
		int count = 0;
		while (std::getline(in, line)) {
			if (!line.empty()) ++count;
		}
		Require(count == 1, "Extractor ran exactly once across two sessions");
	}

	// Failure case: delete cached model + force extractor to fail -> ModelExtractFailed + no partial file.
	fs::remove(modelDir / L"CC_SMALL_FP8.bin", ec);
	{
		ScopedEnv envFail(L"MOCK_EXTRACT_FORCE_FAIL", L"1");
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", MakeDlssNrOption(), resources, ngxCore, input.get(), output.get(), false);
		Require(res.backend == nullptr, "Failed extraction blocks initialization");
		Require(res.dlssNrFailure.reason == DlssNrReason::ModelExtractFailed, "Typed ModelExtractFailed reason");
		Require(!fs::exists(modelDir / L"CC_SMALL_FP8.bin"), "No partial CC_SMALL_FP8.bin left after failure");
	}
	std::cout << "  PASS\n";
}

void TestNegativeCasesAndNvidiaIsolation(DeviceResources& resources, const fs::path& exeDir, const fs::path& missingExportsDll) {
	std::cout << "[Test 8/9] Negative cases (missing DLL, missing exports, NVIDIA DLL rejection, unsupported adapter) + NVIDIA 0x10DE isolation...\n";
	NgxD3D12Core ngxCore;
	auto input = CreateSolidRgba8(resources, 32, 32, 100, 100, 100, 255);
	auto output = CreateSolidRgba8(resources, 32, 32, 0, 0, 0, 255);

	// 8a. Missing DLL -> LibraryMissing
	{
		const fs::path missing = exeDir / L"does_not_exist_dlssnr_core.dll";
		ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", missing.c_str());
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", MakeDlssNrOption(), resources, ngxCore, input.get(), output.get(), false);
		Require(res.backend == nullptr && res.dlssNrFailure.reason == DlssNrReason::LibraryMissing,
			"Missing DLL maps to LibraryMissing");
	}

	// 8b. Missing required exports -> MissingExports + DLL unloaded
	{
		ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", missingExportsDll.c_str());
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", MakeDlssNrOption(), resources, ngxCore, input.get(), output.get(), false);
		Require(res.backend == nullptr && res.dlssNrFailure.reason == DlssNrReason::MissingExports,
			"Incomplete exports map to MissingExports");
		Require(GetModuleHandleW(L"mock_missing_exports.dll") == nullptr, "Missing-exports DLL unloaded");
	}

	// 8c. Pointing external DLL at <exe_dir>\nvngx_dlssnr.dll -> refused BEFORE LoadLibraryExW
	{
		const fs::path nvidiaPath = exeDir / L"nvngx_dlssnr.dll";
		{
			std::ofstream f(nvidiaPath, std::ios::binary);
			f << "NOT_A_VALID_PE";
		}
		const auto rm = wil::scope_exit([&] { std::error_code ec; fs::remove(nvidiaPath, ec); });
		ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", nvidiaPath.c_str());
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", MakeDlssNrOption(), resources, ngxCore, input.get(), output.get(), false);
		Require(res.backend == nullptr && res.dlssNrFailure.reason == DlssNrReason::Compatibility,
			"NVIDIA nvngx_dlssnr.dll rejected before LoadLibraryExW on non-NVIDIA");
		Require(GetModuleHandleW(L"nvngx_dlssnr.dll") == nullptr, "nvngx_dlssnr.dll was never loaded");
	}

	// 8d. Non-AMD/non-NVIDIA (WARP) without MAGPIE_DLSSNR_EXTERNAL_DLL -> UnsupportedAdapter
	{
		ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", nullptr);
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", MakeDlssNrOption(), resources, ngxCore, input.get(), output.get(), false);
		Require(res.backend == nullptr && res.dlssNrFailure.reason == DlssNrReason::UnsupportedAdapter,
			"WARP without override maps cleanly to UnsupportedAdapter");
	}

	// 9. Hardware NVIDIA adapter (if present on host) MUST ALWAYS stay on NVIDIA path even if MAGPIE_DLSSNR_EXTERNAL_DLL is set.
	{
		ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", missingExportsDll.c_str());
		winrt::com_ptr<IDXGIFactory4> factory;
		Check(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())));
		for (UINT i = 0;; ++i) {
			winrt::com_ptr<IDXGIAdapter1> adapter;
			if (FAILED(factory->EnumAdapters1(i, adapter.put()))) break;
			DXGI_ADAPTER_DESC1 desc{};
			if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x10DE) {
				bool unsupported = true;
				const bool useExternal = ShouldUseExternalDlssNr(adapter.get(), exeDir, unsupported);
				Require(!useExternal && !unsupported,
					"NVIDIA 0x10DE adapter must ALWAYS stay on built-in NVIDIA runtime");
				std::wcout << L"  Verified NVIDIA 0x10DE isolation on host GPU: " << desc.Description << L'\n';
				break;
			}
		}
	}
	std::cout << "  PASS\n";
}

void TestPinnedVtableHookRuntime(DeviceResources& resources, const fs::path& pinnedDll) {
	std::cout << "[Test 10] Pinned D3D12-vtable-hooking external DLL stays mapped across Resize/re-init with zero refcount drift...\n";
	ScopedEnv envDll(L"MAGPIE_DLSSNR_EXTERNAL_DLL", pinnedDll.c_str());

	NgxD3D12Core ngxCore;
	auto input64 = CreateSolidRgba8(resources, 64, 64, 102, 102, 102, 255);
	auto output64 = CreateSolidRgba8(resources, 64, 64, 0, 0, 0, 255);
	auto guidance64 = ZeroGuidanceBundle::Create(resources, 64, 64);

	auto input96 = CreateSolidRgba8(resources, 96, 64, 102, 102, 102, 255);
	auto output96 = CreateSolidRgba8(resources, 96, 64, 0, 0, 0, 255);
	auto guidance96 = ZeroGuidanceBundle::Create(resources, 96, 64);

	MockStats stats{};
	HMODULE initialModule = nullptr;

	// Session 1: Create -> Draw 64x64 -> Resize 96x64 -> Draw 96x64 -> Teardown.
	{
		EffectOption opt = MakeDlssNrOption(1, 1.0f, 0);
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", opt, resources, ngxCore, input64.get(), output64.get(), false);
		Require(res.recognized && res.backend != nullptr && res.error == ScalingError::NoError,
			"Pinned runtime session 1 init succeeded");

		initialModule = GetModuleHandleW(L"mock_pinned_external_ngx.dll");
		Require(initialModule != nullptr, "Pinned DLL loaded");
		AttachMockStatsSink(L"mock_pinned_external_ngx.dll", stats);
		Require(stats.initCount == 1 && stats.shutdownCount == 0 && stats.liveFeatures == 1,
			"Pinned runtime initial counts");

		auto z1 = guidance64.MakeView(64, 64, 1);
		NativeEffectDrawContext ctx1{
			.input = input64.get(), .output = output64.get(),
			.frameId = 1, .inputRevision = 1, .inputHistoryRevision = 1,
			.isNewCaptureFrame = true, .frameGuidance = z1, .zeroFrameGuidance = z1
		};
		Require(res.backend->Draw(ctx1), "Pinned runtime Draw 64x64 succeeded");
		const auto px1 = ReadCenterRgba8(resources, output64.get());
		Require(std::abs(px1[0] - 0.48f) < 0.02f && std::abs(px1[1] - 0.44f) < 0.02f,
			"Pinned runtime 64x64 output matches CS");

		// Resize destroys and recreates DlssNrExternalSession; pinned DLL must stay mapped at same HMODULE.
		Require(res.backend->Resize(resources, input96.get(), output96.get()),
			"Pinned runtime Resize 96x64 succeeded");
		Require(GetModuleHandleW(L"mock_pinned_external_ngx.dll") == initialModule,
			"Pinned DLL remained mapped at same base across Resize");
		Require(stats.initCount == 2 && stats.shutdownCount == 1 && stats.liveFeatures == 1,
			"Pinned runtime Resize balanced Shutdown1 + Init_Ext");

		auto z2 = guidance96.MakeView(96, 64, 2);
		NativeEffectDrawContext ctx2{
			.input = input96.get(), .output = output96.get(),
			.frameId = 2, .inputRevision = 2, .inputHistoryRevision = 1,
			.isNewCaptureFrame = true, .frameGuidance = z2, .zeroFrameGuidance = z2
		};
		Require(res.backend->Draw(ctx2), "Pinned runtime Draw 96x64 after Resize succeeded");
		const auto px2 = ReadCenterRgba8(resources, output96.get());
		Require(std::abs(px2[0] - 0.48f) < 0.02f && std::abs(px2[1] - 0.44f) < 0.02f,
			"Pinned runtime 96x64 output matches CS");
	}

	Require(GetModuleHandleW(L"mock_pinned_external_ngx.dll") == initialModule,
		"Pinned DLL MUST stay mapped after session teardown");
	Require(stats.initCount == 2 && stats.shutdownCount == 2 && stats.liveFeatures == 0 && stats.liveParameters == 0,
		"Pinned runtime teardown cleaned features/params and called Shutdown1");

	// Repeated re-init/teardown cycles: verify idempotency and zero refcount drift.
	for (uint32_t cycle = 0; cycle < 3; ++cycle) {
		EffectOption opt = MakeDlssNrOption(1, 1.0f, 0);
		auto res = CreateNativeEffectBackend("DLSSNR\\DLSSNR_AI_Filter", opt, resources, ngxCore, input64.get(), output64.get(), false);
		Require(res.recognized && res.backend != nullptr, "Pinned runtime repeat cycle init succeeded");
		Require(GetModuleHandleW(L"mock_pinned_external_ngx.dll") == initialModule,
			"Pinned DLL handle unchanged on repeat cycle");

		auto z = guidance64.MakeView(64, 64, 10 + cycle);
		NativeEffectDrawContext ctx{
			.input = input64.get(), .output = output64.get(),
			.frameId = 10 + cycle, .inputRevision = 10 + cycle, .inputHistoryRevision = 1,
			.isNewCaptureFrame = true, .frameGuidance = z, .zeroFrameGuidance = z
		};
		Require(res.backend->Draw(ctx), "Pinned runtime repeat cycle Draw succeeded");
		const auto px = ReadCenterRgba8(resources, output64.get());
		Require(std::abs(px[0] - 0.48f) < 0.02f, "Pinned runtime repeat cycle output valid");
	}

	Require(GetModuleHandleW(L"mock_pinned_external_ngx.dll") == initialModule,
		"Pinned DLL stays mapped after 5 total Init/Shutdown cycles");
	Require(stats.initCount == 5 && stats.shutdownCount == 5 && stats.liveFeatures == 0 && stats.liveParameters == 0,
		"Pinned runtime exact Init/Shutdown parity with zero leaks");
	// Extra FreeLibrary on a Windows-pinned module is a safe no-op and must not unmap it.
	Require(FreeLibrary(initialModule) != 0, "FreeLibrary on pinned module returns TRUE");
	Require(GetModuleHandleW(L"mock_pinned_external_ngx.dll") == initialModule,
		"Pinned DLL remains mapped even after extra FreeLibrary probe");
	std::cout << "  PASS\n";
}

} // namespace

int main() {
	winrt::init_apartment();
	const fs::path exeDir = Win32Helper::GetExePath().parent_path();
	Logger::Get().Initialize(spdlog::level::info, (exeDir / L"ExternalDlssNrRuntimeTests.log").c_str(), 10000000, 1);

	const fs::path mockDll = exeDir / L"mock_external_ngx.dll";
	const fs::path missingExportsDll = exeDir / L"mock_missing_exports.dll";
	const fs::path pinnedDll = exeDir / L"mock_pinned_external_ngx.dll";
	const fs::path mockExtractor = exeDir / L"mock_extract_model.exe";
	Require(fs::is_regular_file(mockDll), "mock_external_ngx.dll present beside test exe");
	Require(fs::is_regular_file(missingExportsDll), "mock_missing_exports.dll present beside test exe");
	Require(fs::is_regular_file(pinnedDll), "mock_pinned_external_ngx.dll present beside test exe");
	Require(fs::is_regular_file(mockExtractor), "mock_extract_model.exe present beside test exe");

	DeviceResources resources = CreateWarpResources();
	TestSinglePassLiveResizeAndUnload(resources, mockDll);
	TestThreePassChain(resources, mockDll);
	TestHdrFp16(resources, mockDll);
	TestAutoExtractAndEnvVars(resources, exeDir, mockDll, mockExtractor);
	TestNegativeCasesAndNvidiaIsolation(resources, exeDir, missingExportsDll);
	TestPinnedVtableHookRuntime(resources, pinnedDll);

	Logger::Get().Flush();
	std::cout << "ALL ExternalDlssNrRuntimeTests PASSED.\n";
	return 0;
}
