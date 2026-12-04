#include "pch.h"
#include "NvidiaVfxFrameGenerator.h"
#include "NvidiaVfxRuntime.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "Logger.h"
#ifdef MP_ENABLE_NVIDIA_VFX
#include <nvVFXVideoFrameGeneration.h>
#endif

namespace Magpie {
#ifdef MP_ENABLE_NVIDIA_VFX
struct NvidiaVfxFrameGenerator::Impl {
	struct CudaEventTimingRing {
		using EventCreateFn = int(WINAPI*)(void**, unsigned);
		using EventDestroyFn = int(WINAPI*)(void*);
		using EventRecordFn = int(WINAPI*)(void*, void*);
		using EventQueryFn = int(WINAPI*)(void*);
		using EventElapsedFn = int(WINAPI*)(float*, void*, void*);

		struct Slot {
			void* start = nullptr;
			void* end = nullptr;
			bool pending = false;
		};

		std::array<Slot, 8> slots{};
		std::array<double, 8> samples{};
		uint32_t sampleCount = 0;
		uint32_t sampleNext = 0;
		EventCreateFn createFn = nullptr;
		EventDestroyFn destroyFn = nullptr;
		EventRecordFn recordFn = nullptr;
		EventQueryFn queryFn = nullptr;
		EventElapsedFn elapsedFn = nullptr;

		void Resolve() noexcept {
			if (createFn) return;
			HMODULE nvcuda = GetModuleHandleW(L"nvcuda.dll");
			if (!nvcuda) return;
			createFn = reinterpret_cast<EventCreateFn>(GetProcAddress(nvcuda, "cuEventCreate"));
			destroyFn = reinterpret_cast<EventDestroyFn>(GetProcAddress(nvcuda, "cuEventDestroy_v2"));
			recordFn = reinterpret_cast<EventRecordFn>(GetProcAddress(nvcuda, "cuEventRecord"));
			queryFn = reinterpret_cast<EventQueryFn>(GetProcAddress(nvcuda, "cuEventQuery"));
			elapsedFn = reinterpret_cast<EventElapsedFn>(GetProcAddress(nvcuda, "cuEventElapsedTime"));
		}

		void Destroy() noexcept {
			if (!destroyFn) return;
			for (auto& slot : slots) {
				if (slot.start) { destroyFn(slot.start); slot.start = nullptr; }
				if (slot.end) { destroyFn(slot.end); slot.end = nullptr; }
				slot.pending = false;
			}
		}

		void Poll() noexcept {
			if (!queryFn || !elapsedFn) return;
			for (auto& slot : slots) {
				if (!slot.pending) continue;
				const int ready = queryFn(slot.end);
				if (ready == 600) continue; // CUDA_ERROR_NOT_READY: non-blocking poll
				slot.pending = false;
				float elapsedMs = 0.0f;
				if (ready == 0 && elapsedFn(&elapsedMs, slot.start, slot.end) == 0 &&
					std::isfinite(elapsedMs) && elapsedMs >= 0.0f && elapsedMs < 250.0f) {
					samples[sampleNext] = double(elapsedMs);
					sampleNext = (sampleNext + 1) % uint32_t(samples.size());
					if (sampleCount < uint32_t(samples.size())) ++sampleCount;
				}
			}
		}

		int Begin(CUstream stream) noexcept {
			Resolve();
			Poll();
			if (!createFn || !destroyFn || !recordFn || !queryFn || !elapsedFn) return -1;
			for (size_t i = 0; i < slots.size(); ++i) {
				auto& slot = slots[i];
				if (slot.pending) continue;
				if (!slot.start && (createFn(&slot.start, 0) != 0 || createFn(&slot.end, 0) != 0)) {
					if (slot.start) { destroyFn(slot.start); slot.start = nullptr; }
					if (slot.end) { destroyFn(slot.end); slot.end = nullptr; }
					return -1;
				}
				if (recordFn(slot.start, stream) != 0) return -1;
				return int(i);
			}
			return -1;
		}

		void End(int ticket, CUstream stream) noexcept {
			if (ticket < 0 || !recordFn) return;
			auto& slot = slots[size_t(ticket)];
			if (recordFn(slot.end, stream) == 0) {
				slot.pending = true;
			}
		}

		double TrimmedMeanMs() const noexcept {
			if (sampleCount == 0) return 0.0;
			double sum = 0.0, minVal = samples[0], maxVal = samples[0];
			for (uint32_t i = 0; i < sampleCount; ++i) {
				sum += samples[i];
				if (samples[i] < minVal) minVal = samples[i];
				if (samples[i] > maxVal) maxVal = samples[i];
			}
			return sampleCount >= 4
				? (sum - minVal - maxVal) / double(sampleCount - 2)
				: sum / double(sampleCount);
		}
	};

	~Impl() {
		NvidiaVfxContextScope scope(session.Context());
		if (scope) {
			session.Synchronize();
			vfgGpuTiming.Destroy();
		}
	}

	static constexpr size_t MAX_GENERATED_SLOTS = 7;
	NvidiaVfxSession session;
	CudaEventTimingRing vfgGpuTiming;
	DeviceResources* resources = nullptr;
	std::array<winrt::com_ptr<ID3D11Texture2D>, MAX_GENERATED_SLOTS> generated{};
	NvidiaVfxFrameIdentity previousIdentity{};
	bool hasPrevious = false;
	bool currentUsesInput = true;
	uint32_t consecutiveFailures = 0;
	NvidiaVfxFrameMeasurements measurements;
	NvidiaVfxD3dTimings comparisonTimings;
	std::atomic<float> lastGpuMs{ 0.0f };
	std::atomic<uint32_t> lastGeneratedCount{ 0 };
};
#else
struct NvidiaVfxFrameGenerator::Impl {};
#endif

NvidiaVfxFrameGenerator::NvidiaVfxFrameGenerator() = default;
NvidiaVfxFrameGenerator::~NvidiaVfxFrameGenerator() = default;
bool NvidiaVfxFrameGenerator::Initialize(DeviceResources& resources, ID3D11Texture2D* input,
	const NvidiaVfxFrameGenerationSettings& settings) noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!input || !NvidiaVfxFrameGenerationSettingsValid(settings)) return false;
	D3D11_TEXTURE2D_DESC td{}; input->GetDesc(&td);
	if ((td.Format != DXGI_FORMAT_R8G8B8A8_UNORM && td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) || td.SampleDesc.Count != 1) {
		Logger::Get().Error("Nvidia VFX VFG requires an SDR 8-bit stage; add HDR -> SDR before it"); return false;
	}
	// NvCVImage constructors call their proxy, so establish app-local loading first.
	if (!LoadNvidiaVfxRuntime(L"nvVFXVideoFrameGeneration.dll", true)) return false;
	auto candidate = std::make_unique<Impl>();
	if (!candidate->session.Initialize(resources, L"nvVFXVideoFrameGeneration.dll")) return false;
	const auto& cuda = candidate->session.Context();
	if (!((cuda.ComputeMajor() == 8 && cuda.ComputeMinor() == 9) || cuda.ComputeMajor() == 10 || cuda.ComputeMajor() == 12)) {
		Logger::Get().Error("Nvidia VFX VFG Windows x64 requires Ada or Blackwell on the selected rendering GPU"); return false;
	}
	NvidiaVfxContextScope scope(cuda);
	if (!scope) return false;
	// Unify on NVCV_RGBA so direct CUDA handoff works for both VSR/Upscale -> VFG
	// and VFG -> TrueHDR even when the D3D11 capture surface is BGRA8.
	for (auto* image : { &candidate->session.previous, &candidate->session.input, &candidate->session.output })
		if (!NvidiaVfxSucceeded(NvCVImage_Alloc(image, td.Width, td.Height, NVCV_RGBA, NVCV_U8,
			NVCV_INTERLEAVED, NVCV_GPU, 32), "VFG Alloc")) return false;
	NvVFX_Handle& effect = candidate->session.effect;
	if (!NvidiaVfxSucceeded(NvVFX_CreateEffect(NVVFX_FX_VIDEO_FRAME_GENERATION, &effect), "VFG CreateEffect") ||
		!NvidiaVfxSucceeded(NvVFX_SetCudaStream(effect, NVVFX_CUDA_STREAM, candidate->session.stream), "VFG SetCudaStream")) return false;
	const std::pair<const char*, uint32_t> parameters[]{
		{NVVFX_INPUT_WIDTH, td.Width}, {NVVFX_INPUT_HEIGHT, td.Height},
		{NVVFXVIDEOFRAMEGENERATION_MODE, settings.model},
		{NVVFXVIDEOFRAMEGENERATION_FRAME_MULTIPLIER, settings.multiplier},
		{NVVFXVIDEOFRAMEGENERATION_SHOT_CHANGE, 0},
		{NVVFXVIDEOFRAMEGENERATION_AUTOMATIC_SHOT_CHANGE_DETECTION_ENABLED, settings.automaticShotDetection ? 1u : 0u}
	};
	for (const auto& [key, value] : parameters)
		if (!NvidiaVfxSucceeded(NvVFX_SetU32(effect, key, value), "VFG SetParameter")) return false;
	if (!NvidiaVfxSucceeded(NvVFX_SetImage(effect, NVVFX_INPUT_IMAGE_0, &candidate->session.previous), "VFG previous") ||
		!NvidiaVfxSucceeded(NvVFX_SetImage(effect, NVVFX_INPUT_IMAGE_1, &candidate->session.input), "VFG current") ||
		!NvidiaVfxSucceeded(NvVFX_SetImage(effect, NVVFX_OUTPUT_IMAGE, &candidate->session.output), "VFG output") ||
		!NvidiaVfxSucceeded(NvVFX_Load(effect), "VFG Load")) return false;
	candidate->resources = &resources;
	const uint32_t generatedCount = std::min<uint32_t>(
		settings.multiplier > 1u ? settings.multiplier - 1u : 1u,
		static_cast<uint32_t>(candidate->generated.size()));
	for (uint32_t i = 0; i < generatedCount; ++i) {
		candidate->generated[i] = DirectXHelper::CreateTexture2D(resources.GetD3DDevice(), td.Format, td.Width, td.Height,
			D3D11_BIND_SHADER_RESOURCE);
		if (!candidate->generated[i]) return false;
	}
	_impl = std::move(candidate); _settings = settings;
	return true;
#else
	(void)resources; (void)input; (void)settings;
	Logger::Get().Error("Nvidia VFX VFG needs a build with VFX 1.3.0.0"); return false;
#endif
}
bool NvidiaVfxFrameGenerator::SupportsCudaInput(ID3D11Texture2D* source) const noexcept {
#if defined(MP_ENABLE_NVIDIA_VFX) && defined(MP_ENABLE_NVIDIA_VFX_CUDA_HANDOFF)
	if (!_impl || !source) return false;
	D3D11_TEXTURE2D_DESC desc{};
	source->GetDesc(&desc);
	return (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) &&
		desc.SampleDesc.Count == 1 &&
		desc.Width == _impl->session.input.width &&
		desc.Height == _impl->session.input.height;
#else
	(void)source;
	return false;
#endif
}
bool NvidiaVfxFrameGenerator::Draw(ID3D11Texture2D* input, NvidiaVfxFrameIdentity identity,
	bool newCapture, const Publish& publish, const PublishCuda& publishCuda,
	const NvidiaVfxCudaFrame* inputCuda) noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!_impl || !input) return false;
	if (!newCapture) return true;
	auto& s = _impl->session;
	NvidiaVfxContextScope scope(s.Context());
	if (!scope) { _impl->hasPrevious = false; return false; }
	// Only the roles move. Owning NvCVImage descriptors stay at stable addresses.
	auto& current = _impl->currentUsesInput ? s.input : s.previous;
	auto& previous = _impl->currentUsesInput ? s.previous : s.input;
	bool importedFromCuda = false;
	if (inputCuda && inputCuda->image && inputCuda->producer &&
		inputCuda->image->width == current.width &&
		inputCuda->image->height == current.height &&
		inputCuda->image->pixelFormat == current.pixelFormat &&
		inputCuda->image->componentType == NVCV_U8 &&
		inputCuda->image->gpuMem == NVCV_GPU) {
		if (!s.WaitFor(*inputCuda->producer)) {
			_impl->hasPrevious = false;
			return false;
		}
		const bool copied = s.CopyCudaImage(*inputCuda->image, current);
		// Enqueue reverse GPU fence even on copy failure so the producer never
		// overwrites its output while a partially submitted read is in flight.
		const bool released = inputCuda->producer->WaitFor(s);
		if (!released) s.Synchronize();
		if (!copied || !released) {
			_impl->hasPrevious = false;
			return false;
		}
		importedFromCuda = true;
	} else {
		if (!s.Import(input, current)) {
			_impl->hasPrevious = false;
			return false;
		}
	}
	const auto publishOutput = [&](ID3D11Texture2D* texture, NvCVImage& image, uint32_t index) {
		return publishCuda ? publishCuda({&image, &s}, index, _settings.multiplier) :
			publish(texture, index, _settings.multiplier);
	};
	const auto old = _impl->previousIdentity;
	const bool pair = _impl->hasPrevious && identity.frameId > old.frameId &&
		identity.captureSequence == old.captureSequence && identity.resourceGeneration == old.resourceGeneration &&
		identity.historyRevision == old.historyRevision;
	bool interpolationSucceeded = true;
	uint32_t frameGenerated = 0;
	const bool recordGpuTiming = _profilerEnabled || NativeBackendTiming::Enabled;
	if (pair && _impl->consecutiveFailures < 3) {
		interpolationSucceeded = NvidiaVfxSucceeded(NvVFX_SetImage(s.effect, NVVFX_INPUT_IMAGE_0, &previous), "VFG bind A") &&
			NvidiaVfxSucceeded(NvVFX_SetImage(s.effect, NVVFX_INPUT_IMAGE_1, &current), "VFG bind B") &&
			NvidiaVfxSucceeded(NvVFX_SetU32(s.effect, NVVFXVIDEOFRAMEGENERATION_SHOT_CHANGE, 0), "VFG clear ShotChange");
		for (uint32_t index = 1; interpolationSucceeded && index < _settings.multiplier; ++index) {
			const size_t generatedSlot = std::min<size_t>(index - 1u, _impl->generated.size() - 1u);
			ID3D11Texture2D* const generatedTexture = _impl->generated[generatedSlot].get();
			const int timingTicket = recordGpuTiming ? _impl->vfgGpuTiming.Begin(s.stream) : -1;
			interpolationSucceeded = NvidiaVfxSucceeded(NvVFX_SetU32(s.effect, NVVFXVIDEOFRAMEGENERATION_FRAME_INDEX, index), "VFG FrameIndex") &&
				s.Run("VFG Run");
			if (interpolationSucceeded && timingTicket >= 0) {
				_impl->vfgGpuTiming.End(timingTicket, s.stream);
			}
			// Keep async GPU-ordered publishing without blocking CPU readback;
			// VFG's built-in automatic shot-change detector already outputs clean frames on cuts.
			if (interpolationSucceeded && !publishCuda)
				interpolationSucceeded = s.Export(s.output, generatedTexture);
			if (interpolationSucceeded) {
				++frameGenerated;
			}
			if (!interpolationSucceeded) break;
			if (!publishOutput(generatedTexture, s.output, index)) { _impl->hasPrevious = false; return false; }
			if constexpr (NativeBackendTiming::Enabled) ++_impl->measurements.generatedOutputs;
		}
	}
	if (!interpolationSucceeded) {
		++_impl->consecutiveFailures;
		Logger::Get().Warn("Nvidia VFX VFG failed; publishing the real frame through the same post-processing stage");
	} else if (pair && _impl->consecutiveFailures < 3) _impl->consecutiveFailures = 0;
	if (frameGenerated > 0 && interpolationSucceeded) {
		if (recordGpuTiming) {
			_impl->vfgGpuTiming.Poll();
			const double perSubFrameMs = _impl->vfgGpuTiming.TrimmedMeanMs();
			if (perSubFrameMs > 0.0) {
				_impl->lastGpuMs.store(static_cast<float>(perSubFrameMs * double(frameGenerated)), std::memory_order_relaxed);
			}
		}
		_impl->lastGeneratedCount.store(frameGenerated, std::memory_order_relaxed);
	}
	if (importedFromCuda && !publishCuda) {
		if (!s.Export(current, input)) {
			_impl->hasPrevious = false;
			return false;
		}
	}
	if (!publishOutput(input, current, _settings.multiplier)) { _impl->hasPrevious = false; return false; }
	if constexpr (NativeBackendTiming::Enabled) ++_impl->measurements.realOutputs;
	// B becomes the next A without a full-image copy. The other allocation is
	// reused only after this group's outputs have been consumed by publication.
	_impl->currentUsesInput = !_impl->currentUsesInput;
	_impl->previousIdentity = identity; _impl->hasPrevious = interpolationSucceeded;
	return true;
#else
	(void)input; (void)identity; (void)newCapture; (void)publish; (void)publishCuda; (void)inputCuda; return false;
#endif
}
NvidiaVfxFrameMeasurements NvidiaVfxFrameGenerator::TakeMeasurements() noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!_impl || !NativeBackendTiming::Enabled) return {};
	auto result = std::exchange(_impl->measurements, {});
	result.runtime = _impl->session.TakeMeasurements();
	result.comparisonGpu = _impl->comparisonTimings.Take(_impl->resources->GetD3DDC());
	return result;
#else
	return {};
#endif
}
bool NvidiaVfxFrameGenerator::ApplyModel(DeviceResources& resources, ID3D11Texture2D* input, uint32_t model) noexcept {
	if (!NvidiaVfxVfgModelValid(float(model))) return false;
	auto settings = _settings; settings.model = model;
	return Initialize(resources, input, settings);
}
void NvidiaVfxFrameGenerator::RequestHistoryReset() noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (_impl) { _impl->hasPrevious = false; _impl->consecutiveFailures = 0; }
#endif
}
bool NvidiaVfxFrameGenerator::Drain() noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	if (!_impl) return true;
	NvidiaVfxContextScope scope(_impl->session.Context()); return scope && _impl->session.Synchronize();
#else
	return true;
#endif
}
float NvidiaVfxFrameGenerator::LastGpuMilliseconds() const noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	return _impl ? _impl->lastGpuMs.load(std::memory_order_relaxed) : 0.0f;
#else
	return 0.0f;
#endif
}
uint32_t NvidiaVfxFrameGenerator::LastGeneratedCount() const noexcept {
#ifdef MP_ENABLE_NVIDIA_VFX
	return _impl ? _impl->lastGeneratedCount.load(std::memory_order_relaxed) : 0u;
#else
	return 0u;
#endif
}
}
