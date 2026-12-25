#pragma once
#include "DlssNrStatus.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#ifdef MP_ENABLE_DLSSNR
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#endif

namespace Magpie {

class DeviceResources;

enum class DlssNrAdapterKind : uint8_t {
	Unknown,
	Nvidia,
	Amd,
	Other
};

struct DlssNrExternalPaths {
	std::filesystem::path dllPath;
	std::filesystem::path runtimeDir;
	std::filesystem::path extractorPath;
	std::filesystem::path sourceWeightsDllPath;
	std::filesystem::path cacheDir;
	std::filesystem::path modelDir;
	std::filesystem::path modelFilePath;
	bool isOverride = false;
};

// Classify a DXGI adapter by vendor ID (0x10DE = NVIDIA, 0x1002 = AMD).
DlssNrAdapterKind ClassifyDlssNrAdapter(
	IDXGIAdapter* adapter,
	DXGI_ADAPTER_DESC1* outDesc = nullptr
) noexcept;

// Resolve read-only runtime paths beside the executable and writable model
// cache paths under %LOCALAPPDATA%\Magpie\dlssnr-amd (with optional env-var
// overrides for development/testing).
DlssNrExternalPaths ResolveExternalDlssNrPaths(
	const std::filesystem::path& applicationDirectory
) noexcept;

// Decide whether DLSSNR should use the external non-NVIDIA NGX runtime.
// NVIDIA adapters (VendorId == 0x10DE) ALWAYS return false (zero impact).
// AMD adapters (VendorId == 0x1002) return true.
// Other adapters (e.g. Intel, WARP) return true only when MAGPIE_DLSSNR_EXTERNAL_DLL
// is explicitly set; otherwise unsupportedAdapter is set to true.
bool ShouldUseExternalDlssNr(
	IDXGIAdapter* adapter,
	const std::filesystem::path& applicationDirectory,
	bool& unsupportedAdapter
) noexcept;

// Rejects any path that points to NVIDIA's bundled nvngx_dlssnr.dll so a
// non-NVIDIA runtime never loads the NVIDIA signed snippet by mistake.
bool IsDisallowedExternalDlssNrPath(
	const std::filesystem::path& candidatePath,
	const std::filesystem::path& applicationDirectory
) noexcept;

// Atomically extract CC_SMALL_FP8.bin into paths.modelFilePath on first run
// when missing, using paths.extractorPath against paths.sourceWeightsDllPath.
bool EnsureExternalDlssNrModelWeights(
	const DlssNrExternalPaths& paths,
	DlssNrFailure& failure,
	uint32_t timeoutMs = 120000
) noexcept;

// Format diagnostic environment lines for an external DLSSNR runtime.
std::string DescribeExternalDlssNrEnvironment(
	const std::filesystem::path& applicationDirectory
);

#ifdef MP_ENABLE_DLSSNR

// Process-shared session owner for a non-NVIDIA external NGX DLSSNR DLL
// (such as DLSSNR-AMD's dlssnr_core.dll). Owns a standalone ID3D12Device,
// bypasses nvsdk_ngx_s.lib and the NVIDIA IAT caller hook, extracts weights
// before DllMain runs, and releases Shutdown1 + FreeLibrary when the last
// DLSSNRFilter releases it.
class DlssNrExternalSession {
public:
	using InitExtFn = NVSDK_NGX_Result(NVSDK_CONV*)(
		unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version,
		const NVSDK_NGX_Parameter*);
	using Shutdown1Fn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);
	using AllocateParametersFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
	using DestroyParametersFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
	using CreateFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(
		ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
		NVSDK_NGX_Handle**);
	using EvaluateFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(
		ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
		const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
	using ReleaseFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);

	DlssNrExternalSession() = default;
	DlssNrExternalSession(const DlssNrExternalSession&) = delete;
	DlssNrExternalSession& operator=(const DlssNrExternalSession&) = delete;
	~DlssNrExternalSession();

	static std::shared_ptr<DlssNrExternalSession> Acquire(
		DeviceResources& resources,
		const std::filesystem::path& applicationDirectory,
		DlssNrFailure& failure,
		std::string& libraryInfo
	) noexcept;

	ID3D12Device* Device() const noexcept { return _device12.get(); }
	const std::string& LibraryInfo() const noexcept { return _libraryInfo; }

	CreateFeatureFn CreateFeatureExport() const noexcept { return _createFeature; }
	EvaluateFeatureFn EvaluateFeatureExport() const noexcept { return _evaluateFeature; }
	ReleaseFeatureFn ReleaseFeatureExport() const noexcept { return _releaseFeature; }

	bool AllocateParameters(NVSDK_NGX_Parameter** out, DlssNrFailure& failure) noexcept;
	bool DestroyParameters(NVSDK_NGX_Parameter* parameters) noexcept;

	// Cross-queue Evaluate serialization state (mirrors NVIDIA signed snippet
	// session ordering so multi-pass / adaptive branches never race).
	std::mutex& EvaluateMutex() noexcept { return _evaluateMutex; }
	ID3D12Fence* EvaluateFence() const noexcept { return _evaluateFence.get(); }
	uint64_t& EvaluateValue() noexcept { return _evaluateValue; }
	ID3D12CommandQueue*& LastEvaluateQueue() noexcept { return _lastEvaluateQueue; }
	bool& EvaluateFaulted() noexcept { return _evaluateFaulted; }

private:
	bool _Initialize(
		DeviceResources& resources,
		const std::filesystem::path& applicationDirectory,
		const DlssNrExternalPaths& paths,
		const DXGI_ADAPTER_DESC1& adapterDesc,
		DlssNrFailure& failure
	) noexcept;
	void _Shutdown() noexcept;

	LUID _adapterLuid{};
	std::wstring _normalizedDllPath;
	std::string _libraryInfo;
	winrt::com_ptr<ID3D12Device> _device12;
	winrt::com_ptr<ID3D12Fence> _evaluateFence;
	std::mutex _evaluateMutex;
	uint64_t _evaluateValue = 0;
	ID3D12CommandQueue* _lastEvaluateQueue = nullptr;
	bool _evaluateFaulted = false;

	HMODULE _module = nullptr;
	InitExtFn _initExt = nullptr;
	Shutdown1Fn _shutdown1 = nullptr;
	AllocateParametersFn _allocateParameters = nullptr;
	DestroyParametersFn _destroyParameters = nullptr;
	CreateFeatureFn _createFeature = nullptr;
	EvaluateFeatureFn _evaluateFeature = nullptr;
	ReleaseFeatureFn _releaseFeature = nullptr;
	bool _initialized = false;
	bool _retainModule = false;
};

#endif

}
