#include "pch.h"
#include "HalfResOpticalFlow.h"
#include "DirectXHelper.h"
#include "Logger.h"
#include <atomic>

namespace Magpie {

namespace {

// {9E7B4A2D-6C31-4F8B-A1E5-2D4C8F0E3B71}
constexpr GUID HALF_RES_OF_STATE_GUID =
	{ 0x9e7b4a2d, 0x6c31, 0x4f8b, { 0xa1, 0xe5, 0x2d, 0x4c, 0x8f, 0x0e, 0x3b, 0x71 } };

// Lifetime-bound to _constantBuffer via ID3D11DeviceChild::SetPrivateDataInterface
// so ping-pong half-res luma resources and linear sampler clean up automatically.
struct HalfResLumaState final : IUnknown {
	std::atomic<ULONG> refCount{ 1 };
	winrt::com_ptr<ID3D11Texture2D> luma[2];
	winrt::com_ptr<ID3D11ShaderResourceView> lumaSrv[2];
	winrt::com_ptr<ID3D11UnorderedAccessView> lumaUav[2];
	winrt::com_ptr<ID3D11ComputeShader> lumaShader;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler;
	uint32_t currentLuma = 0;

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override {
		if (!ppvObject) return E_POINTER;
		if (riid == __uuidof(IUnknown)) {
			*ppvObject = static_cast<IUnknown*>(this);
			AddRef();
			return S_OK;
		}
		*ppvObject = nullptr;
		return E_NOINTERFACE;
	}

	ULONG STDMETHODCALLTYPE AddRef() noexcept override {
		return refCount.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	ULONG STDMETHODCALLTYPE Release() noexcept override {
		const ULONG remaining = refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if (remaining == 0) delete this;
		return remaining;
	}
};

HalfResLumaState* GetLumaState(
	ID3D11Buffer* constantBuffer,
	winrt::com_ptr<IUnknown>& holder
) noexcept {
	if (!constantBuffer) return nullptr;
	IUnknown* raw = nullptr;
	UINT size = sizeof(raw);
	if (FAILED(constantBuffer->GetPrivateData(HALF_RES_OF_STATE_GUID, &size, &raw)) ||
		size != sizeof(raw) || !raw) {
		return nullptr;
	}
	holder.attach(raw);
	return static_cast<HalfResLumaState*>(raw);
}

}

static constexpr char FLOW_HLSL[] = R"(
cbuffer FlowConstants : register(b0) {
    uint2 FullSize;
    uint2 HalfSize;
    float2 HalfToUv;
    float2 Padding;
};

Texture2D<float4> CurrentColor : register(t0);
RWTexture2D<unorm float> HalfLumaOut : register(u0);

[numthreads(16, 16, 1)]
void ExtractLuma(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= HalfSize)) return;
    int2 p = min(int2(tid.xy * 2u + 1u), int2(FullSize) - 1);
    float3 rgb = CurrentColor.Load(int3(p, 0)).rgb;
    HalfLumaOut[tid.xy] = saturate(dot(rgb, float3(0.299, 0.587, 0.114)));
}

Texture2D<float> CurrentLuma : register(t0);
Texture2D<float> PreviousLuma : register(t1);
RWTexture2D<float2> HalfFlowOut : register(u0);

groupshared float sCur[10][10];
groupshared float sPrev[14][14];

[numthreads(8, 8, 1)]
void EstimateHalf(uint3 tid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    int2 halfMax = int2(HalfSize) - 1;
    int2 groupBase = int2(gid.xy * 8u);
    uint linearIdx = gtid.y * 8u + gtid.x;

    [unroll] for (uint idx = linearIdx; idx < 100u; idx += 64u) {
        uint ly = idx / 10u;
        uint lx = idx % 10u;
        int2 coord = clamp(groupBase + int2(int(lx) - 1, int(ly) - 1), int2(0, 0), halfMax);
        sCur[ly][lx] = CurrentLuma.Load(int3(coord, 0));
    }

    [unroll] for (uint idx2 = linearIdx; idx2 < 196u; idx2 += 64u) {
        uint ly = idx2 / 14u;
        uint lx = idx2 % 14u;
        int2 coord = clamp(groupBase + int2(int(lx) - 3, int(ly) - 3), int2(0, 0), halfMax);
        sPrev[ly][lx] = PreviousLuma.Load(int3(coord, 0));
    }

    GroupMemoryBarrierWithGroupSync();
    if (any(tid.xy >= HalfSize)) return;

    uint cx = gtid.x + 1u;
    uint cy = gtid.y + 1u;
    float cur0 = sCur[cy][cx];
    float curL = sCur[cy][cx - 1u];
    float curR = sCur[cy][cx + 1u];
    float curU = sCur[cy - 1u][cx];
    float curD = sCur[cy + 1u][cx];

    float bestError = 3.402823e+38;
    int2 bestOffset = int2(0, 0);
    [unroll] for (int dy = -2; dy <= 2; ++dy) {
        int py = int(gtid.y) + 3 + dy;
        [unroll] for (int dx = -2; dx <= 2; ++dx) {
            int px = int(gtid.x) + 3 + dx;
            float d0 = cur0 - sPrev[py][px];
            float dL = curL - sPrev[py][px - 1];
            float dR = curR - sPrev[py][px + 1];
            float dU = curU - sPrev[py - 1][px];
            float dD = curD - sPrev[py + 1][px];
            float error = d0 * d0 + dL * dL + dR * dR + dU * dU + dD * dD;
            int2 candidate = int2(dx, dy) * 2;
            // Prefer smaller motion when candidates are nearly equivalent.
            error += dot(float2(candidate), float2(candidate)) * 0.000002;
            if (error < bestError) { bestError = error; bestOffset = candidate; }
        }
    }
    HalfFlowOut[tid.xy] = float2(bestOffset);
}

Texture2D<float2> HalfFlowIn : register(t0);
SamplerState LinearClamp : register(s0);
RWTexture2D<float2> FullFlowOut : register(u0);

[numthreads(16, 16, 1)]
void UpsampleFlow(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= FullSize)) return;
    float2 uv = (float2(tid.xy) + 0.5) * HalfToUv;
    FullFlowOut[tid.xy] = HalfFlowIn.SampleLevel(LinearClamp, uv, 0);
}
)";

bool HalfResOpticalFlow::Initialize(ID3D11Device* device, ID3D11DeviceContext* context,
	ID3D11Texture2D* input) noexcept {
	_device = device;
	_context = context;
	_previous = nullptr;
	_previousSrv = nullptr;
	_constantBuffer = nullptr;

	D3D11_TEXTURE2D_DESC desc{};
	input->GetDesc(&desc);
	_width = desc.Width;
	_height = desc.Height;
	_halfWidth = (_width + 1) / 2;
	_halfHeight = (_height + 1) / 2;

	if (!_CreateInputSrv(input)) {
		Logger::Get().Error("Create optical-flow input SRV failed");
		return false;
	}

	_halfFlow = DirectXHelper::CreateTexture2D(_device, DXGI_FORMAT_R16G16_FLOAT,
		_halfWidth, _halfHeight, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
	_fullFlow = DirectXHelper::CreateTexture2D(_device, DXGI_FORMAT_R16G16_FLOAT,
		_width, _height, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
	if (!_halfFlow || !_fullFlow) return false;
	HRESULT hr = _device->CreateShaderResourceView(_halfFlow.get(), nullptr, _halfFlowSrv.put());
	if (SUCCEEDED(hr)) hr = _device->CreateUnorderedAccessView(_halfFlow.get(), nullptr, _halfFlowUav.put());
	if (SUCCEEDED(hr)) hr = _device->CreateUnorderedAccessView(_fullFlow.get(), nullptr, _fullFlowUav.put());
	if (FAILED(hr)) return false;

	winrt::com_ptr<IUnknown> stateHolder;
	auto* state = new (std::nothrow) HalfResLumaState();
	if (!state) return false;
	stateHolder.attach(state);

	for (uint32_t i = 0; i < 2; ++i) {
		state->luma[i] = DirectXHelper::CreateTexture2D(_device, DXGI_FORMAT_R8_UNORM,
			_halfWidth, _halfHeight, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		if (!state->luma[i]) return false;
		hr = _device->CreateShaderResourceView(state->luma[i].get(), nullptr, state->lumaSrv[i].put());
		if (SUCCEEDED(hr)) {
			hr = _device->CreateUnorderedAccessView(state->luma[i].get(), nullptr, state->lumaUav[i].put());
		}
		if (FAILED(hr)) {
			Logger::Get().ComError("Create optical-flow luma history resources failed", hr);
			return false;
		}
	}

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	hr = _device->CreateSamplerState(&samplerDesc, state->linearClampSampler.put());
	if (FAILED(hr)) return false;

	winrt::com_ptr<ID3DBlob> blob;
	if (!DirectXHelper::CompileComputeShader(FLOW_HLSL, "ExtractLuma", blob.put(), "HalfResOpticalFlow")) return false;
	hr = _device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, state->lumaShader.put());
	blob = nullptr;
	if (FAILED(hr) || !DirectXHelper::CompileComputeShader(FLOW_HLSL, "EstimateHalf", blob.put(), "HalfResOpticalFlow")) return false;
	hr = _device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, _estimateShader.put());
	blob = nullptr;
	if (FAILED(hr) || !DirectXHelper::CompileComputeShader(FLOW_HLSL, "UpsampleFlow", blob.put(), "HalfResOpticalFlow")) return false;
	hr = _device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, _upsampleShader.put());
	if (FAILED(hr)) return false;

	struct Constants {
		UINT full[2];
		UINT half[2];
		float halfToUv[2];
		float padding[2];
	} constants{
		{ _width, _height },
		{ _halfWidth, _halfHeight },
		{ 0.5f / float(_halfWidth), 0.5f / float(_halfHeight) },
		{ 0.0f, 0.0f }
	};
	D3D11_BUFFER_DESC cbd{ .ByteWidth = sizeof(Constants), .Usage = D3D11_USAGE_IMMUTABLE,
		.BindFlags = D3D11_BIND_CONSTANT_BUFFER };
	D3D11_SUBRESOURCE_DATA initial{ .pSysMem = &constants };
	hr = _device->CreateBuffer(&cbd, &initial, _constantBuffer.put());
	if (FAILED(hr)) return false;
	hr = _constantBuffer->SetPrivateDataInterface(HALF_RES_OF_STATE_GUID, state);
	if (FAILED(hr)) {
		_constantBuffer = nullptr;
		return false;
	}

	static constexpr float ZERO[4]{};
	_context->ClearUnorderedAccessViewFloat(_fullFlowUav.get(), ZERO);
	_hasHistory = false;
	Logger::Get().Info(fmt::format("Half-resolution optical flow initialized: {}x{} -> {}x{} (R8 luma ping-pong)",
		_width, _height, _halfWidth, _halfHeight));
	return true;
}

bool HalfResOpticalFlow::_CreateInputSrv(ID3D11Texture2D* input) noexcept {
	if (_input == input && _inputSrv) return true;
	_input = input;
	_inputSrv = nullptr;
	return SUCCEEDED(_device->CreateShaderResourceView(input, nullptr, _inputSrv.put()));
}

bool HalfResOpticalFlow::Estimate(ID3D11Texture2D* input) noexcept {
	if (!_CreateInputSrv(input)) return false;
	winrt::com_ptr<IUnknown> stateHolder;
	HalfResLumaState* state = GetLumaState(_constantBuffer.get(), stateHolder);
	if (!state) return false;

	const uint32_t cur = state->currentLuma;
	const uint32_t prev = cur ^ 1u;

	ID3D11Buffer* cb = _constantBuffer.get();
	_context->CSSetConstantBuffers(0, 1, &cb);

	ID3D11ShaderResourceView* inputSrv = _inputSrv.get();
	ID3D11UnorderedAccessView* lumaUav = state->lumaUav[cur].get();
	_context->CSSetShader(state->lumaShader.get(), nullptr, 0);
	_context->CSSetShaderResources(0, 1, &inputSrv);
	_context->CSSetUnorderedAccessViews(0, 1, &lumaUav, nullptr);
	_context->Dispatch((_halfWidth + 15) / 16, (_halfHeight + 15) / 16, 1);

	ID3D11ShaderResourceView* nullSrvs[2]{};
	ID3D11UnorderedAccessView* nullUav = nullptr;
	_context->CSSetShaderResources(0, 1, nullSrvs);
	_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

	if (!_hasHistory) {
		static constexpr float ZERO[4]{};
		_context->ClearUnorderedAccessViewFloat(_fullFlowUav.get(), ZERO);
		_context->CSSetShader(nullptr, nullptr, 0);
		state->currentLuma = prev;
		_hasHistory = true;
		return true;
	}

	ID3D11ShaderResourceView* estimateSrvs[2]{ state->lumaSrv[cur].get(), state->lumaSrv[prev].get() };
	ID3D11UnorderedAccessView* halfUav = _halfFlowUav.get();
	_context->CSSetShader(_estimateShader.get(), nullptr, 0);
	_context->CSSetShaderResources(0, 2, estimateSrvs);
	_context->CSSetUnorderedAccessViews(0, 1, &halfUav, nullptr);
	_context->Dispatch((_halfWidth + 7) / 8, (_halfHeight + 7) / 8, 1);

	_context->CSSetShaderResources(0, 2, nullSrvs);
	_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

	ID3D11ShaderResourceView* halfSrv = _halfFlowSrv.get();
	ID3D11UnorderedAccessView* fullUav = _fullFlowUav.get();
	ID3D11SamplerState* sampler = state->linearClampSampler.get();
	_context->CSSetShader(_upsampleShader.get(), nullptr, 0);
	_context->CSSetShaderResources(0, 1, &halfSrv);
	_context->CSSetSamplers(0, 1, &sampler);
	_context->CSSetUnorderedAccessViews(0, 1, &fullUav, nullptr);
	_context->Dispatch((_width + 15) / 16, (_height + 15) / 16, 1);

	ID3D11SamplerState* nullSampler = nullptr;
	_context->CSSetShaderResources(0, 1, nullSrvs);
	_context->CSSetSamplers(0, 1, &nullSampler);
	_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	_context->CSSetShader(nullptr, nullptr, 0);

	state->currentLuma = prev;
	return true;
}

}
