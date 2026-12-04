#include "pch.h"
#include "HdrSurfaceAdapter.h"

#include "BackendDescriptorStore.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "Logger.h"

namespace Magpie {

namespace {
constexpr char HLSL[] = R"(
cbuffer Transform : register(b0) {
    float exposure;
    float inverseExposure;
    float sdrWhiteScale;
    float hdrPeakNits;
    float shoulder;
    float referenceWhiteNits;
    float sdrWhiteNits;
    uint inputTransfer;
    uint outputTransfer;
    uint mode;
    uint preserveAlpha;
    float normalizationScale;
    float logPeakDenom;
    float invLogPeakDenom;
    float2 _padding;
};
Texture2D<float4> sourceTexture : register(t0);
Buffer<float> pqLut : register(t1);
RWTexture2D<float4> outputTexture : register(u0);

float DecodeSrgb(float value) {
    return value <= 0.04045 ? value / 12.92 : pow(max((value + 0.055) / 1.055, 0.0), 2.4);
}
float EncodeSrgb(float value) {
    value = saturate(value);
    return value <= 0.0031308 ? value * 12.92 : 1.055 * pow(value, 1.0 / 2.4) - 0.055;
}
float DecodeHlg(float value) {
    const float a = 0.17883277;
    const float b = 1.0 - 4.0 * a;
    const float c = 0.5 - a * log(4.0 * a);
    value = saturate(value);
    return value <= 0.5 ? (value * value) / 3.0 : (exp((value - c) / a) + b) / 12.0;
}
float EncodeHlg(float value) {
    const float a = 0.17883277;
    const float b = 1.0 - 4.0 * a;
    const float c = 0.5 - a * log(4.0 * a);
    value = max(value, 0.0);
    return saturate(value <= 1.0 / 12.0 ? sqrt(3.0 * value) : a * log(12.0 * value - b) + c);
}
float DecodePq(float value) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    float p = pow(max(saturate(value), 0.0), 1.0 / m2);
    return pow(max(p - c1, 0.0) / max(c2 - c3 * p, 1e-6), 1.0 / m1) * 10000.0;
}
float EncodePq(float value) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    float p = pow(max(value, 0.0) / 10000.0, m1);
    return saturate(pow((c1 + c2 * p) / (1.0 + c3 * p), m2));
}
float3 Rec709ToRec2020(float3 value) {
    return float3(
        dot(value, float3(0.6274040, 0.3292820, 0.0433136)),
        dot(value, float3(0.0690970, 0.9195400, 0.0113612)),
        dot(value, float3(0.0163916, 0.0880132, 0.8955950)));
}
float3 Rec2020ToRec709(float3 value) {
    return float3(
        dot(value, float3(1.6604910, -0.5876411, -0.0728499)),
        dot(value, float3(-0.1245505, 1.1328999, -0.0083494)),
        dot(value, float3(-0.0181508, -0.1005789, 1.1187297)));
}
float DecodeTransfer(float value, uint transfer) {
    if (transfer == 2) return DecodeSrgb(value);
    // PQ is absolute-display-referred. Canonical scRGB uses 80 nit as its
    // fixed reference; the monitor SDR white level is a separate parameter.
    if (transfer == 3) return DecodePq(value) / 80.0;
    if (transfer == 4) return DecodeHlg(value);
    return value;
}
float EncodeTransfer(float value, uint transfer) {
    if (transfer == 2) return EncodeSrgb(value);
    if (transfer == 3) return EncodePq(value * 80.0);
    if (transfer == 4) return EncodeHlg(value);
    return value;
}
float3 MapHdrToSdr(float3 value) {
    float whiteScale = sdrWhiteNits / 80.0;
    float peak = max(hdrPeakNits / 80.0, whiteScale);
    float3 normalized = clamp(value, 0.0, peak) * exposure / whiteScale;
    float curveShoulder = max(shoulder, 0.001);
    // Keep this peak-normalized logarithmic bridge paired with the CPU version.
    // White occupies less than 1 when the source has HDR headroom.
    return saturate(log(1.0 + normalized / curveShoulder) * invLogPeakDenom);
}
float3 MapSdrToHdr(float3 value) {
    float whiteScale = sdrWhiteNits / 80.0;
    float peak = max(hdrPeakNits / 80.0, whiteScale);
    float3 mapped = saturate(value);
    float curveShoulder = max(shoulder, 0.001);
    float3 normalized = curveShoulder * (exp(mapped * logPeakDenom) - 1.0);
    return min(normalized * whiteScale * inverseExposure, peak);
}
[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
    uint width, height;
    outputTexture.GetDimensions(width, height);
    if (id.x >= width || id.y >= height) return;
    float4 value = sourceTexture.Load(int3(id.xy, 0));
    float3 result;
    if (mode == 0) {
        float3 mapped = MapHdrToSdr(value.rgb);
        result = float3(
            EncodeTransfer(mapped.r, outputTransfer),
            EncodeTransfer(mapped.g, outputTransfer),
            EncodeTransfer(mapped.b, outputTransfer));
    } else if (mode == 1) {
        float3 decoded = float3(
            DecodeTransfer(value.r, inputTransfer),
            DecodeTransfer(value.g, inputTransfer),
            DecodeTransfer(value.b, inputTransfer));
        result = MapSdrToHdr(decoded);
	} else if (mode == 2) {
		// Canonical scRGB may use a display SDR-white scale (for example 4.5
		// for a 360-nit SDR white). Bounded backends operate in the normalized
		// 0..1 domain, so normalize against the frame's SDR white point while
		// preserving signed wide-gamut Rec.2020 scRGB channels.
		float3 safeRgb = float3(
			isfinite(value.r) ? value.r : 0.0,
			isfinite(value.g) ? value.g : 0.0,
			isfinite(value.b) ? value.b : 0.0);
		result = clamp(safeRgb * normalizationScale / max(sdrWhiteNits / 80.0, 1e-4), -65504.0, 65504.0);
	} else if (mode == 3) {
		float3 safeRgb = float3(
			isfinite(value.r) ? value.r : 0.0,
			isfinite(value.g) ? value.g : 0.0,
			isfinite(value.b) ? value.b : 0.0);
		result = clamp(safeRgb * (sdrWhiteNits / 80.0) / max(normalizationScale, 1e-4), -65504.0, 65504.0);
	} else if (mode == 7) {
		// Native SDR: white maps to paper white, not to the source HDR peak.
		result = float3(DecodeSrgb(value.r), DecodeSrgb(value.g), DecodeSrgb(value.b))
			* (sdrWhiteNits / 80.0) * exposure;
	} else if (mode == 8) {
		// Display tone map: C1-smooth white-preserving soft-knee luminance compression
		// with luminance-preserving highlight desaturation.
		// shoulder in [0.1, 4.0]: higher values lower the knee and compress highlights earlier;
		// default 1.0 sets knee = 0.75 (0..0.75 untouched 1:1; reference white L=1.0 -> 0.875 linear ~ sRGB 240/255).
		float whiteScale = max(sdrWhiteNits / 80.0, 1e-4);
		float3 sceneColor = max(value.rgb, 0.0) * exposure / whiteScale;
		float luminance = dot(sceneColor, float3(0.2126, 0.7152, 0.0722));
		float k = saturate(1.0 - 0.25 * clamp(shoulder, 0.0, 4.0));
		float headroom = max(1.0 - k, 1e-4);
		float mappedL = luminance <= k
			? luminance
			: k + headroom * ((luminance - k) / ((luminance - k) + headroom));
		float scale = luminance > 1e-6 ? (mappedL / luminance) : 1.0;
		float3 mapped = sceneColor * scale;
		float peakC = max(mapped.r, max(mapped.g, mapped.b));
		if (peakC > 1.0) {
			float t = saturate((peakC - 1.0) / max(peakC - mappedL, 1e-4));
			mapped = lerp(mapped, float3(mappedL, mappedL, mappedL), t);
		}
		mapped = saturate(mapped);
		result = float3(EncodeSrgb(mapped.r), EncodeSrgb(mapped.g), EncodeSrgb(mapped.b));
	} else if (mode == 5) {
		// Canonical scRGB is linear with 1.0 == 80 nit. HDR10 also requires
		// Rec.2020 primaries, so convert the canonical Rec.709 values first.
		float3 rec2020 = Rec709ToRec2020(value.rgb);
		result = float3(
			EncodePq(rec2020.r * 80.0),
			EncodePq(rec2020.g * 80.0),
			EncodePq(rec2020.b * 80.0));
	} else if (mode == 6) {
		float3 rec2020 = float3(
			DecodePq(value.r) / 80.0,
			DecodePq(value.g) / 80.0,
			DecodePq(value.b) / 80.0);
		result = Rec2020ToRec709(rec2020);
	} else if (mode == 9) {
		// RGBA8 is a byte carrier, not an 8-bit HDR conversion. Load (never
		// filter) and reconstruct the original little-endian packed word.
		uint4 bytes = uint4(round(saturate(value) * 255.0));
		uint packed = bytes.x | (bytes.y << 8) | (bytes.z << 16) | (bytes.w << 24);
		value.a = float((packed >> 30) & 3u) / 3.0;
		float3 rec2020 = float3(
			pqLut[packed & 1023u],
			pqLut[(packed >> 10) & 1023u],
			pqLut[(packed >> 20) & 1023u]);
		result = Rec2020ToRec709(rec2020);
		if (hdrPeakNits > 1000.5) {
			float Y = dot(max(result, 0.0), float3(0.2126, 0.7152, 0.0722)) * 80.0;
			if (Y > 203.0) {
				const float K = 203.0;
				const float S = 990.0;
				const float D = S - K;
				float E = max(hdrPeakNits, 1000.0) - K;
				float u = saturate((Y - K) / D);
				float mappedY = K + D * u + (E - D) * (u * u);
				if (Y > S) {
					mappedY = min(hdrPeakNits, mappedY + (Y - S) * (1.0 + 2.0 * (E - D) / D));
				}
				result *= (mappedY / max(Y, 1e-4));
			}
		}
	} else {
		result = value.rgb;
	}
    outputTexture[id.xy] = float4(result, preserveAlpha != 0 ? value.a : 1.0);
}
)";
}

bool HdrSurfaceAdapter::Initialize(
	DeviceResources& deviceResources,
	BackendDescriptorStore& descriptorStore
) noexcept {
	if (_shader && _constants && _pqLut && _pqLutSrv &&
		_deviceResources == &deviceResources && _descriptorStore == &descriptorStore) {
		return true;
	}
	_deviceResources = &deviceResources;
	_descriptorStore = &descriptorStore;
	_lastCbValid = false;
	winrt::com_ptr<ID3DBlob> blob;
	if (!DirectXHelper::CompileComputeShader(HLSL, "Main", blob.put(), "HdrSurfaceAdapter", nullptr, {}, true)) {
		return false;
	}
	ID3D11Device* device = deviceResources.GetD3DDevice();
	HRESULT hr = device->CreateComputeShader(
		blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, _shader.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("创建 HDR 表面适配器 Compute Shader 失败", hr);
		return false;
	}
	const D3D11_BUFFER_DESC desc{
		.ByteWidth = 64,
		.Usage = D3D11_USAGE_DYNAMIC,
		.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
	};
	if (FAILED(device->CreateBuffer(&desc, nullptr, _constants.put()))) {
		return false;
	}
	constexpr double m1 = 2610.0 / 16384.0;
	constexpr double m2 = 2523.0 / 32.0;
	constexpr double c1 = 3424.0 / 4096.0;
	constexpr double c2 = 2413.0 / 128.0;
	constexpr double c3 = 2392.0 / 128.0;
	std::array<float, 1024> lut{};
	for (uint32_t i = 0; i < 1024; ++i) {
		const double v = double(i) / 1023.0;
		const double p = std::pow(v, 1.0 / m2);
		const double nits = std::pow(std::max(p - c1, 0.0) / std::max(c2 - c3 * p, 1e-6), 1.0 / m1) * 10000.0;
		lut[i] = static_cast<float>(nits / 80.0);
	}
	const D3D11_BUFFER_DESC lutDesc{
		.ByteWidth = static_cast<UINT>(lut.size() * sizeof(float)),
		.Usage = D3D11_USAGE_IMMUTABLE,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE
	};
	const D3D11_SUBRESOURCE_DATA lutData{ .pSysMem = lut.data() };
	if (FAILED(device->CreateBuffer(&lutDesc, &lutData, _pqLut.put()))) {
		return false;
	}
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srvDesc.Buffer.FirstElement = 0;
	srvDesc.Buffer.NumElements = static_cast<UINT>(lut.size());
	return SUCCEEDED(device->CreateShaderResourceView(_pqLut.get(), &srvDesc, _pqLutSrv.put()));
}

bool HdrSurfaceAdapter::_Convert(
	ID3D11Texture2D* input,
	ID3D11Texture2D* output,
	const HdrTransformParameters& parameters,
	HdrTransferFunction transfer,
	bool hdrToSdr,
	uint32_t mode,
	float normalizationScale
) const noexcept {
	if (!_deviceResources || !_descriptorStore || !_shader || !_constants || !_pqLutSrv ||
		!input || !output || !parameters.IsValid()) return false;
	D3D11_TEXTURE2D_DESC inputDesc{}, outputDesc{};
	input->GetDesc(&inputDesc);
	output->GetDesc(&outputDesc);
	if (inputDesc.Width != outputDesc.Width || inputDesc.Height != outputDesc.Height) return false;
	ID3D11ShaderResourceView* inputSrv = _descriptorStore->GetShaderResourceView(input);
	ID3D11UnorderedAccessView* outputUav = _descriptorStore->GetUnorderedAccessView(output);
	if (!inputSrv || !outputUav) {
		Logger::Get().Error(fmt::format(
			"HDR adapter descriptors unavailable: inputSrv={} outputUav={} mode={} inputFormat={} outputFormat={}",
			inputSrv != nullptr, outputUav != nullptr, mode,
			static_cast<uint32_t>(inputDesc.Format), static_cast<uint32_t>(outputDesc.Format)));
		return false;
	}
	const HdrTransformConstants base = HdrColorTransform::PrepareConstants(
		parameters,
		hdrToSdr ? HdrTransferFunction::Linear : transfer,
		hdrToSdr ? transfer : HdrTransferFunction::Linear);
	const float whiteScale = parameters.sdrWhiteNits / 80.0f;
	const float peak = std::max(base.hdrPeakNits / 80.0f, whiteScale);
	const float normalizedPeak = peak * base.exposure / std::max(whiteScale, 1e-6f);
	const float curveShoulder = std::max(base.shoulder, 0.001f);
	const float logPeakDenom = std::log(1.0f + normalizedPeak / curveShoulder);
	const float invLogPeakDenom = logPeakDenom > 0.0f ? 1.0f / logPeakDenom : 0.0f;
	const AdapterConstants constants{
		base.exposure, base.inverseExposure, base.sdrWhiteScale, base.hdrPeakNits,
		base.shoulder, parameters.referenceWhiteNits, parameters.sdrWhiteNits,
		base.inputTransfer, base.outputTransfer, mode,
		parameters.preserveAlpha ? 1u : 0u, normalizationScale,
		logPeakDenom, invLogPeakDenom
	};
	ID3D11DeviceContext4* context = _deviceResources->GetD3DDC();
	if (!_lastCbValid || _lastCb != constants) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(_constants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			Logger::Get().Error(fmt::format("HDR adapter constants map failed: mode={}", mode));
			return false;
		}
		memcpy(mapped.pData, &constants, sizeof(constants));
		context->Unmap(_constants.get(), 0);
		_lastCb = constants;
		_lastCbValid = true;
	}
	context->CSSetShader(_shader.get(), nullptr, 0);
	ID3D11Buffer* constantBuffer = _constants.get();
	context->CSSetConstantBuffers(0, 1, &constantBuffer);
	ID3D11ShaderResourceView* srvs[2] = { inputSrv, _pqLutSrv.get() };
	context->CSSetShaderResources(0, 2, srvs);
	context->CSSetUnorderedAccessViews(0, 1, &outputUav, nullptr);
	context->Dispatch((outputDesc.Width + 7) / 8, (outputDesc.Height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[2] = { nullptr, nullptr };
	ID3D11UnorderedAccessView* nullUav = nullptr;
	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetShaderResources(0, 2, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	context->CSSetConstantBuffers(0, 1, &nullBuffer);
	context->CSSetShader(nullptr, nullptr, 0);
	return true;
}

bool HdrSurfaceAdapter::ConvertHdrToSdr(
	ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters, HdrTransferFunction outputTransfer
) const noexcept {
	return _Convert(input, output, parameters, outputTransfer, true);
}

bool HdrSurfaceAdapter::MapSdrWhiteToHdr(ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters) const noexcept {
	return _Convert(input, output, parameters, HdrTransferFunction::SRGB, false, 7u);
}

bool HdrSurfaceAdapter::ToneMapHdrForSdrDisplay(ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters) const noexcept {
	return _Convert(input, output, parameters, HdrTransferFunction::SRGB, true, 8u);
}

bool HdrSurfaceAdapter::ConvertSdrToHdr(
	ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters, HdrTransferFunction inputTransfer
) const noexcept {
	return _Convert(input, output, parameters, inputTransfer, false, 1u);
}

bool HdrSurfaceAdapter::ConvertHdrToBounded(
	ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters, float normalizationScale
) const noexcept {
	return _Convert(input, output, parameters, HdrTransferFunction::Linear,
		false, 2u, normalizationScale);
}

bool HdrSurfaceAdapter::ConvertBoundedToHdr(
	ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters, float normalizationScale
) const noexcept {
	return _Convert(input, output, parameters, HdrTransferFunction::Linear,
		false, 3u, normalizationScale);
}

bool HdrSurfaceAdapter::ConvertHdrToScRgb(
	ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters
) const noexcept {
	return _Convert(input, output, parameters, HdrTransferFunction::Linear,
		false, 4u, 1.0f);
}

bool HdrSurfaceAdapter::ConvertCanonicalToHdr10(
	ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters
) const noexcept {
	return _Convert(input, output, parameters, HdrTransferFunction::PQ,
		false, 5u, 1.0f);
}

bool HdrSurfaceAdapter::ConvertHdr10ToCanonical(
	ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters
) const noexcept {
	return _Convert(input, output, parameters, HdrTransferFunction::PQ,
		false, 6u, 1.0f);
}

bool HdrSurfaceAdapter::ConvertPackedHdr10ToCanonical(ID3D11Texture2D* input, ID3D11Texture2D* output,
	const HdrTransformParameters& parameters) const noexcept {
	if (!input || !output) return false;
	D3D11_TEXTURE2D_DESC in{}, out{}; input->GetDesc(&in); output->GetDesc(&out);
	if (in.Format != DXGI_FORMAT_R8G8B8A8_UNORM || out.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
		in.SampleDesc.Count != 1 || out.SampleDesc.Count != 1) return false;
	return _Convert(input, output, parameters, HdrTransferFunction::PQ, false, 9);
}

}
