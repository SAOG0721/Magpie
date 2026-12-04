#include "pch.h"
#include "FrameTrace.h"
#include "NvidiaOpticalFlowProvider.h"
#include "NativeBackendTiming.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "Logger.h"
#include "ScalingWindow.h"

#ifdef MP_ENABLE_NVIDIA_OPTICAL_FLOW
#include "D3D12QueueHelper.h"
#include <d3d12.h>
#include <nvOpticalFlowD3D12.h>

namespace Magpie {

namespace {

constexpr char DENSIFY_FLOW_HLSL[] = R"(
Texture2D<int2> ForwardFlow : register(t0);
RWTexture2D<float2> DenseMotion : register(u0);

cbuffer Params : register(b0) {
    uint2 SourceExtent;
    uint2 FlowExtent;
    uint GridSize;
    uint3 Padding;
};

float2 LoadFlow(int2 p) {
    p = clamp(p, int2(0, 0), int2(FlowExtent) - 1);
    return float2(ForwardFlow.Load(int3(p, 0))) / 32.0;
}

[numthreads(8, 8, 1)]
void Densify(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= SourceExtent)) return;

    float2 p = float2(tid.xy) + 0.5;
    float2 gridPos = p / float(GridSize) - 0.5;
    int2 p0 = int2(floor(gridPos));
    float2 f = frac(gridPos);
    DenseMotion[tid.xy] = lerp(
        lerp(LoadFlow(p0), LoadFlow(p0 + int2(1, 0)), f.x),
        lerp(LoadFlow(p0 + int2(0, 1)), LoadFlow(p0 + int2(1, 1)), f.x),
        f.y);
}
)";

constexpr char DENSIFY_FLOW_TILED_HLSL[] = R"(
Texture2D<int2> ForwardFlow : register(t0);
RWTexture2D<float2> DenseMotion : register(u0);

cbuffer Params : register(b0) {
    uint2 SourceExtent;
    uint2 FlowExtent;
    uint GridSize;
    uint3 Padding;
};

groupshared float2 sFlow[10][10];

float2 LoadFlow(int2 p) {
    p = clamp(p, int2(0, 0), int2(FlowExtent) - 1);
    return float2(ForwardFlow.Load(int3(p, 0))) / 32.0;
}

[numthreads(16, 16, 1)]
void Densify(uint3 tid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    float invGrid = 1.0 / float(GridSize);
    int2 base = int2(floor((float2(gid.xy * 16u) + 0.5) * invGrid - 0.5));
    // Exact footprint: 6x6 for GridSize=4, 10x10 for GridSize=2, 4x4 for GridSize=8.
    uint tileSpan = min(10u, (16u + GridSize - 1u) / GridSize + 2u);
    if (gtid.x < tileSpan && gtid.y < tileSpan) {
        sFlow[gtid.y][gtid.x] = LoadFlow(base + int2(gtid.x, gtid.y));
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(tid.xy >= SourceExtent)) return;

    float2 p = float2(tid.xy) + 0.5;
    float2 gridPos = p * invGrid - 0.5;
    int2 p0 = int2(floor(gridPos));
    float2 f = frac(gridPos);
    int2 rel = p0 - base;
    int maxRel = int(tileSpan) - 2;
    float2 a, b, c, d;
    if (rel.x >= 0 && rel.y >= 0 && rel.x <= maxRel && rel.y <= maxRel) {
        a = sFlow[rel.y][rel.x];
        b = sFlow[rel.y][rel.x + 1];
        c = sFlow[rel.y + 1][rel.x];
        d = sFlow[rel.y + 1][rel.x + 1];
    } else {
        a = LoadFlow(p0);
        b = LoadFlow(p0 + int2(1, 0));
        c = LoadFlow(p0 + int2(0, 1));
        d = LoadFlow(p0 + int2(1, 1));
    }
    DenseMotion[tid.xy] = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
)";

constexpr char HDR_TO_NVOF_HLSL[] = R"(
cbuffer ConvertConstants : register(b0) {
    float InvWhiteScale;
    float3 Padding;
};
Texture2D<float4> Source : register(t0);
RWTexture2D<float4> Target : register(u0);
[numthreads(8, 8, 1)]
void Convert(uint3 tid : SV_DispatchThreadID) {
    uint width, height; Target.GetDimensions(width, height);
    if (tid.x >= width || tid.y >= height) return;
    float4 value = Source.Load(int3(tid.xy, 0));
    float3 safeRgb = float3(
        isfinite(value.r) ? value.r : 0.0,
        isfinite(value.g) ? value.g : 0.0,
        isfinite(value.b) ? value.b : 0.0);
    float scale = (isfinite(InvWhiteScale) && InvWhiteScale > 0.0) ? InvWhiteScale : 1.0;
    float3 c = clamp(safeRgb * scale, 0.0, 65504.0);
    float3 mapped = c / (1.0 + c);
    float alpha = isfinite(value.a) ? saturate(value.a) : 1.0;
    Target[tid.xy] = float4(mapped, alpha);
}
)";

constexpr char HDR_TO_NVOF_GRAY8_HLSL[] = R"(
cbuffer ConvertConstants : register(b0) {
    float InvWhiteScale;
    float3 Padding;
};
Texture2D<float4> Source : register(t0);
RWTexture2D<unorm float> Target : register(u0);
[numthreads(8, 8, 1)]
void Convert(uint3 tid : SV_DispatchThreadID) {
    uint width, height; Target.GetDimensions(width, height);
    if (tid.x >= width || tid.y >= height) return;
    float4 value = Source.Load(int3(tid.xy, 0));
    float3 safeRgb = float3(
        isfinite(value.r) ? value.r : 0.0,
        isfinite(value.g) ? value.g : 0.0,
        isfinite(value.b) ? value.b : 0.0);
    float scale = (isfinite(InvWhiteScale) && InvWhiteScale > 0.0) ? InvWhiteScale : 1.0;
    float luma = clamp(dot(safeRgb * scale, float3(0.2126, 0.7152, 0.0722)), 0.0, 65504.0);
    Target[tid.xy] = luma / (1.0 + luma);
}
)";

constexpr char SDR_SWIZZLE_TO_NVOF_HLSL[] = R"(
Texture2D<float4> Source : register(t0);
RWTexture2D<unorm float4> Target : register(u0);
[numthreads(8, 8, 1)]
void Convert(uint3 tid : SV_DispatchThreadID) {
    uint width, height; Target.GetDimensions(width, height);
    if (tid.x >= width || tid.y >= height) return;
    Target[tid.xy] = Source.Load(int3(tid.xy, 0));
}
)";

constexpr char SDR_TO_NVOF_GRAY8_HLSL[] = R"(
Texture2D<float4> Source : register(t0);
RWTexture2D<unorm float> Target : register(u0);
[numthreads(8, 8, 1)]
void Convert(uint3 tid : SV_DispatchThreadID) {
    uint width, height; Target.GetDimensions(width, height);
    if (tid.x >= width || tid.y >= height) return;
    float3 rgb = Source.Load(int3(tid.xy, 0)).rgb;
    Target[tid.xy] = saturate(dot(rgb, float3(0.299, 0.587, 0.114)));
}
)";

template <typename T>
T GetExport(HMODULE module, const char* name) noexcept {
	return reinterpret_cast<T>(GetProcAddress(module, name));
}

bool HasFormat(const std::vector<DXGI_FORMAT>& formats, DXGI_FORMAT value) {
	return std::find(formats.begin(), formats.end(), value) != formats.end();
}

bool IsSdrRgba8Format(DXGI_FORMAT format) noexcept {
	return format == DXGI_FORMAT_B8G8R8A8_UNORM ||
		format == DXGI_FORMAT_R8G8B8A8_UNORM;
}

bool WaitForFence(ID3D12Fence* fence, uint64_t value, HANDLE reusableEvent = nullptr) noexcept {
	if (!value || !fence || fence->GetCompletedValue() >= value) return true;
	wil::unique_event_nothrow tempEvent;
	HANDLE waitHandle = reusableEvent;
	if (!waitHandle) {
		if (FAILED(tempEvent.create())) return false;
		waitHandle = tempEvent.get();
	}
	if (FAILED(fence->SetEventOnCompletion(value, waitHandle))) return false;
	return WaitForSingleObject(waitHandle, 5000) == WAIT_OBJECT_0;
}

constexpr std::array<float, 2> DecodeS105(int16_t x, int16_t y) noexcept {
	return { float(x) / 32.0f, float(y) / 32.0f };
}

// Compile-time convention probes for the two axis cases used by the manual
// translation test. NVOF stores five fractional bits and we preserve X/Y signs.
static_assert(DecodeS105(64, 0)[0] == 2.0f);
static_assert(DecodeS105(0, -96)[1] == -3.0f);

struct NvofProfile {
	uint32_t gridSize;
	NV_OF_PERF_LEVEL perfLevel;
	std::string_view label;
	std::string_view perfLabel;
};

constexpr NvofProfile ResolveProfile(
	NvidiaOpticalFlowQuality quality
) noexcept {
	switch (quality) {
	case NvidiaOpticalFlowQuality::Performance:
		return { 4, NV_OF_PERF_LEVEL_FAST, "4F", "FAST" };
	case NvidiaOpticalFlowQuality::Quality:
		return { 4, NV_OF_PERF_LEVEL_SLOW, "4S", "SLOW" };
	case NvidiaOpticalFlowQuality::HighQuality:
		return { 2, NV_OF_PERF_LEVEL_MEDIUM, "2M", "MEDIUM" };
	case NvidiaOpticalFlowQuality::HighestQuality:
		return { 2, NV_OF_PERF_LEVEL_SLOW, "2S", "SLOW" };
	case NvidiaOpticalFlowQuality::Balanced:
	default:
		return { 4, NV_OF_PERF_LEVEL_MEDIUM, "4M", "MEDIUM" };
	}
}

FrameGuidanceMetadata MakeMetadata(
	const FrameGuidanceFrame& frame,
	FrameGuidanceResetReason resetReason,
	bool isZero
) noexcept {
	return {
		.frameId = frame.frameId,
		.captureSequence = frame.captureSequence,
		.resourceGeneration = frame.resourceGeneration,
		.timestamp100ns = frame.timestamp100ns,
		.sourceExtent = frame.sourceExtent,
		.validRegion = frame.validRegion,
		.resetReason = resetReason,
		.valid = true,
		.isZero = isZero,
		.requiresHistoryReset = resetReason != FrameGuidanceResetReason::None
	};
}

struct NvofTimingSummary {
	double average = 0.0;
	double p95 = 0.0;
	double p99 = 0.0;
	double maximum = 0.0;
	size_t count = 0;
};

struct NvofTimingWindow {
	static constexpr size_t CAPACITY = 120;
	std::array<double, CAPACITY> values{};
	size_t count = 0;
	size_t next = 0;

	void Add(double value) noexcept {
		values[next] = value;
		next = (next + 1) % CAPACITY;
		count = std::min(count + 1, CAPACITY);
	}

	NvofTimingSummary Summarize() const noexcept {
		NvofTimingSummary result{ .count = count };
		if (!count) return result;
		std::array<double, CAPACITY> sorted{};
		std::copy_n(values.begin(), count, sorted.begin());
		std::sort(sorted.begin(), sorted.begin() + count);
		double total = 0.0;
		for (size_t i = 0; i < count; ++i) total += sorted[i];
		result.average = total / static_cast<double>(count);
		result.p95 = sorted[std::min(count - 1, (count * 95 + 99) / 100 - 1)];
		result.p99 = sorted[std::min(count - 1, (count * 99 + 99) / 100 - 1)];
		result.maximum = sorted[count - 1];
		return result;
	}
};

}

struct NvidiaOpticalFlowProvider::Impl {
	using CreateApiFn = NV_OF_STATUS(NVOFAPI*)(
		uint32_t, NV_OF_D3D12_API_FUNCTION_LIST*);
	using GetMaxVersionFn = NV_OF_STATUS(NVOFAPI*)(uint32_t*);
	static constexpr uint32_t INPUT_RING_SIZE = 4;
	static constexpr uint32_t FLOW_RING_SIZE = 4;
	static constexpr uint32_t GPU_TIMING_SLOT_COUNT = 4;

	struct D3D12TimingSlot {
		winrt::com_ptr<ID3D12CommandAllocator> allocStart;
		winrt::com_ptr<ID3D12CommandAllocator> allocEnd;
		uint64_t fenceValue = 0;
		uint64_t generation = 0;
		bool pending = false;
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

	~Impl() { DestroySession(); }

	void DestroySession() noexcept {
		// 1. Drain all pending GPU work (OFA, D3D12 timestamp CLs, and D3D11 Densify).
		if (fence12 && lastSubmittedFence) {
			WaitForFence(fence12.get(), lastSubmittedFence, fenceEvent.get());
		}
		if (queue12 && fence12) {
			const uint64_t drain12 = ++fenceValue;
			if (SUCCEEDED(queue12->Signal(fence12.get(), drain12))) {
				WaitForFence(fence12.get(), drain12, fenceEvent.get());
			}
		}
		if (context && fence11 && fence12) {
			const uint64_t drain11 = ++fenceValue;
			if (SUCCEEDED(context->Signal(fence11.get(), drain11))) {
				context->Flush();
				WaitForFence(fence12.get(), drain11, fenceEvent.get());
			}
		}

		// 2. Unregister all NVOF D3D12 resources.
		if (session && api.nvOFUnregisterResourceD3D12) {
			for (NvOFGPUBufferHandle& handle : registeredInput) {
				if (handle) {
					NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12 unreg{ handle };
					api.nvOFUnregisterResourceD3D12(&unreg);
					handle = nullptr;
				}
			}
			for (NvOFGPUBufferHandle& handle : registeredFlow) {
				if (handle) {
					NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12 unreg{ handle };
					api.nvOFUnregisterResourceD3D12(&unreg);
					handle = nullptr;
				}
			}
		}
		for (NvOFGPUBufferHandle& handle : registeredInput) handle = nullptr;
		for (NvOFGPUBufferHandle& handle : registeredFlow) handle = nullptr;

		// 3. Release registered ID3D12Resources BEFORE nvOFDestroy(session) to avoid
		// an NVIDIA driver (nvwgf2umx.dll) access violation when nvOFExecuteD3D12
		// was invoked with explicit fence points.
		for (auto& texture : input12) texture = nullptr;
		for (auto& texture : flow12) texture = nullptr;

		// 4. Destroy the NVOF session.
		if (session && api.nvOFDestroy) {
			api.nvOFDestroy(session);
		}
		session = nullptr;
		api = {};

		// 5. Release D3D12 timing resources, queue, fence, and device.
		if (timestampReadback12 && timestampMapped) {
			timestampReadback12->Unmap(0, nullptr);
			timestampMapped = nullptr;
		}
		timestampReadback12 = nullptr;
		timestampHeap12 = nullptr;
		timestampFrequency = 0;
		tsListStart = nullptr;
		tsListEnd = nullptr;
		for (D3D12TimingSlot& slot : d3d12TimingSlots) {
			slot.allocStart = nullptr;
			slot.allocEnd = nullptr;
			slot.fenceValue = 0;
			slot.generation = 0;
			slot.pending = false;
		}
		queue12 = nullptr;
		fence12 = nullptr;
		device12 = nullptr;

		// 6. Release D3D11 textures, views, shaders, timing queries, and fence.
		for (auto& texture : input) texture = nullptr;
		for (auto& uav : inputUav) uav = nullptr;
		for (auto& texture : flow) texture = nullptr;
		for (auto& srv : flowSrv) srv = nullptr;
		motion = nullptr;
		confidence = nullptr;
		motionUav = nullptr;
		confidenceRtv = nullptr;
		densifyShader = nullptr;
		paramsBuffer = nullptr;
		hdrConvertConstants = nullptr;
		lastHdrInvWhiteScale = 0.0f;
		hdrConvertConstantsValid = false;
		hdrToNvofShader = nullptr;
		sdrSwizzleToNvofShader = nullptr;
		convertSourceSrv = nullptr;
		convertSourceTexture = nullptr;
		convertSourceFormat = DXGI_FORMAT_UNKNOWN;
		loggedSdrSwizzle = false;
		for (D3D11TimingSlot& slot : d3d11TimingSlots) {
			slot.preDisjoint = nullptr;
			slot.preStart = nullptr;
			slot.preEnd = nullptr;
			slot.postDisjoint = nullptr;
			slot.postStart = nullptr;
			slot.postEnd = nullptr;
			slot.generation = 0;
			slot.pending = false;
		}
		fence11 = nullptr;

		// 7. Unload driver DLLs last after all COM objects are released.
		if (module) {
			FreeLibrary(module);
			module = nullptr;
		}
		if (d3d12Module) {
			FreeLibrary(d3d12Module);
			d3d12Module = nullptr;
		}

		inputSlotFence = {};
		flowSlotFence = {};
		fenceValue = 0;
		lastSubmittedFence = 0;
		gpuTimingWindow = {};
		d3d12TimingWindow.Reset();
		d3d11TimingWindow.Reset();
		nextD3d12TimingSlot = 0;
		nextD3d11TimingSlot = 0;
		timingFrameCounter = 0;
		gpuTimingSampleCount = 0;
		timingGeneration = 0;
		gpuTimingAvailable = false;
		profileLabel = {};
		inputDxgiFormat = DXGI_FORMAT_UNKNOWN;
		inputBufferFormat = NV_OF_BUFFER_FORMAT_ABGR8;
		gridSize = 0;
		previousSlot = 0;
		flowSlot = 0;
		confidenceIsNormal = false;
		paramsInitialized = false;
		historyValid = false;
		previousFrame = {};
		resources = nullptr;
		device = nullptr;
		context = nullptr;
		extent = {};
	}

	bool CreateGpuTimingResources() noexcept {
		bool d3d12Ok = false;
		UINT64 freq = 0;
		if (queue12 && SUCCEEDED(queue12->GetTimestampFrequency(&freq)) && freq > 0) {
			D3D12_QUERY_HEAP_DESC qh{};
			qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
			qh.Count = GPU_TIMING_SLOT_COUNT * 2;
			HRESULT hr = device12->CreateQueryHeap(&qh, IID_PPV_ARGS(timestampHeap12.put()));
			if (SUCCEEDED(hr)) {
				D3D12_HEAP_PROPERTIES hp{ .Type = D3D12_HEAP_TYPE_READBACK };
				D3D12_RESOURCE_DESC rd{};
				rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				rd.Width = GPU_TIMING_SLOT_COUNT * 2 * sizeof(uint64_t);
				rd.Height = 1;
				rd.DepthOrArraySize = 1;
				rd.MipLevels = 1;
				rd.SampleDesc.Count = 1;
				rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				void* mapped = nullptr;
				hr = device12->CreateCommittedResource(
					&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
					nullptr, IID_PPV_ARGS(timestampReadback12.put()));
				if (SUCCEEDED(hr)) {
					hr = timestampReadback12->Map(0, nullptr, &mapped);
				}
				if (SUCCEEDED(hr) && mapped) {
					timestampMapped = static_cast<const uint64_t*>(mapped);
					timestampFrequency = freq;
					for (D3D12TimingSlot& slot : d3d12TimingSlots) {
						hr = device12->CreateCommandAllocator(
							D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(slot.allocStart.put()));
						if (FAILED(hr)) break;
						hr = device12->CreateCommandAllocator(
							D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(slot.allocEnd.put()));
						if (FAILED(hr)) break;
					}
					if (SUCCEEDED(hr)) {
						hr = device12->CreateCommandList(
							0, D3D12_COMMAND_LIST_TYPE_DIRECT, d3d12TimingSlots[0].allocStart.get(), nullptr,
							IID_PPV_ARGS(tsListStart.put()));
					}
					if (SUCCEEDED(hr)) hr = tsListStart->Close();
					if (SUCCEEDED(hr)) {
						hr = device12->CreateCommandList(
							0, D3D12_COMMAND_LIST_TYPE_DIRECT, d3d12TimingSlots[0].allocEnd.get(), nullptr,
							IID_PPV_ARGS(tsListEnd.put()));
					}
					if (SUCCEEDED(hr)) hr = tsListEnd->Close();
					d3d12Ok = SUCCEEDED(hr);
				}
			}
			if (!d3d12Ok) {
				if (timestampReadback12 && timestampMapped) {
					timestampReadback12->Unmap(0, nullptr);
					timestampMapped = nullptr;
				}
				timestampReadback12 = nullptr;
				timestampHeap12 = nullptr;
				timestampFrequency = 0;
				tsListStart = nullptr;
				tsListEnd = nullptr;
				for (D3D12TimingSlot& slot : d3d12TimingSlots) {
					slot.allocStart = nullptr;
					slot.allocEnd = nullptr;
					slot.pending = false;
				}
			}
		}

		bool d3d11Ok = true;
		for (D3D11TimingSlot& slot : d3d11TimingSlots) {
			D3D11_QUERY_DESC qd{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			if (FAILED(device->CreateQuery(&qd, slot.preDisjoint.put())) ||
				FAILED(device->CreateQuery(&qd, slot.postDisjoint.put()))) {
				d3d11Ok = false;
				break;
			}
			qd.Query = D3D11_QUERY_TIMESTAMP;
			if (FAILED(device->CreateQuery(&qd, slot.preStart.put())) ||
				FAILED(device->CreateQuery(&qd, slot.preEnd.put())) ||
				FAILED(device->CreateQuery(&qd, slot.postStart.put())) ||
				FAILED(device->CreateQuery(&qd, slot.postEnd.put()))) {
				d3d11Ok = false;
				break;
			}
		}
		if (!d3d11Ok) {
			for (D3D11TimingSlot& slot : d3d11TimingSlots) {
				slot.preDisjoint = nullptr;
				slot.preStart = nullptr;
				slot.preEnd = nullptr;
				slot.postDisjoint = nullptr;
				slot.postStart = nullptr;
				slot.postEnd = nullptr;
				slot.pending = false;
			}
		}
		return d3d12Ok && d3d11Ok;
	}

	void PollGpuTimings() noexcept {
		if (!gpuTimingAvailable) return;
		const uint64_t completed = fence12 ? fence12->GetCompletedValue() : 0;
		if (completed != UINT64_MAX && timestampMapped && timestampFrequency > 0) {
			for (uint32_t i = 0; i < GPU_TIMING_SLOT_COUNT; ++i) {
				D3D12TimingSlot& slot = d3d12TimingSlots[i];
				if (!slot.pending || completed < slot.fenceValue) continue;
				const uint64_t t0 = timestampMapped[i * 2u + 0];
				const uint64_t t1 = timestampMapped[i * 2u + 1];
				slot.pending = false;
				if (slot.generation != timingGeneration) continue;
				if (t1 < t0) continue;
				const double ofMs = double(t1 - t0) * 1000.0 / double(timestampFrequency);
				d3d12TimingWindow.Add(ofMs);
				const double totalMs = ofMs + d3d11TimingWindow.Mean();
				gpuTimingWindow.Add(totalMs);
				++gpuTimingSampleCount;
				if constexpr (NativeBackendTiming::Enabled) {
					if (gpuTimingSampleCount <= 4 || gpuTimingSampleCount % 120 == 0) {
						const NvofTimingSummary timing = gpuTimingWindow.Summarize();
						Logger::Get().Info(fmt::format(
							"Frame Guidance NVOF GPU interval: profile={} samples={} d3d12OfMs={:.3f} "
							"d3d11PrePostMs={:.3f} avg={:.3f} ms p95={:.3f} ms p99={:.3f} ms max={:.3f} ms",
							profileLabel, timing.count, d3d12TimingWindow.Mean(), d3d11TimingWindow.Mean(),
							timing.average, timing.p95, timing.p99, timing.maximum));
					}
				}
			}
		}

		for (D3D11TimingSlot& slot : d3d11TimingSlots) {
			if (!slot.pending) continue;
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT preDisjoint{};
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT postDisjoint{};
			uint64_t preStart = 0, preEnd = 0, postStart = 0, postEnd = 0;
			if (context->GetData(slot.preDisjoint.get(), &preDisjoint, sizeof(preDisjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context->GetData(slot.preStart.get(), &preStart, sizeof(preStart), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context->GetData(slot.preEnd.get(), &preEnd, sizeof(preEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context->GetData(slot.postDisjoint.get(), &postDisjoint, sizeof(postDisjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context->GetData(slot.postStart.get(), &postStart, sizeof(postStart), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context->GetData(slot.postEnd.get(), &postEnd, sizeof(postEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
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
		D3D11TimingSlot& slot = d3d11TimingSlots[nextD3d11TimingSlot++ % GPU_TIMING_SLOT_COUNT];
		if (slot.pending) return nullptr;
		slot.generation = timingGeneration;
		return &slot;
	}

	uint32_t AcquireD3D12TimingSlot() noexcept {
		if (!gpuTimingAvailable || (!timingEnabled && !NativeBackendTiming::Enabled)) return GPU_TIMING_SLOT_COUNT;
		const uint32_t idx = nextD3d12TimingSlot++ % GPU_TIMING_SLOT_COUNT;
		return d3d12TimingSlots[idx].pending ? GPU_TIMING_SLOT_COUNT : idx;
	}

	bool QueryFormats(
		NV_OF_BUFFER_USAGE usage,
		std::vector<DXGI_FORMAT>& formats
	) noexcept {
		uint32_t count = 0;
		if (api.nvOFGetSurfaceFormatCountD3D12(
			session, usage, NV_OF_MODE_OPTICALFLOW, &count) != NV_OF_SUCCESS ||
			count == 0 || count > 64) {
			return false;
		}
		formats.resize(count);
		return api.nvOFGetSurfaceFormatD3D12(
			session, usage, NV_OF_MODE_OPTICALFLOW,
			formats.data()) == NV_OF_SUCCESS;
	}

	std::vector<uint32_t> QueryCaps(NV_OF_CAPS cap) noexcept {
		uint32_t count = 0;
		if (!api.nvOFGetCaps ||
			api.nvOFGetCaps(session, cap, nullptr, &count) != NV_OF_SUCCESS ||
			count == 0 || count > 64) {
			return {};
		}
		std::vector<uint32_t> values(count);
		if (api.nvOFGetCaps(session, cap, values.data(), &count) != NV_OF_SUCCESS) {
			return {};
		}
		values.resize(count);
		return values;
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
		HRESULT hr = device->CreateTexture2D(&desc, nullptr, texture11.put());
		winrt::com_ptr<IDXGIResource1> dxgiResource;
		if (SUCCEEDED(hr)) hr = texture11->QueryInterface(IID_PPV_ARGS(dxgiResource.put()));
		HANDLE rawHandle = nullptr;
		if (SUCCEEDED(hr)) hr = dxgiResource->CreateSharedHandle(
			nullptr, GENERIC_ALL, nullptr, &rawHandle);
		wil::unique_handle handle(rawHandle);
		if (SUCCEEDED(hr)) hr = device12->OpenSharedHandle(
			handle.get(), IID_PPV_ARGS(texture12.put()));
		if (FAILED(hr)) {
			Logger::Get().ComError("Create NVOF shared texture failed", hr);
			return false;
		}
		return true;
	}

	bool Register(ID3D12Resource* resource, NvOFGPUBufferHandle& handle) noexcept {
		if (!api.nvOFRegisterResourceD3D12 || !resource) return false;
		NV_OF_REGISTER_RESOURCE_PARAMS_D3D12 reg{};
		reg.resource = resource;
		reg.hOFGpuBuffer = &handle;
		return api.nvOFRegisterResourceD3D12(session, &reg) == NV_OF_SUCCESS && handle;
	}

	bool CreateTextures() noexcept {
		const UINT sourceBind = inputDxgiFormat == DXGI_FORMAT_NV12
			? D3D11_BIND_SHADER_RESOURCE
			: (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		for (uint32_t i = 0; i < INPUT_RING_SIZE; ++i) {
			if (!CreateSharedTexture(
				inputDxgiFormat, extent.width, extent.height,
				sourceBind, input[i], input12[i])) {
				return false;
			}
			if ((sourceBind & D3D11_BIND_UNORDERED_ACCESS) != 0 &&
				FAILED(device->CreateUnorderedAccessView(
					input[i].get(), nullptr, inputUav[i].put()))) {
				return false;
			}
		}

		const uint32_t flowWidth = (extent.width + gridSize - 1) / gridSize;
		const uint32_t flowHeight = (extent.height + gridSize - 1) / gridSize;
		for (uint32_t i = 0; i < FLOW_RING_SIZE; ++i) {
			if (!CreateSharedTexture(
				DXGI_FORMAT_R16G16_SINT, flowWidth, flowHeight,
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				flow[i], flow12[i])) {
				return false;
			}
			if (FAILED(device->CreateShaderResourceView(
				flow[i].get(), nullptr, flowSrv[i].put()))) {
				return false;
			}
		}

		constexpr UINT GUIDE_BIND =
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		constexpr UINT CONFIDENCE_BIND =
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		motion = DirectXHelper::CreateSharedTexture2D(
			device, DXGI_FORMAT_R16G16_FLOAT, extent.width, extent.height,
			GUIDE_BIND, "NVOF/Motion");
		confidence = DirectXHelper::CreateSharedTexture2D(
			device, DXGI_FORMAT_R8_UNORM, extent.width, extent.height,
			CONFIDENCE_BIND, "NVOF/Confidence");
		const HRESULT motionHr = motion
			? device->CreateUnorderedAccessView(motion.get(), nullptr, motionUav.put())
			: E_FAIL;
		if (FAILED(motionHr)) {
			Logger::Get().ComError(fmt::format(
				"Create NVOF resource failed: role=NVOF/Motion format={} extent={}x{}",
				static_cast<uint32_t>(DXGI_FORMAT_R16G16_FLOAT),
				extent.width, extent.height), motionHr);
			return false;
		}
		const HRESULT confidenceHr = confidence
			? device->CreateRenderTargetView(confidence.get(), nullptr, confidenceRtv.put())
			: E_FAIL;
		if (FAILED(confidenceHr)) {
			Logger::Get().ComError(fmt::format(
				"Create NVOF resource failed: role=NVOF/Confidence format={} extent={}x{}",
				static_cast<uint32_t>(DXGI_FORMAT_R8_UNORM),
				extent.width, extent.height), confidenceHr);
			return false;
		}

		for (uint32_t i = 0; i < INPUT_RING_SIZE; ++i) {
			if (!Register(input12[i].get(), registeredInput[i])) return false;
		}
		for (uint32_t i = 0; i < FLOW_RING_SIZE; ++i) {
			if (!Register(flow12[i].get(), registeredFlow[i])) return false;
		}
		return true;
	}

	bool CreatePostProcess() noexcept {
		const bool targetGray8 = inputDxgiFormat == DXGI_FORMAT_R8_UNORM;
		winrt::com_ptr<ID3DBlob> hdrBlob;
		if (!DirectXHelper::CompileComputeShader(
			targetGray8 ? HDR_TO_NVOF_GRAY8_HLSL : HDR_TO_NVOF_HLSL, "Convert", hdrBlob.put(),
			"FrameGuidance/NVOF_HdrToInput.hlsl") ||
			FAILED(device->CreateComputeShader(hdrBlob->GetBufferPointer(),
				hdrBlob->GetBufferSize(), nullptr, hdrToNvofShader.put()))) return false;
		winrt::com_ptr<ID3DBlob> sdrSwizzleBlob;
		if (!DirectXHelper::CompileComputeShader(
			targetGray8 ? SDR_TO_NVOF_GRAY8_HLSL : SDR_SWIZZLE_TO_NVOF_HLSL, "Convert", sdrSwizzleBlob.put(),
			"FrameGuidance/NVOF_SdrSwizzleToInput.hlsl") ||
			FAILED(device->CreateComputeShader(sdrSwizzleBlob->GetBufferPointer(),
				sdrSwizzleBlob->GetBufferSize(), nullptr, sdrSwizzleToNvofShader.put()))) return false;
		winrt::com_ptr<ID3DBlob> shaderBlob;
		if (!DirectXHelper::CompileComputeShader(
			DENSIFY_FLOW_TILED_HLSL, "Densify", shaderBlob.put(),
			"FrameGuidance/NVOF_Densify.hlsl")) {
			return false;
		}
		if (FAILED(device->CreateComputeShader(
			shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize(), nullptr,
			densifyShader.put()))) {
			return false;
		}
		const D3D11_BUFFER_DESC desc{
			.ByteWidth = 32,
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
		};
		if (FAILED(device->CreateBuffer(&desc, nullptr, paramsBuffer.put()))) {
			return false;
		}
		const D3D11_BUFFER_DESC hdrDesc{
			.ByteWidth = 16,
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
		};
		return SUCCEEDED(device->CreateBuffer(&hdrDesc, nullptr, hdrConvertConstants.put()));
	}

	bool CreateSession(
		DeviceResources& deviceResources,
		FrameGuidanceExtent newExtent,
		NvidiaOpticalFlowQuality requestedQuality
	) noexcept {
		DestroySession();
		initializationError = OpticalFlowInitializationError::ProviderUnavailable;
		bool initialized = false;
		auto rollback = wil::scope_exit([&]() noexcept {
			if (initialized) return;
			const OpticalFlowInitializationError error = initializationError;
			DestroySession();
			initializationError = error;
		});
		resources = &deviceResources;
		device = deviceResources.GetD3DDevice();
		context = deviceResources.GetD3DDC();
		extent = newExtent;
		if (!device || !context || !extent.IsValid()) return false;
		DXGI_ADAPTER_DESC1 adapterDesc{};
		if (!deviceResources.GetGraphicsAdapter() || FAILED(
			deviceResources.GetGraphicsAdapter()->GetDesc1(&adapterDesc)) ||
			adapterDesc.VendorId != 0x10DE) {
			Logger::Get().Warn(
				"NVOF unavailable: selected adapter is not an NVIDIA adapter; "
				"select AMD OF or None");
			return false;
		}

		d3d12Module = LoadLibraryExW(
			L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!d3d12Module) {
			Logger::Get().Warn("NVOF unavailable: d3d12.dll was not found");
			return false;
		}
		auto createD3D12Device = GetExport<PFN_D3D12_CREATE_DEVICE>(
			d3d12Module, "D3D12CreateDevice");
		if (!createD3D12Device || FAILED(createD3D12Device(
			deviceResources.GetGraphicsAdapter(), D3D_FEATURE_LEVEL_12_0,
			IID_PPV_ARGS(device12.put())))) {
			Logger::Get().Warn("NVOF unavailable: failed to create D3D12 device");
			return false;
		}

		HRESULT hr = CreatePrioritizedD3D12CommandQueue(
			device12.get(), D3D12_COMMAND_LIST_TYPE_DIRECT, queue12, "NVOF",
			D3D12_COMMAND_QUEUE_PRIORITY_HIGH, nullptr, D3D12QueueRole::HeavyCompute);
		if (SUCCEEDED(hr)) hr = device->CreateFence(
			0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(fence11.put()));
		HANDLE rawFence = nullptr;
		if (SUCCEEDED(hr)) hr = fence11->CreateSharedHandle(
			nullptr, GENERIC_ALL, nullptr, &rawFence);
		wil::unique_handle fenceHandle(rawFence);
		if (SUCCEEDED(hr)) hr = device12->OpenSharedHandle(
			fenceHandle.get(), IID_PPV_ARGS(fence12.put()));
		if (SUCCEEDED(hr) && !fenceEvent) hr = fenceEvent.create();
		if (FAILED(hr)) {
			Logger::Get().ComError("Create NVOF D3D12 queue/fence failed", hr);
			initializationError = OpticalFlowInitializationError::InteropFailed;
			return false;
		}

		module = LoadLibraryExW(
			L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!module) {
			Logger::Get().Warn(
				"NVOF unavailable: driver nvofapi64.dll was not found");
			return false;
		}
		auto createApi = GetExport<CreateApiFn>(
			module, "NvOFAPICreateInstanceD3D12");
		if (!createApi) return false;
		uint32_t driverVersion = NV_OF_API_VERSION;
		if (auto getMaxVersion = GetExport<GetMaxVersionFn>(
			module, "NvOFGetMaxSupportedApiVersion")) {
			if (getMaxVersion(&driverVersion) != NV_OF_SUCCESS ||
				driverVersion < NV_OF_API_VERSION) {
				Logger::Get().Warn("NVOF unavailable: NVIDIA driver API is too old");
				return false;
			}
		}
		if (createApi(NV_OF_API_VERSION, &api) != NV_OF_SUCCESS ||
			!api.nvCreateOpticalFlowD3D12 || !api.nvOFInit ||
			!api.nvOFGetSurfaceFormatCountD3D12 || !api.nvOFGetSurfaceFormatD3D12 ||
			!api.nvOFRegisterResourceD3D12 || !api.nvOFUnregisterResourceD3D12 ||
			!api.nvOFExecuteD3D12 || !api.nvOFDestroy) {
			return false;
		}
		if (api.nvCreateOpticalFlowD3D12(
			device12.get(), &session) != NV_OF_SUCCESS || !session) {
			return false;
		}

		std::vector<DXGI_FORMAT> inputFormats;
		std::vector<DXGI_FORMAT> outputFormats;
		if (!QueryFormats(NV_OF_BUFFER_USAGE_INPUT, inputFormats) ||
			!QueryFormats(NV_OF_BUFFER_USAGE_OUTPUT, outputFormats) ||
			!HasFormat(outputFormats, DXGI_FORMAT_R16G16_SINT)) {
			Logger::Get().Warn("NVOF required S10.5 output format unavailable");
			return false;
		}
		const bool hdrEnabled = ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() ||
			ScalingWindow::Get().Options().hdrComponents.captureHdr;
		bool r8UnormTypedUavStore = false;
		if (hdrEnabled && HasFormat(inputFormats, DXGI_FORMAT_R8_UNORM)) {
			UINT formatSupport = 0;
			D3D11_FEATURE_DATA_FORMAT_SUPPORT2 formatSupport2{ .InFormat = DXGI_FORMAT_R8_UNORM };
			r8UnormTypedUavStore =
				SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R8_UNORM, &formatSupport)) &&
				(formatSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0 &&
				SUCCEEDED(device->CheckFeatureSupport(
					D3D11_FEATURE_FORMAT_SUPPORT2, &formatSupport2, sizeof(formatSupport2))) &&
				(formatSupport2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
			if (!r8UnormTypedUavStore) {
				Logger::Get().Info(
					"NVOF HDR GRAYSCALE8 skipped: D3D11 R8_UNORM typed UAV store unsupported; falling back to ABGR8");
			}
		}
		if (r8UnormTypedUavStore) {
			inputDxgiFormat = DXGI_FORMAT_R8_UNORM;
			inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
		} else if (HasFormat(inputFormats, DXGI_FORMAT_B8G8R8A8_UNORM)) {
			inputDxgiFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
			inputBufferFormat = NV_OF_BUFFER_FORMAT_ABGR8;
		} else if (HasFormat(inputFormats, DXGI_FORMAT_R8G8B8A8_UNORM)) {
			inputDxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
			inputBufferFormat = NV_OF_BUFFER_FORMAT_ABGR8;
		} else if (hdrEnabled && HasFormat(inputFormats, DXGI_FORMAT_NV12)) {
			inputDxgiFormat = DXGI_FORMAT_NV12;
			inputBufferFormat = NV_OF_BUFFER_FORMAT_NV12;
		} else {
			Logger::Get().Warn(hdrEnabled
				? "NVOF input formats unavailable (ABGR8/GRAYSCALE8/NV12)"
				: "NVOF required ABGR8 input format unavailable");
			return false;
		}

		const std::vector<uint32_t> grids = QueryCaps(
			NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES);
		const NvofProfile profile = ResolveProfile(requestedQuality);
		if (std::find(grids.begin(), grids.end(), profile.gridSize) == grids.end()) {
			initializationError = OpticalFlowInitializationError::QualityUnsupported;
			Logger::Get().Warn(fmt::format(
				"NVOF quality unsupported: profile={} requires {}x{} output grid; "
				"select a lower quality, AMD OF, or None",
				profile.label, profile.gridSize, profile.gridSize));
			return false;
		}
		gridSize = profile.gridSize;
		profileLabel = profile.label;
		initializationError = OpticalFlowInitializationError::InteropFailed;

		NV_OF_INIT_PARAMS init{
			.width = extent.width,
			.height = extent.height,
			.outGridSize = static_cast<NV_OF_OUTPUT_VECTOR_GRID_SIZE>(gridSize),
			.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED,
			.mode = NV_OF_MODE_OPTICALFLOW,
			.perfLevel = profile.perfLevel,
			.enableExternalHints = NV_OF_FALSE,
			.enableOutputCost = NV_OF_FALSE,
			.hPrivData = nullptr,
			.disparityRange = NV_OF_STEREO_DISPARITY_RANGE_UNDEFINED,
			.enableRoi = NV_OF_FALSE,
			.predDirection = NV_OF_PRED_DIRECTION_FORWARD,
			.enableGlobalFlow = NV_OF_FALSE,
			.inputBufferFormat = inputBufferFormat
		};
		const NV_OF_STATUS status = api.nvOFInit(session, &init);
		if (status != NV_OF_SUCCESS || !CreateTextures() || !CreatePostProcess()) {
			return false;
		}
		gpuTimingAvailable = CreateGpuTimingResources();
		if constexpr (NativeBackendTiming::Enabled) {
			if (!gpuTimingAvailable) {
				Logger::Get().Warn(
					"Frame Guidance NVOF GPU timing unavailable; continuing without telemetry");
			}
		}

		resetReason = FrameGuidanceResetReason::Initialize;
		historyValid = false;
		previousSlot = 0;
		flowSlot = 0;
		Logger::Get().Info(fmt::format(
			"Frame Guidance NVOF initialized (D3D12): profile={} grid={}x{} perf={} "
			"driverApi={}.{} cost=none bidirectional=false input={}x{} inputDxgi={} output={}x{} "
			"convention=current-to-previous/source-pixels/S10.5-self-test-passed",
			profile.label, gridSize, gridSize, profile.perfLabel,
			driverVersion >> 4, driverVersion & 0xf,
			extent.width, extent.height,
			static_cast<uint32_t>(inputDxgiFormat),
			(extent.width + gridSize - 1) / gridSize,
			(extent.height + gridSize - 1) / gridSize));
		initializationError = OpticalFlowInitializationError::None;
		initialized = true;
		return true;
	}

	void ClearDenseOutput() noexcept {
		static constexpr float ZERO[4]{};
		context->ClearUnorderedAccessViewFloat(motionUav.get(), ZERO);
		context->ClearRenderTargetView(confidenceRtv.get(), ZERO);
		confidenceIsNormal = false;
	}

	bool Densify(uint32_t outputSlot) noexcept {
		if (!paramsInitialized) {
			struct alignas(16) Params {
				uint32_t sourceWidth;
				uint32_t sourceHeight;
				uint32_t flowWidth;
				uint32_t flowHeight;
				uint32_t gridSize;
				uint32_t padding[3];
			};
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context->Map(
				paramsBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				return false;
			}
			*static_cast<Params*>(mapped.pData) = {
				extent.width, extent.height,
				(extent.width + gridSize - 1) / gridSize,
				(extent.height + gridSize - 1) / gridSize,
				gridSize, {}
			};
			context->Unmap(paramsBuffer.get(), 0);
			paramsInitialized = true;
		}
		if (!confidenceIsNormal) {
			static constexpr float ONE[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
			context->ClearRenderTargetView(confidenceRtv.get(), ONE);
			confidenceIsNormal = true;
		}

		ID3D11ShaderResourceView* srv = flowSrv[outputSlot].get();
		ID3D11UnorderedAccessView* uav = motionUav.get();
		ID3D11Buffer* buffer = paramsBuffer.get();
		context->CSSetShader(densifyShader.get(), nullptr, 0);
		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetConstantBuffers(0, 1, &buffer);
		context->Dispatch((extent.width + 15) / 16, (extent.height + 15) / 16, 1);

		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUav = nullptr;
		context->CSSetShaderResources(0, 1, &nullSrv);
		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		context->CSSetShader(nullptr, nullptr, 0);
		return true;
	}

	DeviceResources* resources = nullptr;
	ID3D11Device5* device = nullptr;
	ID3D11DeviceContext4* context = nullptr;
	HMODULE d3d12Module = nullptr;
	HMODULE module = nullptr;
	winrt::com_ptr<ID3D12Device> device12;
	winrt::com_ptr<ID3D12CommandQueue> queue12;
	winrt::com_ptr<ID3D11Fence> fence11;
	winrt::com_ptr<ID3D12Fence> fence12;
	wil::unique_event_nothrow fenceEvent;
	uint64_t fenceValue = 0;
	uint64_t lastSubmittedFence = 0;
	std::array<uint64_t, INPUT_RING_SIZE> inputSlotFence{};
	std::array<uint64_t, FLOW_RING_SIZE> flowSlotFence{};
	NV_OF_D3D12_API_FUNCTION_LIST api{};
	NvOFHandle session = nullptr;
	std::array<NvOFGPUBufferHandle, INPUT_RING_SIZE> registeredInput{};
	std::array<NvOFGPUBufferHandle, FLOW_RING_SIZE> registeredFlow{};
	std::array<winrt::com_ptr<ID3D11Texture2D>, INPUT_RING_SIZE> input;
	std::array<winrt::com_ptr<ID3D12Resource>, INPUT_RING_SIZE> input12;
	std::array<winrt::com_ptr<ID3D11Texture2D>, FLOW_RING_SIZE> flow;
	std::array<winrt::com_ptr<ID3D12Resource>, FLOW_RING_SIZE> flow12;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, FLOW_RING_SIZE> flowSrv;
	winrt::com_ptr<ID3D11Texture2D> motion;
	winrt::com_ptr<ID3D11Texture2D> confidence;
	winrt::com_ptr<ID3D11UnorderedAccessView> motionUav;
	winrt::com_ptr<ID3D11RenderTargetView> confidenceRtv;
	winrt::com_ptr<ID3D11ComputeShader> densifyShader;
	winrt::com_ptr<ID3D11Buffer> paramsBuffer;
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
			double sum = 0.0, minVal = samples[0], maxVal = samples[0];
			for (uint32_t i = 0; i < count; ++i) {
				sum += samples[i];
				if (samples[i] < minVal) minVal = samples[i];
				if (samples[i] > maxVal) maxVal = samples[i];
			}
			return count >= 4 ? (sum - minVal - maxVal) / double(count - 2) : sum / double(count);
		}
	};
	winrt::com_ptr<ID3D12QueryHeap> timestampHeap12;
	winrt::com_ptr<ID3D12Resource> timestampReadback12;
	const uint64_t* timestampMapped = nullptr;
	uint64_t timestampFrequency = 0;
	winrt::com_ptr<ID3D12GraphicsCommandList> tsListStart;
	winrt::com_ptr<ID3D12GraphicsCommandList> tsListEnd;
	std::array<D3D12TimingSlot, GPU_TIMING_SLOT_COUNT> d3d12TimingSlots;
	std::array<D3D11TimingSlot, GPU_TIMING_SLOT_COUNT> d3d11TimingSlots;
	NvofTimingWindow gpuTimingWindow;
	TrimmedMean8 d3d12TimingWindow;
	TrimmedMean8 d3d11TimingWindow;
	FrameGuidanceExtent extent{};
	FrameGuidanceResetReason resetReason = FrameGuidanceResetReason::Initialize;
	uint32_t nextD3d12TimingSlot = 0;
	uint32_t nextD3d11TimingSlot = 0;
	uint32_t timingFrameCounter = 0;
	uint32_t gridSize = 0;
	uint32_t previousSlot = 0;
	uint32_t flowSlot = 0;
	uint64_t gpuTimingSampleCount = 0;
	uint64_t timingGeneration = 0;
	std::string_view profileLabel;
	bool confidenceIsNormal = false;
	bool paramsInitialized = false;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, INPUT_RING_SIZE> inputUav;
	winrt::com_ptr<ID3D11ShaderResourceView> convertSourceSrv;
	ID3D11Texture2D* convertSourceTexture = nullptr;
	DXGI_FORMAT convertSourceFormat = DXGI_FORMAT_UNKNOWN;
	winrt::com_ptr<ID3D11ComputeShader> hdrToNvofShader;
	winrt::com_ptr<ID3D11ComputeShader> sdrSwizzleToNvofShader;
	winrt::com_ptr<ID3D11Buffer> hdrConvertConstants;
	float lastHdrInvWhiteScale = 0.0f;
	bool hdrConvertConstantsValid = false;
	bool loggedSdrSwizzle = false;
	bool gpuTimingAvailable = false;
	bool timingEnabled = false;
	bool historyValid = false;
	FrameGuidanceFrame previousFrame{};
	OpticalFlowInitializationError initializationError =
		OpticalFlowInitializationError::ProviderUnavailable;
	DXGI_FORMAT inputDxgiFormat = DXGI_FORMAT_UNKNOWN;
	NV_OF_BUFFER_FORMAT inputBufferFormat = NV_OF_BUFFER_FORMAT_ABGR8;
};

NvidiaOpticalFlowProvider::NvidiaOpticalFlowProvider(
	NvidiaOpticalFlowQuality quality
) : _quality(quality), _impl(std::make_unique<Impl>()) {}

NvidiaOpticalFlowProvider::~NvidiaOpticalFlowProvider() = default;

bool NvidiaOpticalFlowProvider::Initialize(
	DeviceResources& resources,
	FrameGuidanceExtent sourceExtent
) noexcept {
	_impl->timingEnabled = _timingEnabled;
	return _impl->CreateSession(resources, sourceExtent, _quality);
}

bool NvidiaOpticalFlowProvider::BeginFrame(
	const FrameGuidanceFrame& frame,
	MotionVectorProviderOutput& output
) noexcept {
	FrameTrace::Scope traceNvof(FrameTrace::Event::NvofSubmit, static_cast<int64_t>(_quality));
	Impl& impl = *_impl;
	output = {};
	if (!frame.color || frame.sourceExtent != impl.extent || !impl.session) {
		return false;
	}
	D3D11_TEXTURE2D_DESC frameDesc{};
	frame.color->GetDesc(&frameDesc);
	const bool isExactFormat = frameDesc.Format == impl.inputDxgiFormat;
	const bool isHdrInput = !isExactFormat &&
		frameDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
		impl.inputDxgiFormat != DXGI_FORMAT_NV12;
	const bool isSdrSwizzleInput = !isExactFormat &&
		IsSdrRgba8Format(frameDesc.Format) &&
		(IsSdrRgba8Format(impl.inputDxgiFormat) || impl.inputDxgiFormat == DXGI_FORMAT_R8_UNORM);
	if (frameDesc.Width != impl.extent.width || frameDesc.Height != impl.extent.height ||
		(!isExactFormat && !isHdrInput && !isSdrSwizzleInput)) {
		Logger::Get().Warn(fmt::format(
			"NVOF input format mismatch: frame={}x{} dxgi={}, session dxgi={}; "
			"supported contracts are ABGR8/GRAYSCALE8/NV12",
			frameDesc.Width, frameDesc.Height,
			static_cast<uint32_t>(frameDesc.Format),
			static_cast<uint32_t>(impl.inputDxgiFormat)));
		return false;
	}

	if (impl.historyValid && !frame.ContinuesMotionHistory(impl.previousFrame)) {
		impl.historyValid = false;
		impl.resetReason = FrameGuidanceResetReason::CaptureInterrupted;
	}
	const bool hadPrevious = impl.historyValid;
	const auto previousFrame = impl.previousFrame;
	const uint32_t currentSlot = (impl.previousSlot + 1) % Impl::INPUT_RING_SIZE;
	if (!WaitForFence(impl.fence12.get(), impl.inputSlotFence[currentSlot], impl.fenceEvent.get())) {
		impl.historyValid = false;
		impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
		return false;
	}

	const bool timingActive = impl.gpuTimingAvailable && (impl.timingEnabled || NativeBackendTiming::Enabled);
	if (timingActive) impl.PollGpuTimings();
	// Gate NVOF GPU profiling to 1-in-4 frames (matching FrameGuidanceService) so
	// timestamp capture does not inject two extra D3D12 command lists every frame.
	const bool sampleTimingThisFrame = timingActive && impl.historyValid &&
		((impl.timingFrameCounter++ & 3u) == 0u);

	const bool needsConvert = isHdrInput || isSdrSwizzleInput;
	if (needsConvert &&
		(impl.convertSourceTexture != frame.color || impl.convertSourceFormat != frameDesc.Format)) {
		impl.convertSourceSrv = nullptr;
		if (FAILED(impl.device->CreateShaderResourceView(
			frame.color, nullptr, impl.convertSourceSrv.put()))) return false;
		impl.convertSourceTexture = frame.color;
		impl.convertSourceFormat = frameDesc.Format;
	}
	ID3D11ComputeShader* convertShader = isHdrInput
		? impl.hdrToNvofShader.get()
		: (isSdrSwizzleInput ? impl.sdrSwizzleToNvofShader.get() : nullptr);
	if (needsConvert && (!impl.inputUav[currentSlot] || !convertShader ||
		(isHdrInput && !impl.hdrConvertConstants))) {
		return false;
	}
	if (isHdrInput) {
		const float sdrWhiteNits = (std::isfinite(frame.colorDescription.sdrWhiteNits) &&
			frame.colorDescription.sdrWhiteNits > 1.0f)
			? frame.colorDescription.sdrWhiteNits : 80.0f;
		const float invWhiteScale = 80.0f / sdrWhiteNits;
		if (!impl.hdrConvertConstantsValid || impl.lastHdrInvWhiteScale != invWhiteScale) {
			struct ConvertConstants {
				float invWhiteScale;
				float padding[3];
			};
			static_assert(sizeof(ConvertConstants) == 16);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(impl.context->Map(impl.hdrConvertConstants.get(), 0,
				D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				return false;
			}
			*static_cast<ConvertConstants*>(mapped.pData) = { invWhiteScale, {} };
			impl.context->Unmap(impl.hdrConvertConstants.get(), 0);
			impl.lastHdrInvWhiteScale = invWhiteScale;
			impl.hdrConvertConstantsValid = true;
		}
	}
	if (isSdrSwizzleInput && !impl.loggedSdrSwizzle) {
		impl.loggedSdrSwizzle = true;
		Logger::Get().Info(fmt::format(
			"NVOF SDR format swizzle active: frame dxgi={} -> session dxgi={}",
			static_cast<uint32_t>(frameDesc.Format),
			static_cast<uint32_t>(impl.inputDxgiFormat)));
	}

	Impl::D3D11TimingSlot* d3d11Timing = sampleTimingThisFrame
		? impl.AcquireD3D11TimingSlot() : nullptr;
	if (d3d11Timing) {
		impl.context->Begin(d3d11Timing->preDisjoint.get());
		impl.context->End(d3d11Timing->preStart.get());
	}
	if (needsConvert) {
		ID3D11ShaderResourceView* srv = impl.convertSourceSrv.get();
		ID3D11UnorderedAccessView* uav = impl.inputUav[currentSlot].get();
		ID3D11Buffer* cb = isHdrInput ? impl.hdrConvertConstants.get() : nullptr;
		impl.context->CSSetShader(convertShader, nullptr, 0);
		if (cb) {
			impl.context->CSSetConstantBuffers(0, 1, &cb);
		}
		impl.context->CSSetShaderResources(0, 1, &srv);
		impl.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		impl.context->Dispatch((impl.extent.width + 7) / 8,
			(impl.extent.height + 7) / 8, 1);
		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUav = nullptr;
		impl.context->CSSetShaderResources(0, 1, &nullSrv);
		impl.context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		if (cb) {
			ID3D11Buffer* nullCb = nullptr;
			impl.context->CSSetConstantBuffers(0, 1, &nullCb);
		}
		impl.context->CSSetShader(nullptr, nullptr, 0);
	} else {
		impl.context->CopyResource(impl.input[currentSlot].get(), frame.color);
	}
	if (d3d11Timing) {
		impl.context->End(d3d11Timing->preEnd.get());
		impl.context->End(d3d11Timing->preDisjoint.get());
	}

	if (!impl.historyValid) {
		impl.ClearDenseOutput();
		const uint64_t fInit = ++impl.fenceValue;
		if (FAILED(impl.context->Signal(impl.fence11.get(), fInit))) {
			impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
			return false;
		}
		impl.context->Flush();
		impl.lastSubmittedFence = std::max(impl.lastSubmittedFence, fInit);
		impl.previousSlot = currentSlot;
		impl.historyValid = true;
	} else {
		const uint32_t outputSlot = impl.flowSlot;
		impl.flowSlot = (impl.flowSlot + 1) % Impl::FLOW_RING_SIZE;
		if (!WaitForFence(impl.fence12.get(), impl.flowSlotFence[outputSlot], impl.fenceEvent.get())) {
			impl.historyValid = false;
			impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
			return false;
		}

		const uint64_t fInputReady = ++impl.fenceValue;
		if (FAILED(impl.context->Signal(impl.fence11.get(), fInputReady))) {
			impl.historyValid = false;
			impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
			return false;
		}
		impl.context->Flush();
		impl.lastSubmittedFence = std::max(impl.lastSubmittedFence, fInputReady);

		uint32_t d3d12TsSlot = sampleTimingThisFrame ? impl.AcquireD3D12TimingSlot() : Impl::GPU_TIMING_SLOT_COUNT;
		uint64_t fOfWait = fInputReady;
		if (d3d12TsSlot < Impl::GPU_TIMING_SLOT_COUNT) {
			Impl::D3D12TimingSlot& tsSlot = impl.d3d12TimingSlots[d3d12TsSlot];
			HRESULT hr = impl.queue12->Wait(impl.fence12.get(), fInputReady);
			if (SUCCEEDED(hr)) hr = tsSlot.allocStart->Reset();
			if (SUCCEEDED(hr)) hr = impl.tsListStart->Reset(tsSlot.allocStart.get(), nullptr);
			if (SUCCEEDED(hr)) {
				impl.tsListStart->EndQuery(
					impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, d3d12TsSlot * 2u);
				hr = impl.tsListStart->Close();
			}
			if (SUCCEEDED(hr)) {
				ID3D12CommandList* startLists[]{ impl.tsListStart.get() };
				impl.queue12->ExecuteCommandLists(1, startLists);
				const uint64_t fTsStart = ++impl.fenceValue;
				hr = impl.queue12->Signal(impl.fence12.get(), fTsStart);
				if (SUCCEEDED(hr)) {
					fOfWait = fTsStart;
					impl.lastSubmittedFence = std::max(impl.lastSubmittedFence, fTsStart);
				}
			}
			if (FAILED(hr)) {
				d3d12TsSlot = Impl::GPU_TIMING_SLOT_COUNT;
			}
		}

		NV_OF_FENCE_POINT waitFp{ impl.fence12.get(), fOfWait };
		const uint64_t fOfDone = ++impl.fenceValue;
		NV_OF_FENCE_POINT signalFp{ impl.fence12.get(), fOfDone };

		NV_OF_EXECUTE_INPUT_PARAMS_D3D12 inputParams{};
		inputParams.inputFrame = impl.registeredInput[currentSlot];
		inputParams.referenceFrame = impl.registeredInput[impl.previousSlot];
		inputParams.disableTemporalHints = impl.resetReason == FrameGuidanceResetReason::None
			? NV_OF_FALSE : NV_OF_TRUE;
		inputParams.numFencePoints = 1;
		inputParams.fencePoint = &waitFp;

		NV_OF_EXECUTE_OUTPUT_PARAMS_D3D12 outputParams{};
		outputParams.outputBuffer = impl.registeredFlow[outputSlot];
		outputParams.fencePoint = &signalFp;

		const auto begin = NativeBackendTiming::Now();
		const NV_OF_STATUS ofStatus = impl.api.nvOFExecuteD3D12(
			impl.session, &inputParams, &outputParams);
		if (ofStatus != NV_OF_SUCCESS) {
			impl.historyValid = false;
			impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
			Logger::Get().Warn(fmt::format(
				"Frame Guidance NVOF D3D12 execute failed (status={}) at frameId={}",
				static_cast<int32_t>(ofStatus), frame.frameId));
			return false;
		}
		impl.inputSlotFence[currentSlot] = fOfDone;
		impl.inputSlotFence[impl.previousSlot] = fOfDone;
		impl.lastSubmittedFence = std::max(impl.lastSubmittedFence, fOfDone);

		if (d3d12TsSlot < Impl::GPU_TIMING_SLOT_COUNT) {
			Impl::D3D12TimingSlot& tsSlot = impl.d3d12TimingSlots[d3d12TsSlot];
			HRESULT hr = impl.queue12->Wait(impl.fence12.get(), fOfDone);
			if (SUCCEEDED(hr)) hr = tsSlot.allocEnd->Reset();
			if (SUCCEEDED(hr)) hr = impl.tsListEnd->Reset(tsSlot.allocEnd.get(), nullptr);
			if (SUCCEEDED(hr)) {
				impl.tsListEnd->EndQuery(
					impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP, d3d12TsSlot * 2u + 1u);
				impl.tsListEnd->ResolveQueryData(
					impl.timestampHeap12.get(), D3D12_QUERY_TYPE_TIMESTAMP,
					d3d12TsSlot * 2u, 2, impl.timestampReadback12.get(),
					d3d12TsSlot * 2u * sizeof(uint64_t));
				hr = impl.tsListEnd->Close();
			}
			if (SUCCEEDED(hr)) {
				ID3D12CommandList* endLists[]{ impl.tsListEnd.get() };
				impl.queue12->ExecuteCommandLists(1, endLists);
				const uint64_t fTsEnd = ++impl.fenceValue;
				if (SUCCEEDED(impl.queue12->Signal(impl.fence12.get(), fTsEnd))) {
					tsSlot.fenceValue = fTsEnd;
					tsSlot.generation = impl.timingGeneration;
					tsSlot.pending = true;
					impl.lastSubmittedFence = std::max(impl.lastSubmittedFence, fTsEnd);
				}
			}
		}

		if (FAILED(impl.context->Wait(impl.fence11.get(), fOfDone))) {
			impl.historyValid = false;
			impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
			return false;
		}
		if (d3d11Timing) {
			impl.context->Begin(d3d11Timing->postDisjoint.get());
			impl.context->End(d3d11Timing->postStart.get());
		}
		const bool densifyOk = impl.Densify(outputSlot);
		if (d3d11Timing) {
			impl.context->End(d3d11Timing->postEnd.get());
			impl.context->End(d3d11Timing->postDisjoint.get());
			if (densifyOk) {
				d3d11Timing->pending = true;
			}
		}
		if (!densifyOk) {
			impl.historyValid = false;
			impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
			Logger::Get().Warn(fmt::format(
				"Frame Guidance NVOF densify failed at frameId={}", frame.frameId));
			return false;
		}
		const uint64_t fPostDone = ++impl.fenceValue;
		if (SUCCEEDED(impl.context->Signal(impl.fence11.get(), fPostDone))) {
			impl.flowSlotFence[outputSlot] = fPostDone;
			impl.lastSubmittedFence = std::max(impl.lastSubmittedFence, fPostDone);
		} else {
			impl.flowSlotFence[outputSlot] = fOfDone;
		}
		impl.previousSlot = currentSlot;
		const auto elapsed = NativeBackendTiming::ElapsedMilliseconds(begin);
		if constexpr (NativeBackendTiming::Enabled) {
			if (frame.frameId <= 2) {
				Logger::Get().Info(fmt::format(
					"Frame Guidance NVOF submit+dense frameId={} CPU={:.3f} ms",
					frame.frameId, elapsed));
			}
		}
	}

	const bool isZero = impl.resetReason != FrameGuidanceResetReason::None;
	const FrameGuidanceMetadata metadata = MakeMetadata(
		frame, impl.resetReason, isZero);
	output.motion = {
		.texture = impl.motion.get(),
		.format = DXGI_FORMAT_R16G16_FLOAT,
		.metadata = metadata
	};
	output.confidence = {
		.texture = impl.confidence.get(),
		.format = DXGI_FORMAT_R8_UNORM,
		.metadata = metadata
	};
	if (hadPrevious && !isZero) {
		output.motionPair = { frame.frameId, previousFrame.frameId,
			frame.captureSequence, previousFrame.captureSequence, true };
	}
	impl.previousFrame = frame;
	impl.resetReason = FrameGuidanceResetReason::None;
	return true;
}

void NvidiaOpticalFlowProvider::Reset(
	FrameGuidanceResetReason reason
) noexcept {
	_impl->historyValid = false;
	_impl->previousFrame = {};
	_impl->resetReason = reason;
}

bool NvidiaOpticalFlowProvider::Resize(
	FrameGuidanceExtent sourceExtent
) noexcept {
	if (!_impl->resources) return false;
	_impl->timingEnabled = _timingEnabled;
	const bool result = _impl->CreateSession(
		*_impl->resources, sourceExtent, _quality);
	if (result) _impl->resetReason = FrameGuidanceResetReason::Resize;
	return result;
}

OpticalFlowInitializationError
NvidiaOpticalFlowProvider::InitializationError() const noexcept {
	return _impl->initializationError;
}

double NvidiaOpticalFlowProvider::LastGpuMilliseconds() const noexcept {
	if (!_impl || !_impl->gpuTimingAvailable) return -1.0;
	return _impl->d3d12TimingWindow.Mean() + _impl->d3d11TimingWindow.Mean();
}

uint64_t NvidiaOpticalFlowProvider::LastGpuSampleCount() const noexcept {
	return _impl ? _impl->gpuTimingSampleCount : 0;
}

void NvidiaOpticalFlowProvider::SetTimingEnabled(bool enabled) noexcept {
	_timingEnabled = enabled;
	if (_impl && _impl->timingEnabled != enabled) {
		_impl->timingEnabled = enabled;
		++_impl->timingGeneration;
		_impl->d3d12TimingWindow.Reset();
		_impl->d3d11TimingWindow.Reset();
		_impl->gpuTimingWindow = {};
		_impl->gpuTimingSampleCount = 0;
		_impl->timingFrameCounter = 0;
	}
}

}

#else

namespace Magpie {

struct NvidiaOpticalFlowProvider::Impl {
	OpticalFlowInitializationError initializationError =
		OpticalFlowInitializationError::ProviderUnavailable;
};

NvidiaOpticalFlowProvider::NvidiaOpticalFlowProvider(
	NvidiaOpticalFlowQuality quality
) : _quality(quality), _impl(std::make_unique<Impl>()) {}
NvidiaOpticalFlowProvider::~NvidiaOpticalFlowProvider() = default;
bool NvidiaOpticalFlowProvider::Initialize(
	DeviceResources&, FrameGuidanceExtent) noexcept { return false; }
bool NvidiaOpticalFlowProvider::BeginFrame(
	const FrameGuidanceFrame&, MotionVectorProviderOutput&) noexcept { return false; }
void NvidiaOpticalFlowProvider::Reset(FrameGuidanceResetReason) noexcept {}
bool NvidiaOpticalFlowProvider::Resize(FrameGuidanceExtent) noexcept { return false; }
OpticalFlowInitializationError
NvidiaOpticalFlowProvider::InitializationError() const noexcept {
	return _impl->initializationError;
}
double NvidiaOpticalFlowProvider::LastGpuMilliseconds() const noexcept { return -1.0; }
uint64_t NvidiaOpticalFlowProvider::LastGpuSampleCount() const noexcept { return 0; }
void NvidiaOpticalFlowProvider::SetTimingEnabled(bool enabled) noexcept { _timingEnabled = enabled; }

}

#endif
