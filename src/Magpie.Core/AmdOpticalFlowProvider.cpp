#include "pch.h"
#include "AmdOpticalFlowProvider.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "Logger.h"
#include "NativeBackendTiming.h"

#ifdef MP_ENABLE_AMD_OPTICAL_FLOW
#include "AmdOpticalFlowRefinement.h"
#include "D3D12QueueHelper.h"
#include <d3d12.h>
#include <ffx_dx12.h>
#include <ffx_opticalflow.h>

namespace Magpie {

namespace {

// FFX 2.3.0 allocates level-6 luma with input dimensions >> 6.
constexpr uint32_t AMD_OPTICAL_FLOW_MIN_ESTIMATION_DIMENSION = 64;

constexpr char PREPARE_INPUT_HLSL[] = R"(
Texture2D<float4> Source : register(t0);
SamplerState LinearClamp : register(s0);
RWTexture2D<float4> Target : register(u0);
cbuffer Params : register(b0) {
    uint2 TargetExtent;
    float2 InvTargetExtent;
    float HdrLumaScale;
    uint UseBilinear;
    uint2 Padding;
};
[numthreads(8, 8, 1)]
void Prepare(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= TargetExtent)) return;
    float4 value = UseBilinear != 0
        ? Source.SampleLevel(LinearClamp, (float2(tid.xy) + 0.5) * InvTargetExtent, 0)
        : Source.Load(int3(tid.xy, 0));
    if (HdrLumaScale > 0) {
        float3 safeRgb = float3(
            isfinite(value.r) ? value.r : 0.0,
            isfinite(value.g) ? value.g : 0.0,
            isfinite(value.b) ? value.b : 0.0);
        float luma = max(0.0, dot(safeRgb, float3(0.2126, 0.7152, 0.0722)));
        value.rgb = saturate(log2(1.0 + luma) * HdrLumaScale);
    }
    Target[tid.xy] = value;
}
)";

constexpr char DENSIFY_HLSL[] = R"(
Texture2D<int2> SparseFlow : register(t0);
RWTexture2D<float2> DenseMotion : register(u0);
cbuffer Params : register(b0) {
    uint2 SourceExtent;
    uint2 OpticalFlowExtent;
    uint2 SparseExtent;
    float2 VectorScale;
};
int2 LoadFlow(int2 p) {
    p = clamp(p, int2(0, 0), int2(SparseExtent) - 1);
    return SparseFlow.Load(int3(p, 0));
}
[numthreads(8, 8, 1)]
void Densify(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= SourceExtent)) return;
    float2 opticalPixel = (float2(tid.xy) + 0.5) *
        (float2(OpticalFlowExtent) / float2(SourceExtent));
    float2 sparsePos = opticalPixel / 8.0 - 0.5;
    int2 p0 = int2(floor(sparsePos));
    float2 f = frac(sparsePos);
    float2 a = float2(LoadFlow(p0));
    float2 b = float2(LoadFlow(p0 + int2(1, 0)));
    float2 c = float2(LoadFlow(p0 + int2(0, 1)));
    float2 d = float2(LoadFlow(p0 + int2(1, 1)));
    DenseMotion[tid.xy] = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y) *
        VectorScale;
}
)";

constexpr char DENSIFY_TILED_HLSL[] = R"(
Texture2D<int2> SparseFlow : register(t0);
RWTexture2D<float2> DenseMotion : register(u0);
cbuffer Params : register(b0) {
    uint2 SourceExtent;
    uint2 OpticalFlowExtent;
    uint2 SparseExtent;
    float2 VectorScale;
};
groupshared int2 sFlow[4][4];
int2 LoadFlow(int2 p) {
    p = clamp(p, int2(0, 0), int2(SparseExtent) - 1);
    return SparseFlow.Load(int3(p, 0));
}
[numthreads(16, 16, 1)]
void Densify(uint3 tid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    float2 ratio = float2(OpticalFlowExtent) / float2(SourceExtent);
    int2 base = int2(floor(((float2(gid.xy * 16u) + 0.5) * ratio) / 8.0 - 0.5));
    if (gtid.x < 4u && gtid.y < 4u) {
        sFlow[gtid.y][gtid.x] = LoadFlow(base + int2(gtid.x, gtid.y));
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(tid.xy >= SourceExtent)) return;
    float2 opticalPixel = (float2(tid.xy) + 0.5) * ratio;
    float2 sparsePos = opticalPixel / 8.0 - 0.5;
    int2 p0 = int2(floor(sparsePos));
    float2 f = frac(sparsePos);
    int2 rel = p0 - base;
    float2 a, b, c, d;
    if (rel.x >= 0 && rel.y >= 0 && rel.x <= 2 && rel.y <= 2) {
        a = float2(sFlow[rel.y][rel.x]);
        b = float2(sFlow[rel.y][rel.x + 1]);
        c = float2(sFlow[rel.y + 1][rel.x]);
        d = float2(sFlow[rel.y + 1][rel.x + 1]);
    } else {
        a = float2(LoadFlow(p0));
        b = float2(LoadFlow(p0 + int2(1, 0)));
        c = float2(LoadFlow(p0 + int2(0, 1)));
        d = float2(LoadFlow(p0 + int2(1, 1)));
    }
    DenseMotion[tid.xy] = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y) *
        VectorScale;
}
)";

FrameGuidanceMetadata MakeMetadata(
	const FrameGuidanceFrame& frame,
	FrameGuidanceResetReason reason,
	bool isZero
) noexcept {
	return {
		.frameId = frame.frameId,
		.captureSequence = frame.captureSequence,
		.resourceGeneration = frame.resourceGeneration,
		.timestamp100ns = frame.timestamp100ns,
		.sourceExtent = frame.sourceExtent,
		.validRegion = frame.validRegion,
		.resetReason = reason,
		.valid = true,
		.isZero = isZero,
		.requiresHistoryReset = reason != FrameGuidanceResetReason::None
	};
}

bool WaitForFence(ID3D12Fence* fence, uint64_t value, HANDLE reusableEvent = nullptr) noexcept {
	if (!value || fence->GetCompletedValue() >= value) return true;
	wil::unique_event_nothrow tempEvent;
	HANDLE waitHandle = reusableEvent;
	if (!waitHandle) {
		if (FAILED(tempEvent.create())) return false;
		waitHandle = tempEvent.get();
	}
	if (FAILED(fence->SetEventOnCompletion(value, waitHandle))) return false;
	return WaitForSingleObject(waitHandle, 5000) == WAIT_OBJECT_0;
}

}

struct AmdOpticalFlowProvider::Impl {
	static constexpr uint32_t RING_SIZE = 4;

	~Impl() { Destroy(); }

	void Destroy() noexcept {
		if (context11) {
			context11->Flush();
		}
		if (queue12 && fence12 && lastSubmittedValue) {
			WaitForFence(fence12.get(), lastSubmittedValue, fenceEvent.get());
		}
		if (contextCreated) {
			ffxOpticalflowContextDestroy(&opticalFlowContext);
			contextCreated = false;
		}
		opticalFlowContext = {};
		backendScratch.clear();
		sharedInput11 = {};
		sharedInput12 = {};
		sparseFlow11 = {};
		sparseFlow12 = {};
		scd11 = {};
		scd12 = {};
		denseMotion = nullptr;
		denseConfidence = nullptr;
		inputTexture = nullptr;
		inputSrv = nullptr;
		sharedInputUav = {};
		sharedInputSrv = {};
		sparseFlowSrv = {};
		scdSrv = {};
		denseMotionUav = nullptr;
		denseConfidenceRtv = nullptr;
		prepareShader = nullptr;
		densifyShader = nullptr;
		linearClampSampler = nullptr;
		prepareParams = nullptr;
		densifyParams = nullptr;
		prepareParamsValid = false;
		densifyParamsValid = false;
		lastPrepareHdrLumaScale = -1.0f;
		refinement.reset();
		if (timestampReadback12 && timestampMapped) {
			timestampReadback12->Unmap(0, nullptr);
			timestampMapped = nullptr;
		}
		timestampReadback12 = nullptr;
		timestampHeap12 = nullptr;
		timestampFrequency = 0;
		slotD3d12Fence = {};
		slotD3d12Generation = {};
		slotHasD3d12Ts = {};
		nextD3d12TsSlot = 0;
		for (auto& slot : d3d11TimingSlots) {
			slot.preDisjoint = nullptr;
			slot.preStart = nullptr;
			slot.preEnd = nullptr;
			slot.postDisjoint = nullptr;
			slot.postStart = nullptr;
			slot.postEnd = nullptr;
			slot.generation = 0;
			slot.pending = false;
		}
		nextD3d11TsSlot = 0;
		d3d12TimingWindow.Reset();
		d3d11TimingWindow.Reset();
		gpuTimingSampleCount = 0;
		timingGeneration = 0;
		gpuTimingAvailable = false;
		commandList12 = nullptr;
		allocators12 = {};
		slotFence = {};
		ringSlot = 0;
		queue12 = nullptr;
		fence12 = nullptr;
		fence11 = nullptr;
		device12 = nullptr;
		device11 = nullptr;
		context11 = nullptr;
		extent = {};
		opticalFlowExtent = {};
		sparseExtent = {};
		lastSubmittedValue = 0;
		fenceValue = 0;
		historyValid = false;
		confidenceIsNormal = false;
		previousFrame = {};
	}

	bool CreateSharedTexture(
		DXGI_FORMAT format,
		uint32_t width,
		uint32_t height,
		UINT bindFlags,
		winrt::com_ptr<ID3D11Texture2D>& texture11,
		winrt::com_ptr<ID3D12Resource>& texture12
	) noexcept {
		D3D11_TEXTURE2D_DESC desc{
			.Width = width,
			.Height = height,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = format,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = bindFlags,
			.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE
		};
		HRESULT hr = device11->CreateTexture2D(&desc, nullptr, texture11.put());
		winrt::com_ptr<IDXGIResource1> dxgiResource;
		if (SUCCEEDED(hr)) hr = texture11->QueryInterface(
			IID_PPV_ARGS(dxgiResource.put()));
		HANDLE rawHandle = nullptr;
		if (SUCCEEDED(hr)) hr = dxgiResource->CreateSharedHandle(
			nullptr, GENERIC_ALL, nullptr, &rawHandle);
		wil::unique_handle handle(rawHandle);
		if (SUCCEEDED(hr)) hr = device12->OpenSharedHandle(
			handle.get(), IID_PPV_ARGS(texture12.put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("Create AMD OF shared texture failed", hr);
			return false;
		}
		return true;
	}

	bool CreateD3D12Texture(
		const FfxApiResourceDescription& source,
		winrt::com_ptr<ID3D12Resource>& resource
	) noexcept {
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = source.width;
		desc.Height = source.height;
		desc.DepthOrArraySize = static_cast<UINT16>(std::max(source.depth, 1u));
		desc.MipLevels = static_cast<UINT16>(std::max(source.mipCount, 1u));
		desc.Format = ffxGetDX12FormatFromSurfaceFormat(
			static_cast<FfxApiSurfaceFormat>(source.format));
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		D3D12_HEAP_PROPERTIES heap{ .Type = D3D12_HEAP_TYPE_DEFAULT };
		const HRESULT hr = device12->CreateCommittedResource(
			&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(resource.put()));
		if (FAILED(hr)) Logger::Get().ComError("Create AMD OF D3D12 texture failed", hr);
		return SUCCEEDED(hr);
	}

	bool CheckCapabilities() noexcept {
		D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{
			.HighestShaderModel = D3D_SHADER_MODEL_6_2
		};
		D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
		D3D12_FEATURE_DATA_FORMAT_SUPPORT format{
			.Format = DXGI_FORMAT_R16G16_SINT
		};
		return SUCCEEDED(device12->CheckFeatureSupport(
			D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel))) &&
			shaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_2 &&
			SUCCEEDED(device12->CheckFeatureSupport(
				D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1))) &&
			options1.WaveOps &&
			SUCCEEDED(device12->CheckFeatureSupport(
				D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format))) &&
			(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
	}

	bool CreateShaders() noexcept {
		winrt::com_ptr<ID3DBlob> blob;
		if (!DirectXHelper::CompileComputeShader(
			PREPARE_INPUT_HLSL, "Prepare", blob.put(),
			"FrameGuidance/AMD_OF_Prepare.hlsl")) return false;
		HRESULT hr = device11->CreateComputeShader(blob->GetBufferPointer(),
			blob->GetBufferSize(), nullptr, prepareShader.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("Create AMD OF prepare shader failed", hr);
			return false;
		}
		blob = nullptr;
		if (!DirectXHelper::CompileComputeShader(
			DENSIFY_TILED_HLSL, "Densify", blob.put(),
			"FrameGuidance/AMD_OF_Densify.hlsl")) return false;
		hr = device11->CreateComputeShader(blob->GetBufferPointer(),
			blob->GetBufferSize(), nullptr, densifyShader.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("Create AMD OF densify shader failed", hr);
			return false;
		}
		const D3D11_BUFFER_DESC prepareDesc{
			.ByteWidth = 32, .Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
		};
		const D3D11_BUFFER_DESC densifyDesc{
			.ByteWidth = 32, .Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
		};
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		hr = device11->CreateBuffer(&prepareDesc, nullptr, prepareParams.put());
		if (SUCCEEDED(hr)) hr = device11->CreateBuffer(&densifyDesc, nullptr, densifyParams.put());
		if (SUCCEEDED(hr)) hr = device11->CreateSamplerState(&samplerDesc, linearClampSampler.put());
		if (FAILED(hr)) Logger::Get().ComError("Create AMD OF shader constant buffers failed", hr);
		return SUCCEEDED(hr);
	}

	bool Create(
		DeviceResources& resources,
		FrameGuidanceExtent sourceExtent,
		AmdOpticalFlowMode requestedMode
	) noexcept {
		Destroy();
		initializationError = OpticalFlowInitializationError::CapabilityUnsupported;
		owner = &resources;
		mode = requestedMode;
		device11 = resources.GetD3DDevice();
		context11 = resources.GetD3DDC();
		extent = sourceExtent;
		activeRingSize = RING_SIZE;
		Logger::Get().Info(fmt::format("Initialize AMD OF: mode={} source={}x{} ringSlots={}",
			static_cast<uint32_t>(mode), extent.width, extent.height, activeRingSize));
		opticalFlowExtent = mode == AmdOpticalFlowMode::Performance ?
			FrameGuidanceExtent{ (extent.width + 1) / 2, (extent.height + 1) / 2 } :
			extent;
		if (opticalFlowExtent.width < AMD_OPTICAL_FLOW_MIN_ESTIMATION_DIMENSION ||
			opticalFlowExtent.height < AMD_OPTICAL_FLOW_MIN_ESTIMATION_DIMENSION) {
			Logger::Get().Warn(fmt::format(
				"AMD OF input too small: mode={} source={}x{} estimator={}x{} minimum={}x{}",
				static_cast<uint32_t>(mode), extent.width, extent.height, opticalFlowExtent.width,
				opticalFlowExtent.height, AMD_OPTICAL_FLOW_MIN_ESTIMATION_DIMENSION,
				AMD_OPTICAL_FLOW_MIN_ESTIMATION_DIMENSION));
			return false;
		}
		if (!device11 || !context11 || !extent.IsValid() || FAILED(
			D3D12CreateDevice(resources.GetGraphicsAdapter(), D3D_FEATURE_LEVEL_12_0,
				IID_PPV_ARGS(device12.put()))) || !CheckCapabilities()) {
			Logger::Get().Warn(
				"AMD OF unavailable: the selected adapter lacks D3D12 SM 6.2, "
				"wave operations, msad4, or R16G16_SINT UAV support");
			return false;
		}
		initializationError = OpticalFlowInitializationError::InteropFailed;

		HRESULT hr = CreatePrioritizedD3D12CommandQueue(
			device12.get(), D3D12_COMMAND_LIST_TYPE_DIRECT, queue12, "AMDOF",
			D3D12_COMMAND_QUEUE_PRIORITY_HIGH, L"MAGPIE_D3D12_QUEUE_PRIORITY_AMDOF",
			D3D12QueueRole::HeavyCompute);
		for (uint32_t i = 0; SUCCEEDED(hr) && i < RING_SIZE; ++i) {
			hr = device12->CreateCommandAllocator(
				D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocators12[i].put()));
		}
		if (SUCCEEDED(hr)) hr = device12->CreateCommandList(
			0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators12[0].get(), nullptr,
			IID_PPV_ARGS(commandList12.put()));
		if (SUCCEEDED(hr)) hr = commandList12->Close();
		if (SUCCEEDED(hr)) hr = device11->CreateFence(
			0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(fence11.put()));
		HANDLE rawFence = nullptr;
		if (SUCCEEDED(hr)) hr = fence11->CreateSharedHandle(
			nullptr, GENERIC_ALL, nullptr, &rawFence);
		wil::unique_handle fenceHandle(rawFence);
		if (SUCCEEDED(hr)) hr = device12->OpenSharedHandle(
			fenceHandle.get(), IID_PPV_ARGS(fence12.put()));
		if (SUCCEEDED(hr) && !fenceEvent) hr = fenceEvent.create();
		if (FAILED(hr)) {
			Logger::Get().ComError("Create AMD OF D3D12 queue/fence failed", hr);
			return false;
		}

		const size_t scratchSize = ffxGetScratchMemorySizeDX12(
			FFX_OPTICALFLOW_CONTEXT_COUNT);
		backendScratch.resize(scratchSize);
		FfxOpticalflowContextDescription contextDesc{
			.flags = 0,
			.resolution = { opticalFlowExtent.width, opticalFlowExtent.height }
		};
		FfxErrorCode ffxResult = ffxGetInterfaceDX12(
			&contextDesc.backendInterface, ffxGetDeviceDX12(device12.get()),
			backendScratch.data(), backendScratch.size(),
			FFX_OPTICALFLOW_CONTEXT_COUNT);
		if (ffxResult != FFX_OK) {
			Logger::Get().Error(fmt::format("AMD OF ffxGetInterfaceDX12 failed ({})",
				static_cast<int32_t>(ffxResult)));
			return false;
		}
		ffxResult = ffxOpticalflowContextCreate(&opticalFlowContext, &contextDesc);
		if (ffxResult != FFX_OK) {
			Logger::Get().Error(fmt::format("AMD OF ffxOpticalflowContextCreate failed ({})",
				static_cast<int32_t>(ffxResult)));
			return false;
		}
		contextCreated = true;

		FfxOpticalflowSharedResourceDescriptions shared{};
		ffxResult = ffxOpticalflowGetSharedResourceDescriptions(&opticalFlowContext, &shared);
		if (ffxResult != FFX_OK) {
			Logger::Get().Error(fmt::format("AMD OF query shared resources failed ({})",
				static_cast<int32_t>(ffxResult)));
			return false;
		}
		const auto& vectorDesc = shared.opticalFlowVector.resourceDescription;
		sparseExtent = { vectorDesc.width, vectorDesc.height };
		if (vectorDesc.format != FFX_API_SURFACE_FORMAT_R16G16_SINT) {
			Logger::Get().Error(fmt::format("AMD OF unexpected motion format {}",
				static_cast<uint32_t>(vectorDesc.format)));
			return false;
		}
		for (uint32_t i = 0; i < RING_SIZE; ++i) {
			if (!CreateSharedTexture(DXGI_FORMAT_R8G8B8A8_UNORM,
					opticalFlowExtent.width, opticalFlowExtent.height,
					D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
					sharedInput11[i], sharedInput12[i]) ||
				!CreateSharedTexture(DXGI_FORMAT_R16G16_SINT,
					vectorDesc.width, vectorDesc.height,
					D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
					sparseFlow11[i], sparseFlow12[i])) return false;
		}

		const auto& sceneChange = shared.opticalFlowSCD.resourceDescription;
		if (mode == AmdOpticalFlowMode::HigherQuality && AmdOpticalFlowRefinement::SupportsExtent(extent)) {
			if (sceneChange.format != FFX_API_SURFACE_FORMAT_R32_UINT ||
				sceneChange.width < 2 || sceneChange.height != 1) {
				Logger::Get().Error("Unexpected FidelityFX scene-change texture layout");
				return false;
			}
			for (uint32_t i = 0; i < RING_SIZE; ++i) {
				if (!CreateSharedTexture(DXGI_FORMAT_R32_UINT, sceneChange.width, sceneChange.height,
					D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, scd11[i], scd12[i])) return false;
			}
			refinement = std::make_unique<AmdOpticalFlowRefinement>();
			if (!refinement->Initialize(device11, extent, sparseExtent)) return false;
		} else {
			if (mode == AmdOpticalFlowMode::HigherQuality) {
				Logger::Get().Warn(fmt::format(
					"AMD OF Higher Quality needs both dimensions >= 256 pixels; using Quality at {}x{}",
					extent.width, extent.height));
			}
			for (uint32_t i = 0; i < RING_SIZE; ++i) {
				if (!CreateD3D12Texture(sceneChange, scd12[i])) return false;
			}
		}

		const UINT guideBind =
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		const UINT confidenceBind =
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		const UINT guideMisc = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		denseMotion = DirectXHelper::CreateTexture2D(
			device11, DXGI_FORMAT_R16G16_FLOAT, extent.width, extent.height,
			guideBind, D3D11_USAGE_DEFAULT, guideMisc);
		denseConfidence = DirectXHelper::CreateTexture2D(
			device11, DXGI_FORMAT_R8_UNORM, extent.width, extent.height,
			confidenceBind, D3D11_USAGE_DEFAULT, guideMisc);
		if (!denseMotion || !denseConfidence) {
			Logger::Get().Error("Create AMD OF dense output textures failed");
			return false;
		}
		hr = device11->CreateUnorderedAccessView(denseMotion.get(), nullptr, denseMotionUav.put());
		if (SUCCEEDED(hr)) hr = device11->CreateRenderTargetView(denseConfidence.get(), nullptr, denseConfidenceRtv.put());
		for (uint32_t i = 0; SUCCEEDED(hr) && i < RING_SIZE; ++i) {
			hr = device11->CreateUnorderedAccessView(sharedInput11[i].get(), nullptr, sharedInputUav[i].put());
			if (SUCCEEDED(hr)) hr = device11->CreateShaderResourceView(sparseFlow11[i].get(), nullptr, sparseFlowSrv[i].put());
			if (SUCCEEDED(hr) && refinement) {
				hr = device11->CreateShaderResourceView(sharedInput11[i].get(), nullptr, sharedInputSrv[i].put());
				if (SUCCEEDED(hr)) hr = device11->CreateShaderResourceView(scd11[i].get(), nullptr, scdSrv[i].put());
			}
		}
		if (FAILED(hr)) {
			Logger::Get().ComError("Create AMD OF input/output resource views failed", hr);
			return false;
		}
		if (!CreateShaders()) return false;
		CreateGpuTimingResources();

		resetReason = FrameGuidanceResetReason::Initialize;
		historyValid = false;
		Logger::Get().Info(fmt::format(
			"Frame Guidance AMD OF initialized: mode={} input={}x{} source={}x{} "
			"sparse={}x{} block=8x8 stages=7 ringSlots={} vendorIndependent=true "
			"convention=current-to-previous/source-pixels",
			refinement ? "HigherQuality-PyramidAffine" :
				mode == AmdOpticalFlowMode::Performance ? "Performance-50%" : "Quality-100%",
			opticalFlowExtent.width, opticalFlowExtent.height,
			extent.width, extent.height, sparseExtent.width, sparseExtent.height, activeRingSize));
		initializationError = OpticalFlowInitializationError::None;
		return true;
	}

	bool PrepareInput(const FrameGuidanceFrame& frame, uint32_t slot) noexcept {
		ID3D11Texture2D* source = frame.color;
		D3D11_TEXTURE2D_DESC sourceDesc{};
		source->GetDesc(&sourceDesc);
		float hdrLumaScale = 0.0f;
		const bool isLinearHdr = frame.colorDescription.transfer == HdrTransferFunction::Linear ||
			sourceDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
		if (isLinearHdr) {
			// Use the same bounded luma for FFX and the pyramid across all
			// quality modes, preserving contrast above scRGB reference white.
			const auto& color = frame.colorDescription;
			const float peak = color.displayPeakNits / std::max(color.referenceWhiteNits, 1.0f);
			hdrLumaScale = 1.f / std::log2(1.f + std::clamp(std::isfinite(peak) ? peak : 12.5f, 1.f, 125.f));
		}
		const bool sameExtent = extent == opticalFlowExtent;
		if (sameExtent && hdrLumaScale == 0.0f && sourceDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
			context11->CopyResource(sharedInput11[slot].get(), source);
			return true;
		}
		if (inputTexture != source || !inputSrv) {
			inputTexture = source;
			inputSrv = nullptr;
			if (FAILED(device11->CreateShaderResourceView(
				source, nullptr, inputSrv.put()))) return false;
		}
		if (!prepareParamsValid || lastPrepareHdrLumaScale != hdrLumaScale) {
			struct Params {
				uint32_t tw, th;
				float invTw, invTh;
				float hdrLumaScale;
				uint32_t useBilinear;
				uint32_t pad[2];
			};
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context11->Map(
				prepareParams.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				return false;
			}
			*static_cast<Params*>(mapped.pData) = {
				opticalFlowExtent.width, opticalFlowExtent.height,
				1.0f / float(opticalFlowExtent.width), 1.0f / float(opticalFlowExtent.height),
				hdrLumaScale, sameExtent ? 0u : 1u, {}
			};
			context11->Unmap(prepareParams.get(), 0);
			prepareParamsValid = true;
			lastPrepareHdrLumaScale = hdrLumaScale;
		}
		ID3D11ShaderResourceView* srv = inputSrv.get();
		ID3D11UnorderedAccessView* uav = sharedInputUav[slot].get();
		ID3D11Buffer* cb = prepareParams.get();
		ID3D11SamplerState* sampler = linearClampSampler.get();
		context11->CSSetShader(prepareShader.get(), nullptr, 0);
		context11->CSSetShaderResources(0, 1, &srv);
		context11->CSSetSamplers(0, 1, &sampler);
		context11->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context11->CSSetConstantBuffers(0, 1, &cb);
		context11->Dispatch(
			(opticalFlowExtent.width + 7) / 8,
			(opticalFlowExtent.height + 7) / 8, 1);
		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUav = nullptr;
		context11->CSSetShaderResources(0, 1, &nullSrv);
		context11->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		context11->CSSetShader(nullptr, nullptr, 0);
		return true;
	}

	bool Densify(uint32_t slot) noexcept {
		if (!densifyParamsValid) {
			struct Params {
				uint32_t sourceWidth, sourceHeight;
				uint32_t ofWidth, ofHeight;
				uint32_t sparseWidth, sparseHeight;
				float scaleX, scaleY;
			};
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context11->Map(
				densifyParams.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				return false;
			}
			*static_cast<Params*>(mapped.pData) = {
				extent.width, extent.height,
				opticalFlowExtent.width, opticalFlowExtent.height,
				sparseExtent.width, sparseExtent.height,
				float(extent.width) / float(opticalFlowExtent.width),
				float(extent.height) / float(opticalFlowExtent.height)
			};
			context11->Unmap(densifyParams.get(), 0);
			densifyParamsValid = true;
		}
		// FFX supplies no confidence surface: every valid pixel uses the same
		// conservative value. Reset frames clear it to zero; restore it once on
		// this ordered D3D11 context before the next valid output is consumed.
		if (!confidenceIsNormal) {
			static constexpr float CONFIDENCE[4]{ 0.65f, 0.65f, 0.65f, 0.65f };
			context11->ClearRenderTargetView(denseConfidenceRtv.get(), CONFIDENCE);
			confidenceIsNormal = true;
		}
		ID3D11ShaderResourceView* srv = sparseFlowSrv[slot].get();
		ID3D11UnorderedAccessView* uavs[]{
			denseMotionUav.get(), nullptr
		};
		ID3D11Buffer* cb = densifyParams.get();
		context11->CSSetShader(densifyShader.get(), nullptr, 0);
		context11->CSSetShaderResources(0, 1, &srv);
		context11->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);
		context11->CSSetConstantBuffers(0, 1, &cb);
		context11->Dispatch((extent.width + 15) / 16, (extent.height + 15) / 16, 1);
		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUavs[2]{};
		context11->CSSetShaderResources(0, 1, &nullSrv);
		context11->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		context11->CSSetShader(nullptr, nullptr, 0);
		return true;
	}

	struct TrimmedMean8 {
		std::array<double, 8> samples{};
		uint32_t count = 0;
		uint32_t next = 0;

		void Reset() noexcept { count = 0; next = 0; }
		void Add(double ms) noexcept {
			if (!std::isfinite(ms) || ms < 0.0 || ms > 250.0) return;
			samples[next] = ms;
			next = (next + 1) % uint32_t(samples.size());
			if (count < uint32_t(samples.size())) ++count;
		}
		double Mean() const noexcept {
			if (count == 0) return 0.0;
			double sum = 0.0;
			double minVal = samples[0], maxVal = samples[0];
			for (uint32_t i = 0; i < count; ++i) {
				sum += samples[i];
				if (samples[i] < minVal) minVal = samples[i];
				if (samples[i] > maxVal) maxVal = samples[i];
			}
			if (count >= 4) {
				return (sum - minVal - maxVal) / double(count - 2);
			}
			return sum / double(count);
		}
	};

	struct D3D11TimingSlot {
		winrt::com_ptr<ID3D11Query> preDisjoint;
		winrt::com_ptr<ID3D11Query> preStart;
		winrt::com_ptr<ID3D11Query> preEnd;
		winrt::com_ptr<ID3D11Query> postDisjoint;
		winrt::com_ptr<ID3D11Query> postStart;
		winrt::com_ptr<ID3D11Query> postEnd;
		uint64_t generation = 0;
		bool pending = false;
	};

	static constexpr uint32_t D3D12_TS_SLOTS = 3;
	static constexpr uint32_t D3D11_TS_SLOTS = 4;

	void CreateGpuTimingResources() noexcept {
		UINT64 freq = 0;
		if (SUCCEEDED(queue12->GetTimestampFrequency(&freq)) && freq > 0) {
			D3D12_QUERY_HEAP_DESC qh{};
			qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
			qh.Count = D3D12_TS_SLOTS * 2;
			if (SUCCEEDED(device12->CreateQueryHeap(&qh, IID_PPV_ARGS(timestampHeap12.put())))) {
				D3D12_HEAP_PROPERTIES hp{ .Type = D3D12_HEAP_TYPE_READBACK };
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				rd.Width = D3D12_TS_SLOTS * 2 * sizeof(uint64_t);
				rd.Height = 1;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.SampleDesc.Count = 1;
				rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				void* mapped = nullptr;
				if (SUCCEEDED(device12->CreateCommittedResource(
						&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
						nullptr, IID_PPV_ARGS(timestampReadback12.put()))) &&
					SUCCEEDED(timestampReadback12->Map(0, nullptr, &mapped))) {
					timestampMapped = static_cast<const uint64_t*>(mapped);
					timestampFrequency = freq;
				} else {
					timestampHeap12 = nullptr;
					timestampReadback12 = nullptr;
				}
			}
		}
		bool d3d11Ok = true;
		for (auto& slot : d3d11TimingSlots) {
			D3D11_QUERY_DESC qd{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			if (FAILED(device11->CreateQuery(&qd, slot.preDisjoint.put())) ||
				FAILED(device11->CreateQuery(&qd, slot.postDisjoint.put()))) {
				d3d11Ok = false;
				break;
			}
			qd.Query = D3D11_QUERY_TIMESTAMP;
			if (FAILED(device11->CreateQuery(&qd, slot.preStart.put())) ||
				FAILED(device11->CreateQuery(&qd, slot.preEnd.put())) ||
				FAILED(device11->CreateQuery(&qd, slot.postStart.put())) ||
				FAILED(device11->CreateQuery(&qd, slot.postEnd.put()))) {
				d3d11Ok = false;
				break;
			}
		}
		if (!d3d11Ok) {
			for (auto& slot : d3d11TimingSlots) {
				slot.preDisjoint = nullptr;
				slot.preStart = nullptr;
				slot.preEnd = nullptr;
				slot.postDisjoint = nullptr;
				slot.postStart = nullptr;
				slot.postEnd = nullptr;
				slot.pending = false;
			}
		}
		gpuTimingAvailable = (timestampMapped != nullptr && timestampFrequency > 0) && d3d11Ok;
	}

	void PollGpuTimings() noexcept {
		if (!gpuTimingAvailable) return;
		const uint64_t completed = fence12 ? fence12->GetCompletedValue() : 0;
		if (completed != UINT64_MAX && timestampMapped && timestampFrequency > 0) {
			for (uint32_t i = 0; i < D3D12_TS_SLOTS; ++i) {
				if (!slotHasD3d12Ts[i] || completed < slotD3d12Fence[i]) continue;
				const uint64_t t0 = timestampMapped[i * 2u + 0];
				const uint64_t t1 = timestampMapped[i * 2u + 1];
				slotHasD3d12Ts[i] = 0;
				if (slotD3d12Generation[i] != timingGeneration) continue;
				if (t1 >= t0) {
					d3d12TimingWindow.Add(double(t1 - t0) * 1000.0 / double(timestampFrequency));
					++gpuTimingSampleCount;
				}
			}
		}
		for (auto& slot : d3d11TimingSlots) {
			if (!slot.pending) continue;
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT preDisjoint{};
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT postDisjoint{};
			uint64_t preStart = 0, preEnd = 0, postStart = 0, postEnd = 0;
			if (context11->GetData(slot.preDisjoint.get(), &preDisjoint, sizeof(preDisjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context11->GetData(slot.preStart.get(), &preStart, sizeof(preStart), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context11->GetData(slot.preEnd.get(), &preEnd, sizeof(preEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context11->GetData(slot.postDisjoint.get(), &postDisjoint, sizeof(postDisjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context11->GetData(slot.postStart.get(), &postStart, sizeof(postStart), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context11->GetData(slot.postEnd.get(), &postEnd, sizeof(postEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
				continue;
			}
			slot.pending = false;
			if (slot.generation != timingGeneration) continue;
			if (preDisjoint.Disjoint || !preDisjoint.Frequency || preEnd < preStart ||
				postDisjoint.Disjoint || !postDisjoint.Frequency || postEnd < postStart) {
				continue;
			}
			const double preMs = double(preEnd - preStart) * 1000.0 / double(preDisjoint.Frequency);
			const double postMs = double(postEnd - postStart) * 1000.0 / double(postDisjoint.Frequency);
			d3d11TimingWindow.Add(preMs + postMs);
		}
	}

	D3D11TimingSlot* AcquireD3D11TimingSlot() noexcept {
		if (!gpuTimingAvailable || (!timingEnabled && !NativeBackendTiming::Enabled)) return nullptr;
		auto& slot = d3d11TimingSlots[nextD3d11TsSlot++ % D3D11_TS_SLOTS];
		if (slot.pending) return nullptr;
		slot.generation = timingGeneration;
		return &slot;
	}

	DeviceResources* owner = nullptr;
	ID3D11Device5* device11 = nullptr;
	ID3D11DeviceContext4* context11 = nullptr;
	winrt::com_ptr<ID3D12Device> device12;
	winrt::com_ptr<ID3D12CommandQueue> queue12;
	std::array<winrt::com_ptr<ID3D12CommandAllocator>, RING_SIZE> allocators12;
	winrt::com_ptr<ID3D12GraphicsCommandList> commandList12;
	winrt::com_ptr<ID3D11Fence> fence11;
	winrt::com_ptr<ID3D12Fence> fence12;
	wil::unique_event_nothrow fenceEvent;
	std::array<winrt::com_ptr<ID3D11Texture2D>, RING_SIZE> sharedInput11;
	std::array<winrt::com_ptr<ID3D12Resource>, RING_SIZE> sharedInput12;
	std::array<winrt::com_ptr<ID3D11Texture2D>, RING_SIZE> sparseFlow11;
	std::array<winrt::com_ptr<ID3D12Resource>, RING_SIZE> sparseFlow12;
	std::array<winrt::com_ptr<ID3D11Texture2D>, RING_SIZE> scd11;
	std::array<winrt::com_ptr<ID3D12Resource>, RING_SIZE> scd12;
	winrt::com_ptr<ID3D11Texture2D> denseMotion;
	winrt::com_ptr<ID3D11Texture2D> denseConfidence;
	ID3D11Texture2D* inputTexture = nullptr;
	winrt::com_ptr<ID3D11ShaderResourceView> inputSrv;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, RING_SIZE> sharedInputUav;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, RING_SIZE> sharedInputSrv;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, RING_SIZE> sparseFlowSrv;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, RING_SIZE> scdSrv;
	winrt::com_ptr<ID3D11UnorderedAccessView> denseMotionUav;
	winrt::com_ptr<ID3D11RenderTargetView> denseConfidenceRtv;
	winrt::com_ptr<ID3D11ComputeShader> prepareShader;
	winrt::com_ptr<ID3D11ComputeShader> densifyShader;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler;
	winrt::com_ptr<ID3D11Buffer> prepareParams;
	winrt::com_ptr<ID3D11Buffer> densifyParams;
	bool prepareParamsValid = false;
	bool densifyParamsValid = false;
	float lastPrepareHdrLumaScale = -1.0f;
	std::unique_ptr<AmdOpticalFlowRefinement> refinement;
	std::vector<uint8_t> backendScratch;
	FfxOpticalflowContext opticalFlowContext{};
	FrameGuidanceExtent extent{};
	FrameGuidanceExtent opticalFlowExtent{};
	FrameGuidanceExtent sparseExtent{};
	AmdOpticalFlowMode mode = AmdOpticalFlowMode::Quality;
	AmdOpticalFlowHdrProtocol hdrProtocol{};
	FrameGuidanceFrame previousFrame{};
	FrameGuidanceResetReason resetReason = FrameGuidanceResetReason::Initialize;
	uint64_t fenceValue = 0;
	uint64_t lastSubmittedValue = 0;
	std::array<uint64_t, RING_SIZE> slotFence{};
	uint32_t ringSlot = 0;
	uint32_t activeRingSize = RING_SIZE;
	uint64_t executeCount = 0;
	winrt::com_ptr<ID3D12QueryHeap> timestampHeap12;
	winrt::com_ptr<ID3D12Resource> timestampReadback12;
	const uint64_t* timestampMapped = nullptr;
	uint64_t timestampFrequency = 0;
	std::array<uint64_t, D3D12_TS_SLOTS> slotD3d12Fence{};
	std::array<uint64_t, D3D12_TS_SLOTS> slotD3d12Generation{};
	std::array<uint8_t, D3D12_TS_SLOTS> slotHasD3d12Ts{};
	uint32_t nextD3d12TsSlot = 0;
	std::array<D3D11TimingSlot, D3D11_TS_SLOTS> d3d11TimingSlots;
	uint32_t nextD3d11TsSlot = 0;
	TrimmedMean8 d3d12TimingWindow;
	TrimmedMean8 d3d11TimingWindow;
	uint64_t gpuTimingSampleCount = 0;
	uint64_t timingGeneration = 0;
	bool gpuTimingAvailable = false;
	bool timingEnabled = false;
	bool contextCreated = false;
	bool historyValid = false;
	bool confidenceIsNormal = false;
	OpticalFlowInitializationError initializationError =
		OpticalFlowInitializationError::ProviderUnavailable;
};

AmdOpticalFlowProvider::AmdOpticalFlowProvider(AmdOpticalFlowMode mode) :
	_mode(mode), _impl(std::make_unique<Impl>()) {}

AmdOpticalFlowProvider::~AmdOpticalFlowProvider() = default;

bool AmdOpticalFlowProvider::Initialize(
	DeviceResources& resources,
	FrameGuidanceExtent sourceExtent
) noexcept {
	Logger::Get().Info("AMDOF capability v1: FSR3-FG required input");
	_impl->hdrProtocol = _hdrProtocol;
	_impl->timingEnabled = _timingEnabled;
	return _impl->Create(resources, sourceExtent, _mode);
}

bool AmdOpticalFlowProvider::BeginFrame(
	const FrameGuidanceFrame& frame,
	MotionVectorProviderOutput& output
) noexcept {
	Impl& impl = *_impl;
	const auto fail = [&impl] {
		impl.historyValid = false;
		impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
		return false;
	};
	if (impl.historyValid && !frame.ContinuesMotionHistory(impl.previousFrame)) {
		Reset(FrameGuidanceResetReason::CaptureInterrupted);
	}
	const auto prepareStart = std::chrono::steady_clock::now();
	if (!frame.color || frame.sourceExtent != impl.extent || !impl.contextCreated) return fail();
	// Wait only on this ring slot's fence (from RING_SIZE frames ago) so we do not stall
	// the CPU on the immediately-preceding frame's D3D12 execution or D3D11 readback.
	const uint32_t slot = impl.ringSlot;
	if (impl.slotFence[slot] && impl.fence12->GetCompletedValue() < impl.slotFence[slot]) {
		impl.context11->Flush();
	}
	if (!WaitForFence(impl.fence12.get(), impl.slotFence[slot], impl.fenceEvent.get())) return fail();
	const bool timingActive = impl.gpuTimingAvailable && (impl.timingEnabled || NativeBackendTiming::Enabled);
	if (timingActive) impl.PollGpuTimings();

	const bool resetFrame = !impl.historyValid ||
		impl.resetReason != FrameGuidanceResetReason::None;
	Impl::D3D11TimingSlot* d3d11Timing = !resetFrame ? impl.AcquireD3D11TimingSlot() : nullptr;
	if (d3d11Timing) {
		impl.context11->Begin(d3d11Timing->preDisjoint.get());
		impl.context11->End(d3d11Timing->preStart.get());
	}
	if (!impl.PrepareInput(frame, slot)) {
		if (d3d11Timing) impl.context11->End(d3d11Timing->preDisjoint.get());
		return fail();
	}
	if (d3d11Timing) {
		impl.context11->End(d3d11Timing->preEnd.get());
		impl.context11->End(d3d11Timing->preDisjoint.get());
	}

	const auto prepareEnd = std::chrono::steady_clock::now();
	const uint64_t inputReady = ++impl.fenceValue;
	HRESULT hr = impl.context11->Signal(impl.fence11.get(), inputReady);
	impl.context11->Flush();
	if (SUCCEEDED(hr)) hr = impl.queue12->Wait(impl.fence12.get(), inputReady);
	if (SUCCEEDED(hr)) hr = impl.allocators12[slot]->Reset();
	if (SUCCEEDED(hr)) hr = impl.commandList12->Reset(
		impl.allocators12[slot].get(), nullptr);
	if (FAILED(hr)) return fail();

	FfxOpticalflowDispatchDescription dispatch{
		.commandList = ffxGetCommandListDX12(impl.commandList12.get()),
		.color = ffxGetResourceDX12(
			impl.sharedInput12[slot].get(),
			ffxGetResourceDescriptionDX12(impl.sharedInput12[slot].get()),
			L"Magpie AMD OF color", FFX_API_RESOURCE_STATE_COMMON),
		.opticalFlowVector = ffxGetResourceDX12(
			impl.sparseFlow12[slot].get(),
			ffxGetResourceDescriptionDX12(
				impl.sparseFlow12[slot].get(), FFX_API_RESOURCE_USAGE_UAV),
			L"Magpie AMD OF vector", FFX_API_RESOURCE_STATE_COMMON),
		.opticalFlowSCD = ffxGetResourceDX12(
			impl.scd12[slot].get(),
			ffxGetResourceDescriptionDX12(
				impl.scd12[slot].get(), FFX_API_RESOURCE_USAGE_UAV),
			L"Magpie AMD OF SCD", FFX_API_RESOURCE_STATE_COMMON),
		.reset = resetFrame,
		.backbufferTransferFunction =
#ifdef FFX_API_BACKBUFFER_TRANSFER_FUNCTION_LINEAR
			impl.hdrProtocol.transfer == GroupBTransfer::Linear ?
			FFX_API_BACKBUFFER_TRANSFER_FUNCTION_LINEAR :
#endif
			FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB,
		.minMaxLuminance = { impl.hdrProtocol.minMaxLuminance[0], impl.hdrProtocol.minMaxLuminance[1] }
	};
	const auto opticalFlowStart = std::chrono::steady_clock::now();
	uint32_t d3d12TsSlot = Impl::D3D12_TS_SLOTS;
	if (!resetFrame && timingActive && impl.timestampHeap12 && impl.timestampReadback12) {
		const uint32_t candidate = impl.nextD3d12TsSlot++ % Impl::D3D12_TS_SLOTS;
		if (!impl.slotHasD3d12Ts[candidate]) {
			d3d12TsSlot = candidate;
			impl.commandList12->EndQuery(
				impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, d3d12TsSlot * 2u);
		}
	}
	const FfxErrorCode result = ffxOpticalflowContextDispatch(&impl.opticalFlowContext, &dispatch);
	if (d3d12TsSlot < Impl::D3D12_TS_SLOTS && result == FFX_OK) {
		impl.commandList12->EndQuery(
			impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, d3d12TsSlot * 2u + 1u);
		impl.commandList12->ResolveQueryData(
			impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, d3d12TsSlot * 2u, 2,
			impl.timestampReadback12.get(), d3d12TsSlot * 2u * sizeof(uint64_t));
	}
	hr = impl.commandList12->Close();
	if (result != FFX_OK || FAILED(hr)) return fail();
	ID3D12CommandList* lists[]{ impl.commandList12.get() };
	impl.queue12->ExecuteCommandLists(1, lists);
	const uint64_t outputReady = ++impl.fenceValue;
	impl.lastSubmittedValue = outputReady;
	impl.slotFence[slot] = outputReady;
	impl.ringSlot = (slot + 1) % impl.activeRingSize;
	if (d3d12TsSlot < Impl::D3D12_TS_SLOTS) {
		impl.slotD3d12Fence[d3d12TsSlot] = outputReady;
		impl.slotD3d12Generation[d3d12TsSlot] = impl.timingGeneration;
		impl.slotHasD3d12Ts[d3d12TsSlot] = 1;
	}
	if (FAILED(impl.queue12->Signal(impl.fence12.get(), outputReady))) return fail();
	if (FAILED(impl.context11->Wait(impl.fence11.get(), outputReady))) return fail();
	const auto opticalFlowEnd = std::chrono::steady_clock::now();

	if (d3d11Timing) {
		impl.context11->Begin(d3d11Timing->postDisjoint.get());
		impl.context11->End(d3d11Timing->postStart.get());
	}
	if (impl.refinement && !impl.refinement->Evaluate(impl.context11, impl.sharedInputSrv[slot].get(),
		impl.sparseFlowSrv[slot].get(), impl.scdSrv[slot].get(), impl.denseMotionUav.get(),
		resetFrame)) {
		if (d3d11Timing) impl.context11->End(d3d11Timing->postDisjoint.get());
		return fail();
	}
	if (resetFrame) {
		static constexpr float ZERO[4]{};
		impl.context11->ClearUnorderedAccessViewFloat(
			impl.denseMotionUav.get(), ZERO);
		impl.context11->ClearRenderTargetView(
			impl.denseConfidenceRtv.get(), ZERO);
		impl.confidenceIsNormal = false;
	} else if (impl.refinement) {
		if (!impl.confidenceIsNormal) {
			static constexpr float CONFIDENCE[4]{ 0.65f, 0.65f, 0.65f, 0.65f };
			impl.context11->ClearRenderTargetView(impl.denseConfidenceRtv.get(), CONFIDENCE);
			impl.confidenceIsNormal = true;
		}
	} else if (!impl.Densify(slot)) {
		if (d3d11Timing) impl.context11->End(d3d11Timing->postDisjoint.get());
		return fail();
	}
	if (d3d11Timing) {
		impl.context11->End(d3d11Timing->postEnd.get());
		impl.context11->End(d3d11Timing->postDisjoint.get());
		d3d11Timing->pending = true;
	}
	const uint64_t postReadDone = ++impl.fenceValue;
	if (SUCCEEDED(impl.context11->Signal(impl.fence11.get(), postReadDone))) {
		impl.slotFence[slot] = postReadDone;
		impl.lastSubmittedValue = std::max(impl.lastSubmittedValue, postReadDone);
	}
	const auto densifyEnd = std::chrono::steady_clock::now();
	++impl.executeCount;
	if (impl.executeCount <= 2 || impl.executeCount % 120 == 0) {
		Logger::Get().Info(fmt::format(
			"Frame Guidance AMD OF timing frameId={} executeCount={} "
			"prepareSubmit={:.3f} ms opticalFlowSubmit={:.3f} ms "
			"densifySubmit={:.3f} ms totalSubmit={:.3f} ms",
			frame.frameId, impl.executeCount,
			std::chrono::duration<double, std::milli>(
				prepareEnd - prepareStart).count(),
			std::chrono::duration<double, std::milli>(
				opticalFlowEnd - opticalFlowStart).count(),
			std::chrono::duration<double, std::milli>(
				densifyEnd - opticalFlowEnd).count(),
			std::chrono::duration<double, std::milli>(
				densifyEnd - opticalFlowStart).count()));
	}

	const FrameGuidanceMetadata metadata = MakeMetadata(
		frame, impl.resetReason, resetFrame);
	output.motion = {
		.texture = impl.denseMotion.get(),
		.format = DXGI_FORMAT_R16G16_FLOAT,
		.metadata = metadata
	};
	output.confidence = {
		.texture = impl.denseConfidence.get(),
		.format = DXGI_FORMAT_R8_UNORM,
		.metadata = metadata
	};
	output.motionPair = resetFrame ? FrameGuidanceMotionPair{} :
		FrameGuidanceMotionPair{ frame.frameId, impl.previousFrame.frameId,
			frame.captureSequence, impl.previousFrame.captureSequence, true };
	impl.previousFrame = frame;
	impl.historyValid = true;
	impl.resetReason = FrameGuidanceResetReason::None;
	return true;
}

void AmdOpticalFlowProvider::Reset(FrameGuidanceResetReason reason) noexcept {
	_impl->historyValid = false;
	_impl->resetReason = reason;
}

bool AmdOpticalFlowProvider::Resize(FrameGuidanceExtent sourceExtent) noexcept {
	if (!_impl->owner) return false;
	_impl->timingEnabled = _timingEnabled;
	const bool result = _impl->Create(*_impl->owner, sourceExtent, _mode);
	if (result) _impl->resetReason = FrameGuidanceResetReason::Resize;
	return result;
}

OpticalFlowInitializationError
AmdOpticalFlowProvider::InitializationError() const noexcept {
	return _impl->initializationError;
}

double AmdOpticalFlowProvider::LastGpuMilliseconds() const noexcept {
	if (!_impl || !_impl->gpuTimingAvailable) return -1.0;
	return _impl->d3d12TimingWindow.Mean() + _impl->d3d11TimingWindow.Mean();
}

uint64_t AmdOpticalFlowProvider::LastGpuSampleCount() const noexcept {
	return _impl ? _impl->gpuTimingSampleCount : 0;
}

void AmdOpticalFlowProvider::SetTimingEnabled(bool enabled) noexcept {
	_timingEnabled = enabled;
	if (_impl && _impl->timingEnabled != enabled) {
		_impl->timingEnabled = enabled;
		++_impl->timingGeneration;
		_impl->d3d12TimingWindow.Reset();
		_impl->d3d11TimingWindow.Reset();
		_impl->gpuTimingSampleCount = 0;
	}
}

}

#else

namespace Magpie {

struct AmdOpticalFlowProvider::Impl {
	OpticalFlowInitializationError initializationError =
		OpticalFlowInitializationError::ProviderUnavailable;
};
AmdOpticalFlowProvider::AmdOpticalFlowProvider(AmdOpticalFlowMode mode) :
	_mode(mode), _impl(std::make_unique<Impl>()) {}
AmdOpticalFlowProvider::~AmdOpticalFlowProvider() = default;
bool AmdOpticalFlowProvider::Initialize(
	DeviceResources&, FrameGuidanceExtent) noexcept { return false; }
bool AmdOpticalFlowProvider::BeginFrame(
	const FrameGuidanceFrame&, MotionVectorProviderOutput&) noexcept { return false; }
void AmdOpticalFlowProvider::Reset(FrameGuidanceResetReason) noexcept {}
bool AmdOpticalFlowProvider::Resize(FrameGuidanceExtent) noexcept { return false; }
OpticalFlowInitializationError
AmdOpticalFlowProvider::InitializationError() const noexcept {
	return _impl->initializationError;
}
double AmdOpticalFlowProvider::LastGpuMilliseconds() const noexcept { return -1.0; }
uint64_t AmdOpticalFlowProvider::LastGpuSampleCount() const noexcept { return 0; }
void AmdOpticalFlowProvider::SetTimingEnabled(bool enabled) noexcept { _timingEnabled = enabled; }

}

#endif
