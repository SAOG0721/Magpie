#include "pch.h"
#include "FrayxelFrameGenerator.h"
#include "Logger.h"
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>

#ifdef MP_ENABLE_FRAYXEL_FG
#include <frayxel_rt_d3d11.h>
#endif

namespace Magpie {

#ifdef MP_ENABLE_FRAYXEL_FG

static_assert(FRAYXEL_FG_MAX_MULTIPLIER - 1u <= FX_MAX_OUTPUTS);
static_assert(FRAYXEL_FG_MAX_ADAPTIVE_PHASES <= FX_MAX_OUTPUTS);

namespace {

constexpr uint32_t MAX_OUTPUT_SLOTS = FRAYXEL_FG_MAX_ADAPTIVE_PHASES;
constexpr uint32_t MIN_DIMENSION = 32u;
constexpr uint32_t MAX_DIMENSION = 16384u;
constexpr uint32_t VERSION_0_8_2 = (0u << 24) | (8u << 16) | 2u;

uint32_t RequiredOutputSlotCount(const FrayxelFrameGenerationSettings& settings) noexcept {
	return settings.IsAdaptive()
		? FRAYXEL_FG_MAX_ADAPTIVE_PHASES
		: (NormalizeFrayxelMultiplier(settings.multiplier) - 1u);
}

std::string FormatVersionString(uint32_t packed) noexcept {
	if (packed == 0u) return "pre-0.8.2";
	try {
		return std::to_string((packed >> 24) & 0xFFu) + "." +
			std::to_string((packed >> 16) & 0xFFu) + "." +
			std::to_string(packed & 0xFFFFu);
	} catch (...) {
		return {};
	}
}

struct UniqueLibrary {
	HMODULE handle = nullptr;

	UniqueLibrary() = default;
	explicit UniqueLibrary(HMODULE value) noexcept : handle(value) {}
	UniqueLibrary(const UniqueLibrary&) = delete;
	UniqueLibrary& operator=(const UniqueLibrary&) = delete;
	UniqueLibrary(UniqueLibrary&& other) noexcept : handle(other.handle) {
		other.handle = nullptr;
	}
	UniqueLibrary& operator=(UniqueLibrary&& other) noexcept {
		if (this != &other) {
			Reset();
			handle = other.handle;
			other.handle = nullptr;
		}
		return *this;
	}
	~UniqueLibrary() {
		Reset();
	}

	void Reset(HMODULE next = nullptr) noexcept {
		if (handle) {
			FreeLibrary(handle);
		}
		handle = next;
	}

	explicit operator bool() const noexcept { return handle != nullptr; }
};

struct FrayxelSurfaceFormatInfo {
	DXGI_FORMAT inputViewFormat = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN;
	uint32_t colorOptionFlag = 0;
	bool valid = false;
};

FrayxelSurfaceFormatInfo ResolveFrayxelSurfaceFormats(DXGI_FORMAT textureFormat) noexcept {
	switch (textureFormat) {
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		return { DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 0u, true };
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		return { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 0u, true };
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		return { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, FXRT_SCRGB, true };
	default:
		return {};
	}
}

std::string WideToUtf8(std::wstring_view text) noexcept {
	if (text.empty()) return {};
	try {
		const int needed = WideCharToMultiByte(
			CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
			nullptr, 0, nullptr, nullptr);
		if (needed <= 0) return {};
		std::string result(static_cast<size_t>(needed), '\0');
		WideCharToMultiByte(
			CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
			result.data(), needed, nullptr, nullptr);
		return result;
	} catch (...) {
		return {};
	}
}

std::filesystem::path ResolveRuntimeDllPath(std::wstring_view overridePath) noexcept {
	try {
		if (!overridePath.empty()) {
			std::filesystem::path path(overridePath);
			if (!path.is_absolute()) {
				std::error_code ec;
				const std::filesystem::path abs = std::filesystem::absolute(path, ec);
				if (!ec && !abs.empty()) {
					path = abs;
				}
			}
			return path.lexically_normal();
		}

		std::wstring buffer(MAX_PATH, L'\0');
		for (;;) {
			const DWORD length = GetModuleFileNameW(
				nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
			if (length == 0) {
				return {};
			}
			if (length < buffer.size()) {
				buffer.resize(length);
				return std::filesystem::path(buffer).parent_path() / L"frayxel_gpu.dll";
			}
			if (buffer.size() >= 32768u) {
				return {};
			}
			buffer.resize(buffer.size() * 2u);
		}
	} catch (...) {
		return {};
	}
}

const char* SafeLastError(const FxRtApi11& api) noexcept {
	if (!api.lastError) return "unavailable";
	const char* msg = api.lastError();
	return (msg && msg[0] != '\0') ? msg : "unspecified";
}

const char* StatusName(int32_t status) noexcept {
	switch (status) {
	case FXRT_OK: return "FXRT_OK";
	case FXRT_WARMUP: return "FXRT_WARMUP";
	case FXRT_HISTORY_ONLY: return "FXRT_HISTORY_ONLY";
	case FXRT_NOT_READY: return "FXRT_NOT_READY";
	case FXRT_INVALID: return "FXRT_INVALID";
	case FXRT_UNSUPPORTED: return "FXRT_UNSUPPORTED";
	case FXRT_DEVICE_LOST: return "FXRT_DEVICE_LOST";
	case FXRT_FAILED: return "FXRT_FAILED";
	case FXRT_ABI_MISMATCH: return "FXRT_ABI_MISMATCH";
	default: return "FXRT_UNKNOWN";
	}
}

std::string FormatApiError(const char* operation, int32_t status, const FxRtApi11& api) noexcept {
	try {
		return std::string("FrayxelFG ") + operation + " failed (" +
			StatusName(status) + "=" + std::to_string(status) + "): " + SafeLastError(api);
	} catch (...) {
		return {};
	}
}

bool ValidateInputTexture(
	ID3D11Texture2D* input,
	D3D11_TEXTURE2D_DESC& outDesc,
	FrayxelSurfaceFormatInfo& outFormats,
	std::string& outError
) noexcept {
	if (!input) {
		outError = "FrayxelFG requires a non-null D3D11 input texture";
		return false;
	}
	input->GetDesc(&outDesc);
	if (outDesc.ArraySize != 1u || outDesc.SampleDesc.Count != 1u) {
		outError = "FrayxelFG requires a single-sample non-array 2D texture";
		return false;
	}
	if (outDesc.Width < MIN_DIMENSION || outDesc.Height < MIN_DIMENSION ||
		outDesc.Width > MAX_DIMENSION || outDesc.Height > MAX_DIMENSION) {
		outError = "FrayxelFG input texture dimensions out of range [32, 16384]: " +
			std::to_string(outDesc.Width) + "x" + std::to_string(outDesc.Height);
		return false;
	}
	if ((outDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) {
		outError = "FrayxelFG input texture must have D3D11_BIND_SHADER_RESOURCE";
		return false;
	}
	outFormats = ResolveFrayxelSurfaceFormats(outDesc.Format);
	if (!outFormats.valid) {
		outError = "FrayxelFG unsupported input DXGI_FORMAT=" +
			std::to_string(static_cast<uint32_t>(outDesc.Format)) +
			" (expected RGBA8, BGRA8, or linear scRGB R16G16B16A16_FLOAT)";
		return false;
	}
	return true;
}

bool AllocateOutputSlotResources(
	ID3D11Device* device,
	uint32_t width,
	uint32_t height,
	DXGI_FORMAT format,
	uint32_t outputCount,
	std::array<winrt::com_ptr<ID3D11Texture2D>, MAX_OUTPUT_SLOTS>& outTextures,
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, MAX_OUTPUT_SLOTS>& outUavs,
	std::string& outError
) noexcept {
	if (!device || outputCount == 0u || outputCount > MAX_OUTPUT_SLOTS) {
		outError = "FrayxelFG invalid output slot allocation request";
		return false;
	}
	std::array<winrt::com_ptr<ID3D11Texture2D>, MAX_OUTPUT_SLOTS> textures{};
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, MAX_OUTPUT_SLOTS> uavs{};

	D3D11_TEXTURE2D_DESC texDesc{};
	texDesc.Width = width;
	texDesc.Height = height;
	texDesc.MipLevels = 1u;
	texDesc.ArraySize = 1u;
	texDesc.Format = format;
	texDesc.SampleDesc.Count = 1u;
	texDesc.SampleDesc.Quality = 0u;
	texDesc.Usage = D3D11_USAGE_DEFAULT;
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = format;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	uavDesc.Texture2D.MipSlice = 0u;

	for (uint32_t i = 0; i < outputCount; ++i) {
		HRESULT hr = device->CreateTexture2D(&texDesc, nullptr, textures[i].put());
		if (FAILED(hr)) {
			Logger::Get().ComError("FrayxelFG CreateTexture2D for generated output failed", hr);
			outError = "FrayxelFG failed to allocate output texture slot " + std::to_string(i);
			return false;
		}
		hr = device->CreateUnorderedAccessView(textures[i].get(), &uavDesc, uavs[i].put());
		if (FAILED(hr)) {
			Logger::Get().ComError("FrayxelFG CreateUnorderedAccessView for generated output failed", hr);
			outError = "FrayxelFG failed to create output UAV slot " + std::to_string(i);
			return false;
		}
	}

	outTextures = std::move(textures);
	outUavs = std::move(uavs);
	return true;
}

bool ValidateStreamFormats(
	const FxRtApi11& api,
	FxRtStream11* stream,
	DXGI_FORMAT inputViewFormat,
	DXGI_FORMAT outputFormat,
	std::string& outError
) noexcept {
	uint32_t inFlags = 0u;
	int32_t status = api.queryFormat(stream, static_cast<uint32_t>(inputViewFormat), &inFlags);
	if (status != FXRT_OK) {
		outError = FormatApiError("queryFormat(input)", status, api);
		return false;
	}
	if ((inFlags & FX_FORMAT_INPUT) == 0u) {
		outError = "FrayxelFG runtime rejected input DXGI_FORMAT=" +
			std::to_string(static_cast<uint32_t>(inputViewFormat)) +
			" (flags=" + std::to_string(inFlags) + ")";
		return false;
	}

	uint32_t outFlags = 0u;
	status = api.queryFormat(stream, static_cast<uint32_t>(outputFormat), &outFlags);
	if (status != FXRT_OK) {
		outError = FormatApiError("queryFormat(output)", status, api);
		return false;
	}
	if ((outFlags & FX_FORMAT_OUTPUT) == 0u) {
		outError = "FrayxelFG runtime rejected output DXGI_FORMAT=" +
			std::to_string(static_cast<uint32_t>(outputFormat)) +
			" (flags=" + std::to_string(outFlags) + ")";
		return false;
	}
	return true;
}

FxRtStream11* CreateFrayxelStream(
	const FxRtApi11& api,
	ID3D11Device* device,
	uint32_t runtimeVersion,
	uint32_t capFlags,
	FrayxelQualityPreset preset,
	uint32_t colorOptionFlag,
	bool enableTiming,
	DXGI_FORMAT inputViewFormat,
	DXGI_FORMAT outputFormat,
	FrayxelQualityPreset& outEffectivePreset,
	std::string& outError
) noexcept {
	auto buildConfig = [&](FrayxelQualityPreset targetPreset) noexcept {
		FxRtConfig11 config{};
		config.structSize = sizeof(config);
		config.algorithm = FXRT_FLOW;
		config.weightCount = 0u;
		config.weights = nullptr;
		config.lumaMode = FX_LUMA_FLOAT16;
		config.options = colorOptionFlag | (enableTiming ? FXRT_TIMING : 0u);
		switch (targetPreset) {
		case FrayxelQualityPreset::Standard:
			config.shaderVariant = FXRT_STANDARD;
			break;
		case FrayxelQualityPreset::Performance:
			config.shaderVariant = FXRT_PERFORMANCE;
			config.options |= FXRT_HALF_FLOW;
			break;
		case FrayxelQualityPreset::Balanced:
		default:
			config.shaderVariant = FXRT_BALANCED;
			break;
		}
		return config;
	};

	FrayxelQualityPreset effectivePreset = NormalizeFrayxelQualityPreset(preset);
	if (runtimeVersion >= VERSION_0_8_2 &&
		effectivePreset == FrayxelQualityPreset::Balanced &&
		colorOptionFlag == 0u &&
		(capFlags & FXRT_CAP_BALANCED) == 0u) {
		Logger::Get().Warn("FrayxelFG FXRT_CAP_BALANCED not advertised on this device; falling back to Standard preset");
		effectivePreset = FrayxelQualityPreset::Standard;
	}

	FxRtConfig11 config = buildConfig(effectivePreset);
	FxRtStream11* stream = nullptr;
	int32_t status = api.create(device, &config, &stream);
	if (status == FXRT_UNSUPPORTED &&
		effectivePreset == FrayxelQualityPreset::Balanced &&
		colorOptionFlag == 0u) {
		Logger::Get().Warn(
			std::string("FrayxelFG Balanced preset unsupported on this device (") +
			SafeLastError(api) + "); falling back to Standard preset");
		effectivePreset = FrayxelQualityPreset::Standard;
		config = buildConfig(effectivePreset);
		stream = nullptr;
		status = api.create(device, &config, &stream);
	}
	if (status != FXRT_OK || !stream) {
		outError = FormatApiError("create", status, api);
		return nullptr;
	}

	if (!ValidateStreamFormats(api, stream, inputViewFormat, outputFormat, outError)) {
		api.destroy(stream);
		return nullptr;
	}

	outEffectivePreset = effectivePreset;
	return stream;
}

// IMPORTANT: Upstream v0.8.3 fxPrepareD3D11 replaces internal pyramid scratch immediately;
// ONLY call immediately after create() or reset() when stream history is invalid (!valid).
bool PrewarmInvalidStream(
	const FxRtApi11& api,
	FxRtPrepare11Fn prepareFn,
	FxRtStream11* stream,
	uint32_t width,
	uint32_t height,
	DXGI_FORMAT inputViewFormat
) noexcept {
	if (!prepareFn || !stream) return false;
	const int32_t status = prepareFn(stream, width, height, static_cast<uint32_t>(inputViewFormat));
	if (status != FXRT_OK) {
		Logger::Get().Warn(FormatApiError("fxPrepareD3D11", status, api));
		return false;
	}
	return true;
}

} // namespace

struct FrayxelFrameGenerator::Impl {
	// Keep module first so C++ unwind destroys it last after stream & COM objects.
	UniqueLibrary module;
	FxRtApi11 api{};
	FxRtCaps11 caps{};
	uint32_t runtimeVersion = 0u;
	FxRtSubmitPhases11Fn submitPhases = nullptr;
	FxRtPrepare11Fn prepareStream = nullptr;
	FxRtPollSceneCut11Fn pollSceneCut = nullptr;
	FxRtStream11* stream = nullptr;

	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> deviceContext;
	winrt::com_ptr<ID3D11Query> drainQuery;
	winrt::com_ptr<ID3D11Texture2D> cachedInputTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> cachedInputSrv;
	std::array<winrt::com_ptr<ID3D11Texture2D>, MAX_OUTPUT_SLOTS> outputTextures{};
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, MAX_OUTPUT_SLOTS> outputUavs{};
	uint32_t allocatedOutputCount = 0u;

	uint32_t width = 0u;
	uint32_t height = 0u;
	DXGI_FORMAT inputTextureFormat = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT inputViewFormat = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN;
	uint32_t colorOptionFlag = 0u;
	bool timingEnabled = false;
	bool skipTimingSupported = false;
	bool sceneCutSupported = false;
	bool prepareSupported = false;
	bool phasesSupported = false;
	bool prepared = false;
	bool resetPending = true;
	bool warmedUp = false;

	std::atomic<float> lastGpuMs{ 0.0f };
	std::atomic<uint32_t> lastGeneratedCount{ 0u };
	std::atomic<uint64_t> sceneCutCount{ 0u };
	std::atomic<uint64_t> sceneCutSamples{ 0u };

	~Impl() {
		if (stream && api.destroy) {
			api.destroy(stream);
			stream = nullptr;
		}
		outputUavs.fill(nullptr);
		outputTextures.fill(nullptr);
		cachedInputSrv = nullptr;
		cachedInputTexture = nullptr;
		drainQuery = nullptr;
		deviceContext = nullptr;
		device = nullptr;
		module.Reset();
	}

	void PollTiming() noexcept {
		if (!timingEnabled || !stream || !api.pollTiming) return;
		for (uint32_t i = 0; i < 16u; ++i) {
			FxRtTiming11 timing{};
			timing.structSize = sizeof(timing);
			if (api.pollTiming(stream, &timing) != FXRT_OK) {
				break;
			}
			const double totalMs = timing.flowMs + timing.fusionMs;
			if (std::isfinite(totalMs) && totalMs >= 0.0 && totalMs < 1000.0) {
				lastGpuMs.store(static_cast<float>(totalMs), std::memory_order_release);
			}
		}
	}

	void PollSceneCuts() noexcept {
		if (!sceneCutSupported || !stream || !pollSceneCut) return;
		for (uint32_t i = 0; i < 16u; ++i) {
			FxRtSceneCut11 cut{};
			cut.structSize = sizeof(cut);
			if (pollSceneCut(stream, &cut) != FXRT_OK) {
				break;
			}
			sceneCutSamples.fetch_add(1u, std::memory_order_relaxed);
			if (cut.sceneCut != 0u) {
				const uint64_t total = sceneCutCount.fetch_add(1u, std::memory_order_release) + 1u;
				if (total <= 5u || (total % 30u) == 0u) {
					Logger::Get().Info(
						"FrayxelFG GPU scene cut detected: count=" + std::to_string(total) +
						" pair=" + std::to_string(cut.previousId) + "->" + std::to_string(cut.currentId));
				}
			}
		}
	}

	bool EnsureInputSrv(ID3D11Texture2D* input, std::string& outError) noexcept {
		if (cachedInputTexture.get() == input && cachedInputSrv) {
			return true;
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = inputViewFormat;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0u;
		srvDesc.Texture2D.MipLevels = 1u;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		const HRESULT hr = device->CreateShaderResourceView(input, &srvDesc, srv.put());
		if (FAILED(hr)) {
			Logger::Get().ComError("FrayxelFG CreateShaderResourceView for input failed", hr);
			outError = "FrayxelFG failed to create input SRV";
			return false;
		}
		cachedInputTexture.copy_from(input);
		cachedInputSrv = std::move(srv);
		return true;
	}

	uint32_t BuildSubmitFlags(bool profilerEnabled) const noexcept {
		uint32_t flags = resetPending ? FXRT_RESET_BEFORE : 0u;
		if (skipTimingSupported && !profilerEnabled) {
			flags |= FXRT_SKIP_TIMING;
		}
		if (sceneCutSupported) {
			flags |= FXRT_READ_SCENE_CUT;
		}
		return flags;
	}

	bool DrainGpu() noexcept {
		cachedInputSrv = nullptr;
		cachedInputTexture = nullptr;
		if (!device || !deviceContext) return false;
		if (FAILED(device->GetDeviceRemovedReason())) return false;
		if (!drainQuery) {
			deviceContext->Flush();
			return true;
		}
		deviceContext->End(drainQuery.get());
		deviceContext->Flush();
		const ULONGLONG started = GetTickCount64();
		for (;;) {
			const HRESULT hr = deviceContext->GetData(drainQuery.get(), nullptr, 0u, 0u);
			if (hr == S_OK) {
				PollTiming();
				PollSceneCuts();
				return true;
			}
			if (FAILED(hr) || FAILED(device->GetDeviceRemovedReason())) {
				return false;
			}
			if (GetTickCount64() - started >= 5000ull) {
				Logger::Get().Warn("FrayxelFG GPU drain timed out after 5000 ms");
				return false;
			}
			Sleep(1);
		}
	}
};

#else

struct FrayxelFrameGenerator::Impl {};

#endif

FrayxelFrameGenerator::FrayxelFrameGenerator() = default;

FrayxelFrameGenerator::~FrayxelFrameGenerator() {
	(void)Drain();
	_impl.reset();
}

bool FrayxelFrameGenerator::Initialize(
	ID3D11Device* device,
	ID3D11DeviceContext* deviceContext,
	ID3D11Texture2D* input,
	const FrayxelFrameGenerationSettings& settings,
	std::wstring_view runtimeDllPathOverride
) noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	_lastError.clear();
	if (_impl) {
		(void)_impl->DrainGpu();
		_impl.reset();
	}

	if (!device || !deviceContext) {
		_lastError = "FrayxelFG requires non-null D3D11 device and immediate context";
		Logger::Get().Error(_lastError);
		return false;
	}

	D3D11_TEXTURE2D_DESC inputDesc{};
	FrayxelSurfaceFormatInfo formats{};
	if (!ValidateInputTexture(input, inputDesc, formats, _lastError)) {
		Logger::Get().Error(_lastError);
		return false;
	}

	const FrayxelFrameGenerationSettings normalized{
		.multiplier = NormalizeFrayxelMultiplier(settings.multiplier),
		.qualityPreset = NormalizeFrayxelQualityPreset(settings.qualityPreset),
		.generationMode = NormalizeFrayxelGenerationMode(settings.generationMode),
		.adaptiveTargetSource = NormalizeFrayxelAdaptiveTargetSource(settings.adaptiveTargetSource),
		.adaptiveRefreshRatio = NormalizeFrayxelRefreshRatio(settings.adaptiveRefreshRatio),
		.adaptiveTargetFps = NormalizeFrayxelAdaptiveTargetFps(settings.adaptiveTargetFps)
	};

	const std::filesystem::path dllPath = ResolveRuntimeDllPath(runtimeDllPathOverride);
	if (dllPath.empty()) {
		_lastError = "FrayxelFG could not resolve frayxel_gpu.dll path";
		Logger::Get().Error(_lastError);
		return false;
	}

	UniqueLibrary module(LoadLibraryExW(
		dllPath.c_str(),
		nullptr,
		LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
	if (!module) {
		const DWORD winErr = GetLastError();
		_lastError = "FrayxelFG failed to load runtime DLL: " + WideToUtf8(dllPath.native()) +
			" (Win32 error " + std::to_string(winErr) + ")";
		SetLastError(winErr);
		Logger::Get().Win32Error(_lastError);
		return false;
	}

	const auto getApi = reinterpret_cast<FxRtGetApi11Fn>(
		GetProcAddress(module.handle, "fxGetRealtimeApiD3D11"));
	if (!getApi) {
		const DWORD winErr = GetLastError();
		_lastError = "FrayxelFG runtime DLL is missing export fxGetRealtimeApiD3D11 (Win32 error " +
			std::to_string(winErr) + ")";
		SetLastError(winErr);
		Logger::Get().Win32Error(_lastError);
		return false;
	}

	const auto getVersionFn = reinterpret_cast<FxGetVersionFn>(
		GetProcAddress(module.handle, "fxGetVersion"));
	const uint32_t runtimeVersion = getVersionFn ? getVersionFn() : 0u;

	FxRtApi11 api{};
	api.structSize = sizeof(api);
	int32_t status = getApi(FXRT_ABI_V2, &api);
	if (status != FXRT_OK || api.abiVersion != FXRT_ABI_V2 ||
		!api.getCaps || !api.create || !api.queryFormat ||
		!api.submit || !api.reset || !api.destroy || !api.lastError) {
		_lastError = FormatApiError("fxGetRealtimeApiD3D11(V2)", status, api);
		Logger::Get().Error(_lastError);
		return false;
	}

	FxRtCaps11 caps{};
	caps.structSize = sizeof(caps);
	status = api.getCaps(device, &caps);
	if (status != FXRT_OK) {
		_lastError = FormatApiError("getCaps", status, api);
		Logger::Get().Error(_lastError);
		return false;
	}
	if ((caps.flags & FXRT_CAP_FLOW) == 0u || caps.maxFlowMultiplier < FRAYXEL_FG_MAX_MULTIPLIER) {
		_lastError = "FrayxelFG runtime does not advertise required flow capabilities (flags=" +
			std::to_string(caps.flags) + ", maxFlowMultiplier=" +
			std::to_string(caps.maxFlowMultiplier) + ")";
		Logger::Get().Error(_lastError);
		return false;
	}
	if ((formats.colorOptionFlag & FXRT_SCRGB) != 0u && (caps.flags & FXRT_CAP_SCRGB) == 0u) {
		_lastError = "FrayxelFG runtime does not support HDR linear scRGB (FXRT_CAP_SCRGB missing)";
		Logger::Get().Error(_lastError);
		return false;
	}

	const auto submitPhasesFn = (caps.flags & FXRT_CAP_PHASES) != 0u
		? reinterpret_cast<FxRtSubmitPhases11Fn>(GetProcAddress(module.handle, "fxSubmitPhasesD3D11"))
		: nullptr;
	if (normalized.IsAdaptive() && !submitPhasesFn) {
		_lastError = "FrayxelFG Adaptive mode requires FXRT_CAP_PHASES and fxSubmitPhasesD3D11";
		Logger::Get().Error(_lastError);
		return false;
	}

	const auto prepareFn = (caps.flags & FXRT_CAP_PREPARE) != 0u
		? reinterpret_cast<FxRtPrepare11Fn>(GetProcAddress(module.handle, "fxPrepareD3D11"))
		: nullptr;
	const auto pollSceneCutFn = (caps.flags & FXRT_CAP_SCENE_CUT) != 0u
		? reinterpret_cast<FxRtPollSceneCut11Fn>(GetProcAddress(module.handle, "fxPollSceneCutD3D11"))
		: nullptr;

	const bool timingEnabled = (caps.flags & FXRT_CAP_TIMING) != 0u && api.pollTiming != nullptr;
	FrayxelQualityPreset effectivePreset = normalized.qualityPreset;
	FxRtStream11* stream = CreateFrayxelStream(
		api, device, runtimeVersion, caps.flags, normalized.qualityPreset,
		formats.colorOptionFlag, timingEnabled,
		formats.inputViewFormat, formats.outputFormat, effectivePreset, _lastError);
	if (!stream) {
		Logger::Get().Error(_lastError);
		return false;
	}

	// Pre-warm immediately after create() while stream history is invalid (!valid).
	const bool prepared = PrewarmInvalidStream(
		api, prepareFn, stream, inputDesc.Width, inputDesc.Height, formats.inputViewFormat);

	auto candidate = std::make_unique<Impl>();
	candidate->module = std::move(module);
	candidate->api = api;
	candidate->caps = caps;
	candidate->runtimeVersion = runtimeVersion;
	candidate->submitPhases = submitPhasesFn;
	candidate->prepareStream = prepareFn;
	candidate->pollSceneCut = pollSceneCutFn;
	candidate->stream = stream;
	candidate->device.copy_from(device);
	candidate->deviceContext.copy_from(deviceContext);
	candidate->width = inputDesc.Width;
	candidate->height = inputDesc.Height;
	candidate->inputTextureFormat = inputDesc.Format;
	candidate->inputViewFormat = formats.inputViewFormat;
	candidate->outputFormat = formats.outputFormat;
	candidate->colorOptionFlag = formats.colorOptionFlag;
	candidate->timingEnabled = timingEnabled;
	candidate->skipTimingSupported = (caps.flags & FXRT_CAP_SKIP_TIMING) != 0u;
	candidate->sceneCutSupported = pollSceneCutFn != nullptr;
	candidate->prepareSupported = prepareFn != nullptr;
	candidate->phasesSupported = submitPhasesFn != nullptr;
	candidate->prepared = prepared;
	candidate->resetPending = true;
	candidate->warmedUp = false;

	D3D11_QUERY_DESC eventDesc{};
	eventDesc.Query = D3D11_QUERY_EVENT;
	const HRESULT queryHr = device->CreateQuery(&eventDesc, candidate->drainQuery.put());
	if (FAILED(queryHr)) {
		Logger::Get().ComWarn("FrayxelFG CreateQuery(D3D11_QUERY_EVENT) failed; drain will flush only", queryHr);
	}

	const uint32_t outputSlots = RequiredOutputSlotCount(normalized);
	if (!AllocateOutputSlotResources(
		device,
		candidate->width,
		candidate->height,
		candidate->outputFormat,
		outputSlots,
		candidate->outputTextures,
		candidate->outputUavs,
		_lastError)) {
		Logger::Get().Error(_lastError);
		return false;
	}
	candidate->allocatedOutputCount = outputSlots;

	_impl = std::move(candidate);
	_settings = normalized;
	_settings.qualityPreset = effectivePreset;
	Logger::Get().Info(
		"FrayxelFG initialized: version=" + FormatVersionString(_impl->runtimeVersion) +
		" size=" + std::to_string(_impl->width) + "x" + std::to_string(_impl->height) +
		" mode=" + FrayxelGenerationModeName(_settings.generationMode) +
		(_settings.IsAdaptive()
			? (std::string(" targetSource=") + FrayxelAdaptiveTargetSourceName(_settings.adaptiveTargetSource) +
				" ratio=" + std::to_string(_settings.adaptiveRefreshRatio) + "%" +
				" customFps=" + std::to_string(_settings.adaptiveTargetFps))
			: (" multiplier=" + std::to_string(_settings.multiplier) + "x")) +
		" preset=" + FrayxelQualityPresetName(_settings.qualityPreset) +
		" color=" + (_impl->colorOptionFlag == FXRT_SCRGB ? "scRGB-FP16" : "SDR") +
		" caps=" + std::to_string(_impl->caps.flags) +
		" prepared=" + (_impl->prepared ? "yes" : "no") +
		" skipTiming=" + (_impl->skipTimingSupported ? "yes" : "no") +
		" sceneCut=" + (_impl->sceneCutSupported ? "yes" : "no"));
	return true;
#else
	(void)device;
	(void)deviceContext;
	(void)input;
	(void)settings;
	(void)runtimeDllPathOverride;
	_lastError = "Frayxel Frame Generation is disabled in this build (MP_ENABLE_FRAYXEL_FG not enabled)";
	Logger::Get().Error(_lastError);
	return false;
#endif
}

bool FrayxelFrameGenerator::Resize(
	ID3D11Device* device,
	ID3D11DeviceContext* deviceContext,
	ID3D11Texture2D* input
) noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	_lastError.clear();
	if (!_impl || !_impl->module || !_impl->stream) {
		_lastError = "FrayxelFG Resize called before Initialize";
		Logger::Get().Error(_lastError);
		return false;
	}
	if (!device || !deviceContext) {
		_lastError = "FrayxelFG Resize requires non-null D3D11 device and immediate context";
		Logger::Get().Error(_lastError);
		return false;
	}

	D3D11_TEXTURE2D_DESC inputDesc{};
	FrayxelSurfaceFormatInfo formats{};
	if (!ValidateInputTexture(input, inputDesc, formats, _lastError)) {
		Logger::Get().Error(_lastError);
		return false;
	}

	if (!_impl->DrainGpu()) {
		_lastError = "FrayxelFG GPU drain before resize failed";
		Logger::Get().Error(_lastError);
		return false;
	}

	const bool needStreamRecreate =
		device != _impl->device.get() ||
		formats.colorOptionFlag != _impl->colorOptionFlag;

	FxRtStream11* nextStream = nullptr;
	FrayxelQualityPreset effectivePreset = _settings.qualityPreset;
	if (needStreamRecreate) {
		if ((formats.colorOptionFlag & FXRT_SCRGB) != 0u && (_impl->caps.flags & FXRT_CAP_SCRGB) == 0u) {
			_lastError = "FrayxelFG runtime does not support HDR linear scRGB";
			Logger::Get().Error(_lastError);
			return false;
		}
		nextStream = CreateFrayxelStream(
			_impl->api, device, _impl->runtimeVersion, _impl->caps.flags,
			_settings.qualityPreset, formats.colorOptionFlag, _impl->timingEnabled,
			formats.inputViewFormat, formats.outputFormat, effectivePreset, _lastError);
		if (!nextStream) {
			Logger::Get().Error(_lastError);
			return false;
		}
	} else if (formats.inputViewFormat != _impl->inputViewFormat ||
		formats.outputFormat != _impl->outputFormat) {
		if (!ValidateStreamFormats(_impl->api, _impl->stream, formats.inputViewFormat, formats.outputFormat, _lastError)) {
			Logger::Get().Error(_lastError);
			return false;
		}
	}

	const uint32_t outputSlots = RequiredOutputSlotCount(_settings);
	std::array<winrt::com_ptr<ID3D11Texture2D>, MAX_OUTPUT_SLOTS> nextTextures{};
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, MAX_OUTPUT_SLOTS> nextUavs{};
	if (!AllocateOutputSlotResources(
		device,
		inputDesc.Width,
		inputDesc.Height,
		formats.outputFormat,
		outputSlots,
		nextTextures,
		nextUavs,
		_lastError)) {
		if (nextStream) {
			_impl->api.destroy(nextStream);
		}
		Logger::Get().Error(_lastError);
		return false;
	}

	if (nextStream) {
		_impl->api.destroy(_impl->stream);
		_impl->stream = nextStream;
		_settings.qualityPreset = effectivePreset;
		if (device != _impl->device.get()) {
			_impl->device.copy_from(device);
			_impl->drainQuery = nullptr;
			D3D11_QUERY_DESC eventDesc{};
			eventDesc.Query = D3D11_QUERY_EVENT;
			(void)device->CreateQuery(&eventDesc, _impl->drainQuery.put());
		}
		_impl->deviceContext.copy_from(deviceContext);
	} else {
		_impl->deviceContext.copy_from(deviceContext);
		_impl->api.reset(_impl->stream);
	}

	// Safe: stream was either freshly created or explicitly reset() above (!valid).
	_impl->prepared = PrewarmInvalidStream(
		_impl->api, _impl->prepareStream, _impl->stream,
		inputDesc.Width, inputDesc.Height, formats.inputViewFormat);

	_impl->outputTextures = std::move(nextTextures);
	_impl->outputUavs = std::move(nextUavs);
	_impl->allocatedOutputCount = outputSlots;
	_impl->cachedInputSrv = nullptr;
	_impl->cachedInputTexture = nullptr;
	_impl->width = inputDesc.Width;
	_impl->height = inputDesc.Height;
	_impl->inputTextureFormat = inputDesc.Format;
	_impl->inputViewFormat = formats.inputViewFormat;
	_impl->outputFormat = formats.outputFormat;
	_impl->colorOptionFlag = formats.colorOptionFlag;
	_impl->resetPending = true;
	_impl->warmedUp = false;
	_impl->lastGeneratedCount.store(0u, std::memory_order_release);

	Logger::Get().Info(
		"FrayxelFG resized: " +
		std::to_string(_impl->width) + "x" + std::to_string(_impl->height) +
		" preset=" + FrayxelQualityPresetName(_settings.qualityPreset) +
		" color=" + (_impl->colorOptionFlag == FXRT_SCRGB ? "scRGB-FP16" : "SDR") +
		" prepared=" + (_impl->prepared ? "yes" : "no"));
	return true;
#else
	(void)device;
	(void)deviceContext;
	(void)input;
	return false;
#endif
}

bool FrayxelFrameGenerator::ApplyQualityPreset(FrayxelQualityPreset preset) noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	_lastError.clear();
	if (!_impl || !_impl->stream || !_impl->device) {
		_lastError = "FrayxelFG ApplyQualityPreset called before Initialize";
		Logger::Get().Error(_lastError);
		return false;
	}

	const FrayxelQualityPreset normalized = NormalizeFrayxelQualityPreset(preset);
	if (normalized == _settings.qualityPreset) {
		return true;
	}

	if (!_impl->DrainGpu()) {
		_lastError = "FrayxelFG GPU drain before preset switch failed";
		Logger::Get().Error(_lastError);
		return false;
	}

	FrayxelQualityPreset effectivePreset = normalized;
	FxRtStream11* nextStream = CreateFrayxelStream(
		_impl->api,
		_impl->device.get(),
		_impl->runtimeVersion,
		_impl->caps.flags,
		normalized,
		_impl->colorOptionFlag,
		_impl->timingEnabled,
		_impl->inputViewFormat,
		_impl->outputFormat,
		effectivePreset,
		_lastError);
	if (!nextStream) {
		Logger::Get().Error(_lastError);
		return false;
	}

	// Safe: nextStream was just created (!valid).
	const bool prepared = PrewarmInvalidStream(
		_impl->api, _impl->prepareStream, nextStream,
		_impl->width, _impl->height, _impl->inputViewFormat);

	_impl->api.destroy(_impl->stream);
	_impl->stream = nextStream;
	_impl->prepared = prepared;
	_impl->resetPending = true;
	_impl->warmedUp = false;
	_impl->lastGeneratedCount.store(0u, std::memory_order_release);
	_settings.qualityPreset = effectivePreset;

	Logger::Get().Info(
		std::string("FrayxelFG quality preset applied live: ") +
		FrayxelQualityPresetName(_settings.qualityPreset) +
		" prepared=" + (_impl->prepared ? "yes" : "no"));
	return true;
#else
	(void)preset;
	return false;
#endif
}

bool FrayxelFrameGenerator::ApplyAdaptiveTarget(
	FrayxelAdaptiveTargetSource source,
	uint32_t refreshRatio,
	uint32_t customFps
) noexcept {
	_lastError.clear();
	const auto normalizedSource = NormalizeFrayxelAdaptiveTargetSource(source);
	const uint32_t normalizedRatio = NormalizeFrayxelRefreshRatio(refreshRatio);
	const uint32_t normalizedCustom = NormalizeFrayxelAdaptiveTargetFps(customFps);
	_settings.adaptiveTargetSource = normalizedSource;
	_settings.adaptiveRefreshRatio = normalizedRatio;
	_settings.adaptiveTargetFps = normalizedCustom;
	Logger::Get().Info(
		std::string("FrayxelFG adaptive target applied live: source=") +
		FrayxelAdaptiveTargetSourceName(normalizedSource) +
		" ratio=" + std::to_string(normalizedRatio) + "%" +
		" customFps=" + std::to_string(normalizedCustom));
	return true;
}

bool FrayxelFrameGenerator::Draw(
	ID3D11Texture2D* input,
	uint64_t frameId,
	uint64_t timestampNs,
	const PublishCallback& publishGeneratedFrame
) noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	_lastError.clear();
	if (!_impl || !_impl->stream || !_impl->device || !input) {
		_lastError = "FrayxelFG Draw called in invalid state";
		return false;
	}

	D3D11_TEXTURE2D_DESC inputDesc{};
	input->GetDesc(&inputDesc);
	if (inputDesc.Width != _impl->width ||
		inputDesc.Height != _impl->height ||
		inputDesc.Format != _impl->inputTextureFormat) {
		if (!Resize(_impl->device.get(), _impl->deviceContext.get(), input)) {
			return false;
		}
	}

	if (!_impl->EnsureInputSrv(input, _lastError)) {
		return false;
	}

	const uint32_t outputCount = _settings.multiplier - 1u;
	if (outputCount == 0u || outputCount > _impl->allocatedOutputCount) {
		_lastError = "FrayxelFG output slots not allocated for multiplier";
		return false;
	}

	FxRtInput11 rtInput{};
	rtInput.structSize = sizeof(rtInput);
	rtInput.flags = _impl->BuildSubmitFlags(_profilerEnabled);
	rtInput.multiplier = _settings.multiplier;
	rtInput.outputMask = (1u << outputCount) - 1u;
	rtInput.frameId = frameId;
	rtInput.timestampNs = timestampNs;
	rtInput.current = _impl->cachedInputSrv.get();
	for (uint32_t i = 0; i < FX_MAX_OUTPUTS; ++i) {
		rtInput.outputs[i] = i < outputCount ? _impl->outputUavs[i].get() : nullptr;
	}

	FxRtResult11 rtResult{};
	rtResult.structSize = sizeof(rtResult);
	const int32_t status = _impl->api.submit(_impl->stream, &rtInput, &rtResult);
	if (status < 0) {
		_lastError = FormatApiError("submit", status, _impl->api);
		Logger::Get().Error(_lastError);
		_impl->warmedUp = false;
		_impl->resetPending = true;
		_impl->lastGeneratedCount.store(0u, std::memory_order_release);
		return false;
	}

	_impl->resetPending = false;
	_impl->warmedUp = true;
	if (_profilerEnabled || !_impl->skipTimingSupported) {
		_impl->PollTiming();
	}
	_impl->PollSceneCuts();

	if (status == FXRT_WARMUP || status == FXRT_HISTORY_ONLY || rtResult.validMask == 0u) {
		_impl->lastGeneratedCount.store(0u, std::memory_order_release);
		return true;
	}

	uint32_t publishedCount = 0u;
	for (uint32_t i = 0; i < outputCount; ++i) {
		if ((rtResult.validMask & (1u << i)) == 0u) {
			continue;
		}
		if (publishGeneratedFrame && !publishGeneratedFrame(_impl->outputTextures[i].get())) {
			_impl->lastGeneratedCount.store(publishedCount, std::memory_order_release);
			return false;
		}
		++publishedCount;
	}

	_impl->lastGeneratedCount.store(publishedCount, std::memory_order_release);
	return true;
#else
	(void)input;
	(void)frameId;
	(void)timestampNs;
	(void)publishGeneratedFrame;
	return false;
#endif
}

bool FrayxelFrameGenerator::DrawPhases(
	ID3D11Texture2D* input,
	uint64_t frameId,
	uint64_t timestampNs,
	std::span<const float> phaseTimes,
	const PublishCallback& publishGeneratedFrame
) noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	_lastError.clear();
	if (!_impl || !_impl->stream || !_impl->device || !input) {
		_lastError = "FrayxelFG DrawPhases called in invalid state";
		return false;
	}
	if (!_impl->submitPhases) {
		_lastError = "FrayxelFG runtime does not support fxSubmitPhasesD3D11";
		Logger::Get().Error(_lastError);
		return false;
	}
	if (phaseTimes.size() > MAX_OUTPUT_SLOTS) {
		_lastError = "FrayxelFG DrawPhases count exceeds FX_MAX_OUTPUTS (5)";
		Logger::Get().Error(_lastError);
		return false;
	}
	const uint32_t phaseCount = static_cast<uint32_t>(phaseTimes.size());
	if (phaseCount > _impl->allocatedOutputCount) {
		_lastError = "FrayxelFG output slots not allocated for requested adaptive phase count";
		Logger::Get().Error(_lastError);
		return false;
	}

	D3D11_TEXTURE2D_DESC inputDesc{};
	input->GetDesc(&inputDesc);
	if (inputDesc.Width != _impl->width ||
		inputDesc.Height != _impl->height ||
		inputDesc.Format != _impl->inputTextureFormat) {
		if (!Resize(_impl->device.get(), _impl->deviceContext.get(), input)) {
			return false;
		}
	}

	if (!_impl->EnsureInputSrv(input, _lastError)) {
		return false;
	}

	FxRtPhases rtPhases{};
	rtPhases.count = phaseCount;
	float prevTime = 0.0f;
	for (uint32_t i = 0; i < phaseCount; ++i) {
		const float t = phaseTimes[i];
		if (!std::isfinite(t) || !(t > prevTime && t < 1.0f)) {
			_lastError = "FrayxelFG DrawPhases requires strictly increasing phases in (0, 1)";
			Logger::Get().Error(_lastError);
			return false;
		}
		rtPhases.times[i] = t;
		prevTime = t;
	}

	// FXRT_ABI_V2 phase contract: leave multiplier and outputMask zero,
	// supply phaseCount distinct UAVs in [0, phaseCount), null elsewhere.
	FxRtInput11 rtInput{};
	rtInput.structSize = sizeof(rtInput);
	rtInput.flags = _impl->BuildSubmitFlags(_profilerEnabled);
	rtInput.multiplier = 0u;
	rtInput.outputMask = 0u;
	rtInput.frameId = frameId;
	rtInput.timestampNs = timestampNs;
	rtInput.current = _impl->cachedInputSrv.get();
	for (uint32_t i = 0; i < FX_MAX_OUTPUTS; ++i) {
		rtInput.outputs[i] = i < phaseCount ? _impl->outputUavs[i].get() : nullptr;
	}

	FxRtResult11 rtResult{};
	rtResult.structSize = sizeof(rtResult);
	const int32_t status = _impl->submitPhases(_impl->stream, &rtInput, &rtPhases, &rtResult);
	if (status < 0) {
		_lastError = FormatApiError("fxSubmitPhasesD3D11", status, _impl->api);
		Logger::Get().Error(_lastError);
		_impl->warmedUp = false;
		_impl->resetPending = true;
		_impl->lastGeneratedCount.store(0u, std::memory_order_release);
		return false;
	}

	_impl->resetPending = false;
	_impl->warmedUp = true;
	if (_profilerEnabled || !_impl->skipTimingSupported) {
		_impl->PollTiming();
	}
	_impl->PollSceneCuts();

	if (status == FXRT_WARMUP || status == FXRT_HISTORY_ONLY || rtResult.validMask == 0u) {
		_impl->lastGeneratedCount.store(0u, std::memory_order_release);
		return true;
	}

	uint32_t publishedCount = 0u;
	for (uint32_t i = 0; i < phaseCount; ++i) {
		if ((rtResult.validMask & (1u << i)) == 0u) {
			continue;
		}
		if (publishGeneratedFrame && !publishGeneratedFrame(_impl->outputTextures[i].get())) {
			_impl->lastGeneratedCount.store(publishedCount, std::memory_order_release);
			return false;
		}
		++publishedCount;
	}

	_impl->lastGeneratedCount.store(publishedCount, std::memory_order_release);
	return true;
#else
	(void)input;
	(void)frameId;
	(void)timestampNs;
	(void)phaseTimes;
	(void)publishGeneratedFrame;
	return false;
#endif
}

void FrayxelFrameGenerator::RequestHistoryReset() noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	if (_impl) {
		_impl->resetPending = true;
		_impl->warmedUp = false;
		if (_impl->stream && _impl->api.reset) {
			_impl->api.reset(_impl->stream);
		}
	}
#endif
}

void FrayxelFrameGenerator::SetProfilerEnabled(bool enabled) noexcept {
	_profilerEnabled = enabled;
}

bool FrayxelFrameGenerator::Drain() noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	if (!_impl) return true;
	return _impl->DrainGpu();
#else
	return true;
#endif
}

DXGI_FORMAT FrayxelFrameGenerator::OutputFormat() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->outputFormat : DXGI_FORMAT_UNKNOWN;
#else
	return DXGI_FORMAT_UNKNOWN;
#endif
}

uint32_t FrayxelFrameGenerator::OutputWidth() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->width : 0u;
#else
	return 0u;
#endif
}

uint32_t FrayxelFrameGenerator::OutputHeight() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->height : 0u;
#else
	return 0u;
#endif
}

uint32_t FrayxelFrameGenerator::RuntimeVersion() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->runtimeVersion : 0u;
#else
	return 0u;
#endif
}

uint32_t FrayxelFrameGenerator::RuntimeCaps() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->caps.flags : 0u;
#else
	return 0u;
#endif
}

bool FrayxelFrameGenerator::IsPrepared() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl && _impl->prepared;
#else
	return false;
#endif
}

bool FrayxelFrameGenerator::SupportsPhases() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl && _impl->phasesSupported;
#else
	return false;
#endif
}

float FrayxelFrameGenerator::LastGpuMilliseconds() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->lastGpuMs.load(std::memory_order_acquire) : 0.0f;
#else
	return 0.0f;
#endif
}

uint32_t FrayxelFrameGenerator::LastGeneratedCount() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->lastGeneratedCount.load(std::memory_order_acquire) : 0u;
#else
	return 0u;
#endif
}

uint64_t FrayxelFrameGenerator::SceneCutCount() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->sceneCutCount.load(std::memory_order_acquire) : 0u;
#else
	return 0u;
#endif
}

uint64_t FrayxelFrameGenerator::SceneCutSamples() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return _impl ? _impl->sceneCutSamples.load(std::memory_order_acquire) : 0u;
#else
	return 0u;
#endif
}

bool FrayxelFrameGenerator::IsWarmupRequired() const noexcept {
#ifdef MP_ENABLE_FRAYXEL_FG
	return !_impl || !_impl->warmedUp || _impl->resetPending;
#else
	return true;
#endif
}

} // namespace Magpie
