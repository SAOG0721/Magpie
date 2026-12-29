#include "pch.h"
#include "NvidiaVfxFrameGenerator.h"
#include "EffectParameterLocalization.h"
#include "NvidiaForegroundCompatibility.h"
#include "GpuFenceWait.h"
#include "DlssnrAutoHdr.h"
#include "DLSSNRParameters.h"
#include "HdrEffectCapability.h"
#include "RTXVideoParameters.h"
#include "FrameTrace.h"
#include "VRRPerformance.h"
#include "FramePacingOptions.h"
#include "FramePacingWait.h"
#include "CommonSharedConstants.h"
#include "CursorManager.h"
#include "DesktopDuplicationFrameSource.h"
#include "DeviceResources.h"
#include "D3D12QueueHelper.h"
#include "DirectXHelper.h"
#include "DwmSharedSurfaceFrameSource.h"
#include "EffectCompiler.h"
#include "EffectHelper.h"
#include "EffectDrawer.h"
#include "HdrComponentRuntime.h"
#include "OverlayColor.h"
#include "GroupAHdrRoutes.h"
#include "GroupBHdrRoutes.h"
#include "EffectProtocolCatalogC.h"
#include "EffectParameterValue.h"
#include "EffectParameterRestart.h"
#include "EffectsProfiler.h"
#include "GDIFrameSource.h"
#include "GraphicsCaptureFrameSource.h"
#include "Logger.h"
#include "OverlayDrawer.h"
#include "Renderer.h"
#include "NgxRuntimeGuard.h"
#include "ScalingOptions.h"
#include "ScalingWindow.h"
#include "ScreenshotHelper.h"
#include "StrHelper.h"
#include "TextureHelper.h"
#include "Win32Helper.h"
#include "DLSSFrameGenerator.h"
#include "FrayxelFrameGenerator.h"
#include "FrayxelFGParameters.h"
#include "FrameGuidanceErrorMapping.h"
#include "OpticalFlowSettings.h"
#include "DLSSSRUpscaler.h"
#include "FSR2Upscaler.h"
#include "FSR3Upscaler.h"
#include "NativeEffectBackend.h"
#include "NativeEffectBackendFactory.h"
#include "NvidiaOpticalFlowProvider.h"
#include "AmdOpticalFlowProvider.h"
#include "LaminarOpticalFlowProvider.h"
#include "XeSSFGPresenter.h"
#include "FSR3FGPresenter.h"
#include "FSR3FGPolicy.h"
#include "FrontendMotionTexture.h"
#ifdef MP_USE_COMPSWAPCHAIN
#include "CompSwapchainPresenter.h"
#else
#include "AdaptivePresenter.h"
#endif
#include <dispatcherqueue.h>
#include <d3dkmthk.h>

namespace Magpie {

// AcquireSync returns WAIT_TIMEOUT / WAIT_ABANDONED as nonnegative values.
// Treat only S_OK as ownership; FAILED(hr) alone is not a valid test here.
static HRESULT AcquirePresentationTextures(
	std::span<IDXGIKeyedMutex* const> mutexes, uint64_t key, DWORD timeout,
	size_t* failedIndex = nullptr) noexcept {
	for (size_t i = 0; i < mutexes.size(); ++i) {
		if (!mutexes[i]) continue;
		const HRESULT hr = mutexes[i]->AcquireSync(key, timeout);
		if (hr != S_OK) {
			if (failedIndex) *failedIndex = i;
			for (size_t j = 0; j < i; ++j) if (mutexes[j]) mutexes[j]->ReleaseSync(key);
			return FAILED(hr) ? hr : HRESULT_FROM_WIN32(static_cast<DWORD>(hr));
		}
	}
	return S_OK;
}

static HRESULT AcquirePassThroughMutex(
	IDXGIKeyedMutex* mutex, uint64_t key, DWORD timeout) noexcept {
	if (!mutex) return E_POINTER;
	const HRESULT hr = mutex->AcquireSync(key, timeout);
	if (hr == S_OK) return S_OK;
	return FAILED(hr) ? hr : HRESULT_FROM_WIN32(static_cast<DWORD>(hr));
}

static HRESULT ReleasePresentationTextures(
	std::span<IDXGIKeyedMutex* const> mutexes, uint64_t key) noexcept {
	HRESULT result = S_OK;
	for (auto mutex : mutexes) {
		if (!mutex) continue;
		const HRESULT hr = mutex->ReleaseSync(key);
		if (FAILED(hr) && SUCCEEDED(result)) result = hr;
	}
	return result;
}

static FrameGuidanceRequirements CollectFrameGuidanceRequirements(
	const std::vector<std::unique_ptr<NativeEffectBackend>>& backends,
	const DLSSFrameGenerator* frameGenerator,
	MotionVectorRequest proxyRequest = {}
) noexcept {
	FrameGuidanceRequirements result;
	for (const auto& backend : backends) {
		if (backend) result.Merge(backend->GetFrameGuidanceRequirements());
	}
	if (frameGenerator) {
		result.Merge(frameGenerator->GetFrameGuidanceRequirements());
	}
	if (proxyRequest.method != OpticalFlowMethod::None) {
		result.zero = true;
		result.Add(proxyRequest);
	}
	return result.Resolved();
}

// 大多数时候会在最后添加 Bicubic 来降采样或升采样，因此缓存在内存中
// Surface declarations and compile flags differ between SDR and HDR sessions.
static EffectDesc bicubicDescs[2];

static EffectDesc& GetBicubicDesc(bool hdrEnabled) noexcept {
	return bicubicDescs[hdrEnabled ? 1 : 0];
}

static bool IsDLSSFrameGenerationEffect(std::string_view name) noexcept {
	return ClassifyFrameGenerationEffect(name) ==
		FrameGenerationEffectKind::DLSS;
}

static bool IsFrayxelFrameGenerationEffect(std::string_view name) noexcept {
	return ClassifyFrameGenerationEffect(name) ==
		FrameGenerationEffectKind::Frayxel;
}

static bool IsXeSSFrameGenerationEffect(std::string_view name) noexcept {
	const FrameGenerationEffectKind kind =
		ClassifyFrameGenerationEffect(name);
	return kind == FrameGenerationEffectKind::XeSSX2 ||
		kind == FrameGenerationEffectKind::XeSSMultiFrame;
}

static bool IsProxyFrameGenerationEffect(std::string_view name) noexcept {
	return IsXeSSFrameGenerationEffect(name) ||
		ClassifyFrameGenerationEffect(name) == FrameGenerationEffectKind::FSR3;
}

static bool IsFrameGenerationEffect(std::string_view name) noexcept {
	return ClassifyFrameGenerationEffect(name) != FrameGenerationEffectKind::None;
}

static HdrFormatRoutes GetHdrRoutesForEffect(
	const EffectOption& effect,
	bool hdrEnabled,
	bool dlssnrAutoHdr = false
) noexcept {
	// Route selection is a HDR-only contract. Keep this guard local so a
	// caller cannot accidentally turn saved HDR parameters into a live route
	// while the profile option is disabled.
	if (!hdrEnabled) {
		return {};
	}
	if (effect.name == "Bicubic") {
		return EffectProtocolC::Bicubic();
	}
	const size_t separator = effect.name.find('\\');
	const std::string_view group = separator == std::string::npos
		? std::string_view(effect.name)
		: std::string_view(effect.name).substr(0, separator);
	if (group == "DLSSNR") {
		return GetGroupBHdrRoutes(group, dlssnrAutoHdr, 1.0f);
	}
	if (group == "DLSS" || group == "FSR" || group == "FSR2" ||
		group == "FSR3" || group == "FSR4" || group == "NIS") {
		return GetGroupBHdrRoutes(group);
	}
	if (group == "RTXVideo") {
		if (effect.name == "RTXVideo\\RTXVideo_HDR") return EffectProtocolC::RTXVideoHdr();
		const int family = RTXVideoFamily(std::string_view(effect.name));
		if (family < 0) return {};
		return family == 1
			? EffectProtocolC::RTXVideoVsr()
			: EffectProtocolC::RTXVideoDenoiser();
	}
	if (effect.name == "NvidiaVFX\\Upscale") return EffectProtocolC::NvidiaVfxUpscale();
	if (effect.name == NVIDIA_VFX_VFG_ID) return EffectProtocolC::FrameGenerationMarker("NvidiaVFX");
	if (group == "DLSSFG" || group == "XeSSFG" || group == "FSR3FG" || group == "FrayxelFG") {
		return EffectProtocolC::FrameGenerationMarker(group);
	}
	if (group == "XeSS") {
		return EffectProtocolC::XeSS();
	}
	if (ClassifyEffectHdrCapability(effect.name) == EffectHdrCapability::NativeHdr) {
		const bool preserveAlpha =
			effect.name == "OKLabImageAdjustment" ||
			effect.name == "MLAA\\MLAA" ||
			effect.name == "Pixel Art\\Pixellate" ||
			effect.name == "Pixel Art\\MMPX" ||
			effect.name == "Pixel Art\\SharpBilinear" ||
			effect.name == "Bilinear" ||
			effect.name == "Nearest" ||
			effect.name == "Lanczos" ||
			effect.name == "Jinc" ||
			effect.name == "FrameRate_Filter" ||
			effect.name == "Utility\\FrameRate_Filter";
		auto route = EffectProtocolC::ConditionalFp16Route(
			effect.name, "linear-scrgb",
			preserveAlpha ? HdrAlphaMode::Preserve : HdrAlphaMode::ForceOpaque);
		route.adapterProfile = HdrAdapterProfile::DirectFP16;
		route.hdrNative = true;
		route.defaultForHdr = true;
		return { route };
	}
	int casFormatOption = 0;
	if (group == "Anime4K" || group == "CAS" || group == "CRT" ||
		group == "CuNNy" || group == "CuNNy2" || group == "Diagnostics" ||
		group == "FSRCNNX" || group == "FXAA" || group == "MLAA") {
		if (const auto it = effect.parameters.find("hdrFormat"); it != effect.parameters.end()) {
			casFormatOption = static_cast<int>(std::lround(it->second));
		}
		return GetGroupAHdrRoutes(group, casFormatOption);
	}
	return EffectProtocolC::GetGroupCHdrRoutes(group);
}

static HdrFrame MakePipelineInputFrame(ID3D11Texture2D* texture, HdrFrameMetadata metadata, bool hdr) noexcept {
	D3D11_TEXTURE2D_DESC desc{};
	texture->GetDesc(&desc);
	metadata.width = desc.Width;
	metadata.height = desc.Height;
	metadata.sourceFormat = desc.Format;
	metadata.valid = true;
	metadata.stage = HdrFrameStage::CanonicalInput;
	if (!metadata.color.IsValid()) {
		metadata.color.primaries = HdrColorPrimaries::Rec709;
		metadata.color.transfer = hdr ? HdrTransferFunction::Linear : HdrTransferFunction::SRGB;
		metadata.color.range = hdr ? HdrColorRange::SceneLinear : HdrColorRange::Full;
		metadata.color.dxgiColorSpace = hdr ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		metadata.color.isInferred = true;
	}
	return { texture, std::move(metadata), desc.Format };
}

static void ConfigureHdrBackendProtocol(
	std::string_view effectName,
	NativeEffectBackend& backend,
	const HdrFrameMetadata& metadata,
	bool hdrEnabled
) noexcept {
	if (!hdrEnabled || !metadata.IsValid()) return;
	// Capture normalization has already applied source pre-exposure into the
	// canonical FP16 surface. Native SR backends therefore consume linear HDR
	// values with a neutral exposure contract for this frame.
	const FsrHdrProtocol protocol{
		.hdrColorInput = true,
		.transfer = GroupBTransfer::Linear,
		.preExposure = 1.0f,
		.exposure = 1.0f,
		.depthInverted = true,
		.depthInfinite = true,
		.useReactiveMask = true,
		.useTransparencyMask = true,
	};
	if (effectName == "DLSS\\DLSS_SR" ||
		effectName == "DLSS\\DLSS_ZeroMV" ||
		effectName == "DLSS\\DLSS_ZeroMV_Jitter" ||
		effectName == "DLSS\\DLSS_OpticalFlow") {
		static_cast<DLSSSRUpscaler&>(backend).SetDlssHdrProtocol(protocol);
	} else if (effectName == "FSR2\\FSR2_SR") {
		static_cast<FSR2Upscaler&>(backend).SetFsrHdrProtocol(protocol);
	} else if (effectName == "FSR3\\FSR3_SR" || effectName == "FSR4\\FSR4_SR") {
		static_cast<FSR3Upscaler&>(backend).SetFsrHdrProtocol(protocol);
	}
}

static MotionVectorRequest GetMotionVectorRequest(
	const FrameGuidanceRequirements& requirements
) noexcept {
	return requirements.FirstMotion();
}

static int ReadIntegralEffectParameter(
	const EffectOption& effect,
	std::string_view parameterName,
	int minimum,
	int maximum,
	int fallback
) noexcept {
	const auto it = effect.parameters.find(std::string(parameterName));
	if (it == effect.parameters.end()) {
		return fallback;
	}

	const float rawValue = it->second;
	if (std::isfinite(rawValue)) {
		const float rounded = std::round(rawValue);
		if (rawValue == rounded && rounded >= minimum && rounded <= maximum) {
			return static_cast<int>(rounded);
		}
	}

	Logger::Get().Warn(fmt::format(
		"Invalid effect parameter: effect='{}', parameter='{}', value={}, "
		"fallback={}",
		effect.name, parameterName, rawValue, fallback));
	return fallback;
}

static double GetDisplayRefreshRate(HWND window) noexcept {
	MONITORINFOEXW monitorInfo{};
	monitorInfo.cbSize = sizeof(monitorInfo);
	const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
	if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) return 0.0;
	DEVMODEW mode{};
	mode.dmSize = sizeof(mode);
	if (!EnumDisplaySettingsW(
		monitorInfo.szDevice, ENUM_CURRENT_SETTINGS, &mode) ||
		mode.dmDisplayFrequency <= 1) return 0.0;
	return static_cast<double>(mode.dmDisplayFrequency);
}

Renderer::Renderer() noexcept :
	_sessionLifetime(std::make_shared<ScalingSessionLifetime>(ScalingWindow::RunId())) {
	_dlssNrRunId = ScalingWindow::RunId();
	const auto& options = ScalingWindow::Get().Options();
	std::vector<bool> enabled;
	for (const auto& effect : options.effects) enabled.push_back(effect.name == "DLSSNR\\DLSSNR_AI_Filter");
	_dlssNrSession = options.dlssNrSession;
	_dlssNrStatusChanged = options.dlssNrStatusChanged;
	_dlssNrSession->Begin(_dlssNrRunId, enabled);
	_dlssNrStatuses = options.dlssNrSession->Read().effects;
	if (options.dlssNrStatusChanged) options.dlssNrStatusChanged(_dlssNrRunId, UINT32_MAX, {});
}

void Renderer::BeginShutdown() noexcept {
	_sessionLifetime->RequestStop();
	if (_dlssNrSession->End(_dlssNrRunId) && _dlssNrStatusChanged)
		_dlssNrStatusChanged(_dlssNrRunId, UINT32_MAX, {});
	{
		std::scoped_lock lock(_effectParameterMailboxMutex);
		_effectParameterMailbox.clear();
	}
	if (_sceneScreenshotRequest && _sceneScreenshotRequest->state.load() == SceneScreenshotState::Pending)
		_FailScreenshotRequest(_sceneScreenshotRequest, "Scaling session stopped before screenshot presentation", ERROR_CANCELLED);
	// The backend can be waiting for a synchronous DLSSFG presentation while
	// the frontend thread is destroying this Renderer. Stop issuing new
	// synchronous sends before waiting for the backend thread to exit.
	_is3DInteractiveOverlay.store(false, std::memory_order_release);
	_hMouseHook.reset();
	_overlayDrawer.SetVirtualCursor(std::nullopt);
	_synchronousFramePresentationEnabled.store(false, std::memory_order_release);
	if (_frameSyncConsumedEvent) SetEvent(_frameSyncConsumedEvent.get());
	if (_presenter) _presenter->BeginShutdown();
}

bool Renderer::CanFinishShutdown() noexcept {
	if (_backendThread.joinable()) {
		if (!_deferBackendRetirement.load(std::memory_order_acquire)) _reflex.Stop();
		const HANDLE thread = _backendThread.native_handle();
		while (!_PollBackendShutdown()) {
			// Preserve synchronous replacement normally, but a fence may fail after
			// stop begins. Its owning thread must be retained without blocking the pump.
			if (_deferBackendRetirement.load(std::memory_order_acquire)) return false;
			wil::handle_wait(thread, 10);
		}
	}
	if (_presenter) _presenter->StopWorker();
	return true;
}

bool Renderer::_PollBackendShutdown() noexcept {
	if (!_backendThread.joinable()) return true;
	const HANDLE thread = _backendThread.native_handle();
	if (wil::handle_wait(thread, 0)) return true;
	if (!_backendQuitPosted) {
		// A startup cancelled before the message queue exists can be retried by the owner.
		_backendQuitPosted = PostThreadMessage(GetThreadId(thread), WM_QUIT, 0, 0) != FALSE;
	}
	return false;
}

Renderer::~Renderer() noexcept {
	BeginShutdown();
	// ScalingWindow retains us until the old output has completed destruction.
	// Stop takes a configuration lock and calls the driver, so it is deliberately
	// excluded from the pure cancellation entry used inside window callbacks.
	_reflex.Stop();

	_hKeyboardHook.reset();

	if (_backendThread.joinable()) {
		const HANDLE hThread = _backendThread.native_handle();

		while (!_PollBackendShutdown()) wil::handle_wait(hThread, 1);

		Logger::Get().Info(fmt::format("Backend join enter: run={} thread={}", ScalingWindow::RunId(), GetThreadId(hThread)));
		const auto joinStarted = GetTickCount64();
		_backendThread.join();
		Logger::Get().Info(fmt::format("Backend join exit: run={} elapsedMs={}", ScalingWindow::RunId(), GetTickCount64() - joinStarted));
	}
	// An initialization failure before a worker exists can still own consumers.
	// Normally the backend scope already released them on their creating thread.
	if (!_ReleaseNgxConsumers()) Logger::Get().Warn("Renderer fallback consumer cleanup completed after a failed drain");
	if (_presenter) _presenter->StopWorker();
	if (_savedGpuPriorityClass.has_value()) {
		D3DKMTSetProcessSchedulingPriorityClass(
			GetCurrentProcess(),
			static_cast<D3DKMT_SCHEDULINGPRIORITYCLASS>(*_savedGpuPriorityClass));
	}
	if (_frameTraceStarted) FrameTrace::Stop();
}

bool Renderer::_WaitForBackendTextures(DWORD timeout, const char* operation) noexcept {
	const HANDLE handles[]{ _backendTexturesReadyEvent.get(), _backendThread.native_handle() };
	const DWORD result = WaitForMultipleObjects(static_cast<DWORD>(std::size(handles)), handles, FALSE, timeout);
	if (result == WAIT_OBJECT_0) return true;
	const DWORD waitError = result == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
	const DWORD error = result == WAIT_TIMEOUT ? ERROR_TIMEOUT : waitError ? waitError : ERROR_OPERATION_ABORTED;
	_backendHandshakeFailure.Record(operation, error);
	Logger::Get().ComError(operation, HRESULT_FROM_WIN32(error));
	_deferBackendRetirement.store(true, std::memory_order_release);
	_sessionLifetime->RequestStop();
	return false;
}

void Renderer::_NotifyBackendTexturesReady(bool succeeded) noexcept {
	_backendTexturesReady.store(succeeded, std::memory_order_release);
	SetEvent(_backendTexturesReadyEvent.get());
}

static DXGI_ADAPTER_DESC1 LogAdapter(IDXGIAdapter4* adapter) noexcept {
	DXGI_ADAPTER_DESC1 desc;
	if (FAILED(adapter->GetDesc1(&desc))) {
		desc = {};
	}

	Logger::Get().Info(fmt::format("当前图形适配器: \n\tVendorId: {:#x}\n\tDeviceId: {:#x}\n\tDescription: {}",
		desc.VendorId, desc.DeviceId, StrHelper::UTF16ToUTF8(desc.Description)));
	return desc;
}

void Renderer::_SyncGpuTelemetryState() noexcept {
	const bool active = _hasDlssNrAdaptive || _overlayDrawer.NeedsGpuTelemetry();
	_gpuTelemetry.SetPollInterval(_hasDlssNrAdaptive
		? std::chrono::milliseconds(150)
		: std::chrono::milliseconds(500));
	_gpuTelemetry.SetActive(active);
}

void Renderer::_SyncBackendProfilingState() noexcept {
	const bool profiling = _effectsProfiler.IsProfiling();
	if (_nvidiaVfxFrameGenerator) {
		_nvidiaVfxFrameGenerator->SetProfilerEnabled(profiling);
	}
	if (_dlssFrameGenerator) {
		_dlssFrameGenerator->SetProfilerEnabled(profiling);
	}
	if (_frayxelFrameGenerator) {
		_frayxelFrameGenerator->SetProfilerEnabled(profiling);
	}
	_frameGuidanceService.SetTimingEnabled(profiling);
}

void Renderer::_UpdateCaptureJitterRatio(int64_t timestamp100ns) noexcept {
	if (timestamp100ns <= 0) return;
	if (_lastJitterCaptureTimestamp100ns > 0 && timestamp100ns > _lastJitterCaptureTimestamp100ns) {
		const double deltaMs = static_cast<double>(timestamp100ns - _lastJitterCaptureTimestamp100ns) / 10000.0;
		if (deltaMs >= 0.5 && deltaMs <= 250.0) {
			_captureIntervalRingMs[_captureIntervalRingPos] = deltaMs;
			_captureIntervalRingPos = (_captureIntervalRingPos + 1) % _captureIntervalRingMs.size();
			_captureIntervalRingCount = std::min(_captureIntervalRingCount + 1, _captureIntervalRingMs.size());
			if (_captureIntervalRingCount >= 4) {
				auto sorted = _captureIntervalRingMs;
				std::sort(sorted.begin(), sorted.begin() + _captureIntervalRingCount);
				const double p50 = sorted[_captureIntervalRingCount / 2];
				const double p95 = sorted[(_captureIntervalRingCount - 1) * 95 / 100];
				_captureIntervalJitterRatio = p50 > 0.5 ? (p95 / p50) : 1.0;
			}
		}
	}
	_lastJitterCaptureTimestamp100ns = timestamp100ns;
}

void Renderer::_EnsureGpuPriority(bool force) noexcept {
	const auto now = std::chrono::steady_clock::now();
	if (!force && now < _nextGpuPriorityCheck) return;
	_nextGpuPriorityCheck = now + std::chrono::milliseconds(100);

	D3DKMT_SCHEDULINGPRIORITYCLASS desired = D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH;
	if (_desiredGpuPriority == GpuPriorityMode::Normal) {
		desired = D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL;
	} else if (_desiredGpuPriority == GpuPriorityMode::Realtime && !_gpuPriorityRealtimeDenied) {
		desired = D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME;
	}
	auto priorityName = [](D3DKMT_SCHEDULINGPRIORITYCLASS value) noexcept -> const char* {
		switch (value) {
		case D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL: return "NORMAL";
		case D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH: return "HIGH";
		case D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME: return "REALTIME";
		default: return "UNKNOWN";
		}
	};
	D3DKMT_SCHEDULINGPRIORITYCLASS actual{};
	NTSTATUS status = D3DKMTGetProcessSchedulingPriorityClass(GetCurrentProcess(), &actual);
	if (status == STATUS_SUCCESS && actual == desired) {
		if (!_gpuPriorityVerified) {
			Logger::Get().Info(fmt::format("GPU process priority verified: {}", priorityName(desired)));
		}
		_gpuPriorityVerified = true;
		_gpuPriorityFailureLogged = false;
		return;
	}
	if (!_savedGpuPriorityClass && status == STATUS_SUCCESS) {
		_savedGpuPriorityClass = static_cast<int>(actual);
	}
	const int previous = status == STATUS_SUCCESS ? static_cast<int>(actual) : -1;
	D3DKMT_SCHEDULINGPRIORITYCLASS target = desired;
	status = D3DKMTSetProcessSchedulingPriorityClass(GetCurrentProcess(), target);
	if (target == D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME &&
		(status == static_cast<NTSTATUS>(0xC0000061) || status == static_cast<NTSTATUS>(0xC0000022))) {
		_gpuPriorityRealtimeDenied = true;
		Logger::Get().Warn(fmt::format(
			"REALTIME GPU process priority denied (status=0x{:08x}); falling back to HIGH",
			static_cast<uint32_t>(status)));
		target = D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH;
		status = D3DKMTSetProcessSchedulingPriorityClass(GetCurrentProcess(), target);
	}
	if (status == STATUS_SUCCESS) {
		status = D3DKMTGetProcessSchedulingPriorityClass(GetCurrentProcess(), &actual);
		if (status == STATUS_SUCCESS && actual == target) {
			Logger::Get().Info(fmt::format(
				"GPU process priority restored: previous={} actual={}", previous, priorityName(target)));
			_gpuPriorityVerified = true;
			_gpuPriorityFailureLogged = false;
			return;
		}
	}
	_gpuPriorityVerified = false;
	if (!_gpuPriorityFailureLogged) {
		_gpuPriorityFailureLogged = true;
		if (status != STATUS_SUCCESS) {
			Logger::Get().NTError("Ensure GPU process priority failed; will retry", status);
		} else {
			Logger::Get().Error(fmt::format(
				"GPU priority verification failed: expected={} actual={}; will retry",
				priorityName(target), static_cast<int>(actual)));
		}
	}
}

ScalingError Renderer::Initialize(HWND hwndAttach, OverlayOptions& overlayOptions) noexcept {
	_frameTraceStarted = FrameTrace::Start();
	_proxyMotionRequest = {};
	_isXeSSFrameGenerationActive = false;
	_xessFrameGenerationKind = FrameGenerationEffectKind::None;
	_isFSR3FrameGenerationActive = false;
	_presenterFailureReported = false;
	_hasHeavyGpuWorkload = false;
	_hasDlssNrAdaptive = false;
	_hasNvidiaVfxBackend = false;
	for (const EffectOption& effect : ScalingWindow::Get().Options().effects) {
		if (effect.name == NVIDIA_VFX_VSR_ID ||
			effect.name == NVIDIA_VFX_UPSCALE_ID ||
			effect.name == NVIDIA_VFX_TRUE_HDR_ID ||
			effect.name == NVIDIA_VFX_VFG_ID) {
			_hasNvidiaVfxBackend = true;
		}
		if (effect.name == "DLSSNR\\DLSSNR_AI_Filter") {
			_hasHeavyGpuWorkload = true;
			const auto it = effect.parameters.find("resolutionControl");
			if (it == effect.parameters.end() || it->second == 0.0f) {
				_hasDlssNrAdaptive = true;
			}
		} else if (effect.name.starts_with("DLSS\\") ||
			effect.name.starts_with("NvidiaVFX\\") ||
			effect.name.starts_with("RTXVideo\\") ||
			effect.name.starts_with("DLSSFG\\") ||
			effect.name.starts_with("XeSSFG\\") ||
			effect.name.starts_with("FSR3FG\\") ||
			effect.name.starts_with("FrayxelFG\\") ||
			effect.name.starts_with("FSR2\\") ||
			effect.name.starts_with("FSR3\\") ||
			effect.name.starts_with("FSR4\\") ||
			effect.name.starts_with("XeSS\\")) {
			_hasHeavyGpuWorkload = true;
		}
	}

	const std::vector<EffectOption>& effects =
		ScalingWindow::Get().Options().effects;
	const FrameGenerationChainValidation frameGeneration =
		ValidateFrameGenerationChain(effects);
	if (frameGeneration.HasConflict()) {
		Logger::Get().Error(fmt::format(
			"Renderer rejected {} frame-generation effects in one chain",
			frameGeneration.count));
		return ScalingError::ConflictingFrameGenerationEffects;
	}

	_hasFrameGeneration = frameGeneration.HasFrameGeneration();
	{
		const ScalingOptions& initOptions = ScalingWindow::Get().Options();
		_liveFrontEdgeSyncFrameRate.store(initOptions.frontEdgeSyncFrameRate, std::memory_order_release);
		_liveNominalContentRate.store(
			initOptions.frameRefresh.contentMode == ContentFrameRateMode::Auto
				? 0.0f : initOptions.frameRefresh.contentRate,
			std::memory_order_release);
		_liveUserMaxFrameRate.store(initOptions.maxFrameRate.value_or(0.0f), std::memory_order_release);
		_liveTargetFrameQueue.store(initOptions.targetFrameQueue, std::memory_order_release);
		_hasD3D12Queues = false;
	}
	SetConfiguredD3D12QueuePolicy(ScalingWindow::Get().Options().gpuPriority, _hasFrameGeneration, true);
	_isFSR3FrameGenerationActive = frameGeneration.first == FrameGenerationEffectKind::FSR3;
	_isFrayxelAdaptiveActive = false;
	_configuredFrameGenerationMultiplier = 1;
	_frameSyncUsesSharedSlot = !IsSoftwareFrameGenerationEffectKind(frameGeneration.first);
	std::optional<XeSSFGVariant> xessVariant;
	uint32_t xessFrameGenerationMultiplier = 2;
	for (const EffectOption& effect : effects) {
		const FrameGenerationEffectKind kind =
			ClassifyFrameGenerationEffect(effect.name);
		if (kind != FrameGenerationEffectKind::None) {
			if (kind == FrameGenerationEffectKind::Frayxel) {
				const auto mode = NormalizeFrayxelGenerationMode(
					ReadIntegralEffectParameter(effect, "generationMode", 0, 1, 0));
				_isFrayxelAdaptiveActive = mode == FrayxelGenerationMode::Adaptive;
				// In Adaptive mode, Auto content rate must not be divided by a fixed multiplier.
				_configuredFrameGenerationMultiplier = _isFrayxelAdaptiveActive ? 1u
					: NormalizeFrayxelMultiplier(
						ReadIntegralEffectParameter(effect, "multiplier", 2, 4, 2));
			} else {
				_configuredFrameGenerationMultiplier = (kind == FrameGenerationEffectKind::XeSSX2 || kind == FrameGenerationEffectKind::FSR3) ? 2u :
					static_cast<uint32_t>(ReadIntegralEffectParameter(effect, "multiplier", 2,
						kind == FrameGenerationEffectKind::NvidiaVfx ? 8 : 4,
						2));
			}
		}
		if (kind != FrameGenerationEffectKind::XeSSX2 &&
			kind != FrameGenerationEffectKind::XeSSMultiFrame && kind != FrameGenerationEffectKind::FSR3) {
			continue;
		}

		if (kind != FrameGenerationEffectKind::FSR3) {
			xessVariant = kind == FrameGenerationEffectKind::XeSSX2 ?
				XeSSFGVariant::X2 : XeSSFGVariant::MultiFrame;
			_xessFrameGenerationKind = kind;
			xessFrameGenerationMultiplier = *xessVariant == XeSSFGVariant::X2 ? 2u :
				static_cast<uint32_t>(ReadIntegralEffectParameter(
					effect, "multiplier", 2, 4, 2));
		}
		const int defaultFlowMethod = kind == FrameGenerationEffectKind::FSR3 ? 1 : 0;
		const int method = ReadIntegralEffectParameter(
			effect, "opticalFlowMethod", defaultFlowMethod, 4, defaultFlowMethod);
		if (method == static_cast<int>(OpticalFlowMethod::Amd)) {
			const int quality = ReadIntegralEffectParameter(
				effect, "amdOpticalFlowMode", 0, AMD_OPTICAL_FLOW_MAX_QUALITY, 1);
			_proxyMotionRequest = MotionVectorRequest::Amd(
				static_cast<AmdOpticalFlowMode>(quality));
		} else if (method == static_cast<int>(OpticalFlowMethod::Nvidia)) {
			const int quality = ReadIntegralEffectParameter(
				effect, "nvidiaOpticalFlowQuality", 1, NVIDIA_OPTICAL_FLOW_MAX_QUALITY, 2);
			_proxyMotionRequest = MotionVectorRequest::Nvidia(
				static_cast<NvidiaOpticalFlowQuality>(quality));
		} else if (method == static_cast<int>(OpticalFlowMethod::LaminarDis) ||
			method == static_cast<int>(OpticalFlowMethod::LaminarCpmLk)) {
			const int quality = ReadIntegralEffectParameter(
				effect, "laminarOpticalFlowQuality", 0, LAMINAR_OPTICAL_FLOW_MAX_QUALITY,
				static_cast<int>(LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY));
			_proxyMotionRequest = method == static_cast<int>(OpticalFlowMethod::LaminarDis)
				? MotionVectorRequest::LaminarDis(static_cast<LaminarOpticalFlowQuality>(quality))
				: MotionVectorRequest::LaminarCpmLk(static_cast<LaminarOpticalFlowQuality>(quality));
		}
	}
	_isXeSSFrameGenerationActive = xessVariant.has_value();
	if (_isFSR3FrameGenerationActive) {
		const auto incompatible = std::ranges::find_if(effects, [](const auto& effect) {
			return !SupportsFSR3FGExternalMotion(effect.name);
		});
		if (incompatible != effects.end()) {
			_backendInitContext = incompatible->name;
			Logger::Get().Error("FSR3 FG incompatible rectangular effect chain: " + _backendInitContext);
			return ScalingError::FSR3FGEffectChainUnsupported;
		}
	}


	Logger::DiagnosticCapture frontendDiagnostic;
	NvidiaForegroundCompatibility::Phase(ForegroundQueryPhase::Device);
	if (!_frontendResources.Initialize(true)) {
		Logger::Get().Error("初始化前端资源失败");
		_backendInitContext = "Create output device\n" + frontendDiagnostic.Details();
		_backendInitSystemError = frontendDiagnostic.SystemError();
		return ScalingError::GraphicsDeviceInitFailed;
	}

	const DXGI_ADAPTER_DESC1 adapterDesc =
		LogAdapter(_frontendResources.GetGraphicsAdapter());
	ForegroundPresentationPath presentationPath = _isFSR3FrameGenerationActive ? ForegroundPresentationPath::FSR3Proxy : xessVariant ? ForegroundPresentationPath::XeSSProxy :
		IsSoftwareFrameGenerationEffectKind(frameGeneration.first) ? ForegroundPresentationPath::DLSSFrontendDXGI :
		ForegroundPresentationPath::OrdinaryDXGI;
	if (!_HasProxyFrameGenerator() && ScalingWindow::Get().Options().IsDirectFlipDisabled())
		presentationPath = ForegroundPresentationPath::Composition;
#ifdef MP_USE_COMPSWAPCHAIN
	if (!_HasProxyFrameGenerator()) presentationPath = ForegroundPresentationPath::Composition;
#endif
	NvidiaForegroundCompatibility::DeviceInitialized(adapterDesc.VendorId, adapterDesc.AdapterLuid.LowPart,
		adapterDesc.AdapterLuid.HighPart, presentationPath, _configuredFrameGenerationMultiplier);
	NvidiaForegroundCompatibility::Phase(ForegroundQueryPhase::SwapChain);

	const ScalingOptions& startupOptions = ScalingWindow::Get().Options();
	_startupSessionId = startupOptions.startupSessionId;
	_reportStartupProgress = startupOptions.reportStartupProgress;
	_startupProgressDone.store(false, std::memory_order_release);

	_desiredGpuPriority = startupOptions.gpuPriority;
	_gpuPriorityRealtimeDenied = false;
	_gpuPriorityVerified = false;
	_gpuPriorityFailureLogged = false;
	if (_desiredGpuPriority == GpuPriorityMode::Realtime &&
		!Win32Helper::EnableIncreaseBasePriorityPrivilege()) {
		_gpuPriorityRealtimeDenied = true;
		Logger::Get().Warn("SeIncreaseBasePriorityPrivilege unavailable; GPU process priority will fall back to HIGH");
	}
	_EnsureGpuPriority(true);
	_UpdateOverlayRefreshRate();

	if (_isFSR3FrameGenerationActive) {
		_ReportStartupProgress(StartupStage::FSR3FG);
		auto fsrPresenter = std::make_unique<FSR3FGPresenter>();
		if (!fsrPresenter->Initialize(hwndAttach, _frontendResources)) {
			_backendInitContext = "FSR 3 frame generation\n" + frontendDiagnostic.Details();
			_backendInitSystemError = frontendDiagnostic.SystemError();
			return ScalingError::PresentationInitFailed;
		}
		_presenter = std::move(fsrPresenter);
	} else if (xessVariant) {
		_ReportStartupProgress(StartupStage::XeSSFG);
		Logger::Get().Info(fmt::format(
			"XeSSFG request: variant={}, requestedMultiplier={}x, "
			"adapterVendor={:#x}, adapterDevice={:#x}, opticalFlowMethod={}, "
			"opticalFlowQuality={}",
			*xessVariant == XeSSFGVariant::X2 ? "x2" : "MFG",
			xessFrameGenerationMultiplier, adapterDesc.VendorId,
			adapterDesc.DeviceId, static_cast<uint32_t>(_proxyMotionRequest.method),
			static_cast<uint32_t>(_proxyMotionRequest.quality)));
		// Both providers supply the same current-to-previous pixel-space motion
		// contract. Provider/quality capabilities are checked by Frame Guidance;
		// the number of interpolated frames does not change the input contract.

		auto xessPresenter = std::make_unique<XeSSFGPresenter>(
			*xessVariant,
			xessFrameGenerationMultiplier,
			_proxyMotionRequest.method != OpticalFlowMethod::None);
		if (!xessPresenter->Initialize(hwndAttach, _frontendResources)) {
			Logger::Get().Error("初始化 XeSSFGPresenter 失败");
			_backendInitContext = xessPresenter->InitializationContext().empty()
				? "XeSS frame generation\n" + frontendDiagnostic.Details()
				: xessPresenter->InitializationContext() + "\n" + frontendDiagnostic.Details();
			_backendInitSystemError = frontendDiagnostic.SystemError();
			return xessPresenter->InitializationError();
		}
		_presenter = std::move(xessPresenter);
	} else {
#ifdef MP_USE_COMPSWAPCHAIN
	_presenter = std::make_unique<CompSwapchainPresenter>();
	if (!_presenter->Initialize(hwndAttach, _frontendResources)) {
		Logger::Get().Error("初始化 CompSwapchainPresenter 失败");
#else
	_presenter = std::make_unique<AdaptivePresenter>();
	if (!_presenter->Initialize(hwndAttach, _frontendResources)) {
		Logger::Get().Error("初始化 AdaptivePresenter 失败");
#endif
		return ScalingError::PresentationInitFailed;
	}
	}
	_presenterAllowsTearing.store(_presenter && _presenter->IsVRREligible(), std::memory_order_release);

	const auto& pacingOptions = ScalingWindow::Get().Options();
	const bool ordinaryReflex = !frameGeneration.HasFrameGeneration() &&
		pacingOptions.isFrontEdgeSyncEnabled && pacingOptions.frameSyncMode == FrameSyncMode::Reflex &&
		!pacingOptions.IsBenchmarkMode();
	if ((frameGeneration.first == FrameGenerationEffectKind::DLSS || ordinaryReflex) &&
		_presenter->UsesFrameLatencyWaitableObject()) {
		_reflex.Initialize(CreateNvReflexDriver(_frontendResources.GetD3DDevice()));
		_presenter->SetReflexController(&_reflex);
	} else if (frameGeneration.first == FrameGenerationEffectKind::DLSS) {
		Logger::Get().Info("DLSSFG Reflex: DXGI presentation required; enable DirectFlip to use Reflex");
	}
	bool frontEdgeSupported = true;
#ifdef MP_USE_COMPSWAPCHAIN
	frontEdgeSupported = false;
#else
	frontEdgeSupported = !pacingOptions.IsDirectFlipDisabled();
#endif
	_frameSyncBackend = ResolveFrameSyncBackend(
		{ pacingOptions.isFrontEdgeSyncEnabled, pacingOptions.frontEdgeSyncFrameRate, pacingOptions.frameSyncMode },
		frameGeneration.first == FrameGenerationEffectKind::DLSS ||
			frameGeneration.first == FrameGenerationEffectKind::Frayxel,
		_isXeSSFrameGenerationActive,
		frontEdgeSupported, pacingOptions.IsBenchmarkMode(), _isFSR3FrameGenerationActive);
	_frameSyncEnabled = _frameSyncBackend != FrameSyncBackend::None;
	if (_frameSyncBackend == FrameSyncBackend::XeLL) {
		_frameSyncUsesSharedSlot = false;
	}
	_frameSyncCaptureAheadEnabled = _frameSyncBackend == FrameSyncBackend::FrontEdge &&
		!frameGeneration.HasFrameGeneration() && _presenter->SupportsDeferredPresent() &&
		std::ranges::any_of(effects, [](const auto& effect) {
			return effect.name == "DLSSNR\\DLSSNR_AI_Filter";
		});
	if (_frameSyncEnabled || IsSoftwareFrameGenerationEffectKind(frameGeneration.first) ||
		_HasProxyFrameGenerator() || _hasHeavyGpuWorkload) {
		_frameSyncConsumedEvent.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		if (!_frameSyncConsumedEvent) {
			Logger::Get().Win32Error("Create frame pacing event failed");
			return ScalingError::PresentationInitFailed;
		}
	}
	Logger::Get().Info(fmt::format("Frame sync: enabled={} requestedMode={} backend={} targetBaseFPS={} captureAhead={}",
		pacingOptions.isFrontEdgeSyncEnabled, static_cast<int>(pacingOptions.frameSyncMode),
		static_cast<int>(ActiveFrameSyncBackend()), pacingOptions.frontEdgeSyncFrameRate,
		_frameSyncCaptureAheadEnabled));
	Logger::Get().Info(fmt::format(
		"WGC VRR stable refresh: enabled={} cadence=phase-corrected gapPeriods=2 idleTimeoutMs=250",
		_UsesVrrCaptureRefresh()));
	if (!_backendTexturesReadyEvent.try_create(wil::EventOptions::ManualReset, nullptr)) {
		_backendHandshakeFailure.Record("Create backend texture readiness event", GetLastError());
		Logger::Get().Win32Error("Create backend texture readiness event failed");
		return ScalingError::ScalingFailedGeneral;
	}
	if (!_frontendContentReadyEvent.try_create(wil::EventOptions::None, nullptr)) {
		Logger::Get().Win32Error("Create frontend content readiness event failed");
		return ScalingError::ScalingFailedGeneral;
	}
	_backendThread = std::thread(&Renderer::_BackendThreadProc, this);

	// Cold startup can include shader compilation and SDK initialization.
	if (!_WaitForBackendTextures(60000, "Wait for backend initialization")) return ScalingError::ScalingFailedGeneral;
	if (!_backendTexturesReady.load(std::memory_order_acquire)) {
		Logger::Get().Error("后端初始化失败");
		if (NgxRuntimeGuard::IsFaulted()) return ScalingError::NgxRestartRequired;
		// 一般的错误不会设置 _backendInitError
		return _backendInitError == ScalingError::NoError ? ScalingError::ScalingFailedGeneral : _backendInitError;
	}
	_hasD3D12Queues = HasSessionCreatedD3D12Queue();

	// The backend publishes this immutable configuration with the initialization handle.
	auto sharedMotionConsumers = _motionConsumers;
	if (sharedMotionConsumers.size() > 1 && std::ranges::any_of(sharedMotionConsumers, [&](const auto& consumer) {
		return consumer.second != sharedMotionConsumers.front().second;
	})) {
		const auto& window = ScalingWindow::Get();
		FrameGuidanceRequirements requested;
		std::wstring names;
		for (const auto& [name, request] : sharedMotionConsumers) {
			requested.Add(request);
			if (!names.empty()) names += L", ";
			names += StrHelper::UTF8ToUTF16(name);
		}
		const auto selected = requested.PreferredMotion();
		std::wstring method;
		{
			std::wstring_view methodKey = L"Motion_Method_Amd";
			std::wstring qualityKey;
			switch (selected.method) {
			case OpticalFlowMethod::Nvidia:
				methodKey = L"Motion_Method_Nvidia";
				qualityKey = fmt::format(L"Motion_Nvidia_{}", selected.quality);
				break;
			case OpticalFlowMethod::LaminarDis:
				methodKey = L"Motion_Method_LaminarDis";
				qualityKey = fmt::format(L"Motion_Laminar_{}", selected.quality);
				break;
			case OpticalFlowMethod::LaminarCpmLk:
				methodKey = L"Motion_Method_LaminarCpmLk";
				qualityKey = fmt::format(L"Motion_Laminar_{}", selected.quality);
				break;
			case OpticalFlowMethod::Amd:
			default:
				methodKey = L"Motion_Method_Amd";
				qualityKey = fmt::format(L"Motion_Amd_{}", selected.quality);
				break;
			}
			const auto methodName = window.GetLocalizedString(methodKey);
			method = fmt::format(L"{} / {}", std::wstring_view(methodName),
				std::wstring_view(window.GetLocalizedString(qualityKey)));
		}
		_motionConfigurationNotice = fmt::format(
			fmt::runtime(std::wstring_view(window.GetLocalizedString(L"Message_MixedOpticalFlow"))), names, method);
	}

	if (!_OpenFrontendSharedTextures()) {
		return ScalingError::SharedTextureOpenFailed;
	}

	_hasFrameGeneration = _HasSoftwareFrameGenerator() || _HasProxyFrameGenerator();

	_UpdateDestRect();

	Logger::Get().Info(fmt::format("目标矩形: {},{},{},{} ({}x{})",
		_destRect.left, _destRect.top, _destRect.right, _destRect.bottom,
		_destRect.right - _destRect.left, _destRect.bottom - _destRect.top));

	const auto& scaling = ScalingWindow::Get();
	if (!scaling.IsMonitorCapture()) {
		if (!_cursorDrawer.Initialize(_frontendResources)) {
			Logger::Get().Error("Initialize CursorDrawer failed");
			return ScalingError::OverlayInitFailed;
		}
		_cursorDrawer.SetDisplayRate(_presentationRefreshRate.load(std::memory_order_acquire));
		const bool independentOverlay = _presenter && _presenter->HasIndependentOverlay();
		_cursorDrawer.SetIndependentOverlay(independentOverlay);
	} else {
		_cursorDrawer.Disable();
	}
	_gpuTelemetry.Initialize(_frontendResources.GetGraphicsAdapter());
	_overlayDrawer.SetGpuTelemetryMonitor(&_gpuTelemetry, [this] { _SyncGpuTelemetryState(); });
	if (!_overlayDrawer.Initialize(_frontendResources, overlayOptions)) {
		Logger::Get().Error("初始化 OverlayDrawer 失败");
		return ScalingError::OverlayInitFailed;
	}
	_SyncGpuTelemetryState();

	_ResetDLSSFGSlotEvents();
	_presentationClock.Reset();
	_synchronousFramePresentationEnabled.store(true, std::memory_order_release);

	const ScalingOptions& options = scaling.Options();
	if (scaling.IsMonitorCapture()) {
		_overlayDrawer.ToolbarState(options.fullscreenInitialToolbarState);
	} else if (!options.Is3DGameMode()) {
		_overlayDrawer.ToolbarState(options.IsWindowedMode() ?
			options.windowedInitialToolbarState : options.fullscreenInitialToolbarState);
	}

	_hKeyboardHook.reset(SetWindowsHookEx(WH_KEYBOARD_LL, _LowLevelKeyboardHook, NULL, 0));
	if (!_hKeyboardHook) {
		Logger::Get().Win32Warn("SetWindowsHookEx 失败");
	}

	_ReportStartupProgress(StartupStage::FirstFrameWarmup);
	return ScalingError::NoError;
}

void Renderer::_ReportStartupProgress(StartupStage stage, uint32_t step, uint32_t total) const noexcept {
	if (!_reportStartupProgress || _startupProgressDone.load(std::memory_order_acquire) ||
		(_sessionLifetime && _sessionLifetime->IsStopping())) {
		return;
	}
	_reportStartupProgress(StartupProgressEvent{
		_startupSessionId, stage, step, total, true });
}

void Renderer::OnCursorVisibilityChanged(bool isVisible, bool onDestory) {
	_backendThreadDispatcher.TryEnqueue([this, isVisible, onDestory]() {
		if (_frameSource && (onDestory || !_sessionLifetime->IsStopping())) {
			_frameSource->OnCursorVisibilityChanged(isVisible, onDestory);
			// Apply capture continuity resets on the first valid frame, not on a
			// forced redraw while a restarted session is still waiting for content.
		}
	});
}

void Renderer::OnSourceFocusChanged() noexcept {
	const bool sourceForeground = ScalingWindow::Get().IsSourceForeground();
	if (Is3DInteractiveOverlay() && !sourceForeground) {
		Set3DInteractiveOverlay(false);
		Render();
	}
	_backendThreadDispatcher.TryEnqueue([this, sourceForeground]() {
		_EnsureGpuPriority(true);
		// Same-capture quality/refresh work still needs this frame's guidance.
		// Reset providers together with the next accepted input, before BeginFrame.
		_sourceFocusHistoryResetPending = true;
		if (_frameSource && !_sessionLifetime->IsStopping()) {
			_frameSource->OnSourceFocusChanged(sourceForeground);
		}
	});
}

bool Renderer::MessageHandler(UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
	if (msg == WM_DISPLAYCHANGE && _presenter) _presenter->OutputEnvironmentChanged(true);
	if (msg == WM_DISPLAYCHANGE && !_sessionLifetime->IsStopping()) {
		_overlayMonitor = nullptr;
		_UpdateOverlayRefreshRate();
	}
	if ((msg == WM_DISPLAYCHANGE || msg == WM_SETTINGCHANGE) && !_sessionLifetime->IsStopping()) {
		if (_backendThreadDispatcher) {
			_backendThreadDispatcher.TryEnqueue([this] {
				if (_frameSource && !_sessionLifetime->IsStopping()) {
					_frameSource->InvalidateColorDescriptionCache();
				}
			});
		}
	}
	if ((msg == WM_DISPLAYCHANGE || msg == WM_SETTINGCHANGE) &&
		ScalingWindow::Get().Options().IsHdrCompatibilityEnabled()) {
		_overlayWhiteMonitor = nullptr;
		++_overlayActionRevision;
	}
	if (msg == WM_CANCELMODE && Is3DInteractiveOverlay()) {
		Set3DInteractiveOverlay(false);
	}
	if (msg == CommonSharedConstants::WM_OVERLAY_VIRTUAL_MOUSE) {
		const UINT origMsg = static_cast<UINT>(wParam);
		const POINT pos{ _virtualCursorX.load(std::memory_order_relaxed), _virtualCursorY.load(std::memory_order_relaxed) };
		_overlayDrawer.SetVirtualCursor(pos);
		WPARAM synthW = 0;
		if (origMsg == WM_MOUSEWHEEL || origMsg == WM_MOUSEHWHEEL) {
			synthW = MAKEWPARAM(
				((GetAsyncKeyState(VK_CONTROL) & 0x8000) ? MK_CONTROL : 0) |
				((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? MK_SHIFT : 0),
				HIWORD(static_cast<DWORD>(lParam)));
		} else if (origMsg == WM_XBUTTONDOWN || origMsg == WM_XBUTTONUP) {
			synthW = MAKEWPARAM(0, HIWORD(static_cast<DWORD>(lParam)));
		}
		return _overlayDrawer.MessageHandler(origMsg, synthW, 0, pos);
	}
	// WndProc records ImGui input, marks the overlay dirty and invalidates cached
	// display qualification; it does not enumerate outputs here. A true return
	// value tells the outer message pump to end this batch after a queued
	// button/wheel edge so down and up cannot be consumed by the same UI frame.
	return _overlayDrawer.MessageHandler(msg, wParam, lParam);
}

void Renderer::ClearOverlayStates() noexcept {
	_overlayDrawer.ClearStates();
}

void Renderer::StartProfile() noexcept {
	_presentationRate.StartProfile();
	_presenter->SetProfilerEnabled(true);
	_backendThreadDispatcher.TryEnqueue([this] {
		uint32_t passCount = 0;
		for (const EffectDesc* desc : _activeEffectDescs) {
			passCount += (uint32_t)desc->passes.size();
		}
		_effectsProfiler.Start(_backendResources.GetD3DDevice(), passCount,
			std::ranges::any_of(_nativeEffectBackends, [](const auto& backend) { return bool(backend); }),
			static_cast<uint32_t>(_activeEffectDescs.size()));
		_effectsProfiler.SetSuspended(_backendResources.GetD3DDevice(), _frameSource->IsCaptureInterrupted());
		if (_nvidiaVfxFrameGenerator && _vfxExecutionPlan.postStart < _activeEffectDescs.size()) {
			uint32_t postPasses = 0;
			for (size_t i = _vfxExecutionPlan.postStart; i < _activeEffectDescs.size(); ++i) {
				postPasses += static_cast<uint32_t>(_activeEffectDescs[i]->passes.size());
			}
			if (postPasses > 0) {
				_vfxPostProfiler.Start(_backendResources.GetD3DDevice(), postPasses, false);
			}
		}
		_SyncBackendProfilingState();
	});
}

void Renderer::StopProfile() noexcept {
	_presenter->SetProfilerEnabled(false);
	_presentationRate.StopProfile();
	_backendThreadDispatcher.TryEnqueue([this] {
		_effectsProfiler.Stop();
		_vfxPostProfiler.Stop();
		_SyncBackendProfilingState();
	});
}

winrt::fire_and_forget Renderer::TakeScreenshot(
	uint32_t effectIdx,
	uint32_t passIdx,
	uint32_t outputIdx
) noexcept {
	assert(effectIdx < _activeEffectDescs.size() || effectIdx == std::numeric_limits<uint32_t>::max());

	// All notifications use snapshots in the implementation, including after
	// the originating scaling window has closed.
	const auto& options = ScalingWindow::Get().Options();
	const auto report = options.reportErrorDetails;
	const HWND target = ScalingWindow::Get().SrcTracker().Handle();
	try {
		co_await _TakeScreenshotImpl(effectIdx, passIdx, outputIdx);
	} catch (const winrt::hresult_error& error) {
		if (report) report(target, ScalingError::ScreenshotReadbackFailed,
			"Screenshot task / dispatcher or GPU operation", static_cast<uint32_t>(error.code().value));
	} catch (...) {
		if (report) report(target, ScalingError::ScreenshotReadbackFailed, "Screenshot task", 0);
	}
}

bool Renderer::_OpenFrontendSharedTextures() noexcept {
	if (_sceneScreenshotRequest && _sceneScreenshotRequest->state.load() == SceneScreenshotState::Pending)
		_FailScreenshotRequest(_sceneScreenshotRequest, "Presentation resources rebuilt before screenshot", ERROR_CANCELLED);
	// Backend rendering may already be running. Hold all publication slots
	// while opening (or disabling) the optional reference branch.
	std::scoped_lock slotLocks(_sharedTextureAccessMutexes[0], _sharedTextureAccessMutexes[1],
		_sharedTextureAccessMutexes[2], _sharedTextureAccessMutexes[3],
		_sharedTextureAccessMutexes[4], _sharedTextureAccessMutexes[5]);
	if (!_passThroughFrames.OpenFrontend(_frontendResources, _sharedTextureSlotCount)) {
		_ReconcilePassThroughAvailability();
		const auto& window = ScalingWindow::Get();
		if (const auto& report = window.Options().reportErrorDetails) {
			report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
				"Open original comparison resources / continuing effects", 0);
		}
	}
	_frontendBaseTexture = nullptr;
	_frontendPresentedBaseTexture = nullptr;
	_frontendMotionTexture = nullptr;
	_frontendMotionFrameId = 0;
	_frontendMotionValid = false;
	_frontendMotionAvailability = FrameGuidanceAvailability::Unavailable;
	_presentationRate.Reset(_presenter->LastContentFrameCount().source);
	_presentedFrameCountFilter.Reset();
	_frontendMotionReset = true;
	_frontendBaseValid = false;
	_frontendPresentedBaseValid = false;
	_frontendBaseIsPresented = false;
	_idlePresentationClock.Reset();
	_lastFreshContentSubmission = {};
	_vrrCaptureRefreshRetry = {};
	_frontendFrameMetadata = {};
	_frontendPresentedFrameMetadata = {};
	_frontendBaseNeedsPresent = false;
	_frontendWaitingOnBackendGpu = false;
	_frontendPinnedSlot.store(std::numeric_limits<uint32_t>::max(), std::memory_order_release);
	for (uint32_t i = 0; i < MAX_SHARED_TEXTURE_SLOTS; ++i) {
		_frontendSharedTextureMutexes[i] = nullptr;
		_frontendSharedTextures[i] = nullptr;
		_frontendSharedMotionTextureMutexes[i] = nullptr;
		_frontendSharedMotionTextures[i] = nullptr;
		_lastAccessMutexKeys[i] = 0;
		_lastPassThroughAccessKeys[i] = 0;
		_discardedFrontendKeys[i] = 0;
	}
	_nextFrontendFifoSlot = 0;
	for (auto& consumedKey : _lastConsumedSlotKeys) {
		consumedKey.store(0, std::memory_order_release);
	}
	if (_hasSharedPublicationFences && (!_frontendPublishFence || !_frontendConsumeFence)) {
		if (!_frontendPublishFence && _publishFenceHandle) {
			const HRESULT fenceHr = _frontendResources.GetD3DDevice()->OpenSharedFence(
				_publishFenceHandle.get(), IID_PPV_ARGS(_frontendPublishFence.put()));
			if (FAILED(fenceHr)) {
				if (_sharedSlotsUseFenceSync) {
					Logger::Get().ComError("Open shared frontend publish fence failed", fenceHr);
					return false;
				}
				Logger::Get().ComWarn("Open shared frontend publish fence failed", fenceHr);
			}
		}
		if (!_frontendConsumeFence && _consumeFenceHandle) {
			const HRESULT fenceHr = _frontendResources.GetD3DDevice()->OpenSharedFence(
				_consumeFenceHandle.get(), IID_PPV_ARGS(_frontendConsumeFence.put()));
			if (FAILED(fenceHr)) {
				if (_sharedSlotsUseFenceSync) {
					Logger::Get().ComError("Open shared frontend consume fence failed", fenceHr);
					return false;
				}
				Logger::Get().ComWarn("Open shared frontend consume fence failed", fenceHr);
			}
		}
		if (_sharedSlotsUseFenceSync && (!_frontendPublishFence || !_frontendConsumeFence)) {
			Logger::Get().Error("Shared publication fences unavailable on frontend device");
			return false;
		}
	}
	for (uint32_t i = 0; i < _sharedTextureSlotCount; ++i) {
		if (_sharedSlotsUseFenceSync) {
			if (!_sharedTextureNtHandles[i]) {
				Logger::Get().Error("Shared presentation slot has no NT handle");
				return false;
			}
			const HRESULT hr = _frontendResources.GetD3DDevice()->OpenSharedResource1(
				_sharedTextureNtHandles[i].get(),
				IID_PPV_ARGS(_frontendSharedTextures[i].put()));
			if (FAILED(hr)) {
				Logger::Get().ComError("Open shared presentation NT texture failed", hr);
				return false;
			}
			_frontendSharedTextureMutexes[i] = nullptr;
		} else {
			if (!_sharedTextureHandles[i]) {
				Logger::Get().Error("DLSSFG shared presentation slot has no handle");
				return false;
			}
			const HRESULT hr = _frontendResources.GetD3DDevice()->OpenSharedResource(
				_sharedTextureHandles[i],
				IID_PPV_ARGS(_frontendSharedTextures[i].put()));
			if (FAILED(hr)) {
				Logger::Get().ComError("Open shared presentation texture failed", hr);
				return false;
			}
			_frontendSharedTextureMutexes[i] =
				_frontendSharedTextures[i].try_as<IDXGIKeyedMutex>();
			if (!_frontendSharedTextureMutexes[i]) {
				Logger::Get().Error("Get shared presentation texture keyed mutex failed");
				return false;
			}
		}
		if (_proxyMotionRequest.method != OpticalFlowMethod::None) {
			if (!_sharedMotionTextureHandles[i]) {
				Logger::Get().Error("Proxy FG shared motion slot has no NT handle");
				return false;
			}
			const HRESULT motionHr = _frontendResources.GetD3DDevice()->OpenSharedResource1(
				_sharedMotionTextureHandles[i].get(),
				IID_PPV_ARGS(_frontendSharedMotionTextures[i].put()));
			if (FAILED(motionHr)) {
				Logger::Get().ComError("Open Proxy FG shared motion texture failed", motionHr);
				return false;
			}
			_frontendSharedMotionTextureMutexes[i] =
				_frontendSharedMotionTextures[i].try_as<IDXGIKeyedMutex>();
			if (!_frontendSharedMotionTextureMutexes[i]) {
				Logger::Get().Error("Get Proxy FG shared motion keyed mutex failed");
				return false;
			}
		}
	}

	return true;
}

void Renderer::_ResetDLSSFGSlotEvents() noexcept {
	for (uint32_t i = 0; i < _sharedTextureSlotCount; ++i) {
		if (_sharedTextureAvailableEvents[i]) {
			SetEvent(_sharedTextureAvailableEvents[i].get());
		}
	}
}

Renderer::FrontendBaseResult Renderer::_UpdateFrontendBase(uint32_t sharedTextureSlot, bool waitForGpu) noexcept {
	_frontendWaitingOnBackendGpu = false;
	FrameTrace::Scope traceBase(FrameTrace::Event::FrontendBase, sharedTextureSlot);
	if (sharedTextureSlot >= _sharedTextureSlotCount) {
		return FrontendBaseResult::Retry;
	}
	ID3D11Texture2D* source = _frontendSharedTextures[sharedTextureSlot].get();
	IDXGIKeyedMutex* keyedMutex = _frontendSharedTextureMutexes[sharedTextureSlot].get();
	if (!source || (!_sharedSlotsUseFenceSync && !keyedMutex)) {
		return FrontendBaseResult::Retry;
	}

	std::unique_lock accessLock(
		_sharedTextureAccessMutexes[sharedTextureSlot], std::try_to_lock);
	if (!accessLock.owns_lock()) {
		FrameTrace::Mark(FrameTrace::Event::FrontendAcquireBusy, 0, sharedTextureSlot);
		return FrontendBaseResult::Retry;
	}

	const uint64_t currentKey =
		_sharedTextureMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
	if (currentKey != 0 && _discardedFrontendKeys[sharedTextureSlot] == currentKey) {
		_AcknowledgeProxyFgSlot(sharedTextureSlot, currentKey);
		return FrontendBaseResult::Dropped;
	}
	if (_lastAccessMutexKeys[sharedTextureSlot] == currentKey && _frontendBaseValid) {
		return FrontendBaseResult::Ready;
	}
	if (!_sharedSlotsUseFenceSync && currentKey != _lastAccessMutexKeys[sharedTextureSlot] &&
		!_sessionLifetime->IsStopping() && !waitForGpu && _presenter &&
		_presenter->HasIndependentOverlay()) {
		ID3D11Fence* pubFence = _frontendPublishFence
			? _frontendPublishFence.get()
			: (ScalingWindow::Get().Options().captureMethod == CaptureMethod::GraphicsCapture ? _d3dFence.get() : nullptr);
		if (pubFence) {
			const uint64_t requiredFence = _sharedTexturePublishFences[sharedTextureSlot].load(std::memory_order_acquire);
			if (requiredFence > 0) {
				const uint64_t completedFence = pubFence->GetCompletedValue();
				if (completedFence != UINT64_MAX && completedFence < requiredFence) {
					if (_frontendContentReadyEvent) {
						ResetEvent(_frontendContentReadyEvent.get());
						(void)pubFence->SetEventOnCompletion(requiredFence, _frontendContentReadyEvent.get());
					}
					_frontendWaitingOnBackendGpu = true;
					return FrontendBaseResult::Retry;
				}
			}
		}
	}

	const uint64_t releaseKey = currentKey + 1;
	std::array<IDXGIKeyedMutex*, 2> mutexes{ keyedMutex,
		_frontendSharedMotionTextureMutexes[sharedTextureSlot].get() };
	HRESULT hr = S_OK;
	if (!_sharedSlotsUseFenceSync) {
		size_t failedIndex = mutexes.size();
		FrameTrace::Scope traceAcquire(FrameTrace::Event::FrontendAcquire);
#ifdef MP_ENABLE_FRAME_TRACE
		// The CPU access lock protects the publication metadata even before its
		// GPU keyed mutex is acquired. Attribute this attempt to that publication,
		// rather than the frontend thread's previously consumed frame.
		const uint64_t acquireFrameId = _sharedTextureFrameIds[sharedTextureSlot].load(std::memory_order_acquire);
		traceAcquire.FrameId(acquireFrameId);
		traceBase.FrameId(acquireFrameId);
#endif
		hr = AcquirePresentationTextures(mutexes, currentKey, 0, &failedIndex);
		traceAcquire.Data(hr, static_cast<int64_t>(failedIndex));
		traceAcquire.End();
		if (FAILED(hr)) FrameTrace::Mark(FrameTrace::Event::FrontendAcquireBusy, 1, hr);
		if (FAILED(hr)) {
			return FrontendBaseResult::Retry;
		}
	}
	const uint64_t slotSequence =
		_sharedTextureCaptureSequences[sharedTextureSlot].load(std::memory_order_acquire);
	const uint64_t activeSequence =
		_activeCaptureSequence.load(std::memory_order_acquire);
	const uint64_t slotGeneration = _sharedTextureResourceGenerations[sharedTextureSlot].load(
		std::memory_order_acquire);
	const uint64_t activeGeneration = _activeResourceGeneration.load(std::memory_order_acquire);
	if ((slotSequence != 0 && activeSequence != 0 && slotSequence != activeSequence) ||
		(slotGeneration != 0 && activeGeneration != 0 && slotGeneration != activeGeneration)) {
		if (!_sharedSlotsUseFenceSync) {
			const HRESULT staleRelease = ReleasePresentationTextures(mutexes, releaseKey);
			if (FAILED(staleRelease)) {
				Logger::Get().ComError("Release stale frontend shared texture failed", staleRelease);
				return FrontendBaseResult::Retry;
			}
		}
		_sharedTextureMutexKeys[sharedTextureSlot].store(releaseKey, std::memory_order_release);
		_lastAccessMutexKeys[sharedTextureSlot] = releaseKey;
		_discardedFrontendKeys[sharedTextureSlot] = releaseKey;
		_frontendBaseNeedsPresent = false;
		// Dropping a slot also finishes its consumption transaction. Keep this
		// acknowledgement under accessLock, before the producer can reuse it.
		// It is not a presentation and must not advance presentation statistics.
		if (_frameSyncEnabled && _frameSyncUsesSharedSlot) {
			_frameSyncAcknowledgedKey.store(releaseKey, std::memory_order_release);
			FrameTrace::Mark(FrameTrace::Event::FrameSyncAck, releaseKey, -1);
			SetEvent(_frameSyncConsumedEvent.get());
		} else {
			_AcknowledgeProxyFgSlot(sharedTextureSlot, releaseKey);
		}
		Logger::Get().Info(fmt::format(
			"Dropped stale frontend slot={} sequence={}/{} resourceGeneration={}/{}",
			sharedTextureSlot, slotSequence, activeSequence, slotGeneration, activeGeneration));
		return FrontendBaseResult::Dropped;
	}

	// IDs are protected by accessLock and belong to this publication. Start
	// before texture creation/copies, after rejecting stale or unavailable slots.
	_frontendReflexIds = _sharedReflexIds[sharedTextureSlot];
	_presenter->SetReflexFrame(_frontendReflexIds.first, _frontendReflexIds.second,
		_sharedFrameMetadata[sharedTextureSlot].generated);
	_presenter->BeginReflexRender();
	D3D11_TEXTURE2D_DESC sourceDesc{};
	source->GetDesc(&sourceDesc);
	auto needsRecreate = [&](ID3D11Texture2D* tex) noexcept {
		if (!tex) return true;
		D3D11_TEXTURE2D_DESC existingDesc{};
		tex->GetDesc(&existingDesc);
		return existingDesc.Width != sourceDesc.Width ||
			existingDesc.Height != sourceDesc.Height || existingDesc.Format != sourceDesc.Format;
	};
	const bool recreateBase = needsRecreate(_frontendBaseTexture.get());
	const bool recreatePresented = needsRecreate(_frontendPresentedBaseTexture.get());
	if (recreateBase || recreatePresented) {
		D3D11_TEXTURE2D_DESC baseDesc = sourceDesc;
		baseDesc.Usage = D3D11_USAGE_DEFAULT;
		baseDesc.BindFlags = 0;
		baseDesc.CPUAccessFlags = 0;
		baseDesc.MiscFlags = 0;
		if (recreateBase) {
			_frontendBaseValid = false;
			_frontendBaseTexture = nullptr;
			hr = _frontendResources.GetD3DDevice()->CreateTexture2D(
				&baseDesc, nullptr, _frontendBaseTexture.put());
		}
		if (SUCCEEDED(hr) && recreatePresented) {
			_frontendPresentedBaseTexture = nullptr;
			hr = _frontendResources.GetD3DDevice()->CreateTexture2D(
				&baseDesc, nullptr, _frontendPresentedBaseTexture.put());
			_frontendPresentedBaseValid = false;
			_idlePresentationClock.Reset();
		}
	}
	if (SUCCEEDED(hr)) {
		if (_sharedSlotsUseFenceSync) {
			const uint64_t requiredFence = _sharedTexturePublishFences[sharedTextureSlot].load(std::memory_order_acquire);
			if (requiredFence > 0 && _frontendPublishFence) {
				(void)_frontendResources.GetD3DDC()->Wait(_frontendPublishFence.get(), requiredFence);
			}
		}
		_frontendResources.GetD3DDC()->CopyResource(_frontendBaseTexture.get(), source);
		_frontendBaseIsPresented = false;
		_frontendCaptureFrameId = _sharedTextureFrameIds[sharedTextureSlot].load(std::memory_order_acquire);
		_frontendFrameMetadata = _sharedFrameMetadata[sharedTextureSlot];
		_frontendMotionAvailability = _sharedMotionAvailability[sharedTextureSlot];
		FrameTrace::SetFrame(_frontendCaptureFrameId);
		traceBase.FrameId(_frontendCaptureFrameId);
		if (_passThroughDemand.load(std::memory_order_acquire)) {
			if (IDXGIKeyedMutex* ptMutex = _passThroughFrames.FrontendMutex(sharedTextureSlot)) {
				const uint64_t ptKey = _passThroughMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
				if (ptKey != _lastPassThroughAccessKeys[sharedTextureSlot]) {
					const HRESULT ptHr = AcquirePassThroughMutex(ptMutex, ptKey, 0);
					if (ptHr == S_OK) {
						const bool consumed = _passThroughFrames.Consume(sharedTextureSlot);
						if (SUCCEEDED(ptMutex->ReleaseSync(ptKey + 1))) {
							_passThroughMutexKeys[sharedTextureSlot].store(ptKey + 1, std::memory_order_release);
							_lastPassThroughAccessKeys[sharedTextureSlot] = ptKey + 1;
						}
						if (consumed) {
							if (_passThroughRefreshPending.exchange(false, std::memory_order_acq_rel)) {
								_passThroughDemand.store(_passThroughRequested, std::memory_order_release);
							}
							if (_passThroughRequested && !_isPassThroughActive &&
								!(_presenter && _presenter->HasIndependentOverlay())) {
								_ActivatePassThrough();
							}
						} else if (_passThroughRequested) {
							SetPassThroughActive(false);
							_overlayDrawer.OnPassThroughCancelled();
							const auto& window = ScalingWindow::Get();
							if (const auto& report = window.Options().reportErrorDetails) {
								report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
									"Read pass-through reference frame / continuing processed output", 0);
							}
						}
					} else if (ptHr != HRESULT_FROM_WIN32(WAIT_TIMEOUT)) {
						if (_passThroughFrames.DisableSharing()) {
							const auto& window = ScalingWindow::Get();
							if (const auto& report = window.Options().reportErrorDetails) {
								report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
									"Acquire frontend reference / continuing effects", static_cast<uint32_t>(ptHr));
							}
						}
						if (_passThroughRequested) {
							SetPassThroughActive(false);
							_overlayDrawer.OnPassThroughCancelled();
						}
					}
				}
			} else if (_passThroughRequested) {
				_ReconcilePassThroughAvailability();
			}
		}
		if (ID3D11Texture2D* motionSource =
			_frontendSharedMotionTextures[sharedTextureSlot].get()) {
			hr = EnsureFrontendMotionTexture(_frontendResources.GetD3DDevice(),
				motionSource, _isFSR3FrameGenerationActive, _frontendMotionTexture);
			if (SUCCEEDED(hr)) {
				_frontendResources.GetD3DDC()->CopyResource(
					_frontendMotionTexture.get(), motionSource);
				_frontendMotionFrameId = _sharedMotionFrameIds[sharedTextureSlot].load(
					std::memory_order_acquire);
				_frontendMotionValid = _sharedMotionValid[sharedTextureSlot].load(
					std::memory_order_acquire);
				_frontendMotionReset = _sharedMotionReset[sharedTextureSlot].load(
					std::memory_order_acquire);
			}
		}
	}
	if (_sharedSlotsUseFenceSync) {
		if (SUCCEEDED(hr) && _frontendConsumeFence) {
			const uint64_t consVal = ++_frontendConsumeFenceValue;
			if (SUCCEEDED(_frontendResources.GetD3DDC()->Signal(_frontendConsumeFence.get(), consVal))) {
				_slotConsumeFenceValues[sharedTextureSlot].store(consVal, std::memory_order_release);
				_frontendResources.GetD3DDC()->Flush();
			}
		}
	} else {
		const HRESULT releaseResult = ReleasePresentationTextures(mutexes, releaseKey);
		if (FAILED(releaseResult)) {
			Logger::Get().ComError("Release frontend shared texture failed", releaseResult);
			return FrontendBaseResult::Retry;
		}
	}
	_sharedTextureMutexKeys[sharedTextureSlot].store(releaseKey, std::memory_order_release);
	_lastAccessMutexKeys[sharedTextureSlot] = releaseKey;
	if (FAILED(hr)) {
		_AcknowledgeProxyFgSlot(sharedTextureSlot, releaseKey);
		Logger::Get().ComError("Create stable frontend base texture failed", hr);
		return FrontendBaseResult::Retry;
	}

	_frontendBaseValid = true;
	_frontendBaseNeedsPresent = true;
	_discardedFrontendKeys[sharedTextureSlot] = 0;
	return FrontendBaseResult::Ready;
}

bool Renderer::_EnsurePresentedBaseTextureFromPinnedSlot() noexcept {
	if (_UsesNonFgDoubleBuffer()) {
		const uint32_t pinned = _frontendPinnedSlot.load(std::memory_order_acquire);
		if (pinned < _sharedTextureSlotCount) {
			std::lock_guard accessLock(_sharedTextureAccessMutexes[pinned]);
			ID3D11Texture2D* source = _frontendSharedTextures[pinned].get();
			if (!source) {
				return _frontendPresentedBaseTexture != nullptr;
			}
			D3D11_TEXTURE2D_DESC sourceDesc{};
			source->GetDesc(&sourceDesc);
			bool recreate = !_frontendPresentedBaseTexture;
			if (_frontendPresentedBaseTexture) {
				D3D11_TEXTURE2D_DESC baseDesc{};
				_frontendPresentedBaseTexture->GetDesc(&baseDesc);
				recreate = baseDesc.Width != sourceDesc.Width ||
					baseDesc.Height != sourceDesc.Height ||
					baseDesc.Format != sourceDesc.Format;
			}
			if (recreate) {
				D3D11_TEXTURE2D_DESC baseDesc = sourceDesc;
				baseDesc.Usage = D3D11_USAGE_DEFAULT;
				baseDesc.BindFlags = 0;
				baseDesc.CPUAccessFlags = 0;
				baseDesc.MiscFlags = 0;
				_frontendPresentedBaseTexture = nullptr;
				const HRESULT createHr = _frontendResources.GetD3DDevice()->CreateTexture2D(
					&baseDesc, nullptr, _frontendPresentedBaseTexture.put());
				if (FAILED(createHr)) {
					Logger::Get().ComError("Create presented base texture from pinned slot failed", createHr);
					return false;
				}
			}
			ID3D11DeviceContext4* d3dDC = _frontendResources.GetD3DDC();
			if (_sharedSlotsUseFenceSync) {
				const uint64_t publishFence = _sharedTexturePublishFences[pinned].load(std::memory_order_acquire);
				if (publishFence > 0 && _frontendPublishFence) {
					(void)d3dDC->Wait(_frontendPublishFence.get(), publishFence);
				}
				d3dDC->CopyResource(_frontendPresentedBaseTexture.get(), source);
				if (_frontendConsumeFence) {
					const uint64_t consVal = ++_frontendConsumeFenceValue;
					if (SUCCEEDED(d3dDC->Signal(_frontendConsumeFence.get(), consVal))) {
						_slotConsumeFenceValues[pinned].store(consVal, std::memory_order_release);
					}
				}
				d3dDC->Flush();
				return true;
			}
			const uint64_t pinnedKey = _sharedTextureMutexKeys[pinned].load(std::memory_order_acquire);
			std::array<IDXGIKeyedMutex*, 2> mutexes{
				_frontendSharedTextureMutexes[pinned].get(), nullptr
			};
			size_t failedIndex = mutexes.size();
			HRESULT hr = AcquirePresentationTextures(mutexes, pinnedKey, 50, &failedIndex);
			if (FAILED(hr)) {
				Logger::Get().ComError("Acquire pinned slot for presented base texture failed", hr);
				return false;
			}
			d3dDC->CopyResource(_frontendPresentedBaseTexture.get(), source);
			hr = ReleasePresentationTextures(mutexes, pinnedKey);
			if (FAILED(hr)) {
				Logger::Get().ComError("Release pinned slot for presented base texture failed", hr);
				return false;
			}
			return true;
		}
	}
	return _frontendPresentedBaseTexture != nullptr;
}

void Renderer::_CopySceneToTarget(ID3D11Texture2D* scene, ID3D11Texture2D* target,
	ID3D11RenderTargetView* rtv, POINT drawOffset) noexcept {
	auto context = _frontendResources.GetD3DDC();
	const RECT& rendererRect = ScalingWindow::Get().RendererRect();
	static constexpr FLOAT BLACK[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	D3D11_TEXTURE2D_DESC targetDesc{}, sceneDesc{};
	target->GetDesc(&targetDesc);
	scene->GetDesc(&sceneDesc);
	if (targetDesc.Width == sceneDesc.Width && targetDesc.Height == sceneDesc.Height &&
		drawOffset.x == 0 && drawOffset.y == 0) {
		// CopyResource overwrites the entire target, including its alpha. Clearing
		// it first only adds GPU work; partial copies still need the black border.
		context->CopyResource(target, scene);
		VRRPerformance::Record(VRRPerformance::Event::FullSceneCopy);
	} else {
		context->ClearRenderTargetView(rtv, BLACK);
		VRRPerformance::Record(VRRPerformance::Event::TargetClear);
		context->CopySubresourceRegion(target, 0,
			drawOffset.x + _destRect.left - rendererRect.left,
			drawOffset.y + _destRect.top - rendererRect.top, 0, scene, 0, nullptr);
		VRRPerformance::Record(VRRPerformance::Event::RegionSceneCopy);
	}
}

bool Renderer::_UsesNonFgDoubleBuffer() const noexcept {
	return !_hasFrameGeneration && !_frameSyncEnabled &&
		ScalingWindow::Get().Options().publicationBufferMode == PublicationBufferMode::DualSlot;
}

bool Renderer::_FrontendRender(
	bool waitForGpu,
	uint32_t sharedTextureSlot,
	FrontendRenderTimings* timings,
	bool stableBaseOnly,
	bool* droppedFrame,
	bool idleRedraw
) noexcept {
	assert(!idleRedraw || stableBaseOnly);
	if (droppedFrame) *droppedFrame = false;
	if (_pendingFrontendFrame) return _SubmitFrontendFrame();
	const bool hasCursorDrawer = !ScalingWindow::Get().IsMonitorCapture();
	const bool windowOverlay = true;
	_frontendPacingDeadline.reset();
	if (sharedTextureSlot >= _sharedTextureSlotCount) {
		sharedTextureSlot = _FrontendContentSlot();
	}
	const bool hasUncopiedPublication = !stableBaseOnly && _lastAccessMutexKeys[sharedTextureSlot] !=
		_sharedTextureMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
	const FrameUpdateReason updateReason = stableBaseOnly ? FrameUpdateReason::RenderRefresh :
		hasUncopiedPublication ? _sharedTextureUpdateReasons[sharedTextureSlot].load(std::memory_order_acquire) :
		_frontendFrameMetadata.updateReason;
	const bool frontEdgePacing = ActiveFrameSyncBackend() == FrameSyncBackend::FrontEdge && !_hasFrameGeneration &&
		!waitForGpu && _presenter->SupportsDeferredPresent() &&
		!ScalingWindow::Get().IsResizingOrMoving();
	const bool vrrCaptureRefresh = _IsVrrCaptureBridgeActive(std::chrono::steady_clock::now());
	const bool paced = frontEdgePacing &&
		((!stableBaseOnly && IsContentUpdate(updateReason)) ||
			(stableBaseOnly && idleRedraw && vrrCaptureRefresh));
	if (!stableBaseOnly && !IsContentUpdate(updateReason) && !waitForGpu) {
		const auto now = std::chrono::steady_clock::now();
		const auto due = _outputRefreshClock.Due(now, _overlayPresentationClock.DisplayInterval());
		if (now < due) {
			_frontendPacingDeadline = due;
			return false;
		}
	}
	if (paced) {
		_frontEdgeClock.SetInterval(std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::duration<double>(1.0 / _FrameSyncFrameRate())));
		const auto now = std::chrono::steady_clock::now();
		const auto prepareAt = _frontEdgeClock.Due(now) - std::chrono::microseconds(1000);
		if (now < prepareAt) {
			// The queued content is not due yet. A changed cursor can use the
			// last successfully presented background during that gap without
			// consuming content, advancing history, or moving its deadline.
			const bool overlayPending = windowOverlay &&
				(_HasPendingOverlayAction() ||
				(hasCursorDrawer && _cursorDrawer.NeedRedraw()) || _overlayDrawer.NeedRedraw(_stepTimer.FPS()));
			_inFrontEdgeGapRedraw = (prepareAt - now) >= std::chrono::milliseconds(2);
			auto resetFrontEdgeGap = wil::scope_exit([this] { _inFrontEdgeGapRedraw = false; });
			const bool submitted = !stableBaseOnly && _frontendPresentedBaseValid && overlayPending &&
				_FrontendRender(false, sharedTextureSlot, nullptr, true);
			_frontendPacingDeadline = prepareAt;
			return submitted;
		}
	} else if (!stableBaseOnly && !frontEdgePacing) {
		_frontEdgeClock.Reset();
	}
	if (stableBaseOnly && !idleRedraw && !paced &&
		!(windowOverlay ? _CanRenderOverlay() : _presenter->NeedsRedraw())) return false;
	if (_frameSyncEnabled && _isXeSSFrameGenerationActive &&
		!_presenter->SetBaseFrameRateLimit(_FrameSyncFrameRate())) {
		if (_presenter->HasFatalError()) {
			_ReportPresenterFailure();
			return false;
		}
		if (!_frameSyncLimiterFailed) {
			_frameSyncLimiterFailed = true;
			ScalingWindow::Dispatcher().TryEnqueue([session = _sessionLifetime] {
				auto& window = ScalingWindow::Get();
				if (!session->IsCurrent(ScalingWindow::RunId()) || !window) return;
				if (auto report = window.Options().reportErrorDetails) report(
					window.SrcTracker().Handle(), ScalingError::PresentationInitFailed,
					"XeLL frame-rate configuration failed; disable Front Edge Sync and re-enable the effect group", 0);
				window.Stop();
			});
		}
		return false;
	}
	if (stableBaseOnly && idleRedraw && vrrCaptureRefresh &&
		(HasPendingContent() || _backendContentInFlight.load(std::memory_order_acquire))) return false;
	const bool screenshotPending = _sceneScreenshotRequest &&
		_sceneScreenshotRequest->state.load(std::memory_order_acquire) == SceneScreenshotState::Pending;
	if (!stableBaseOnly && !idleRedraw && _UsesNonFgDoubleBuffer() &&
		!_isPassThroughActive && !screenshotPending &&
		!_passThroughDemand.load(std::memory_order_acquire) &&
		!_sharedSlotsUseFenceSync && !waitForGpu && !_sessionLifetime->IsStopping()) {
		std::unique_lock<std::mutex> preLock(_sharedTextureAccessMutexes[sharedTextureSlot], std::try_to_lock);
		if (preLock.owns_lock()) {
			const uint64_t currentKey = _sharedTextureMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
			const uint64_t slotSequence = _sharedTextureCaptureSequences[sharedTextureSlot].load(std::memory_order_acquire);
			const uint64_t activeSequence = _activeCaptureSequence.load(std::memory_order_acquire);
			const uint64_t slotGeneration = _sharedTextureResourceGenerations[sharedTextureSlot].load(std::memory_order_acquire);
			const uint64_t activeGeneration = _activeResourceGeneration.load(std::memory_order_acquire);
			const bool stale = (slotSequence != 0 && activeSequence != 0 && slotSequence != activeSequence) ||
				(slotGeneration != 0 && activeGeneration != 0 && slotGeneration != activeGeneration);
			if (_frontendSharedTextures[sharedTextureSlot] &&
				currentKey != _lastAccessMutexKeys[sharedTextureSlot] && !stale) {
				ID3D11Fence* pubFence = _frontendPublishFence
					? _frontendPublishFence.get()
					: (ScalingWindow::Get().Options().captureMethod == CaptureMethod::GraphicsCapture ? _d3dFence.get() : nullptr);
				if (pubFence) {
					const uint64_t requiredFence = _sharedTexturePublishFences[sharedTextureSlot].load(std::memory_order_acquire);
					if (requiredFence > 0) {
						const uint64_t completedFence = pubFence->GetCompletedValue();
						if (completedFence != UINT64_MAX && completedFence < requiredFence) {
							if (_frontendContentReadyEvent) {
								ResetEvent(_frontendContentReadyEvent.get());
								(void)pubFence->SetEventOnCompletion(requiredFence, _frontendContentReadyEvent.get());
							}
							_frontendWaitingOnBackendGpu = true;
							return false;
						}
					}
				}
			}
		}
	}
	const auto beginFrameStart = std::chrono::steady_clock::now();
	if (!_presenter->PrepareFrame()) {
		_ReportPresenterFailure();
		if (timings) {
			timings->beginFrame = std::chrono::steady_clock::now() - beginFrameStart;
			timings->capacityBusy = _presenter->WasFrameCapacityBusy();
		}
		return false;
	}
	auto cancelReflexRender = wil::scope_exit([this] { _presenter->CancelReflexRender(); });
	const bool directNonFgCandidate = _UsesNonFgDoubleBuffer() &&
		!stableBaseOnly && !idleRedraw && !_isPassThroughActive &&
		!screenshotPending && !_passThroughDemand.load(std::memory_order_acquire);
	const uint32_t pinnedStableSlot = (_UsesNonFgDoubleBuffer() && stableBaseOnly &&
		!_isPassThroughActive && !screenshotPending)
		? _frontendPinnedSlot.load(std::memory_order_acquire)
		: std::numeric_limits<uint32_t>::max();
	bool directPinnedStable = pinnedStableSlot < _sharedTextureSlotCount &&
		_frontendSharedTextures[pinnedStableSlot] != nullptr;

	bool useDirectContent = false;
	HdrFrameMetadata directMetadata{};
	FrameGuidanceAvailability directMotionAvail = FrameGuidanceAvailability::Unavailable;
	std::pair<uint64_t, uint64_t> directReflexIds{};
	uint64_t directCaptureFrameId = 0;
	uint64_t directPublishFence = 0;
	std::unique_lock<std::mutex> directAccessLock;
	std::array<IDXGIKeyedMutex*, 2> directMutexes{};
	uint64_t directAcquireKey = 0;
	bool directTexturesAcquired = false;
	bool needFlushConsumeFenceOnAbort = false;
	auto rollbackDirectAcquire = wil::scope_exit([&] {
		if (directTexturesAcquired) {
			(void)ReleasePresentationTextures(directMutexes, directAcquireKey);
			directTexturesAcquired = false;
		}
	});
	auto flushConsumeFenceOnAbort = wil::scope_exit([&] {
		if (needFlushConsumeFenceOnAbort) {
			_frontendResources.GetD3DDC()->Flush();
			needFlushConsumeFenceOnAbort = false;
		}
	});

	if (directNonFgCandidate) {
		_frontendWaitingOnBackendGpu = false;
		std::unique_lock<std::mutex> accessLock(_sharedTextureAccessMutexes[sharedTextureSlot], std::try_to_lock);
		if (!accessLock.owns_lock()) {
			return false;
		}
		const uint64_t currentKey = _sharedTextureMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
		const uint64_t slotSequence = _sharedTextureCaptureSequences[sharedTextureSlot].load(std::memory_order_acquire);
		const uint64_t activeSequence = _activeCaptureSequence.load(std::memory_order_acquire);
		const uint64_t slotGeneration = _sharedTextureResourceGenerations[sharedTextureSlot].load(std::memory_order_acquire);
		const uint64_t activeGeneration = _activeResourceGeneration.load(std::memory_order_acquire);
		const bool stale = (slotSequence != 0 && activeSequence != 0 && slotSequence != activeSequence) ||
			(slotGeneration != 0 && activeGeneration != 0 && slotGeneration != activeGeneration);
		if (_frontendSharedTextures[sharedTextureSlot] &&
			currentKey != _lastAccessMutexKeys[sharedTextureSlot] && !stale) {
			const uint64_t candidateFrameId = _sharedTextureFrameIds[sharedTextureSlot].load(std::memory_order_acquire);
			if (_sharedSlotsUseFenceSync) {
				directPublishFence = _sharedTexturePublishFences[sharedTextureSlot].load(std::memory_order_acquire);
				useDirectContent = true;
				directMetadata = _sharedFrameMetadata[sharedTextureSlot];
				directMotionAvail = _sharedMotionAvailability[sharedTextureSlot];
				directReflexIds = _sharedReflexIds[sharedTextureSlot];
				directCaptureFrameId = candidateFrameId;
				directAccessLock = std::move(accessLock);
				directAcquireKey = currentKey;
			} else {
				if (!waitForGpu && !_sessionLifetime->IsStopping()) {
					ID3D11Fence* pubFence = _frontendPublishFence
						? _frontendPublishFence.get()
						: (ScalingWindow::Get().Options().captureMethod == CaptureMethod::GraphicsCapture ? _d3dFence.get() : nullptr);
					if (pubFence) {
						const uint64_t requiredFence = _sharedTexturePublishFences[sharedTextureSlot].load(std::memory_order_acquire);
						if (requiredFence > 0) {
							const uint64_t completedFence = pubFence->GetCompletedValue();
							if (completedFence != UINT64_MAX && completedFence < requiredFence) {
								if (_frontendContentReadyEvent) {
									ResetEvent(_frontendContentReadyEvent.get());
									(void)pubFence->SetEventOnCompletion(requiredFence, _frontendContentReadyEvent.get());
								}
								_frontendWaitingOnBackendGpu = true;
								return false;
							}
						}
					}
				}
				std::array<IDXGIKeyedMutex*, 2> mutexes{
					_frontendSharedTextureMutexes[sharedTextureSlot].get(),
					_frontendSharedMotionTextureMutexes[sharedTextureSlot].get()
				};
				size_t failedIndex = mutexes.size();
				FrameTrace::Scope traceAcquire(FrameTrace::Event::FrontendAcquire);
				traceAcquire.FrameId(candidateFrameId);
				const HRESULT hr = AcquirePresentationTextures(mutexes, currentKey, 0, &failedIndex);
				traceAcquire.Data(hr, static_cast<int64_t>(failedIndex));
				traceAcquire.End();
				if (FAILED(hr)) {
					FrameTrace::Mark(FrameTrace::Event::FrontendAcquireBusy, 1, hr);
					return false;
				}
				useDirectContent = true;
				directMetadata = _sharedFrameMetadata[sharedTextureSlot];
				directMotionAvail = _sharedMotionAvailability[sharedTextureSlot];
				directReflexIds = _sharedReflexIds[sharedTextureSlot];
				directCaptureFrameId = candidateFrameId;
				directAccessLock = std::move(accessLock);
				directMutexes = mutexes;
				directAcquireKey = currentKey;
				directTexturesAcquired = true;
			}
		}
	} else if (directPinnedStable) {
		std::unique_lock<std::mutex> accessLock(_sharedTextureAccessMutexes[pinnedStableSlot], std::try_to_lock);
		if (!accessLock.owns_lock()) {
			return false;
		}
		if (_frontendPinnedSlot.load(std::memory_order_acquire) != pinnedStableSlot ||
			!_frontendSharedTextures[pinnedStableSlot]) {
			directPinnedStable = false;
		} else if (_sharedSlotsUseFenceSync) {
			directPublishFence = _sharedTexturePublishFences[pinnedStableSlot].load(std::memory_order_acquire);
			directAccessLock = std::move(accessLock);
		} else {
			const uint64_t pinnedKey = _sharedTextureMutexKeys[pinnedStableSlot].load(std::memory_order_acquire);
			std::array<IDXGIKeyedMutex*, 2> mutexes{
				_frontendSharedTextureMutexes[pinnedStableSlot].get(), nullptr
			};
			size_t failedIndex = mutexes.size();
			const HRESULT hr = AcquirePresentationTextures(mutexes, pinnedKey, 0, &failedIndex);
			if (FAILED(hr)) {
				FrameTrace::Mark(FrameTrace::Event::FrontendAcquireBusy, 1, hr);
				return false;
			}
			directAccessLock = std::move(accessLock);
			directMutexes = mutexes;
			directAcquireKey = pinnedKey;
			directTexturesAcquired = true;
		}
	}

	if (!stableBaseOnly && !useDirectContent) {
		const FrontendBaseResult result = _UpdateFrontendBase(sharedTextureSlot, waitForGpu);
		if (result != FrontendBaseResult::Ready) {
			if (droppedFrame) *droppedFrame = result == FrontendBaseResult::Dropped;
			return false;
		}
	}
	const bool uiInIndependentLayer = _presenter->HasIndependentOverlay();
	ID3D11Texture2D* passThroughScene = nullptr;
	if (_isPassThroughActive && !uiInIndependentLayer) {
		passThroughScene = _passThroughFrames.FrontendTexture(stableBaseOnly);
		if (!passThroughScene && stableBaseOnly) {
			passThroughScene = _passThroughFrames.FrontendTexture(false);
		}
	}
	ID3D11Texture2D* baseTexture = (useDirectContent || directPinnedStable)
		? nullptr
		: ((stableBaseOnly || _frontendBaseIsPresented) ?
			_frontendPresentedBaseTexture.get() : _frontendBaseTexture.get());
	if (stableBaseOnly && !directPinnedStable && !passThroughScene && _frontendPresentedBaseValid &&
		(!_frontendPresentedBaseTexture ||
			(_UsesNonFgDoubleBuffer() &&
				_frontendPinnedSlot.load(std::memory_order_acquire) < _sharedTextureSlotCount))) {
		_EnsurePresentedBaseTextureFromPinnedSlot();
		baseTexture = _frontendPresentedBaseTexture.get();
	}
	if (!useDirectContent && !directPinnedStable && !passThroughScene &&
		((stableBaseOnly ? !_frontendPresentedBaseValid : !_frontendBaseValid) || !baseTexture)) {
		return false;
	}
	if (useDirectContent) {
		_frontendReflexIds = directReflexIds;
		_presenter->SetReflexFrame(_frontendReflexIds.first, _frontendReflexIds.second,
			directMetadata.generated);
		_presenter->BeginReflexRender();
		_frontendMotionAvailability = directMotionAvail;
		_frontendCaptureFrameId = directCaptureFrameId;
		_frontendFrameMetadata = directMetadata;
	}

	winrt::com_ptr<ID3D11Texture2D> frameTex;
	winrt::com_ptr<ID3D11RenderTargetView> frameRtv;
	POINT drawOffset{};
	const RECT& rendererRect = ScalingWindow::Get().RendererRect();
	const RECT guidanceDestination{
		_destRect.left - rendererRect.left,
		_destRect.top - rendererRect.top,
		_destRect.right - rendererRect.left,
		_destRect.bottom - rendererRect.top
	};
	const auto& sourceMetadata = stableBaseOnly ? _frontendPresentedFrameMetadata :
		(useDirectContent ? directMetadata : _frontendFrameMetadata);
	FrameTrace::SetFrame(sourceMetadata.frameId);
	// Proxy FG two-way hysteresis: while in IdlePassthrough, present the 1st
	// isolated content pulse immediately via BeginIdleFrame without draining or
	// toggling SDK FG; only a 2nd content frame within 500 ms resumes ActiveFG.
	const bool passthroughResumeProbe = !stableBaseOnly && !idleRedraw &&
		_HasProxyFrameGenerator() && IsContentUpdate(sourceMetadata.updateReason) &&
		_idlePresentationClock.ShouldPresentContentAsPassthrough(std::chrono::steady_clock::now());
	idleRedraw |= passthroughResumeProbe;
	// A live parameter edit can publish new color for the same captured frame.
	// FSR3 rejects duplicate capture IDs so route it through BeginIdleFrame;
	// XeSS accepts monotonic present IDs with history reset without tearing down XeFG/XeLL.
	idleRedraw |= !stableBaseOnly && _HasProxyFrameGenerator() && !_isXeSSFrameGenerationActive && sourceMetadata.contentRedraw;
	const bool shouldSubmitTiming = !stableBaseOnly && !idleRedraw && (IsContentUpdate(sourceMetadata.updateReason) ||
		(_isXeSSFrameGenerationActive && sourceMetadata.contentRedraw));
	if (shouldSubmitTiming) {
		_presenter->SetSourceTiming(sourceMetadata.frameId,
			sourceMetadata.captureSequence, sourceMetadata.resourceGeneration,
			sourceMetadata.timestamp100ns);
		_presenter->SetCaptureAdmissionTime(sourceMetadata.captureAdmissionTime100ns);
		_presenter->SetOutputHistoryRevision(sourceMetadata.outputHistoryRevision);
		_presenter->SetFrameGuidanceAvailability(_frontendMotionAvailability);
	}
	FrameTrace::Scope traceBegin(FrameTrace::Event::BeginFrame);
	const bool reflexContent = !stableBaseOnly && !idleRedraw &&
		(useDirectContent || _frontendBaseNeedsPresent) &&
		IsContentUpdate(sourceMetadata.updateReason);
	const uint32_t diagnosticReasons = reflexContent ? 0 : _FrontendDiagnosticReasons();
	_presenter->SetReflexFrame(reflexContent ? _frontendReflexIds.first : 0,
		reflexContent ? _frontendReflexIds.second : 0, sourceMetadata.generated);
	const bool traceBegan = idleRedraw ? _presenter->BeginIdleFrame(frameTex, frameRtv, drawOffset) :
		_presenter->BeginFrame(frameTex, frameRtv, drawOffset);
	traceBegin.Data(traceBegan);
	traceBegin.End();
	if (!traceBegan) {
		_ReportPresenterFailure();
		if (timings) {
			timings->beginFrame = std::chrono::steady_clock::now() - beginFrameStart;
			timings->capacityBusy = _presenter->WasFrameCapacityBusy();
		}
		return false;
	}
	if (shouldSubmitTiming && !useDirectContent) {
		_presenter->SetFrameGuidance(
			_frontendMotionValid ? _frontendMotionTexture.get() : nullptr,
			_frontendMotionFrameId,
			_frontendMotionReset || !_frontendMotionValid || sourceMetadata.contentRedraw,
			guidanceDestination);
		if (_presenter->HasFatalError()) {
			_ReportPresenterFailure();
			return false;
		}
	}
	cancelReflexRender.release();
	FrameTrace::Scope traceDraw(FrameTrace::Event::FrontendDraw, stableBaseOnly, _isPassThroughActive);
	const auto drawStart = std::chrono::steady_clock::now();
	if (timings) {
		timings->beginFrame = drawStart - beginFrameStart;
	}

	ID3D11DeviceContext4* d3dDC = _frontendResources.GetD3DDC();
	const uint64_t overlayActionRevision = _overlayActionRevision;
	const bool drawOverlay = !uiInIndependentLayer && windowOverlay &&
		(_HasPendingOverlayAction() || _effectsProfiler.IsProfiling() || !_overlayDrawer.CanBypassDraw());
	const bool drawCursor = !uiInIndependentLayer && windowOverlay && hasCursorDrawer;
	if (drawOverlay || drawCursor) {
		d3dDC->ClearState();
		d3dDC->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	}

	if (useDirectContent) {
		const uint64_t releaseKey = directAcquireKey + 1;
		if (_sharedSlotsUseFenceSync && directPublishFence > 0 && _frontendPublishFence) {
			(void)d3dDC->Wait(_frontendPublishFence.get(), directPublishFence);
		}
		{
			FrameTrace::Scope traceScene(FrameTrace::Event::FrontendSceneCopy);
			_CopySceneToTarget(_frontendSharedTextures[sharedTextureSlot].get(),
				frameTex.get(), frameRtv.get(), drawOffset);
		}
		if (shouldSubmitTiming) {
			const bool mValid = _sharedMotionValid[sharedTextureSlot].load(std::memory_order_acquire);
			const FrameGuidanceFrameId mFrameId = _sharedMotionFrameIds[sharedTextureSlot].load(std::memory_order_acquire);
			const bool mReset = _sharedMotionReset[sharedTextureSlot].load(std::memory_order_acquire);
			_frontendMotionValid = mValid;
			_frontendMotionFrameId = mFrameId;
			_frontendMotionReset = mReset;
			_presenter->SetFrameGuidance(
				mValid ? _frontendSharedMotionTextures[sharedTextureSlot].get() : nullptr,
				mFrameId,
				mReset || !mValid || sourceMetadata.contentRedraw,
				guidanceDestination);
		}
		_frontendCaptureFrameId = _sharedTextureFrameIds[sharedTextureSlot].load(std::memory_order_acquire);
		_frontendFrameMetadata = _sharedFrameMetadata[sharedTextureSlot];
		_frontendMotionAvailability = _sharedMotionAvailability[sharedTextureSlot];
		_frontendBaseValid = false;
		_frontendBaseNeedsPresent = true;
		_frontendBaseIsPresented = false;
		_discardedFrontendKeys[sharedTextureSlot] = 0;
		if (_sharedSlotsUseFenceSync) {
			if (_frontendConsumeFence) {
				const uint64_t consVal = ++_frontendConsumeFenceValue;
				if (SUCCEEDED(d3dDC->Signal(_frontendConsumeFence.get(), consVal))) {
					_slotConsumeFenceValues[sharedTextureSlot].store(consVal, std::memory_order_release);
					needFlushConsumeFenceOnAbort = true;
				}
			}
			_sharedTextureMutexKeys[sharedTextureSlot].store(releaseKey, std::memory_order_release);
			_lastAccessMutexKeys[sharedTextureSlot] = releaseKey;
			if (directNonFgCandidate) {
				_frontendPinnedSlot.store(sharedTextureSlot, std::memory_order_release);
			}
			directAccessLock.unlock();
		} else {
			const HRESULT releaseResult = ReleasePresentationTextures(directMutexes, releaseKey);
			directTexturesAcquired = false;
			rollbackDirectAcquire.release();
			if (FAILED(releaseResult)) {
				directAccessLock.unlock();
				Logger::Get().ComError("Release frontend direct shared texture failed", releaseResult);
				return false;
			}
			_sharedTextureMutexKeys[sharedTextureSlot].store(releaseKey, std::memory_order_release);
			_lastAccessMutexKeys[sharedTextureSlot] = releaseKey;
			if (directNonFgCandidate) {
				_frontendPinnedSlot.store(sharedTextureSlot, std::memory_order_release);
			}
			directAccessLock.unlock();
		}
		if (directNonFgCandidate) {
			_frontendPresentedFrameMetadata = _frontendFrameMetadata;
			_frontendPresentedFrameMetadata.stage = HdrFrameStage::PresentedOutput;
			_frontendPresentedBaseValid = true;
		}
		if (_presenter->HasFatalError()) {
			_ReportPresenterFailure();
			return false;
		}
	} else if (directPinnedStable) {
		if (_sharedSlotsUseFenceSync && directPublishFence > 0 && _frontendPublishFence) {
			(void)d3dDC->Wait(_frontendPublishFence.get(), directPublishFence);
		}
		{
			FrameTrace::Scope traceScene(FrameTrace::Event::FrontendSceneCopy);
			_CopySceneToTarget(_frontendSharedTextures[pinnedStableSlot].get(),
				frameTex.get(), frameRtv.get(), drawOffset);
		}
		if (_sharedSlotsUseFenceSync) {
			if (_frontendConsumeFence) {
				const uint64_t consVal = ++_frontendConsumeFenceValue;
				if (SUCCEEDED(d3dDC->Signal(_frontendConsumeFence.get(), consVal))) {
					_slotConsumeFenceValues[pinnedStableSlot].store(consVal, std::memory_order_release);
					needFlushConsumeFenceOnAbort = true;
				}
			}
			directAccessLock.unlock();
		} else {
			const HRESULT releaseResult = ReleasePresentationTextures(directMutexes, directAcquireKey);
			directTexturesAcquired = false;
			rollbackDirectAcquire.release();
			directAccessLock.unlock();
			if (FAILED(releaseResult)) {
				Logger::Get().ComError("Release frontend pinned shared texture failed", releaseResult);
				return false;
			}
		}
	} else {
		ID3D11Texture2D* scene = passThroughScene ? passThroughScene : baseTexture;
		{
			FrameTrace::Scope traceScene(FrameTrace::Event::FrontendSceneCopy);
			_CopySceneToTarget(scene, frameTex.get(), frameRtv.get(), drawOffset);
		}
	}
	bool overlayDrawn = false;
	if (windowOverlay && !uiInIndependentLayer) {
		const float hdrWhiteScale = hasCursorDrawer
			? _ResolveOverlayHdrWhiteScale(frameTex.get(), sourceMetadata)
			: 0.0f;
		if (drawOverlay || hasCursorDrawer) {
			ID3D11RenderTargetView* target = frameRtv.get();
			d3dDC->OMSetRenderTargets(1, &target, nullptr);
		}
		if (drawOverlay) {
			// Input is injected inside Draw immediately before ImGui::NewFrame. All
			// capacity and base-texture waits have already completed at this point.
			// Drain samples only when drawing the overlay. Front Edge Sync retries
			// above must leave them available for the frame that actually draws it.
			_DrawOverlay(frameTex.get(), sourceMetadata, drawOffset);
			VRRPerformance::Record(VRRPerformance::Event::OverlayDraw);
			overlayDrawn = true;
		}
		if (hasCursorDrawer) {
			if (reflexContent) {
				_cursorDrawer.ObserveContent({ sourceMetadata.frameId, sourceMetadata.captureSequence,
					sourceMetadata.resourceGeneration, ++_cursorPresentSequence }, sourceMetadata.generated);
			}
			{
				FrameTrace::Scope traceCursor(FrameTrace::Event::FrontendCursorDraw);
				_cursorDrawer.Draw(frameTex.get(), drawOffset, nullptr, hdrWhiteScale);
			}
			VRRPerformance::Record(VRRPerformance::Event::CursorDraw);
		}
	}

	traceDraw.End();
	const auto endFrameStart = std::chrono::steady_clock::now();
	if (timings) {
		timings->draw = endFrameStart - drawStart;
	}
	const bool contentFrame = !stableBaseOnly && !idleRedraw && _frontendBaseNeedsPresent &&
		IsContentUpdate(sourceMetadata.updateReason);
	const bool generatedFrame = contentFrame &&
		_sharedTextureContainsGeneratedFrame[sharedTextureSlot].load(std::memory_order_acquire);
	_pendingFrontendFrame = PendingFrontendFrame{
		.stableBaseOnly = stableBaseOnly, .contentFrame = contentFrame,
		.generatedFrame = generatedFrame, .independentOverlay = uiInIndependentLayer,
		.waitForGpu = waitForGpu, .paced = paced, .idleRedraw = idleRedraw,
		.passthroughContent = passthroughResumeProbe,
		.overlayDrawn = overlayDrawn, .directContent = useDirectContent,
		.overlayRevision = overlayActionRevision,
		.contentKey = _lastAccessMutexKeys[sharedTextureSlot],
		.sharedTextureSlot = sharedTextureSlot, .diagnosticReasons = diagnosticReasons,
		.updateReason = stableBaseOnly ? FrameUpdateReason::RenderRefresh : sourceMetadata.updateReason
	};
	if (paced) _frontendResources.GetD3DDC()->Flush();
	const bool submitted = _SubmitFrontendFrame();
	if (submitted) {
		needFlushConsumeFenceOnAbort = false;
		flushConsumeFenceOnAbort.release();
	}
	if (timings) timings->endFrame = std::chrono::steady_clock::now() - endFrameStart;
	return submitted;
}

void Renderer::_ReportPresenterFailure() noexcept {
	if (!_presenter || !_presenter->HasFatalError() || _presenterFailureReported) return;
	_presenterFailureReported = true;
	PresenterFailure failure{ "Presentation stopped after a runtime error. See Magpie.log.", 0 };
	if (const auto* detail = _presenter->GetFailure(); detail && !detail->context.empty()) failure = *detail;
	// Copy diagnostics before dispatch; the presenter can be destroyed by Stop.
	ScalingWindow::Dispatcher().TryEnqueue([session = _sessionLifetime, failure = std::move(failure)] {
		auto& window = ScalingWindow::Get();
		if (!session->IsCurrent(ScalingWindow::RunId()) || !window) return;
		if (auto report = window.Options().reportErrorDetails) report(window.SrcTracker().Handle(),
			ScalingError::ScalingFailedGeneral, failure.context, failure.code);
		else window.ShowError(ScalingError::ScalingFailedGeneral);
		window.Stop();
	});
}

bool Renderer::_SubmitFrontendFrame() noexcept {
	assert(_pendingFrontendFrame);
	const auto frame = *_pendingFrontendFrame;
	const bool hasCursorDrawer = !ScalingWindow::Get().IsMonitorCapture();
	const bool windowOverlay = true;
	const uint32_t contentSlot = _FrontendContentSlot();
	const bool sharedContentPending = _frontendBaseNeedsPresent ||
		_lastAccessMutexKeys[contentSlot] !=
			_sharedTextureMutexKeys[contentSlot].load(std::memory_order_acquire);
	if (frame.stableBaseOnly && frame.idleRedraw && _UsesVrrCaptureRefresh() &&
		(_IsFrameSyncPublicationPending() || sharedContentPending ||
			_backendContentInFlight.load(std::memory_order_acquire))) {
		// Content arriving during the stable copy owns this acquired capacity
		// token. Keep it for the next BeginFrame, without submitting old pixels.
		_pendingFrontendFrame.reset();
		_frontendPacingDeadline.reset();
		if (windowOverlay) {
			if (frame.overlayDrawn) _overlayDrawer.OnPresentFailed();
			if (hasCursorDrawer) _cursorDrawer.OnPresent(false);
		}
		return false;
	}
	const auto submitStart = std::chrono::steady_clock::now();
	if (frame.paced && ActiveFrameSyncBackend() == FrameSyncBackend::FrontEdge &&
		_presenter->SupportsDeferredPresent() &&
		!ScalingWindow::Get().IsResizingOrMoving()) {
		const auto due = _frontEdgeClock.Due(submitStart);
		if (submitStart < due) {
			_frontendPacingDeadline = due;
			return false;
		}
	}
	_frontendPacingDeadline.reset();
	const auto [stableBaseOnly, contentFrame, generatedFrame, uiInIndependentLayer,
		waitForGpu, paced, idleRedraw, passthroughContent, overlayDrawn, directContent, overlayActionRevision, contentKey, sharedTextureSlot, diagnosticReasons, updateReason] = frame;
	const auto& traceSource = stableBaseOnly ? _frontendPresentedFrameMetadata : _frontendFrameMetadata;
	FrameTrace::SetFrame(traceSource.frameId);
	const bool submitted = _presenter->EndFrame(waitForGpu);
	(submitted ? _successfulPresentCalls : _failedPresentCalls).fetch_add(1, std::memory_order_relaxed);
	if (!submitted) _ReportPresenterFailure();
	_pendingFrontendFrame.reset();
	if (submitted) {
		_vrrCaptureRefreshRetry = {};
		if constexpr (NativeBackendTiming::Enabled) {
			if (_nvidiaVfxFrameGenerator && contentFrame &&
				(!_presenter->LastPresentedFrameCount() || *_presenter->LastPresentedFrameCount() > 0)) {
				const auto now = NativeBackendTiming::Now();
				std::scoped_lock lock(_vfxPresentTimingMutex);
				++_vfxPresentedOutputs;
				if (_vfxLastPresentTime != NativeBackendTiming::Clock::time_point{} &&
					_vfxPresentSequence == _frontendFrameMetadata.captureSequence &&
					_vfxPresentGeneration == _frontendFrameMetadata.resourceGeneration) {
					const double interval = std::chrono::duration<double, std::milli>(now - _vfxLastPresentTime).count();
					++_vfxPresentIntervals; _vfxPresentIntervalTotalMs += interval;
					_vfxPresentIntervalMaxMs = std::max(_vfxPresentIntervalMaxMs, interval);
				}
				_vfxLastPresentTime = now;
				_vfxPresentSequence = _frontendFrameMetadata.captureSequence;
				_vfxPresentGeneration = _frontendFrameMetadata.resourceGeneration;
			}
		}
		VRRPerformance::Record(contentFrame ? (generatedFrame ? VRRPerformance::Event::GeneratedSubmit :
			VRRPerformance::Event::RealSubmit) : VRRPerformance::Event::AuxiliarySubmit);
		if (!contentFrame) VRRPerformance::AuxiliaryReasons(diagnosticReasons);
		if (const auto count = _presenter->LastPresentedFrameCount(); count) {
			VRRPerformance::Record(VRRPerformance::Event::ReportedFrames, *count);
			VRRPerformance::Record(VRRPerformance::Event::ReportedFrameSamples);
		}
	} else {
		VRRPerformance::Record(VRRPerformance::Event::FailedSubmit);
	}
	if (submitted && (contentFrame || (stableBaseOnly && idleRedraw && _UsesVrrCaptureRefresh())) &&
		ActiveFrameSyncBackend() == FrameSyncBackend::FrontEdge && !_hasFrameGeneration &&
		_presenter->SupportsDeferredPresent() && !ScalingWindow::Get().IsResizingOrMoving()) {
		_frontEdgeClock.SetInterval(std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::duration<double>(1.0 / _FrameSyncFrameRate())));
		_frontEdgeClock.Submitted(_UsesVrrCaptureRefresh() ? std::chrono::steady_clock::now() :
			_presenter->LastSubmissionTime());
	}
	if (submitted) {
		const auto submittedNow = std::chrono::steady_clock::now();
		if (contentFrame && updateReason == FrameUpdateReason::NewCapture &&
			_presenter->LastPresentedFrameCount() && *_presenter->LastPresentedFrameCount() > 0u) {
			_lastFreshContentSubmission = submittedNow;
		}
	}
	if (submitted) {
		const auto now = std::chrono::steady_clock::now();
		_outputRefreshClock.Presented(now, now, _overlayPresentationClock.DisplayInterval());
		FrameTrace::Mark(FrameTrace::Event::OutputUpdate, static_cast<int64_t>(updateReason),
			traceSource.timestamp100ns);
		if (!stableBaseOnly) {
			if (const auto sample = _outputCadenceStatistics.Submitted(updateReason, now)) {
				Logger::Get().Info(fmt::format(
					"Output cadence (successful Present calls): captureFps={:.2f} newCapture={} quality={} parameter={} renderRefresh={} generated={} "
					"captureIntervalP50Ms={:.3f} captureIntervalP95Ms={:.3f} captureIntervalP99Ms={:.3f} captureIntervalMaxMs={:.3f} "
					"outputIntervalMaxMs={:.3f} captureId={} sourceTimestamp100ns={} syncBackend={}",
					sample->captureRate, sample->counts[0], sample->counts[1], sample->counts[2], sample->counts[3], sample->counts[4],
					sample->p50Ms, sample->p95Ms, sample->p99Ms, sample->maximumMs, sample->outputMaximumMs,
					_frontendFrameMetadata.frameId, _frontendFrameMetadata.timestamp100ns, static_cast<int>(ActiveFrameSyncBackend())));
			}
		}
	}
	if (submitted) FrameTrace::Mark(contentFrame ? FrameTrace::Event::ContentSubmit :
		FrameTrace::Event::OverlaySubmit,
		contentFrame ? static_cast<int64_t>(generatedFrame) : (idleRedraw ? 2 : 0),
		_presenter->LastPresentedFrameCount() ? int64_t(*_presenter->LastPresentedFrameCount()) : -1);
	if (submitted) {
		_idlePresentationClock.Presented(std::chrono::steady_clock::now(),
			contentFrame || passthroughContent, passthroughContent);
		if (idleRedraw && _hasFrameGeneration) _presentationRate.RecordIdleSubmission();
	}
	if (submitted) {
		_presenterAllowsTearing.store(_presenter->IsVRREligible(), std::memory_order_release);
	}
	if (submitted && contentFrame &&
		_presentedFrameCountFilter.ShouldRecord(_frontendCaptureFrameId, generatedFrame)) {
		const auto sample = _presenter->LastContentFrameCount();
		const auto count = sample.total;
		const auto decision = _presentedFrameCountFilter.Record(
			_frontendCaptureFrameId,
			generatedFrame,
			_isFrayxelAdaptiveActive,
			!count || *count > 0);
		if (decision.shouldRecord) {
			_presentationRate.Record(count, decision.countRealFrame ? 1u : 0u,
				PresentationFrameRate::Clock::now(), sample.source, sample.individualTimestamp);
		}
	}
	bool overlayColorChanged = false;
	if (_presentationRate.Profiling())
		_presentationRate.RecordIntervals(_presenter->TakePresentationIntervals());
	if (submitted) {
		_overlayContentionUntil.reset();
		if (!stableBaseOnly && !directContent && _frontendPresentedBaseTexture) {
			const bool hdrOutput = ScalingWindow::Get().Options().IsHdrCompatibilityEnabled();
			overlayColorChanged = uiInIndependentLayer &&
				ResolveOverlayWhiteScale(hdrOutput, DXGI_FORMAT_R16G16B16A16_FLOAT,
					_frontendFrameMetadata, _overlayMonitorSdrWhiteNits) !=
				ResolveOverlayWhiteScale(hdrOutput, DXGI_FORMAT_R16G16B16A16_FLOAT,
					_frontendPresentedFrameMetadata, _overlayMonitorSdrWhiteNits);
			if (!_frontendBaseIsPresented) {
				// The frontend immediate context orders this frame's draw before the next upload.
				// Keep the submitted scene available to redraws and screenshots until the next commit.
				std::swap(_frontendBaseTexture, _frontendPresentedBaseTexture);
				_frontendBaseIsPresented = true;
			}
			_frontendPresentedBaseValid = true;
			_frontendPresentedFrameMetadata = _frontendFrameMetadata;
			_frontendPresentedFrameMetadata.stage = HdrFrameStage::PresentedOutput;
			_frontendPinnedSlot.store(std::numeric_limits<uint32_t>::max(), std::memory_order_release);
			_passThroughFrames.OnPresented();
			_TryCompleteSceneScreenshot();
		} else if (!stableBaseOnly && directContent) {
			_passThroughFrames.OnPresented();
			_TryCompleteSceneScreenshot();
		}
		if (!stableBaseOnly && uiInIndependentLayer && _passThroughRequested && !_isPassThroughActive &&
			_passThroughFrames.FrontendTexture(true)) {
			_ActivatePassThrough();
		}
		if (!stableBaseOnly) _frontendBaseNeedsPresent = false;
		if (!uiInIndependentLayer) {
			if (windowOverlay) {
				if (overlayDrawn) _overlayDrawer.OnPresentSucceeded();
				if (hasCursorDrawer) _cursorDrawer.OnPresent(true);
			}
			const auto overlayPresentNow = std::chrono::steady_clock::now();
			if (contentFrame) {
				_overlayPresentationClock.ContentPresented(overlayPresentNow);
			} else {
				_overlayPresentationClock.Presented(overlayPresentNow);
			}
			_presentedOverlayActionRevision = overlayActionRevision;
		}
	} else {
		if (directContent && !stableBaseOnly) {
			_frontendBaseNeedsPresent = false;
		}
		if (windowOverlay && !uiInIndependentLayer) {
			if (overlayDrawn) _overlayDrawer.OnPresentFailed();
			if (hasCursorDrawer) _cursorDrawer.OnPresent(false);
		}
	}
	if (submitted && !stableBaseOnly && _frameSyncEnabled && _frameSyncUsesSharedSlot) {
		_frameSyncAcknowledgedKey.store(contentKey, std::memory_order_release);
		FrameTrace::Mark(FrameTrace::Event::FrameSyncAck, contentKey, static_cast<int64_t>(ActiveFrameSyncBackend()));
		SetEvent(_frameSyncConsumedEvent.get());
	} else if (submitted && !stableBaseOnly) {
		_AcknowledgeProxyFgSlot(sharedTextureSlot, contentKey);
		if (HasPendingContent()) {
			PostMessage(ScalingWindow::Get().Handle(), CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
		}
	}

	if (!windowOverlay) return submitted;
	if (submitted && (contentFrame || passthroughContent) && uiInIndependentLayer && hasCursorDrawer) {
		_cursorDrawer.ObserveContent({ _frontendFrameMetadata.frameId,
			_frontendFrameMetadata.captureSequence, _frontendFrameMetadata.resourceGeneration,
			++_cursorPresentSequence }, false);
	}
	// Keep color work pending even if BeginOverlayFrame cannot provide a target.
	// The revision is acknowledged only by a successful independent UI commit.
	if (overlayColorChanged) ++_overlayActionRevision;
	if (submitted && uiInIndependentLayer && _presenter) {
		if (_HasProxyFrameGenerator()) {
			const float proxyFgMs = _presenter->LastFrameGenGpuMilliseconds();
			if (proxyFgMs > 0.0f) {
				for (uint32_t i = 0; i < _activeEffectDescs.size(); ++i) {
					const auto fg = ClassifyFrameGenerationEffect(_activeEffectDescs[i]->name);
					if (fg == FrameGenerationEffectKind::FSR3 || fg == FrameGenerationEffectKind::XeSSX2 ||
						fg == FrameGenerationEffectKind::XeSSMultiFrame) {
						_effectsProfiler.SetExternalEffectTiming(
							i, proxyFgMs, _presenter->LastFrameGenSubFrames(), _presenter->IsFrameGenTimingEstimated());
						break;
					}
				}
			}
		}
		if (_presentationRate.Profiling()) {
			_presentationRate.RecordIntervals(_presenter->TakePresentationIntervals());
		}
	}
	if (submitted && uiInIndependentLayer) {
		const bool piggybackOverlay = overlayColorChanged || _HasPendingOverlayAction() ||
			_isPassThroughActive || _cursorDrawer.IsBackgroundDependent() ||
			(hasCursorDrawer && (_cursorDrawer.NeedRedraw() || _cursorDrawer.HasVisibilityTransition())) ||
			_overlayDrawer.NeedRedraw(_stepTimer.FPS());
		if (piggybackOverlay) {
			_FrontendOverlayRender(overlayColorChanged ||
				_isPassThroughActive || _cursorDrawer.IsBackgroundDependent(), contentFrame);
		} else if (contentFrame) {
			if (hasCursorDrawer) {
				_cursorDrawer.AcknowledgeUnchangedOriginal();
			}
			_overlayPresentationClock.ContentPresented(std::chrono::steady_clock::now());
		}
	}
	return submitted;
}

float Renderer::_ResolveOverlayHdrWhiteScale(ID3D11Texture2D* target, const HdrFrameMetadata& frame) noexcept {
	const auto& window = ScalingWindow::Get();
	const bool hdrOutput = window.Options().IsHdrCompatibilityEnabled();
	D3D11_TEXTURE2D_DESC desc{};
	if (hdrOutput) {
		target->GetDesc(&desc);
		const HMONITOR monitor = MonitorFromWindow(window.Handle(), MONITOR_DEFAULTTONEAREST);
		if (!_overlayWhiteMonitor || _overlayWhiteMonitor != monitor) {
			_overlayWhiteMonitor = monitor;
			_overlayMonitorSdrWhiteNits = Win32Helper::GetMonitorSdrWhiteNits(monitor);
		}
	}
	return ResolveOverlayWhiteScale(hdrOutput, desc.Format, frame, _overlayMonitorSdrWhiteNits);
}

void Renderer::_DrawOverlay(ID3D11Texture2D* target, const HdrFrameMetadata& frame, POINT drawOffset) noexcept {
	const auto& window = ScalingWindow::Get();
	const bool hdrOutput = window.Options().IsHdrCompatibilityEnabled();
	D3D11_TEXTURE2D_DESC desc{};
	if (hdrOutput) {
		target->GetDesc(&desc);
		const HMONITOR monitor = MonitorFromWindow(window.Handle(), MONITOR_DEFAULTTONEAREST);
		if (!_overlayWhiteMonitor || _overlayWhiteMonitor != monitor) {
			_overlayWhiteMonitor = monitor;
			_overlayMonitorSdrWhiteNits = Win32Helper::GetMonitorSdrWhiteNits(monitor);
		}
	}
	FrameTrace::Scope traceSnapshot(FrameTrace::Event::FrontendOverlaySnapshot);
	EffectsProfilerSnapshot profile{};
	if (_effectsProfiler.IsProfiling()) {
		if (_HasProxyFrameGenerator() && _presenter) {
			const float proxyFgMs = _presenter->LastFrameGenGpuMilliseconds();
			if (proxyFgMs > 0.0f) {
				for (uint32_t i = 0; i < _activeEffectDescs.size(); ++i) {
					const auto fg = ClassifyFrameGenerationEffect(_activeEffectDescs[i]->name);
					if (fg == FrameGenerationEffectKind::FSR3 || fg == FrameGenerationEffectKind::XeSSX2 ||
						fg == FrameGenerationEffectKind::XeSSMultiFrame) {
						_effectsProfiler.SetExternalEffectTiming(
							i, proxyFgMs, _presenter->LastFrameGenSubFrames(), _presenter->IsFrameGenTimingEstimated());
						break;
					}
				}
			}
		}
		profile = _effectsProfiler.GetSnapshot();
		_presenter->SetProfilerEnabled(_presentationRate.Profiling() && profile.history.Active() && !profile.history.Suspended());
		if (profile.history.Active())
			_presentationRate.SynchronizeProfile(profile.generation, profile.history.Suspended());
		if (_presentationRate.Profiling() && !_presenter->HasIndependentOverlay())
			_presentationRate.RecordIntervals(_presenter->TakePresentationIntervals());
	}
	traceSnapshot.End();
	FrameTrace::Scope traceOverlay(FrameTrace::Event::FrontendOverlayDraw);
	_overlayDrawer.Draw(_stepTimer.FPS(), profile, drawOffset,
		ResolveOverlayWhiteScale(hdrOutput, desc.Format, frame, _overlayMonitorSdrWhiteNits));
}

bool Renderer::_FrontendOverlayRender(bool contentChanged, bool fromContent) noexcept {
	if (!_presenter->HasIndependentOverlay()) {
		return false;
	}
	// Content-piggybacked updates and comparison/XOR backgrounds follow content directly;
	// standalone overlay/cursor replays are paced by the 60 Hz floor policy.
	if (!contentChanged && !fromContent && !_CanRenderOverlay()) return false;

	const auto& window = ScalingWindow::Get();
	const uint64_t overlayActionRevision = _overlayActionRevision;
	const uint32_t diagnosticReasons = _FrontendDiagnosticReasons();
	const bool hasCursorDrawer = !window.IsMonitorCapture();
	const bool hdrOutput = window.Options().IsHdrCompatibilityEnabled();
	float preHdrWhiteScale = 0.0f;
	if (hdrOutput) {
		const HMONITOR monitor = MonitorFromWindow(window.Handle(), MONITOR_DEFAULTTONEAREST);
		if (!_overlayWhiteMonitor || _overlayWhiteMonitor != monitor) {
			_overlayWhiteMonitor = monitor;
			_overlayMonitorSdrWhiteNits = Win32Helper::GetMonitorSdrWhiteNits(monitor);
		}
		preHdrWhiteScale = ResolveOverlayWhiteScale(
			true, DXGI_FORMAT_R16G16B16A16_FLOAT, _frontendPresentedFrameMetadata, _overlayMonitorSdrWhiteNits);
	}

	// XeSS/FSR3 draw their UI in this independent layer, not in _FrontendRender.
	FrameTrace::SetFrame(_frontendPresentedFrameMetadata.frameId);
	const bool drawOverlay = _HasPendingOverlayAction() || _effectsProfiler.IsProfiling() ||
		!_overlayDrawer.CanBypassDraw();
	bool rebuildOverlay = drawOverlay &&
		(_HasPendingOverlayAction() || !_overlayDrawer.CanUseCachedDraw() ||
			_overlayDrawer.NeedRedraw(_stepTimer.FPS()));
	bool builtOverlayGeometry = false;
	if (rebuildOverlay) {
		FrameTrace::Scope traceSnapshot(FrameTrace::Event::FrontendOverlaySnapshot);
		EffectsProfilerSnapshot profile{};
		if (_effectsProfiler.IsProfiling()) {
			if (_HasProxyFrameGenerator() && _presenter) {
				const float proxyFgMs = _presenter->LastFrameGenGpuMilliseconds();
				if (proxyFgMs > 0.0f) {
					for (uint32_t i = 0; i < _activeEffectDescs.size(); ++i) {
						const auto fg = ClassifyFrameGenerationEffect(_activeEffectDescs[i]->name);
						if (fg == FrameGenerationEffectKind::FSR3 || fg == FrameGenerationEffectKind::XeSSX2 ||
							fg == FrameGenerationEffectKind::XeSSMultiFrame) {
							_effectsProfiler.SetExternalEffectTiming(
								i, proxyFgMs, _presenter->LastFrameGenSubFrames(), _presenter->IsFrameGenTimingEstimated());
							break;
						}
					}
				}
			}
			profile = _effectsProfiler.GetSnapshot();
			_presenter->SetProfilerEnabled(_presentationRate.Profiling() && profile.history.Active() && !profile.history.Suspended());
			if (profile.history.Active())
				_presentationRate.SynchronizeProfile(profile.generation, profile.history.Suspended());
		}
		traceSnapshot.End();
		FrameTrace::Scope traceOverlay(FrameTrace::Event::FrontendOverlayDraw);
		builtOverlayGeometry = _overlayDrawer.BuildFrame(_stepTimer.FPS(), profile, preHdrWhiteScale);
	}

	const bool uiHasGeometry = drawOverlay && (rebuildOverlay ? builtOverlayGeometry : _overlayDrawer.HasRenderedGeometry());
	const bool cursorVisible = hasCursorDrawer && _cursorDrawer.HasVisibleCursor();
	const bool overlayHasContent = _isPassThroughActive || uiHasGeometry || cursorVisible;
	if (!overlayHasContent) {
		// True dormant mode: zero BeginOverlayFrame / Clear / Present while UI and
		// software cursor have no visible geometry (e.g. 1:1 native hardware cursor).
		if (rebuildOverlay) {
			_overlayDrawer.RenderPrepared(POINT{}, preHdrWhiteScale);
			_overlayDrawer.OnPresentSucceeded();
		}
		if (hasCursorDrawer) {
			_cursorDrawer.SkipDraw();
			_cursorDrawer.OnPresent(true, true);
		}
		_presenter->SetOverlayContentVisible(false);
		_presentedOverlayActionRevision = overlayActionRevision;
		return true;
	}

	_presenter->SetOverlayContentVisible(true);
	winrt::com_ptr<ID3D11Texture2D> frameTex;
	winrt::com_ptr<ID3D11RenderTargetView> frameRtv;
	POINT drawOffset{};
	if (!_presenter->BeginOverlayFrame(frameTex, frameRtv, drawOffset)) {
		if (rebuildOverlay) _overlayDrawer.OnPresentFailed();
		return false;
	}

	const float hdrWhiteScale = _ResolveOverlayHdrWhiteScale(
		frameTex.get(), _frontendPresentedFrameMetadata);

	ID3D11DeviceContext4* d3dDC = _frontendResources.GetD3DDC();
	d3dDC->ClearState();
	const RECT& rendererRect = ScalingWindow::Get().RendererRect();
	const D3D11_RECT clearRect{
		drawOffset.x,
		drawOffset.y,
		drawOffset.x + (rendererRect.right - rendererRect.left),
		drawOffset.y + (rendererRect.bottom - rendererRect.top)
	};
	static constexpr FLOAT CLEAR_TRANSPARENT[4]{};
	ID3D11Texture2D* cursorBackground =
		_frontendPresentedBaseValid ? _frontendPresentedBaseTexture.get() : nullptr;
	if (_isPassThroughActive) {
		if (auto reference = _passThroughFrames.FrontendTexture(true)) {
			D3D11_TEXTURE2D_DESC targetDesc{}, refDesc{};
			frameTex->GetDesc(&targetDesc);
			reference->GetDesc(&refDesc);
			if (drawOffset.x == 0 && drawOffset.y == 0 &&
				targetDesc.Width == refDesc.Width && targetDesc.Height == refDesc.Height) {
				d3dDC->CopyResource(frameTex.get(), reference);
				VRRPerformance::Record(VRRPerformance::Event::FullSceneCopy);
			} else {
				static constexpr FLOAT BLACK[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
				d3dDC->ClearView(frameRtv.get(), BLACK, &clearRect, 1);
				VRRPerformance::Record(VRRPerformance::Event::TargetClear);
				d3dDC->CopySubresourceRegion(frameTex.get(), 0,
					UINT(drawOffset.x + _destRect.left - rendererRect.left),
					UINT(drawOffset.y + _destRect.top - rendererRect.top),
					0, reference, 0, nullptr);
				VRRPerformance::Record(VRRPerformance::Event::RegionSceneCopy);
			}
			cursorBackground = reference;
		} else {
			d3dDC->ClearView(frameRtv.get(), CLEAR_TRANSPARENT, &clearRect, 1);
			VRRPerformance::Record(VRRPerformance::Event::TargetClear);
		}
	} else {
		d3dDC->ClearView(frameRtv.get(), CLEAR_TRANSPARENT, &clearRect, 1);
		VRRPerformance::Record(VRRPerformance::Event::TargetClear);
	}
	ID3D11RenderTargetView* target = frameRtv.get();
	d3dDC->OMSetRenderTargets(1, &target, nullptr);
	if (drawOverlay && !rebuildOverlay) {
		if (!_overlayDrawer.DrawCached(drawOffset, hdrWhiteScale)) {
			_DrawOverlay(frameTex.get(), _frontendPresentedFrameMetadata, drawOffset);
			VRRPerformance::Record(VRRPerformance::Event::OverlayDraw);
			rebuildOverlay = true;
		}
	} else if (rebuildOverlay) {
		_overlayDrawer.RenderPrepared(drawOffset, hdrWhiteScale);
		VRRPerformance::Record(VRRPerformance::Event::OverlayDraw);
	}
	if (hasCursorDrawer) {
		if (cursorVisible) {
			FrameTrace::Scope traceCursor(FrameTrace::Event::FrontendCursorDraw);
			_cursorDrawer.Draw(frameTex.get(), drawOffset, cursorBackground, hdrWhiteScale);
			VRRPerformance::Record(VRRPerformance::Event::CursorDraw);
		} else {
			_cursorDrawer.SkipDraw();
		}
	}
	ID3D11RenderTargetView* nullTarget = nullptr;
	d3dDC->OMSetRenderTargets(1, &nullTarget, nullptr);
	frameRtv = nullptr;
	frameTex = nullptr;
	const bool submitted = _presenter->EndOverlayFrame();
	VRRPerformance::Record(submitted ? VRRPerformance::Event::IndependentOverlaySubmit : VRRPerformance::Event::FailedSubmit);
	if (submitted) VRRPerformance::AuxiliaryReasons(diagnosticReasons);
	if (hasCursorDrawer) _cursorDrawer.OnPresent(submitted, true);
	if (submitted) {
		if (rebuildOverlay) _overlayDrawer.OnPresentSucceeded();
		const auto presentedNow = std::chrono::steady_clock::now();
		if (fromContent) {
			_overlayPresentationClock.ContentPresented(presentedNow);
		} else {
			_overlayPresentationClock.Presented(presentedNow);
		}
		_presentedOverlayActionRevision = overlayActionRevision;
	} else {
		if (rebuildOverlay) _overlayDrawer.OnPresentFailed();
	}
	return submitted;
}

uint32_t Renderer::_FrontendDiagnosticReasons() noexcept {
	if (!VRRPerformance::Enabled() || ScalingWindow::Get().IsMonitorCapture()) return 0;
	// Non-exclusive causes, sampled before drawing drains the input queues.
	return (_cursorDrawer.NeedRedraw() ? 1u : 0u) |
		(_overlayDrawer.NeedRedraw(_stepTimer.FPS()) ? 2u : 0u) |
		((_HasPendingOverlayAction() || _overlayDrawer.HasCriticalInput()) ? 4u : 0u) |
		((_isPassThroughActive || _cursorDrawer.IsBackgroundDependent()) ? 8u : 0u);
}

bool Renderer::Render(bool force, bool waitForGpu) noexcept {
	if (_presenter && _presenter->HasFatalError()) { _ReportPresenterFailure(); return false; }
	_ReconcilePassThroughAvailability();
	if (_pendingFrontendFrame) return _SubmitFrontendFrame();
	_frontendPacingDeadline.reset();
	// In synchronous DLSSFG mode regular capture work remains owned by the FIFO.
	// RenderOverlay uses the stable frontend copy and never consumes a ring slot.
	if (_HasSoftwareFrameGenerator() &&
		_synchronousFramePresentationEnabled.load(std::memory_order_acquire)) {
		// Timed overlays must advance even when a static source produces no
		// FIFO work. RenderOverlay only redraws the last presented stable image.
		return RenderOverlay();
	}

	const uint32_t sharedTextureSlot = _FrontendContentSlot();
	const bool hasNewBackendFrame =
		_lastAccessMutexKeys[sharedTextureSlot] !=
		_sharedTextureMutexKeys[sharedTextureSlot].load(std::memory_order_relaxed) ||
		(_frameSyncEnabled && _frameSyncUsesSharedSlot &&
			_frameSyncAcknowledgedKey.load(std::memory_order_acquire) !=
			_sharedTextureMutexKeys[sharedTextureSlot].load(std::memory_order_acquire));
	FrameTrace::Mark(FrameTrace::Event::RenderDecision,
		(force ? 1 : 0) | (hasNewBackendFrame ? 2 : 0) |
		(_frontendBaseNeedsPresent ? 4 : 0) | (_isPassThroughActive ? 8 : 0));
	if (!hasNewBackendFrame) {
		_TryConsumePendingPassThrough();
	}
	// Comparison/forced UI refresh can mark the stable base as pending. Keep
	// updating the independent overlay without resubmitting that source ID or
	// leaving the pending flag stuck after FSR's duplicate-history guard.
	if (_HasProxyFrameGenerator() && (_frontendBaseNeedsPresent || force) &&
		!hasNewBackendFrame && _frontendPresentedBaseValid &&
		_frontendFrameMetadata.frameId == _frontendPresentedFrameMetadata.frameId &&
		_frontendFrameMetadata.captureSequence == _frontendPresentedFrameMetadata.captureSequence &&
		_frontendFrameMetadata.resourceGeneration == _frontendPresentedFrameMetadata.resourceGeneration &&
		_frontendFrameMetadata.outputHistoryRevision == _frontendPresentedFrameMetadata.outputHistoryRevision) {
		if (_frontendBaseNeedsPresent) {
			_frontendBaseNeedsPresent = false;
			_AcknowledgeProxyFgSlot(sharedTextureSlot, _lastAccessMutexKeys[sharedTextureSlot]);
			if (HasPendingContent()) {
				PostMessage(ScalingWindow::Get().Handle(), CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
			}
		}
		return _TryIdleRedraw() || _FrontendOverlayRender();
	}
	if ((_hasFrameGeneration || _UsesVrrCaptureRefresh() || _idleRedrawRate.load(std::memory_order_acquire) > 0.0) &&
		!hasNewBackendFrame && !_frontendBaseNeedsPresent && _TryIdleRedraw()) return true;
	if (!force && !hasNewBackendFrame && !_frontendBaseNeedsPresent) {
		if (!_frontendPresentedBaseValid && _lastAccessMutexKeys[sharedTextureSlot] == 0) {
			// 第一帧尚未完成
			return false;
		}
		const bool overlayPending = _HasPendingOverlayAction() ||
			(!ScalingWindow::Get().IsMonitorCapture() && _cursorDrawer.NeedRedraw()) ||
			_overlayDrawer.NeedRedraw(_stepTimer.FPS());
		if (_HasProxyFrameGenerator()) {
			return overlayPending && _FrontendOverlayRender();
		}

		if (!overlayPending && !_presenter->NeedsRedraw()) {
			return false;
		}
	}

	if (_HasProxyFrameGenerator() && !hasNewBackendFrame && !_frontendBaseNeedsPresent)
		return _FrontendOverlayRender();
	const bool submitted = _FrontendRender(waitForGpu, sharedTextureSlot,
		nullptr, !hasNewBackendFrame && !_frontendBaseNeedsPresent);
	if (!submitted && _presenter && _presenter->HasIndependentOverlay() &&
		!_presenter->HasFatalError() && _frontendPresentedBaseValid) {
		const bool overlayPending = _HasPendingOverlayAction() ||
			(!ScalingWindow::Get().IsMonitorCapture() && _cursorDrawer.NeedRedraw()) ||
			_overlayDrawer.NeedRedraw(_stepTimer.FPS());
		if (overlayPending) {
			return _FrontendOverlayRender();
		}
	}
	return submitted;
}

bool Renderer::RenderOverlay() noexcept {
	// For regular/XeSS rendering, consume available content first. An input
	// message must not insert a replay of the old image ahead of the new one.
	if (!_HasSoftwareFrameGenerator() ||
		!_synchronousFramePresentationEnabled.load(std::memory_order_acquire)) {
		return Render();
	}
	// DLSS uses the content swap chain for its overlay. Do not spend its next
	// presentation opportunity replaying an old frame while FIFO content waits.
	// The next FIFO frame draws/acknowledges the same queued input. The atomic
	// count also covers frame notifications not yet dispatched by the UI thread.
	if (_HasSoftwareFrameGenerator() &&
		_synchronousFramePresentationEnabled.load(std::memory_order_acquire) &&
		_pendingDLSSFGFrontendFrames.load(std::memory_order_acquire) != 0) {
		return false;
	}
	_ReconcilePassThroughAvailability();
	_TryConsumePendingPassThrough();
	if (_TryIdleRedraw()) return true;
	const bool overlayPending = _HasPendingOverlayAction() ||
		_overlayDrawer.NeedRedraw(_stepTimer.FPS()) ||
		(!ScalingWindow::Get().IsMonitorCapture() && _cursorDrawer.NeedRedraw());
	if (!overlayPending && !_presenter->NeedsRedraw()) {
		return false;
	}
	if (_presenter->HasIndependentOverlay()) {
		return _FrontendOverlayRender();
	}
	if (!_frontendPresentedBaseValid) {
		return false;
	}
	return _FrontendRender(false,
		std::numeric_limits<uint32_t>::max(), nullptr, true);
}

bool Renderer::_TryIdleRedraw() noexcept {
	_idlePresentationClock.SetRate(_idleRedrawRate.load(std::memory_order_acquire));
	_idlePresentationClock.SetEnterDelay(_HasProxyFrameGenerator()
		? std::chrono::milliseconds(2000)
		: std::chrono::milliseconds(500));
	_idlePresentationClock.SetResumeConfirmWindow(_HasProxyFrameGenerator()
		? std::chrono::milliseconds(500)
		: std::chrono::milliseconds::zero());
	const auto remaining = TimeUntilIdleRedraw();
	if (!remaining || *remaining > std::chrono::nanoseconds::zero()) return false;
	const auto now = std::chrono::steady_clock::now();
	const bool vrrBridge = _IsVrrCaptureBridgeActive(now);
	if (!vrrBridge) _idlePresentationClock.Attempted(now);
	const bool submitted = _FrontendRender(false, std::numeric_limits<uint32_t>::max(), nullptr, true, nullptr, true);
	if (vrrBridge && !submitted)
		_vrrCaptureRefreshRetry = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
	return submitted;
}

bool Renderer::_UsesVrrCaptureRefresh() const noexcept {
	return ScalingWindow::Get().Options().isVRREnabled &&
		_frameSyncCaptureAheadEnabled && !_hasFrameGeneration && _presenter &&
		ActiveFrameSyncBackend() == FrameSyncBackend::FrontEdge && _presenter->IsVRREligible() &&
		_presenter->SupportsDeferredPresent() &&
		ScalingWindow::Get().Options().captureMethod == CaptureMethod::GraphicsCapture;
}

bool Renderer::_IsVrrCaptureBridgeActive(std::chrono::steady_clock::time_point now) const noexcept {
	return _UsesVrrCaptureRefresh() &&
		_lastFreshContentSubmission != std::chrono::steady_clock::time_point{} &&
		now - _lastFreshContentSubmission < std::chrono::milliseconds(250);
}

std::chrono::nanoseconds Renderer::FrontendPollInterval() const noexcept {
	const auto cursorPoll = _cursorDrawer.PollInterval();
	if (cursorPoll <= std::chrono::nanoseconds::zero()) {
		return std::chrono::nanoseconds::zero();
	}
	const auto base = std::min(_overlayPresentationClock.PollInterval(), cursorPoll);
	const auto& window = ScalingWindow::Get();
	const CursorManager* cm = window.TryGetCursorManager();
	const bool nativeHardwareCursor = cm && cm->IsNativeHardwareCursorActive();
	if (!nativeHardwareCursor && cm && !cm->IsCursorStationary(std::chrono::milliseconds(100))) {
		// Keep CPU cursor movement detection prompt (<= 2 ms) while
		// OverlayPresentationClock governs actual GPU presentation (60 Hz floor / follow-source).
		return std::min(base, std::chrono::nanoseconds(std::chrono::milliseconds(2)));
	}
	const bool canBackoff =
		!window.IsResizingOrMoving() &&
		(window.IsMonitorCapture() || !window.SrcTracker().IsMoving()) &&
		!_HasPendingOverlayAction() &&
		!_overlayDrawer.HasPendingInput() &&
		!_effectsProfiler.IsProfiling() &&
		_overlayDrawer.CanBackoffPoll() &&
		(!cm || ((nativeHardwareCursor || cm->IsCursorStationary()) && !cm->IsCursorOnOverlay() && !cm->IsCursorCapturedOnOverlay()));
	// Keep stationary polling responsive (<=4ms) because WS_EX_TRANSPARENT suppresses WM_MOUSEMOVE.
	return canBackoff ? std::max(base, std::chrono::nanoseconds(std::chrono::milliseconds(4))) : base;
}

void Renderer::SyncOverlayWindow() noexcept {
	if (_presenter) {
		_presenter->SyncOverlayWindow();
	}
}

bool Renderer::HasIndependentOverlay() const noexcept {
	return _presenter && _presenter->HasIndependentOverlay();
}

bool Renderer::HasPendingOverlayInput() const noexcept {
	return _overlayDrawer.HasPendingInput();
}

bool Renderer::HasUrgentOverlayInput() const noexcept {
	return _overlayDrawer.HasUrgentInput();
}

bool Renderer::HasCriticalOverlayInput() const noexcept {
	return _overlayDrawer.HasCriticalInput();
}

void Renderer::_ActivatePassThrough() noexcept {
	if (!_passThroughRequested || _isPassThroughActive) return;
	_isPassThroughActive = true;
	++_overlayActionRevision;
	_overlayDrawer.OnPassThroughActivated();
	Logger::Get().Info(fmt::format(
		"Pass through activated: referenceCapture={} independentOverlay={} (processing remains active)",
		_passThroughFrames.PresentedCaptureFrameId(),
		_presenter && _presenter->HasIndependentOverlay()));
}

void Renderer::_ReconcilePassThroughAvailability() noexcept {
	if (_passThroughRequested && !_passThroughFrames.FrontendMutex(0)) {
		SetPassThroughActive(false);
		_overlayDrawer.OnPassThroughCancelled();
	}
}

bool Renderer::HasPendingOverlayAction() const noexcept {
	return _HasPendingOverlayAction();
}

bool Renderer::HasPendingPassThrough() const noexcept {
	if (!_passThroughRequested || !_passThroughDemand.load(std::memory_order_acquire)) {
		return false;
	}
	const uint32_t slot = std::min(
		_latestSharedTextureSlot.load(std::memory_order_acquire),
		_sharedTextureSlotCount - 1);
	return _passThroughFrames.FrontendMutex(slot) != nullptr &&
		_passThroughMutexKeys[slot].load(std::memory_order_acquire) !=
		_lastPassThroughAccessKeys[slot];
}

bool Renderer::_TryConsumePendingPassThrough(uint32_t sharedTextureSlot) noexcept {
	if (!_passThroughRequested || !_passThroughDemand.load(std::memory_order_acquire)) {
		return false;
	}
	if (sharedTextureSlot >= _sharedTextureSlotCount) {
		sharedTextureSlot = std::min(
			_latestSharedTextureSlot.load(std::memory_order_acquire),
			_sharedTextureSlotCount - 1);
	}
	if (!_passThroughFrames.FrontendMutex(sharedTextureSlot)) {
		_ReconcilePassThroughAvailability();
		return false;
	}
	if (_passThroughMutexKeys[sharedTextureSlot].load(std::memory_order_acquire) ==
		_lastPassThroughAccessKeys[sharedTextureSlot]) {
		return false;
	}

	HRESULT ptHr = E_FAIL;
	bool consumed = false;
	bool disableFailed = false;
	{
		std::lock_guard accessLock(_sharedTextureAccessMutexes[sharedTextureSlot]);
		IDXGIKeyedMutex* ptMutex = _passThroughFrames.FrontendMutex(sharedTextureSlot);
		if (!ptMutex) {
			return false;
		}
		const uint64_t ptKey = _passThroughMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
		if (ptKey == _lastPassThroughAccessKeys[sharedTextureSlot]) {
			return false;
		}
		// If a new color frame also arrived on this slot, let _UpdateFrontendBase
		// consume color and reference together under one transaction.
		if (_lastAccessMutexKeys[sharedTextureSlot] !=
			_sharedTextureMutexKeys[sharedTextureSlot].load(std::memory_order_acquire)) {
			return false;
		}
		ptHr = AcquirePassThroughMutex(ptMutex, ptKey, 0);
		if (ptHr == S_OK) {
			consumed = _passThroughFrames.Consume(sharedTextureSlot);
			if (SUCCEEDED(ptMutex->ReleaseSync(ptKey + 1))) {
				_passThroughMutexKeys[sharedTextureSlot].store(ptKey + 1, std::memory_order_release);
				_lastPassThroughAccessKeys[sharedTextureSlot] = ptKey + 1;
			}
			if (consumed && _passThroughRefreshPending.exchange(false, std::memory_order_acq_rel)) {
				_passThroughDemand.store(_passThroughRequested, std::memory_order_release);
			}
		} else if (ptHr != HRESULT_FROM_WIN32(WAIT_TIMEOUT)) {
			disableFailed = _passThroughFrames.DisableSharing();
		}
	}

	if (ptHr == S_OK) {
		if (consumed) {
			_passThroughFrames.OnPresented();
			if (_passThroughRequested && !_isPassThroughActive) {
				_ActivatePassThrough();
			} else {
				++_overlayActionRevision;
			}
			return true;
		}
		if (_passThroughRequested) {
			SetPassThroughActive(false);
			_overlayDrawer.OnPassThroughCancelled();
			const auto& window = ScalingWindow::Get();
			if (const auto& report = window.Options().reportErrorDetails) {
				report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
					"Read pass-through reference frame / continuing processed output", 0);
			}
		}
		return false;
	}
	if (disableFailed) {
		if (_passThroughRequested) {
			SetPassThroughActive(false);
			_overlayDrawer.OnPassThroughCancelled();
		}
		const auto& window = ScalingWindow::Get();
		if (const auto& report = window.Options().reportErrorDetails) {
			report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
				"Acquire frontend reference / continuing effects", static_cast<uint32_t>(ptHr));
		}
	}
	return false;
}

bool Renderer::HasPendingContent() const noexcept {
	if (_pendingFrontendFrame || _frontendPacingDeadline) return true;
	if (_HasSoftwareFrameGenerator() &&
		_synchronousFramePresentationEnabled.load(std::memory_order_acquire)) {
		return _pendingDLSSFGFrontendFrames.load(std::memory_order_acquire) != 0;
	}
	const uint32_t slot = _FrontendContentSlot();
	return _frontendBaseNeedsPresent ||
		(_frameSyncEnabled && _frameSyncUsesSharedSlot &&
			_frameSyncAcknowledgedKey.load(std::memory_order_acquire) !=
			_sharedTextureMutexKeys[slot].load(std::memory_order_acquire)) || _lastAccessMutexKeys[slot] !=
		_sharedTextureMutexKeys[slot].load(std::memory_order_acquire);
}

bool Renderer::_CanRenderOverlay() noexcept {
	// Button/wheel/cancel edges, explicit toolbar actions, and cursor visibility
	// transitions remain immediate. Normal cursor moves and UI animations follow
	// OverlayPresentationClock (60 Hz floor + 18.5 ms anti-jitter grace after content).
	const auto now = std::chrono::steady_clock::now();
	const bool contentActive = !_inFrontEdgeGapRedraw &&
		(HasPendingContent() || _frontendWaitingOnBackendGpu ||
			_backendContentInFlight.load(std::memory_order_acquire));
	const bool immediate = _HasPendingOverlayAction() || _overlayDrawer.HasCriticalInput() ||
		_presenter->NeedsRedraw() ||
		ScalingWindow::Get().IsResizingOrMoving() ||
		_cursorDrawer.HasVisibilityTransition();
	const bool due = _overlayPresentationClock.IsDue(now, immediate);
	if (!due) FrameTrace::Mark(FrameTrace::Event::OverlayDeferred);
	if (!due) return false;
	if (immediate || _hasFrameGeneration || _presenter->HasIndependentOverlay() ||
		!contentActive || _overlayDrawer.HasUrgentInput() ||
		_overlayPresentationClock.InStandaloneFloor()) {
		_overlayContentionUntil.reset();
		return true;
	}
	// Yield at most 2 ms to an almost-complete backend frame so a 60 Hz display
	// never starves below 60 Hz while still avoiding token steals right before delivery.
	static constexpr auto MAX_CONTENTION_YIELD = std::chrono::nanoseconds(std::chrono::milliseconds(2));
	if (!_overlayContentionUntil) {
		_overlayContentionUntil = now + std::min(_overlayPresentationClock.PollInterval(), MAX_CONTENTION_YIELD);
	}
	if (now < *_overlayContentionUntil) {
		FrameTrace::Mark(FrameTrace::Event::OverlayContentionWait,
			std::chrono::duration_cast<std::chrono::nanoseconds>(*_overlayContentionUntil - now).count());
		return false;
	}
	return true;
}

void Renderer::_UpdateOverlayRefreshRate() noexcept {
	const HWND window = ScalingWindow::Get().Handle();
	const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
	if (monitor == _overlayMonitor && _overlayMonitor) return;
	_overlayMonitor = monitor;
	double refreshRate = GetDisplayRefreshRate(window);
	if (!(refreshRate >= 1.0 && refreshRate <= 1000.0)) {
		const double previous = _presentationRefreshRate.load(std::memory_order_acquire);
		refreshRate = (previous >= 1.0 && previous <= 1000.0) ? previous : 60.0;
	}
	_presentationRefreshRate.store(refreshRate, std::memory_order_release);
	_overlayPresentationClock.SetRefreshRate(refreshRate);
	const float userMinRate = ScalingWindow::Get().Options().minFrameRate;
	const double initialIdleRate = std::min(userMinRate > 0.0f ? double(userMinRate) : 60.0, refreshRate);
	_idlePresentationClock.SetRate(initialIdleRate);
	_idlePresentationClock.SetEnterDelay(_HasProxyFrameGenerator()
		? std::chrono::milliseconds(2000)
		: std::chrono::milliseconds(500));
	_idlePresentationClock.SetResumeConfirmWindow(_HasProxyFrameGenerator()
		? std::chrono::milliseconds(500)
		: std::chrono::milliseconds::zero());
	_cursorDrawer.SetDisplayRate(refreshRate);
	_cursorDrawer.ResetVisual();
	_frontEdgeClock.Reset();
	_overlayContentionUntil.reset();
	if (_backendThreadDispatcher && !_sessionLifetime->IsStopping()) {
		_backendThreadDispatcher.TryEnqueue([this] {
			if (!_sessionLifetime->IsStopping()) {
				_UpdateFrameRateLimits();
			}
		});
	}
	Logger::Get().Info(fmt::format("Overlay-only presentation interval: {:.3f} ms",
		std::chrono::duration<double, std::milli>(_overlayPresentationClock.Interval()).count()));
}


double Renderer::_FrameSyncFrameRate() const noexcept {
	return ResolvePresentationFrameRate(_liveFrontEdgeSyncFrameRate.load(std::memory_order_acquire),
		_existingBaseFrameRateLimit.load(std::memory_order_acquire),
		_presentationRefreshRate.load(std::memory_order_acquire), _configuredFrameGenerationMultiplier);
}

void Renderer::ApplyLivePerformanceSettings(
	const SessionPerformanceSettings& prevApplied,
	const SessionPerformanceSettings& nextApplied,
	GpuPriorityMode requestedGpuPriority,
	bool updateGpuProcessPriority
) noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();

	if (nextApplied.frameRefresh.contentMode == ContentFrameRateMode::Custom &&
		(prevApplied.frameRefresh.contentRate != nextApplied.frameRefresh.contentRate ||
		 prevApplied.frameRefresh.legacyContentLimit != nextApplied.frameRefresh.legacyContentLimit ||
		 prevApplied.frameRefresh.legacySourceTarget != nextApplied.frameRefresh.legacySourceTarget)) {
		const auto effective = EffectiveFrameRefreshSettings(
			nextApplied.frameRefresh, options.isSimpleFrameRefresh);
		const auto sync = effective.ContentSync();
		_liveFrontEdgeSyncFrameRate.store(sync.frameRate, std::memory_order_release);
		_liveNominalContentRate.store(
			effective.contentMode == ContentFrameRateMode::Auto ? 0.0f : effective.contentRate,
			std::memory_order_release);
		_liveUserMaxFrameRate.store(effective.ContentLimit().value_or(0.0f), std::memory_order_release);
		if (_frameSyncEnabled) {
			const double rate = _FrameSyncFrameRate();
			if (ActiveFrameSyncBackend() == FrameSyncBackend::FrontEdge && !_hasFrameGeneration) {
				_frontEdgeClock.SetInterval(std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::duration<double>(1.0 / rate)));
			}
			if (_presenter) {
				_presenter->SetBaseFrameRateLimit(rate);
			}
		}
		if (_backendThreadDispatcher && !_sessionLifetime->IsStopping()) {
			_backendThreadDispatcher.TryEnqueue([this] {
				if (!_sessionLifetime->IsStopping()) {
					_UpdateFrameRateLimits();
				}
			});
		}
	}

	if (prevApplied.frameRefresh.targetFrameQueue != nextApplied.frameRefresh.targetFrameQueue) {
		_liveTargetFrameQueue.store(nextApplied.frameRefresh.targetFrameQueue, std::memory_order_release);
		if (_presenter) {
			_presenter->UpdateTargetFrameQueue(nextApplied.frameRefresh.targetFrameQueue);
		}
	}

	if (prevApplied.duplicateFrameDetectionMode != nextApplied.duplicateFrameDetectionMode) {
		const bool dynamicStats = options.developerDynamicStatsAvailable &&
			nextApplied.duplicateFrameDetectionMode == DuplicateFrameDetectionMode::Dynamic;
		if (_backendThreadDispatcher && !_sessionLifetime->IsStopping()) {
			_backendThreadDispatcher.TryEnqueue([this, mode = nextApplied.duplicateFrameDetectionMode, dynamicStats] {
				if (!_sessionLifetime->IsStopping() && _frameSource) {
					_frameSource->SetDuplicateFrameDetectionMode(mode, dynamicStats);
				}
			});
		}
	}

	if (updateGpuProcessPriority) {
		if (_backendThreadDispatcher && !_sessionLifetime->IsStopping()) {
			_backendThreadDispatcher.TryEnqueue([this, mode = requestedGpuPriority] {
				if (_sessionLifetime->IsStopping()) return;
				_desiredGpuPriority = mode;
				_gpuPriorityRealtimeDenied = (mode == GpuPriorityMode::Realtime &&
					!Win32Helper::EnableIncreaseBasePriorityPrivilege());
				_gpuPriorityVerified = false;
				_gpuPriorityFailureLogged = false;
				SetConfiguredD3D12QueuePolicy(mode, _hasFrameGeneration, false);
				_EnsureGpuPriority(true);
			});
		}
	}
}

std::optional<std::chrono::nanoseconds> Renderer::TimeUntilOverlayRedraw() const noexcept {
	if (!_presenter || !_frontendPresentedBaseValid ||
		_sessionLifetime->IsStopping() || _presenter->HasFatalError()) {
		return std::nullopt;
	}
	const auto now = std::chrono::steady_clock::now();
	const bool hasCursorDrawer = !ScalingWindow::Get().IsMonitorCapture();
	const auto cursorRemaining = hasCursorDrawer
		? _cursorDrawer.TimeUntilRedraw(now)
		: std::nullopt;
	const bool overlayNeedsRedraw = _overlayDrawer.NeedRedraw(_stepTimer.FPS());
	const bool immediateAction = _HasPendingOverlayAction() ||
		_overlayDrawer.HasCriticalInput() ||
		(hasCursorDrawer && _cursorDrawer.HasVisibilityTransition());
	if (immediateAction) {
		return std::chrono::nanoseconds::zero();
	}
	if (!cursorRemaining && !overlayNeedsRedraw) {
		return std::nullopt;
	}
	auto result = _overlayPresentationClock.Remaining(now);
	if (!_presenter->HasIndependentOverlay() && _overlayContentionUntil && now < *_overlayContentionUntil) {
		const auto contentionRemaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
			*_overlayContentionUntil - now);
		result = std::max(result, contentionRemaining);
	}
	return result;
}

std::optional<std::chrono::nanoseconds> Renderer::TimeUntilIdleRedraw() const noexcept {
	const bool vrrCaptureRefresh = _UsesVrrCaptureRefresh();
	const double idleRate = _idleRedrawRate.load(std::memory_order_acquire);
	if ((!_hasFrameGeneration && !vrrCaptureRefresh && idleRate <= 0.0) || !_presenter || !_frontendPresentedBaseValid || HasPendingContent() ||
		_backendContentInFlight.load(std::memory_order_acquire) || !_captureAllowsIdle.load(std::memory_order_acquire) ||
		_sessionLifetime->IsStopping() || ScalingWindow::Get().IsResizingOrMoving() || _presenter->HasFatalError())
		return std::nullopt;
	const auto now = std::chrono::steady_clock::now();
	if (vrrCaptureRefresh && _lastFreshContentSubmission != std::chrono::steady_clock::time_point{} &&
		now - _lastFreshContentSubmission < std::chrono::milliseconds(250)) {
		const auto minimumCaptureGap = std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::duration<double>(2.0 / _FrameSyncFrameRate()));
		return std::max(std::chrono::nanoseconds::zero(),
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::max(std::max(_frontEdgeClock.Due(now), _vrrCaptureRefreshRetry),
					_lastFreshContentSubmission + minimumCaptureGap) - now));
	}
	if (idleRate <= 0.0) return std::nullopt;
	const auto remaining = _idlePresentationClock.Remaining(now);
	return remaining ? std::optional(std::chrono::duration_cast<std::chrono::nanoseconds>(*remaining)) : std::nullopt;
}

bool Renderer::WaitForFrontendWork(std::chrono::nanoseconds maximumWait) noexcept {
	FrameTrace::Scope traceWait(FrameTrace::Event::FrontendWait);
	if (_frontendWaitingOnBackendGpu && _frontendContentReadyEvent &&
		WaitForSingleObject(_frontendContentReadyEvent.get(), 0) == WAIT_OBJECT_0) {
		_frontendWaitingOnBackendGpu = false;
		return true;
	}
	if (maximumWait <= std::chrono::nanoseconds::zero()) return false;
	const bool capacityBusy = _presenter && _presenter->WasFrameCapacityBusy();
	HANDLE contentReadyEvent = (_frontendWaitingOnBackendGpu && _frontendContentReadyEvent)
		? _frontendContentReadyEvent.get() : nullptr;
	const auto consumedContentReady = [this, contentReadyEvent](DWORD waitResult) noexcept {
		if (!contentReadyEvent) return false;
		if (waitResult == WAIT_OBJECT_0 + 1 ||
			(!_frontendPacingTimer && waitResult == WAIT_OBJECT_0) ||
			WaitForSingleObject(contentReadyEvent, 0) == WAIT_OBJECT_0) {
			_frontendWaitingOnBackendGpu = false;
			return true;
		}
		return false;
	};
	if (const auto idleWait = TimeUntilIdleRedraw();
		idleWait && !HasPendingContent() && !capacityBusy &&
		*idleWait <= maximumWait) {
		traceWait.Data(static_cast<int64_t>(FrameTrace::FrontendWaitReason::IdleReplay));
		const DWORD waitResult = WaitForFramePacing(
			std::min(maximumWait, *idleWait), _frontendPacingTimer, contentReadyEvent);
		return consumedContentReady(waitResult);
	}
	if (_frontendPacingDeadline) {
		traceWait.Data(static_cast<int64_t>(FrameTrace::FrontendWaitReason::Deadline));
		const auto now = std::chrono::steady_clock::now();
		const auto remaining = *_frontendPacingDeadline - now;
		if (remaining <= std::chrono::nanoseconds::zero()) return false;
		auto waitLimit = std::min(remaining, std::max(maximumWait,
			std::chrono::nanoseconds(std::chrono::milliseconds(8))));
		if (remaining >= std::chrono::milliseconds(2)) {
			if (const auto overlayWait = TimeUntilOverlayRedraw();
				overlayWait && *overlayWait < remaining) {
				const bool immediateAction = _HasPendingOverlayAction() || _overlayDrawer.HasCriticalInput();
				const auto effectiveOverlayWait = immediateAction
					? *overlayWait
					: std::max(*overlayWait, _overlayPresentationClock.Remaining(now));
				waitLimit = std::min(waitLimit, std::max(std::chrono::nanoseconds::zero(), effectiveOverlayWait));
			}
		}
		WaitForFramePacing(waitLimit, _frontendPacingTimer);
		return false;
	}
	const bool independentOverlay = _presenter && _presenter->HasIndependentOverlay();
	const DWORD ms = static_cast<DWORD>(std::max<int64_t>(0,
		(maximumWait.count() + 999'999) / 1'000'000));
	const DWORD capacityMs = (HasPendingContent() && capacityBusy && !independentOverlay)
		? std::max<DWORD>(ms, 16) : ms;
	const bool cursorPending = !ScalingWindow::Get().IsMonitorCapture() && _cursorDrawer.NeedRedraw();
	const bool cursorScheduled = !ScalingWindow::Get().IsMonitorCapture() &&
		_cursorDrawer.TimeUntilRedraw(std::chrono::steady_clock::now()).has_value();
	const bool uiOrCursorPending = _HasPendingOverlayAction() || cursorPending ||
		_overlayDrawer.NeedRedraw(_stepTimer.FPS());
	// On an independent overlay, WaitForFrameCapacity takes coarse DWORD ms and
	// would overshoot sub-ms 240/300 Hz cursor/overlay deadlines; use the
	// high-resolution pacing timer (+ backend content-ready event) instead.
	const bool skipCapacityForSubMsOverlay = independentOverlay &&
		(uiOrCursorPending || cursorScheduled) && maximumWait < std::chrono::milliseconds(4);
	const bool waitOnCapacity = capacityBusy && !skipCapacityForSubMsOverlay &&
		!_frontendWaitingOnBackendGpu &&
		(independentOverlay
			? HasPendingContent()
			: (HasPendingContent() || uiOrCursorPending || !_hasFrameGeneration));
	if (waitOnCapacity) {
		traceWait.Data(static_cast<int64_t>(FrameTrace::FrontendWaitReason::Capacity), capacityMs);
		if (_presenter->WaitForFrameCapacity(capacityMs)) {
			return true;
		}
	}
	traceWait.Data(static_cast<int64_t>(FrameTrace::FrontendWaitReason::Message), ms);
	const DWORD waitResult = WaitForFramePacing(maximumWait, _frontendPacingTimer, contentReadyEvent);
	return consumedContentReady(waitResult);
}

void Renderer::_RecordDLSSFGFrontendTimings(
	bool usesFrameLatencyWaitableObject,
	const PresentationJobTiming& timings,
	bool dropped
) noexcept {
	if (!_dlssFgFrontendTimingModeInitialized ||
		_dlssFgFrontendTimingUsesWaitableObject != usesFrameLatencyWaitableObject) {
		_dlssFgFrontendTimingModeInitialized = true;
		_dlssFgFrontendTimingUsesWaitableObject = usesFrameLatencyWaitableObject;
		_dlssFgFrontendTimingFrames = 0;
		_dlssFgFrontendPacingWait = {};
		_dlssFgFrontendCapacityWait = _dlssFgFrontendResourceWait = {};
		_dlssFgFrontendCpu = _dlssFgFrontendQueueAge = {};
		_dlssFgFrontendDropped = 0;
		_dlssFgFrontendBeginFrame = {};
		_dlssFgFrontendDraw = {};
		_dlssFgFrontendEndFrame = {};
		_dlssFgRingWaitNanoseconds.exchange(0, std::memory_order_relaxed);
		_dlssFgRingWaitSamples.exchange(0, std::memory_order_relaxed);
	}

	++_dlssFgFrontendTimingFrames;
	_dlssFgFrontendPacingWait += timings.deadline;
	_dlssFgFrontendCapacityWait += timings.capacity;
	_dlssFgFrontendResourceWait += timings.resource;
	_dlssFgFrontendCpu += timings.cpu;
	_dlssFgFrontendQueueAge += std::chrono::steady_clock::now() - timings.enqueued;
	_dlssFgFrontendDropped += dropped ? 1 : 0;
	_dlssFgFrontendBeginFrame += timings.beginFrame;
	_dlssFgFrontendDraw += timings.draw;
	_dlssFgFrontendEndFrame += timings.endFrame;
	if (_dlssFgFrontendTimingFrames < 120) {
		return;
	}

	const uint64_t ringWaitNanoseconds =
		_dlssFgRingWaitNanoseconds.exchange(0, std::memory_order_relaxed);
	const uint64_t ringWaitSamples =
		_dlssFgRingWaitSamples.exchange(0, std::memory_order_relaxed);
	const auto averageMilliseconds = [frames = _dlssFgFrontendTimingFrames](
		std::chrono::nanoseconds total) noexcept {
		return std::chrono::duration<double, std::milli>(total).count() / frames;
	};
	const double averageRingWaitMilliseconds = ringWaitSamples ?
		double(ringWaitNanoseconds) / 1'000'000.0 / ringWaitSamples : 0.0;
	Logger::Get().Info(fmt::format(
		"DLSSFG frontend timing: mode={} completed={} dropped={} paceWait={:.3f} ms "
		"capacityRetry={:.3f} ms resourceRetry={:.3f} ms cpuWall={:.3f} ms fifoAge={:.3f} ms "
		"beginFrame={:.3f} ms draw={:.3f} ms endFrame={:.3f} ms "
		"ringWait={:.3f} ms",
		usesFrameLatencyWaitableObject ? "deadline+DXGI" : "DWM",
		_dlssFgFrontendTimingFrames,
		_dlssFgFrontendDropped,
		averageMilliseconds(_dlssFgFrontendPacingWait),
		averageMilliseconds(_dlssFgFrontendCapacityWait),
		averageMilliseconds(_dlssFgFrontendResourceWait),
		averageMilliseconds(_dlssFgFrontendCpu),
		averageMilliseconds(_dlssFgFrontendQueueAge),
		averageMilliseconds(_dlssFgFrontendBeginFrame),
		averageMilliseconds(_dlssFgFrontendDraw),
		averageMilliseconds(_dlssFgFrontendEndFrame),
		averageRingWaitMilliseconds));

	_dlssFgFrontendTimingFrames = 0;
	_dlssFgFrontendPacingWait = {};
	_dlssFgFrontendCapacityWait = _dlssFgFrontendResourceWait = {};
	_dlssFgFrontendCpu = _dlssFgFrontendQueueAge = {};
	_dlssFgFrontendDropped = 0;
	_dlssFgFrontendBeginFrame = {};
	_dlssFgFrontendDraw = {};
	_dlssFgFrontendEndFrame = {};
}

DLSSFGFrameRenderResult Renderer::RenderDLSSFGFrame(
	uint32_t sharedTextureSlot,
	uint32_t sharedTextureGeneration,
	PresentationJobTiming& jobTiming
) noexcept {
	const auto attemptStart = std::chrono::steady_clock::now();
	_frontendPacingDeadline.reset();
	jobTiming.Resume(attemptStart);
	++jobTiming.attempts;
	bool retry = false;
	bool dropped = true;
	int64_t traceCompleted = 0;
	const uint64_t traceFrameId = FrameTrace::Enabled() && sharedTextureSlot < _sharedTextureSlotCount &&
		sharedTextureGeneration == _sharedTextureGeneration.load(std::memory_order_acquire)
		? _sharedTextureFrameIds[sharedTextureSlot].load(std::memory_order_acquire) : 0;
	auto waitReason = PresentationJobTiming::Wait::Resource;
	const auto finishAttempt = wil::scope_exit([&] {
		const auto now = std::chrono::steady_clock::now();
		jobTiming.cpu += now - attemptStart;
		if (retry) jobTiming.Retry(waitReason, now);
		else {
			_RecordDLSSFGFrontendTimings(_presenter->UsesFrameLatencyWaitableObject(), jobTiming, dropped);
		}
		if (FrameTrace::Enabled()) {
			const auto tick = traceCompleted ? traceCompleted : FrameTrace::Tick();
			if (!retry) FrameTrace::Record(FrameTrace::Event::FgDequeued, tick, tick, traceFrameId,
				sharedTextureSlot, sharedTextureGeneration);
			FrameTrace::Record(retry ? FrameTrace::Event::FgRetry :
				(dropped ? FrameTrace::Event::FgDropped : FrameTrace::Event::FgPresented),
				tick, tick, traceFrameId, sharedTextureSlot, sharedTextureGeneration);
		}
	});
	auto consumePendingFrame = [this, &traceCompleted]() noexcept {
		// Capture completion before waking the producer or releasing this slot.
		if (FrameTrace::Enabled()) traceCompleted = FrameTrace::Tick();
		uint32_t pending = _pendingDLSSFGFrontendFrames.load(std::memory_order_acquire);
		while (pending > 0 && !_pendingDLSSFGFrontendFrames.compare_exchange_weak(
			pending, pending - 1, std::memory_order_acq_rel)) {
		}
		if (_frameSyncConsumedEvent) SetEvent(_frameSyncConsumedEvent.get());
	};
	if (sharedTextureGeneration != _sharedTextureGeneration.load(std::memory_order_acquire)) {
		// An old notification must never release a slot or decrement a count
		// belonging to the new ring after resize/recovery.
		return DLSSFGFrameRenderResult::Dropped;
	}
	if (sharedTextureSlot >= _sharedTextureSlotCount) {
		consumePendingFrame();
		return DLSSFGFrameRenderResult::Dropped;
	}
	if (!_synchronousFramePresentationEnabled.load(std::memory_order_acquire)) {
		consumePendingFrame();
		if (_sharedTextureAvailableEvents[sharedTextureSlot]) {
			SetEvent(_sharedTextureAvailableEvents[sharedTextureSlot].get());
		}
		return DLSSFGFrameRenderResult::Dropped;
	}

	const auto pacingStart = std::chrono::steady_clock::now();
	const std::chrono::nanoseconds presentInterval(
		_sharedPresentIntervalNs[sharedTextureSlot].load(std::memory_order_acquire));
	const auto targetTime = _presentationClock.Due(pacingStart, presentInterval);
	if (presentInterval.count() > 0 && pacingStart < targetTime) {
		// The scheduler will wake on either input or the next short deadline. Do
		// not sleep in a FIFO job and make already queued input wait behind it.
		// When enough headroom remains (>= 2 ms, e.g. <60 FPS software FG output),
		// allow a changed cursor/overlay to redraw on the last presented base
		// without consuming the FIFO slot or altering the pacing deadline.
		if (targetTime - pacingStart >= std::chrono::milliseconds(2) &&
			_frontendPresentedBaseValid && !_pendingFrontendFrame) {
			const bool overlayPending = _HasPendingOverlayAction() ||
				(!ScalingWindow::Get().IsMonitorCapture() && _cursorDrawer.NeedRedraw()) ||
				_overlayDrawer.NeedRedraw(_stepTimer.FPS());
			if (overlayPending && _CanRenderOverlay()) {
				(void)_FrontendRender(false, std::numeric_limits<uint32_t>::max(), nullptr, true);
			}
		}
		retry = true;
		waitReason = PresentationJobTiming::Wait::Deadline;
		_frontendPacingDeadline = targetTime;
		return DLSSFGFrameRenderResult::Retry;
	}

	FrontendRenderTimings timings;
	bool droppedFrame = false;
	const bool presented = _FrontendRender(
		false, sharedTextureSlot, &timings, false, &droppedFrame);
	jobTiming.beginFrame += timings.beginFrame;
	jobTiming.draw += timings.draw;
	jobTiming.endFrame += timings.endFrame;
	if (droppedFrame) {
		consumePendingFrame();
		if (_sharedTextureAvailableEvents[sharedTextureSlot]) {
			SetEvent(_sharedTextureAvailableEvents[sharedTextureSlot].get());
		}
		return DLSSFGFrameRenderResult::Dropped;
	}
	if (!presented) {
		retry = true;
		waitReason = timings.capacityBusy ? PresentationJobTiming::Wait::Capacity : PresentationJobTiming::Wait::Resource;
		return DLSSFGFrameRenderResult::Retry;
	}
	const auto presentEnd = std::chrono::steady_clock::now();
	_presentationClock.Presented(presentEnd, targetTime, presentInterval);
	consumePendingFrame();
	if (_sharedTextureAvailableEvents[sharedTextureSlot]) {
		SetEvent(_sharedTextureAvailableEvents[sharedTextureSlot].get());
	}
	dropped = false;
	return DLSSFGFrameRenderResult::Presented;
}

bool Renderer::OnResize() noexcept {
	if (IsStopping()) return false;
	const auto stopResize = [this](std::string_view context, uint32_t code = 0) {
		_sessionLifetime->RequestStop();
		const auto& window = ScalingWindow::Get();
		if (const auto report = window.Options().reportErrorDetails) {
			report(window.SrcTracker().Handle(), ScalingError::ScalingFailedGeneral, context, code);
		} else window.ShowError(ScalingError::ScalingFailedGeneral);
		return false;
	};
	_cursorDrawer.OnPresent(false);
	_cursorDrawer.ResetVisual();
	if (_pendingFrontendFrame) {
		// A deferred Present has not performed flip-model RTV unbinding yet.
		// Drop the context's indirect back-buffer references before ResizeBuffers.
		_frontendResources.GetD3DDC()->ClearState();
		_frontendResources.GetD3DDC()->Flush();
		_overlayDrawer.OnPresentFailed();
	}
	_pendingFrontendFrame.reset();
	_frontendPacingDeadline.reset();
	_frontEdgeClock.Reset();
	_outputRefreshClock.Reset();
	_overlayPresentationClock.Reset();
	_lastFreshContentSubmission = {};
	_vrrCaptureRefreshRetry = {};
	_UpdateOverlayRefreshRate();
	_synchronousFramePresentationEnabled.store(false, std::memory_order_release);

	if (!_presenter->OnResize()) {
		Logger::Get().Error("更改呈现器尺寸失败");
		if (const auto* failure = _presenter->GetFailure(); failure && !failure->context.empty())
			return stopResize(failure->context, failure->code);
		return stopResize("Resize presentation output");
	}

	if (!ResetEvent(_backendTexturesReadyEvent.get())) {
		const DWORD error = GetLastError();
		Logger::Get().Win32Error("Reset backend texture readiness event failed");
		return stopResize("Reset backend resize completion event", error);
	}

	if (!_backendThreadDispatcher.TryEnqueue([this]() {
		bool completed = false;
		const auto publish = wil::scope_exit([&] {
			// If resources were partially rebuilt, do not let the backend frame loop resume.
			if (!completed) _sessionLifetime->RequestStop();
			_NotifyBackendTexturesReady(completed);
		});
		if (IsStopping()) return;
		_pendingFrameSyncOutput = nullptr;
		_pendingFrameSyncHasPhysicalCapture = false;
		_backendContentInFlight.store(false, std::memory_order_release);
		_pendingFrameGenerationInput = nullptr;
		_reflex.CompleteCapture();
		_fgInputClock.Reset();
		_frameSyncAcknowledgedKey.store(0, std::memory_order_release);
		ID3D11Texture2D* outputTexture = _ResizeEffects();
		if (!outputTexture) {
			Logger::Get().Error("_ResizeEffects 失败");
			return;
		}
		if (IsStopping()) return;

		if (!_CreateSharedTexture(outputTexture)) {
			Logger::Get().Win32Error("_CreateSharedTexture 失败");
			return;
		}
		if (IsStopping()) return;

		// 渲染完成再通知前端防止黑屏。前端会自动执行渲染，因此无需发送 WM_FRONTEND_RENDER
		FrameTrace::Mark(FrameTrace::Event::RenderReason, 3); // Resize.
		_BackendRender(outputTexture, FrameUpdateReason::RenderRefresh);
		completed = !IsStopping() && !_colorPipelineFailed;
	})) {
		Logger::Get().Error("Backend rejected resize request");
		return stopResize("Backend rejected resize request");
	}

	const DWORD resizeTimeoutMs = _hasNvidiaVfxBackend ? 20000 : 5000;
	if (!_WaitForBackendTextures(resizeTimeoutMs, "Wait for backend resize"))
		return stopResize(_backendHandshakeFailure.context, _backendHandshakeFailure.code);
	if (!_backendTexturesReady.load(std::memory_order_acquire)) return stopResize("Rebuild backend effect chain for resize");

	if (!_OpenFrontendSharedTextures()) {
		return stopResize("Open resized shared textures");
	}
	_ResetDLSSFGSlotEvents();
	_presentationClock.Reset();
	_synchronousFramePresentationEnabled.store(true, std::memory_order_release);

	_UpdateDestRect();
	return true;
}

void Renderer::OnEndResize() noexcept {
	bool shouldRedraw = false;
	_presenter->OnEndResize(shouldRedraw);

	if (shouldRedraw) {
		_FrontendRender();
	}
}

void Renderer::OnMove() noexcept {
	_presenter->OutputEnvironmentChanged();
	_cursorDrawer.ResetVisual();
	_UpdateOverlayRefreshRate();
	_UpdateDestRect();
}

void Renderer::Set3DInteractiveOverlay(bool active) noexcept {
	if (!ScalingWindow::Get().Options().Is3DGameMode()) return;
	const bool prev = _is3DInteractiveOverlay.exchange(active, std::memory_order_acq_rel);
	if (prev == active) return;
	_overlayDrawer.Set3DInteractiveOverlay(active);
	if (active) {
		POINT anchor{};
		GetCursorPos(&anchor);
		_virtualMouseAnchor = anchor;
		const LONG cx = (_destRect.left + _destRect.right) / 2;
		const LONG cy = (_destRect.top + _destRect.bottom) / 2;
		_virtualCursorX.store(cx, std::memory_order_relaxed);
		_virtualCursorY.store(cy, std::memory_order_relaxed);
		_overlayDrawer.SetVirtualCursor(POINT{ cx, cy });
		if (CursorManager* cm = ScalingWindow::Get().TryGetCursorManager()) {
			cm->Set3DInteractiveSuspended(true);
		}
		_hMouseHook.reset(SetWindowsHookEx(WH_MOUSE_LL, _LowLevelMouseHook, NULL, 0));
		if (!_hMouseHook) {
			Logger::Get().Win32Warn("SetWindowsHookEx(WH_MOUSE_LL) failed for 3D interactive overlay");
		}
	} else {
		_hMouseHook.reset();
		_overlayDrawer.SetVirtualCursor(std::nullopt);
		_overlayDrawer.ClearStates();
		_entered3DByParameters = false;
		if (!_overlayDrawer.IsToolbarPinned()) {
			_overlayDrawer.ToolbarState(ToolbarState::Off);
		}
		if (CursorManager* cm = ScalingWindow::Get().TryGetCursorManager()) {
			cm->Set3DInteractiveSuspended(false);
		}
	}
	++_overlayActionRevision;
}

void Renderer::On3DParameterPanelClosed() noexcept {
	if (Is3DInteractiveOverlay() && _entered3DByParameters) {
		Set3DInteractiveOverlay(false);
	}
}

void Renderer::InvokeOverlayAction(OverlayAction action) noexcept {
    const ScalingWindow& window = ScalingWindow::Get();
    if (action == OverlayAction::Screenshot) {
        TakeDisplayedScreenshot();
        return;
    }
    if (window.Options().Is3DGameMode()) {
        if (action == OverlayAction::EffectParameters) {
            const bool opening = !_overlayDrawer.IsEffectParametersVisible();
            _overlayDrawer.InvokeAction(action);
            if (opening) {
                if (!Is3DInteractiveOverlay()) {
                    _entered3DByParameters = true;
                    Set3DInteractiveOverlay(true);
                }
            } else if (Is3DInteractiveOverlay() && _entered3DByParameters) {
                Set3DInteractiveOverlay(false);
            }
            ++_overlayActionRevision;
            return;
        }
        if (action == OverlayAction::ToolbarPin) {
            if (_overlayDrawer.IsToolbarPinned()) {
                _overlayDrawer.ToolbarState(Is3DInteractiveOverlay() ? ToolbarState::AutoHide : ToolbarState::Off);
            } else {
                _overlayDrawer.ToolbarState(ToolbarState::AlwaysShow);
            }
            ++_overlayActionRevision;
            return;
        }
    }
    if (action == OverlayAction::Comparison) {
        _overlayDrawer.InvokeAction(action);
        return;
    }
    ++_overlayActionRevision;
    _overlayDrawer.InvokeAction(action);
}

void Renderer::RestoreOverlayState(const OverlaySessionState& state) noexcept {
	++_overlayActionRevision;
	_overlayDrawer.RestoreSessionState(state);
	Render();
}

bool Renderer::SetPassThroughActive(bool value) noexcept {
	if (_passThroughRequested == value) return true;
	// Note: value == false must NOT lock _sharedTextureAccessMutexes because
	// _UpdateFrontendBase may call SetPassThroughActive(false) while holding a slot lock.
	if (value) {
		if (!_passThroughFrames.FrontendMutex(0)) {
			const auto& window = ScalingWindow::Get();
			if (const auto& report = window.Options().reportErrorDetails) {
				report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
					"Enable original comparison / no current reference texture", 0);
			}
			return false;
		}
		_passThroughFrames.InvalidateFrontend();
		for (uint32_t i = 0; i < _sharedTextureSlotCount; ++i) {
			std::lock_guard accessLock(_sharedTextureAccessMutexes[i]);
			_lastPassThroughAccessKeys[i] = _passThroughMutexKeys[i].load(std::memory_order_acquire);
		}
		_passThroughRequested = true;
		_isPassThroughActive = false;
		_passThroughRefreshPending.store(true, std::memory_order_release);
		_passThroughBackendDirty.store(true, std::memory_order_release);
		_passThroughDemand.store(true, std::memory_order_release);
		_passThroughWakePending.store(true, std::memory_order_release);
		if (_backendThreadDispatcher) {
			_backendThreadDispatcher.TryEnqueue([] {});
		}
		Logger::Get().Info(fmt::format(
			"Pass through requested: independentOverlay={} (awaiting fresh reference)",
			_presenter && _presenter->HasIndependentOverlay()));
		return true;
	}
	_passThroughWakePending.store(false, std::memory_order_release);
	_passThroughRefreshPending.store(false, std::memory_order_release);
	_passThroughBackendDirty.store(false, std::memory_order_release);
	_passThroughDemand.store(false, std::memory_order_release);
	_passThroughFrames.InvalidateFrontend();
	_passThroughRequested = false;
	_isPassThroughActive = false;
	++_overlayActionRevision;
	Logger::Get().Info(fmt::format(
		"Pass through disabled: referenceCapture={} independentOverlay={} (processing remains active)",
		_passThroughFrames.PresentedCaptureFrameId(),
		_presenter && _presenter->HasIndependentOverlay()));
	return true;
}

void Renderer::SwitchToolbarState() noexcept {
	const ScalingWindow& scalingWindow = ScalingWindow::Get();

	if (scalingWindow.Options().Is3DGameMode()) {
		if (!Is3DInteractiveOverlay()) {
			_entered3DByParameters = false;
			if (_overlayDrawer.ToolbarState() == ToolbarState::Off) {
				_overlayDrawer.ToolbarState(ToolbarState::AutoHide);
			}
			Set3DInteractiveOverlay(true);
		} else {
			if (_overlayDrawer.IsEffectParametersVisible()) {
				_overlayDrawer.InvokeAction(OverlayAction::EffectParameters);
			}
			Set3DInteractiveOverlay(false);
		}
		++_overlayActionRevision;
		return;
	}

	const ToolbarState newState = ToolbarState(
		((uint32_t)_overlayDrawer.ToolbarState() + 1) % (uint32_t)ToolbarState::COUNT);
	_overlayDrawer.ToolbarState(newState);
	++_overlayActionRevision;

	// 显示状态切换消息
	const wchar_t* stateResName = nullptr;
	if (newState == ToolbarState::Off) {
		stateResName = L"Home_Toolbar_InitialState_Off/Content";
	} else if (newState == ToolbarState::AlwaysShow) {
		stateResName = L"Home_Toolbar_InitialState_AlwaysShow/Content";
	} else {
		stateResName = L"Home_Toolbar_InitialState_AutoHide/Content";
	}

	winrt::hstring newStateMsg = scalingWindow.GetLocalizedString(L"Message_ToolbarNewState");
	scalingWindow.ShowToast(fmt::format(
		fmt::runtime(std::wstring_view(newStateMsg)),
		std::wstring_view(scalingWindow.GetLocalizedString(stateResName))
	));
}

const RECT& Renderer::SrcRect() const noexcept {
	return ScalingWindow::Get().CaptureRect();
}

bool Renderer::_InitFrameSource() noexcept {
	const auto& options = ScalingWindow::Get().Options();
	switch (options.captureMethod) {
	case CaptureMethod::GraphicsCapture:
		_frameSource = std::make_unique<GraphicsCaptureFrameSource>();
		break;
	case CaptureMethod::DesktopDuplication:
		_frameSource = std::make_unique<DesktopDuplicationFrameSource>();
		break;
	case CaptureMethod::GDI:
		_frameSource = std::make_unique<GDIFrameSource>();
		break;
	case CaptureMethod::DwmSharedSurface:
		_frameSource = std::make_unique<DwmSharedSurfaceFrameSource>();
		break;
	default:
		Logger::Get().Error("未知的捕获模式");
		return false;
	}

	Logger::Get().Info(StrHelper::Concat("当前捕获模式: ", _frameSource->Name()));

	Logger::Get().Info(fmt::format(
		"Capture duplicate detection: common refresh settings, mode={}, 3D={}",
		static_cast<uint32_t>(options.duplicateFrameDetectionMode),
		options.Is3DGameMode()));

	Logger::DiagnosticCapture captureDiagnostic;
	if (!_frameSource->Initialize(_backendResources, _backendDescriptorStore)) {
		Logger::Get().Error("初始化 FrameSource 失败");
		_backendInitError = ScalingError::CaptureFailed;
		_backendInitContext = std::string(_frameSource->Name()) + " / Initialize\n" + captureDiagnostic.Details();
		_backendInitSystemError = captureDiagnostic.SystemError();
		return false;
	}
	// The backend's effect-option snapshot and the validated FG-chain flag are
	// ready here; native backends are constructed later in _BuildEffects().
	// For ordinary NR/WGC Reflex, copy/duplicate/HDR input preparation belongs
	// to Simulation. The existing _BackendRender entry opens Render only once
	// accepted content reaches effects. A duplicate then retains its slept ID.
	const bool inputValidatedReflex = _frameSyncBackend == FrameSyncBackend::Reflex &&
		_reflex.CanResume() && !_hasFrameGeneration &&
		options.captureMethod == CaptureMethod::GraphicsCapture &&
		std::ranges::any_of(_runtimeEffectOptions, [](const auto& effect) {
			return effect.name == "DLSSNR\\DLSSNR_AI_Filter";
		});
	_frameSource->SetReflexController(inputValidatedReflex ? nullptr : &_reflex);
	if (inputValidatedReflex) {
		Logger::Get().Info("Reflex NR/WGC scope: input copy, duplicate validation and HDR canonicalization stay in Simulation; "
			"Render covers accepted-content effects, not all capture GPU work; duplicate waits retain one slept candidate");
	}
	if ((ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() ||
		ScalingWindow::Get().Options().hdrComponents.captureHdr) &&
		!_hdrPresentationAdapter.Initialize(_backendResources, _backendDescriptorStore)) {
		Logger::Get().Error("初始化 HDR 发布适配器失败");
		_backendInitError = ScalingError::GraphicsDeviceInitFailed;
		return false;
	}

	// 由于 DPI 缩放，捕获尺寸和边界矩形尺寸不一定相同
	D3D11_TEXTURE2D_DESC desc;
	_frameSource->GetPipelineTexture()->GetDesc(&desc);
	Logger::Get().Info(fmt::format("捕获尺寸: {}x{}", desc.Width, desc.Height));

	return true;
}

static std::optional<EffectDesc> CompileEffect(
	const EffectOption& effectOption,
	bool noFP16,
	bool forceInlineParams = false,
	DXGI_FORMAT routeInputFormat = DXGI_FORMAT_UNKNOWN,
	DXGI_FORMAT routeOutputFormat = DXGI_FORMAT_UNKNOWN,
	bool hdrEnabled = false
) noexcept {
	// 指定效果名
	EffectDesc result{ .name = effectOption.name };

	uint32_t compileFlag = 0;
	const ScalingOptions& scalingOptions = ScalingWindow::Get().Options();
	if (scalingOptions.IsEffectCacheDisabled()) {
		compileFlag |= EffectCompilerFlags::NoCache;
	}
	if (scalingOptions.IsSaveEffectSources()) {
		compileFlag |= EffectCompilerFlags::SaveSources;
	}
	if (scalingOptions.IsWarningsAreErrors()) {
		compileFlag |= EffectCompilerFlags::WarningsAreErrors;
	}
	if ((scalingOptions.IsInlineParams() || forceInlineParams) &&
		effectOption.name != OKLab::EffectId) {
		compileFlag |= EffectCompilerFlags::InlineParams;
	}
	if (noFP16) {
		compileFlag |= EffectCompilerFlags::NoFP16;
	}
	if (hdrEnabled) {
		compileFlag |= EffectCompilerFlags::HdrCompatibility;
	}
	const auto encodeFormat = [](DXGI_FORMAT format, uint32_t shift) {
		if (format == DXGI_FORMAT_UNKNOWN) return uint32_t(0);
		for (uint32_t i = 0; i < std::size(EffectHelper::FORMAT_DESCS) - 1; ++i) {
			if (EffectHelper::FORMAT_DESCS[i].dxgiFormat == format)
				return ((i + 1) & EffectCompilerFlags::SurfaceFormatMask) << shift;
		}
		return uint32_t(0);
	};
	compileFlag |= encodeFormat(routeInputFormat, EffectCompilerFlags::InputFormatShift);
	compileFlag |= encodeFormat(routeOutputFormat, EffectCompilerFlags::OutputFormatShift);

	bool success = true;
	uint32_t duration = Measure([&]() {
		success = !EffectCompiler::Compile(result, compileFlag, &effectOption.parameters);
	});

	if (success) {
		Logger::Get().Info(fmt::format("编译 {}.hlsl 用时 {} 毫秒",
			effectOption.name, duration / 1000.0f));
		return result;
	} else {
		Logger::Get().Error(StrHelper::Concat("编译 ",
			effectOption.name, ".hlsl 失败"));
		return std::nullopt;
	}
}

ID3D11Texture2D* Renderer::_BuildEffects() noexcept {
	_backendInitError = ScalingError::ScalingFailedGeneral;
	_backendInitContext.clear();
	_backendInitSystemError = 0;
	const ScalingOptions& options = ScalingWindow::Get().Options();
	const bool noFP16 = !_backendResources.IsFP16Supported() || options.IsFP16Disabled();
	_dlssnrAutoHdr = _runtimeHdrComponents.enabled ? !noFP16 :
		UseDlssnrAutoHdr(options.IsHdrCompatibilityEnabled(), !noFP16, _frameSource->GetHdrFrameMetadata());
	Logger::Get().Info(fmt::format("DLSSNR automatic HDR: fp16={} normalizationScale=1 colorValid={} inferred={}",
		_dlssnrAutoHdr, _frameSource->GetHdrFrameMetadata().IsValid(),
		_frameSource->GetHdrFrameMetadata().color.isInferred));

	const std::vector<EffectOption>& effects = _runtimeEffectOptions;
	assert(!effects.empty());
	const uint32_t effectCount = (uint32_t)effects.size();
	_vfxExecutionPlan = PlanNvidiaVfxExecution(effects, _runtimeHdrComponents);
	if (_vfxExecutionPlan.error != NvidiaVfxPlanError::None) {
		_backendInitError = ScalingError::FrameGenerationInitFailed;
		_backendInitContext = fmt::format("Nvidia VFX VFG plan error={} at effect #{}. VFG requires SDR input and supports only SDR_to_HDR/TrueHDR/Bicubic/Bilinear/CAS/RCAS after its boundary.",
			int(_vfxExecutionPlan.error), _vfxExecutionPlan.errorIndex + 1);
		return nullptr;
	}

	// 并行编译所有效果
	_effectDescs.resize(effects.size());
	bool anyFailure = false;
	uint32_t compiledCount = 0;
	wil::srwlock writeLock;
	_ReportStartupProgress(StartupStage::ShaderCompile, 0, effectCount);

	int duration = Measure([&]() {
		Win32Helper::RunParallel([&](uint32_t id) {
			DXGI_FORMAT routeInput = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT routeOutput = DXGI_FORMAT_UNKNOWN;
			const bool component = ClassifyHdrComponent(effects[id].name) != HdrComponentKind::None;
			const bool hdrInput = options.IsEffectHdrEnabled(id);
			if (component) {
				const auto& stage = _runtimeHdrComponents.stages[id];
				routeInput = stage.inputHdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
				routeOutput = stage.outputHdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
			} else if (hdrInput) {
				const HdrFormatRoutes routes = GetHdrRoutesForEffect(effects[id], true, _dlssnrAutoHdr);
				if (const auto* route = HdrEffectBoundary::SelectRoute(true, routes)) {
					routeInput = route->inputFormat;
					routeOutput = route->outputFormat;
				}
			}
			std::optional<EffectDesc> desc = CompileEffect(
				effects[id], noFP16, false, routeInput, routeOutput, hdrInput && !component);

			uint32_t completedNow = 0;
			{
				auto lk = writeLock.lock_exclusive();
				if (desc) {
					_effectDescs[id] = std::move(*desc);
				} else {
					anyFailure = true;
					_backendInitError = ScalingError::EffectCompileFailed;
					if (!_backendInitContext.empty()) _backendInitContext += "; ";
					_backendInitContext += effects[id].name;
				}
				completedNow = ++compiledCount;
			}
			_ReportStartupProgress(StartupStage::ShaderCompile, completedNow, effectCount);
		}, effectCount);
	});

	if (anyFailure) {
		return nullptr;
	}

	if (effectCount > 1) {
		Logger::Get().Info(fmt::format("编译着色器总计用时 {} 毫秒", duration / 1000.0f));
	}

	if (!_ReleaseNgxConsumers()) {
		_backendInitError = ScalingError::EffectResourceFailed;
		return nullptr;
	}
	_effectDrawers.resize(effectCount);
	_nativeEffectBackends.resize(effectCount);
	_dlssFgConsecutiveFailures = 0;
	_dlssFgRecoveryAttempts = 0;
	_frayxelFgConsecutiveFailures = 0;
	_frayxelFgRecoveryAttempts = 0;
	std::optional<DLSSFrameGenerationSettings> dlssFrameGenerationSettings;
	std::optional<FrayxelFrameGenerationSettings> frayxelFrameGenerationSettings;

	ID3D11Texture2D* inOutTexture = _frameSource->GetPipelineTexture();
	if (!_frameSource->PrepareHdrOutputForResize()) {
		Logger::Get().Error("准备 HDR 输出尺寸失败");
		return nullptr;
	}
	inOutTexture = _frameSource->GetPipelineTexture();
	HdrFrame initialHdrFrame = MakePipelineInputFrame(inOutTexture,
		_frameSource->GetHdrFrameMetadata(), options.IsHdrCaptureEnabled());
	for (uint32_t i = 0; i < effectCount; ++i) {
		if (_vfxExecutionPlan.enabled && i == _vfxExecutionPlan.postStart) {
			_vfxSourceTexture.copy_from(inOutTexture);
			D3D11_TEXTURE2D_DESC td{}; inOutTexture->GetDesc(&td);
			_vfxPostInput = DirectXHelper::CreateTexture2D(_backendResources.GetD3DDevice(), td.Format, td.Width, td.Height,
				D3D11_BIND_SHADER_RESOURCE);
			if (!_vfxPostInput) return nullptr;
			inOutTexture = _vfxPostInput.get();
		}
		const bool component = ClassifyHdrComponent(effects[i].name) != HdrComponentKind::None;
		const bool hdrInput = options.IsEffectHdrEnabled(i) && !component;
		HdrEffectBoundaryContext initialHdrBoundary{};
		if (hdrInput) {
			initialHdrBoundary = HdrEffectBoundary::Prepare(true, initialHdrFrame,
				GetHdrRoutesForEffect(effects[i], true, _dlssnrAutoHdr), initialHdrFrame.metadata.color);
		}
		_effectDrawers[i].SetHdrBoundary(initialHdrBoundary);
		if (component) _effectDrawers[i].SetHdrComponent(_runtimeHdrComponents.stages[i],
			HdrComponentTransform(_runtimeHdrComponents, i));
		if (!_effectDrawers[i].Initialize(
			_effectDescs[i],
			effects[i],
			_backendResources,
			_backendDescriptorStore,
			&inOutTexture
		)) {
			Logger::Get().Error(fmt::format("初始化效果#{} ({}) 失败", i, effects[i].name));
			_backendInitError = ScalingError::EffectResourceFailed;
			_backendInitContext = effects[i].name;
			return nullptr;
		}

		if (const StartupStage nativeStage = ClassifyNativeEffectStartupStage(effects[i].name);
			nativeStage != StartupStage::COUNT) {
			_ReportStartupProgress(nativeStage, i + 1, effectCount);
		}
		NativeEffectBackendResult nativeBackend = CreateNativeEffectBackend(
			effects[i].name,
			effects[i],
			_backendResources,
			_ngxD3D12Core,
			_effectDrawers[i].GetTexture(0),
			_effectDrawers[i].GetOutputTexture(), hdrInput);
		if (effects[i].name == "DLSSNR\\DLSSNR_AI_Filter") {
			_dlssNrStatuses[i].environment = nativeBackend.dlssNrEnvironment;
			if (!nativeBackend.backend) _SetDlssNrStatus(i,
				nativeBackend.recognized ? DlssNrState::Stopped : DlssNrState::Skipped, nativeBackend.dlssNrFailure);
		}
		if (nativeBackend.recognized && !nativeBackend.backend) {
			_backendInitError = nativeBackend.error == ScalingError::NoError
				? ScalingError::NativeEffectInitFailed : nativeBackend.error;
			_backendInitContext = effects[i].name;
			if (!nativeBackend.diagnostic.empty()) _backendInitContext += "\n" + nativeBackend.diagnostic;
			_backendInitSystemError = nativeBackend.systemError;
			return nullptr;
		}
		_nativeEffectBackends[i] = std::move(nativeBackend.backend);
		if (_nativeEffectBackends[i] && hdrInput) {
			_nativeEffectBackends[i]->SetHdrBoundary(std::move(initialHdrBoundary));
			ConfigureHdrBackendProtocol(effects[i].name, *_nativeEffectBackends[i],
				initialHdrFrame.metadata, true);
		}


		ApplyHdrComponentOutputColor(initialHdrFrame.metadata, _runtimeHdrComponents, i);
		initialHdrFrame = MakePipelineInputFrame(inOutTexture, initialHdrFrame.metadata,
			_runtimeHdrComponents.enabled ? _runtimeHdrComponents.stages[i].outputHdr : hdrInput);
		_pipelineOutputMetadata = initialHdrFrame.metadata;

		if (IsDLSSFrameGenerationEffect(effects[i].name)) {
			if (dlssFrameGenerationSettings) {
				Logger::Get().Error("Only one DLSS Frame Generation effect is allowed");
				return nullptr;
			}
			auto getParameter = [&](std::string_view name, float defaultValue) {
				auto it = effects[i].parameters.find(std::string(name));
				return it == effects[i].parameters.end() ? defaultValue : it->second;
			};
			const DLSSFGRenderPreset renderPreset = ParseDLSSFGRenderPreset(getParameter("renderPreset", 0.0f));
			MotionVectorRequest motionRequest = ParseDlssOpticalFlowRequest(effects[i]);
			if (DLSSFGRequiresOpticalFlow(renderPreset) && motionRequest.method == OpticalFlowMethod::None) {
				motionRequest = { OpticalFlowMethod::Amd, static_cast<uint8_t>(AmdOpticalFlowMode::Quality) };
				Logger::Get().Info("DLSSFG preset C requires motion vectors; defaulting optical flow to AMDOF Quality");
			}
			dlssFrameGenerationSettings = DLSSFrameGenerationSettings{
				.multiplier = std::clamp(
					(uint32_t)std::lround(getParameter("multiplier", 2.0f)),
					2u, 4u),
				.renderPreset = renderPreset,
				.motionRequest = motionRequest
			};
		} else if (IsFrayxelFrameGenerationEffect(effects[i].name)) {
			if (frayxelFrameGenerationSettings) {
				Logger::Get().Error("Only one Frayxel Frame Generation effect is allowed");
				return nullptr;
			}
			auto getParameter = [&](std::string_view name, float defaultValue) {
				auto it = effects[i].parameters.find(std::string(name));
				return it == effects[i].parameters.end() ? defaultValue : it->second;
			};
			frayxelFrameGenerationSettings = FrayxelFrameGenerationSettings{
				.multiplier = NormalizeFrayxelMultiplier(
					getParameter("multiplier", static_cast<float>(FRAYXEL_FG_DEFAULT_MULTIPLIER))),
				.qualityPreset = NormalizeFrayxelQualityPreset(
					getParameter("qualityPreset", static_cast<float>(FRAYXEL_FG_DEFAULT_QUALITY_PRESET))),
				.generationMode = NormalizeFrayxelGenerationMode(
					getParameter("generationMode", static_cast<float>(FRAYXEL_FG_DEFAULT_GENERATION_MODE))),
				.adaptiveTargetSource = NormalizeFrayxelAdaptiveTargetSource(
					getParameter("adaptiveTargetSource", static_cast<float>(FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_SOURCE))),
				.adaptiveRefreshRatio = NormalizeFrayxelRefreshRatio(
					getParameter("adaptiveRefreshRatio", static_cast<float>(FRAYXEL_FG_DEFAULT_REFRESH_RATIO))),
				.adaptiveTargetFps = NormalizeFrayxelAdaptiveTargetFps(
					getParameter("adaptiveTargetFps", static_cast<float>(FRAYXEL_FG_DEFAULT_ADAPTIVE_TARGET_FPS)))
			};
		}

		// 释放 CSO 内存，不再需要它们
		for (EffectPassDesc& passDesc : _effectDescs[i].passes) {
			passDesc.cso = nullptr;
		}
	}

	_BuildEffectParameterRuntimeInfos();

	if (_ShouldAppendBicubic(inOutTexture)) {
		if (!_AppendBicubic(&inOutTexture)) {
			Logger::Get().Error("_AppendBicubic 失败");
			return nullptr;
		}
	}

	if (dlssFrameGenerationSettings) {
		_ReportStartupProgress(StartupStage::DLSSFG);
		if (!_InitializeDLSSFrameGenerator(
			inOutTexture, *dlssFrameGenerationSettings)) {
			return nullptr;
		}
	}
	if (frayxelFrameGenerationSettings) {
		_ReportStartupProgress(StartupStage::FrayxelFG);
		if (!_InitializeFrayxelFrameGenerator(
			inOutTexture, *frayxelFrameGenerationSettings)) {
			return nullptr;
		}
	}
	if (_vfxExecutionPlan.enabled) {
		if (_vfxExecutionPlan.postStart == effectCount) {
			// Without TrueHDR, final layout/scaling remains in the SDR pre-stage.
			_vfxExecutionPlan.postStart = _effectDrawers.size();
			_vfxSourceTexture.copy_from(inOutTexture);
		}
		_ReportStartupProgress(StartupStage::NvidiaVfxFG);
		if (!_InitializeNvidiaVfxFrameGenerator()) return nullptr;
	}

	_UpdateActiveEffectDescs();
	_UpdateHdrEffectBoundaryContexts();
	_UpdateNvidiaVfxDescriptions();
	_effectFrameStates.assign(_effectDrawers.size(), {});
	_effectOutputFrames.assign(_effectDrawers.size(), {});
	_effectCudaOutputNeedsD3D11Export.assign(_effectDrawers.size(), false);

	// 初始化所有效果共用的动态常量缓冲区
	for (const EffectDesc& effectDesc : _effectDescs) {
		if (effectDesc.flags & EffectFlags::UseDynamic) {
			D3D11_BUFFER_DESC bd{
				.ByteWidth = 16,	// 只用 4 个字节
				.Usage = D3D11_USAGE_DYNAMIC,
				.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
				.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
			};

			HRESULT hr = _backendResources.GetD3DDevice()->CreateBuffer(&bd, nullptr, _dynamicCB.put());
			if (FAILED(hr)) {
				Logger::Get().ComError("CreateBuffer 失败", hr);
				return nullptr;
			}

			break;
		}
	}

	return inOutTexture;
}

void Renderer::_UpdateHdrEffectBoundaryContexts() noexcept {
	const auto& options = ScalingWindow::Get().Options();
	if (!_runtimeHdrComponents.enabled && !options.IsHdrCompatibilityEnabled()) return;
	if (!_frameSource) return;
	HdrFrame inputFrame = MakePipelineInputFrame(_frameSource->GetPipelineTexture(),
		_frameSource->GetHdrFrameMetadata(), options.IsHdrCaptureEnabled());
	inputFrame.metadata.frameId = _capturedFrameId;
	inputFrame.metadata.captureSequence = _frameSource->CaptureSequence();
	inputFrame.metadata.resourceGeneration = _frameSource->ResourceGeneration();
	inputFrame.metadata.timestamp100ns = _frameSource->CaptureTimestamp100ns();
	const EffectOption bicubicOption{ .name = "Bicubic" };
	for (size_t i = 0; i < _effectDrawers.size(); ++i) {
		const auto& effect = i < _runtimeEffectOptions.size() ? _runtimeEffectOptions[i] : bicubicOption;
		const bool component = ClassifyHdrComponent(effect.name) != HdrComponentKind::None;
		const bool hdrInput = options.IsEffectHdrEnabled(i) && !component;
		HdrEffectBoundaryContext context{};
		if (hdrInput) context = HdrEffectBoundary::Prepare(true, inputFrame,
			GetHdrRoutesForEffect(effect, true, _dlssnrAutoHdr), inputFrame.metadata.color);
		else context.inputFrame = inputFrame;
		_effectDrawers[i].SetHdrBoundary(context);
		_effectDrawers[i].SetHdrInputSource(inputFrame.texture);
		if (i < _nativeEffectBackends.size() && _nativeEffectBackends[i]) {
			_nativeEffectBackends[i]->SetHdrBoundary(std::move(context));
			ConfigureHdrBackendProtocol(effect.name, *_nativeEffectBackends[i], inputFrame.metadata, hdrInput);
		}
		ApplyHdrComponentOutputColor(inputFrame.metadata, _runtimeHdrComponents, i);
		inputFrame = MakePipelineInputFrame(_effectDrawers[i].GetExternalOutputTexture(),
			inputFrame.metadata, options.IsEffectHdrEnabled(i + 1));
	}
	_pipelineOutputMetadata = inputFrame.metadata;
}

void Renderer::_SetDlssNrStatus(uint32_t index, DlssNrState state, DlssNrFailure failure) noexcept {
	if (index >= _dlssNrStatuses.size()) return;
	auto& status = _dlssNrStatuses[index];
	const bool restart = NgxRuntimeGuard::IsFaulted();
	if (state == DlssNrState::Skipped && restart) state = DlssNrState::Stopped;
	const auto* backend = index < _nativeEffectBackends.size() ? _nativeEffectBackends[index].get() : nullptr;
	const auto fullPercent = backend ? backend->GetDlssNrResolutionPercent() : 0;
	if (status.state == state && status.failure == failure && status.restartRequired == restart &&
		status.activeInputResolutionPercent == fullPercent) return;
	status.activeInputResolutionPercent = fullPercent;
	status.state = state;
	status.failure = std::move(failure);
	status.restartRequired = restart;
	if (_dlssNrSession->Update(_dlssNrRunId, index, status) && _dlssNrStatusChanged)
		_dlssNrStatusChanged(_dlssNrRunId, index, status);
}

void Renderer::_BuildEffectParameterRuntimeInfos() noexcept {
	_effectParameterRuntimeInfos.clear();
	_effectParameterRuntimeInfos.resize(_effectDescs.size());

	for (uint32_t effectIdx = 0; effectIdx < _effectDescs.size(); ++effectIdx) {
		const EffectDesc& desc = _effectDescs[effectIdx];
		const EffectOption& option = _runtimeEffectOptions[effectIdx];
		const bool hdrEnabled = ScalingWindow::Get().Options().IsEffectHdrEnabled(effectIdx);
		std::vector<EffectParameterRuntimeInfo>& infos =
			_effectParameterRuntimeInfos[effectIdx];
		infos.reserve(desc.params.size());

		for (const EffectParameterDesc& parameter : desc.params) {
			EffectParameterRuntimeInfo info{ .name = parameter.name };
			const bool isHdrOnlyParameter =
				(option.name == "CAS\\CAS" || option.name == "CAS\\CAS_Scaling") && parameter.name == "hdrFormat";
			if (ClassifyHdrComponent(option.name) == HdrComponentKind::HdrToSdr ||
				ClassifyHdrComponent(option.name) == HdrComponentKind::SdrToHdr) {
				const auto& plan = ScalingWindow::Get().Options().hdrComponents;
				const bool pairedParameter = parameter.name != "mode" && plan.enabled &&
					effectIdx < plan.stages.size() &&
					plan.stages[effectIdx].pairIndex != static_cast<size_t>(-1);
				if (parameter.name == "mode") {
					info.applyMode = EffectParameterApplyMode::RestartRequired;
					info.restartReason = EffectParameterRestartReason::ResourceRecreation;
				} else if (pairedParameter) {
					info.applyMode = EffectParameterApplyMode::Restricted;
					info.restartReason = EffectParameterRestartReason::None;
				} else {
					info.applyMode = EffectParameterApplyMode::Live;
					info.restartReason = EffectParameterRestartReason::None;
				}
			} else if (!hdrEnabled && isHdrOnlyParameter) {
				info.applyMode = EffectParameterApplyMode::Restricted;
				info.restartReason = EffectParameterRestartReason::None;
			} else if (isHdrOnlyParameter) {
				info.applyMode = EffectParameterApplyMode::RestartRequired;
				info.restartReason = EffectParameterRestartReason::ResourceRecreation;
			} else if (IsFrameRateFilterEffect(option.name)) {
				info.applyMode = EffectParameterApplyMode::Live;
				info.restartReason = EffectParameterRestartReason::None;
			} else if (IsDLSSFrameGenerationEffect(option.name)) {
				info.restartReason = IsOpticalFlowParameter(parameter.name)
					? EffectParameterRestartReason::FrameGuidance
					: EffectParameterRestartReason::FrameGeneration;
			} else if (option.name == NVIDIA_VFX_VFG_ID) {
				info.applyMode = parameter.name == "model" ? EffectParameterApplyMode::Live : EffectParameterApplyMode::RestartRequired;
				info.restartReason = info.applyMode == EffectParameterApplyMode::Live ? EffectParameterRestartReason::None : EffectParameterRestartReason::FrameGeneration;
			} else if (IsFrayxelFrameGenerationEffect(option.name)) {
				const bool liveParam =
					parameter.name == "qualityPreset" ||
					parameter.name == "adaptiveTargetSource" ||
					parameter.name == "adaptiveRefreshRatio" ||
					parameter.name == "adaptiveTargetFps";
				info.applyMode = liveParam
					? EffectParameterApplyMode::Live
					: EffectParameterApplyMode::RestartRequired;
				info.restartReason = liveParam
					? EffectParameterRestartReason::None
					: EffectParameterRestartReason::FrameGeneration;
			} else if (IsProxyFrameGenerationEffect(option.name)) {
				info.restartReason = EffectParameterRestartReason::FrameGeneration;
			} else if (_nativeEffectBackends[effectIdx]) {
				const NativeEffectBackend& backend = *_nativeEffectBackends[effectIdx];
				info.applyMode = backend.GetParameterApplyMode(parameter.name);
				info.restartReason = info.applyMode == EffectParameterApplyMode::Live
					? EffectParameterRestartReason::None
					: backend.GetParameterRestartReason(parameter.name);
			} else if (option.name == "DLSSNR\\DLSSNR_AI_Filter") {
				info.applyMode = EffectParameterApplyMode::Unavailable;
			} else if (desc.flags & EffectFlags::InlineParams) {
				info.restartReason = EffectParameterRestartReason::InlineParameters;
			} else {
				info.applyMode = EffectParameterApplyMode::Live;
				info.restartReason = EffectParameterRestartReason::None;
			}
			// The running backend owns live support and history reset semantics.
			// DLSSNR observes inputRevision without tearing down the effect group.
			infos.push_back(std::move(info));
		}
	}
}

bool Renderer::QueueEffectParameterUpdate(
	uint32_t effectIdx,
	uint32_t parameterIdx,
	float value,
	bool waitForOverlaySave
) noexcept {
	(void)waitForOverlaySave;
	if (_sessionLifetime->IsStopping() || !std::isfinite(value) || !_backendThreadDispatcher ||
		effectIdx >= _effectParameterRuntimeInfos.size() ||
		parameterIdx >= _effectParameterRuntimeInfos[effectIdx].size()) {
		return false;
	}
	const auto nr = ScalingWindow::Get().Options().dlssNrSession->Read();
	if (effectIdx < nr.effects.size() && nr.effects[effectIdx].Failed()) return false;
	const EffectParameterRuntimeInfo& info =
		_effectParameterRuntimeInfos[effectIdx][parameterIdx];
	if (info.applyMode != EffectParameterApplyMode::Live) {
		return false;
	}
	const uint64_t key = (uint64_t(effectIdx) << 32) | parameterIdx;
	bool enqueueWake = false;
	{
		std::scoped_lock lock(_effectParameterMailboxMutex);
		if (_sessionLifetime->IsStopping()) return false;
		_effectParameterMailbox[key] = PendingEffectParameterUpdate{
			.effectIdx = effectIdx,
			.parameterIdx = parameterIdx,
			.value = value
		};
		if (!_effectParameterWakeQueued) {
			_effectParameterWakeQueued = true;
			enqueueWake = true;
		}
	}

	if (!enqueueWake) {
		return true;
	}

	if (_backendThreadDispatcher.TryEnqueue([this]() {
		if (_sessionLifetime->IsStopping()) return;
		std::unordered_map<uint64_t, PendingEffectParameterUpdate> updates;
		{
			std::scoped_lock lock(_effectParameterMailboxMutex);
			updates.swap(_effectParameterMailbox);
			_effectParameterWakeQueued = false;
		}
		for (auto& [key, update] : updates) {
			auto existing = std::ranges::find_if(
				_pendingEffectParameterUpdates,
				[key](const PendingEffectParameterUpdate& item) {
					return ((uint64_t(item.effectIdx) << 32) | item.parameterIdx) == key;
				});
			if (existing == _pendingEffectParameterUpdates.end()) {
				_pendingEffectParameterUpdates.push_back(std::move(update));
			} else {
				*existing = std::move(update);
			}
		}
	})) {
		return true;
	}

	std::scoped_lock lock(_effectParameterMailboxMutex);
	_effectParameterWakeQueued = false;
	return false;
}

void Renderer::_ApplyPendingEffectParameters() noexcept {
	std::vector<PendingEffectParameterUpdate> updates;
	updates.swap(_pendingEffectParameterUpdates);
	if (_sessionLifetime->IsStopping() || updates.empty()) {
		return;
	}

	std::vector<std::vector<PendingEffectParameterUpdate>> byEffect(
		_runtimeEffectOptions.size());
	for (PendingEffectParameterUpdate& update : updates) {
		if (update.effectIdx < byEffect.size()) {
			byEffect[update.effectIdx].push_back(std::move(update));
		}
	}

	bool anySucceeded = false;
	for (uint32_t effectIdx = 0; effectIdx < byEffect.size(); ++effectIdx) {
		if (_sessionLifetime->IsStopping()) return;
		const bool nrFailed = effectIdx < _dlssNrStatuses.size() && _dlssNrStatuses[effectIdx].Failed();
		std::vector<PendingEffectParameterUpdate>& effectUpdates = byEffect[effectIdx];
		if (effectUpdates.empty()) {
			continue;
		}

		EffectOption candidate = _runtimeEffectOptions[effectIdx];
		std::vector<std::string> changedNames;
		changedNames.reserve(effectUpdates.size());
		bool valid = !nrFailed && effectIdx < _effectDescs.size() &&
			effectIdx < _effectParameterRuntimeInfos.size();
		for (PendingEffectParameterUpdate& update : effectUpdates) {
			if (!valid || update.parameterIdx >= _effectDescs[effectIdx].params.size() ||
				update.parameterIdx >= _effectParameterRuntimeInfos[effectIdx].size()) {
				valid = false;
				break;
			}
			const EffectParameterDesc& parameter =
				_effectDescs[effectIdx].params[update.parameterIdx];
			const EffectParameterRuntimeInfo& info =
				_effectParameterRuntimeInfos[effectIdx][update.parameterIdx];
			if (info.name != parameter.name ||
				info.applyMode != EffectParameterApplyMode::Live ||
				!std::isfinite(update.value)) {
				valid = false;
				break;
			}
			update.value = NormalizeEffectParameterValue(parameter, update.value);
			candidate.parameters[parameter.name] = update.value;
			changedNames.push_back(parameter.name);
		}

		bool succeeded = false;
		const bool isFrameRateFilter = IsFrameRateFilterEffect(candidate.name);
		const auto hdrComponentKind = ClassifyHdrComponent(candidate.name);
		if (valid && isFrameRateFilter) {
			_runtimeEffectOptions[effectIdx] = std::move(candidate);
			_UpdateFrameRateLimits();
			succeeded = true;
		} else if (valid && candidate.name == NVIDIA_VFX_VFG_ID && _nvidiaVfxFrameGenerator && changedNames.size() == 1 && changedNames.front() == "model") {
			const float model = candidate.parameters.at("model");
			ScalingWindow::Get().Options().parameterSession->Applying(true);
			succeeded = NvidiaVfxVfgModelValid(model) &&
				_nvidiaVfxFrameGenerator->ApplyModel(_backendResources, _vfxSourceTexture.get(), uint32_t(model));
			ScalingWindow::Get().Options().parameterSession->Applying(false, !succeeded);
			if (succeeded) {
				_runtimeEffectOptions[effectIdx] = std::move(candidate);
				_vfxExecutionPlan.settings = _nvidiaVfxFrameGenerator->Settings();
			}
		} else if (valid && candidate.name == FRAYXEL_FG_EFFECT_NAME && _frayxelFrameGenerator) {
			const auto isFrayxelLiveParam = [](std::string_view name) noexcept {
				return name == "qualityPreset" ||
					name == "adaptiveTargetSource" ||
					name == "adaptiveRefreshRatio" ||
					name == "adaptiveTargetFps";
			};
			if (!changedNames.empty() && std::ranges::all_of(changedNames, isFrayxelLiveParam)) {
				const bool presetChanged = std::ranges::find(changedNames, "qualityPreset") != changedNames.end();
				const bool targetChanged = std::ranges::any_of(changedNames, [](std::string_view name) {
					return name != "qualityPreset";
				});
				auto readCandidate = [&](const char* key, float fallback) noexcept {
					const auto it = candidate.parameters.find(key);
					return it == candidate.parameters.end() ? fallback : it->second;
				};
				succeeded = true;
				if (presetChanged) {
					const FrayxelQualityPreset preset = NormalizeFrayxelQualityPreset(
						readCandidate("qualityPreset", static_cast<float>(FRAYXEL_FG_DEFAULT_QUALITY_PRESET)));
					ScalingWindow::Get().Options().parameterSession->Applying(true);
					succeeded = _frayxelFrameGenerator->ApplyQualityPreset(preset);
					ScalingWindow::Get().Options().parameterSession->Applying(false, !succeeded);
					if (succeeded) {
						candidate.parameters["qualityPreset"] = static_cast<float>(_frayxelFrameGenerator->QualityPreset());
						_frayxelAdaptiveScheduler.Reset();
						_frayxelLastTimestamp100ns = 0;
						_frayxelLastFrameTime = {};
					}
				}
				if (succeeded && targetChanged) {
					const auto cur = _frayxelFrameGenerator->Settings();
					const auto source = NormalizeFrayxelAdaptiveTargetSource(
						readCandidate("adaptiveTargetSource", static_cast<float>(cur.adaptiveTargetSource)));
					const uint32_t ratio = NormalizeFrayxelRefreshRatio(
						readCandidate("adaptiveRefreshRatio", static_cast<float>(cur.adaptiveRefreshRatio)));
					const uint32_t customFps = NormalizeFrayxelAdaptiveTargetFps(
						readCandidate("adaptiveTargetFps", static_cast<float>(cur.adaptiveTargetFps)));
					succeeded = _frayxelFrameGenerator->ApplyAdaptiveTarget(source, ratio, customFps);
					if (succeeded) {
						candidate.parameters["adaptiveTargetSource"] = static_cast<float>(source);
						candidate.parameters["adaptiveRefreshRatio"] = static_cast<float>(ratio);
						candidate.parameters["adaptiveTargetFps"] = static_cast<float>(customFps);
						_frayxelAdaptiveScheduler.ResetPhasePreservingCadence();
					}
				}
				if (succeeded) {
					_runtimeEffectOptions[effectIdx] = std::move(candidate);
				}
			}
		} else if (valid && _nativeEffectBackends[effectIdx]) {
			ScalingWindow::Get().Options().parameterSession->Applying(true);
			succeeded = _nativeEffectBackends[effectIdx]->ApplyParameters(
				candidate, changedNames);
			ScalingWindow::Get().Options().parameterSession->Applying(false, !succeeded);
			if (succeeded) {
				_runtimeEffectOptions[effectIdx] = std::move(candidate);
			}
		} else if (valid && (hdrComponentKind == HdrComponentKind::HdrToSdr ||
			hdrComponentKind == HdrComponentKind::SdrToHdr)) {
			auto candidateOptions = _runtimeEffectOptions;
			candidateOptions[effectIdx] = candidate;
			const auto candidatePlan = BuildHdrComponentPlan(
				candidateOptions, ScalingWindow::Get().Options().legacyHdrCaptureIntent);
			if (candidatePlan.error == HdrComponentError::None &&
				candidatePlan.enabled == _runtimeHdrComponents.enabled &&
				candidatePlan.stages.size() == _runtimeHdrComponents.stages.size() &&
				candidatePlan.captureHdr == _runtimeHdrComponents.captureHdr &&
				candidatePlan.outputHdr == _runtimeHdrComponents.outputHdr) {
				_runtimeEffectOptions[effectIdx] = std::move(candidate);
				_runtimeHdrComponents = candidatePlan;
				succeeded = true;
			}
		} else if (valid &&
			!(_effectDescs[effectIdx].flags & EffectFlags::InlineParams)) {
			succeeded = _effectDrawers[effectIdx].UpdateParameters(
				_effectDescs[effectIdx], candidate, _backendResources);
			if (succeeded) {
				_runtimeEffectOptions[effectIdx] = std::move(candidate);
			}
		}

		if (!succeeded) {
			Logger::Get().Error(fmt::format(
				"Live effect parameter update rejected: effect#{} ({})",
				effectIdx, _runtimeEffectOptions[effectIdx].name));
			const auto& options = ScalingWindow::Get().Options();
			if (_nativeEffectBackends[effectIdx] ||
				_runtimeEffectOptions[effectIdx].name == NVIDIA_VFX_VFG_ID ||
				_runtimeEffectOptions[effectIdx].name == FRAYXEL_FG_EFFECT_NAME) {
				for (const auto& update : effectUpdates) {
					if (effectIdx >= _effectDescs.size() || update.parameterIdx >= _effectDescs[effectIdx].params.size()) continue;
					const auto& parameter = _effectDescs[effectIdx].params[update.parameterIdx];
					const auto& previousOption = _runtimeEffectOptions[effectIdx];
					const auto old = previousOption.parameters.find(parameter.name);
					const float fallback = parameter.constant.index() == 0 ? std::get<0>(parameter.constant).defaultValue : float(std::get<1>(parameter.constant).defaultValue);
					const float previous = old == previousOption.parameters.end() ? fallback : old->second;
					options.parameterSession->RevertDesired(effectIdx, parameter.name, update.value, previous);
					if (options.revertEffectParameter) options.revertEffectParameter(
						effectIdx, previousOption, parameter.name, update.value, previous);
				}
			}
			if (options.reportErrorDetails && !nrFailed) {
				std::string context = _runtimeEffectOptions[effectIdx].name;
				for (const auto& name : changedNames) context += " / " + name;
				options.reportErrorDetails(ScalingWindow::Get().SrcTracker().Handle(),
					ScalingError::EffectParameterLiveFailed, context, 0);
			}
		}
		anySucceeded |= succeeded;
		if (succeeded && !isFrameRateFilter) {
			// The changed stage publishes an output version after its draw. Later
			// stages consume that version, including time-driven shader changes.
			bool changesOutput = true;
			if (_runtimeEffectOptions[effectIdx].name == "DLSSNR\\DLSSNR_AI_Filter") {
				const auto& values = _runtimeEffectOptions[effectIdx].parameters;
				const int activePasses = DLSSNRPassCount([&](std::string_view name, float fallback) {
					const auto it = values.find(std::string(name));
					return it == values.end() ? fallback : it->second;
				});
				changesOutput = std::ranges::any_of(changedNames, [&](const std::string& name) {
					return DLSSNRParameterChangesCurrentOutput(name, activePasses);
				});
			}
			if (changesOutput) {
				_effectFrameStates[effectIdx].ParametersChanged();
				++_vfxParameterRevision;
				if (_nvidiaVfxFrameGenerator && effectIdx < _vfxExecutionPlan.postStart) _nvidiaVfxFrameGenerator->RequestHistoryReset();
				if (_frayxelFrameGenerator && _runtimeEffectOptions[effectIdx].name != FRAYXEL_FG_EFFECT_NAME) {
					_frayxelFrameGenerator->RequestHistoryReset();
				}
			}
		}
	}

	if (anySucceeded) {
		if (_runtimeHdrComponents.enabled) {
			const auto rebuiltPlan = BuildHdrComponentPlan(
				_runtimeEffectOptions, ScalingWindow::Get().Options().legacyHdrCaptureIntent);
			if (rebuiltPlan.error == HdrComponentError::None) {
				_runtimeHdrComponents = rebuiltPlan;
			}
			for (size_t i = 0; i < _runtimeHdrComponents.stages.size() && i < _effectDrawers.size(); ++i) {
				const auto kind = _runtimeHdrComponents.stages[i].kind;
				if (kind == HdrComponentKind::HdrToSdr || kind == HdrComponentKind::SdrToHdr) {
					_effectDrawers[i].SetHdrComponent(
						_runtimeHdrComponents.stages[i],
						HdrComponentTransform(_runtimeHdrComponents, i));
				}
			}
			_UpdateHdrEffectBoundaryContexts();
		}
		ScalingWindow::Get().Options().parameterSession->Applied(_runtimeEffectOptions);
		_forceNextRender = true;
	}
}

void Renderer::_UpdateActiveEffectDescs() noexcept {
	const uint32_t effectCount = (uint32_t)_effectDescs.size();
	const uint32_t drawerCount = (uint32_t)_effectDrawers.size();

	_activeEffectDescs.resize(drawerCount);

	for (uint32_t i = 0; i < effectCount; ++i) {
		_activeEffectDescs[i] = &_effectDescs[i];
	}

	if (drawerCount > effectCount) {
		// 已追加 Bicubic
		assert(drawerCount == effectCount + 1);
		_activeEffectDescs[effectCount] = &GetBicubicDesc(
			ScalingWindow::Get().Options().IsHdrCompatibilityEnabled());
	}
}

static bool NeedsSameMonitorFill() noexcept {
	const auto& scaling = ScalingWindow::Get();
	return scaling.IsMonitorCapture() && scaling.CaptureMonitor() == scaling.OutputMonitor();
}

bool Renderer::_ShouldAppendBicubic(ID3D11Texture2D* outTexture) noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();
	const bool sameMonitor = NeedsSameMonitorFill();
	if (!sameMonitor) {
		for (auto it = _runtimeEffectOptions.rbegin(); it != _runtimeEffectOptions.rend(); ++it) {
			if (it->name == NVIDIA_VFX_UPSCALE_ID) {
				const auto mode = it->parameters.find("upscaleMode");
				// Its private Bicubic has already fitted the proportional content.
				// The frontend crops/letterboxes it; a second Fill would stretch it.
				if (mode == it->parameters.end() || mode->second == 0.f) return false;
				break;
			}
			if (it->HasScale()) break;
		}
	}

	D3D11_TEXTURE2D_DESC texDesc;
	outTexture->GetDesc(&texDesc);
	const SIZE lastOutputSize = { (LONG)texDesc.Width, (LONG)texDesc.Height };
	const SIZE rendererSize = Win32Helper::GetSizeOfRect(ScalingWindow::Get().RendererRect());

	if (options.IsWindowedMode() || sameMonitor) {
		// Same-monitor click-through needs a full-screen image in desktop coordinates.
		return lastOutputSize != rendererSize;
	} else {
		// 输出尺寸大于交换链尺寸则需要降采样
		return lastOutputSize.cx > rendererSize.cx || lastOutputSize.cy > rendererSize.cy;
	}
}

bool Renderer::_AppendBicubic(ID3D11Texture2D** inOutTexture) noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();
	const bool hdrEnabled = options.IsHdrCompatibilityEnabled();
	const bool sameMonitor = NeedsSameMonitorFill();
	EffectDesc& bicubicDesc = GetBicubicDesc(hdrEnabled);

	EffectOption bicubicOption{
		.name = "Bicubic",
		.parameters{
			{"paramB", 0.0f},
			{"paramC", 0.5f}
		},
		.scalingType = options.IsWindowedMode() || sameMonitor ? ScalingType::Fill : ScalingType::Fit
	};
	if (!sameMonitor && std::ranges::any_of(_runtimeEffectOptions,
		[](const auto& effect) { return effect.name == NVIDIA_VFX_UPSCALE_ID; })) {
		D3D11_TEXTURE2D_DESC td{}; (*inOutTexture)->GetDesc(&td);
		const auto target = Win32Helper::GetSizeOfRect(ScalingWindow::Get().RendererRect());
		const double factor = std::min(double(target.cx) / td.Width, double(target.cy) / td.Height);
		bicubicOption.scalingType = ScalingType::Absolute;
		bicubicOption.scale = {float(std::lround(td.Width * factor)), float(std::lround(td.Height * factor))};
	}

	if (bicubicDesc.name.empty()) {
		// 参数不会改变，因此可以内联
		const HdrFormatRoutes routes = GetHdrRoutesForEffect(bicubicOption, hdrEnabled);
		const HdrFormatRoute* route = HdrEffectBoundary::SelectRoute(hdrEnabled, routes);
		std::optional<EffectDesc> desc = CompileEffect(bicubicOption, true, true,
			route ? route->inputFormat : DXGI_FORMAT_UNKNOWN,
			route ? route->outputFormat : DXGI_FORMAT_UNKNOWN, hdrEnabled);
		if (!desc) {
			Logger::Get().Error("编译降采样效果失败");
			return false;
		}

		bicubicDesc = std::move(*desc);
	}

	EffectDrawer& bicubicDrawer = _effectDrawers.emplace_back();
	if (hdrEnabled) {
		HdrFrame inputFrame = MakePipelineInputFrame(*inOutTexture, _pipelineOutputMetadata, true);
		inputFrame.texture = *inOutTexture;
		D3D11_TEXTURE2D_DESC inputDesc{};
		inputFrame.texture->GetDesc(&inputDesc);
		inputFrame.metadata.width = inputDesc.Width;
		inputFrame.metadata.height = inputDesc.Height;
		bicubicDrawer.SetHdrBoundary(HdrEffectBoundary::Prepare(true, inputFrame,
			GetHdrRoutesForEffect(bicubicOption, true), inputFrame.metadata.color));
	}
	if (!bicubicDrawer.Initialize(
		bicubicDesc,
		bicubicOption,
		_backendResources,
		_backendDescriptorStore,
		inOutTexture
	)) {
		Logger::Get().Error("初始化降采样效果失败");
		return false;
	}

	return true;
}

ID3D11Texture2D* Renderer::_ResizeEffects() noexcept {
	auto syncVfxPostProfiler = [this]() noexcept {
		if (_nvidiaVfxFrameGenerator && _vfxExecutionPlan.postStart < _activeEffectDescs.size()) {
			uint32_t postPasses = 0;
			for (size_t i = _vfxExecutionPlan.postStart; i < _activeEffectDescs.size(); ++i) {
				postPasses += static_cast<uint32_t>(_activeEffectDescs[i]->passes.size());
			}
			if (postPasses > 0) {
				if (_vfxPostProfiler.IsProfiling()) {
					_vfxPostProfiler.SetPassCount(_backendResources.GetD3DDevice(), postPasses, false);
				} else {
					_vfxPostProfiler.Start(_backendResources.GetD3DDevice(), postPasses, false);
				}
				return;
			}
		}
		_vfxPostProfiler.Stop();
	};
	if (_nvidiaVfxFrameGenerator || std::ranges::any_of(_runtimeEffectOptions, [](const auto& effect) { return effect.name == NVIDIA_VFX_UPSCALE_ID; })) {
		if (!_DrainNgxConsumers()) return nullptr;
		if (!_ReleaseNgxConsumers()) return nullptr;
		_effectDrawers.clear(); _effectFrameStates.clear(); _effectOutputFrames.clear(); _effectCudaOutputNeedsD3D11Export.clear();
		ID3D11Texture2D* result = _BuildEffects();
		if (result) {
			_overlayDrawer.UpdateAfterActiveEffectsChanged();
			_SyncBackendProfilingState();
			if (_effectsProfiler.IsProfiling()) {
				uint32_t passes = 0;
				for (auto* desc : _activeEffectDescs) passes += uint32_t(desc->passes.size());
				_effectsProfiler.SetPassCount(_backendResources.GetD3DDevice(), passes,
					std::ranges::any_of(_nativeEffectBackends, [](const auto& backend) { return bool(backend); }),
					static_cast<uint32_t>(_activeEffectDescs.size()));
				syncVfxPostProfiler();
			}
		}
		return result;
	}
	// Invalidate before resources are touched, even if a later resize fails.
	for (auto& state : _effectFrameStates) state.Invalidate();
	const auto priorityCheck = wil::scope_exit([this] { _EnsureGpuPriority(true); });
	const std::vector<EffectOption>& effects = _runtimeEffectOptions;
	assert(!effects.empty());
	const uint32_t effectCount = (uint32_t)effects.size();
	if (!_DrainNgxConsumers()) {
		Logger::Get().Error("Drain NGX consumers before resize failed");
		return nullptr;
	}

	ID3D11Texture2D* inOutTexture = _frameSource->GetPipelineTexture();
	D3D11_TEXTURE2D_DESC sourceDesc{};
	if (!_frameSource->PrepareHdrOutputForResize()) {
		Logger::Get().Error("准备 HDR 输出尺寸失败");
		return nullptr;
	}
	inOutTexture = _frameSource->GetPipelineTexture();
	inOutTexture->GetDesc(&sourceDesc);
	FrameGuidanceRequirements guidanceRequirements =
		CollectFrameGuidanceRequirements(
			_nativeEffectBackends, _dlssFrameGenerator.get(), _proxyMotionRequest);
	if (_frameGuidanceService.IsInitialized()) {
		const FrameGuidanceExtent sourceExtent{
			sourceDesc.Width, sourceDesc.Height
		};
		if (!_frameGuidanceService.Resize(sourceExtent, guidanceRequirements)) {
			Logger::Get().Error("Resize Frame Guidance service failed");
			return nullptr;
		}
		// Resize only reallocates provider resources. Re-seed them from the
		// last real capture instead of manufacturing a color-less pseudo-frame.
		if (_capturedFrameId != 0 && !_frameGuidanceService.BeginFrame(
			_capturedFrameId, inOutTexture, guidanceRequirements,
			_captureSequence, _frameSource->ResourceGeneration(),
			_acceptedCaptureTimestamp100ns, _frameSource->GetHdrFrameMetadata().color
		).IsValidFor(_capturedFrameId, sourceExtent)) {
			Logger::Get().Error("Produce Frame Guidance after resize failed");
			return nullptr;
		}
	}
	for (uint32_t i = 0; i < effectCount; ++i) {
		if (!_effectDrawers[i].ResizeTextures(
			_effectDescs[i],
			effects[i],
			_backendResources,
			&inOutTexture
		)) {
			Logger::Get().Error(fmt::format("更改效果#{} ({}) 尺寸失败", i, effects[i].name));
			return nullptr;
		}

		if (_nativeEffectBackends[i] && !_nativeEffectBackends[i]->Resize(
			_backendResources, _effectDrawers[i].GetTexture(0), _effectDrawers[i].GetOutputTexture())) {
			if (effects[i].name == "DLSSNR\\DLSSNR_AI_Filter") {
				const int count = DLSSNRPassCount([&](std::string_view name, float fallback) {
					const auto it = effects[i].parameters.find(std::string(name));
					return it == effects[i].parameters.end() ? fallback : it->second;
				});
				auto failure = _nativeEffectBackends[i]->GetDlssNrFailure();
				failure.stage = DlssNrStage::Resize;
				const bool performance = DLSSNRMode([&](std::string_view name, float fallback) {
					const auto it = effects[i].parameters.find(std::string(name));
					return it == effects[i].parameters.end() ? fallback : it->second;
				}) != DLSSNRProcessingMode::EveryFrame;
				_SetDlssNrStatus(i, count > 1 || performance ? DlssNrState::Stopped : DlssNrState::Skipped, std::move(failure));
				if (count > 1 || performance) {
					_backendInitError = ScalingError::DlssNrStopped;
					Logger::Get().Error("Resize DLSSNR Multi Pass failed; stopping the complete chain");
					return nullptr;
				}
				const char status[] =
					"DLSSNR STATUS: Feature=18 created=false stage=resize "
					"fallback=pass-through";
				Logger::Get().Warn(status);
				OutputDebugStringA(status);
				_nativeEffectBackends[i].reset();
				continue;
			}
			Logger::Get().Error(fmt::format("Resize native effect {} failed", effects[i].name));
			return nullptr;
		}
		if (effects[i].name == "DLSSNR\\DLSSNR_AI_Filter" && _nativeEffectBackends[i])
			_SetDlssNrStatus(i, DlssNrState::Starting);
	}

	// 处理追加的 Bicubic
	bool changed = false;
	if (_ShouldAppendBicubic(inOutTexture)) {
		if (_effectDrawers.size() > effectCount) {
			const EffectOption bicubicOption{
				.name = "Bicubic",
				.parameters{
					{"paramB", 0.0f},
					{"paramC", 0.5f}
				},
				.scalingType = ScalingWindow::Get().Options().IsWindowedMode() || NeedsSameMonitorFill()
					? ScalingType::Fill : ScalingType::Fit
			};

			if (!_effectDrawers.back().ResizeTextures(
				GetBicubicDesc(ScalingWindow::Get().Options().IsHdrCompatibilityEnabled()),
				bicubicOption,
				_backendResources,
				&inOutTexture
			)) {
				Logger::Get().Error("更改效果 Bicubic 尺寸失败");
				return nullptr;
			}
		} else {
			if (!_AppendBicubic(&inOutTexture)) return nullptr;
			changed = true;
		}
	} else {
		if (_effectDrawers.size() > effectCount) {
			_effectDrawers.resize(effectCount);
			changed = true;
		}
	}

	if (changed) {
		_UpdateActiveEffectDescs();
		_overlayDrawer.UpdateAfterActiveEffectsChanged();
	}
	// Resize changes the measurement domain even when the pass count is stable.
	if (_effectsProfiler.IsProfiling()) {
		uint32_t passCount = 0;
		for (const EffectDesc* desc : _activeEffectDescs) {
			passCount += (uint32_t)desc->passes.size();
		}
		_effectsProfiler.SetPassCount(_backendResources.GetD3DDevice(), passCount,
			std::ranges::any_of(_nativeEffectBackends, [](const auto& backend) { return bool(backend); }),
			static_cast<uint32_t>(_activeEffectDescs.size()));
		syncVfxPostProfiler();
	}
	_UpdateHdrEffectBoundaryContexts();

	if (_dlssFrameGenerator) {
		const DLSSFrameGenerationSettings settings =
			_dlssFrameGenerator->Settings();
		if (!_InitializeDLSSFrameGenerator(inOutTexture, settings)) {
			return nullptr;
		}
	}
	if (_frayxelFrameGenerator) {
		if (!_frayxelFrameGenerator->Resize(
			_backendResources.GetD3DDevice(), _backendResources.GetD3DDC(), inOutTexture)) {
			const FrayxelFrameGenerationSettings settings = _frayxelFrameGenerator->Settings();
			if (!_InitializeFrayxelFrameGenerator(inOutTexture, settings)) {
				return nullptr;
			}
		} else {
			_frayxelAdaptiveScheduler.Reset();
			_frayxelLastTimestamp100ns = 0;
			_frayxelLastFrameTime = {};
		}
	}

	_effectFrameStates.resize(_effectDrawers.size());
	_effectOutputFrames.resize(_effectDrawers.size());
	_effectCudaOutputNeedsD3D11Export.assign(_effectDrawers.size(), false);
	_UpdateNvidiaVfxDescriptions();
	return inOutTexture;
}

std::string Renderer::NvidiaVfxProcessDescription(size_t effect) const {
	std::scoped_lock lock(_vfxDescriptionMutex);
	return effect < _vfxDescriptions.size() ? _vfxDescriptions[effect] : std::string{};
}

void Renderer::_UpdateNvidiaVfxDescriptions() {
	std::vector<std::string> descriptions(_runtimeEffectOptions.size());
	for (size_t i = 0; i < descriptions.size(); ++i) {
		const auto& option = _runtimeEffectOptions[i];
		if (option.name == NVIDIA_VFX_VFG_ID) {
			descriptions[i] = EffectParameterLocalization::Resource(L"NvidiaVfx_Vfg_Process", "SDR pre-effects -> VFG -> each real/generated frame -> TrueHDR (when selected) -> presentation");
			continue;
		}
		if (option.name != NVIDIA_VFX_UPSCALE_ID) continue;
		D3D11_TEXTURE2D_DESC in{}, out{};
		_effectDrawers[i].GetTexture(0)->GetDesc(&in); _effectDrawers[i].GetOutputTexture()->GetDesc(&out);
		const auto it = option.parameters.find("upscaleMode");
		const auto plan = PlanNvidiaVfxUpscale({in.Width,in.Height}, {out.Width,out.Height}, it == option.parameters.end() ? 0 : int(it->second));
		if (!plan.valid) continue;
		const auto ratio = NVIDIA_VFX_UPSCALE_RATIOS[plan.ratioIndex];
		descriptions[i] = fmt::format(fmt::runtime(EffectParameterLocalization::Resource(L"NvidiaVfx_Upscale_Process", "{}x{} -> Nvidia VFX {}/{}x: {}x{}")),
			in.Width,in.Height,ratio.numerator,ratio.denominator,plan.native.width,plan.native.height);
		if (plan.adaptation != NvidiaVfxAdaptation::None) descriptions[i] += fmt::format(fmt::runtime(
			EffectParameterLocalization::Resource(plan.adaptation == NvidiaVfxAdaptation::Upsample ? L"NvidiaVfx_Upscale_Up" : L"NvidiaVfx_Upscale_Down",
				" -> Bicubic: {}x{}")),out.Width,out.Height);
		if (it != option.parameters.end() && it->second != 0.f && _effectDrawers.size() > _runtimeEffectOptions.size() &&
			std::none_of(_runtimeEffectOptions.begin() + i + 1, _runtimeEffectOptions.end(), [](const auto& effect) { return effect.HasScale(); })) {
			D3D11_TEXTURE2D_DESC final{}; _effectDrawers.back().GetExternalOutputTexture()->GetDesc(&final);
			if (final.Width != out.Width || final.Height != out.Height) descriptions[i] += fmt::format(fmt::runtime(
				EffectParameterLocalization::Resource(final.Width > out.Width || final.Height > out.Height ? L"NvidiaVfx_Upscale_Up" : L"NvidiaVfx_Upscale_Down", " -> Bicubic: {}x{}")), final.Width,final.Height);
		}
	}
	std::scoped_lock lock(_vfxDescriptionMutex); _vfxDescriptions = std::move(descriptions);
}

uint32_t Renderer::_SoftwareFrameMultiplier() const noexcept {
	return _nvidiaVfxFrameGenerator ? _nvidiaVfxFrameGenerator->Multiplier() :
		_dlssFrameGenerator ? _dlssFrameGenerator->Multiplier() :
		_frayxelFrameGenerator ? _frayxelFrameGenerator->Multiplier() : 1u;
}

bool Renderer::_InitializeNvidiaVfxFrameGenerator() noexcept {
	auto candidate = std::make_unique<NvidiaVfxFrameGenerator>();
	Logger::DiagnosticCapture diagnostic;
	if (!candidate->Initialize(_backendResources, _vfxSourceTexture.get(), _vfxExecutionPlan.settings)) {
		_backendInitError = ScalingError::FrameGenerationInitFailed;
		_backendInitContext = "Nvidia VFX VFG / " + diagnostic.Details();
		_backendInitSystemError = diagnostic.SystemError(); return false;
	}
	_nvidiaVfxFrameGenerator = std::move(candidate);
	return true;
}

bool Renderer::_DrawNvidiaVfxPostEffects(ID3D11Texture2D* input, uint32_t index, uint32_t multiplier,
	const NvidiaVfxCudaFrame* cudaFrame, bool isNewCaptureFrame) noexcept {
	const auto started = std::chrono::steady_clock::now();
	auto* dc = _backendResources.GetD3DDC();
	int postGpuTicket = _vfxPostGpuTimings.Begin(_backendResources.GetD3DDevice(), dc);
	auto finishGpuTiming = wil::scope_exit([&] { _vfxPostGpuTimings.End(dc, postGpuTicket); });
	_vfxOutputIndex = index; _vfxOutputMultiplier = multiplier;
	const uint64_t inputRevision = ++_vfxPostInputRevision;
	ID3D11Texture2D* result = input;
	if (_vfxExecutionPlan.postStart < _effectDrawers.size()) {
		if (!_vfxPostInput) return false;
		if (!cudaFrame) {
			dc->CopyResource(_vfxPostInput.get(), input);
			result = _vfxPostInput.get();
		}
		FrameGuidanceView noGuidance{};
		const bool profilePost = _vfxPostProfiler.IsProfiling() && index == multiplier;
		if (profilePost) _vfxPostProfiler.OnBeginEffects(dc);
		for (size_t i = _vfxExecutionPlan.postStart; i < _effectDrawers.size(); ++i) {
			auto& drawer = _effectDrawers[i];
			drawer.SetHdrInputSource(result);
			const auto component = i < _runtimeEffectOptions.size()
				? ClassifyHdrComponent(_runtimeEffectOptions[i].name) : HdrComponentKind::None;
			if (component == HdrComponentKind::SdrToHdr || component == HdrComponentKind::HdrToSdr) {
				EffectsProfiler dummyProfiler;
				if (!drawer.DrawHdrComponent(profilePost ? _vfxPostProfiler : dummyProfiler)) return false;
			} else if (i < _nativeEffectBackends.size() && _nativeEffectBackends[i]) {
				const bool borrowedCuda = cudaFrame && i == _vfxExecutionPlan.postStart;
				if (!borrowedCuda && !drawer.PrepareHdrInput()) return false;
				const NativeEffectDrawContext context{
					.input = drawer.GetTexture(0), .output = drawer.GetOutputTexture(),
					.inputMetadata = drawer.GetHdrBoundary().inputFrame.metadata,
					.outputMetadata = drawer.GetHdrBoundary().inputFrame.metadata,
				.frameId = _processedFrame.frameId, .previousCaptureFrameId = _processedFrame.previousFrameId,
					.inputRevision = inputRevision,
					.inputHistoryRevision = _vfxParameterRevision,
					.isNewCaptureFrame = isNewCaptureFrame && index == multiplier,
				.captureFrameIndex = _processedFrame.captureIndex,
				.captureAdmissionTime100ns = _processedFrame.admissionTime100ns,
				.captureReflexFrameId = _processedFrame.reflexFrameId,
					.frameGuidance = noGuidance, .zeroFrameGuidance = noGuidance
				};
				const bool drawn = borrowedCuda ? _nativeEffectBackends[i]->DrawNvidiaVfxCudaInput(context, *cudaFrame) :
					_nativeEffectBackends[i]->Draw(context);
				if (!drawn || !drawer.CompleteHdrOutput()) return false;
				if (profilePost) _vfxPostProfiler.OnEndPass(dc);
			} else {
				EffectsProfiler dummyProfiler;
				if (!drawer.Draw(profilePost ? _vfxPostProfiler : dummyProfiler)) return false;
			}
			result = drawer.GetExternalOutputTexture();
		}
		if (profilePost) {
			_vfxPostProfiler.OnEndEffects(dc);
			_vfxPostProfiler.QueryTimings(dc);
			const auto postSnap = _vfxPostProfiler.GetSnapshot();
			if (!postSnap.passTimings.empty()) {
				uint32_t postStartPass = 0;
				for (size_t i = 0; i < _vfxExecutionPlan.postStart && i < _activeEffectDescs.size(); ++i) {
					postStartPass += static_cast<uint32_t>(_activeEffectDescs[i]->passes.size());
				}
				_effectsProfiler.SetPostPassTimings(postStartPass, postSnap.passTimings);
			}
		}
	}
	_vfxPostGpuTimings.End(dc, postGpuTicket); postGpuTicket = -1;
	_vfxPostTotalMs += std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now() - started).count();
	++_vfxPostSamples;
	const auto publicationStarted = NativeBackendTiming::Now();
	const bool success = _PublishBackendTexture(result, true, index < multiplier, _captureSequence,
		_frameSource->ResourceGeneration(), isNewCaptureFrame ? _reflex.NextPresentIdForFrame(_processedFrame.reflexFrameId) : 0);
	if constexpr (NativeBackendTiming::Enabled) _vfxPublicationCpuMs += NativeBackendTiming::ElapsedMilliseconds(publicationStarted);
	FrameTrace::Mark(FrameTrace::Event::NativeEffect, index,
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
	return success;
}

void Renderer::_LogNvidiaVfxMeasurements() noexcept {
	if constexpr (!NativeBackendTiming::Enabled) return;
	const auto frame = _nvidiaVfxFrameGenerator->TakeMeasurements();
	const auto logRuntime = [](std::string_view name, const NvidiaVfxRuntimeMeasurements& measurements) {
		const auto logStage = [&](std::string_view stage, const NvidiaVfxStageMeasurements& value) {
			Logger::Get().Info(fmt::format("Nvidia VFX timing: effect={} stage={} cpuCalls={} cpuTotalMs={:.3f} gpuSamples={} gpuSpanTotalMs={:.3f} gpuSkipped={}; CPU and GPU spans overlap, not additive",
				name, stage, value.cpuCalls, value.cpuMs, value.gpuSamples, value.gpuSpanMs, value.gpuSkipped));
		};
		logStage("import", measurements.importImage); logStage("inference", measurements.inference); logStage("export", measurements.exportImage);
		Logger::Get().Info(fmt::format("Nvidia VFX synchronization: effect={} calls={} cpuWaitTotalMs={:.3f}",
			name, measurements.synchronizeCalls, measurements.synchronizeCpuMs));
	};
	logRuntime("VFG", frame.runtime);
	for (size_t i = 0; i < _nativeEffectBackends.size(); ++i) {
		if (_nativeEffectBackends[i] && i < _runtimeEffectOptions.size()) {
			const auto measurements = _nativeEffectBackends[i]->TakeNvidiaVfxMeasurements();
			if (measurements.importImage.cpuCalls || measurements.inference.cpuCalls || measurements.exportImage.cpuCalls)
				logRuntime(_runtimeEffectOptions[i].name, measurements);
		}
	}
	const auto postGpu = _vfxPostGpuTimings.Take(_backendResources.GetD3DDC());
	const auto publicationGpu = _vfxPublicationGpuTimings.Take(_backendResources.GetD3DDC());
	const uint64_t ringWaitNs = _vfxRingWaitNanoseconds.load(std::memory_order_relaxed);
	const double ringWaitMs = double(ringWaitNs - _vfxLastReportedRingWaitNs) / 1000000.;
	_vfxLastReportedRingWaitNs = ringWaitNs;
	Logger::Get().Info(fmt::format("Nvidia VFX comparison: calls={} srvCreations={} cpuTotalMs={:.3f} readbackWaitCpuMs={:.3f} gpuSamples={} gpuSpanTotalMs={:.3f} gpuSkipped={} generatedCallbacks={} realCallbacks={} bypassedPairs={}",
		frame.comparisons, frame.srvCreations, frame.comparisonCpuMs, frame.readbackWaitCpuMs,
		frame.comparisonGpu.samples, frame.comparisonGpu.spanMs, frame.comparisonGpu.skipped,
		frame.generatedOutputs, frame.realOutputs, frame.bypassedPairs));
	Logger::Get().Info(fmt::format("Nvidia VFX post/publication: postGpuSamples={} postGpuSpanTotalMs={:.3f} postGpuSkipped={} publicationCpuTotalMs={:.3f} ringWaitCpuMs={:.3f} mutexWaitCpuMs={:.3f} publicationGpuSamples={} publicationCopyGpuSpanTotalMs={:.3f} publicationGpuSkipped={}",
		postGpu.samples, postGpu.spanMs, postGpu.skipped, _vfxPublicationCpuMs, ringWaitMs, _vfxMutexWaitCpuMs,
		publicationGpu.samples, publicationGpu.spanMs, publicationGpu.skipped));
	_vfxPublicationCpuMs = _vfxMutexWaitCpuMs = 0;
	std::scoped_lock lock(_vfxPresentTimingMutex);
	Logger::Get().Info(fmt::format("Nvidia VFX accepted presents: outputs={} intervalSamples={} intervalAvgMs={:.3f} intervalMaxMs={:.3f}; application submission, not scanout latency",
		_vfxPresentedOutputs, _vfxPresentIntervals, _vfxPresentIntervals ? _vfxPresentIntervalTotalMs / _vfxPresentIntervals : 0., _vfxPresentIntervalMaxMs));
	_vfxPresentedOutputs = _vfxPresentIntervals = 0; _vfxPresentIntervalTotalMs = _vfxPresentIntervalMaxMs = 0;
}

bool Renderer::_InitializeDLSSFrameGenerator(
	ID3D11Texture2D* input,
	const DLSSFrameGenerationSettings& settings
) noexcept {
	if (_dlssFrameGenerator) {
		if (!_dlssFrameGenerator->Drain()) {
			Logger::Get().Warn("Drain old DLSSFG feature before rebuild failed");
			return false;
		}
		_dlssFrameGenerator.reset();
	}
	D3D11_TEXTURE2D_DESC sourceDesc{};
	_frameSource->GetPipelineTexture()->GetDesc(&sourceDesc);
	auto frameGenerator = std::make_unique<DLSSFrameGenerator>();
	Logger::DiagnosticCapture diagnostic;
	if (!frameGenerator->Initialize(
		_backendResources, _ngxD3D12Core, input,
		{ sourceDesc.Width, sourceDesc.Height }, settings)) {
		_backendInitError = NgxRuntimeGuard::IsFaulted() ?
			ScalingError::NgxRestartRequired : ScalingError::FrameGenerationInitFailed;
		_backendInitContext = "DLSSFG\\DLSS_FrameGeneration";
		_backendInitContext += "\n" + diagnostic.Details();
		_backendInitSystemError = diagnostic.SystemError();
		return false;
	}
	_captureCadence.Reset();
	_captureSequence = 0;
	_captureCadenceQueueWait = {};
	_synchronousPresentInterval = _captureCadence.Interval(frameGenerator->Multiplier(), _baseFrameRateLimit);
	const double refreshRate = GetDisplayRefreshRate(ScalingWindow::Get().Handle());
	const double theoreticalOutput = _frameRateFilterTarget > 0.0f ?
		double(_frameRateFilterTarget) * frameGenerator->Multiplier() : 0.0;
	Logger::Get().Info(fmt::format(
		"DLSSFG capacity: displayRefresh={:.3f} Hz baseTarget={} requested={}x "
		"sdkMax={}x active={}x theoreticalOutput={}",
		refreshRate,
		_frameRateFilterTarget > 0.0f ?
			fmt::format("{:.3f} FPS", _frameRateFilterTarget) : "unlimited",
		settings.multiplier, frameGenerator->MaxSupportedMultiplier(),
		frameGenerator->Multiplier(),
		theoreticalOutput > 0.0 ?
			fmt::format("{:.3f} FPS", theoreticalOutput) : "capture-driven"));
	if (refreshRate > 0.0 && theoreticalOutput > refreshRate * 1.05) {
		Logger::Get().Warn(fmt::format(
			"DLSSFG requested output {:.1f} FPS exceeds the {:.1f} Hz display; "
			"higher multipliers may reduce real-frame rate without increasing "
			"visible presentation rate",
			theoreticalOutput, refreshRate));
	}
	_dlssFgDiagnosticsStart = {};
	_dlssFgCapturedFrameCount = 0;
	_dlssFgPresentedFrameCount = 0;
	_dlssFgGeneratedPublishSuccess = 0;
	_dlssFgGeneratedPublishFailure = 0;
	_dlssFgRealPublishSuccess = 0;
	_dlssFgRealPublishFailure = 0;
	_dlssFrameGenerator = std::move(frameGenerator);
	_dlssFrameGenerator->SetReflexController(&_reflex);
	_SyncBackendProfilingState();
	return true;
}

void Renderer::_HandleDLSSFrameGenerationFailure(ID3D11Texture2D* input) noexcept {
	const auto priorityCheck = wil::scope_exit([this] { _EnsureGpuPriority(true); });
	if (!_dlssFrameGenerator) {
		return;
	}

	++_dlssFgConsecutiveFailures;
	if (_dlssFgConsecutiveFailures == 1) {
		Logger::Get().Warn(
			"DLSS Frame Generation failed; resetting history and presenting real frames");
		_dlssFrameGenerator->RequestHistoryReset();
		return;
	}

	if (_dlssFgRecoveryAttempts == 0) {
		++_dlssFgRecoveryAttempts;
		const DLSSFrameGenerationSettings settings =
			_dlssFrameGenerator->Settings();
		Logger::Get().Warn("DLSS Frame Generation failed again; recreating the feature once");
		if (_InitializeDLSSFrameGenerator(input, settings)) {
			_dlssFgConsecutiveFailures = 0;
			return;
		}
	}

	_DisableDLSSFrameGenerationForSession();
}

void Renderer::_DisableDLSSFrameGenerationForSession() noexcept {
	_reflex.Stop();
	if (_dlssFrameGenerator && !_dlssFrameGenerator->Drain()) {
		Logger::Get().Warn("Drain DLSSFG queue before disabling failed");
	}
	_dlssFrameGenerator.reset();
	_synchronousPresentInterval = {};
	if (_frameSyncEnabled) {
		// A failed FG session no longer reaches the FG input gate.
		_stepTimer.Initialize(0, static_cast<float>(_FrameSyncFrameRate()), true);
	}
	Logger::Get().Error(
		"DLSS Frame Generation was disabled for this scaling session after repeated failures");
	const auto& options = ScalingWindow::Get().Options();
	if (options.reportErrorDetails) options.reportErrorDetails(
		ScalingWindow::Get().SrcTracker().Handle(), ScalingError::FrameGenerationDisabled,
		"DLSSFG\\DLSS_FrameGeneration", 0);
}

bool Renderer::_InitializeFrayxelFrameGenerator(
	ID3D11Texture2D* input,
	const FrayxelFrameGenerationSettings& settings
) noexcept {
	if (_frayxelFrameGenerator) {
		if (!_frayxelFrameGenerator->Drain()) {
			Logger::Get().Warn("Drain old FrayxelFG stream before rebuild failed");
			return false;
		}
		_frayxelFrameGenerator.reset();
	}
	auto frameGenerator = std::make_unique<FrayxelFrameGenerator>();
	Logger::DiagnosticCapture diagnostic;
	if (!frameGenerator->Initialize(
		_backendResources.GetD3DDevice(),
		_backendResources.GetD3DDC(),
		input,
		settings)) {
		_backendInitError = ScalingError::FrameGenerationInitFailed;
		_backendInitContext = std::string(FRAYXEL_FG_EFFECT_NAME);
		const std::string details = diagnostic.Details();
		if (!details.empty()) {
			_backendInitContext += "\n" + details;
		} else if (!frameGenerator->LastError().empty()) {
			_backendInitContext += "\n" + frameGenerator->LastError();
		}
		_backendInitSystemError = diagnostic.SystemError();
		return false;
	}
	_captureCadence.Reset();
	_captureSequence = 0;
	_captureCadenceQueueWait = {};
	_frayxelAdaptiveScheduler.Reset();
	_frayxelLastTimestamp100ns = 0;
	_frayxelLastFrameTime = {};
	_acceptedCaptureQueued = false;
	_acceptedCaptureQueuedInterval100ns = 0;
	const double refreshRate = GetDisplayRefreshRate(ScalingWindow::Get().Handle());
	if (frameGenerator->IsAdaptive()) {
		const double targetFps = frameGenerator->Settings().ResolveAdaptiveTargetFps(refreshRate);
		_synchronousPresentInterval = std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::duration<double>(1.0 / std::max(targetFps, 10.0)));
		Logger::Get().Info(fmt::format(
			"FrayxelFG capacity: mode=Adaptive displayRefresh={:.3f} Hz targetSource={} "
			"ratio={}% customFps={} resolvedTarget={:.2f} FPS preset={}",
			refreshRate,
			FrayxelAdaptiveTargetSourceName(frameGenerator->Settings().adaptiveTargetSource),
			frameGenerator->Settings().adaptiveRefreshRatio,
			frameGenerator->Settings().adaptiveTargetFps,
			targetFps,
			FrayxelQualityPresetName(frameGenerator->QualityPreset())));
	} else {
		_synchronousPresentInterval = _captureCadence.Interval(frameGenerator->Multiplier(), _baseFrameRateLimit);
		const double theoreticalOutput = _frameRateFilterTarget > 0.0f ?
			double(_frameRateFilterTarget) * frameGenerator->Multiplier() : 0.0;
		Logger::Get().Info(fmt::format(
			"FrayxelFG capacity: mode=Fixed displayRefresh={:.3f} Hz baseTarget={} requested={}x "
			"preset={} active={}x theoreticalOutput={}",
			refreshRate,
			_frameRateFilterTarget > 0.0f ?
				fmt::format("{:.3f} FPS", _frameRateFilterTarget) : "unlimited",
			settings.multiplier,
			FrayxelQualityPresetName(frameGenerator->QualityPreset()),
			frameGenerator->Multiplier(),
			theoreticalOutput > 0.0 ?
				fmt::format("{:.3f} FPS", theoreticalOutput) : "capture-driven"));
	}
	_dlssFgDiagnosticsStart = {};
	_dlssFgCapturedFrameCount = 0;
	_dlssFgPresentedFrameCount = 0;
	_dlssFgGeneratedPublishSuccess = 0;
	_dlssFgGeneratedPublishFailure = 0;
	_dlssFgRealPublishSuccess = 0;
	_dlssFgRealPublishFailure = 0;
	_frayxelFrameGenerator = std::move(frameGenerator);
	_SyncBackendProfilingState();
	return true;
}

void Renderer::_HandleFrayxelFrameGenerationFailure(ID3D11Texture2D* input) noexcept {
	const auto priorityCheck = wil::scope_exit([this] { _EnsureGpuPriority(true); });
	if (!_frayxelFrameGenerator) {
		return;
	}

	++_frayxelFgConsecutiveFailures;
	if (_frayxelFgConsecutiveFailures == 1) {
		Logger::Get().Warn(
			"Frayxel Frame Generation failed; resetting history and presenting real frames");
		_frayxelFrameGenerator->RequestHistoryReset();
		return;
	}

	if (_frayxelFgRecoveryAttempts == 0) {
		++_frayxelFgRecoveryAttempts;
		const FrayxelFrameGenerationSettings settings = _frayxelFrameGenerator->Settings();
		Logger::Get().Warn("Frayxel Frame Generation failed again; recreating the stream once");
		if (_InitializeFrayxelFrameGenerator(input, settings)) {
			_frayxelFgConsecutiveFailures = 0;
			return;
		}
	}

	_DisableFrayxelFrameGenerationForSession();
}

void Renderer::_DisableFrayxelFrameGenerationForSession() noexcept {
	if (_frayxelFrameGenerator && !_frayxelFrameGenerator->Drain()) {
		Logger::Get().Warn("Drain FrayxelFG stream before disabling failed");
	}
	_frayxelFrameGenerator.reset();
	_isFrayxelAdaptiveActive = false;
	_frayxelAdaptiveScheduler.Reset();
	_synchronousPresentInterval = {};
	if (_frameSyncEnabled) {
		_stepTimer.Initialize(0, static_cast<float>(_FrameSyncFrameRate()), true);
	}
	Logger::Get().Error(
		"Frayxel Frame Generation was disabled for this scaling session after repeated failures");
	const auto& options = ScalingWindow::Get().Options();
	if (options.reportErrorDetails) {
		options.reportErrorDetails(
			ScalingWindow::Get().SrcTracker().Handle(),
			ScalingError::FrameGenerationDisabled,
			std::string(FRAYXEL_FG_EFFECT_NAME),
			0);
	}
}

void Renderer::_RequestSoftwareFrameGeneratorHistoryReset(bool includeInternalFlow) noexcept {
	if (_dlssFrameGenerator) _dlssFrameGenerator->RequestHistoryReset();
	if (_frayxelFrameGenerator) {
		_frayxelFrameGenerator->RequestHistoryReset();
		_frayxelAdaptiveScheduler.Reset();
		_frayxelLastTimestamp100ns = 0;
		_frayxelLastFrameTime = {};
	}
	if (includeInternalFlow && _nvidiaVfxFrameGenerator) {
		_nvidiaVfxFrameGenerator->RequestHistoryReset();
	}
}

bool Renderer::_DrainSoftwareFrameGenerators() noexcept {
	bool succeeded = true;
	if (_nvidiaVfxFrameGenerator && !_nvidiaVfxFrameGenerator->Drain()) succeeded = false;
	if (_dlssFrameGenerator && !_dlssFrameGenerator->Drain()) {
		Logger::Get().Warn("Drain DLSSFG queue failed");
		succeeded = false;
	}
	if (_frayxelFrameGenerator && !_frayxelFrameGenerator->Drain()) {
		Logger::Get().Warn("Drain FrayxelFG stream failed");
		succeeded = false;
	}
	return succeeded;
}

void Renderer::_ResetSoftwareFrameGenerators() noexcept {
	_dlssFrameGenerator.reset();
	_nvidiaVfxFrameGenerator.reset();
	_frayxelFrameGenerator.reset();
	_vfxSourceTexture = nullptr;
	_vfxPostInput = nullptr;
}

bool Renderer::_DrainBackendPublication() noexcept {
	if (!_publicationUsesGpuOrdering) return true;
	// Steady NR submissions use the next D3D11 input-ready signal to order
	// D3D12 output reuse. Stop/resize/rebuild must also retire the final D3D11
	// consumers, including a Draw that never reached texture publication.
	const auto started = std::chrono::steady_clock::now();
	auto* dc = _backendResources.GetD3DDC();
	if (!dc || !_d3dFence || !_fenceEvent) return false;
	const auto value = ++_fenceValue;
	const HRESULT hr = dc->Signal(_d3dFence.get(), value);
	if (FAILED(hr)) {
		_StopForBackendWaitFailure("Signal backend publication lifecycle drain", hr);
		_RetirePublicationFence(value, false);
		return false;
	}
	const HRESULT registration = _d3dFence->SetEventOnCompletion(value, _fenceEvent.get());
	dc->Flush();
	if (!_WaitForPublicationFence(value, registration, "Wait for backend publication lifecycle drain")) return false;
	_lastPublishedContentFence = 0;
	_prevPublishedContentFence = 0;
	_prev2PublishedContentFence = 0;
	_armedFollowSourceFence = 0;
	_lastPublishedContentSubmitTime = {};
	_prevPublishedContentSubmitTime = {};
	_prev2PublishedContentSubmitTime = {};
	Logger::Get().Info(fmt::format("Backend publication lifecycle drain: value={} cpuMs={:.3f}", value,
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count()));
	return true;
}

uint64_t Renderer::_FollowSourceGpuGateFence() const noexcept {
	const uint32_t q = _liveTargetFrameQueue.load(std::memory_order_acquire);
	if (q == 1u) return _lastPublishedContentFence;
	if (q == 3u) return _prev2PublishedContentFence;
	return _prevPublishedContentFence;
}

bool Renderer::_ProxyFgFollowSourceGpuBusy() const noexcept {
	const uint64_t gateFence = _FollowSourceGpuGateFence();
	return (!_frameSyncEnabled || !_frameSyncUsesSharedSlot) &&
		!ScalingWindow::Get().Options().IsBenchmarkMode() &&
		_publicationUsesGpuOrdering &&
		!_HasSoftwareFrameGenerator() &&
		_d3dFence && _fenceEvent &&
		gateFence > 0 &&
		_d3dFence->GetCompletedValue() < gateFence;
}

bool Renderer::_WaitForPublicationFence(uint64_t value, HRESULT registration, const char* operation) noexcept {
	static constexpr DWORD SLICE_MS = 5000;
	static constexpr uint64_t MAX_HEALTHY_WAIT_MS = 20000;
	if (FAILED(registration)) {
		const HRESULT reason = _backendResources.GetD3DDevice()->GetDeviceRemovedReason();
		_StopForBackendWaitFailure(operation, FAILED(reason) ? reason : registration);
		if (SUCCEEDED(reason)) _RetirePublicationFence(value, true);
		return false;
	}
	const ULONGLONG started = GetTickCount64();
	for (;;) {
		const HRESULT result = WaitForGpuFence(_d3dFence.get(), value, _fenceEvent.get(), SLICE_MS);
		if (SUCCEEDED(result)) return true;
		const HRESULT reason = _backendResources.GetD3DDevice()->GetDeviceRemovedReason();
		if (FAILED(reason) || result == DXGI_ERROR_DEVICE_REMOVED) {
			_StopForBackendWaitFailure(operation, FAILED(reason) ? reason : result);
			return false;
		}
		const uint64_t elapsedMs = GetTickCount64() - started;
		if (result == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && !IsStopping() && elapsedMs < MAX_HEALTHY_WAIT_MS) {
			Logger::Get().Warn(fmt::format(
				"{} timed out after {} ms (GPU device healthy); continuing wait",
				operation, elapsedMs));
			continue;
		}
		_StopForBackendWaitFailure(operation, result);
		_RetirePublicationFence(value, true);
		return false;
	}
}

void Renderer::_RetirePublicationFence(uint64_t value, bool signalled) noexcept {
	// This value protects accepted work, including shared native source textures.
	// Stop the session on error, but keep the resources on the owning thread
	// until the copy retires or the device is removed.
	auto* dc = _backendResources.GetD3DDC();
	auto* device = _backendResources.GetD3DDevice();
	while (!signalled && SUCCEEDED(device->GetDeviceRemovedReason())) {
		signalled = SUCCEEDED(dc->Signal(_d3dFence.get(), value));
		if (signalled) dc->Flush();
		else Sleep(25);
	}
	while (_d3dFence->GetCompletedValue() < value && SUCCEEDED(device->GetDeviceRemovedReason())) Sleep(25);
}

void Renderer::_StopForBackendWaitFailure(const char* operation, HRESULT hr) noexcept {
	Logger::Get().ComError(operation, hr);
	_deferBackendRetirement.store(true, std::memory_order_release);
	if (IsStopping()) return;
	_sessionLifetime->RequestStop();
	ScalingWindow::Dispatcher().TryEnqueue([session = _sessionLifetime, operation, code = static_cast<uint32_t>(hr)] {
		auto& window = ScalingWindow::Get();
		if (!session->MatchesRun(ScalingWindow::RunId()) || !window) return;
		if (const auto report = window.Options().reportErrorDetails) {
			report(window.SrcTracker().Handle(), ScalingError::ScalingFailedGeneral, operation, code);
		} else window.ShowError(ScalingError::ScalingFailedGeneral);
		window.Stop();
	});
}

bool Renderer::_DrainNgxConsumers() noexcept {
	bool succeeded = _DrainBackendPublication();
	if (!_DrainSoftwareFrameGenerators()) succeeded = false;
	for (const auto& backend : _nativeEffectBackends) {
		if (backend && !backend->Drain()) {
			Logger::Get().Warn("Drain native NGX backend queue failed");
			succeeded = false;
		}
	}
	return succeeded;
}

bool Renderer::_ReleaseNgxConsumers() noexcept {
	const bool hasConsumers = _HasSoftwareFrameGenerator() ||
		std::ranges::any_of(_nativeEffectBackends, [](const auto& backend) { return bool(backend); });
	if (!hasConsumers) {
		if (_publicationUsesGpuOrdering) {
			_DrainBackendPublication();
		}
		_nativeEffectBackends.clear();
		_effectCudaOutputNeedsD3D11Export.clear();
		return true;
	}
	Logger::Get().Info(fmt::format("Native consumer drain enter: run={} thread={}", ScalingWindow::RunId(), GetCurrentThreadId()));
	const auto started = GetTickCount64();
	const bool drained = _DrainNgxConsumers();
	Logger::Get().Info(fmt::format("Native consumer drain exit: run={} succeeded={} elapsedMs={}",
		ScalingWindow::RunId(), drained, GetTickCount64() - started));
	if (!drained) Logger::Get().Warn("Native consumer drain failed; retiring failed consumers instead of starting a replacement");
	_ResetSoftwareFrameGenerators();
	_nativeEffectBackends.clear();
	_effectCudaOutputNeedsD3D11Export.clear();
	Logger::Get().Info(fmt::format("Native consumer release complete: run={} thread={}", ScalingWindow::RunId(), GetCurrentThreadId()));
	return drained;
}

void Renderer::_UpdateDestRect() noexcept {
	const auto& scaling = ScalingWindow::Get();
	const RECT& rendererRect = scaling.RendererRect();
	const DestAlignment alignment = scaling.Options().destAlignment;

	LONG destWidth;
	LONG destHeight;
	{
		D3D11_TEXTURE2D_DESC desc;
		_frontendSharedTextures[0]->GetDesc(&desc);
		destWidth = (LONG)desc.Width;
		destHeight = (LONG)desc.Height;
	}

	using enum DestAlignment;

	if (alignment == LeftTop || alignment == Left || alignment == LeftBottom) {
		_destRect.left = scaling.IsMonitorCapture() ? rendererRect.left : 0;
		_destRect.right = _destRect.left + destWidth;
	} else if (alignment == Top || alignment == Center || alignment == Bottom) {
		_destRect.left = (rendererRect.left + rendererRect.right - destWidth) / 2;
		_destRect.right = _destRect.left + destWidth;
	} else {
		_destRect.left = rendererRect.right - destWidth;
		_destRect.right = rendererRect.right;
	}

	if (alignment == LeftTop || alignment == Top || alignment == RightTop) {
		_destRect.top = scaling.IsMonitorCapture() ? rendererRect.top : 0;
		_destRect.bottom = _destRect.top + destHeight;
	} else if (alignment == Left || alignment == Center || alignment == Right) {
		_destRect.top = (rendererRect.top + rendererRect.bottom - destHeight) / 2;
		_destRect.bottom = _destRect.top + destHeight;
	} else {
		_destRect.top = rendererRect.bottom - destHeight;
		_destRect.bottom = rendererRect.bottom;
	}

	assert(_destRect.left + destWidth == _destRect.right);
	assert(_destRect.top + destHeight == _destRect.bottom);
}

HANDLE Renderer::_CreateSharedTexture(ID3D11Texture2D* effectsOutput) noexcept {
	D3D11_TEXTURE2D_DESC desc;
	effectsOutput->GetDesc(&desc);
	if (_hdrPresentationTexture) {
		_backendDescriptorStore.RemoveCache(_hdrPresentationTexture.get());
		_hdrPresentationTexture = nullptr;
	}
	if (_dlssFgNormalizedInput) {
		_backendDescriptorStore.RemoveCache(_dlssFgNormalizedInput.get());
		_dlssFgNormalizedInput = nullptr;
	}
	if (_dlssFgCanonicalGenerated) {
		_backendDescriptorStore.RemoveCache(_dlssFgCanonicalGenerated.get());
		_dlssFgCanonicalGenerated = nullptr;
	}
	const bool hdrEnabled = ScalingWindow::Get().Options().IsHdrCompatibilityEnabled();
	const bool xessFgHdrTerminal = hdrEnabled && _isXeSSFrameGenerationActive;
	const DXGI_FORMAT presentationFormat = hdrEnabled
		? (xessFgHdrTerminal ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT)
		: DXGI_FORMAT_R8G8B8A8_UNORM;
	if (hdrEnabled && desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
		Logger::Get().Error("HDR 发布要求 canonical FP16 输出");
		return NULL;
	}
	if (!hdrEnabled && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
		Logger::Get().Error(fmt::format("SDR 发布要求 R8G8B8A8_UNORM 输出，实际格式={}", static_cast<uint32_t>(desc.Format)));
		return NULL;
	}
	SIZE textureSize = { (LONG)desc.Width, (LONG)desc.Height };
	_dlssFgHdrNormalizationScale = 1.0f;
	if (hdrEnabled && _dlssFrameGenerator && _frameSource && desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
		const auto color = _pipelineOutputMetadata.color;
		if (color.IsValid() && std::isfinite(color.sdrWhiteNits) && color.sdrWhiteNits > 0.0f) {
			_dlssFgHdrNormalizationScale = 80.0f / color.sdrWhiteNits;
		}
		_dlssFgNormalizedInput = DirectXHelper::CreateTexture2D(
			_backendResources.GetD3DDevice(), DXGI_FORMAT_R16G16B16A16_FLOAT,
			textureSize.cx, textureSize.cy,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		_dlssFgCanonicalGenerated = DirectXHelper::CreateTexture2D(
			_backendResources.GetD3DDevice(), DXGI_FORMAT_R16G16B16A16_FLOAT,
			textureSize.cx, textureSize.cy,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		if (!_dlssFgNormalizedInput || !_dlssFgCanonicalGenerated) {
			Logger::Get().Error("Create DLSSFG HDR normalization textures failed");
			return NULL;
		}
		Logger::Get().Info(fmt::format(
			"DLSSFG HDR signed bridge ready: sdrWhiteNits={:.3f} inputScale={:.6f}",
			color.sdrWhiteNits, _dlssFgHdrNormalizationScale));
	}
	const uint32_t proxyFgSlotCount =
		(_liveTargetFrameQueue.load(std::memory_order_acquire) == 1u ||
			ScalingWindow::Get().Options().publicationBufferMode == PublicationBufferMode::SingleSlot)
		? 2u : std::min<uint32_t>(3u, MAX_SHARED_TEXTURE_SLOTS);
	_sharedTextureSlotCount = _HasSoftwareFrameGenerator() ?
		(_isFrayxelAdaptiveActive
			? MAX_SHARED_TEXTURE_SLOTS
			: std::clamp(_SoftwareFrameMultiplier() + 2u, 4u, MAX_SHARED_TEXTURE_SLOTS)) :
		(_UsesProxyFgDoubleBuffer() ? proxyFgSlotCount :
			(_UsesNonFgDoubleBuffer() ? 2u : 1u));
	_sharedSlotsUseFenceSync = _UsesNonFgDoubleBuffer() && _hasSharedPublicationFences;
	_sharedTextureGeneration.fetch_add(1, std::memory_order_release);
	_frontendPinnedSlot.store(std::numeric_limits<uint32_t>::max(), std::memory_order_release);
	_nativeOutputIdleClock.Reset();
	std::ranges::fill(_refreshedNativeOutputVersions, 0);
	_pendingDLSSFGFrontendFrames.store(0, std::memory_order_release);
	_nextBackendSharedTextureSlot = 0;
	_latestSharedTextureSlot.store(0, std::memory_order_relaxed);
	for (uint32_t i = 0; i < MAX_SHARED_TEXTURE_SLOTS; ++i) {
		_backendSharedTextureMutexes[i] = nullptr;
		_backendSharedTextures[i] = nullptr;
		_backendSharedMotionTextureMutexes[i] = nullptr;
		_backendSharedMotionTextures[i] = nullptr;
		_sharedTextureHandles[i] = nullptr;
		_sharedTextureNtHandles[i].reset();
		_sharedMotionTextureHandles[i].reset();
		_sharedTextureAvailableEvents[i].reset();
		_sharedTextureMutexKeys[i].store(0, std::memory_order_relaxed);
		_sharedTexturePublishFences[i].store(0, std::memory_order_relaxed);
		_slotConsumeFenceValues[i].store(0, std::memory_order_relaxed);
		_passThroughMutexKeys[i].store(0, std::memory_order_relaxed);
		_sharedTextureUpdateReasons[i].store(FrameUpdateReason::NewCapture, std::memory_order_relaxed);
		_sharedMotionFrameIds[i].store(0, std::memory_order_relaxed);
		_sharedMotionValid[i].store(false, std::memory_order_relaxed);
		_sharedMotionReset[i].store(true, std::memory_order_relaxed);
		_sharedTextureCaptureSequences[i].store(0, std::memory_order_relaxed);
		_sharedTextureFrameIds[i].store(0, std::memory_order_relaxed);
		_sharedTextureResourceGenerations[i].store(
			_sharedTextureGeneration.load(std::memory_order_relaxed), std::memory_order_relaxed);
		_sharedTextureTimestamps[i].store(0, std::memory_order_relaxed);
		_sharedFrameMetadata[i] = {};
	}
	for (auto& consumedKey : _lastConsumedSlotKeys) {
		consumedKey.store(0, std::memory_order_release);
	}

	for (uint32_t i = 0; i < _sharedTextureSlotCount; ++i) {
		if (_sharedSlotsUseFenceSync) {
			_backendSharedTextures[i] = DirectXHelper::CreateTexture2D(
				_backendResources.GetD3DDevice(),
				presentationFormat,
				textureSize.cx,
				textureSize.cy,
				D3D11_BIND_SHADER_RESOURCE,
				D3D11_USAGE_DEFAULT,
				D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE);
			if (!_backendSharedTextures[i]) {
				Logger::Get().Error("Create shared presentation texture failed");
				return NULL;
			}
			winrt::com_ptr<IDXGIResource1> sharedDxgiRes =
				_backendSharedTextures[i].try_as<IDXGIResource1>();
			if (!sharedDxgiRes) {
				Logger::Get().Error("Query IDXGIResource1 for shared presentation texture failed");
				return NULL;
			}
			HANDLE ntHandle = nullptr;
			const HRESULT hr = sharedDxgiRes->CreateSharedHandle(
				nullptr, GENERIC_ALL, nullptr, &ntHandle);
			if (FAILED(hr) || !ntHandle) {
				Logger::Get().ComError("Create shared presentation NT handle failed", hr);
				return NULL;
			}
			_sharedTextureNtHandles[i].reset(ntHandle);
			_sharedTextureHandles[i] = _sharedTextureNtHandles[i].get();
		} else {
			_backendSharedTextures[i] = DirectXHelper::CreateTexture2D(
				_backendResources.GetD3DDevice(),
				presentationFormat,
				textureSize.cx,
				textureSize.cy,
				D3D11_BIND_SHADER_RESOURCE,
				D3D11_USAGE_DEFAULT,
				D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
			if (!_backendSharedTextures[i]) {
				Logger::Get().Error("Create shared presentation texture failed");
				return NULL;
			}
			_backendSharedTextureMutexes[i] =
				_backendSharedTextures[i].try_as<IDXGIKeyedMutex>();
			if (!_backendSharedTextureMutexes[i]) {
				Logger::Get().Error("Get shared presentation keyed mutex failed");
				return NULL;
			}

			winrt::com_ptr<IDXGIResource> sharedDxgiRes =
				_backendSharedTextures[i].try_as<IDXGIResource>();
			const HRESULT hr = sharedDxgiRes->GetSharedHandle(
				&_sharedTextureHandles[i]);
			if (FAILED(hr) || !_sharedTextureHandles[i]) {
				Logger::Get().ComError("Get shared presentation handle failed", hr);
				return NULL;
			}
		}

		if (_proxyMotionRequest.method != OpticalFlowMethod::None) {
			D3D11_TEXTURE2D_DESC motionDesc{};
			if (_isFSR3FrameGenerationActive && _frameSource && _frameSource->GetPipelineTexture()) {
				D3D11_TEXTURE2D_DESC srcDesc{};
				_frameSource->GetPipelineTexture()->GetDesc(&srcDesc);
				motionDesc.Width = srcDesc.Width;
				motionDesc.Height = srcDesc.Height;
			} else {
				motionDesc.Width = desc.Width;
				motionDesc.Height = desc.Height;
			}
			motionDesc.MipLevels = 1;
			motionDesc.ArraySize = 1;
			motionDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
			motionDesc.SampleDesc.Count = 1;
			motionDesc.Usage = D3D11_USAGE_DEFAULT;
			motionDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			motionDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
				D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
			HRESULT motionHr = _backendResources.GetD3DDevice()->CreateTexture2D(
				&motionDesc, nullptr, _backendSharedMotionTextures[i].put());
			if (FAILED(motionHr)) {
				Logger::Get().ComError("Create Proxy FG shared motion texture failed", motionHr);
				return NULL;
			}
			_backendSharedMotionTextureMutexes[i] =
				_backendSharedMotionTextures[i].try_as<IDXGIKeyedMutex>();
			winrt::com_ptr<IDXGIResource1> motionDxgiResource =
				_backendSharedMotionTextures[i].try_as<IDXGIResource1>();
			if (!_backendSharedMotionTextureMutexes[i] || !motionDxgiResource) {
				Logger::Get().Error("Create Proxy FG shared motion synchronization failed");
				return NULL;
			}
			HANDLE motionHandle = nullptr;
			motionHr = motionDxgiResource->CreateSharedHandle(
				nullptr, GENERIC_ALL, nullptr, &motionHandle);
			if (FAILED(motionHr) || !motionHandle) {
				Logger::Get().ComError("Create Proxy FG motion NT handle failed", motionHr);
				return NULL;
			}
			_sharedMotionTextureHandles[i].reset(motionHandle);
		}
		_sharedTextureAvailableEvents[i].reset(
			CreateEventW(nullptr, FALSE, TRUE, nullptr));
		if (!_sharedTextureAvailableEvents[i]) {
			Logger::Get().Win32Error(
				"Create shared presentation slot event failed");
			return NULL;
		}
	}
	Logger::Get().Info(fmt::format(
		"Presentation publication initialized: mode={} slots={} sync={}",
		_UsesNonFgDoubleBuffer() ? "Non-FG dual-slot" :
		(_HasSoftwareFrameGenerator() ? "DLSSFG bounded" :
			(_UsesProxyFgDoubleBuffer() ? "Proxy FG FIFO" : "Single-slot")),
		_sharedTextureSlotCount,
		_sharedSlotsUseFenceSync ? "shared-fence-nt" : "keyed-mutex"));
	if (xessFgHdrTerminal) {
		_hdrPresentationTexture = DirectXHelper::CreateTexture2D(
			_backendResources.GetD3DDevice(), DXGI_FORMAT_R10G10B10A2_UNORM,
			textureSize.cx, textureSize.cy,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		if (!_hdrPresentationTexture) {
			Logger::Get().Error("Create XeSSFG HDR10 presentation texture failed");
			return NULL;
		}
	}
	HdrTransformParameters passThroughTransform = HdrColorTransform::ForFrame(_pipelineOutputMetadata.color);
	if (ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() &&
		!ScalingWindow::Get().Options().IsHdrCaptureEnabled()) {
		// Original comparison for an SDR source on an HDR swap chain must reflect
		// Windows' desktop SDR presentation white level, not SDR_to_HDR's output target.
		const HMONITOR monitor = MonitorFromWindow(ScalingWindow::Get().Handle(), MONITOR_DEFAULTTONEAREST);
		const float monitorSdrWhite = Win32Helper::GetMonitorSdrWhiteNits(monitor);
		passThroughTransform = {};
		passThroughTransform.sdrWhiteNits =
			(std::isfinite(monitorSdrWhite) && monitorSdrWhite >= 80.0f) ? monitorSdrWhite : 203.0f;
	}
	if (!_passThroughFrames.InitializeBackend(_backendResources,
		_frameSource->GetPipelineTexture(), effectsOutput, _sharedTextureSlotCount,
		ScalingWindow::Get().Options().IsHdrCompatibilityEnabled(),
		passThroughTransform,
		_pipelineOutputMetadata, ScalingWindow::Get().Options().IsHdrCaptureEnabled())) {
		const auto& window = ScalingWindow::Get();
		if (const auto& report = window.Options().reportErrorDetails) {
			report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
				"Initialize original comparison resources / continuing effects", 0);
		}
	}
	if (std::ranges::any_of(_runtimeEffectOptions, [](const auto& effect) {
		if (effect.name != "DLSSNR\\DLSSNR_AI_Filter") return false;
		const auto it = effect.parameters.find("processingMode");
		return it != effect.parameters.end() && (it->second == 4.f || it->second == 6.f);
	})) _passThroughFrames.EnableCaptureHistory(8);
	bool hasAnyNative = false;
	bool hasAuditedNative = false;
	bool onlyAuditedNative = true;
	for (size_t i = 0; i < _nativeEffectBackends.size(); ++i) {
		if (!_nativeEffectBackends[i]) continue;
		hasAnyNative = true;
		if (i >= _runtimeEffectOptions.size()) {
			onlyAuditedNative = false;
			break;
		}
		const std::string& name = _runtimeEffectOptions[i].name;
		const bool isAudited = name == "DLSSNR\\DLSSNR_AI_Filter" ||
			name == "DLSS\\DLSS_SR" ||
			name == "FSR2\\FSR2_SR" ||
			name == "RTXVideo\\RTXVideo_VSR" ||
			name == "RTXVideo\\RTXVideo_HDR" ||
			name == NVIDIA_VFX_UPSCALE_ID;
		if (!isAudited) {
			onlyAuditedNative = false;
			break;
		}
		hasAuditedNative = true;
	}
	const auto& options = ScalingWindow::Get().Options();
	const bool auditedWgcNative = hasAuditedNative && onlyAuditedNative &&
		options.captureMethod == CaptureMethod::GraphicsCapture;
	const bool auditedFg = (_isXeSSFrameGenerationActive || _isFSR3FrameGenerationActive ||
		_HasSoftwareFrameGenerator()) && onlyAuditedNative;
	_gpuOrderedPureHlsl = !hasAnyNative &&
		!_HasSoftwareFrameGenerator() && !_HasProxyFrameGenerator() &&
		options.captureMethod == CaptureMethod::GraphicsCapture;
	_publicationUsesGpuOrdering = auditedWgcNative || auditedFg || _gpuOrderedPureHlsl;
	_lastPublishedContentFence = 0;
	_prevPublishedContentFence = 0;
	_prev2PublishedContentFence = 0;
	_armedFollowSourceFence = 0;
	_lastPublishedContentSubmitTime = {};
	_prevPublishedContentSubmitTime = {};
	_prev2PublishedContentSubmitTime = {};
	Logger::Get().Info(fmt::format(
		"Backend publication policy: mode={} publicationCpuWait={} deferredLifecycleDrain={}; CPU timings measure API wall time, not GPU duration",
		_publicationUsesGpuOrdering ? "gpu-ordered" : "cpu-completion",
		!_publicationUsesGpuOrdering, _publicationUsesGpuOrdering));
	return _sharedTextureHandles[0];
}

void Renderer::_BackendThreadProc() noexcept {
	const auto finishReflexCapture = wil::scope_exit([this] { _reflex.CompleteCapture(); });
	FrameTrace::BindBackend();
#ifdef _DEBUG
	SetThreadDescription(GetCurrentThread(), L"Magpie-缩放后端线程");
#endif

	winrt::init_apartment(winrt::apartment_type::single_threaded);
	const auto cleanupBackend = wil::scope_exit([this] {
		_pendingEffectParameterUpdates.clear();
		if (!_ReleaseNgxConsumers()) Logger::Get().Warn("Backend retired after a failed native consumer drain");
		_pendingFrameSyncOutput = nullptr;
		_pendingFrameSyncHasPhysicalCapture = false;
		_frameSource.reset();
	});

	if (!_InitBackend() || IsStopping()) {
		_NotifyBackendTexturesReady(false);
		return;
	}
	_EnsureGpuPriority(true);
	_SyncBackendProfilingState();
	_NotifyBackendTexturesReady(true);

	StepTimerStatus stepTimerStatus = StepTimerStatus::WaitForNewFrame;
	const bool waitForNewFrame =
		_frameSource->WaitType() == FrameSourceWaitType::WaitForMessage ||
		_frameSource->WaitType() == FrameSourceWaitType::WaitForEvent;
	const bool noWaitSource = _frameSource->WaitType() == FrameSourceWaitType::NoWait;
	std::chrono::steady_clock::time_point lastNoWaitCaptureTime{};

	MSG msg;
	bool reflexCleanupStopQueued = false;
	_refreshedNativeOutputVersions.resize(_nativeEffectBackends.size());
	const auto recordFollowSourceGpuBurst = [this](double burstMs) noexcept {
		_lastFollowSourceGpuBurstMs = burstMs;
		if (burstMs <= 0.0 || burstMs >= 250.0) return;
		const bool burstSpike = _followSourceGpuBurstEmaMs >= 0.8 &&
			burstMs >= _followSourceGpuBurstEmaMs * 1.8 &&
			(burstMs - _followSourceGpuBurstEmaMs) >= 1.5;
		if (burstSpike) {
			const auto now = std::chrono::steady_clock::now();
			if (now >= _nextBurstGpuPriorityCheck) {
				_nextBurstGpuPriorityCheck = now + std::chrono::milliseconds(250);
				_EnsureGpuPriority(true);
			}
			// Gently track sustained workload transitions (e.g. NVOF/DLSSNR warmup)
			// so the EMA converges instead of latching on every frame.
			_followSourceGpuBurstEmaMs = _followSourceGpuBurstEmaMs * 0.90 + burstMs * 0.10;
		} else {
			_followSourceGpuBurstEmaMs = _followSourceGpuBurstEmaMs > 0.0
				? (_followSourceGpuBurstEmaMs * 0.85 + burstMs * 0.15)
				: burstMs;
		}
	};
	const auto hasReadyNativeOutput = [this] {
		// The staged image and all Draw-owned identity/guidance stay immutable.
		// In particular, after-output maintenance belongs after its publication.
		if (_pendingFrameSyncOutput) return false;
		FrameTrace::Scope traceAsync(FrameTrace::Event::NativeAsyncService);
		bool ready = false;
		for (uint32_t i = 0; i < _nativeEffectBackends.size(); ++i) if (const auto& backend = _nativeEffectBackends[i]) {
			backend->ServiceAsync();
			if (backend->HasPendingPostOutputWork()) backend->ServiceAfterOutput();
			if (_effectDescs[i].name == "DLSSNR\\DLSSNR_AI_Filter") {
				const auto failure = backend->GetDlssNrFailure();
				if (!failure.operation.empty()) _SetDlssNrStatus(i, DlssNrState::Stopped, failure);
			}
			ready |= backend->HasReadyOutput() &&
				backend->ReadyOutputVersion() != _refreshedNativeOutputVersions[i];
		}
		return ready;
	};
	while (true) {
		if (_reflex.PacingState() == ReflexPacingState::CleanupFailed && !reflexCleanupStopQueued) {
			reflexCleanupStopQueued = true;
			Logger::Get().Warn("Reflex frame limit cleanup failed; stopping scaling");
			ScalingWindow::Dispatcher().TryEnqueue([session = _sessionLifetime] {
				auto& window = ScalingWindow::Get();
				if (!session->IsCurrent(ScalingWindow::RunId()) || !window) return;
				window.Stop();
			});
		}
		if (NgxRuntimeGuard::IsFaulted() && _ngxD3D12Core.Device() && !_sessionLifetime->IsStopping()) {
			ScalingWindow::Dispatcher().TryEnqueue([session = _sessionLifetime]() {
				auto& window = ScalingWindow::Get();
				if (!session->IsCurrent(ScalingWindow::RunId()) || !window) return;
				if (const auto report = window.Options().reportErrorDetails) {
					report(window.SrcTracker().Handle(), ScalingError::NgxRestartRequired,
						fmt::format("NGX runtime fault at {:#x}, thread={}; restart required",
							NgxRuntimeGuard::FaultAddress(), NgxRuntimeGuard::FaultThread()),
						NgxRuntimeGuard::FaultCode());
				} else {
					window.ShowError(ScalingError::NgxRestartRequired);
				}
				window.Stop();
			});
			return;
		}
		if (_sessionLifetime->IsStopping()) {
			if (GetMessage(&msg, NULL, 0, 0) <= 0) {
				return;
			}
			DispatchMessage(&msg);
			continue;
		}
		_EnsureGpuPriority();
		std::optional<std::chrono::nanoseconds> qualityDelay;
		if (hasReadyNativeOutput()) {
			qualityDelay = _nativeOutputIdleClock.Remaining(std::chrono::steady_clock::now());
			if (_HasSoftwareFrameGenerator() && _pendingDLSSFGFrontendFrames.load(std::memory_order_acquire) != 0)
				qualityDelay = std::max(*qualityDelay, std::chrono::nanoseconds(std::chrono::milliseconds(2)));
		}
		if (_passThroughWakePending.load(std::memory_order_acquire) &&
			_HasSoftwareFrameGenerator() &&
			_pendingDLSSFGFrontendFrames.load(std::memory_order_acquire) != 0) {
			const auto wakeDelay = std::chrono::nanoseconds(std::chrono::milliseconds(2));
			qualityDelay = qualityDelay ? std::min(*qualityDelay, wakeDelay) : wakeDelay;
		}
		bool fpsUpdated = false;
		if (ActiveFrameSyncBackend() != _appliedFrameSyncBackend) _UpdateFrameRateLimits();
		if (_d3dFence && (_lastPublishedContentFence > 0 || _prevPublishedContentFence > 0 || _prev2PublishedContentFence > 0)) {
			const uint64_t completed = _d3dFence->GetCompletedValue();
			const auto completedAt = std::chrono::steady_clock::now();
			if (_lastPublishedContentFence > 0 && completed >= _lastPublishedContentFence) {
				if (_lastPublishedContentSubmitTime != std::chrono::steady_clock::time_point{}) {
					recordFollowSourceGpuBurst(std::chrono::duration<double, std::milli>(
						completedAt - _lastPublishedContentSubmitTime).count());
				}
				_lastPublishedContentFence = 0;
				_prevPublishedContentFence = 0;
				_prev2PublishedContentFence = 0;
				_lastPublishedContentSubmitTime = {};
				_prevPublishedContentSubmitTime = {};
				_prev2PublishedContentSubmitTime = {};
				_armedFollowSourceFence = 0;
			} else if (_prevPublishedContentFence > 0 && completed >= _prevPublishedContentFence) {
				if (_prevPublishedContentSubmitTime != std::chrono::steady_clock::time_point{}) {
					recordFollowSourceGpuBurst(std::chrono::duration<double, std::milli>(
						completedAt - _prevPublishedContentSubmitTime).count());
				}
				_prevPublishedContentFence = 0;
				_prev2PublishedContentFence = 0;
				_prevPublishedContentSubmitTime = {};
				_prev2PublishedContentSubmitTime = {};
				_armedFollowSourceFence = 0;
			} else if (_prev2PublishedContentFence > 0 && completed >= _prev2PublishedContentFence) {
				if (_prev2PublishedContentSubmitTime != std::chrono::steady_clock::time_point{}) {
					recordFollowSourceGpuBurst(std::chrono::duration<double, std::milli>(
						completedAt - _prev2PublishedContentSubmitTime).count());
				}
				_prev2PublishedContentFence = 0;
				_prev2PublishedContentSubmitTime = {};
				_armedFollowSourceFence = 0;
			}
		}
		bool waitedForContent = false;
		FrameTrace::Scope traceWait(FrameTrace::Event::BackendWait);
		if (_reflex.CaptureBlocked()) {
			traceWait.Data(static_cast<int64_t>(FrameTrace::BackendWaitReason::ReflexCapture));
			waitedForContent = true;
			MsgWaitForMultipleObjectsEx(0, nullptr, 50, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
		} else if (_IsDLSSFGQueueFull()) {
			traceWait.Data(static_cast<int64_t>(FrameTrace::BackendWaitReason::FrameGenerationCapacity));
			// Apply existing output backpressure before accepting/processing the
			// next base image. Slot events still own the eventual publication.
			waitedForContent = true;
			const auto waitStart = std::chrono::steady_clock::now();
			FrameTrace::Scope tracePressure(FrameTrace::Event::InputBackpressure);
			HANDLE consumed = _frameSyncConsumedEvent.get();
			if (MsgWaitForMultipleObjectsEx(consumed ? 1 : 0, consumed ? &consumed : nullptr,
				50, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) {
				_StopForBackendWaitFailure("Wait for frame generation capacity", HRESULT_FROM_WIN32(GetLastError()));
				continue;
			}
			_captureCadenceQueueWait += std::chrono::steady_clock::now() - waitStart;
		} else if (_pendingFrameGenerationInput) {
			traceWait.Data(static_cast<int64_t>(FrameTrace::BackendWaitReason::FrameGenerationDeadline));
			_fgInputClock.SetInterval(std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::duration<double>(1.0 / _FrameSyncFrameRate())));
			const auto now = std::chrono::steady_clock::now();
			WaitForFramePacing(_fgInputClock.Due(now) - now, _fgInputTimer);
		} else if (_FrameSyncBlocksCapture()) {
			traceWait.Data(static_cast<int64_t>(FrameTrace::BackendWaitReason::PublicationAck),
				_sharedTextureMutexKeys[0].load(std::memory_order_acquire));
			waitedForContent = true;
			HANDLE consumed = _frameSyncConsumedEvent.get();
			if (MsgWaitForMultipleObjectsEx(consumed ? 1 : 0, consumed ? &consumed : nullptr,
				50, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) {
				_StopForBackendWaitFailure("Wait for publication acknowledgement", HRESULT_FROM_WIN32(GetLastError()));
				continue;
			}
		} else if (_ProxyFgNextSlotBusy()) {
			traceWait.Data(static_cast<int64_t>(FrameTrace::BackendWaitReason::PublicationAck),
				_sharedTextureMutexKeys[_nextBackendSharedTextureSlot % _sharedTextureSlotCount].load(std::memory_order_acquire));
			waitedForContent = true;
			HANDLE consumed = _frameSyncConsumedEvent.get();
			if (MsgWaitForMultipleObjectsEx(1, &consumed, 50, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) {
				_StopForBackendWaitFailure("Wait for Proxy FG slot consumption", HRESULT_FROM_WIN32(GetLastError()));
				continue;
			}
		} else if (_ProxyFgFollowSourceGpuBusy()) {
			const uint64_t gateFence = _FollowSourceGpuGateFence();
			traceWait.Data(static_cast<int64_t>(FrameTrace::BackendWaitReason::PublicationAck),
				gateFence);
			waitedForContent = true;
			if (_armedFollowSourceFence != gateFence) {
				ResetEvent(_fenceEvent.get());
				const HRESULT armHr = _d3dFence->SetEventOnCompletion(gateFence, _fenceEvent.get());
				if (FAILED(armHr)) {
					if (gateFence == _lastPublishedContentFence) {
						_lastPublishedContentFence = 0;
						_lastPublishedContentSubmitTime = {};
					}
					if (gateFence >= _prevPublishedContentFence) {
						_prevPublishedContentFence = 0;
						_prevPublishedContentSubmitTime = {};
					}
					_prev2PublishedContentFence = 0;
					_prev2PublishedContentSubmitTime = {};
					_armedFollowSourceFence = 0;
				} else {
					_armedFollowSourceFence = gateFence;
				}
			}
			if (_armedFollowSourceFence == gateFence && gateFence > 0) {
				HANDLE fenceHandle = _fenceEvent.get();
				if (MsgWaitForMultipleObjectsEx(1, &fenceHandle, 50, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) {
					_StopForBackendWaitFailure("Wait for follow-source GPU completion", HRESULT_FROM_WIN32(GetLastError()));
					continue;
				}
				const uint64_t completed = _d3dFence->GetCompletedValue();
				if (completed >= gateFence) {
					const auto completedAt = std::chrono::steady_clock::now();
					if (_lastPublishedContentFence > 0 && completed >= _lastPublishedContentFence) {
						if (_lastPublishedContentSubmitTime != std::chrono::steady_clock::time_point{}) {
							recordFollowSourceGpuBurst(std::chrono::duration<double, std::milli>(
								completedAt - _lastPublishedContentSubmitTime).count());
						}
						_lastPublishedContentFence = 0;
						_prevPublishedContentFence = 0;
						_prev2PublishedContentFence = 0;
						_lastPublishedContentSubmitTime = {};
						_prevPublishedContentSubmitTime = {};
						_prev2PublishedContentSubmitTime = {};
					} else if (_prevPublishedContentFence > 0 && completed >= _prevPublishedContentFence) {
						if (_prevPublishedContentSubmitTime != std::chrono::steady_clock::time_point{}) {
							recordFollowSourceGpuBurst(std::chrono::duration<double, std::milli>(
								completedAt - _prevPublishedContentSubmitTime).count());
						}
						_prevPublishedContentFence = 0;
						_prev2PublishedContentFence = 0;
						_prevPublishedContentSubmitTime = {};
						_prev2PublishedContentSubmitTime = {};
					} else if (_prev2PublishedContentFence > 0 && completed >= _prev2PublishedContentFence) {
						if (_prev2PublishedContentSubmitTime != std::chrono::steady_clock::time_point{}) {
							recordFollowSourceGpuBurst(std::chrono::duration<double, std::milli>(
								completedAt - _prev2PublishedContentSubmitTime).count());
						}
						_prev2PublishedContentFence = 0;
						_prev2PublishedContentSubmitTime = {};
					}
					_armedFollowSourceFence = 0;
				}
			}
		} else if (!_pendingFrameSyncOutput) {
			traceWait.Data(static_cast<int64_t>(FrameTrace::BackendWaitReason::Capture),
				static_cast<int64_t>(ActiveFrameSyncBackend()));
			// A quiet polling source needs no duplicate readbacks between every
			// message-pump turn. Keep motion unthrottled and bound idle resumption.
			const bool quietNoWaitSource = noWaitSource && _capturedFrameId != 0 && _stepTimer.FrameCount() != 0 &&
				std::chrono::steady_clock::now() - lastNoWaitCaptureTime >= std::chrono::milliseconds(50);
			if (quietNoWaitSource) {
				const auto pollDelay = std::chrono::nanoseconds(std::chrono::milliseconds(4));
				qualityDelay = std::min(qualityDelay.value_or(pollDelay), pollDelay);
			}
			const bool passThroughWakeReady = _passThroughWakePending.load(std::memory_order_acquire) &&
				_capturedFrameId != 0 &&
				!(_HasSoftwareFrameGenerator() && _pendingDLSSFGFrontendFrames.load(std::memory_order_acquire) != 0);
			stepTimerStatus = _stepTimer.WaitForNextFrame(
				(waitForNewFrame || quietNoWaitSource) && !_forceNextRender && !passThroughWakeReady &&
				stepTimerStatus != StepTimerStatus::WaitForFPSLimiter,
				fpsUpdated, _frameSource->FrameArrivedEvent(), qualityDelay);
		}

		traceWait.End();
		FrameTrace::Scope traceMessages(FrameTrace::Event::BackendMessages);
		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) {
				// 不能在前端线程释放
				return;
			}

			DispatchMessage(&msg);
		}

		traceMessages.End();
		if (_sessionLifetime->IsStopping()) continue;
		if (_pendingFrameSyncOutput) {
			// Consume the acknowledged slot before applying edits, servicing native
			// output, or accepting input that could overwrite the staged resources.
			_PublishPendingFrameSyncOutput();
			continue;
		}
		if (_pendingFrameGenerationInput) {
			const auto now = std::chrono::steady_clock::now();
			if (now < _fgInputClock.Due(now)) continue;
			// Do not replace colour/reference/motion before this input enters FG.
			auto input = std::move(_pendingFrameGenerationInput);
			_fgInputClock.Submitted(now);
			_CompleteBackendFrame(input.get(), std::exchange(_pendingFrameGenerationHasPhysicalCapture, false), _captureSequence);
			_backendContentInFlight.store(false, std::memory_order_release);
			if (!_HasSoftwareFrameGenerator() || !_synchronousFramePresentationEnabled.load(std::memory_order_acquire)) {
				PostMessage(ScalingWindow::Get().Handle(), CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
			}
			continue;
		}
		if (waitedForContent && _passThroughWakePending.load(std::memory_order_acquire)) {
			_PublishPassThroughOnly();
		}
		if (_FrameSyncBlocksCapture()) continue;
		if (_ProxyFgNextSlotBusy() || _ProxyFgFollowSourceGpuBusy()) continue;
		// Refresh StepTimer's frame-start timestamp before accepting new input.
		if (waitedForContent) continue;
		if (!_pendingEffectParameterUpdates.empty()) {
			// Complete the previous revision before applying a new per-output snapshot.
			if ((_nvidiaVfxFrameGenerator || _frayxelFrameGenerator) &&
				_pendingDLSSFGFrontendFrames.load(std::memory_order_acquire) != 0) {
				MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE); continue;
			}
			_ApplyPendingEffectParameters();
		}

		const bool nativeOutputReady = hasReadyNativeOutput();
		if (stepTimerStatus == StepTimerStatus::WaitForFPSLimiter) {
			_PublishPassThroughOnly();
			// 新帧消息可能已被处理，之后的 WaitForNextFrame 不要等待消息，直到状态变化
			continue;
		}

		FrameTrace::SetFrame(_capturedFrameId + 1); // Candidate id until CaptureAccepted.
		FrameTrace::Scope traceCapture(FrameTrace::Event::CaptureUpdate);
		if (_dlssFrameGenerator || _frameSyncBackend == FrameSyncBackend::Reflex) {
			const auto candidate = _reflex.BeginCapture(_capturedFrameId + 1);
			if (!candidate && ActiveFrameSyncBackend() == FrameSyncBackend::Reflex) continue;
		}
		if (_reflex.CaptureBlocked()) continue;
		if (ActiveFrameSyncBackend() != _appliedFrameSyncBackend) {
			_UpdateFrameRateLimits();
			continue;
		}
		if (_sessionLifetime->IsStopping()) continue;
		_stepTimer.CaptureStarting();
		FrameTrace::Mark(FrameTrace::Event::CaptureStart, static_cast<int64_t>(ActiveFrameSyncBackend()),
			_frameSource->CaptureSequence());
		const FrameSourceState frameSourceState = _frameSource->Update();
		_effectsProfiler.SetSuspended(_backendResources.GetD3DDevice(), _frameSource->IsCaptureInterrupted());
		_effectsProfiler.Poll(_backendResources.GetD3DDC());
		_captureAllowsIdle.store(frameSourceState != FrameSourceState::Error &&
			!_frameSource->IsCaptureInterrupted(), std::memory_order_release);
		// A rejected attempt completes its cycle only after opening Render.
		// Input-validation scopes retain their SIM candidate through duplicate
		// GPU work, as empty polls do; staged FG retains its base ID.
		const auto discardReflexRender = wil::scope_exit([this] {
			if (!_pendingFrameGenerationInput && !_pendingFrameSyncOutput) _reflex.DiscardCaptureRender();
		});
		traceCapture.Data(static_cast<int64_t>(frameSourceState));
		traceCapture.End();
		FrameTrace::Mark(FrameTrace::Event::CaptureResult, static_cast<int64_t>(frameSourceState),
			_frameSource->CaptureTimestamp100ns());
		if (_sessionLifetime->IsStopping()) continue;
		switch (frameSourceState) {
		case FrameSourceState::Waiting:
			if (_frameSource->IsCaptureInterrupted()) {
				_followSourceGpuBurstEmaMs = 0.0;
				_nextBurstGpuPriorityCheck = {};
				if (_backendScreenshotRequest &&
					_backendScreenshotRequest->state.load() == SceneScreenshotState::Pending)
					_FailScreenshotRequest(_backendScreenshotRequest, "Capture interrupted before screenshot handoff completed", ERROR_CANCELLED, true);
				_reflex.CompleteCapture();
				// Keep the last published frame; even live parameter edits must wait
				// for valid input before re-entering temporal effects. The timeout
				// also avoids busy spinning after the minimum-FPS deadline expires.
				if (fpsUpdated) PostMessage(ScalingWindow::Get().Handle(),
					CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
				const HANDLE arrived = _frameSource->FrameArrivedEvent();
				MsgWaitForMultipleObjectsEx(arrived ? 1 : 0, arrived ? &arrived : nullptr,
					50, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
				break;
			}
			if (stepTimerStatus != StepTimerStatus::ForceNewFrame && !_forceNextRender &&
				!(nativeOutputReady && _nativeOutputIdleClock.Remaining(std::chrono::steady_clock::now()).count() == 0)) {
				_PublishPassThroughOnly();
				if (fpsUpdated) {
					// FPS 变化则要求前端重新渲染以更新叠加层，调整大小时这个操作十分必要
					PostMessage(ScalingWindow::Get().Handle(),
						CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
				}
				break;
			}

			// 强制帧
			if (_capturedFrameId == 0) {
				// The output texture has no defined contents before first capture.
				break;
			}
			// A same-capture update may replace the completed base only after the
			// previous FG batch has drained. A new capture retains its normal FIFO
			// admission and is always selected before considering this redraw.
			if (_HasSoftwareFrameGenerator() &&
				_pendingDLSSFGFrontendFrames.load(std::memory_order_acquire) != 0) break;
			[[fallthrough]];
		case FrameSourceState::NewFrame:
		{
			if (frameSourceState == FrameSourceState::NewFrame && noWaitSource) {
				lastNoWaitCaptureTime = std::chrono::steady_clock::now();
			}
			const FrameUpdateReason updateReason = frameSourceState == FrameSourceState::NewFrame ?
				FrameUpdateReason::NewCapture : _forceNextRender ? FrameUpdateReason::ParameterUpdate :
				nativeOutputReady && _nativeOutputIdleClock.Remaining(std::chrono::steady_clock::now()).count() == 0 ?
				FrameUpdateReason::QualityRefresh : FrameUpdateReason::RenderRefresh;
			FrameTrace::Mark(FrameTrace::Event::RenderReason,
				static_cast<int64_t>(updateReason), _frameSource->CaptureTimestamp100ns());
			if (updateReason == FrameUpdateReason::QualityRefresh) {
				for (size_t i = 0; i < _nativeEffectBackends.size(); ++i) if (const auto& backend = _nativeEffectBackends[i]) {
					const auto version = backend->ReadyOutputVersion();
					if (!backend->HasReadyOutput() || version == _refreshedNativeOutputVersions[i]) continue;
					_refreshedNativeOutputVersions[i] = version;
					Logger::Get().Info(fmt::format(
						"Native quality refresh after source idle: effect={} enhancementVersion={} captureId={} sourceTimestamp100ns={} idleThresholdMs={:.3f}",
						i, version, _capturedFrameId, _frameSource->CaptureTimestamp100ns(),
						std::chrono::duration<double, std::milli>(_nativeOutputIdleClock.IdleInterval()).count()));
					const auto tick = FrameTrace::Tick();
					FrameTrace::Record(FrameTrace::Event::EnhancementReady, tick, tick, _capturedFrameId, i, version);
				}
			}
			_forceNextRender = false;
			_backendContentInFlight.store(true, std::memory_order_release);
			_backendMayDeferFG = true;
			_BackendRender(
				_effectDrawers.back().GetExternalOutputTexture(),
				updateReason);
			_backendMayDeferFG = false;
			if (!_pendingFrameGenerationInput && !_pendingFrameSyncOutput)
				_backendContentInFlight.store(false, std::memory_order_release);
			// DLSSFG uses synchronous, individually paced presentation so generated
			// frames cannot be coalesced into the following real frame.
			if (!_HasSoftwareFrameGenerator() ||
				!_synchronousFramePresentationEnabled.load(std::memory_order_acquire)) {
				PostMessage(ScalingWindow::Get().Handle(),
					CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
			}
			break;
		}
		case FrameSourceState::Error:
			_reflex.CompleteCapture();
			// 捕获出错，退出缩放
			ScalingWindow::Dispatcher().TryEnqueue([
				session = _sessionLifetime,
				context = std::string(_frameSource->CaptureErrorContext()),
				code = _frameSource->CaptureErrorCode()]() {
				ScalingWindow& scalingWindow = ScalingWindow::Get();
				if (!session->IsCurrent(ScalingWindow::RunId()) || !scalingWindow) return;
				if (auto report = scalingWindow.Options().reportErrorDetails) {
					report(scalingWindow.SrcTracker().Handle(), ScalingError::CaptureFailed,
						context, code);
				} else {
					scalingWindow.ShowError(ScalingError::CaptureFailed);
				}
				scalingWindow.Stop();
			});

			while (GetMessage(&msg, NULL, 0, 0)) {
				DispatchMessage(&msg);
			}

			return;
		}
	}
}

void Renderer::_UpdateFrameRateLimits() noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();
	const float liveFrontEdgeSyncRate = _liveFrontEdgeSyncFrameRate.load(std::memory_order_acquire);
	const float liveUserMaxRate = _liveUserMaxFrameRate.load(std::memory_order_acquire);
	const float liveNominalContentRate = _liveNominalContentRate.load(std::memory_order_acquire);
	std::optional<float> maxFrameRate = _captureMaxFrameRate;

	_frameRateFilterTarget = 0.0f;
	for (const EffectOption& effect : _runtimeEffectOptions) {
		if (!IsFrameRateFilterEffect(effect.name)) {
			continue;
		}
		const auto mode = effect.parameters.find("frameRateMode");
		const float modeValue = mode == effect.parameters.end() ? 0.0f : mode->second;
		const auto custom = effect.parameters.find("targetFrameRate");
		const float targetFrameRate = ResolveFrameRateFilterTarget(
			options.isFrontEdgeSyncEnabled, modeValue,
			custom == effect.parameters.end() ? 60.0f : custom->second,
			liveFrontEdgeSyncRate, _presentationRefreshRate.load(std::memory_order_acquire),
			_configuredFrameGenerationMultiplier);
		// Active frame synchronization already owns this target. Do not feed a resolved
		// auto target back as an independent cap, which would stick on monitor changes.
		if (!_frameSyncEnabled && (!maxFrameRate || targetFrameRate < *maxFrameRate)) {
			maxFrameRate = targetFrameRate;
		}
		_frameRateFilterTarget = _frameRateFilterTarget == 0.0f
			? targetFrameRate : std::min(_frameRateFilterTarget, targetFrameRate);
		Logger::Get().Info(fmt::format(
			"Frame Rate Filter enabled: {} FPS ({})", targetFrameRate,
			UsesFrontEdgeSyncFrameRate(options.isFrontEdgeSyncEnabled, modeValue)
				? "Frame sync" : "Custom"));
	}

	if (liveUserMaxRate > 0.0f &&
		(!maxFrameRate || liveUserMaxRate < *maxFrameRate)) {
		maxFrameRate = liveUserMaxRate;
	}
	// A fixed/auto content choice still owns a target when the selected
	// presentation strategy is unsupported (e.g. DirectFlip disabled).
	// Recompute Auto on each monitor/multiplier change; do not persist this cap.
	if (options.isFrontEdgeSyncEnabled && !_frameSyncEnabled && !options.IsBenchmarkMode()) {
		maxFrameRate = float(ResolvePresentationFrameRate(liveFrontEdgeSyncRate,
			maxFrameRate.value_or(0.0f), _presentationRefreshRate.load(std::memory_order_acquire),
			_configuredFrameGenerationMultiplier));
	}
	const bool useFrameGeneration = std::ranges::any_of(
		_runtimeEffectOptions,
		[](const EffectOption& effect) { return IsFrameGenerationEffect(effect.name); });
	_existingBaseFrameRateLimit.store(maxFrameRate.value_or(0.0f), std::memory_order_release);
	const float benchmarkMinRate = options.IsBenchmarkMode() ? std::numeric_limits<float>::max() : 0.0f;
	if (_frameSyncEnabled) Logger::Get().Info(fmt::format(
		"Frame sync effective base target: {:.3f} FPS (existingLimit={:.3f})",
		_FrameSyncFrameRate(), maxFrameRate.value_or(0.0f)));
	if (_frameSyncBackend == FrameSyncBackend::Reflex)
		_reflex.SetFrameRateLimit(FrameSyncIntervalUs(_FrameSyncFrameRate()));
	_appliedFrameSyncBackend = ActiveFrameSyncBackend();
	if (_frameSyncBackend == FrameSyncBackend::Reflex &&
		_appliedFrameSyncBackend == FrameSyncBackend::Async && !_reflex.CanResume() && !_reflexFallbackLogged) {
		_reflexFallbackLogged = true;
		Logger::Get().Info("Reflex unavailable; using Async base pacing");
	}
	// Exactly one owner for the base FPS. Capacity/resource waits remain active.
	const bool consumerPacing = (_appliedFrameSyncBackend == FrameSyncBackend::FrontEdge &&
		(_frameSyncUsesSharedSlot || _HasSoftwareFrameGenerator() || _effectDrawers.empty())) ||
		_appliedFrameSyncBackend == FrameSyncBackend::XeLL || _appliedFrameSyncBackend == FrameSyncBackend::Reflex;
	const std::optional<float> fallbackLimit = _frameSyncEnabled ?
		std::optional<float>(float(_FrameSyncFrameRate())) : maxFrameRate;
	// Idle presentation floor belongs to frontend presentation, never capture/effects.
	// When completely stationary, keep a lightweight frontend cached replay at
	// min(displayHz, 60 Hz) across all presenters without re-running backend effects.
	const double targetIdleRate = options.minFrameRate > 0.0f ? double(options.minFrameRate) : 60.0;
	_idleRedrawRate.store(std::min(targetIdleRate,
		_presentationRefreshRate.load(std::memory_order_acquire)), std::memory_order_release);
	_stepTimer.Initialize(useFrameGeneration ? 0.0f : benchmarkMinRate, consumerPacing ? std::nullopt : fallbackLimit,
		_appliedFrameSyncBackend == FrameSyncBackend::Async || _appliedFrameSyncBackend == FrameSyncBackend::Reflex);

	_baseFrameRateLimit = _frameSyncEnabled ? _FrameSyncFrameRate() : maxFrameRate.value_or(0.0f);
	const bool fixedContent = options.frameRefresh.contentMode != ContentFrameRateMode::Source && !options.IsBenchmarkMode();
	const auto nominalTarget = ResolvePresentationFrameRate(
		liveNominalContentRate,
		0, _presentationRefreshRate.load(std::memory_order_acquire), _configuredFrameGenerationMultiplier);
	const bool constrained = fixedContent && _baseFrameRateLimit > 0 && _baseFrameRateLimit + 0.0001 < nominalTarget;
	if (options.contentTargetChanged && (!_reportedContentTarget || *_reportedContentTarget != _baseFrameRateLimit ||
		_reportedFixedContent != fixedContent || _reportedContentConstraint != constrained)) {
		_reportedContentTarget = _baseFrameRateLimit;
		_reportedFixedContent = fixedContent;
		_reportedContentConstraint = constrained;
		try { options.contentTargetChanged(ScalingWindow::Get().SrcTracker().Handle(), fixedContent, _baseFrameRateLimit, constrained); }
		catch (...) { Logger::Get().Warn("Unable to notify the frontend of the content target"); }
	}
	if (_HasSoftwareFrameGenerator() && !_isFrayxelAdaptiveActive) _synchronousPresentInterval =
		_captureCadence.Interval(_SoftwareFrameMultiplier(), _baseFrameRateLimit);
}

HANDLE Renderer::_InitBackend() noexcept {
	if (IsStopping()) return NULL;
	// 创建 DispatcherQueue
	{
		winrt::Windows::System::DispatcherQueueController dqc{ nullptr };
		HRESULT hr = CreateDispatcherQueueController(
			DispatcherQueueOptions{
				.dwSize = sizeof(DispatcherQueueOptions),
				.threadType = DQTYPE_THREAD_CURRENT
			},
			(PDISPATCHERQUEUECONTROLLER*)winrt::put_abi(dqc)
		);
		if (FAILED(hr)) {
			Logger::Get().ComError("CreateDispatcherQueueController 失败", hr);
			return NULL;
		}

		_backendThreadDispatcher = dqc.DispatcherQueue();
	}

	_runtimeEffectOptions = ScalingWindow::Get().Options().effects;
	_runtimeHdrComponents = ScalingWindow::Get().Options().hdrComponents;
	ScalingWindow::Get().Options().parameterSession->Applied(_runtimeEffectOptions);

	for (const auto& effect : _runtimeEffectOptions) {
		if (EffectRequiresNvidiaRuntimeStartup(effect.name)) {
			_ReportStartupProgress(StartupStage::NvidiaRuntime);
			break;
		}
	}

	Logger::DiagnosticCapture backendDiagnostic;
	if (!_backendResources.Initialize(false)) {
		_backendInitError = ScalingError::GraphicsDeviceInitFailed;
		_backendInitContext = "Create processing device\n" + backendDiagnostic.Details();
		_backendInitSystemError = backendDiagnostic.SystemError();
		return NULL;
	}
	if (IsStopping()) return NULL;

	ID3D11Device5* d3dDevice = _backendResources.GetD3DDevice();
	if (_frameSyncBackend == FrameSyncBackend::Reflex && _reflex.CanResume()) {
		DXGI_ADAPTER_DESC1 backend{}, frontend{};
		if (FAILED(_backendResources.GetGraphicsAdapter()->GetDesc1(&backend)) ||
			FAILED(_frontendResources.GetGraphicsAdapter()->GetDesc1(&frontend)) ||
			backend.AdapterLuid.HighPart != frontend.AdapterLuid.HighPart ||
			backend.AdapterLuid.LowPart != frontend.AdapterLuid.LowPart) {
			Logger::Get().Warn("Reflex frame limiting needs effects and presentation on the same NVIDIA adapter; using Async");
			_reflex.Stop();
		}
	}
	_backendDescriptorStore.Initialize(d3dDevice);

	_ReportStartupProgress(StartupStage::CaptureInit);
	if (!_InitFrameSource() || IsStopping()) {
		return NULL;
	}
	_activeResourceGeneration.store(_frameSource->ResourceGeneration(), std::memory_order_release);
	{
		if (_frameSource->WaitType() == FrameSourceWaitType::NoWait) {
			// 某些捕获方式不会限制捕获帧率，因此将捕获帧率限制为屏幕刷新率
			if (const HMONITOR hMon = ScalingWindow::Get().CaptureMonitor()) {
				MONITORINFOEX mi{ { sizeof(MONITORINFOEX) } };
				GetMonitorInfo(hMon, &mi);

				DEVMODE dm{ .dmSize = sizeof(DEVMODE) };
				EnumDisplaySettings(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm);

				if (dm.dmDisplayFrequency > 0) {
					Logger::Get().Info(fmt::format("屏幕刷新率: {}", dm.dmDisplayFrequency));
					_captureMaxFrameRate = float(dm.dmDisplayFrequency);
				}
			}
		}
		_UpdateFrameRateLimits();
	}

	ID3D11Texture2D* outputTexture = _BuildEffects();
	if (!outputTexture || IsStopping()) {
		return NULL;
	}

	FrameGuidanceRequirements guidanceRequirements =
		CollectFrameGuidanceRequirements(
			_nativeEffectBackends, _dlssFrameGenerator.get(), _proxyMotionRequest);
	_motionConsumers.clear();
	if (ScalingWindow::Get().Options().IsHdrCaptureEnabled() && guidanceRequirements.HasMotion()) {
		Logger::Get().Info("HDR mode: optical-flow providers receive the canonical frame and perform provider-local format adaptation");
	}
	for (size_t i = 0; i < _runtimeEffectOptions.size(); ++i) {
		const auto& effect = _runtimeEffectOptions[i];
		const MotionVectorRequest request = IsDLSSFrameGenerationEffect(effect.name) && _dlssFrameGenerator ?
			_dlssFrameGenerator->GetFrameGuidanceRequirements().FirstMotion() :
			IsProxyFrameGenerationEffect(effect.name) ? _proxyMotionRequest :
			i < _nativeEffectBackends.size() && _nativeEffectBackends[i] ?
			_nativeEffectBackends[i]->GetFrameGuidanceRequirements().FirstMotion() : MotionVectorRequest{};
		if (request.method != OpticalFlowMethod::None)
			_motionConsumers.emplace_back(fmt::format("{}. {}", i + 1,
				_effectDescs[i].sortName.empty() ? effect.name : _effectDescs[i].sortName), request);
	}

	if (guidanceRequirements.Any()) {
		StartupStage ofStage = StartupStage::COUNT;
		guidanceRequirements.ForEachMotion([&]([[maybe_unused]] MotionVectorRequest request) {
#ifdef MP_ENABLE_NVIDIA_OPTICAL_FLOW
			if (request.method == OpticalFlowMethod::Nvidia) {
				if (ofStage == StartupStage::COUNT) ofStage = StartupStage::NvidiaOpticalFlow;
				_frameGuidanceService.SetMotionVectorProvider(request,
					std::make_unique<NvidiaOpticalFlowProvider>(static_cast<NvidiaOpticalFlowQuality>(request.quality)));
			}
#endif
#ifdef MP_ENABLE_AMD_OPTICAL_FLOW
			if (request.method == OpticalFlowMethod::Amd) {
				if (ofStage == StartupStage::COUNT) ofStage = StartupStage::AmdOpticalFlow;
				_frameGuidanceService.SetMotionVectorProvider(request,
					std::make_unique<AmdOpticalFlowProvider>(static_cast<AmdOpticalFlowMode>(request.quality)));
			}
#endif
#if MAGPIE_HAVE_LAMINAR_OPTICAL_FLOW
			if (IsLaminarOpticalFlowMethod(request.method)) {
				if (ofStage == StartupStage::COUNT) ofStage = StartupStage::LaminarOpticalFlow;
				_frameGuidanceService.SetMotionVectorProvider(request,
					std::make_unique<LaminarOpticalFlowProvider>(
						request.method, static_cast<LaminarOpticalFlowQuality>(request.quality)));
			}
#endif
		});
		if (ofStage != StartupStage::COUNT) {
			_ReportStartupProgress(ofStage);
		}
		if (!_frameGuidanceService.Initialize(
			_backendResources, _frameSource->GetPipelineTexture(), guidanceRequirements)) {
			const OpticalFlowMethod method =
				_frameGuidanceService.InitializationFailedMethod();
			const OpticalFlowInitializationError error =
				_frameGuidanceService.InitializationError();
#ifdef MP_ENABLE_NVIDIA_OPTICAL_FLOW
			constexpr bool NVIDIA_OPTICAL_FLOW_AVAILABLE = true;
#else
			constexpr bool NVIDIA_OPTICAL_FLOW_AVAILABLE = false;
#endif
#ifdef MP_ENABLE_AMD_OPTICAL_FLOW
			constexpr bool AMD_OPTICAL_FLOW_AVAILABLE = true;
#else
			constexpr bool AMD_OPTICAL_FLOW_AVAILABLE = false;
#endif
			constexpr bool LAMINAR_OPTICAL_FLOW_AVAILABLE = MAGPIE_HAVE_LAMINAR_OPTICAL_FLOW != 0;
			const auto failure = MapFrameGuidanceInitFailure(
				method, error, NVIDIA_OPTICAL_FLOW_AVAILABLE, AMD_OPTICAL_FLOW_AVAILABLE,
				LAMINAR_OPTICAL_FLOW_AVAILABLE);
			_backendInitError = failure.error;
			_backendInitContext = failure.context;
			_backendInitContext += "\n" + backendDiagnostic.Details();
			_backendInitSystemError = backendDiagnostic.SystemError();
			for (const auto& [name, request] : _motionConsumers) {
				if (request.method == method) _backendInitContext += fmt::format(
					"\n{} / method={} / quality={}", name, static_cast<int>(request.method), request.quality);
			}
			return NULL;
		}
	}

	bool sameAdapterLuid = false;
	if (IDXGIAdapter4* backendAdapter = _backendResources.GetGraphicsAdapter(),
		*frontendAdapter = _frontendResources.GetGraphicsAdapter();
		backendAdapter && frontendAdapter) {
		DXGI_ADAPTER_DESC1 backendDesc{};
		DXGI_ADAPTER_DESC1 frontendDesc{};
		if (SUCCEEDED(backendAdapter->GetDesc1(&backendDesc)) &&
			SUCCEEDED(frontendAdapter->GetDesc1(&frontendDesc))) {
			sameAdapterLuid =
				backendDesc.AdapterLuid.LowPart == frontendDesc.AdapterLuid.LowPart &&
				backendDesc.AdapterLuid.HighPart == frontendDesc.AdapterLuid.HighPart;
		}
	}
	_hasSharedPublicationFences = false;
	_publishFenceHandle.reset();
	_consumeFenceHandle.reset();
	_backendConsumeFence = nullptr;
	_d3dFence = nullptr;
	if (sameAdapterLuid) {
		HRESULT sharedHr = d3dDevice->CreateFence(
			_fenceValue, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(_d3dFence.put()));
		if (SUCCEEDED(sharedHr)) {
			sharedHr = _d3dFence->CreateSharedHandle(
				nullptr, GENERIC_ALL, nullptr, _publishFenceHandle.put());
		}
		if (SUCCEEDED(sharedHr)) {
			sharedHr = d3dDevice->CreateFence(
				0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(_backendConsumeFence.put()));
		}
		if (SUCCEEDED(sharedHr)) {
			sharedHr = _backendConsumeFence->CreateSharedHandle(
				nullptr, GENERIC_ALL, nullptr, _consumeFenceHandle.put());
		}
		if (SUCCEEDED(sharedHr) && _publishFenceHandle && _consumeFenceHandle) {
			_hasSharedPublicationFences = true;
		} else {
			Logger::Get().ComWarn(
				"Create shared publication fences failed; falling back to non-shared fence / keyed mutex",
				FAILED(sharedHr) ? sharedHr : E_FAIL);
			_publishFenceHandle.reset();
			_consumeFenceHandle.reset();
			_backendConsumeFence = nullptr;
			_hasSharedPublicationFences = false;
		}
	}
	if (!_d3dFence) {
		const HRESULT hr = d3dDevice->CreateFence(
			_fenceValue, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&_d3dFence));
		if (FAILED(hr)) {
			// GH#979
			// 这个错误会在某些很旧的显卡上出现，似乎是驱动的 bug。文档中提到 ID3D11Device5::CreateFence
			// 和 ID3D12Device::CreateFence 等价，但支持 DX12 的显卡也有失败的可能，如 GH#1013
			Logger::Get().ComError("CreateFence 失败", hr);
			_backendInitError = ScalingError::CreateFenceFailed;
			_backendInitContext = "ID3D11Device5::CreateFence";
			_backendInitSystemError = static_cast<uint32_t>(hr);
			return NULL;
		}
	}

	if (!_fenceEvent.try_create(wil::EventOptions::None, nullptr)) {
		Logger::Get().Win32Error("CreateEvent 失败");
		return NULL;
	}

	HANDLE sharedHandle = _CreateSharedTexture(outputTexture);
	if (!sharedHandle) {
		Logger::Get().Error("_CreateSharedTexture 失败");
		return NULL;
	}
	if (IsStopping()) return NULL;

	// 最后启动捕获以尽可能推迟显示黄色边框 (Win10) 或禁用圆角 (Win11)
	if (!_frameSource->Start()) {
		Logger::Get().Error("启动捕获失败");
		_backendInitError = ScalingError::CaptureFailed;
		_backendInitContext = std::string(_frameSource->Name()) + " / " + _frameSource->CaptureErrorContext();
		_backendInitSystemError = static_cast<uint32_t>(_frameSource->CaptureErrorCode());
		return NULL;
	}

	return sharedHandle;
}

void Renderer::_FailColorPipeline(std::string effect, ScalingError error) noexcept {
	if (std::exchange(_colorPipelineFailed, true)) return;
	ScalingWindow::Dispatcher().TryEnqueue([session = _sessionLifetime, effect = std::move(effect), error]() {
		auto& window = ScalingWindow::Get();
		if (!session->IsCurrent(ScalingWindow::RunId()) || !window) return;
		if (auto report = window.Options().reportErrorDetails)
			report(window.SrcTracker().Handle(), error, effect, 0);
		else window.ShowError(error);
		window.Stop();
	});
}

FrameGuidanceConsumerViews Renderer::_ProcessedGuidance(FrameGuidanceExtent extent,
	MotionVectorRequest request) noexcept {
	if (!_processedFrame.redirected) {
		return _frameGuidanceService.GetConsumerViews(_processedFrame.frameId, extent, request);
	}
	auto result = _frameGuidanceService.AdaptConsumerViews(
		_processedFrame.guidance.produced, _processedFrame.guidance.zero, extent);
	if (request.method == OpticalFlowMethod::None) {
		result.produced = result.zero;
		result.motionAvailability = FrameGuidanceAvailability::Unavailable;
	}
	// Accepted input motion need not be the previous displayed target after a
	// hold or skipped output. Do not feed that mismatched pair into consumers.
	if (_lastPublishedProcessedFrameId && _processedFrame.frameId != _lastPublishedProcessedFrameId &&
		_processedFrame.previousFrameId != _lastPublishedProcessedFrameId) {
		result.zero.requiresHistoryReset = true;
		for (auto* channel : { &result.zero.depth, &result.zero.motion, &result.zero.confidence })
			channel->metadata.requiresHistoryReset = true;
		result.produced = result.zero;
		result.motionAvailability = FrameGuidanceAvailability::ResetOnly;
	}
	return result;
}

void Renderer::_BackendRender(
	ID3D11Texture2D* effectsOutput,
	FrameUpdateReason reason
) noexcept {
	const bool isNewCaptureFrame = reason == FrameUpdateReason::NewCapture;
	if (_colorPipelineFailed || (!isNewCaptureFrame &&
		(_capturedFrameId == 0 || !_frameSource->IsHdrFrameReady()))) return;
	const auto resourceGeneration = _frameSource->ResourceGeneration();
	if (isNewCaptureFrame && resourceGeneration != _nativeOutputResourceGeneration) {
		_nativeOutputResourceGeneration = resourceGeneration;
		_nativeOutputIdleClock.Reset();
		std::ranges::fill(_refreshedNativeOutputVersions, 0);
	}
	if (isNewCaptureFrame) _reflex.BeginCaptureRender();
	_activeResourceGeneration.store(_frameSource->ResourceGeneration(), std::memory_order_release);
	FrameTrace::Scope traceRender(FrameTrace::Event::BackendRender, isNewCaptureFrame);
	_stepTimer.PrepareForRender(isNewCaptureFrame);
	_effectsProfiler.OnFrame(_backendResources.GetD3DDevice(), _frameSource->CaptureSequence(),
		_frameSource->ResourceGeneration(), isNewCaptureFrame);
	if (isNewCaptureFrame) {
		const auto captureTime = std::chrono::steady_clock::now();
		const uint64_t sequence = _frameSource->CaptureSequence();
		const bool resetHistory = std::exchange(_sourceFocusHistoryResetPending, false) ||
			sequence != _captureSequence;
		if (_capturedFrameId && resetHistory) {
			if (_frameGuidanceService.IsInitialized()) {
				_frameGuidanceService.ResetHistory(FrameGuidanceResetReason::CaptureInterrupted);
			}
			_RequestSoftwareFrameGeneratorHistoryReset(true);
		}
		if (sequence != _captureSequence) {
			_captureEffectFrameCount = 0;
			_captureSequence = sequence;
			_activeCaptureSequence.store(sequence, std::memory_order_release);
			_activeResourceGeneration.store(
				_frameSource->ResourceGeneration(), std::memory_order_release);
			_captureCadence.RestartSequence();
			_followSourceGpuBurstEmaMs = 0.0;
			_nextBurstGpuPriorityCheck = {};
			_EnsureGpuPriority(true);
			_nativeOutputIdleClock.Reset();
			std::ranges::fill(_refreshedNativeOutputVersions, 0);
			_captureCadenceQueueWait = {};
			Logger::Get().Info(fmt::format(
				"Capture sequence accepted: sequence={} frameId={} timestamp100ns={} historyResetRequested={}",
				sequence, _capturedFrameId + 1, _frameSource->CaptureTimestamp100ns(),
				_capturedFrameId != 0));
		}
		++_captureEffectFrameCount;
		if (_captureEffectFrameCount % 120 == 0 && std::ranges::any_of(_nativeEffectBackends,
			[](const auto& backend) { return backend && backend->IsDlssNrProcessing(); })) {
			Logger::Get().Info(fmt::format(
				"DLSSNR frame identity: captureSequence={} contentFps={} renderUpdatesPerSecond={} renderUpdates={} successfulPresentCalls={} failedPresentCalls={}",
				_captureSequence, _stepTimer.FPS(), _stepTimer.RenderUpdatesPerSecond(), _stepTimer.FrameCount(),
				_successfulPresentCalls.load(std::memory_order_relaxed), _failedPresentCalls.load(std::memory_order_relaxed)));
		}
		const auto downstreamWait = std::exchange(_captureCadenceQueueWait,
			std::chrono::steady_clock::duration::zero());
		if (_captureCadence.Observe(captureTime, downstreamWait)) {
			// A delayed WGC notification is a delivery-time observation, not a
			// capture interruption. Resetting DLSSFG history here drops the first
			// generated frame after an otherwise valid static-window gap and causes
			// visible flashing. Actual interruptions already advance CaptureSequence
			// and reset temporal consumers in the branch above.
			Logger::Get().Info("Capture cadence gap observed; preserving temporal history until capture sequence changes");
		}
		if (_HasSoftwareFrameGenerator() && !_isFrayxelAdaptiveActive) _synchronousPresentInterval =
			_captureCadence.Interval(_SoftwareFrameMultiplier(), _baseFrameRateLimit);
		_lastCapturedFrameTime = captureTime;
		_nativeOutputIdleClock.Observe(_frameSource->CaptureTimestamp100ns(), captureTime);
		// A cancelled Reflex candidate may leave a gap. Keep NGX's
		// BackbufferFrameID, guidance and Reflex on the same monotonic base ID.
		_previousCapturedFrameId = _capturedFrameId;
		_capturedFrameId = std::max(_capturedFrameId + 1, _reflex.CaptureFrameId());
		_acceptedCaptureReflexFrameId = _reflex.CaptureFrameId();
		_vfxPreviousTimestamp100ns = _acceptedCaptureTimestamp100ns;
		_acceptedCaptureTimestamp100ns = _frameSource->CaptureTimestamp100ns();
		_acceptedCaptureQueued = _frameSource->CaptureQueued();
		_acceptedCaptureQueuedInterval100ns = _frameSource->CaptureQueuedInterval100ns();
		const uint64_t traceCandidate = FrameTrace::Frame();
		FrameTrace::SetFrame(_capturedFrameId);
		FrameTrace::Mark(FrameTrace::Event::CaptureLink, static_cast<int64_t>(traceCandidate), sequence);
		FrameTrace::Mark(FrameTrace::Event::CaptureAccepted, _frameSource->CaptureTimestamp100ns(), sequence);
		VRRPerformance::Record(VRRPerformance::Event::CaptureAccepted);
		const FrameGuidanceRequirements guidanceRequirements =
			CollectFrameGuidanceRequirements(
				_nativeEffectBackends, _dlssFrameGenerator.get(), _proxyMotionRequest);
		if (_frameGuidanceService.IsInitialized()) {
			FrameTrace::Scope traceGuidance(FrameTrace::Event::Guidance);
			_frameGuidanceService.BeginFrame(
			_capturedFrameId, _frameSource->GetPipelineTexture(), guidanceRequirements,
			_frameSource->CaptureSequence(), _frameSource->ResourceGeneration(),
				_acceptedCaptureTimestamp100ns,
			_frameSource->GetHdrFrameMetadata().color);
		}
	}
	if ((_dlssFrameGenerator || _frayxelFrameGenerator) && isNewCaptureFrame) {
		++_dlssFgCapturedFrameCount;
	}

	FrameTrace::SetFrame(_capturedFrameId);
	traceRender.FrameId(_capturedFrameId);
	if (ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() && isNewCaptureFrame && _capturedFrameId <= 2) {
		_LogHdrTextureStats(_frameSource->GetPipelineTexture(), "capture-canonical");
	}
	const HdrFrame captureReference = _MakePassThroughCaptureReference();
	if (isNewCaptureFrame) {
		_UpdateCaptureJitterRatio(_acceptedCaptureTimestamp100ns);
	}
	if (_passThroughDemand.load(std::memory_order_acquire)) {
		const bool resetPassThrough = _passThroughBackendDirty.exchange(false, std::memory_order_acq_rel);
		_passThroughFrames.UpdateBackend(captureReference, isNewCaptureFrame, resetPassThrough);
	}

	ID3D11DeviceContext4* d3dDC = _backendResources.GetD3DDC();
	d3dDC->ClearState();

	_effectsProfiler.OnBeginEffects(d3dDC);
	_SnapshotScreenshotInput();
	if (isNewCaptureFrame) {
		_UpdateHdrEffectBoundaryContexts();
	}

	uint64_t inputRevision = _capturedFrameId;
	uint64_t inputHistoryRevision = 0;
	_processedFrame = {};
	_processedFrame.frameId = _capturedFrameId;
	_processedFrame.previousFrameId = _previousCapturedFrameId;
	_processedFrame.captureIndex = _captureEffectFrameCount;
	_processedFrame.captureSequence = _frameSource->CaptureSequence();
	_processedFrame.resourceGeneration = _frameSource->ResourceGeneration();
	_processedFrame.timestamp100ns = _acceptedCaptureTimestamp100ns;
	_processedFrame.admissionTime100ns = std::chrono::duration_cast<
		std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(_lastCapturedFrameTime.time_since_epoch()).count();
	_processedFrame.reflexFrameId = _acceptedCaptureReflexFrameId;
	_processedFrame.newContent = isNewCaptureFrame;
	const auto& options = ScalingWindow::Get().Options();
	const double targetContentFrameRate = options.frameRefresh.contentMode == ContentFrameRateMode::Custom &&
		!options.IsBenchmarkMode() ? _baseFrameRateLimit : 0;
	const bool captureQueued = isNewCaptureFrame && _frameSource->CaptureQueued();
	const size_t preEnd = _nvidiaVfxFrameGenerator ? _vfxExecutionPlan.postStart : _effectDrawers.size();
	NvidiaVfxCudaFrame activeCudaFrame{};
	size_t activeCudaProducerIdx = SIZE_MAX;
	bool activeCudaNeedsExport = false;
	auto exportCudaProducer = [&](size_t prodIdx) noexcept -> bool {
		if (!_nativeEffectBackends[prodIdx]->ExportLastCudaOutput(_effectDrawers[prodIdx].GetOutputTexture()) ||
			!_effectDrawers[prodIdx].CompleteHdrOutput()) {
			Logger::Get().Error("Export deferred CUDA output to D3D11 failed");
			_FailColorPipeline(_activeEffectDescs[prodIdx]->name, ScalingError::EffectResourceFailed);
			return false;
		}
		if (prodIdx < _effectCudaOutputNeedsD3D11Export.size()) {
			_effectCudaOutputNeedsD3D11Export[prodIdx] = false;
		}
		return true;
	};
	auto flushPendingCudaOutput = [&](bool requireD3D11) noexcept -> bool {
		if (activeCudaProducerIdx == SIZE_MAX) return true;
		const size_t prodIdx = activeCudaProducerIdx;
		const bool mustExport = requireD3D11 || activeCudaNeedsExport;
		activeCudaProducerIdx = SIZE_MAX;
		activeCudaFrame = {};
		activeCudaNeedsExport = false;
		return mustExport ? exportCudaProducer(prodIdx) : true;
	};
	auto nextRealEffectAfter = [&](size_t idx) noexcept -> size_t {
		for (size_t j = idx + 1; j < preEnd; ++j) {
			if (ClassifyFrameGenerationEffect(_activeEffectDescs[j]->name) != FrameGenerationEffectKind::NvidiaVfx) {
				return j;
			}
		}
		return preEnd;
	};
	for (uint32_t i = 0; i < preEnd; ++i) {
		const EffectDrawer& effectDrawer = _effectDrawers[i];
		const EffectDesc& desc = *_activeEffectDescs[i];
		auto resourceKey = [](ID3D11Texture2D* texture) noexcept {
			D3D11_TEXTURE2D_DESC td{};
			texture->GetDesc(&td);
			return EffectFrameResource{ reinterpret_cast<uintptr_t>(texture),
				td.Width, td.Height, static_cast<uint32_t>(td.Format) };
		};
		ID3D11Texture2D* upstream = i == 0 ? _frameSource->GetPipelineTexture()
			: _effectDrawers[i - 1].GetExternalOutputTexture();
		auto& frameState = _effectFrameStates[i];
		const EffectFrameKey key{
			.frameId = _processedFrame.frameId,
			.inputRevision = inputRevision,
			.inputHistoryRevision = inputHistoryRevision,
			.parameterRevision = frameState.ParameterRevision(),
			.captureSequence = _processedFrame.captureSequence,
			.resourceGeneration = _processedFrame.resourceGeneration,
			.input = resourceKey(upstream),
			.output = resourceKey(effectDrawer.GetExternalOutputTexture())
		};
		const bool captureClock = UsesCaptureFrameClock(desc.name);
		const bool native = i < _nativeEffectBackends.size() && _nativeEffectBackends[i];
		const bool renderClock = !native && (desc.flags & EffectFlags::UseDynamic) && !captureClock;
		if (!frameState.NeedsDraw(key, renderClock) && !(native && _nativeEffectBackends[i]->HasReadyOutput())) {
			const bool isVfxFgMarker = _nvidiaVfxFrameGenerator &&
				ClassifyFrameGenerationEffect(desc.name) == FrameGenerationEffectKind::NvidiaVfx;
			if (!isVfxFgMarker && !flushPendingCudaOutput(false)) return;
			if (native) {
				NvidiaVfxCudaFrame reusedCuda{};
				if (_nativeEffectBackends[i]->TryGetLastCudaOutput(reusedCuda)) {
					activeCudaFrame = reusedCuda;
					activeCudaProducerIdx = i;
					activeCudaNeedsExport = i < _effectCudaOutputNeedsD3D11Export.size() &&
						_effectCudaOutputNeedsD3D11Export[i];
				}
			}
			FrameTrace::Mark(FrameTrace::Event::EffectReuse, i, inputRevision);
			VRRPerformance::Record(VRRPerformance::Event::EffectReuse);
			// Keep the profiler's pass slots aligned without executing image work.
			for (size_t p = 0; p < desc.passes.size(); ++p) _effectsProfiler.OnEndPass(d3dDC, false);
			inputRevision = frameState.OutputRevision();
			inputHistoryRevision = frameState.OutputHistoryRevision();
			if (i < _effectOutputFrames.size() && _effectOutputFrames[i].frameId) {
				_processedFrame = _effectOutputFrames[i];
				_processedFrame.newContent = false;
				FrameTrace::SetFrame(_processedFrame.frameId);
			}
			continue;
		}
		const bool historyReset = frameState.RequiresHistoryReset(key);
		bool drawSucceeded = false;
		uint64_t nativeContentVersion = 0, nativeHistoryVersion = 0;
		const auto publishVersion = wil::scope_exit([&] {
			frameState.Commit(key, drawSucceeded, nativeContentVersion, nativeHistoryVersion);
			inputRevision = frameState.OutputRevision();
			inputHistoryRevision = frameState.OutputHistoryRevision();
			if (drawSucceeded && i < _effectOutputFrames.size()) _effectOutputFrames[i] = _processedFrame;
		});
		FrameTrace::Mark(FrameTrace::Event::EffectExecute, i, historyReset);
		FrameTrace::Scope traceEffectWork(FrameTrace::Event::EffectWork, i, native);
		traceEffectWork.FrameId(_processedFrame.frameId);
		VRRPerformance::Record(VRRPerformance::Event::EffectExecute);
		if (captureClock && (historyReset || (desc.name != "OKLabImageAdjustment" && frameState.ParametersDiffer(key))) &&
			!effectDrawer.ResetCaptureHistory(desc)) {
			_FailColorPipeline(desc.name, ScalingError::EffectResourceFailed);
			return;
		}
		// Native SDKs may clear state. Select a clock and rebind for each drawn
		// shader. SMAA advances only on accepted capture events; other dynamic
		// shaders keep their animation clock and propagate every actual draw.
		if (!native && (desc.flags & EffectFlags::UseDynamic)) {
			if (!_UpdateDynamicConstants(captureClock ? uint32_t(_processedFrame.captureIndex) : _stepTimer.FrameCount())) {
				_FailColorPipeline(desc.name, ScalingError::EffectResourceFailed);
				return;
			}
			ID3D11Buffer* dynamic = _dynamicCB.get();
			d3dDC->CSSetConstantBuffers(1, 1, &dynamic);
		}
		if (ScalingWindow::Get().Options().hdrComponents.enabled ||
			ScalingWindow::Get().Options().IsHdrCompatibilityEnabled()) {
			// Rebind every boundary to the actual upstream canonical handoff for
			// this frame. Initialization-time pointers become stale after the
			// first capture and after any resize/rebuild.
			_effectDrawers[i].SetHdrInputSource(upstream);
		}
		const auto component = i < _runtimeEffectOptions.size()
			? ClassifyHdrComponent(_runtimeEffectOptions[i].name) : HdrComponentKind::None;
		if (component == HdrComponentKind::HdrToSdr || component == HdrComponentKind::SdrToHdr) {
			if (!flushPendingCudaOutput(true)) return;
			if (!effectDrawer.DrawHdrComponent(_effectsProfiler)) {
				_FailColorPipeline(_runtimeEffectOptions[i].name, ScalingError::EffectResourceFailed);
				return;
			}
			drawSucceeded = true;
			continue;
		}
		if (i < _nativeEffectBackends.size() && _nativeEffectBackends[i]) {
			const bool canConsumeCuda = activeCudaProducerIdx != SIZE_MAX &&
				_nativeEffectBackends[i]->SupportsNvidiaVfxCudaInput(effectDrawer.GetTexture(0));
			if (!canConsumeCuda && !flushPendingCudaOutput(true)) return;
			if (!canConsumeCuda && !effectDrawer.PrepareHdrInput()) {
				Logger::Get().Error("准备 native HDR 效果输入失败");
				_FailColorPipeline(desc.name, ScalingError::EffectResourceFailed);
				return;
			}
			D3D11_TEXTURE2D_DESC inputDesc{};
			effectDrawer.GetTexture(0)->GetDesc(&inputDesc);
			const FrameGuidanceConsumerViews guidance =
				_ProcessedGuidance(
					{ inputDesc.Width, inputDesc.Height },
					GetMotionVectorRequest(
						_nativeEffectBackends[i]->GetFrameGuidanceRequirements()));
			// Recomputed old colors have no new current-to-previous motion pair.
			// Diagnostics still display the captured pair. NR makes its residual-
			// only cache decision first, then binds Zero for SDK re-evaluation;
			// other temporal SDKs receive Zero immediately on this redraw.
			const bool diagnostic = desc.name.starts_with("Diagnostics\\");
			const bool nr = desc.name == "DLSSNR\\DLSSNR_AI_Filter";
			if (nr) {
				const GpuTelemetrySnapshot gpuSnap = _gpuTelemetry.Snapshot();
				const double gpuBusy = (gpuSnap.valid && gpuSnap.usagePercent)
					? static_cast<double>(*gpuSnap.usagePercent) : -1.0;
				_nativeEffectBackends[i]->SetRuntimeTelemetry(
					gpuBusy, _captureIntervalJitterRatio, _effectsProfiler.IsProfiling());
			}
			const NativeEffectDrawContext drawContext{
				.input = effectDrawer.GetTexture(0),
				.output = effectDrawer.GetOutputTexture(),
				.inputMetadata = effectDrawer.GetHdrBoundary().hdrEnabled
					? effectDrawer.GetHdrBoundary().inputFrame.metadata : HdrFrameMetadata{},
				.outputMetadata = effectDrawer.GetHdrBoundary().hdrEnabled
					? effectDrawer.GetHdrBoundary().inputFrame.metadata : HdrFrameMetadata{},
				.frameId = _processedFrame.frameId,
				.previousCaptureFrameId = _processedFrame.previousFrameId,
				.inputRevision = key.inputRevision,
				.inputHistoryRevision = key.inputHistoryRevision,
				.inputHistoryReset = historyReset,
				.isNewCaptureFrame = _processedFrame.newContent,
				.captureFrameIndex = _processedFrame.captureIndex,
				.captureAdmissionTime100ns = _processedFrame.admissionTime100ns,
				.captureReflexFrameId = _processedFrame.reflexFrameId,
				.targetContentFrameRate = targetContentFrameRate,
				.contentFrameRateLimit = _baseFrameRateLimit,
				.captureQueued = captureQueued && _processedFrame.newContent &&
					_processedFrame.frameId == _capturedFrameId,
				.guidanceGpuMs = _frameGuidanceService.LastGpuMilliseconds(),
				.guidanceGpuSample = _frameGuidanceService.LastGpuSample(),
				.guidanceTimingEnabled = _effectsProfiler.IsProfiling() || NativeBackendTiming::Enabled,
				.frameGuidance = !_processedFrame.newContent && !diagnostic && !nr ? guidance.zero : guidance.produced,
				.zeroFrameGuidance = guidance.zero
			};
			FrameTrace::Scope traceNative(FrameTrace::Event::NativeEffect, i);
			traceNative.FrameId(drawContext.frameId);
			const bool nrFailureAlreadyReported = nr && i < _dlssNrStatuses.size() && _dlssNrStatuses[i].Failed();
			const size_t nextIdx = nextRealEffectAfter(i);
			const bool nextNativeConsumesCuda = (nextIdx < preEnd) &&
				!_backendScreenshotRequest &&
				(nextIdx < _nativeEffectBackends.size() && _nativeEffectBackends[nextIdx]) &&
				_nativeEffectBackends[i]->CanProduceCudaOutput(drawContext.output) &&
				_nativeEffectBackends[nextIdx]->SupportsNvidiaVfxCudaInput(_effectDrawers[nextIdx].GetTexture(0));
			const bool vfgConsumesCuda = (nextIdx == preEnd) &&
				_nvidiaVfxFrameGenerator &&
				!_backendScreenshotRequest &&
				_vfxSourceTexture.get() == drawContext.output &&
				_nativeEffectBackends[i]->CanProduceCudaOutput(drawContext.output) &&
				_nvidiaVfxFrameGenerator->SupportsCudaInput(_vfxSourceTexture.get());
			const bool nextConsumesCuda = nextNativeConsumesCuda || vfgConsumesCuda;
			const size_t consumedCudaProducerIdx = canConsumeCuda ? activeCudaProducerIdx : SIZE_MAX;
			bool producedDeferredCuda = false;
			bool nativeDrawSucceeded = false;
			if (nextConsumesCuda) {
				nativeDrawSucceeded = _nativeEffectBackends[i]->DrawToCudaOutput(
					drawContext, canConsumeCuda ? &activeCudaFrame : nullptr);
				if (nativeDrawSucceeded) {
					NvidiaVfxCudaFrame produced{};
					if (_nativeEffectBackends[i]->TryGetLastCudaOutput(produced)) {
						activeCudaFrame = produced;
						activeCudaProducerIdx = i;
						activeCudaNeedsExport = true;
						producedDeferredCuda = true;
					}
				}
				if (!producedDeferredCuda) {
					activeCudaProducerIdx = SIZE_MAX;
					activeCudaFrame = {};
					activeCudaNeedsExport = false;
				}
			} else if (canConsumeCuda) {
				nativeDrawSucceeded = _nativeEffectBackends[i]->DrawNvidiaVfxCudaInput(drawContext, activeCudaFrame);
				activeCudaProducerIdx = SIZE_MAX;
				activeCudaFrame = {};
				activeCudaNeedsExport = false;
			} else {
				nativeDrawSucceeded = _nativeEffectBackends[i]->Draw(drawContext);
			}
			if (i < _effectCudaOutputNeedsD3D11Export.size()) {
				_effectCudaOutputNeedsD3D11Export[i] = producedDeferredCuda;
			}
			if (nativeDrawSucceeded) {
				nativeContentVersion = _nativeEffectBackends[i]->OutputContentVersion();
				if (nativeContentVersion) {
					const auto target = _nativeEffectBackends[i]->OutputDrawContext(drawContext);
					const auto& source = target.zeroFrameGuidance.motion.metadata;
					if (!target.frameId || target.frameId > drawContext.frameId ||
						!source.valid || source.frameId != target.frameId) {
						_FailColorPipeline(desc.name + "\nInvalid buffered output identity", ScalingError::EffectResourceFailed);
						return;
					}
					nativeHistoryVersion = target.inputHistoryRevision;
					_processedFrame.frameId = target.frameId;
					_processedFrame.previousFrameId = target.previousCaptureFrameId;
					_processedFrame.captureIndex = target.captureFrameIndex;
					_processedFrame.captureSequence = source.captureSequence;
					_processedFrame.resourceGeneration = source.resourceGeneration;
					_processedFrame.timestamp100ns = source.timestamp100ns;
					_processedFrame.admissionTime100ns = target.captureAdmissionTime100ns;
					_processedFrame.reflexFrameId = target.captureReflexFrameId;
					_processedFrame.guidance.produced = target.frameGuidance;
					_processedFrame.guidance.zero = target.zeroFrameGuidance;
					_processedFrame.newContent = target.isNewCaptureFrame;
					_processedFrame.redirected = true;
					FrameTrace::SetFrame(_processedFrame.frameId);
					FrameTrace::Mark(FrameTrace::Event::OutputTarget, i, static_cast<int64_t>(_capturedFrameId));
				}
			}
			if (nr) {
				const bool processing = nativeDrawSucceeded && _nativeEffectBackends[i]->IsDlssNrProcessing();
				const int count = DLSSNRPassCount([&](std::string_view name, float fallback) {
					const auto& values = _runtimeEffectOptions[i].parameters;
					const auto it = values.find(std::string(name));
					return it == values.end() ? fallback : it->second;
				});
				_SetDlssNrStatus(i, processing ? DlssNrState::Running :
					count > 1 || DLSSNRMode([&](std::string_view name, float fallback) {
						const auto& values = _runtimeEffectOptions[i].parameters;
						const auto it = values.find(std::string(name)); return it == values.end() ? fallback : it->second;
					}) != DLSSNRProcessingMode::EveryFrame ? DlssNrState::Stopped : DlssNrState::Skipped,
					processing ? DlssNrFailure{} : _nativeEffectBackends[i]->GetDlssNrFailure());
			}
			if (ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() && isNewCaptureFrame && _capturedFrameId <= 2) {
				_LogHdrTextureStats(drawContext.input, fmt::format("effect-{}-input", i));
				_LogHdrTextureStats(drawContext.output, fmt::format("effect-{}-backend-output", i));
			}
			if (!nativeDrawSucceeded && component == HdrComponentKind::RtxVideoHdr) {
				_FailColorPipeline(_runtimeEffectOptions[i].name, ScalingError::RtxHdrUnavailable);
				return;
			}
			if (!nativeDrawSucceeded && _runtimeEffectOptions[i].name == "DLSSNR\\DLSSNR_AI_Filter") {
				const int count = DLSSNRPassCount([&](std::string_view name, float fallback) {
					const auto& values = _runtimeEffectOptions[i].parameters;
					const auto it = values.find(std::string(name));
					return it == values.end() ? fallback : it->second;
				});
				const bool performance = DLSSNRMode([&](std::string_view name, float fallback) {
					const auto& values = _runtimeEffectOptions[i].parameters;
					const auto it = values.find(std::string(name)); return it == values.end() ? fallback : it->second;
				}) != DLSSNRProcessingMode::EveryFrame;
				if (count > 1 || performance) {
					_FailColorPipeline(_runtimeEffectOptions[i].name + "\nNR evaluation failed; processed output unavailable",
						ScalingError::DlssNrStopped);
					return;
				}
			}
			if (!nativeDrawSucceeded) {
				const HdrEffectBoundaryContext& boundary = effectDrawer.GetHdrBoundary();
				D3D11_TEXTURE2D_DESC outputDesc{};
				if (effectDrawer.GetOutputTexture()) {
					effectDrawer.GetOutputTexture()->GetDesc(&outputDesc);
				}
				if (!nrFailureAlreadyReported) Logger::Get().Error(fmt::format(
					"Native effect Draw failed: effect={} route={} profile={} "
					"inputFormat={} outputFormat={} fallback=marker-pass",
					_runtimeEffectOptions[i].name,
					boundary.SelectedRoute() ? boundary.SelectedRoute()->Id() : "(none)",
					ToString(boundary.plan.profile),
					static_cast<uint32_t>(inputDesc.Format),
					static_cast<uint32_t>(outputDesc.Format)));
				// A runtime SDK failure must not publish the cleared route output.
				// Execute the production marker pass through the same drawer so the
				// chain remains visible at the requested output size.
				if (consumedCudaProducerIdx != SIZE_MAX &&
					(!exportCudaProducer(consumedCudaProducerIdx) || !effectDrawer.PrepareHdrInput())) {
					_FailColorPipeline(desc.name, ScalingError::EffectResourceFailed);
					return;
				}
				if (!effectDrawer.Draw(_effectsProfiler)) {
					_FailColorPipeline(desc.name, ScalingError::EffectResourceFailed);
					return;
				}
			} else if (!producedDeferredCuda && !effectDrawer.CompleteHdrOutput()) {
				Logger::Get().Error("完成 native HDR 效果输出失败");
				_FailColorPipeline(desc.name, ScalingError::EffectResourceFailed);
				return;
			} else {
				drawSucceeded = true;
			}
			if (nativeDrawSucceeded) _effectsProfiler.OnEndPass(d3dDC);
		} else {
			const bool isVfxFgMarker = _nvidiaVfxFrameGenerator &&
				ClassifyFrameGenerationEffect(desc.name) == FrameGenerationEffectKind::NvidiaVfx;
			if (!isVfxFgMarker && !flushPendingCudaOutput(true)) return;
			drawSucceeded = effectDrawer.Draw(_effectsProfiler);
			if (!drawSucceeded) {
				_FailColorPipeline(desc.name, ScalingError::EffectResourceFailed);
				return;
			}
			if (ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() && isNewCaptureFrame && _capturedFrameId <= 2) {
				_LogHdrTextureStats(effectDrawer.GetTexture(0), fmt::format("effect-{}-adapter-input", i));
				_LogHdrTextureStats(effectDrawer.GetExternalOutputTexture(), fmt::format("effect-{}-canonical-output", i));
			}
		}
	}
	const bool newOutputContentCandidate = _processedFrame.newContent &&
		_processedFrame.frameId != _lastPublishedProcessedFrameId;
	const bool canHandoffCudaToVfx = _nvidiaVfxFrameGenerator &&
		activeCudaProducerIdx != SIZE_MAX &&
		!_backendScreenshotRequest &&
		!(_frameSyncCaptureAheadEnabled && _backendMayDeferFG && _IsFrameSyncPublicationPending()) &&
		_vfxSourceTexture.get() == _effectDrawers[activeCudaProducerIdx].GetOutputTexture();
	const bool handoffCudaToVfg = canHandoffCudaToVfx &&
		newOutputContentCandidate &&
		_nvidiaVfxFrameGenerator->SupportsCudaInput(_vfxSourceTexture.get());
	const size_t firstVfxPost = _vfxExecutionPlan.postStart;
	const bool handoffCudaToVfxPost = canHandoffCudaToVfx &&
		!newOutputContentCandidate &&
		firstVfxPost < _nativeEffectBackends.size() &&
		_nativeEffectBackends[firstVfxPost] &&
		_nativeEffectBackends[firstVfxPost]->SupportsNvidiaVfxCudaInput(_vfxSourceTexture.get());
	const bool handoffCuda = handoffCudaToVfg || handoffCudaToVfxPost;
	if (!handoffCuda && !flushPendingCudaOutput(false)) return;

	if (_nvidiaVfxFrameGenerator) {
		_vfxUpstreamHistoryRevision = inputHistoryRevision;
		for (size_t i = preEnd; i < _effectDrawers.size(); ++i)
			for (size_t p = 0; p < _activeEffectDescs[i]->passes.size(); ++p) _effectsProfiler.OnEndPass(d3dDC, false);
		effectsOutput = _vfxSourceTexture.get();
	}
	_effectsProfiler.OnEndEffects(d3dDC);
	// A ready enhancement or explicit edit changes pixels without creating a new
	// FG input. Ordinary minimum-FPS/dynamic refreshes retain the existing guard.
	_backendOutputHistoryRevision = inputHistoryRevision;
	const bool newOutputContent = _processedFrame.newContent &&
		_processedFrame.frameId != _lastPublishedProcessedFrameId;
	if (_processedFrame.frameId < _lastPublishedProcessedFrameId) {
		_FailColorPipeline("Buffered output target moved backwards", ScalingError::EffectResourceFailed);
		return;
	}
	if (!isNewCaptureFrame && !newOutputContent && (_HasSoftwareFrameGenerator() || _HasProxyFrameGenerator()) &&
		reason != FrameUpdateReason::QualityRefresh && reason != FrameUpdateReason::ParameterUpdate &&
		(!_HasProxyFrameGenerator() || _backendOutputHistoryRevision == _lastPublishedOutputHistoryRevision)) {
		d3dDC->Flush();
		return;
	}
	_backendOutputRedraw = !newOutputContent;
	_backendOutputUpdateReason = newOutputContent ? FrameUpdateReason::NewCapture :
		reason == FrameUpdateReason::NewCapture ? FrameUpdateReason::RenderRefresh : reason;

	if (ActiveFrameSyncBackend() == FrameSyncBackend::FrontEdge &&
		(_dlssFrameGenerator || _frayxelFrameGenerator) && newOutputContent &&
		_backendMayDeferFG && _synchronousFramePresentationEnabled.load(std::memory_order_acquire)) {
		_pendingFrameGenerationInput.copy_from(effectsOutput);
		_pendingFrameGenerationHasPhysicalCapture = isNewCaptureFrame;
		d3dDC->Flush();
		if (isNewCaptureFrame) _reflex.EndCaptureRender();
		return;
	}
	if (_StageFrameSyncOutput(effectsOutput, isNewCaptureFrame)) return;
	_CompleteBackendFrame(effectsOutput, isNewCaptureFrame, _captureSequence,
		handoffCuda ? &activeCudaFrame : nullptr);
}

bool Renderer::_StageFrameSyncOutput(ID3D11Texture2D* output, bool isNewCaptureFrame) noexcept {
	if (!_frameSyncCaptureAheadEnabled || !_backendMayDeferFG ||
		!_IsFrameSyncPublicationPending()) return false;
	assert(!_pendingFrameSyncOutput);
	// Retain this exact output, with the owner-held _processedFrame, color,
	// reference and history revision. The next loop blocks all further Draws.
	// Shared-slot keys and the publication fence still protect the current image.
	_pendingFrameSyncOutput.copy_from(output);
	_pendingFrameSyncHasPhysicalCapture = isNewCaptureFrame;
	_backendResources.GetD3DDC()->Flush();
	return true;
}

bool Renderer::_PublishPendingFrameSyncOutput() noexcept {
	if (!_pendingFrameSyncOutput || _IsFrameSyncPublicationPending()) return false;
	auto output = std::move(_pendingFrameSyncOutput);
	const bool isNewCaptureFrame = std::exchange(_pendingFrameSyncHasPhysicalCapture, false);
	_CompleteBackendFrame(output.get(), isNewCaptureFrame, _captureSequence);
	_backendContentInFlight.store(false, std::memory_order_release);
	return true;
}

void Renderer::_LogHdrTextureStats(ID3D11Texture2D* texture, std::string_view label) noexcept {
#ifndef MP_ENABLE_NATIVE_BACKEND_TIMING
	(void)texture;
	(void)label;
	return;
#else
	if (!texture) {
		Logger::Get().Warn(fmt::format("HDR texture stats: label={} texture=null", label));
		return;
	}
	D3D11_TEXTURE2D_DESC sourceDesc{};
	texture->GetDesc(&sourceDesc);
	if (sourceDesc.ArraySize != 1 || sourceDesc.MipLevels != 1) return;
	D3D11_TEXTURE2D_DESC staging = sourceDesc;
	staging.Usage = D3D11_USAGE_STAGING;
	staging.BindFlags = 0;
	staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	staging.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> readback;
	if (FAILED(_backendResources.GetD3DDevice()->CreateTexture2D(&staging, nullptr, readback.put()))) {
		Logger::Get().Warn(fmt::format("HDR texture stats: label={} staging-create-failed format={}", label, static_cast<uint32_t>(sourceDesc.Format)));
		return;
	}
	_backendResources.GetD3DDC()->CopyResource(readback.get(), texture);
	_backendResources.GetD3DDC()->Flush();
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(_backendResources.GetD3DDC()->Map(readback.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
		Logger::Get().Warn(fmt::format("HDR texture stats: label={} map-failed format={}", label, static_cast<uint32_t>(sourceDesc.Format)));
		return;
	}
	double sum[4]{}; float minimum[4]{ FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX };
	float maximum[4]{ -FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX }; uint64_t finite = 0, invalid = 0;
	for (UINT y = 0; y < sourceDesc.Height; ++y) {
		const auto* row = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
		for (UINT x = 0; x < sourceDesc.Width; ++x) {
			float values[4]{};
			if (sourceDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
				const auto* p = row + size_t(x) * 4; for (int c = 0; c < 4; ++c) values[c] = p[c] / 255.0f;
			} else if (sourceDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
				const auto* p = reinterpret_cast<const uint16_t*>(row) + size_t(x) * 4;
				for (int c = 0; c < 4; ++c) { const uint16_t h = p[c]; const uint32_t e = (h >> 10) & 31u; const uint32_t f = h & 1023u; const bool s = (h & 0x8000u) != 0; values[c] = e == 0 ? std::ldexp(float(f), -24) : e == 31 ? (f ? NAN : (s ? -INFINITY : INFINITY)) : std::ldexp(float(1024 + f), int(e) - 25) * (s ? -1.0f : 1.0f); }
			} else { continue; }
			for (int c = 0; c < 4; ++c) { if (std::isfinite(values[c])) { sum[c] += values[c]; minimum[c] = (std::min)(minimum[c], values[c]); maximum[c] = (std::max)(maximum[c], values[c]); ++finite; } else ++invalid; }
		}
	}
	_backendResources.GetD3DDC()->Unmap(readback.get(), 0);
	const double pixels = double(sourceDesc.Width) * double(sourceDesc.Height);
	Logger::Get().Info(fmt::format("HDR texture stats: label={} format={} size={}x{} finite={} invalid={} R=[{:.6g},{:.6g},{:.6g}] G=[{:.6g},{:.6g},{:.6g}] B=[{:.6g},{:.6g},{:.6g}] A=[{:.6g},{:.6g},{:.6g}]", label, static_cast<uint32_t>(sourceDesc.Format), sourceDesc.Width, sourceDesc.Height, finite, invalid, minimum[0], maximum[0], sum[0] / pixels, minimum[1], maximum[1], sum[1] / pixels, minimum[2], maximum[2], sum[2] / pixels, minimum[3], maximum[3], sum[3] / pixels));
#endif
}

void Renderer::_CompleteBackendFrame(
	ID3D11Texture2D* effectsOutput,
	bool isNewCaptureFrame,
	uint64_t captureSequence,
	const NvidiaVfxCudaFrame* vfxInputCuda
) noexcept {
	auto* d3dDC = _backendResources.GetD3DDC();
	// All normal capture/effect work has been submitted before asynchronous FG
	// can publish its first generated image on the frontend thread.
	// A same-capture output does not spend the already slept capture candidate.
	// The next source frame keeps that candidate and does not pay another Sleep.
	if (isNewCaptureFrame) _reflex.EndCaptureRender();
	const auto finishReflexCapture = wil::scope_exit([this, isNewCaptureFrame] {
		if (isNewCaptureFrame) _reflex.CompleteCapture();
	});
	const bool newOutputContent = _backendOutputUpdateReason == FrameUpdateReason::NewCapture;
	if (_processedFrame.redirected && newOutputContent && _lastPublishedProcessedFrameId &&
		_processedFrame.previousFrameId != _lastPublishedProcessedFrameId) {
		// DLSS/Frayxel FG reset history across redirected skips; VFG computes
		// its own internal flow and shot-change detection between sequential pairs.
		_RequestSoftwareFrameGeneratorHistoryReset(false);
	}
	if (_frameSyncEnabled) _baseFrameRateLimit = _FrameSyncFrameRate();
	if (_HasSoftwareFrameGenerator() && !_isFrayxelAdaptiveActive) _synchronousPresentInterval =
		_captureCadence.Interval(_SoftwareFrameMultiplier(), _baseFrameRateLimit);
	if (_nvidiaVfxFrameGenerator) {
		if (!newOutputContent) {
			// Re-run the existing post chain with a same-capture context, while
			// bypassing the generator and preserving all temporal input IDs.
			if (!_DrawNvidiaVfxPostEffects(effectsOutput, _SoftwareFrameMultiplier(),
				_SoftwareFrameMultiplier(), vfxInputCuda, false) && !_sessionLifetime->IsStopping())
				_FailColorPipeline("Nvidia VFX same-capture post-processing", ScalingError::EffectResourceFailed);
			_effectsProfiler.QueryTimings(d3dDC);
			return;
		}
		const auto pairStarted = std::chrono::steady_clock::now();
		NvidiaVfxFrameGenerator::PublishCuda cudaPublish;
		const size_t firstPost = _vfxExecutionPlan.postStart;
		if (firstPost < _nativeEffectBackends.size() && _nativeEffectBackends[firstPost] &&
			_nativeEffectBackends[firstPost]->SupportsNvidiaVfxCudaInput(_vfxSourceTexture.get())) {
			cudaPublish = [this](const NvidiaVfxCudaFrame& frame, uint32_t index, uint32_t multiplier) {
				return _DrawNvidiaVfxPostEffects(_vfxSourceTexture.get(), index, multiplier, &frame);
			};
		}
		const bool success = _nvidiaVfxFrameGenerator->Draw(effectsOutput,
			{_processedFrame.frameId, _processedFrame.captureSequence, _processedFrame.resourceGeneration, _vfxUpstreamHistoryRevision},
			newOutputContent, [this](ID3D11Texture2D* frame, uint32_t index, uint32_t multiplier) {
				return _DrawNvidiaVfxPostEffects(frame, index, multiplier);
			}, cudaPublish, vfxInputCuda);
		if (!success && !_sessionLifetime->IsStopping()) _FailColorPipeline("Nvidia VFX VFG post-processing", ScalingError::EffectResourceFailed);
		if (success && _effectsProfiler.IsProfiling()) {
			const float vfgMs = _nvidiaVfxFrameGenerator->LastGpuMilliseconds();
			if (vfgMs > 0.0f) {
				for (uint32_t i = 0; i < _activeEffectDescs.size(); ++i) {
					if (ClassifyFrameGenerationEffect(_activeEffectDescs[i]->name) == FrameGenerationEffectKind::NvidiaVfx) {
						_effectsProfiler.SetExternalEffectTiming(i, vfgMs, _nvidiaVfxFrameGenerator->LastGeneratedCount(), false);
						break;
					}
				}
			}
		}
		const double elapsed = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now() - pairStarted).count();
		if (isNewCaptureFrame) { _vfxPairTotalMs += elapsed; _vfxPairMaxMs = std::max(_vfxPairMaxMs, elapsed); }
		if (isNewCaptureFrame && ++_vfxPairSamples == 120) {
			Logger::Get().Info(fmt::format("Nvidia VFX VFG output budget: multiplier={} pairAvgMs={:.3f} pairMaxMs={:.3f} postOutputs={} postAvgMs={:.3f} intervalMs={:.3f} ringCapacity={}; pair includes SDK, post-processing and publication/backpressure",
				_SoftwareFrameMultiplier(), _vfxPairTotalMs / _vfxPairSamples, _vfxPairMaxMs, _vfxPostSamples,
				_vfxPostSamples ? _vfxPostTotalMs / _vfxPostSamples : 0., _synchronousPresentInterval.count() / 1000000., _sharedTextureSlotCount));
			_LogNvidiaVfxMeasurements();
			_vfxPairSamples = _vfxPostSamples = 0; _vfxPairTotalMs = _vfxPairMaxMs = _vfxPostTotalMs = 0;
		}
		_effectsProfiler.QueryTimings(d3dDC); return;
	}
	if (_dlssFrameGenerator && newOutputContent) {
		D3D11_TEXTURE2D_DESC sourceDesc{};
		_frameSource->GetPipelineTexture()->GetDesc(&sourceDesc);
		const FrameGuidanceConsumerViews guidance =
			_ProcessedGuidance(
				{ sourceDesc.Width, sourceDesc.Height },
				GetMotionVectorRequest(
					_dlssFrameGenerator->GetFrameGuidanceRequirements()));
		_dlssFgPresentationStopping = false;
		ID3D11Texture2D* dlssInput = effectsOutput;
		const bool normalizeDlssFgHdr = _dlssFgNormalizedInput && _dlssFgCanonicalGenerated &&
			_pipelineOutputMetadata.color.IsValid() &&
			std::isfinite(_pipelineOutputMetadata.color.sdrWhiteNits) &&
			_pipelineOutputMetadata.color.sdrWhiteNits > 0.0f &&
			std::abs(_pipelineOutputMetadata.color.sdrWhiteNits - 80.0f) > 1e-3f;
		if (normalizeDlssFgHdr) {
			// HdrSurfaceAdapter divides by (sdrWhiteNits / 80.0) while preserving signed scRGB; pass 1.0f to avoid double-scaling.
			if (!_hdrPresentationAdapter.ConvertHdrToBounded(
				effectsOutput, _dlssFgNormalizedInput.get(),
				HdrColorTransform::ForFrame(_pipelineOutputMetadata.color),
				1.0f)) {
				Logger::Get().Error("DLSSFG canonical-to-bounded input conversion failed");
				return;
			}
			dlssInput = _dlssFgNormalizedInput.get();
		}
		const bool generated = _dlssFrameGenerator->Draw(
			dlssInput,
			_processedFrame.frameId,
			guidance.produced,
			guidance.zero,
		[this, captureSequence, normalizeDlssFgHdr](ID3D11Texture2D* generatedFrame, uint64_t reflexPresentId) {
				ID3D11Texture2D* canonicalGenerated = generatedFrame;
				if (normalizeDlssFgHdr) {
					if (!_hdrPresentationAdapter.ConvertBoundedToHdr(
						generatedFrame, _dlssFgCanonicalGenerated.get(),
						HdrColorTransform::ForFrame(_pipelineOutputMetadata.color),
						1.0f)) {
						Logger::Get().Error("DLSSFG bounded-to-canonical output conversion failed");
						return false;
					}
					canonicalGenerated = _dlssFgCanonicalGenerated.get();
				}
				return _PublishBackendTexture(canonicalGenerated, true, true, captureSequence,
					_frameSource ? _frameSource->ResourceGeneration() : 0, reflexPresentId);
			}, _processedFrame.reflexFrameId);
		if (!generated && !_dlssFgPresentationStopping) {
			_HandleDLSSFrameGenerationFailure(effectsOutput);
		} else if (!generated) {
			Logger::Get().Info(
				"DLSSFG presentation interrupted by normal window shutdown");
		} else {
			_dlssFgConsecutiveFailures = 0;
			if (_effectsProfiler.IsProfiling()) {
				const float dlssFgMs = _dlssFrameGenerator->LastGpuMilliseconds();
				if (dlssFgMs > 0.0f) {
					for (uint32_t i = 0; i < _activeEffectDescs.size(); ++i) {
						if (ClassifyFrameGenerationEffect(_activeEffectDescs[i]->name) == FrameGenerationEffectKind::DLSS) {
							_effectsProfiler.SetExternalEffectTiming(i, dlssFgMs, _dlssFrameGenerator->LastGeneratedCount(), false);
							break;
						}
					}
				}
			}
		}
	}
	bool publishRealFrame = true;
	if (_frayxelFrameGenerator && newOutputContent) {
		_dlssFgPresentationStopping = false;
		const uint64_t timestampNs = _processedFrame.timestamp100ns > 0
			? static_cast<uint64_t>(_processedFrame.timestamp100ns) * 100ull
			: 0ull;
		const auto publishGenerated = [this, captureSequence](ID3D11Texture2D* generatedFrame) {
			return _PublishBackendTexture(generatedFrame, true, true, captureSequence,
				_frameSource ? _frameSource->ResourceGeneration() : 0, 0);
		};
		bool generated = false;
		if (_frayxelFrameGenerator->IsAdaptive()) {
			const auto now = std::chrono::steady_clock::now();
			double rawIntervalSec = 0.0;
			if (_processedFrame.timestamp100ns > 0 && _frayxelLastTimestamp100ns > 0 &&
				_processedFrame.timestamp100ns > _frayxelLastTimestamp100ns) {
				rawIntervalSec = static_cast<double>(
					_processedFrame.timestamp100ns - _frayxelLastTimestamp100ns) / 10'000'000.0;
			} else if (_frayxelLastFrameTime != std::chrono::steady_clock::time_point{}) {
				rawIntervalSec = std::chrono::duration<double>(
					std::max(now - _frayxelLastFrameTime, std::chrono::steady_clock::duration::zero())).count();
			}
			_frayxelLastTimestamp100ns = _processedFrame.timestamp100ns;
			_frayxelLastFrameTime = now;

			const bool sameAsAcceptedCapture = _processedFrame.frameId == _capturedFrameId;
			const double downstreamWaitSec = sameAsAcceptedCapture
				? std::chrono::duration<double>(_captureCadence.LastDownstreamWait()).count()
				: 0.0;
			const bool captureQueued = sameAsAcceptedCapture && _acceptedCaptureQueued;
			const double queuedSourceIntervalSec = (sameAsAcceptedCapture && _acceptedCaptureQueuedInterval100ns > 0)
				? (static_cast<double>(_acceptedCaptureQueuedInterval100ns) / 10'000'000.0)
				: 0.0;
			const double baseIntervalFloorSec = _baseFrameRateLimit > 0.0
				? (1.0 / _baseFrameRateLimit)
				: 0.0;
			const uint32_t pendingQueueDepth = _pendingDLSSFGFrontendFrames.load(std::memory_order_acquire);

			const double displayHz = _presentationRefreshRate.load(std::memory_order_acquire);
			const double targetFps = _frayxelFrameGenerator->Settings().ResolveAdaptiveTargetFps(displayHz);
			const bool allowTearing = _presenterAllowsTearing.load(std::memory_order_acquire);
			const AdaptivePhasePlan plan = _frayxelAdaptiveScheduler.PlanNextPair({
				.rawIntervalSec = rawIntervalSec,
				.targetFps = targetFps,
				.displayHz = displayHz,
				.allowTearingOrVrr = allowTearing,
				.forceReset = _frayxelFrameGenerator->IsWarmupRequired(),
				.pendingQueueDepth = pendingQueueDepth,
				.downstreamWaitSec = downstreamWaitSec,
				.captureQueued = captureQueued,
				.queuedSourceIntervalSec = queuedSourceIntervalSec,
				.baseIntervalFloorSec = baseIntervalFloorSec
			});
			_synchronousPresentInterval = plan.presentInterval;
			if (plan.resetHistory) {
				_frayxelFrameGenerator->RequestHistoryReset();
			}
			generated = _frayxelFrameGenerator->DrawPhases(
				effectsOutput,
				_processedFrame.frameId,
				timestampNs,
				std::span<const float>(plan.times.data(), plan.phaseCount),
				publishGenerated);
			const bool wasWarmup = generated && plan.phaseCount > 0u &&
				_frayxelFrameGenerator->LastGeneratedCount() == 0u;
			publishRealFrame = plan.emitRealCurrent || !generated || wasWarmup;
		} else {
			generated = _frayxelFrameGenerator->Draw(
				effectsOutput,
				_processedFrame.frameId,
				timestampNs,
				publishGenerated);
		}
		if (!generated && !_dlssFgPresentationStopping) {
			_HandleFrayxelFrameGenerationFailure(effectsOutput);
		} else if (!generated) {
			Logger::Get().Info(
				"FrayxelFG presentation interrupted by normal window shutdown");
		} else {
			_frayxelFgConsecutiveFailures = 0;
			if (_effectsProfiler.IsProfiling()) {
				const float frayxelMs = _frayxelFrameGenerator->LastGpuMilliseconds();
				if (frayxelMs > 0.0f) {
					for (uint32_t i = 0; i < _activeEffectDescs.size(); ++i) {
						if (ClassifyFrameGenerationEffect(_activeEffectDescs[i]->name) == FrameGenerationEffectKind::Frayxel) {
							_effectsProfiler.SetExternalEffectTiming(i, frayxelMs, _frayxelFrameGenerator->LastGeneratedCount(), false);
							break;
						}
					}
				}
			}
		}
	}

	if (_effectsProfiler.IsProfiling()) {
		const auto flowReqs = CollectFrameGuidanceRequirements(_nativeEffectBackends, _dlssFrameGenerator.get(), _proxyMotionRequest);
		const auto preferred = flowReqs.PreferredMotion();
		if (preferred.method == OpticalFlowMethod::None) {
			_effectsProfiler.SetOpticalFlowTiming(OpticalFlowMethod::None, 0.0f);
		} else if (_frameGuidanceService.IsInitialized() && _frameGuidanceService.LastGpuSample() > 0) {
			_effectsProfiler.SetOpticalFlowTiming(preferred.method, static_cast<float>(_frameGuidanceService.LastGpuMilliseconds()));
		} else {
			_effectsProfiler.SetOpticalFlowTiming(preferred.method, 0.0f);
		}
	}

	if (!publishRealFrame) {
		_lastPublishedProcessedFrameId = _processedFrame.frameId;
		_lastPublishedProcessedTimestamp100ns = _processedFrame.timestamp100ns;
		_lastPublishedOutputHistoryRevision = _backendOutputHistoryRevision;
		for (const auto& backend : _nativeEffectBackends) if (backend) backend->ServiceAfterOutput();
		_effectsProfiler.QueryTimings(d3dDC);
		return;
	}

	const bool synchronous = _HasSoftwareFrameGenerator() &&
		_synchronousFramePresentationEnabled.load(std::memory_order_acquire);
	if (!_PublishBackendTexture(effectsOutput, synchronous, false, captureSequence,
		_frameSource ? _frameSource->ResourceGeneration() : 0,
		newOutputContent ? _reflex.NextPresentIdForFrame(_processedFrame.reflexFrameId) : 0)) {
		return;
	}

	_lastPublishedOutputHistoryRevision = _backendOutputHistoryRevision;
	// 查询效果的渲染时间
	_effectsProfiler.QueryTimings(d3dDC);
}

bool Renderer::_PublishBackendTexture(
	ID3D11Texture2D* texture,
	bool synchronous,
	bool generatedFrame,
	uint64_t captureSequence,
	uint64_t resourceGeneration,
	uint64_t reflexPresentId
) noexcept {
	const uint64_t currentGeneration = _frameSource ? _frameSource->ResourceGeneration() :
		_sharedTextureGeneration.load(std::memory_order_acquire);
	if (captureSequence != 0 && captureSequence != _captureSequence) {
		Logger::Get().Warn(fmt::format(
			"Dropping stale {} frame: generation={} currentGeneration={}",
			generatedFrame ? "generated" : "real", captureSequence, _captureSequence));
		// The SDK submission itself completed; treat the stale publication as
		// consumed so a recovery does not disable an otherwise healthy FG path.
		return true;
	}
	if (resourceGeneration != 0 && resourceGeneration != currentGeneration) {
		Logger::Get().Warn(fmt::format(
			"Dropping stale {} frame: resourceGeneration={} currentResourceGeneration={}",
			generatedFrame ? "generated" : "real", resourceGeneration, currentGeneration));
		return true;
	}
	if (!texture) {
		Logger::Get().Error("Dropping frame publication with null texture");
		return false;
	}
	ID3D11DeviceContext4* d3dDC = _backendResources.GetD3DDC();
	ID3D11Texture2D* publicationTexture = texture;
	HdrFrameMetadata publicationMetadata = (ScalingWindow::Get().Options().hdrComponents.enabled || _nvidiaVfxFrameGenerator)
		? _pipelineOutputMetadata : HdrFrameMetadata{};
	if (ScalingWindow::Get().Options().IsHdrCompatibilityEnabled()) {
		publicationMetadata = _pipelineOutputMetadata;
		publicationMetadata.stage = generatedFrame
			? HdrFrameStage::GeneratedOutput : HdrFrameStage::CanonicalOutput;
		D3D11_TEXTURE2D_DESC textureDesc{};
		texture->GetDesc(&textureDesc);
		if (textureDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
			Logger::Get().Error("HDR 发布收到非 canonical FP16 纹理");
			return false;
		}
		if (_isXeSSFrameGenerationActive) {
			if (!_hdrPresentationTexture ||
				!_hdrPresentationAdapter.ConvertCanonicalToHdr10(
					texture, _hdrPresentationTexture.get(),
					HdrColorTransform::ForFrame(_pipelineOutputMetadata.color))) {
				Logger::Get().Error("XeSSFG canonical-to-HDR10 conversion failed");
				return false;
			}
			publicationTexture = _hdrPresentationTexture.get();
			publicationMetadata.stage = HdrFrameStage::PublishedOutput;
			publicationMetadata.color.transfer = HdrTransferFunction::PQ;
			publicationMetadata.color.primaries = HdrColorPrimaries::Rec2020;
			publicationMetadata.color.range = HdrColorRange::Full;
			publicationMetadata.color.dxgiColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
			publicationMetadata.sourceFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
		}
	}
	// Frame identity belongs to every published image, including SDR. Keeping
	// it inside the HDR branch erased SDR frame IDs and classified interpolation
	// as real when the frontend consumed this metadata.
	publicationMetadata.frameId = _processedFrame.frameId;
	publicationMetadata.previousFrameId = _processedFrame.previousFrameId;
	publicationMetadata.captureSequence = _processedFrame.captureSequence;
	publicationMetadata.resourceGeneration = _processedFrame.resourceGeneration;
	publicationMetadata.timestamp100ns = _processedFrame.timestamp100ns;
	// Use the already recorded acceptance time, not the publication/Present
	// time. Copy it with this frame across the shared slot, preserving native
	// capture timestamps and every existing DLSS/XeSS timing decision.
	publicationMetadata.captureAdmissionTime100ns = _isFSR3FrameGenerationActive && !generatedFrame ?
		_processedFrame.admissionTime100ns : 0;
	publicationMetadata.generated = generatedFrame;
	publicationMetadata.updateReason = generatedFrame ? FrameUpdateReason::GeneratedFrame : _backendOutputUpdateReason;
	publicationMetadata.outputHistoryRevision = _backendOutputHistoryRevision;
	publicationMetadata.contentRedraw = _HasProxyFrameGenerator() && _backendOutputRedraw;
	if (_nvidiaVfxFrameGenerator) {
		publicationMetadata.stage = generatedFrame ? HdrFrameStage::GeneratedOutput : HdrFrameStage::PublishedOutput;
		publicationMetadata.parameterRevision = _vfxParameterRevision;
		publicationMetadata.previousFrameId = _lastPublishedProcessedFrameId;
		publicationMetadata.frameIndex = _vfxOutputIndex;
		publicationMetadata.frameMultiplier = _vfxOutputMultiplier;
		if (generatedFrame && _lastPublishedProcessedTimestamp100ns > 0 && publicationMetadata.timestamp100ns > _lastPublishedProcessedTimestamp100ns)
			publicationMetadata.timestamp100ns = _lastPublishedProcessedTimestamp100ns +
				(publicationMetadata.timestamp100ns - _lastPublishedProcessedTimestamp100ns) * _vfxOutputIndex / _vfxOutputMultiplier;
	}
	const bool queuedPresentation = synchronous &&
		_synchronousFramePresentationEnabled.load(std::memory_order_acquire);
	uint32_t sharedTextureSlot =
		_nextBackendSharedTextureSlot % _sharedTextureSlotCount;
	if (_UsesNonFgDoubleBuffer()) {
		const uint32_t pinned = _frontendPinnedSlot.load(std::memory_order_acquire);
		if (pinned < _sharedTextureSlotCount && sharedTextureSlot == pinned) {
			sharedTextureSlot = (pinned + 1) % _sharedTextureSlotCount;
		}
	}
	if (ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() &&
		_capturedFrameId <= 2) {
		_LogHdrTextureStats(publicationTexture, fmt::format(
			"publication-source-slot-{}", sharedTextureSlot));
	}
	bool slotReserved = false;
	if (queuedPresentation) {
		const auto ringWaitStart = std::chrono::steady_clock::now();
		while (true) {
			const DWORD waitResult = WaitForSingleObject(
				_sharedTextureAvailableEvents[sharedTextureSlot].get(), 50);
			if (waitResult == WAIT_OBJECT_0) {
				slotReserved = true;
				break;
			}
			if (waitResult != WAIT_TIMEOUT ||
				!_synchronousFramePresentationEnabled.load(std::memory_order_acquire)) {
				_dlssFgPresentationStopping =
					!_synchronousFramePresentationEnabled.load(std::memory_order_acquire);
				return false;
			}
		}
		const auto ringWait = std::chrono::steady_clock::now() - ringWaitStart;
		_captureCadenceQueueWait += ringWait;
		const uint64_t ringWaitNs = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(ringWait).count();
		_dlssFgRingWaitNanoseconds.fetch_add(ringWaitNs, std::memory_order_relaxed);
		if constexpr (NativeBackendTiming::Enabled)
			_vfxRingWaitNanoseconds.fetch_add(ringWaitNs, std::memory_order_relaxed);
		_dlssFgRingWaitSamples.fetch_add(1, std::memory_order_relaxed);
	}
	auto releaseReservedSlot = [&]() noexcept {
		if (slotReserved && _sharedTextureAvailableEvents[sharedTextureSlot]) {
			SetEvent(_sharedTextureAvailableEvents[sharedTextureSlot].get());
			slotReserved = false;
		}
	};

	ID3D11Texture2D* xessMotion = nullptr;
	FrameGuidanceFrameId xessMotionFrameId = _processedFrame.frameId;
	bool xessMotionValid = false;
	bool xessMotionReset = true;
	FrameGuidanceAvailability motionAvailability = FrameGuidanceAvailability::Unavailable;
	if (!generatedFrame && _proxyMotionRequest.method != OpticalFlowMethod::None) {
		D3D11_TEXTURE2D_DESC motionTargetDesc{};
		if (_isFSR3FrameGenerationActive && _backendSharedMotionTextures[sharedTextureSlot]) {
			_backendSharedMotionTextures[sharedTextureSlot]->GetDesc(&motionTargetDesc);
		} else {
			texture->GetDesc(&motionTargetDesc);
		}
		const FrameGuidanceExtent extent{ motionTargetDesc.Width, motionTargetDesc.Height };
		const FrameGuidanceConsumerViews guidance =
			_ProcessedGuidance(extent, _proxyMotionRequest);
		motionAvailability = guidance.motionAvailability;
		if (guidance.produced.IsValidFor(_processedFrame.frameId, extent) &&
			!guidance.produced.motion.metadata.isZero) {
			xessMotion = guidance.produced.motion.texture;
			xessMotionReset = guidance.produced.requiresHistoryReset;
			const FrameGuidanceSyncPoint sync = guidance.produced.motion.metadata.sync;
			if (sync.fence && sync.value && FAILED(d3dDC->Wait(sync.fence, sync.value))) {
				Logger::Get().Warn("Proxy FG motion synchronization failed");
				motionAvailability = FrameGuidanceAvailability::SynchronizationFailed;
				xessMotion = nullptr;
				xessMotionReset = true;
			}
			xessMotionValid = xessMotion != nullptr;
		}
	}

	if (_passThroughDemand.load(std::memory_order_acquire) &&
		_capturedFrameId != 0 && _frameSource && !_frameSource->IsCaptureInterrupted() &&
		_frameSource->IsHdrFrameReady() &&
		_passThroughBackendDirty.exchange(false, std::memory_order_acq_rel)) {
		_passThroughFrames.UpdateBackend(_MakePassThroughCaptureReference(), false, true);
	}

	HRESULT hr = S_OK;
	FrameTrace::Scope tracePublication(FrameTrace::Event::Publication, generatedFrame, sharedTextureSlot);
	FrameTrace::Scope traceTransaction(FrameTrace::Event::PublicationTransaction);
	tracePublication.FrameId(publicationMetadata.frameId);
	traceTransaction.FrameId(publicationMetadata.frameId);
	const auto transactionStart = std::chrono::steady_clock::now();
	{
		// One CPU transaction and one matching GPU key for color + motion;
		// PassThrough uses its own independent key only when comparison is demanded.
		std::lock_guard accessLock(_sharedTextureAccessMutexes[sharedTextureSlot]);
		const uint64_t currentKey =
			_sharedTextureMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
		const uint64_t key = currentKey + 1;
		if (_sharedSlotsUseFenceSync) {
			const uint64_t requiredConsume =
				_slotConsumeFenceValues[sharedTextureSlot].load(std::memory_order_acquire);
			if (requiredConsume > 0 && _backendConsumeFence) {
				hr = d3dDC->Wait(_backendConsumeFence.get(), requiredConsume);
			}
			if (SUCCEEDED(hr)) {
				const int publicationGpuTicket = _nvidiaVfxFrameGenerator ?
					_vfxPublicationGpuTimings.Begin(_backendResources.GetD3DDevice(), d3dDC) : -1;
				auto publicationGpuTiming = wil::scope_exit([&] { _vfxPublicationGpuTimings.End(d3dDC, publicationGpuTicket); });
				HdrFrameMetadata frameMetadata = publicationMetadata;
				frameMetadata.frameId = _processedFrame.frameId;
				frameMetadata.captureSequence = _processedFrame.captureSequence;
				frameMetadata.resourceGeneration = _processedFrame.resourceGeneration;
				frameMetadata.timestamp100ns = publicationMetadata.timestamp100ns;
				frameMetadata.generated = generatedFrame;
				frameMetadata.stage = generatedFrame ? HdrFrameStage::GeneratedOutput : HdrFrameStage::PublishedOutput;
				frameMetadata.valid = true;
				_sharedFrameMetadata[sharedTextureSlot] = frameMetadata;
				d3dDC->CopyResource(_backendSharedTextures[sharedTextureSlot].get(), publicationTexture);
				if (ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() &&
					_capturedFrameId <= 2) {
					_LogHdrTextureStats(_backendSharedTextures[sharedTextureSlot].get(),
						fmt::format("publication-shared-slot-{}", sharedTextureSlot));
				}
				if (_passThroughDemand.load(std::memory_order_acquire) &&
					!_passThroughBackendDirty.load(std::memory_order_acquire)) {
					if (IDXGIKeyedMutex* ptMutex = _passThroughFrames.BackendMutex(sharedTextureSlot)) {
						const uint64_t ptKey = _passThroughMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
						const HRESULT ptHr = AcquirePassThroughMutex(ptMutex, ptKey, 250);
						if (ptHr == S_OK) {
							if (!_passThroughFrames.SelectBackendFrame(_processedFrame.frameId, _lastPublishedProcessedFrameId) &&
								_passThroughRefreshPending.load(std::memory_order_acquire)) {
								_passThroughFrames.SelectBackendFrame(_capturedFrameId, _capturedFrameId);
							}
							const bool ptPublished = _passThroughFrames.Publish(sharedTextureSlot, generatedFrame);
							const uint64_t releaseKey = ptPublished ? (ptKey + 1) : ptKey;
							const HRESULT releaseHr = ptMutex->ReleaseSync(releaseKey);
							if (SUCCEEDED(releaseHr)) {
								if (ptPublished) {
									_passThroughMutexKeys[sharedTextureSlot].store(ptKey + 1, std::memory_order_release);
									_passThroughWakePending.store(false, std::memory_order_release);
								}
							} else if (_passThroughFrames.DisableSharing()) {
								const auto& window = ScalingWindow::Get();
								if (const auto& report = window.Options().reportErrorDetails) {
									report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
										"Release backend reference / continuing effects", static_cast<uint32_t>(releaseHr));
								}
							}
						} else if (_passThroughFrames.DisableSharing()) {
							const auto& window = ScalingWindow::Get();
							if (const auto& report = window.Options().reportErrorDetails) {
								report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
									"Acquire backend reference / continuing effects", static_cast<uint32_t>(ptHr));
							}
						}
					}
				}
				_sharedMotionAvailability[sharedTextureSlot] = motionAvailability;
				_sharedMotionFrameIds[sharedTextureSlot].store(xessMotionFrameId, std::memory_order_release);
				_sharedMotionValid[sharedTextureSlot].store(xessMotionValid, std::memory_order_release);
				_sharedMotionReset[sharedTextureSlot].store(xessMotionReset || !xessMotionValid,
					std::memory_order_release);
				_sharedTextureCaptureSequences[sharedTextureSlot].store(
					captureSequence, std::memory_order_release);
				_sharedTextureFrameIds[sharedTextureSlot].store(
					publicationMetadata.frameId, std::memory_order_release);
				_sharedTextureResourceGenerations[sharedTextureSlot].store(
					publicationMetadata.resourceGeneration, std::memory_order_release);
				_sharedTextureTimestamps[sharedTextureSlot].store(
					publicationMetadata.timestamp100ns, std::memory_order_release);
				_sharedFrameMetadata[sharedTextureSlot] = publicationMetadata;
				_sharedTextureUpdateReasons[sharedTextureSlot].store(publicationMetadata.updateReason, std::memory_order_release);
				_sharedReflexIds[sharedTextureSlot] = IsContentUpdate(publicationMetadata.updateReason) ?
					std::pair{ _processedFrame.reflexFrameId, reflexPresentId } : std::pair<uint64_t, uint64_t>{};
				const uint64_t signaledFence = ++_fenceValue;
				hr = d3dDC->Signal(_d3dFence.get(), signaledFence);
				if (SUCCEEDED(hr)) {
					d3dDC->Flush();
					_sharedTexturePublishFences[sharedTextureSlot].store(signaledFence, std::memory_order_release);
					_sharedTextureMutexKeys[sharedTextureSlot].store(key, std::memory_order_release);
					++_nextBackendSharedTextureSlot;
				}
			}
		} else {
			std::array<IDXGIKeyedMutex*, 2> mutexes{
				_backendSharedTextureMutexes[sharedTextureSlot].get(),
				_backendSharedMotionTextureMutexes[sharedTextureSlot].get() };
			size_t failedIndex = mutexes.size();
			const auto mutexWaitStarted = NativeBackendTiming::Now();
			hr = AcquirePresentationTextures(mutexes, currentKey, 250, &failedIndex);
			if constexpr (NativeBackendTiming::Enabled) if (_nvidiaVfxFrameGenerator)
				_vfxMutexWaitCpuMs += NativeBackendTiming::ElapsedMilliseconds(mutexWaitStarted);
			if (SUCCEEDED(hr)) {
				const int publicationGpuTicket = _nvidiaVfxFrameGenerator ?
					_vfxPublicationGpuTimings.Begin(_backendResources.GetD3DDevice(), d3dDC) : -1;
				auto publicationGpuTiming = wil::scope_exit([&] { _vfxPublicationGpuTimings.End(d3dDC, publicationGpuTicket); });
				HdrFrameMetadata frameMetadata = publicationMetadata;
				frameMetadata.frameId = _processedFrame.frameId;
				frameMetadata.captureSequence = _processedFrame.captureSequence;
				frameMetadata.resourceGeneration = _processedFrame.resourceGeneration;
				frameMetadata.timestamp100ns = publicationMetadata.timestamp100ns;
				frameMetadata.generated = generatedFrame;
				frameMetadata.stage = generatedFrame ? HdrFrameStage::GeneratedOutput : HdrFrameStage::PublishedOutput;
				frameMetadata.valid = true;
				_sharedFrameMetadata[sharedTextureSlot] = frameMetadata;
				d3dDC->CopyResource(_backendSharedTextures[sharedTextureSlot].get(), publicationTexture);
				if (ScalingWindow::Get().Options().IsHdrCompatibilityEnabled() &&
					_capturedFrameId <= 2) {
					_LogHdrTextureStats(_backendSharedTextures[sharedTextureSlot].get(),
						fmt::format("publication-shared-slot-{}", sharedTextureSlot));
				}
				if (_passThroughDemand.load(std::memory_order_acquire) &&
					!_passThroughBackendDirty.load(std::memory_order_acquire)) {
					if (IDXGIKeyedMutex* ptMutex = _passThroughFrames.BackendMutex(sharedTextureSlot)) {
						const uint64_t ptKey = _passThroughMutexKeys[sharedTextureSlot].load(std::memory_order_acquire);
						const HRESULT ptHr = AcquirePassThroughMutex(ptMutex, ptKey, 250);
						if (ptHr == S_OK) {
							if (!_passThroughFrames.SelectBackendFrame(_processedFrame.frameId, _lastPublishedProcessedFrameId) &&
								_passThroughRefreshPending.load(std::memory_order_acquire)) {
								_passThroughFrames.SelectBackendFrame(_capturedFrameId, _capturedFrameId);
							}
							const bool ptPublished = _passThroughFrames.Publish(sharedTextureSlot, generatedFrame);
							const uint64_t releaseKey = ptPublished ? (ptKey + 1) : ptKey;
							const HRESULT releaseHr = ptMutex->ReleaseSync(releaseKey);
							if (SUCCEEDED(releaseHr)) {
								if (ptPublished) {
									_passThroughMutexKeys[sharedTextureSlot].store(ptKey + 1, std::memory_order_release);
									_passThroughWakePending.store(false, std::memory_order_release);
								}
							} else if (_passThroughFrames.DisableSharing()) {
								const auto& window = ScalingWindow::Get();
								if (const auto& report = window.Options().reportErrorDetails) {
									report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
										"Release backend reference / continuing effects", static_cast<uint32_t>(releaseHr));
								}
							}
						} else if (_passThroughFrames.DisableSharing()) {
							const auto& window = ScalingWindow::Get();
							if (const auto& report = window.Options().reportErrorDetails) {
								report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
									"Acquire backend reference / continuing effects", static_cast<uint32_t>(ptHr));
							}
						}
					}
				}
				if (mutexes[1] && xessMotionValid) {
					d3dDC->CopyResource(_backendSharedMotionTextures[sharedTextureSlot].get(), xessMotion);
				}
				_sharedMotionAvailability[sharedTextureSlot] = motionAvailability;
				_sharedMotionFrameIds[sharedTextureSlot].store(xessMotionFrameId, std::memory_order_release);
				_sharedMotionValid[sharedTextureSlot].store(xessMotionValid, std::memory_order_release);
				_sharedMotionReset[sharedTextureSlot].store(xessMotionReset || !xessMotionValid,
					std::memory_order_release);
				_sharedTextureCaptureSequences[sharedTextureSlot].store(
					captureSequence, std::memory_order_release);
				_sharedTextureFrameIds[sharedTextureSlot].store(
					publicationMetadata.frameId, std::memory_order_release);
				_sharedTextureResourceGenerations[sharedTextureSlot].store(
					publicationMetadata.resourceGeneration, std::memory_order_release);
				_sharedTextureTimestamps[sharedTextureSlot].store(
					publicationMetadata.timestamp100ns, std::memory_order_release);
				_sharedFrameMetadata[sharedTextureSlot] = publicationMetadata;
				_sharedTextureUpdateReasons[sharedTextureSlot].store(publicationMetadata.updateReason, std::memory_order_release);
				_sharedReflexIds[sharedTextureSlot] = IsContentUpdate(publicationMetadata.updateReason) ?
					std::pair{ _processedFrame.reflexFrameId, reflexPresentId } : std::pair<uint64_t, uint64_t>{};
				hr = ReleasePresentationTextures(mutexes, key);
				if (SUCCEEDED(hr)) {
					_sharedTextureMutexKeys[sharedTextureSlot].store(key, std::memory_order_release);
					++_nextBackendSharedTextureSlot;
					const uint64_t signaledFence = _fenceValue + 1;
					const HRESULT sigHr = d3dDC->Signal(_d3dFence.get(), signaledFence);
					if (SUCCEEDED(sigHr)) {
						_fenceValue = signaledFence;
						d3dDC->Flush();
						_sharedTexturePublishFences[sharedTextureSlot].store(signaledFence, std::memory_order_release);
					} else {
						_sharedTexturePublishFences[sharedTextureSlot].store(0, std::memory_order_release);
						Logger::Get().ComWarn("Signal publication fence failed", sigHr);
					}
				}
			}
		}
	}
	if (FAILED(hr)) {
		releaseReservedSlot();
		Logger::Get().ComError("Shared presentation slot transaction failed", hr);
		return false;
	}

	traceTransaction.End();
	FrameTrace::Scope traceFence(FrameTrace::Event::PublicationFence);
	traceFence.FrameId(publicationMetadata.frameId);
	const auto transactionEnd = std::chrono::steady_clock::now();
	// Audited GPU-ordered paths rely on D3D11/CUDA stream ordering and the
	// shared-fence/keyed-mutex/ring-slot transaction above rather than blocking CPU per copy.
	const bool waitForCopy = !_publicationUsesGpuOrdering;
	traceFence.Data(_fenceValue, generatedFrame);
	const HRESULT registration = waitForCopy ? _d3dFence->SetEventOnCompletion(_fenceValue, _fenceEvent.get()) : S_OK;
	if (waitForCopy && !_WaitForPublicationFence(_fenceValue, registration, "Wait for shared presentation copy")) {
		releaseReservedSlot();
		return false;
	}
	traceFence.End();
	const double transactionMs = std::chrono::duration<double, std::milli>(
		transactionEnd - transactionStart).count();
	const double fenceMs = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - transactionEnd).count();
	if (IsContentUpdate(publicationMetadata.updateReason)) {
		if (!waitForCopy) {
			_prev2PublishedContentFence = _prevPublishedContentFence;
			_prev2PublishedContentSubmitTime = _prevPublishedContentSubmitTime;
			_prevPublishedContentFence = _lastPublishedContentFence;
			_prevPublishedContentSubmitTime = _lastPublishedContentSubmitTime;
			_lastPublishedContentFence = _fenceValue;
			_lastPublishedContentSubmitTime = transactionEnd;
		} else {
			_lastFollowSourceGpuBurstMs = fenceMs;
			_lastPublishedContentFence = 0;
			_prevPublishedContentFence = 0;
			_prev2PublishedContentFence = 0;
			_armedFollowSourceFence = 0;
			_lastPublishedContentSubmitTime = {};
			_prevPublishedContentSubmitTime = {};
			_prev2PublishedContentSubmitTime = {};
		}
	}
	_publicationTransactionTotalMs += transactionMs;
	_publicationTransactionMaxMs = std::max(_publicationTransactionMaxMs, transactionMs);
	_publicationFenceTotalMs += fenceMs;
	_publicationFenceMaxMs = std::max(_publicationFenceMaxMs, fenceMs);
	if (++_publicationTimingSamples == 120) {
		Logger::Get().Info(fmt::format(
			"Backend publication CPU timing: samples=120 transactionAvgMs={:.3f} transactionMaxMs={:.3f} fenceAvgMs={:.3f} fenceMaxMs={:.3f} profiling={} cpuCompletionWait={}",
			_publicationTransactionTotalMs / 120, _publicationTransactionMaxMs,
			_publicationFenceTotalMs / 120, _publicationFenceMaxMs, _effectsProfiler.IsProfiling(), waitForCopy));
		_publicationTimingSamples = 0;
		_publicationTransactionTotalMs = _publicationTransactionMaxMs = 0;
		_publicationFenceTotalMs = _publicationFenceMaxMs = 0;
	}
	_sharedPresentIntervalNs[sharedTextureSlot].store(
		_synchronousPresentInterval.count(), std::memory_order_release);
	_sharedTextureContainsGeneratedFrame[sharedTextureSlot].store(
		generatedFrame, std::memory_order_release);
	_latestSharedTextureSlot.store(sharedTextureSlot, std::memory_order_release);

	if (queuedPresentation) {
		_pendingDLSSFGFrontendFrames.fetch_add(1, std::memory_order_release);
		const auto enqueueTick = FrameTrace::Enabled() ? FrameTrace::Tick() : 0;
		if (!PostMessage(
			ScalingWindow::Get().Handle(),
			CommonSharedConstants::WM_FRONTEND_RENDER_DLSSFG,
			sharedTextureSlot,
			_sharedTextureGeneration.load(std::memory_order_acquire)
		)) {
			_pendingDLSSFGFrontendFrames.fetch_sub(1, std::memory_order_acq_rel);
			releaseReservedSlot();
			const bool stopping =
				!_synchronousFramePresentationEnabled.load(std::memory_order_acquire) ||
				!IsWindow(ScalingWindow::Get().Handle());
			_dlssFgPresentationStopping = stopping;
			if (generatedFrame) {
				++_dlssFgGeneratedPublishFailure;
			} else {
				++_dlssFgRealPublishFailure;
			}
			if (!stopping) {
				Logger::Get().Warn("DLSSFG synchronous frontend presentation failed");
			}
			return false;
		}
		slotReserved = false;
		if (FrameTrace::Enabled()) FrameTrace::Record(FrameTrace::Event::FgQueued,
			enqueueTick, enqueueTick, publicationMetadata.frameId, sharedTextureSlot,
			_sharedTextureGeneration.load(std::memory_order_acquire));
		++_dlssFgPresentedFrameCount;
		if (generatedFrame) {
			++_dlssFgGeneratedPublishSuccess;
		} else {
			++_dlssFgRealPublishSuccess;
		}
		const auto now = std::chrono::steady_clock::now();
		if (_dlssFgDiagnosticsStart.time_since_epoch().count() == 0) {
			_dlssFgDiagnosticsStart = now;
		} else {
			const double elapsed = std::chrono::duration<double>(
				now - _dlssFgDiagnosticsStart).count();
			if (elapsed >= 1.0) {
				Logger::Get().Info(fmt::format(
					"DLSSFG presentation ring: captured={:.1f} FPS, queued={:.1f} FPS "
					"generatedPublish={}/{} realPublish={}/{} pacing={:.3f} ms excludedRingWait={:.3f} ms",
					_dlssFgCapturedFrameCount / elapsed,
					_dlssFgPresentedFrameCount / elapsed,
					_dlssFgGeneratedPublishSuccess,
					_dlssFgGeneratedPublishFailure,
					_dlssFgRealPublishSuccess,
					_dlssFgRealPublishFailure,
					std::chrono::duration<double, std::milli>(_synchronousPresentInterval).count(),
					std::chrono::duration<double, std::milli>(_captureCadence.LastDownstreamWait()).count()));
				_dlssFgDiagnosticsStart = now;
				_dlssFgCapturedFrameCount = 0;
				_dlssFgPresentedFrameCount = 0;
				_dlssFgGeneratedPublishSuccess = 0;
				_dlssFgGeneratedPublishFailure = 0;
				_dlssFgRealPublishSuccess = 0;
				_dlssFgRealPublishFailure = 0;
			}
		}
	}

	VRRPerformance::Record(generatedFrame ? VRRPerformance::Event::GeneratedPublication : VRRPerformance::Event::RealPublication);
	const auto traceOutputTick = FrameTrace::Tick();
	FrameTrace::Record(FrameTrace::Event::OutputUpdate, traceOutputTick, traceOutputTick,
		publicationMetadata.frameId, static_cast<int64_t>(publicationMetadata.updateReason),
		publicationMetadata.timestamp100ns);
	tracePublication.End();
	if (!generatedFrame) {
		_lastPublishedProcessedFrameId = _processedFrame.frameId;
		_lastPublishedProcessedTimestamp100ns = _processedFrame.timestamp100ns;
		// The published slot and its frontend notification are already visible.
		// Potentially expensive candidate preparation cannot hold this output in Draw.
		if (!queuedPresentation) PostMessage(ScalingWindow::Get().Handle(),
			CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
		for (const auto& backend : _nativeEffectBackends) if (backend) backend->ServiceAfterOutput();
	}
	return true;
}

HdrFrame Renderer::_MakePassThroughCaptureReference() const noexcept {
	HdrFrame captureReference = _frameSource->GetCanonicalFrame();
	captureReference.metadata.frameId = _capturedFrameId;
	captureReference.metadata.previousFrameId = _previousCapturedFrameId;
	captureReference.metadata.captureSequence = _captureSequence;
	captureReference.metadata.resourceGeneration = _frameSource->ResourceGeneration();
	captureReference.metadata.timestamp100ns = _acceptedCaptureTimestamp100ns;
	captureReference.metadata.captureAdmissionTime100ns = std::chrono::duration_cast<
		std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(_lastCapturedFrameTime.time_since_epoch()).count();
	return captureReference;
}

bool Renderer::_PublishPassThroughOnly() noexcept {
	if (_capturedFrameId == 0 || !_frameSource || _frameSource->IsCaptureInterrupted() ||
		!_frameSource->IsHdrFrameReady()) {
		return false;
	}
	if (_HasSoftwareFrameGenerator() &&
		_pendingDLSSFGFrontendFrames.load(std::memory_order_acquire) != 0) {
		return false;
	}
	if (!_passThroughWakePending.exchange(false, std::memory_order_acq_rel)) {
		return false;
	}
	if (!_passThroughDemand.load(std::memory_order_acquire)) {
		return false;
	}

	const uint32_t slot = std::min(
		_latestSharedTextureSlot.load(std::memory_order_acquire),
		_sharedTextureSlotCount - 1);
	const bool resetPassThrough = _passThroughBackendDirty.exchange(false, std::memory_order_acq_rel);
	_passThroughFrames.UpdateBackend(_MakePassThroughCaptureReference(), false, resetPassThrough);

	bool published = false;
	bool reportError = false;
	HRESULT failedHr = S_OK;
	{
		std::lock_guard accessLock(_sharedTextureAccessMutexes[slot]);
		if (_passThroughDemand.load(std::memory_order_acquire) &&
			!_passThroughBackendDirty.load(std::memory_order_acquire)) {
			if (IDXGIKeyedMutex* ptMutex = _passThroughFrames.BackendMutex(slot)) {
				const uint64_t ptKey = _passThroughMutexKeys[slot].load(std::memory_order_acquire);
				const HRESULT ptHr = AcquirePassThroughMutex(ptMutex, ptKey, 250);
				if (ptHr == S_OK) {
					if (!_passThroughFrames.SelectBackendFrame(_processedFrame.frameId, _lastPublishedProcessedFrameId)) {
						_passThroughFrames.SelectBackendFrame(_capturedFrameId, _capturedFrameId);
					}
					const bool ptPublished = _passThroughFrames.Publish(slot, false);
					const uint64_t releaseKey = ptPublished ? (ptKey + 1) : ptKey;
					const HRESULT releaseHr = ptMutex->ReleaseSync(releaseKey);
					if (SUCCEEDED(releaseHr)) {
						if (ptPublished) {
							_backendResources.GetD3DDC()->Flush();
							_passThroughMutexKeys[slot].store(ptKey + 1, std::memory_order_release);
							published = true;
						}
					} else if (_passThroughFrames.DisableSharing()) {
						reportError = true;
						failedHr = releaseHr;
					}
				} else if (_passThroughFrames.DisableSharing()) {
					reportError = true;
					failedHr = ptHr;
				}
			}
		}
	}

	if (reportError) {
		const auto& window = ScalingWindow::Get();
		if (const auto& report = window.Options().reportErrorDetails) {
			report(window.SrcTracker().Handle(), ScalingError::PassThroughUnavailable,
				"Acquire backend reference / continuing effects", static_cast<uint32_t>(failedHr));
		}
	}
	if (published) {
		PostMessage(ScalingWindow::Get().Handle(), CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
	}
	return published;
}

bool Renderer::_UpdateDynamicConstants(uint32_t frameCount) const noexcept {
	// cbuffer __CB2 : register(b1) { uint __frameCount; };

	ID3D11DeviceContext4* d3dDC = _backendResources.GetD3DDC();

	D3D11_MAPPED_SUBRESOURCE ms;
	HRESULT hr = d3dDC->Map(_dynamicCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms);
	if (SUCCEEDED(hr)) {
		// 避免使用 *(uint32_t*)ms.pData，见
		// https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-map
		std::memcpy(ms.pData, &frameCount, 4);
		d3dDC->Unmap(_dynamicCB.get(), 0);
	} else {
		Logger::Get().ComError("Map 失败", hr);
		return false;
	}

	return true;
}

winrt::IAsyncOperation<bool> Renderer::_TakeScreenshotImpl(
	uint32_t effectIdx,
	uint32_t passIdx,
	uint32_t outputIdx
) noexcept {
	const auto timestamp = ScreenshotHelper::CaptureTimestamp();
	std::wstring exportSide = L"output";
	const bool displayed = effectIdx == std::numeric_limits<uint32_t>::max();
	// Snapshot session data before the first suspension. No ScalingWindow
	// state is read during encoding or notification on a background thread.
	const auto& options = ScalingWindow::Get().Options();
	const auto screenshotsDir = options.screenshotsDir;
	const auto report = options.reportErrorDetails;
	const auto toast = options.showToast;
	const HWND target = ScalingWindow::Get().SrcTracker().Handle();
	const auto successMsg = ScalingWindow::Get().GetLocalizedString(L"Message_ScreenshotSaved");
	const std::string effectName = displayed ? "Final effects"
		: _activeEffectDescs[effectIdx]->name;
	const auto dispatcher = displayed ? ScalingWindow::Dispatcher() : _backendThreadDispatcher;
	auto fail = [&](ScalingError error, std::string_view stage, uint32_t code = 0) {
		if (report) report(target, error, effectName + " / " +
			StrHelper::UTF16ToUTF8(screenshotsDir.native()) + " / " + std::string(stage), code);
	};
	if (!displayed) co_await dispatcher;

	// 最后一个通道的输出即 OUTPUT 不会被覆盖，可以直接使用。
	// 倒数第二个通道的输出也不会被覆盖，因为最后一个通道只会写入 OUTPUT。
	// 从倒数第三个通道开始需要检查输出是否被后面的通道覆盖。
	bool isOverwritten = false;
	ID3D11Texture2D* sourceTex;
	ColorDescription exportColor{};
	bool exportHdr = false;
	bool exportCanonicalOutput = false;
	auto setOutputColor = [&] {
		exportCanonicalOutput = true;
		const auto resolved = ResolveHdrExportColor(_effectDrawers[effectIdx].GetHdrBoundary().inputFrame.metadata.color,
			_runtimeHdrComponents, effectIdx, options.IsHdrCompatibilityEnabled());
		exportHdr = resolved.hdr;
		exportColor = resolved.color;
	};
	// 效果输出保存为 png，中间结果保存为 dds
	const wchar_t* imgFormat;

	uint32_t pinnedSlot = std::numeric_limits<uint32_t>::max();
	if (displayed) {
		if (_UsesNonFgDoubleBuffer() && !_isPassThroughActive) {
			const uint32_t pinned = _frontendPinnedSlot.load(std::memory_order_acquire);
			if (pinned < _sharedTextureSlotCount && _frontendSharedTextures[pinned] != nullptr) {
				pinnedSlot = pinned;
			}
		}
		sourceTex = pinnedSlot < _sharedTextureSlotCount
			? _frontendSharedTextures[pinnedSlot].get()
			: (_frontendPresentedBaseValid ? _frontendPresentedBaseTexture.get() : nullptr);
		if (!sourceTex) {
			fail(ScalingError::ScreenshotReadbackFailed, "No presented scene available");
			co_return false;
		}
		exportColor = _frontendPresentedFrameMetadata.color;
		exportHdr = exportColor.transfer == HdrTransferFunction::Linear || exportColor.transfer == HdrTransferFunction::PQ;
		imgFormat = L"png";
	} else if (passIdx == std::numeric_limits<uint32_t>::max()) {
		exportSide = fmt::format(L"effect_{:02}_output", effectIdx + 1);
		sourceTex = _effectDrawers[effectIdx].GetOutputTexture();
		setOutputColor();
		imgFormat = L"png";
	} else {
		const std::vector<EffectPassDesc>& passes = _activeEffectDescs[effectIdx]->passes;
		const uint32_t passCount = (uint32_t)passes.size();

		const SmallVector<uint32_t>& outputs = passes[passIdx].outputs;
		// 只有一个输出时才允许不提供 outputIdx
		assert(outputIdx != std::numeric_limits<uint32_t>::max() || outputs.size() == 1);
		const uint32_t targetOutput =
			outputIdx == std::numeric_limits<uint32_t>::max() ? outputs[0] : outputs[outputIdx];

		exportSide = fmt::format(L"effect_{:02}_pass_{:02}_texture_{:02}", effectIdx + 1, passIdx + 1, targetOutput);
		// OUTPUT has a canonical scene counterpart; intermediate DDS surfaces
		// retain the backend's raw format and values instead.
		sourceTex = targetOutput == 1 ? _effectDrawers[effectIdx].GetOutputTexture()
			: _effectDrawers[effectIdx].GetTexture(targetOutput);
		if (targetOutput == 1) setOutputColor();
		imgFormat = targetOutput == 1 ? L"png" : L"dds";

		if (passIdx + 3 <= passCount) {
			// 检查 targetOutput 是否被后面的通道修改
			for (uint32_t i = passIdx + 1, end = passCount - 1; i < end; ++i) {
				const SmallVector<uint32_t>& curOutputs = passes[i].outputs;
				if (std::find(curOutputs.begin(), curOutputs.end(), targetOutput) != curOutputs.end()) {
					isOverwritten = true;
					break;
				}
			}
		}
	}

	if (!displayed && sourceTex) {
		for (size_t prodIdx = 0; prodIdx < _effectCudaOutputNeedsD3D11Export.size(); ++prodIdx) {
			if (!_effectCudaOutputNeedsD3D11Export[prodIdx] ||
				prodIdx >= _effectDrawers.size() ||
				prodIdx >= _nativeEffectBackends.size() ||
				!_nativeEffectBackends[prodIdx] ||
				_effectDrawers[prodIdx].GetOutputTexture() != sourceTex) {
				continue;
			}
			if (!_nativeEffectBackends[prodIdx]->ExportLastCudaOutput(sourceTex) ||
				!_effectDrawers[prodIdx].CompleteHdrOutput()) {
				fail(ScalingError::ScreenshotReadbackFailed, "Export deferred CUDA output");
				co_return false;
			}
			_effectCudaOutputNeedsD3D11Export[prodIdx] = false;
			break;
		}
	}

	// Retain device interfaces across the GPU wait. After CopyResource the
	// coroutine no longer needs Renderer or its textures and can outlive it.
	winrt::com_ptr<ID3D11Device5> device;
	device.copy_from(displayed ? _frontendResources.GetD3DDevice() : _backendResources.GetD3DDevice());
	winrt::com_ptr<ID3D11DeviceContext4> context;
	context.copy_from(displayed ? _frontendResources.GetD3DDC() : _backendResources.GetD3DDC());
	auto* d3dDevice = device.get();
	auto* d3dDC = context.get();

	if (isOverwritten) {
		// 重新渲染
		d3dDC->ClearState();

		if (ID3D11Buffer* t = _dynamicCB.get()) {
			_UpdateDynamicConstants(UsesCaptureFrameClock(_activeEffectDescs[effectIdx]->name)
				? _captureEffectFrameCount : _stepTimer.FrameCount());
			d3dDC->CSSetConstantBuffers(1, 1, &t);
		}

		_effectDrawers[effectIdx].DrawForExport(*_activeEffectDescs[effectIdx], passIdx);
		if (exportCanonicalOutput && exportHdr &&
			!_effectDrawers[effectIdx].CompleteHdrOutput()) {
			fail(ScalingError::ScreenshotReadbackFailed, "Complete canonical HDR export output");
			co_return false;
		}
		for (size_t i = effectIdx; i < _effectFrameStates.size(); ++i) _effectFrameStates[i].Invalidate();
		_forceNextRender = true;
	}

	// 创建 staging 纹理
	D3D11_TEXTURE2D_DESC desc;
	sourceTex->GetDesc(&desc);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;

	winrt::com_ptr<ID3D11Texture2D> stagingTex;
	HRESULT hr = d3dDevice->CreateTexture2D(
		&desc, nullptr, stagingTex.put());
	if (FAILED(hr)) {
		fail(ScalingError::ScreenshotReadbackFailed, "CreateTexture2D 失败", static_cast<uint32_t>(hr));
		Logger::Get().ComError("CreateTexture2D 失败", hr);
		co_return false;
	}

	if (pinnedSlot < _sharedTextureSlotCount) {
		HRESULT copyHr = S_OK;
		{
			std::lock_guard accessLock(_sharedTextureAccessMutexes[pinnedSlot]);
			if (_sharedSlotsUseFenceSync) {
				const uint64_t publishFence = _sharedTexturePublishFences[pinnedSlot].load(std::memory_order_acquire);
				if (publishFence > 0 && _frontendPublishFence) {
					(void)d3dDC->Wait(_frontendPublishFence.get(), publishFence);
				}
				d3dDC->CopyResource(stagingTex.get(), _frontendSharedTextures[pinnedSlot].get());
				if (_frontendConsumeFence) {
					const uint64_t consVal = ++_frontendConsumeFenceValue;
					if (SUCCEEDED(d3dDC->Signal(_frontendConsumeFence.get(), consVal))) {
						_slotConsumeFenceValues[pinnedSlot].store(consVal, std::memory_order_release);
					}
				}
				d3dDC->Flush();
			} else {
				const uint64_t pinnedKey = _sharedTextureMutexKeys[pinnedSlot].load(std::memory_order_acquire);
				std::array<IDXGIKeyedMutex*, 2> mutexes{
					_frontendSharedTextureMutexes[pinnedSlot].get(), nullptr
				};
				size_t failedIndex = mutexes.size();
				copyHr = AcquirePresentationTextures(mutexes, pinnedKey, 50, &failedIndex);
				if (SUCCEEDED(copyHr)) {
					d3dDC->CopyResource(stagingTex.get(), _frontendSharedTextures[pinnedSlot].get());
					copyHr = ReleasePresentationTextures(mutexes, pinnedKey);
					if (FAILED(copyHr)) {
						Logger::Get().ComError("Release frontend pinned shared texture failed", copyHr);
					}
				}
			}
		}
		if (FAILED(copyHr)) {
			fail(ScalingError::ScreenshotReadbackFailed, "Acquire/release pinned scene texture", static_cast<uint32_t>(copyHr));
			co_return false;
		}
	} else {
		d3dDC->CopyResource(stagingTex.get(), sourceTex);
	}

	// 如果要导出的纹理不会被覆盖则转到后台等待 GPU 以防止卡顿
	if (!isOverwritten) {
		// 为避免混乱，使用独立的栅栏
		winrt::com_ptr<ID3D11Fence> localFence;
		wil::unique_event_nothrow localFenceEvent;

		hr = d3dDevice->CreateFence(
			0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&localFence));
		if (FAILED(hr)) {
			fail(ScalingError::ScreenshotReadbackFailed, "CreateFence 失败", static_cast<uint32_t>(hr));
			Logger::Get().ComError("CreateFence 失败", hr);
			co_return false;
		}

		if (!localFenceEvent.try_create(wil::EventOptions::None, nullptr)) {
			fail(ScalingError::ScreenshotReadbackFailed, "CreateEvent", GetLastError());
			Logger::Get().Win32Error("CreateEvent 失败");
			co_return false;
		}

		hr = d3dDC->Signal(localFence.get(), 1);
		if (FAILED(hr)) {
			fail(ScalingError::ScreenshotReadbackFailed, "Signal 失败", static_cast<uint32_t>(hr));
			Logger::Get().ComError("Signal 失败", hr);
			co_return false;
		}

		hr = localFence->SetEventOnCompletion(1, localFenceEvent.get());
		if (FAILED(hr)) {
			fail(ScalingError::ScreenshotReadbackFailed, "SetEventOnCompletion 失败", static_cast<uint32_t>(hr));
			Logger::Get().ComError("SetEventOnCompletion 失败", hr);
			co_return false;
		}

		d3dDC->Flush();

		co_await winrt::resume_background();
		if (!localFenceEvent.wait(10000)) {
			fail(ScalingError::ScreenshotReadbackFailed, "GPU fence timeout", WAIT_TIMEOUT);
			co_return false;
		}
		co_await dispatcher;
	}

	// 读取纹理数据到内存。isOverwritten 为真时这个调用将阻塞 CPU
	D3D11_MAPPED_SUBRESOURCE mapped;
	hr = d3dDC->Map(stagingTex.get(), 0, D3D11_MAP_READ, 0, &mapped);
	if (FAILED(hr)) {
		fail(ScalingError::ScreenshotReadbackFailed, "Map 失败", static_cast<uint32_t>(hr));
		Logger::Get().ComError("Map 失败", hr);
		co_return false;
	}

	std::vector<uint8_t> pixelData(size_t(mapped.RowPitch) * desc.Height);
	std::memcpy(pixelData.data(), mapped.pData, pixelData.size());

	d3dDC->Unmap(stagingTex.get(), 0);
	stagingTex = nullptr;
	d3dDC = nullptr;
	d3dDevice = nullptr;

	co_await winrt::resume_background();

	// Serialize disk naming and writing, not rendering. This also avoids
	// holding a reference to a destroyed Renderer while scanning the folder.
	std::lock_guard saveLock(ScreenshotHelper::SaveMutex());
	if (!Win32Helper::CreateDir(screenshotsDir.c_str(), true)) {
		fail(ScalingError::ScreenshotDirectoryFailed, "CreateDir", GetLastError());
		co_return false;
	}
	const auto stem = ScreenshotHelper::FindUnusedScreenshotStem(screenshotsDir, timestamp);
	if (stem.empty()) {
		fail(ScalingError::ScreenshotDirectoryFailed, "Enumerate screenshot directory");
		co_return false;
	}
	const std::wstring fileName = fmt::format(L"{}_{}.{}", stem, exportSide, imgFormat);
	const auto fullPath = screenshotsDir / fileName;
	TextureSaveError saveError;
	if (!TextureHelper::SaveTextureExclusive(fullPath.c_str(), desc.Width, desc.Height,
		desc.Format, pixelData, mapped.RowPitch, &saveError, exportHdr ? &exportColor : nullptr)) {
		if (report) report(target, saveError.fileWriteFailed ? ScalingError::ScreenshotWriteFailed
			: (std::wstring_view(imgFormat) == L"dds" ? ScalingError::ScreenshotIntermediateEncodeFailed
				: ScalingError::ScreenshotEncodeFailed),
			effectName + " / " + StrHelper::UTF16ToUTF8(fullPath.native()),
			static_cast<uint32_t>(saveError.code));
		co_return false;
	}
	if (toast) toast(target, fmt::format(fmt::runtime(std::wstring_view(successMsg)), fileName));
	co_return true;
}

// Preview Escape and PrintScreen are handled on the scaling thread. The hook
// only records/posts work; focus changes and ImGui operations run in the loop.
LRESULT CALLBACK Renderer::_LowLevelKeyboardHook(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode != HC_ACTION) {
		return CallNextHookEx(NULL, nCode, wParam, lParam);
	}

	KBDLLHOOKSTRUCT* info = (KBDLLHOOKSTRUCT*)lParam;
	Renderer* renderer = ScalingWindow::Get().TryGetRenderer();
	if (!renderer || renderer->IsStopping()) return CallNextHookEx(NULL, nCode, wParam, lParam);
	if (renderer->_overlayDrawer.HandleParameterPreviewEscape(wParam, *info)) return 1;
	const bool isKeyDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
	const bool isKeyUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
	if ((isKeyDown || isKeyUp) && renderer->WantsNumericKeyInput() &&
		!(info->flags & LLKHF_ALTDOWN) &&
		info->vkCode != VK_LWIN && info->vkCode != VK_RWIN) {
		const DWORD vk = info->vkCode;
		const bool ctrlHeld = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
		const bool isDigit = (vk >= '0' && vk <= '9') || (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9);
		const bool isDecimal = vk == VK_OEM_PERIOD || vk == VK_DECIMAL;
		const bool isMinus = vk == VK_OEM_MINUS || vk == VK_SUBTRACT;
		const bool isEditNav = vk == VK_BACK || vk == VK_DELETE || vk == VK_LEFT || vk == VK_RIGHT ||
			vk == VK_HOME || vk == VK_END || vk == VK_RETURN || vk == VK_ESCAPE || vk == VK_TAB;
		const bool isSelectAll = ctrlHeld && vk == 'A';
		if (isDigit || isDecimal || isMinus || isEditNav || isSelectAll) {
			const HWND hwndScaling = ScalingWindow::Get().Handle();
			if (hwndScaling) {
				PostMessage(hwndScaling, CommonSharedConstants::WM_OVERLAY_KEY_INPUT, vk, isKeyDown ? 1 : 0);
				if (isKeyDown && !ctrlHeld) {
					unsigned int ch = 0;
					if (vk >= '0' && vk <= '9') ch = vk;
					else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) ch = '0' + (vk - VK_NUMPAD0);
					else if (isDecimal) ch = '.';
					else if (isMinus) ch = '-';
					if (ch != 0) {
						PostMessage(hwndScaling, CommonSharedConstants::WM_OVERLAY_CHAR_INPUT, ch, 0);
					}
				}
			}
			return 1;
		}
	}
	if ((isKeyDown || isKeyUp) && info->vkCode == VK_ESCAPE && renderer->IsOKLabColorPicking() &&
		!renderer->IsEditingParameters()) {
		if (const HWND hwndScaling = ScalingWindow::Get().Handle()) {
			PostMessage(hwndScaling, CommonSharedConstants::WM_OVERLAY_KEY_INPUT, VK_ESCAPE, isKeyDown ? 1 : 0);
		}
		return 1;
	}
	if (isKeyDown && info->vkCode == VK_ESCAPE && renderer->Is3DInteractiveOverlay() &&
		!renderer->IsOKLabColorPicking()) {
		ScalingWindow::Dispatcher().TryEnqueue([session = renderer->_sessionLifetime]() {
			auto& window = ScalingWindow::Get();
			if (!session->IsCurrent(ScalingWindow::RunId()) || !window || !window.TryGetRenderer()) return;
			auto& r = window.Renderer();
			if (r.Is3DInteractiveOverlay()) {
				if (r._overlayDrawer.DismissPopupOrTextInput()) {
					r.RefreshOverlay();
				} else {
					r.SwitchToolbarState();
				}
			}
		});
		return 1;
	}
	if (!isKeyDown)
		return CallNextHookEx(NULL, nCode, wParam, lParam);
	if (info->vkCode == VK_LWIN || info->vkCode == VK_RWIN ||
		(info->flags & LLKHF_ALTDOWN)) {
		// System UI/focus transitions terminate an Overlay drag as one ordered
		// cancel transaction. The hook only posts; ImGui remains single-threaded.
		PostMessage(ScalingWindow::Get().Handle(), WM_CANCELMODE, 0, 0);
	}
	if (info->vkCode == VK_SNAPSHOT) {
		// 为了缩短钩子处理时间，异步执行所有逻辑；避免捕获 lambda 协程引发 UAF
		ScalingWindow::Dispatcher().TryEnqueue([session = renderer->_sessionLifetime]() noexcept {
			auto& window = ScalingWindow::Get();
			const uint32_t runId = ScalingWindow::RunId();
			if (!session || !session->IsCurrent(runId) || !window || window.IsMonitorCapture()) return;
			Renderer* currentRenderer = window.TryGetRenderer();
			if (!currentRenderer) return;
			// 暂时隐藏光标
			currentRenderer->_cursorDrawer.IsCursorVisible(false);
			currentRenderer->Render();
			_RestoreCursorAfterSnapshot(session, runId, ScalingWindow::Dispatcher());
		});
	}

	return CallNextHookEx(NULL, nCode, wParam, lParam);
}

winrt::fire_and_forget Renderer::_RestoreCursorAfterSnapshot(
	std::shared_ptr<ScalingSessionLifetime> session,
	uint32_t runId,
	winrt::DispatcherQueue dispatcher
) noexcept {
	try {
		co_await 200ms;
		co_await dispatcher;
		auto& window = ScalingWindow::Get();
		if (!session || !session->IsCurrent(ScalingWindow::RunId()) ||
			ScalingWindow::RunId() != runId || !window) {
			co_return;
		}
		if (Renderer* currentRenderer = window.TryGetRenderer();
			currentRenderer && !currentRenderer->_cursorDrawer.IsCursorVisible()) {
			currentRenderer->_cursorDrawer.IsCursorVisible(true);
			currentRenderer->Render();
		}
	} catch (...) {}
}

LRESULT CALLBACK Renderer::_LowLevelMouseHook(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode != HC_ACTION) {
		return CallNextHookEx(NULL, nCode, wParam, lParam);
	}
	Renderer* renderer = ScalingWindow::Get().TryGetRenderer();
	if (!renderer || renderer->IsStopping() || !renderer->Is3DInteractiveOverlay()) {
		return CallNextHookEx(NULL, nCode, wParam, lParam);
	}
	const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
	if (info->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) {
		return CallNextHookEx(NULL, nCode, wParam, lParam);
	}
	const HWND hwndScaling = ScalingWindow::Get().Handle();
	if (!hwndScaling) {
		return CallNextHookEx(NULL, nCode, wParam, lParam);
	}
	if (wParam == WM_MOUSEMOVE) {
		POINT curOsPos{};
		if (!GetCursorPos(&curOsPos)) {
			curOsPos = renderer->_virtualMouseAnchor;
		}
		const LONG dx = info->pt.x - curOsPos.x;
		const LONG dy = info->pt.y - curOsPos.y;
		if (dx != 0 || dy != 0) {
			const RECT& dest = renderer->_destRect;
			const LONG nextX = std::clamp(renderer->_virtualCursorX.load(std::memory_order_relaxed) + dx,
				dest.left, std::max(dest.left, dest.right - 1));
			const LONG nextY = std::clamp(renderer->_virtualCursorY.load(std::memory_order_relaxed) + dy,
				dest.top, std::max(dest.top, dest.bottom - 1));
			renderer->_virtualCursorX.store(nextX, std::memory_order_relaxed);
			renderer->_virtualCursorY.store(nextY, std::memory_order_relaxed);
			PostMessage(hwndScaling, CommonSharedConstants::WM_OVERLAY_VIRTUAL_MOUSE, WM_MOUSEMOVE, 0);
		}
		return 1;
	}
	switch (wParam) {
	case WM_LBUTTONDOWN:
	case WM_LBUTTONUP:
	case WM_RBUTTONDOWN:
	case WM_RBUTTONUP:
	case WM_MBUTTONDOWN:
	case WM_MBUTTONUP:
	case WM_XBUTTONDOWN:
	case WM_XBUTTONUP:
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL:
		PostMessage(hwndScaling, CommonSharedConstants::WM_OVERLAY_VIRTUAL_MOUSE, wParam, static_cast<LPARAM>(info->mouseData));
		return 1;
	default:
		return CallNextHookEx(NULL, nCode, wParam, lParam);
	}
}

}
