#include "pch.h"
#include "NvidiaVfxImageBackend.h"
#include "NvidiaVfxRuntime.h"
#include "NvidiaVfxFrameGenerator.h"
#include "NvidiaVfxParameters.h"
#include "NvidiaVfxTrueHdrParameters.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "BackendDescriptorStore.h"
#include "HdrSurfaceAdapter.h"
#include "Logger.h"
#ifdef MP_ENABLE_NVIDIA_VFX
#include <nvVFXUpscale.h>
#include <nvVFXTrueHDR.h>
#include <nvVFXVideoSuperRes.h>
#endif

namespace Magpie {
#ifdef MP_ENABLE_NVIDIA_VFX

namespace {
struct BicubicAdaptationConstants {
	float inputSize[2];
	float inputPt[2];
	float outputPt[2];
	uint32_t outputSize[2];
};
static_assert(sizeof(BicubicAdaptationConstants) == 32);

// 1-pass Catmull-Rom / Bicubic (B = 0, C = 0.5; Keys a = -0.5) matching Magpie's Bicubic.hlsl.
constexpr char UPSCALE_BICUBIC_CS[] = R"(
cbuffer BicubicParams : register(b0) {
	float2 inputSize;
	float2 inputPt;
	float2 outputPt;
	uint2 outputSize;
};
Texture2D<float4> srcTex : register(t0);
RWTexture2D<unorm float4> dstTex : register(u0);
SamplerState linearClamp : register(s0);

float4 CatmullRomWeights(float f) {
	float f2 = f * f;
	float f3 = f2 * f;
	return float4(
		-0.5 * f3 + f2 - 0.5 * f,
		 1.5 * f3 - 2.5 * f2 + 1.0,
		-1.5 * f3 + 2.0 * f2 + 0.5 * f,
		 0.5 * f3 - 0.5 * f2
	);
}

[numthreads(16, 16, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= outputSize.x || id.y >= outputSize.y) return;

	float2 pos = (float2(id.xy) + 0.5) * outputPt * inputSize;
	int2 i1 = int2(floor(pos - 0.5));
	float2 pos1 = float2(i1) + 0.5;
	float2 f = pos - pos1;

	float4 wx = CatmullRomWeights(f.x);
	float4 wy = CatmullRomWeights(f.y);

	float2 uv1 = pos1 * inputPt;
	float2 uv0 = uv1 - inputPt;
	float2 uv3 = uv1 + 2.0 * inputPt;

	float uxSum = wx.y + wx.z;
	float uMid = uv1.x + (wx.z / uxSum) * inputPt.x;

	float vySum = wy.y + wy.z;
	float vMid = uv1.y + (wy.z / vySum) * inputPt.y;

	int2 maxCoord = int2(inputSize) - int2(1, 1);
	int2 c0 = clamp(i1 - int2(1, 1), int2(0, 0), maxCoord);
	int2 c3 = clamp(i1 + int2(2, 2), int2(0, 0), maxCoord);

	float3 top = srcTex.Load(int3(c0, 0)).rgb * wx.x
		+ srcTex.SampleLevel(linearClamp, float2(uMid, uv0.y), 0.0).rgb * uxSum
		+ srcTex.Load(int3(c3.x, c0.y, 0)).rgb * wx.w;

	float3 mid = srcTex.SampleLevel(linearClamp, float2(uv0.x, vMid), 0.0).rgb * wx.x
		+ srcTex.SampleLevel(linearClamp, float2(uMid, vMid), 0.0).rgb * uxSum
		+ srcTex.SampleLevel(linearClamp, float2(uv3.x, vMid), 0.0).rgb * wx.w;

	float3 bot = srcTex.Load(int3(c0.x, c3.y, 0)).rgb * wx.x
		+ srcTex.SampleLevel(linearClamp, float2(uMid, uv3.y), 0.0).rgb * uxSum
		+ srcTex.Load(int3(c3, 0)).rgb * wx.w;

	float3 color = top * wy.x + mid * vySum + bot * wy.w;
	dstTex[id.xy] = float4(saturate(color), 1.0);
}
)";
}

struct NvidiaVfxImageBackend::Impl {
	DeviceResources* resources = nullptr;
	NvidiaVfxSession session;
	BackendDescriptorStore descriptors;
	HdrSurfaceAdapter adapter;
	winrt::com_ptr<ID3D11Texture2D> packedHdr;
	winrt::com_ptr<ID3D11Texture2D> nativeUpscale;
	ID3D11ShaderResourceView* nativeUpscaleSrv = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> adaptationShader;
	winrt::com_ptr<ID3D11Buffer> adaptationConstants;
	ID3D11SamplerState* adaptationSampler = nullptr;
	winrt::com_ptr<ID3D11Texture2D> adaptationFallback;
	ID3D11UnorderedAccessView* adaptationFallbackUav = nullptr;
	ID3D11Texture2D* adaptationCachedOutput = nullptr;
	ID3D11UnorderedAccessView* adaptationCachedUav = nullptr;
	bool adaptationDirectUav = false;
	NvidiaVfxImageKind kind = NvidiaVfxImageKind::Vsr;
	EffectOption settings;
	uint32_t inputWidth = 0, inputHeight = 0, outputWidth = 0, outputHeight = 0;
	DXGI_FORMAT inputFormat = DXGI_FORMAT_UNKNOWN, outputFormat = DXGI_FORMAT_UNKNOWN;
	bool usable = true;
	bool hasCudaOutput = false;
	uint64_t parameterRevision = 0;
	static constexpr const char* hdrSelectors[] = {
		NVVFXTRUEHDR_CONTRAST, NVVFXTRUEHDR_SATURATION, NVVFXTRUEHDR_MIDDLE_GRAY,
		NVVFXTRUEHDR_LUMINANCE, NVVFXTRUEHDR_DEBANDING_OFF
	};
	bool InitializeAdaptation(ID3D11Texture2D* output, const D3D11_TEXTURE2D_DESC& out,
		uint32_t nativeWidth, uint32_t nativeHeight) noexcept {
		auto* device = resources->GetD3DDevice();
		nativeUpscale = DirectXHelper::CreateTexture2D(device, DXGI_FORMAT_R8G8B8A8_UNORM,
			nativeWidth, nativeHeight, D3D11_BIND_SHADER_RESOURCE);
		descriptors.Initialize(device);
		if (!nativeUpscale) return false;
		nativeUpscaleSrv = descriptors.GetShaderResourceView(nativeUpscale.get());
		if (!nativeUpscaleSrv) return false;

		winrt::com_ptr<ID3DBlob> blob;
		if (!DirectXHelper::CompileComputeShader(UPSCALE_BICUBIC_CS, "Main", blob.put(),
			"NvidiaVfxUpscaleBicubic", nullptr, {}, true) ||
			FAILED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(),
				nullptr, adaptationShader.put()))) {
			return false;
		}
		adaptationSampler = resources->GetSampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP);
		if (!adaptationSampler) return false;

		const BicubicAdaptationConstants params{
			{ float(nativeWidth), float(nativeHeight) },
			{ 1.f / float(nativeWidth), 1.f / float(nativeHeight) },
			{ 1.f / float(out.Width), 1.f / float(out.Height) },
			{ out.Width, out.Height }
		};
		const D3D11_BUFFER_DESC cbDesc{
			.ByteWidth = sizeof(params),
			.Usage = D3D11_USAGE_IMMUTABLE,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER
		};
		const D3D11_SUBRESOURCE_DATA initData{ .pSysMem = &params };
		if (FAILED(device->CreateBuffer(&cbDesc, &initData, adaptationConstants.put()))) {
			return false;
		}

		if (out.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
			if (ID3D11UnorderedAccessView* uav = descriptors.GetUnorderedAccessView(output)) {
				adaptationCachedOutput = output;
				adaptationCachedUav = uav;
				adaptationDirectUav = true;
				return true;
			}
		}
		adaptationFallback = DirectXHelper::CreateTexture2D(device, out.Format,
			out.Width, out.Height, D3D11_BIND_UNORDERED_ACCESS);
		if (!adaptationFallback) return false;
		adaptationFallbackUav = descriptors.GetUnorderedAccessView(adaptationFallback.get());
		if (!adaptationFallbackUav) return false;
		adaptationCachedOutput = output;
		adaptationCachedUav = adaptationFallbackUav;
		adaptationDirectUav = false;
		return true;
	}
	bool RunAdaptation(ID3D11Texture2D* output) noexcept {
		if (!output || !nativeUpscaleSrv || !adaptationShader || !adaptationConstants || !adaptationSampler) {
			return false;
		}
		ID3D11UnorderedAccessView* targetUav = nullptr;
		bool directUav = false;
		if (output == adaptationCachedOutput && adaptationCachedUav) {
			targetUav = adaptationCachedUav;
			directUav = adaptationDirectUav;
		} else {
			D3D11_TEXTURE2D_DESC outDesc{};
			output->GetDesc(&outDesc);
			if (outDesc.Width != outputWidth || outDesc.Height != outputHeight || outDesc.Format != outputFormat) {
				return false;
			}
			if (outDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
				targetUav = descriptors.GetUnorderedAccessView(output);
				directUav = targetUav != nullptr;
			}
			if (!targetUav) {
				if (!adaptationFallback) {
					adaptationFallback = DirectXHelper::CreateTexture2D(resources->GetD3DDevice(), outputFormat,
						outputWidth, outputHeight, D3D11_BIND_UNORDERED_ACCESS);
					if (!adaptationFallback) return false;
					adaptationFallbackUav = descriptors.GetUnorderedAccessView(adaptationFallback.get());
					if (!adaptationFallbackUav) return false;
				}
				targetUav = adaptationFallbackUav;
				directUav = false;
			}
			adaptationCachedOutput = output;
			adaptationCachedUav = targetUav;
			adaptationDirectUav = directUav;
		}
		auto* dc = resources->GetD3DDC();
		ID3D11Buffer* cb = adaptationConstants.get();
		dc->CSSetShader(adaptationShader.get(), nullptr, 0);
		dc->CSSetConstantBuffers(0, 1, &cb);
		dc->CSSetSamplers(0, 1, &adaptationSampler);
		dc->CSSetShaderResources(0, 1, &nativeUpscaleSrv);
		dc->CSSetUnorderedAccessViews(0, 1, &targetUav, nullptr);
		dc->Dispatch((outputWidth + 15u) / 16u, (outputHeight + 15u) / 16u, 1u);
		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUav = nullptr;
		ID3D11Buffer* nullCb = nullptr;
		ID3D11SamplerState* nullSampler = nullptr;
		dc->CSSetShaderResources(0, 1, &nullSrv);
		dc->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		dc->CSSetConstantBuffers(0, 1, &nullCb);
		dc->CSSetSamplers(0, 1, &nullSampler);
		dc->CSSetShader(nullptr, nullptr, 0);
		if (!directUav) {
			dc->CopyResource(output, adaptationFallback.get());
		}
		return true;
	}
	NvVFX_Handle CreateCandidate(const EffectOption& option) noexcept {
		const auto value = [&](const char* key, float fallback) { const auto it = option.parameters.find(key); return it == option.parameters.end() ? fallback : it->second; };
		NvVFX_Handle effect = nullptr;
		const char* selector = kind == NvidiaVfxImageKind::Vsr ? "VideoSuperRes" :
			kind == NvidiaVfxImageKind::Upscale ? NVVFX_FX_SR_UPSCALE : NVVFX_FX_TRUE_HDR;
		if (!NvidiaVfxSucceeded(session.Call("CreateEffect", [&] { return NvVFX_CreateEffect(selector, &effect); }, true), "CreateEffect")) return nullptr;
		auto cleanup = wil::scope_exit([&] { if (effect) session.Call("DestroyCandidate", [&] { NvVFX_DestroyEffect(effect); }, true); });
		// Select RGB8 before binding I/O, including transactional tier changes.
		if (kind == NvidiaVfxImageKind::Vsr && !NvidiaVfxSucceeded(
			NvVFX_SetU32(effect, NVVFX_IMAGE_ENCODING_MODE, NVVFX_IMAGE_ENCODING_RGB8), "SetVsrImageEncoding")) return nullptr;
		if (!NvidiaVfxSucceeded(NvVFX_SetCudaStream(effect, NVVFX_CUDA_STREAM, session.stream), "SetCudaStream") ||
			!NvidiaVfxSucceeded(NvVFX_SetImage(effect, NVVFX_INPUT_IMAGE, &session.input), "SetImage(input)") ||
			!NvidiaVfxSucceeded(NvVFX_SetImage(effect, NVVFX_OUTPUT_IMAGE, &session.output), "SetImage(output)")) return nullptr;
		if (kind == NvidiaVfxImageKind::Vsr) {
			const float categoryValue = value("category", 0.f);
			const int category = NvidiaVfxCategory(categoryValue);
			const float tier = value("strength", 1.f);
			if (category == 2 && session.Context().ComputeMajor() < 8) {
				Logger::Get().Error("Nvidia VFX VSR Streaming requires Ampere (RTX 30) or newer GPU");
				return nullptr;
			}
			if (categoryValue != float(category) || !std::isfinite(tier) || tier < 0.f || tier > 3.f || std::floor(tier) != tier) {
				Logger::Get().Error(fmt::format("Nvidia VFX VSR invalid parameters: category={} strength={}", categoryValue, tier));
				return nullptr;
			}
			int resolvedTier = int(tier);
			if (!NvidiaVfxTierValid(category, tier)) {
				resolvedTier = NvidiaVfxTier(category, tier);
				Logger::Get().Warn(fmt::format("Nvidia VFX VSR strength={} is unsupported for category={}; falling back to {}",
					tier, category, resolvedTier));
			}
			if (!NvidiaVfxSucceeded(NvVFX_SetU32(effect, "QualityLevel", NvidiaVfxQualityLevel(category, resolvedTier)), "SetQualityLevel")) return nullptr;
			// The deployed strength key remains a tier. Vendor continuous Strength
			// is independent and intentionally has no third first-level control.
			float enhancement = 0.f;
			if (NvVFX_GetF32(effect, NVVFX_STRENGTH, &enhancement) == NVCV_SUCCESS) {
				if (!std::isfinite(enhancement) || enhancement < 0 || enhancement > 1 ||
					!NvidiaVfxSucceeded(NvVFX_SetF32(effect, NVVFX_STRENGTH, enhancement), "SetVsrStrength")) return nullptr;
				Logger::Get().Info(fmt::format("Nvidia VFX VSR vendor default Strength={}", enhancement));
			}
		} else if (kind == NvidiaVfxImageKind::Upscale) {
			const float strength = value("sharpness", .4f);
			if (!std::isfinite(strength) || strength < 0 || strength > 1 ||
				!NvidiaVfxSucceeded(NvVFX_SetF32(effect, NVVFX_STRENGTH, strength), "SetStrength")) return nullptr;
		} else {
			if (BuildHdrComponentPlan(std::span(&option, 1)).error != HdrComponentError::None) return nullptr;
			const auto tunables = ReadNvidiaVfxTrueHdrTunables(option);
			if (!tunables) return nullptr;
			for (size_t i = 0; i < tunables->values.size(); ++i)
				if (!NvidiaVfxSucceeded(session.Call(hdrSelectors[i], [&] {
					return NvVFX_SetU32(effect, hdrSelectors[i], tunables->values[i]);
				}), "SetTrueHdrTunable")) return nullptr;
		}
		if (!NvidiaVfxSucceeded(session.Call("Load", [&] { return NvVFX_Load(effect); }, true), "Load candidate")) return nullptr;
		return std::exchange(effect, nullptr);
	}
};
#else
struct NvidiaVfxImageBackend::Impl {};
#endif

NvidiaVfxImageBackend::NvidiaVfxImageBackend() = default;
NvidiaVfxImageBackend::~NvidiaVfxImageBackend() = default;
bool NvidiaVfxImageBackend::Initialize(DeviceResources& resources, ID3D11Texture2D* input,
	ID3D11Texture2D* output, const EffectOption& option, NvidiaVfxImageKind kind) noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!input || !output) return false;
	D3D11_TEXTURE2D_DESC in{}, out{};
	input->GetDesc(&in); output->GetDesc(&out);
	const auto sdr = [](DXGI_FORMAT format) { return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM; };
	if (!sdr(in.Format) || in.SampleDesc.Count != 1 || out.SampleDesc.Count != 1 ||
		(kind == NvidiaVfxImageKind::TrueHdr ? out.Format != DXGI_FORMAT_R16G16B16A16_FLOAT : !sdr(out.Format))) return false;
	const auto read = [&](const char* key, float fallback) { const auto it = option.parameters.find(key); return it == option.parameters.end() ? fallback : it->second; };
	const int vsrCategory = kind == NvidiaVfxImageKind::Vsr ? NvidiaVfxCategory(read("category", 0)) : 0;
	if ((kind == NvidiaVfxImageKind::TrueHdr || (kind == NvidiaVfxImageKind::Vsr && NvidiaVfxSameSize(vsrCategory))) &&
		(in.Width != out.Width || in.Height != out.Height)) return false;
	NvidiaVfxUpscalePlan upscale;
	if (kind == NvidiaVfxImageKind::Upscale) {
		const float mode = read("upscaleMode", 0);
		if (!std::isfinite(mode) || mode < 0 || mode > 5 || std::floor(mode) != mode) return false;
		upscale = PlanNvidiaVfxUpscale({in.Width, in.Height}, {out.Width, out.Height}, int(mode));
		if (!upscale.valid || (mode != 0 && (upscale.native.width != out.Width || upscale.native.height != out.Height))) return false;
	}
	const bool vsrDownscale = kind == NvidiaVfxImageKind::Vsr && !NvidiaVfxSameSize(vsrCategory) &&
		(out.Width < in.Width || out.Height < in.Height);
	const uint32_t nativeOutWidth = kind == NvidiaVfxImageKind::Upscale
		? upscale.native.width
		: (vsrDownscale ? std::max(in.Width, out.Width) : out.Width);
	const uint32_t nativeOutHeight = kind == NvidiaVfxImageKind::Upscale
		? upscale.native.height
		: (vsrDownscale ? std::max(in.Height, out.Height) : out.Height);
	const wchar_t* library = kind == NvidiaVfxImageKind::Vsr ? L"nvVFXVideoSuperRes.dll" :
		kind == NvidiaVfxImageKind::Upscale ? L"nvVFXUpscale.dll" : L"nvVFXTrueHDR.dll";
	// NvCVImage's C++ default constructor already calls the proxy Alloc API.
	// Pin the matched local modules before constructing any image descriptors.
	if (!LoadNvidiaVfxRuntime(library, true)) return false;
	auto candidate = std::make_unique<Impl>();
	candidate->resources = &resources;
	candidate->kind = kind;
	if (!candidate->session.Initialize(resources, library)) return false;
	NvidiaVfxContextScope scope(candidate->session.Context());
	// VSR in RGB8 mode requires matching input/output channel order; only use
	// NVCV_BGRA when both endpoints are BGRA8 without adaptation, otherwise
	// normalize to NVCV_RGBA so mixed BGRA8 -> RGBA8 never swaps R/B channels.
	// Upscale and TrueHDR require RGBA input; TrueHDR outputs packed RGB10A2.
	const bool vsrBothBgra = kind == NvidiaVfxImageKind::Vsr && !vsrDownscale &&
		in.Format == DXGI_FORMAT_B8G8R8A8_UNORM && out.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
	const auto inputEncoding = vsrBothBgra ? NVCV_BGRA : NVCV_RGBA;
	const auto outputEncoding = vsrBothBgra ? NVCV_BGRA : NVCV_RGBA;
	if (!scope || !NvidiaVfxSucceeded(NvCVImage_Alloc(&candidate->session.input, in.Width, in.Height,
		inputEncoding, NVCV_U8, NVCV_INTERLEAVED, NVCV_GPU, 32), "Alloc(input)") ||
		!NvidiaVfxSucceeded(NvCVImage_Alloc(&candidate->session.output,
			nativeOutWidth, nativeOutHeight,
			kind == NvidiaVfxImageKind::TrueHdr ? NVCV_RGB10A2 : outputEncoding,
			kind == NvidiaVfxImageKind::TrueHdr ? NVCV_P32 : NVCV_U8,
			NVCV_INTERLEAVED, NVCV_GPU, 32), "Alloc(output)")) return false;
	if (kind == NvidiaVfxImageKind::TrueHdr) {
		// CUDA D3D11 registration excludes R10G10B10A2. Carry its raw bytes in
		// RGBA8, then unpack the full 10-bit PQ/Rec.2020 value in the adapter.
		candidate->packedHdr = DirectXHelper::CreateTexture2D(resources.GetD3DDevice(), DXGI_FORMAT_R8G8B8A8_UNORM,
			out.Width, out.Height, D3D11_BIND_SHADER_RESOURCE);
		candidate->descriptors.Initialize(resources.GetD3DDevice());
		if (!candidate->packedHdr || !candidate->adapter.Initialize(resources, candidate->descriptors)) return false;
	}
	if ((kind == NvidiaVfxImageKind::Upscale && upscale.adaptation != NvidiaVfxAdaptation::None) || vsrDownscale) {
		if (!candidate->InitializeAdaptation(output, out, nativeOutWidth, nativeOutHeight)) {
			Logger::Get().Error("Nvidia VFX adaptation initialization failed");
			return false;
		}
	}
	candidate->session.effect = candidate->CreateCandidate(option);
	if (!candidate->session.effect) return false;
	candidate->settings = option;
	candidate->inputWidth = in.Width;
	candidate->inputHeight = in.Height;
	candidate->inputFormat = in.Format;
	candidate->outputWidth = out.Width;
	candidate->outputHeight = out.Height;
	candidate->outputFormat = out.Format;
	_impl = std::move(candidate); _option = option; _kind = kind;
	return true;
#else
	(void)resources; (void)input; (void)output; (void)option; (void)kind;
	Logger::Get().Error("Nvidia VFX suite requires a build with matched VFX 1.3 development headers and runtime");
	return false;
#endif
}
bool NvidiaVfxImageBackend::Resize(DeviceResources& resources, ID3D11Texture2D* input, ID3D11Texture2D* output) noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (_impl && _impl->usable && _impl->resources == &resources && input && output) {
		D3D11_TEXTURE2D_DESC in{}, out{};
		input->GetDesc(&in);
		output->GetDesc(&out);
		if (in.Width == _impl->inputWidth && in.Height == _impl->inputHeight &&
			in.Format == _impl->inputFormat && in.SampleDesc.Count == 1 &&
			out.Width == _impl->outputWidth && out.Height == _impl->outputHeight &&
			out.Format == _impl->outputFormat && out.SampleDesc.Count == 1) {
			return true;
		}
	}
#endif
	return Initialize(resources, input, output, _option, _kind);
}
bool NvidiaVfxImageBackend::Drain() noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!_impl) return true;
	NvidiaVfxContextScope scope(_impl->session.Context());
	return scope && _impl->session.Synchronize();
#else
	return true;
#endif
}
bool NvidiaVfxImageBackend::Draw(const NativeEffectDrawContext& context) noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!_impl || !_impl->usable) return false;
	_impl->hasCudaOutput = false;
	NvidiaVfxContextScope scope(_impl->session.Context());
	if (!scope) return false;
	if (_kind != NvidiaVfxImageKind::TrueHdr) {
		if (!_impl->nativeUpscale) {
			return _impl->session.ExecuteD3D11(context.input, context.output, "Run image effect");
		}
		return _impl->session.ExecuteD3D11(context.input, _impl->nativeUpscale.get(), "Run image effect") &&
			_impl->RunAdaptation(context.output);
	}
	if (!_impl->session.Import(context.input, _impl->session.input) ||
		!_impl->session.Run("Run image effect")) return false;
	return _ExportTrueHdr(context);
#else
	(void)context; return false;
#endif
}
bool NvidiaVfxImageBackend::_ExportTrueHdr(const NativeEffectDrawContext& context) noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!_impl->session.ExportPackedHdr10(_impl->session.output, _impl->packedHdr.get())) return false;
	HdrTransformParameters parameters;
	const auto tunables = ReadNvidiaVfxTrueHdrTunables(_option);
	parameters.hdrPeakNits = tunables ? float(tunables->targetPeakNits) : 1000.f;
	// Decode PQ and BT.2020 explicitly into the 80-nit canonical scRGB domain.
	return _impl->adapter.ConvertPackedHdr10ToCanonical(_impl->packedHdr.get(), context.output, parameters);
#else
	(void)context; return false;
#endif
}
NvidiaVfxRuntimeMeasurements NvidiaVfxImageBackend::TakeNvidiaVfxMeasurements() noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	return _impl ? _impl->session.TakeMeasurements() : NvidiaVfxRuntimeMeasurements{};
#else
	return {};
#endif
}
bool NvidiaVfxImageBackend::SupportsNvidiaVfxCudaInput(ID3D11Texture2D* source) const noexcept {
#if defined(MP_ENABLE_NVIDIA_VFX) && defined(MP_ENABLE_NVIDIA_VFX_CUDA_HANDOFF)
	if (!_impl || !_impl->usable || !source || _hdrBoundary.plan.requiresBoundedMapping) return false;
	D3D11_TEXTURE2D_DESC desc{}; source->GetDesc(&desc);
	return (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) &&
		desc.SampleDesc.Count == 1 && desc.Width == _impl->session.input.width &&
		desc.Height == _impl->session.input.height && _impl->session.input.pixelFormat == NVCV_RGBA;
#else
	(void)source;
	return false;
#endif
}
bool NvidiaVfxImageBackend::DrawNvidiaVfxCudaInput(const NativeEffectDrawContext& context,
	const NvidiaVfxCudaFrame& frame) noexcept {
#if defined(MP_ENABLE_NVIDIA_VFX) && defined(MP_ENABLE_NVIDIA_VFX_CUDA_HANDOFF)
	if (!SupportsNvidiaVfxCudaInput(context.input) || !frame.image || !frame.producer) return false;
	_impl->hasCudaOutput = false;
	auto& session = _impl->session;
	const auto& image = *frame.image;
	if (image.width != session.input.width || image.height != session.input.height ||
		image.pixelFormat != session.input.pixelFormat ||
		image.componentType != NVCV_U8 || image.gpuMem != NVCV_GPU ||
		(image.pixelFormat != NVCV_RGBA && image.pixelFormat != NVCV_BGRA)) return false;
	NvidiaVfxContextScope scope(session.Context());
	if (!scope || !session.WaitFor(*frame.producer)) return false;
	const bool bound = NvidiaVfxSucceeded(NvVFX_SetImage(session.effect, NVVFX_INPUT_IMAGE, frame.image), "Borrow VFG CUDA image");
	const bool ran = bound && session.Run("Run TrueHDR on VFG CUDA image");
	// Queue the reverse fence even on SDK failure: a partially submitted read
	// must finish before VFG reuses the shared generated/current allocation.
	const bool released = frame.producer->WaitFor(session);
	if (!released) session.Synchronize();
	const bool restored = NvidiaVfxSucceeded(NvVFX_SetImage(session.effect, NVVFX_INPUT_IMAGE, &session.input), "Restore owned TrueHDR input");
	if (!ran || !released || !restored) return false;
	if (_kind != NvidiaVfxImageKind::TrueHdr) {
		if (!_impl->nativeUpscale) return session.Export(session.output, context.output);
		return session.Export(session.output, _impl->nativeUpscale.get()) &&
			_impl->RunAdaptation(context.output);
	}
	return _ExportTrueHdr(context);
#else
	(void)context; (void)frame; return false;
#endif
}
bool NvidiaVfxImageBackend::CanProduceCudaOutput(ID3D11Texture2D* output) const noexcept {
#if defined(MP_ENABLE_NVIDIA_VFX) && defined(MP_ENABLE_NVIDIA_VFX_CUDA_HANDOFF)
	if (!_impl || !_impl->usable || _kind == NvidiaVfxImageKind::TrueHdr || _impl->nativeUpscale ||
		!output || _hdrBoundary.plan.requiresBoundedMapping) return false;
	D3D11_TEXTURE2D_DESC desc{}; output->GetDesc(&desc);
	return (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) &&
		desc.SampleDesc.Count == 1 && desc.Width == _impl->session.output.width &&
		desc.Height == _impl->session.output.height && _impl->session.output.pixelFormat == NVCV_RGBA;
#else
	(void)output;
	return false;
#endif
}
bool NvidiaVfxImageBackend::DrawToCudaOutput(const NativeEffectDrawContext& context,
	const NvidiaVfxCudaFrame* inputFrame) noexcept {
#if defined(MP_ENABLE_NVIDIA_VFX) && defined(MP_ENABLE_NVIDIA_VFX_CUDA_HANDOFF)
	if (!CanProduceCudaOutput(context.output)) return false;
	_impl->hasCudaOutput = false;
	auto& session = _impl->session;
	if (inputFrame) {
		if (!SupportsNvidiaVfxCudaInput(context.input) || !inputFrame->image || !inputFrame->producer) return false;
		const auto& image = *inputFrame->image;
		if (image.width != session.input.width || image.height != session.input.height ||
			image.pixelFormat != session.input.pixelFormat ||
			image.componentType != NVCV_U8 || image.gpuMem != NVCV_GPU ||
			(image.pixelFormat != NVCV_RGBA && image.pixelFormat != NVCV_BGRA)) return false;
		NvidiaVfxContextScope scope(session.Context());
		if (!scope || !session.WaitFor(*inputFrame->producer)) return false;
		const bool bound = NvidiaVfxSucceeded(NvVFX_SetImage(session.effect, NVVFX_INPUT_IMAGE, inputFrame->image), "Borrow CUDA image");
		const bool ran = bound && session.Run("Run image effect on CUDA image");
		const bool released = inputFrame->producer->WaitFor(session);
		if (!released) session.Synchronize();
		const bool restored = NvidiaVfxSucceeded(NvVFX_SetImage(session.effect, NVVFX_INPUT_IMAGE, &session.input), "Restore owned image input");
		if (!ran || !released || !restored) return false;
		_impl->hasCudaOutput = true;
		return true;
	}
	NvidiaVfxContextScope scope(session.Context());
	if (!scope || !session.Import(context.input, session.input) ||
		!session.Run("Run image effect")) return false;
	_impl->hasCudaOutput = true;
	return true;
#else
	(void)context; (void)inputFrame; return false;
#endif
}
NvidiaVfxCudaFrame NvidiaVfxImageBackend::GetLastCudaOutput() noexcept {
#if defined(MP_ENABLE_NVIDIA_VFX) && defined(MP_ENABLE_NVIDIA_VFX_CUDA_HANDOFF)
	if (_impl && _impl->usable && _impl->hasCudaOutput &&
		_kind != NvidiaVfxImageKind::TrueHdr && !_impl->nativeUpscale) {
		return NvidiaVfxCudaFrame{ &_impl->session.output, &_impl->session };
	}
#endif
	return {};
}
bool NvidiaVfxImageBackend::ExportLastCudaOutput(ID3D11Texture2D* output) noexcept {
#if defined(MP_ENABLE_NVIDIA_VFX) && defined(MP_ENABLE_NVIDIA_VFX_CUDA_HANDOFF)
	if (!_impl || !_impl->usable || !_impl->hasCudaOutput || !output ||
		_kind == NvidiaVfxImageKind::TrueHdr || _impl->nativeUpscale) return false;
	NvidiaVfxContextScope scope(_impl->session.Context());
	return scope && _impl->session.Export(_impl->session.output, output);
#else
	(void)output; return false;
#endif
}
EffectParameterApplyMode NvidiaVfxImageBackend::GetParameterApplyMode(std::string_view name) const noexcept {
	if (_kind == NvidiaVfxImageKind::TrueHdr) return name == "contrast" || name == "saturation" || name == "middleGray" || name == "peakNits" || name == "debanding"
		? EffectParameterApplyMode::Live : EffectParameterApplyMode::Restricted;
	if (_kind == NvidiaVfxImageKind::Upscale) return name == "sharpness" ? EffectParameterApplyMode::Live : EffectParameterApplyMode::RestartRequired;
	return name == "strength" ? EffectParameterApplyMode::Live : EffectParameterApplyMode::RestartRequired;
}
bool NvidiaVfxImageBackend::ApplyParameters(const EffectOption& option, std::span<const std::string> names) noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!_impl || !_impl->usable || std::ranges::any_of(names, [&](const auto& name) { return GetParameterApplyMode(name) != EffectParameterApplyMode::Live; })) return false;
	if (_kind == NvidiaVfxImageKind::TrueHdr) {
		const auto previous = ReadNvidiaVfxTrueHdrTunables(_impl->settings);
		const auto candidate = ReadNvidiaVfxTrueHdrTunables(option);
		if (!previous || !candidate) return false;
		// Slider values are normalized before reaching this boundary. A duplicate
		// desired value does not wait on the GPU or call into the SDK again.
		if (*previous == *candidate) return true;
		if (previous->values == candidate->values) {
			++_impl->parameterRevision;
			_impl->session.ParameterRevision(_impl->parameterRevision);
			_impl->settings = option; _option = option;
			return true;
		}
		NvidiaVfxContextScope scope(_impl->session.Context());
		if (!scope || !_impl->session.Synchronize()) return false;
		_impl->session.ParameterRevision(_impl->parameterRevision + 1);
		const auto result = UpdateNvidiaVfxTrueHdrTunables(*previous, *candidate, [&](size_t i, uint32_t value) {
			return NvidiaVfxSucceeded(_impl->session.Call(Impl::hdrSelectors[i], [&] {
				return NvVFX_SetU32(_impl->session.effect, Impl::hdrSelectors[i], value);
			}), "SetTrueHdrTunable");
		});
		if (result == NvidiaVfxTrueHdrUpdate::Invalidated) {
			_impl->usable = false;
			Logger::Get().Error("Nvidia VFX TrueHDR parameter rollback failed; session cannot render further outputs");
			return false;
		}
		if (result != NvidiaVfxTrueHdrUpdate::Applied) {
			_impl->session.ParameterRevision(_impl->parameterRevision);
			return false;
		}
		++_impl->parameterRevision;
		_impl->settings = option; _option = option;
		return true;
	}
	NvidiaVfxContextScope scope(_impl->session.Context());
	if (!scope || !_impl->session.Synchronize()) return false;
	// VSR/Upscale still load a private candidate, preserving the working model
	// when its quality/strength configuration is rejected.
	NvVFX_Handle candidate = _impl->CreateCandidate(option);
	if (!candidate) return false;
	std::swap(candidate, _impl->session.effect);
	_impl->session.Call("DestroyReplacedEffect", [&] { NvVFX_DestroyEffect(candidate); }, true);
	_impl->settings = option; _option = option;
	return true;
#else
	(void)option; (void)names; return false;
#endif
}
} // namespace Magpie
