#include "pch.h"
#include "LaminarOpticalFlowProvider.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "Logger.h"
#include "NativeBackendTiming.h"

#if MAGPIE_HAVE_LAMINAR_OPTICAL_FLOW
#include "laminar/laminar_engine.h"

namespace Magpie {

namespace {

constexpr uint32_t LAMINAR_MIN_DIMENSION = 32;

struct TrimmedMean8 {
	static constexpr uint32_t CAPACITY = 8;
	std::array<double, CAPACITY> samples{};
	uint32_t next = 0;
	uint32_t count = 0;

	void Push(double value) noexcept {
		samples[next] = value;
		next = (next + 1) % CAPACITY;
		if (count < CAPACITY) ++count;
	}

	double Mean() const noexcept {
		if (count == 0) return 0.0;
		if (count < 4) {
			double sum = 0.0;
			for (uint32_t i = 0; i < count; ++i) sum += samples[i];
			return sum / double(count);
		}
		std::array<double, CAPACITY> sorted{};
		for (uint32_t i = 0; i < count; ++i) sorted[i] = samples[i];
		std::sort(sorted.begin(), sorted.begin() + count);
		double sum = 0.0;
		for (uint32_t i = 1; i + 1 < count; ++i) sum += sorted[i];
		return sum / double(count - 2);
	}

	void Reset() noexcept {
		next = 0;
		count = 0;
	}
};

bool MapBackend(OpticalFlowMethod method, laminar::Backend& outBackend) noexcept {
	switch (method) {
	case OpticalFlowMethod::LaminarDis:
		outBackend = laminar::Backend::DisPP;
		return true;
	case OpticalFlowMethod::LaminarCpmLk:
		outBackend = laminar::Backend::CpmLk;
		return true;
	default:
		return false;
	}
}

bool MapPreset(LaminarOpticalFlowQuality quality, laminar::Preset& outPreset) noexcept {
	switch (quality) {
	case LaminarOpticalFlowQuality::Performance:
		outPreset = laminar::Preset::Fast;
		return true;
	case LaminarOpticalFlowQuality::Balanced:
		outPreset = laminar::Preset::Balanced;
		return true;
	case LaminarOpticalFlowQuality::Quality:
		outPreset = laminar::Preset::Quality;
		return true;
	default:
		return false;
	}
}

laminar::ColorTransfer MapColorTransfer(
	DXGI_FORMAT format,
	const ColorDescription& color
) noexcept {
	switch (color.transfer) {
	case HdrTransferFunction::Linear:
		return laminar::ColorTransfer::LinearHdr;
	case HdrTransferFunction::PQ:
		return laminar::ColorTransfer::PqHdr10;
	case HdrTransferFunction::SRGB:
	case HdrTransferFunction::HLG:
		return laminar::ColorTransfer::SdrGamma;
	case HdrTransferFunction::Unknown:
	default:
		break;
	}
	if (format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
		color.dxgiColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
		return laminar::ColorTransfer::LinearHdr;
	}
	if (color.dxgiColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
		return laminar::ColorTransfer::PqHdr10;
	}
	return laminar::ColorTransfer::SdrGamma;
}

float ResolveSdrWhiteNits(const ColorDescription& color) noexcept {
	return (std::isfinite(color.sdrWhiteNits) && color.sdrWhiteNits > 1.0f)
		? color.sdrWhiteNits : 80.0f;
}

DXGI_FORMAT ResolveTypedSrvFormat(DXGI_FORMAT format) noexcept {
	switch (format) {
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		return DXGI_FORMAT_R16G16B16A16_FLOAT;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
		return DXGI_FORMAT_R10G10B10A2_UNORM;
	default:
		return format;
	}
}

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
		.sync = { nullptr, 0 },
		.resetReason = reason,
		.valid = true,
		.isZero = isZero,
		.requiresHistoryReset = isZero || reason != FrameGuidanceResetReason::None
	};
}

}

struct LaminarOpticalFlowProvider::Impl {
	DeviceResources* resources = nullptr;
	ID3D11Device5* device = nullptr;
	ID3D11DeviceContext4* context = nullptr;

	laminar::Engine engine;
	winrt::com_ptr<ID3D11Texture2D> confidenceTexture;
	winrt::com_ptr<ID3D11RenderTargetView> confidenceRtv;

	ID3D11Texture2D* cachedSourceTexture = nullptr;
	DXGI_FORMAT cachedSourceFormat = DXGI_FORMAT_UNKNOWN;
	winrt::com_ptr<ID3D11ShaderResourceView> cachedSourceSrv;

	winrt::com_ptr<ID3D11Texture2D> copySourceTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> copySourceSrv;
	FrameGuidanceExtent copySourceExtent{};
	DXGI_FORMAT copySourceFormat = DXGI_FORMAT_UNKNOWN;

	FrameGuidanceExtent extent{};

	FrameGuidanceFrame previousFrame{};
	FrameGuidanceResetReason resetReason = FrameGuidanceResetReason::Initialize;
	OpticalFlowInitializationError initializationError =
		OpticalFlowInitializationError::ProviderUnavailable;

	TrimmedMean8 timingWindow;
	uint64_t gpuTimingSampleCount = 0;
	bool confidenceIsNormal = false;
	bool timingEnabled = false;
	bool engineProfilingEnabled = false;
	bool historyValid = false;

	void DestroySessionResources() noexcept {
		engine.Shutdown();
		confidenceRtv = nullptr;
		confidenceTexture = nullptr;
		confidenceIsNormal = false;
		cachedSourceTexture = nullptr;
		cachedSourceFormat = DXGI_FORMAT_UNKNOWN;
		cachedSourceSrv = nullptr;
		copySourceSrv = nullptr;
		copySourceTexture = nullptr;
		copySourceExtent = {};
		copySourceFormat = DXGI_FORMAT_UNKNOWN;
		extent = {};
		previousFrame = {};
		historyValid = false;
		engineProfilingEnabled = false;
		timingWindow.Reset();
		gpuTimingSampleCount = 0;
	}

	void ClearConfidenceToZero() noexcept {
		if (context && confidenceRtv) {
			static constexpr float ZERO[4]{};
			context->ClearRenderTargetView(confidenceRtv.get(), ZERO);
		}
		confidenceIsNormal = false;
	}

	void EnsureNormalConfidence() noexcept {
		if (!confidenceIsNormal && context && confidenceRtv) {
			static constexpr float ONE[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
			context->ClearRenderTargetView(confidenceRtv.get(), ONE);
			confidenceIsNormal = true;
		}
	}

	bool Create(
		DeviceResources& deviceResources,
		FrameGuidanceExtent sourceExtent,
		OpticalFlowMethod method,
		LaminarOpticalFlowQuality quality
	) noexcept {
		DestroySessionResources();
		resources = &deviceResources;
		device = deviceResources.GetD3DDevice();
		context = deviceResources.GetD3DDC();

		if (!device || !context || !sourceExtent.IsValid()) {
			initializationError = OpticalFlowInitializationError::CapabilityUnsupported;
			return false;
		}
		if (sourceExtent.width < LAMINAR_MIN_DIMENSION ||
			sourceExtent.height < LAMINAR_MIN_DIMENSION) {
			initializationError = OpticalFlowInitializationError::CapabilityUnsupported;
			Logger::Get().Warn(fmt::format(
				"Laminar optical flow requires at least {}x{} input (got {}x{})",
				LAMINAR_MIN_DIMENSION, LAMINAR_MIN_DIMENSION,
				sourceExtent.width, sourceExtent.height));
			return false;
		}

		laminar::Backend backend = laminar::Backend::DisPP;
		if (!MapBackend(method, backend)) {
			initializationError = OpticalFlowInitializationError::CapabilityUnsupported;
			return false;
		}
		laminar::Preset preset = laminar::Preset::Quality;
		if (!MapPreset(quality, preset)) {
			initializationError = OpticalFlowInitializationError::QualityUnsupported;
			return false;
		}

		// Fixed RTV confidence (0.0 on first/reset frames, 1.0 on steady frames),
		// mirroring NvidiaOpticalFlowProvider and avoiding D3D11 R8_UNORM UAV writes.
		constexpr UINT CONFIDENCE_BIND_FLAGS =
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		confidenceTexture = DirectXHelper::CreateSharedTexture2D(
			device, DXGI_FORMAT_R8_UNORM, sourceExtent.width, sourceExtent.height,
			CONFIDENCE_BIND_FLAGS, "Laminar/Confidence");
		const HRESULT confidenceHr = confidenceTexture
			? device->CreateRenderTargetView(
				confidenceTexture.get(), nullptr, confidenceRtv.put())
			: E_FAIL;
		if (FAILED(confidenceHr)) {
			Logger::Get().ComError(fmt::format(
				"Create Laminar resource failed: role=Laminar/Confidence format={} extent={}x{}",
				static_cast<uint32_t>(DXGI_FORMAT_R8_UNORM),
				sourceExtent.width, sourceExtent.height), confidenceHr);
			initializationError = OpticalFlowInitializationError::InteropFailed;
			DestroySessionResources();
			return false;
		}
		ClearConfidenceToZero();

		laminar::Config cfg{};
		cfg.width = sourceExtent.width;
		cfg.height = sourceExtent.height;
		cfg.backend = backend;
		cfg.preset = preset;
		cfg.sharedOutputTextures = true;
		cfg.outputFullResForward = false;
		cfg.enableProfiling = timingEnabled || NativeBackendTiming::Enabled;

		if (!engine.Initialize(device, context, cfg)) {
			const std::string& err = engine.GetLastError();
			Logger::Get().Error(fmt::format(
				"Laminar optical flow initialization failed (backend={} preset={} extent={}x{}): {}",
				laminar::BackendToString(backend), laminar::PresetToString(preset),
				sourceExtent.width, sourceExtent.height, err));
			initializationError = err.find("CreateTexture2D") != std::string::npos
				? OpticalFlowInitializationError::InteropFailed
				: OpticalFlowInitializationError::CapabilityUnsupported;
			DestroySessionResources();
			return false;
		}

		const laminar::MotionPacketView packet = engine.GetOutputView();
		if (!packet.flowBackwardTexture) {
			Logger::Get().Error("Laminar optical flow initialized without valid output views");
			initializationError = OpticalFlowInitializationError::InteropFailed;
			DestroySessionResources();
			return false;
		}

		extent = sourceExtent;
		engineProfilingEnabled = cfg.enableProfiling;
		resetReason = FrameGuidanceResetReason::Initialize;
		initializationError = OpticalFlowInitializationError::None;

		Logger::Get().Info(fmt::format(
			"Laminar optical flow initialized: backend={} preset={} extent={}x{} vram={:.1f} MB profiling={}",
			laminar::BackendToString(backend), laminar::PresetToString(preset),
			sourceExtent.width, sourceExtent.height,
			static_cast<double>(packet.vramTexturesBytes) / (1024.0 * 1024.0),
			engineProfilingEnabled));
		return true;
	}

	ID3D11ShaderResourceView* ResolveInputSrv(
		ID3D11Texture2D* color,
		const D3D11_TEXTURE2D_DESC& desc
	) noexcept {
		const DXGI_FORMAT typedFormat = ResolveTypedSrvFormat(desc.Format);
		if ((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
			if (cachedSourceTexture == color && cachedSourceFormat == desc.Format && cachedSourceSrv) {
				return cachedSourceSrv.get();
			}
			cachedSourceSrv = nullptr;
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			const D3D11_SHADER_RESOURCE_VIEW_DESC* pSrvDesc = nullptr;
			if (typedFormat != desc.Format) {
				srvDesc.Format = typedFormat;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srvDesc.Texture2D.MipLevels = 1;
				pSrvDesc = &srvDesc;
			}
			if (FAILED(device->CreateShaderResourceView(color, pSrvDesc, cachedSourceSrv.put()))) {
				cachedSourceTexture = nullptr;
				cachedSourceFormat = DXGI_FORMAT_UNKNOWN;
				return nullptr;
			}
			cachedSourceTexture = color;
			cachedSourceFormat = desc.Format;
			return cachedSourceSrv.get();
		}

		// Fallback for source textures without D3D11_BIND_SHADER_RESOURCE.
		if (!copySourceTexture || !copySourceSrv ||
			copySourceExtent.width != desc.Width || copySourceExtent.height != desc.Height ||
			copySourceFormat != typedFormat) {
			copySourceSrv = nullptr;
			copySourceTexture = DirectXHelper::CreateTexture2D(
				device, typedFormat, desc.Width, desc.Height,
				D3D11_BIND_SHADER_RESOURCE);
			if (!copySourceTexture ||
				FAILED(device->CreateShaderResourceView(
					copySourceTexture.get(), nullptr, copySourceSrv.put()))) {
				copySourceTexture = nullptr;
				copySourceSrv = nullptr;
				copySourceExtent = {};
				copySourceFormat = DXGI_FORMAT_UNKNOWN;
				return nullptr;
			}
			copySourceExtent = { desc.Width, desc.Height };
			copySourceFormat = typedFormat;
		}
		context->CopyResource(copySourceTexture.get(), color);
		return copySourceSrv.get();
	}
};

LaminarOpticalFlowProvider::LaminarOpticalFlowProvider(
	OpticalFlowMethod method,
	LaminarOpticalFlowQuality quality
) : _method(method), _quality(quality), _impl(std::make_unique<Impl>()) {}

LaminarOpticalFlowProvider::~LaminarOpticalFlowProvider() = default;

bool LaminarOpticalFlowProvider::Initialize(
	DeviceResources& resources,
	FrameGuidanceExtent sourceExtent
) noexcept {
	_impl->timingEnabled = _timingEnabled;
	return _impl->Create(resources, sourceExtent, _method, _quality);
}

bool LaminarOpticalFlowProvider::BeginFrame(
	const FrameGuidanceFrame& frame,
	MotionVectorProviderOutput& output
) noexcept {
	Impl& impl = *_impl;
	output = {};
	const auto fail = [&impl]() noexcept {
		impl.historyValid = false;
		impl.resetReason = FrameGuidanceResetReason::ProviderFailure;
		return false;
	};

	if (!impl.engine.IsInitialized() || !frame.color ||
		frame.sourceExtent != impl.extent || !frame.validRegion.IsInside(impl.extent)) {
		return fail();
	}

	D3D11_TEXTURE2D_DESC frameDesc{};
	frame.color->GetDesc(&frameDesc);
	if (frameDesc.Width != impl.extent.width || frameDesc.Height != impl.extent.height) {
		return fail();
	}

	if (impl.historyValid && !frame.ContinuesMotionHistory(impl.previousFrame)) {
		impl.historyValid = false;
		impl.resetReason = FrameGuidanceResetReason::CaptureInterrupted;
	}

	const bool resetFrame = !impl.historyValid ||
		impl.resetReason != FrameGuidanceResetReason::None;
	if (resetFrame && impl.resetReason == FrameGuidanceResetReason::None) {
		impl.resetReason = FrameGuidanceResetReason::Initialize;
	}

	ID3D11ShaderResourceView* colorSrv = impl.ResolveInputSrv(frame.color, frameDesc);
	if (!colorSrv) {
		Logger::Get().Warn(fmt::format(
			"Laminar optical flow failed to resolve input SRV at frameId={} dxgi={}",
			frame.frameId, static_cast<uint32_t>(frameDesc.Format)));
		return fail();
	}

	laminar::FrameInput input{};
	input.colorSrv = colorSrv;
	input.transfer = MapColorTransfer(frameDesc.Format, frame.colorDescription);
	input.sdrWhiteNits = ResolveSdrWhiteNits(frame.colorDescription);
	input.forceReset = resetFrame;

	if (!impl.engine.Execute(input)) {
		Logger::Get().Warn(fmt::format(
			"Laminar optical flow Execute failed at frameId={}: {}",
			frame.frameId, impl.engine.GetLastError()));
		return fail();
	}

	const laminar::MotionPacketView packet = impl.engine.GetOutputView();
	if (!packet.flowBackwardTexture || !impl.confidenceTexture || !impl.confidenceRtv) {
		Logger::Get().Warn(fmt::format(
			"Laminar optical flow output views unavailable at frameId={}",
			frame.frameId));
		return fail();
	}

	if (resetFrame) {
		impl.ClearConfidenceToZero();
	} else {
		impl.EnsureNormalConfidence();
	}

	// Non-blocking drain of Laminar GPU timing queries (never stalls render loop).
	if (impl.engineProfilingEnabled) {
		laminar::FrameTiming timing{};
		while (impl.engine.PopGpuTiming(timing, false)) {
			if ((impl.timingEnabled || NativeBackendTiming::Enabled) &&
				std::isfinite(timing.totalMs) && timing.totalMs > 0.0) {
				impl.timingWindow.Push(timing.totalMs);
				++impl.gpuTimingSampleCount;
			}
		}
	}

	const FrameGuidanceMetadata metadata = MakeMetadata(
		frame, impl.resetReason, resetFrame);
	output.motion = {
		.texture = packet.flowBackwardTexture,
		.format = DXGI_FORMAT_R16G16_FLOAT,
		.metadata = metadata
	};
	output.confidence = {
		.texture = impl.confidenceTexture.get(),
		.format = DXGI_FORMAT_R8_UNORM,
		.metadata = metadata
	};
	output.motionPair = resetFrame
		? FrameGuidanceMotionPair{}
		: FrameGuidanceMotionPair{
			frame.frameId,
			impl.previousFrame.frameId,
			frame.captureSequence,
			impl.previousFrame.captureSequence,
			true
		};

	impl.previousFrame = frame;
	impl.historyValid = true;
	impl.resetReason = FrameGuidanceResetReason::None;
	return true;
}

void LaminarOpticalFlowProvider::Reset(FrameGuidanceResetReason reason) noexcept {
	_impl->historyValid = false;
	_impl->previousFrame = {};
	_impl->resetReason = reason;
	_impl->ClearConfidenceToZero();
	if (_impl->engine.IsInitialized()) {
		_impl->engine.ResetHistory();
	}
}

bool LaminarOpticalFlowProvider::Resize(FrameGuidanceExtent sourceExtent) noexcept {
	if (!_impl->resources) return false;
	_impl->timingEnabled = _timingEnabled;
	const bool ok = _impl->Create(*_impl->resources, sourceExtent, _method, _quality);
	if (ok) {
		_impl->resetReason = FrameGuidanceResetReason::Resize;
	}
	return ok;
}

OpticalFlowInitializationError
LaminarOpticalFlowProvider::InitializationError() const noexcept {
	return _impl->initializationError;
}

double LaminarOpticalFlowProvider::LastGpuMilliseconds() const noexcept {
	if (!_impl || !_impl->engineProfilingEnabled ||
		(!_impl->timingEnabled && !NativeBackendTiming::Enabled)) {
		return -1.0;
	}
	return _impl->timingWindow.Mean();
}

uint64_t LaminarOpticalFlowProvider::LastGpuSampleCount() const noexcept {
	if (!_impl || !_impl->engineProfilingEnabled ||
		(!_impl->timingEnabled && !NativeBackendTiming::Enabled)) {
		return 0;
	}
	return _impl->gpuTimingSampleCount;
}

void LaminarOpticalFlowProvider::SetTimingEnabled(bool enabled) noexcept {
	_timingEnabled = enabled;
	if (_impl && _impl->timingEnabled != enabled) {
		_impl->timingEnabled = enabled;
		_impl->timingWindow.Reset();
		_impl->gpuTimingSampleCount = 0;
	}
}

}

#else

namespace Magpie {

struct LaminarOpticalFlowProvider::Impl {
	OpticalFlowInitializationError initializationError =
		OpticalFlowInitializationError::ProviderUnavailable;
};

LaminarOpticalFlowProvider::LaminarOpticalFlowProvider(
	OpticalFlowMethod method,
	LaminarOpticalFlowQuality quality
) : _method(method), _quality(quality), _impl(std::make_unique<Impl>()) {}

LaminarOpticalFlowProvider::~LaminarOpticalFlowProvider() = default;

bool LaminarOpticalFlowProvider::Initialize(
	DeviceResources&, FrameGuidanceExtent
) noexcept {
	return false;
}

bool LaminarOpticalFlowProvider::BeginFrame(
	const FrameGuidanceFrame&, MotionVectorProviderOutput&
) noexcept {
	return false;
}

void LaminarOpticalFlowProvider::Reset(FrameGuidanceResetReason) noexcept {}

bool LaminarOpticalFlowProvider::Resize(FrameGuidanceExtent) noexcept {
	return false;
}

OpticalFlowInitializationError
LaminarOpticalFlowProvider::InitializationError() const noexcept {
	return _impl->initializationError;
}

double LaminarOpticalFlowProvider::LastGpuMilliseconds() const noexcept {
	return -1.0;
}

uint64_t LaminarOpticalFlowProvider::LastGpuSampleCount() const noexcept {
	return 0;
}

void LaminarOpticalFlowProvider::SetTimingEnabled(bool enabled) noexcept {
	_timingEnabled = enabled;
}

}

#endif
