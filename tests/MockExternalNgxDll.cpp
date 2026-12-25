// Standalone mock external NGX D3D12 DLL for testing Magpie's non-NVIDIA DLSSNR path.
// Intentionally imports NO GetModuleFileNameW (proving no NVIDIA caller IAT hook is needed),
// uses MSVC x64 NVSDK_NGX_Parameter vtable layout, and executes a real D3D12 compute shader.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
struct NVSDK_NGX_Handle { unsigned int Id; };
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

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

// Optional cross-unload stats sink: test harness can pass an address via
// MockExternalNgx_SetExternalStatsSink so shutdown/leak counts survive FreeLibrary.
std::mutex g_mutex;
MockStats g_stats{};
MockStats* g_externalStatsSink = nullptr;
ID3D12Device* g_device = nullptr;
uint32_t g_nextHandleId = 1;

ComPtr<ID3D12RootSignature> g_rootSignature;
ComPtr<ID3D12PipelineState> g_pso;

struct HeapPair {
	ComPtr<ID3D12DescriptorHeap> heap;
};
std::unordered_map<uint32_t, HeapPair> g_featureHeaps;

void PublishStatsLocked() noexcept {
	if (g_externalStatsSink) {
		*g_externalStatsSink = g_stats;
	}
}

void CaptureEnvVar(const wchar_t* name, wchar_t (&dest)[512], uint32_t& flag) noexcept {
	const DWORD n = GetEnvironmentVariableW(name, dest, static_cast<DWORD>(std::size(dest)));
	if (n > 0 && n < std::size(dest)) {
		flag = 1;
	} else {
		dest[0] = L'\0';
		flag = 0;
	}
}

constexpr char MOCK_CS_HLSL[] = R"(
cbuffer MockParams : register(b0) {
	float intensity;
	float styleValue;
	uint width;
	uint height;
};
Texture2D<float4> ColorIn : register(t0);
RWTexture2D<float4> ColorOut : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
	if (tid.x >= width || tid.y >= height) return;
	float4 c = ColorIn.Load(int3(tid.xy, 0));
	float dr = 0.08f * intensity;
	float dg = 0.04f * (styleValue + 1.0f);
	float db = -0.02f * intensity;
	ColorOut[tid.xy] = float4(max(0.0f, c.r + dr), max(0.0f, c.g + dg), max(0.0f, c.b + db), c.a);
}
)";

bool EnsurePipelineLocked(ID3D12Device* device) noexcept {
	if (g_rootSignature && g_pso) return true;
	if (!device) return false;

	D3D12_DESCRIPTOR_RANGE ranges[2]{};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = 1;
	ranges[0].BaseShaderRegister = 0;
	ranges[0].OffsetInDescriptorsFromTableStart = 0;

	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	ranges[1].NumDescriptors = 1;
	ranges[1].BaseShaderRegister = 0;
	ranges[1].OffsetInDescriptorsFromTableStart = 1;

	D3D12_ROOT_PARAMETER rootParams[2]{};
	rootParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	rootParams[0].Constants.ShaderRegister = 0;
	rootParams[0].Constants.Num32BitValues = 4;
	rootParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	rootParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rootParams[1].DescriptorTable.NumDescriptorRanges = 2;
	rootParams[1].DescriptorTable.pDescriptorRanges = ranges;
	rootParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	D3D12_ROOT_SIGNATURE_DESC rsDesc{};
	rsDesc.NumParameters = 2;
	rsDesc.pParameters = rootParams;

	ComPtr<ID3DBlob> rsBlob;
	ComPtr<ID3DBlob> errBlob;
	if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob))) {
		return false;
	}
	if (FAILED(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
		IID_PPV_ARGS(&g_rootSignature)))) {
		return false;
	}

	ComPtr<ID3DBlob> csBlob;
	if (FAILED(D3DCompile(MOCK_CS_HLSL, sizeof(MOCK_CS_HLSL) - 1, "MockExternalNgxCS",
		nullptr, nullptr, "main", "cs_5_0", 0, 0, &csBlob, &errBlob))) {
		g_rootSignature.Reset();
		return false;
	}

	D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = g_rootSignature.Get();
	psoDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
	if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&g_pso)))) {
		g_rootSignature.Reset();
		return false;
	}
	return true;
}

class MockNgxParameter final : public NVSDK_NGX_Parameter {
public:
	void Set(const char* name, unsigned long long value) override { if (name) _ull[name] = value; }
	void Set(const char* name, float value) override { if (name) _f[name] = value; }
	void Set(const char* name, double value) override { if (name) _d[name] = value; }
	void Set(const char* name, unsigned int value) override { if (name) _ui[name] = value; }
	void Set(const char* name, int value) override { if (name) _i[name] = value; }
	void Set(const char* name, ID3D11Resource* value) override { if (name) _d11[name] = value; }
	void Set(const char* name, ID3D12Resource* value) override { if (name) _d12[name] = value; }
	void Set(const char* name, void* value) override { if (name) _ptr[name] = value; }

	NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const override {
		if (!name || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		const auto it = _ull.find(name);
		if (it == _ull.end()) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		*out = it->second;
		return NVSDK_NGX_Result_Success;
	}
	NVSDK_NGX_Result Get(const char* name, float* out) const override {
		if (!name || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		const auto it = _f.find(name);
		if (it == _f.end()) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		*out = it->second;
		return NVSDK_NGX_Result_Success;
	}
	NVSDK_NGX_Result Get(const char* name, double* out) const override {
		if (!name || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		const auto it = _d.find(name);
		if (it == _d.end()) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		*out = it->second;
		return NVSDK_NGX_Result_Success;
	}
	NVSDK_NGX_Result Get(const char* name, unsigned int* out) const override {
		if (!name || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		const auto it = _ui.find(name);
		if (it != _ui.end()) { *out = it->second; return NVSDK_NGX_Result_Success; }
		const auto itI = _i.find(name);
		if (itI != _i.end()) { *out = static_cast<unsigned int>(itI->second); return NVSDK_NGX_Result_Success; }
		return NVSDK_NGX_Result_FAIL_InvalidParameter;
	}
	NVSDK_NGX_Result Get(const char* name, int* out) const override {
		if (!name || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		const auto it = _i.find(name);
		if (it != _i.end()) { *out = it->second; return NVSDK_NGX_Result_Success; }
		const auto itU = _ui.find(name);
		if (itU != _ui.end()) { *out = static_cast<int>(itU->second); return NVSDK_NGX_Result_Success; }
		return NVSDK_NGX_Result_FAIL_InvalidParameter;
	}
	NVSDK_NGX_Result Get(const char* name, ID3D11Resource** out) const override {
		if (!name || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		const auto it = _d11.find(name);
		if (it == _d11.end()) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		*out = it->second;
		return NVSDK_NGX_Result_Success;
	}
	NVSDK_NGX_Result Get(const char* name, ID3D12Resource** out) const override {
		if (!name || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		const auto it = _d12.find(name);
		if (it == _d12.end()) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		*out = it->second;
		return NVSDK_NGX_Result_Success;
	}
	NVSDK_NGX_Result Get(const char* name, void** out) const override {
		if (!name || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		const auto it = _ptr.find(name);
		if (it == _ptr.end()) return NVSDK_NGX_Result_FAIL_InvalidParameter;
		*out = it->second;
		return NVSDK_NGX_Result_Success;
	}
	void Reset() override {
		_ull.clear(); _f.clear(); _d.clear(); _ui.clear();
		_i.clear(); _d11.clear(); _d12.clear(); _ptr.clear();
	}

private:
	std::unordered_map<std::string, unsigned long long> _ull;
	std::unordered_map<std::string, float> _f;
	std::unordered_map<std::string, double> _d;
	std::unordered_map<std::string, unsigned int> _ui;
	std::unordered_map<std::string, int> _i;
	std::unordered_map<std::string, ID3D11Resource*> _d11;
	std::unordered_map<std::string, ID3D12Resource*> _d12;
	std::unordered_map<std::string, void*> _ptr;
};

struct MockFeature {
	NVSDK_NGX_Handle handle{};
	uint32_t width = 0;
	uint32_t height = 0;
};

std::unordered_map<uint32_t, MockFeature*> g_features;

} // namespace

extern "C" {

__declspec(dllexport) void MockExternalNgx_SetExternalStatsSink(MockStats* sink) {
	std::scoped_lock lock(g_mutex);
	g_externalStatsSink = sink;
	PublishStatsLocked();
}

__declspec(dllexport) void MockExternalNgx_GetStats(MockStats* out) {
	if (!out) return;
	std::scoped_lock lock(g_mutex);
	*out = g_stats;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init_Ext(
	unsigned long long,
	const wchar_t*,
	ID3D12Device* device,
	NVSDK_NGX_Version,
	const NVSDK_NGX_Parameter*
) {
	if (!device) return NVSDK_NGX_Result_FAIL_InvalidParameter;
	std::scoped_lock lock(g_mutex);
	g_device = device;
	++g_stats.initCount;
	PublishStatsLocked();
	return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Shutdown1(ID3D12Device*) {
	std::scoped_lock lock(g_mutex);
	g_featureHeaps.clear();
	g_pso.Reset();
	g_rootSignature.Reset();
	g_device = nullptr;
	++g_stats.shutdownCount;
	PublishStatsLocked();
	return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_AllocateParameters(
	NVSDK_NGX_Parameter** out
) {
	if (!out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
	*out = new MockNgxParameter();
	std::scoped_lock lock(g_mutex);
	++g_stats.liveParameters;
	PublishStatsLocked();
	return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_DestroyParameters(
	NVSDK_NGX_Parameter* params
) {
	if (!params) return NVSDK_NGX_Result_FAIL_InvalidParameter;
	delete static_cast<MockNgxParameter*>(params);
	std::scoped_lock lock(g_mutex);
	if (g_stats.liveParameters) --g_stats.liveParameters;
	PublishStatsLocked();
	return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_CreateFeature(
	ID3D12GraphicsCommandList* cmd,
	NVSDK_NGX_Feature featureId,
	NVSDK_NGX_Parameter* params,
	NVSDK_NGX_Handle** out
) {
	if (out) *out = nullptr;
	if (!cmd || !params || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
	if (static_cast<int>(featureId) != 18) return NVSDK_NGX_Result_FAIL_FeatureNotSupported;

	unsigned int width = 0, height = 0;
	if (!NVSDK_NGX_SUCCEED(params->Get("DLSSNR.Width", &width)) ||
		!NVSDK_NGX_SUCCEED(params->Get("DLSSNR.Height", &height)) || !width || !height) {
		return NVSDK_NGX_Result_FAIL_InvalidParameter;
	}
	int preset = 0;
	params->Get("DLSSNR.Hint.Render.Preset", &preset);
	void* releaseCb = nullptr;
	const bool hadReleaseCb = NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_ResourceReleaseCallback, &releaseCb)) && releaseCb != nullptr;

	ComPtr<ID3D12Device> device;
	if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&device))) || !device) {
		return NVSDK_NGX_Result_FAIL_PlatformError;
	}

	std::scoped_lock lock(g_mutex);
	if (!EnsurePipelineLocked(device.Get())) {
		return NVSDK_NGX_Result_FAIL_PlatformError;
	}

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.NumDescriptors = 2;
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)))) {
		return NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
	}

	auto* feature = new MockFeature();
	feature->handle.Id = g_nextHandleId++;
	feature->width = width;
	feature->height = height;
	g_features[feature->handle.Id] = feature;
	g_featureHeaps[feature->handle.Id] = { std::move(heap) };

	++g_stats.createCount;
	++g_stats.liveFeatures;
	g_stats.lastWidth = width;
	g_stats.lastHeight = height;
	g_stats.lastPreset = preset;
	if (hadReleaseCb) g_stats.sawResourceReleaseCallback = 1;
	PublishStatsLocked();

	*out = &feature->handle;
	return NVSDK_NGX_Result_Success;
}

#ifndef MOCK_MISSING_EXPORTS
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_EvaluateFeature(
	ID3D12GraphicsCommandList* cmd,
	const NVSDK_NGX_Handle* handle,
	const NVSDK_NGX_Parameter* params,
	PFN_NVSDK_NGX_ProgressCallback
) {
	if (!cmd || !handle || !params) return NVSDK_NGX_Result_FAIL_InvalidParameter;

	ID3D12Resource* color = nullptr;
	ID3D12Resource* output = nullptr;
	if (!NVSDK_NGX_SUCCEED(params->Get("DLSSNR.Color", &color)) || !color ||
		!NVSDK_NGX_SUCCEED(params->Get("DLSSNR.Output", &output)) || !output) {
		return NVSDK_NGX_Result_FAIL_InvalidParameter;
	}
	float intensity = 1.0f;
	int style = 0;
	params->Get("DLSSNR.Intensity", &intensity);
	params->Get("DLSSNR.Style", &style);

	std::scoped_lock lock(g_mutex);
	const auto it = g_features.find(handle->Id);
	const auto heapIt = g_featureHeaps.find(handle->Id);
	if (it == g_features.end() || heapIt == g_featureHeaps.end() || !g_device || !g_pso || !g_rootSignature) {
		return NVSDK_NGX_Result_FAIL_FeatureNotFound;
	}
	MockFeature* feature = it->second;
	ID3D12DescriptorHeap* heap = heapIt->second.heap.Get();

	const D3D12_RESOURCE_DESC inDesc = color->GetDesc();
	const D3D12_RESOURCE_DESC outDesc = output->GetDesc();
	const UINT inc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = inDesc.Format;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	g_device->CreateShaderResourceView(color, &srvDesc, cpu);

	cpu.ptr += inc;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = outDesc.Format;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	g_device->CreateUnorderedAccessView(output, nullptr, &uavDesc, cpu);

	ID3D12DescriptorHeap* heaps[] = { heap };
	cmd->SetDescriptorHeaps(1, heaps);
	cmd->SetComputeRootSignature(g_rootSignature.Get());
	cmd->SetPipelineState(g_pso.Get());

	struct Constants {
		float intensity;
		float styleValue;
		uint32_t width;
		uint32_t height;
	} constants{ intensity, static_cast<float>(style), feature->width, feature->height };
	cmd->SetComputeRoot32BitConstants(0, 4, &constants, 0);
	cmd->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
	cmd->Dispatch((feature->width + 7) / 8, (feature->height + 7) / 8, 1);

	D3D12_RESOURCE_BARRIER uavBarrier{};
	uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	uavBarrier.UAV.pResource = output;
	cmd->ResourceBarrier(1, &uavBarrier);

	++g_stats.evaluateCount;
	g_stats.lastIntensity = intensity;
	g_stats.lastStyle = style;
	PublishStatsLocked();
	return NVSDK_NGX_Result_Success;
}
#endif

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_ReleaseFeature(
	NVSDK_NGX_Handle* handle
) {
	if (!handle) return NVSDK_NGX_Result_FAIL_InvalidParameter;
	std::scoped_lock lock(g_mutex);
	const auto it = g_features.find(handle->Id);
	if (it == g_features.end()) return NVSDK_NGX_Result_FAIL_FeatureNotFound;
	delete it->second;
	g_features.erase(it);
	g_featureHeaps.erase(handle->Id);
	++g_stats.releaseCount;
	if (g_stats.liveFeatures) --g_stats.liveFeatures;
	PublishStatsLocked();
	return NVSDK_NGX_Result_Success;
}

#ifdef MOCK_EXPORT_D3D12_HOOK_SYMBOL
// Mirrors DLSSNR-AMD dlssnr_core.dll's exported D3D12 vtable hook symbol so
// tests can verify process-lifetime module pinning without patching D3D12 vtables.
__declspec(dllexport) void NR_OrigD3D12DeviceCreateCL() {}
#endif

} // extern "C"

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
	if (reason == DLL_PROCESS_ATTACH) {
		CaptureEnvVar(L"MAGPIE_DLSSNR_AMD_SHADER_DIR", g_stats.shaderDirAtAttach, g_stats.sawShaderDirEnvAtAttach);
		CaptureEnvVar(L"MAGPIE_DLSSNR_AMD_MODEL_DIR", g_stats.modelDirAtAttach, g_stats.sawModelDirEnvAtAttach);
		CaptureEnvVar(L"MAGPIE_DLSSNR_AMD_CACHE_DIR", g_stats.cacheDirAtAttach, g_stats.sawCacheDirEnvAtAttach);
	}
	return TRUE;
}
