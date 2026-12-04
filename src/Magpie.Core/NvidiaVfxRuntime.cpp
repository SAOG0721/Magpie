#include "pch.h"
#include "NvidiaVfxRuntime.h"
#include "DeviceResources.h"
#include "Logger.h"
#include "StrHelper.h"
#include "Win32Helper.h"
#include "ScalingWindow.h"
#include <atomic>
#include <condition_variable>
#include <thread>
#include <mutex>
#include <unordered_map>

#if defined(MP_ENABLE_RTX_VIDEO_DENOISE) || defined(MP_ENABLE_NVIDIA_VFX)
// Used by the SDK's proxy loader; the application path is selected explicitly.
char* g_nvVFXSDKPath = nullptr;
namespace Magpie {

namespace {
struct D3DTextureInteropKey {
	void* cudaContext = nullptr;
	ID3D11Texture2D* texture = nullptr;
	bool operator==(const D3DTextureInteropKey&) const noexcept = default;
};
struct D3DTextureInteropKeyHash {
	size_t operator()(const D3DTextureInteropKey& k) const noexcept {
		return std::hash<void*>{}(k.cudaContext) ^ (std::hash<ID3D11Texture2D*>{}(k.texture) * 0x9e3779b97f4a7c15ULL);
	}
};
std::mutex g_d3dInteropRegistryMutex;
std::unordered_map<D3DTextureInteropKey, NvidiaVfxSession*, D3DTextureInteropKeyHash> g_d3dInteropRegistry;
}

struct NvidiaVfxDiagnosticState {
	std::mutex mutex;
	uint64_t session = 0;
	uint32_t run = 0;
	std::string feature;
	std::atomic<uint64_t> call{ 0 }, revision{ 0 }, frame{ 0 };
	std::atomic<uint32_t> thread{ 0 };
	std::atomic<const char*> operation{ nullptr };
	std::atomic<ULONGLONG> started{ 0 }, lastWarning{ 0 };
	std::atomic<bool> lifecycle{ false };
	uint32_t callDepth = 0;
	int nestedStatus = 0;
};

// Observe SDK calls from a separate thread. The observer only records a slow
// stage; it never interrupts the SDK or frees resources still in use.
class NvidiaVfxDiagnosticMonitor {
public:
	static NvidiaVfxDiagnosticMonitor& Get() noexcept {
		static NvidiaVfxDiagnosticMonitor value;
		return value;
	}
	std::shared_ptr<NvidiaVfxDiagnosticState> Create() noexcept {
		auto state = std::make_shared<NvidiaVfxDiagnosticState>();
		std::scoped_lock lock(_mutex);
		state->session = ++_nextSession;
		_states.push_back(state);
		return state;
	}
private:
	NvidiaVfxDiagnosticMonitor() : _thread([this](std::stop_token stop) {
		while (!stop.stop_requested()) {
			std::vector<std::shared_ptr<NvidiaVfxDiagnosticState>> states;
			{
				std::unique_lock lock(_mutex);
				_wake.wait_for(lock, std::chrono::milliseconds(500), [&] { return stop.stop_requested(); });
				if (stop.stop_requested()) break;
				std::erase_if(_states, [](const auto& state) { return state.expired(); });
				for (const auto& weak : _states) if (auto state = weak.lock()) states.push_back(std::move(state));
			}
			for (const auto& state : states) {
				const char* op = state->operation.load(std::memory_order_acquire);
				if (!op) continue;
				const auto now = GetTickCount64();
				const auto started = state->started.load(std::memory_order_relaxed);
				const auto lastWarning = state->lastWarning.load(std::memory_order_relaxed);
				if (now - started < 2000 || (lastWarning && now - lastWarning < 5000)) continue;
				std::scoped_lock lock(state->mutex);
				op = state->operation.load(std::memory_order_acquire);
				if (!op) continue;
				state->lastWarning.store(now, std::memory_order_relaxed);
				Logger::Get().Warn(fmt::format(
					"Nvidia VFX stage still active: run={} session={} feature={} call={} revision={} frame={} thread={} stage={} elapsedMs={}",
					state->run, state->session, state->feature,
					state->call.load(std::memory_order_relaxed),
					state->revision.load(std::memory_order_relaxed),
					state->frame.load(std::memory_order_relaxed),
					state->thread.load(std::memory_order_relaxed), op, now - started));
				Logger::Get().Flush();
			}
		}
	}) {}
	~NvidiaVfxDiagnosticMonitor() {
		_thread.request_stop(); _wake.notify_all(); _thread.join();
	}
	std::mutex _mutex;
	std::condition_variable _wake;
	std::vector<std::weak_ptr<NvidiaVfxDiagnosticState>> _states;
	uint64_t _nextSession = 0;
	std::jthread _thread;
};

static void BeginVfxCall(const std::shared_ptr<NvidiaVfxDiagnosticState>& state,
	const char* operation, bool lifecycle) noexcept {
	if (!state) return;
	if (state->callDepth++ > 0) return;
	state->nestedStatus = 0;
	const auto now = GetTickCount64();
	const auto tid = GetCurrentThreadId();
	const auto callId = state->call.fetch_add(1, std::memory_order_relaxed) + 1;
	state->started.store(now, std::memory_order_relaxed);
	state->lastWarning.store(0, std::memory_order_relaxed);
	state->lifecycle.store(lifecycle, std::memory_order_relaxed);
	state->thread.store(tid, std::memory_order_relaxed);
	state->operation.store(operation, std::memory_order_release);
	if (lifecycle) {
		std::scoped_lock lock(state->mutex);
		Logger::Get().Info(fmt::format("Nvidia VFX enter: run={} session={} feature={} call={} revision={} frame={} thread={} stage={}",
			state->run, state->session, state->feature, callId,
			state->revision.load(std::memory_order_relaxed),
			state->frame.load(std::memory_order_relaxed), tid, operation));
		Logger::Get().Flush();
	}
}
static void EndVfxCall(const std::shared_ptr<NvidiaVfxDiagnosticState>& state, int status) noexcept {
	if (!state) return;
	if (state->callDepth == 0) return;
	if (--state->callDepth > 0) {
		if (status != 0 && state->nestedStatus == 0) state->nestedStatus = status;
		return;
	}
	if (status == 0 && state->nestedStatus != 0) status = state->nestedStatus;
	const char* op = state->operation.exchange(nullptr, std::memory_order_acq_rel);
	const auto elapsed = GetTickCount64() - state->started.load(std::memory_order_relaxed);
	if (state->lifecycle.load(std::memory_order_relaxed) || status != 0 || elapsed >= 500) {
		std::scoped_lock lock(state->mutex);
		Logger::Get().Info(fmt::format("Nvidia VFX exit: run={} session={} feature={} call={} revision={} frame={} stage={} status={} elapsedMs={}",
			state->run, state->session, state->feature,
			state->call.load(std::memory_order_relaxed),
			state->revision.load(std::memory_order_relaxed),
			state->frame.load(std::memory_order_relaxed),
			op ? op : "unknown", status, elapsed));
	}
}
template<class Fn> static auto TraceVfxContext(const std::shared_ptr<NvidiaVfxDiagnosticState>& state,
	const char* operation, Fn&& fn) noexcept {
	BeginVfxCall(state, operation, true);
	const auto status = fn();
	EndVfxCall(state, int(status));
	return status;
}

bool NvidiaVfxSucceeded(NvCV_Status status, std::string_view operation) noexcept {
	if (status == NVCV_SUCCESS) return true;
	const char* message = NvCV_GetErrorStringFromCode(status);
	Logger::Get().Error(fmt::format("Nvidia VFX {} failed: {} ({})", operation, message ? message : "unknown", int(status)));
	return false;
}
static HMODULE LoadVfxModule(const std::filesystem::path& directory, const wchar_t* name) noexcept {
	const auto expected = directory / name;
	HMODULE module = GetModuleHandleW(name);
	if (!module) module = LoadLibraryExW(expected.c_str(), nullptr,
		LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!module) { Logger::Get().Win32Error(fmt::format("Nvidia VFX component missing or cannot load: {}", StrHelper::UTF16ToUTF8(expected.native()))); return nullptr; }
	wchar_t path[32768]{};
	const auto size = GetModuleFileNameW(module, path, ARRAYSIZE(path));
	if (!size || size >= ARRAYSIZE(path) || _wcsicmp(path, expected.c_str()) != 0) {
		Logger::Get().Error(fmt::format("Nvidia VFX DLL path mismatch: {}", StrHelper::UTF16ToUTF8(name)));
		return nullptr;
	}
	// Proxy functions cache addresses for process lifetime. Keep verified module
	// references for the same lifetime rather than unloading under cached pointers.
	return module;
}
bool LoadNvidiaVfxRuntime(const wchar_t* featureLibrary, bool requireVersion13) noexcept {
	const auto directory = Win32Helper::GetExePath().parent_path();
	SetEnvironmentVariableW(L"NV_VIDEO_EFFECTS_PATH", L"USE_APP_PATH");
	if ((!GetModuleHandleW(L"nvcuda.dll") && !LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) ||
		!LoadVfxModule(directory, L"nvngxruntime.dll") || !LoadVfxModule(directory, L"NVCVImage.dll") ||
		!LoadVfxModule(directory, L"NVVideoEffects.dll")) return false;
	if (_wcsicmp(featureLibrary, L"nvVFXVideoSuperRes.dll") == 0 && !LoadVfxModule(directory, L"nvngx_vsr.dll")) return false;
	if (_wcsicmp(featureLibrary, L"nvVFXTrueHDR.dll") == 0 && !LoadVfxModule(directory, L"nvngx_truehdr.dll")) return false;
	if (!LoadVfxModule(directory, featureLibrary)) return false;
	unsigned version = 0;
	if (!NvidiaVfxSucceeded(NvVFX_GetVersion(&version), "GetVersion")) return false;
	if (requireVersion13 && version != 0x01030000u) {
		Logger::Get().Error(fmt::format("Nvidia VFX requires matched Core 1.3.0.0; loaded 0x{:08X}", version));
		return false;
	}
	Logger::Get().Info(fmt::format("Nvidia VFX runtime: version=0x{:08X} feature={}", version, StrHelper::UTF16ToUTF8(featureLibrary)));
	return true;
}

template<class Fn> static Fn CudaFunction(const char* name) noexcept {
	static HMODULE nvcuda = GetModuleHandleW(L"nvcuda.dll");
	if (!nvcuda) nvcuda = GetModuleHandleW(L"nvcuda.dll");
	return nvcuda ? reinterpret_cast<Fn>(GetProcAddress(nvcuda, name)) : nullptr;
}
using CudaInitFn = int(WINAPI*)(unsigned);
using CudaD3DDeviceFn = int(WINAPI*)(int*, IDXGIAdapter*);
using CudaRetainFn = int(WINAPI*)(void**, int);
using CudaReleaseFn = int(WINAPI*)(int);
using CudaPushFn = int(WINAPI*)(void*);
using CudaPopFn = int(WINAPI*)(void**);
using CudaAttributeFn = int(WINAPI*)(int*, int, int);
using CudaEventCreateFn = int(WINAPI*)(void**, unsigned);
using CudaEventDestroyFn = int(WINAPI*)(void*);
using CudaEventRecordFn = int(WINAPI*)(void*, void*);
using CudaEventQueryFn = int(WINAPI*)(void*);
using CudaEventSynchronizeFn = int(WINAPI*)(void*);
using CudaEventElapsedFn = int(WINAPI*)(float*, void*, void*);
using CudaStreamWaitEventFn = int(WINAPI*)(void*, void*, unsigned);

struct CudaHotProcs {
	CudaPushFn push = CudaFunction<CudaPushFn>("cuCtxPushCurrent_v2");
	CudaPopFn pop = CudaFunction<CudaPopFn>("cuCtxPopCurrent_v2");
	CudaEventCreateFn eventCreate = CudaFunction<CudaEventCreateFn>("cuEventCreate");
	CudaEventDestroyFn eventDestroy = CudaFunction<CudaEventDestroyFn>("cuEventDestroy_v2");
	CudaEventRecordFn eventRecord = CudaFunction<CudaEventRecordFn>("cuEventRecord");
	CudaEventQueryFn eventQuery = CudaFunction<CudaEventQueryFn>("cuEventQuery");
	CudaEventSynchronizeFn eventSynchronize = CudaFunction<CudaEventSynchronizeFn>("cuEventSynchronize");
	CudaStreamWaitEventFn streamWaitEvent = CudaFunction<CudaStreamWaitEventFn>("cuStreamWaitEvent");
};
static const CudaHotProcs& GetCudaHotProcs() noexcept {
	static const CudaHotProcs procs;
	return procs;
}

#ifdef MP_ENABLE_NVIDIA_VFX_ASYNC
static constexpr bool VfxAsyncEnabled = true;
#else
static constexpr bool VfxAsyncEnabled = false;
#endif

class NvidiaVfxCudaTimings {
public:
	~NvidiaVfxCudaTimings() {
		if (!_destroy) return;
		for (auto& slot : _slots) {
			if (slot.start) _destroy(slot.start);
			if (slot.end) _destroy(slot.end);
		}
	}
	int Begin(NvidiaVfxStageMeasurements& stage, CUstream stream) noexcept {
		Poll();
		if (!_create || !_destroy || !_record || !_query || !_elapsed) { ++stage.gpuSkipped; return -1; }
		for (size_t i = 0; i < _slots.size(); ++i) {
			auto& slot = _slots[i];
			if (slot.pending || slot.active) continue;
			if (!slot.start && (_create(&slot.start, 0) || _create(&slot.end, 0))) {
				if (slot.start) _destroy(slot.start);
				if (slot.end) _destroy(slot.end);
				slot = {}; ++stage.gpuSkipped; return -1;
			}
			if (_record(slot.start, stream)) { ++stage.gpuSkipped; return -1; }
			slot.stage = &stage; slot.active = true; return int(i);
		}
		++stage.gpuSkipped; return -1;
	}
	void End(int ticket, CUstream stream) noexcept {
		if (ticket < 0) return;
		auto& slot = _slots[size_t(ticket)]; slot.active = false;
		if (_record(slot.end, stream)) { ++slot.stage->gpuSkipped; return; }
		slot.pending = true;
	}
	void Poll() noexcept {
		if (!_query || !_elapsed) return;
		for (auto& slot : _slots) {
			if (!slot.pending) continue;
			const int ready = _query(slot.end);
			if (ready == 600) continue; // CUDA_ERROR_NOT_READY: never wait for timings.
			slot.pending = false; float elapsed = 0;
			if (ready || _elapsed(&elapsed, slot.start, slot.end)) { ++slot.stage->gpuSkipped; continue; }
			++slot.stage->gpuSamples; slot.stage->gpuSpanMs += elapsed;
		}
	}
private:
	struct Slot { void* start = nullptr; void* end = nullptr;
		NvidiaVfxStageMeasurements* stage = nullptr; bool active = false, pending = false; };
	std::array<Slot, 32> _slots;
	CudaEventCreateFn _create = CudaFunction<CudaEventCreateFn>("cuEventCreate");
	CudaEventDestroyFn _destroy = CudaFunction<CudaEventDestroyFn>("cuEventDestroy_v2");
	CudaEventRecordFn _record = CudaFunction<CudaEventRecordFn>("cuEventRecord");
	CudaEventQueryFn _query = CudaFunction<CudaEventQueryFn>("cuEventQuery");
	CudaEventElapsedFn _elapsed = CudaFunction<CudaEventElapsedFn>("cuEventElapsedTime");
};
NvidiaVfxSession::NvidiaVfxSession() : _diagnostics(NvidiaVfxDiagnosticMonitor::Get().Create()) {
	_context.Diagnostics(_diagnostics);
}
void NvidiaVfxSession::_BeginCall(const char* operation, bool lifecycle) noexcept { BeginVfxCall(_diagnostics, operation, lifecycle); }
void NvidiaVfxSession::_EndCall(int status) noexcept { EndVfxCall(_diagnostics, status); }
void NvidiaVfxSession::ParameterRevision(uint64_t revision) noexcept {
	_diagnostics->revision.store(revision, std::memory_order_relaxed);
}

bool NvidiaVfxCudaContext::Initialize(DeviceResources& resources) noexcept {
	if (_context) return false;
	const auto init = CudaFunction<CudaInitFn>("cuInit");
	const auto device = CudaFunction<CudaD3DDeviceFn>("cuD3D11GetDevice");
	const auto retain = CudaFunction<CudaRetainFn>("cuDevicePrimaryCtxRetain");
	const auto attribute = CudaFunction<CudaAttributeFn>("cuDeviceGetAttribute");
	if (!init || !device || !retain || !attribute ||
		TraceVfxContext(_diagnostics, "cuInit", [&] { return init(0); }) ||
		TraceVfxContext(_diagnostics, "cuD3D11GetDevice", [&] { return device(&_device, resources.GetGraphicsAdapter()); }) ||
		attribute(&_major, 75, _device) || attribute(&_minor, 76, _device) ||
		TraceVfxContext(_diagnostics, "cuDevicePrimaryCtxRetain", [&] { return retain(&_context, _device); })) {
		Logger::Get().Error("Nvidia VFX cannot select the CUDA device matching the D3D11 renderer");
		return false;
	}
	Logger::Get().Info(fmt::format("Nvidia VFX selected CUDA device={} compute={}.{}", _device, _major, _minor));
	return true;
}
NvidiaVfxCudaContext::~NvidiaVfxCudaContext() {
	if (_context) {
		const auto release = CudaFunction<CudaReleaseFn>("cuDevicePrimaryCtxRelease_v2");
		if (!release || TraceVfxContext(_diagnostics, "cuDevicePrimaryCtxRelease", [&] { return release(_device); }))
			Logger::Get().Error("Nvidia VFX CUDA primary context release failed");
	}
}
bool NvidiaVfxCudaContext::Push() const noexcept {
	const auto push = GetCudaHotProcs().push;
	return _context && push && push(_context) == 0;
}
void NvidiaVfxCudaContext::Pop() noexcept {
	void* context = nullptr;
	const auto pop = GetCudaHotProcs().pop;
	if (!pop || pop(&context)) Logger::Get().Error("Nvidia VFX CUDA context pop failed");
}
bool NvidiaVfxSession::Initialize(DeviceResources& resources, const wchar_t* library) noexcept {
	{
		std::scoped_lock lock(_diagnostics->mutex);
		_diagnostics->run = ScalingWindow::RunId();
		_diagnostics->feature = StrHelper::UTF16ToUTF8(library);
	}
	if (!LoadNvidiaVfxRuntime(library, true) || !_context.Initialize(resources)) return false;
	NvidiaVfxContextScope scope(_context);
	_synchronize = reinterpret_cast<SynchronizeFn>(GetProcAddress(GetModuleHandleW(L"NVVideoEffects.dll"), "NvVFX_CudaStreamSynchronize"));
	if constexpr (NativeBackendTiming::Enabled) _timings = std::make_unique<NvidiaVfxCudaTimings>();
	return scope && _synchronize && NvidiaVfxSucceeded(Call("CudaStreamCreate", [&] { return NvVFX_CudaStreamCreate(&stream); }, true), "CudaStreamCreate");
}
NvidiaVfxSession::~NvidiaVfxSession() {
	auto purgeRegistry = wil::scope_exit([this] {
		std::scoped_lock lock(g_d3dInteropRegistryMutex);
		std::erase_if(g_d3dInteropRegistry, [this](const auto& entry) {
			return entry.second == this;
		});
	});
	NvidiaVfxContextScope scope(_context);
	if (!scope) return;
	if (stream && !Synchronize()) Logger::Get().Warn("Nvidia VFX teardown synchronization failed; releasing failed session on its owner thread");
	_timings.reset();
	const auto destroyEvent = CudaFunction<CudaEventDestroyFn>("cuEventDestroy_v2");
	if (_readyEvent) {
		if (destroyEvent) destroyEvent(_readyEvent);
		_readyEvent = nullptr;
	}
	for (void*& ev : _inFlightEvents) {
		if (ev) {
			if (destroyEvent) destroyEvent(ev);
			ev = nullptr;
		}
	}
	for (bool& rec : _inFlightRecorded) rec = false;
	_inFlightSlot = 0;
	if (effect) { Call("DestroyEffect", [&] { NvVFX_DestroyEffect(effect); }, true); effect = nullptr; }
	const std::pair<const char*, NvCVImage*> images[] = {
		{"DeallocInput", &input}, {"DeallocPrevious", &previous}, {"DeallocOutput", &output},
		{"UnregisterInputD3D", &_inputD3D}, {"DeallocTemporary", &_temporary},
		{"DeallocInputBridge", &_inputBridge}, {"DeallocOutputBridge", &_outputBridge}
	};
	for (const auto& [name, image] : images) Call(name, [&] { NvCVImage_Dealloc(image); }, true);
	if (_inputTexture) {
		_ForgetD3DTexture(_inputTexture.get());
		_inputTexture = nullptr;
		_inputDesc = {};
	}
	_ClearOutputCache("UnregisterOutputD3D");
	if (stream) { Call("CudaStreamDestroy", [&] { NvVFX_CudaStreamDestroy(stream); }, true); stream = nullptr; }
}
bool NvidiaVfxSession::Synchronize() noexcept {
	const auto started = NativeBackendTiming::Now();
	const bool success = _synchronize && NvidiaVfxSucceeded(Call("CudaStreamSynchronize", [&] { return _synchronize(stream); }), "CudaStreamSynchronize");
	if (success) {
		for (bool& rec : _inFlightRecorded) rec = false;
	}
	if constexpr (NativeBackendTiming::Enabled) {
		++_measurements.synchronizeCalls;
		_measurements.synchronizeCpuMs += NativeBackendTiming::ElapsedMilliseconds(started);
		if (_timings) _timings->Poll();
	}
	return success;
}
bool NvidiaVfxSession::Run(std::string_view operation) noexcept {
	constexpr uint32_t inFlightDepth = 3u;
	if constexpr (VfxAsyncEnabled) {
		const auto& procs = GetCudaHotProcs();
		if (_readyEvent && procs.eventQuery) {
			const int status = procs.eventQuery(_readyEvent);
			if (status != 0 && status != 600) {
				Logger::Get().Error(fmt::format("Nvidia VFX asynchronous CUDA work failed: {}", status)); return false;
			}
		}
		if (_inFlightRecorded[_inFlightSlot]) {
			if (!procs.eventSynchronize) {
				Logger::Get().Error("Nvidia VFX asynchronous in-flight throttle unavailable"); return false;
			}
			const int status = procs.eventSynchronize(_inFlightEvents[_inFlightSlot]);
			if (status != 0) {
				Logger::Get().Error(fmt::format("Nvidia VFX asynchronous CUDA in-flight wait failed: {}", status)); return false;
			}
			_inFlightRecorded[_inFlightSlot] = false;
		}
	}
	const auto started = NativeBackendTiming::Now();
	const int ticket = _timings ? _timings->Begin(_measurements.inference, stream) : -1;
	const bool first = _diagnostics->frame.fetch_add(1, std::memory_order_relaxed) == 0;
	bool success = NvidiaVfxSucceeded(Call("Run", [&] { return NvVFX_Run(effect, VfxAsyncEnabled ? 1 : 0); }, first), operation);
	if constexpr (VfxAsyncEnabled) {
		const auto& procs = GetCudaHotProcs();
		if (!procs.eventCreate || !procs.eventRecord || (!_readyEvent && procs.eventCreate(&_readyEvent, 2)) || procs.eventRecord(_readyEvent, stream)) {
			Logger::Get().Error("Nvidia VFX asynchronous completion event failed"); success = false;
		}
		if (success) {
			void*& slotEvent = _inFlightEvents[_inFlightSlot];
			if ((!slotEvent && procs.eventCreate(&slotEvent, 2)) || procs.eventRecord(slotEvent, stream)) {
				Logger::Get().Error("Nvidia VFX asynchronous in-flight event failed"); success = false;
			} else {
				_inFlightRecorded[_inFlightSlot] = true;
				_inFlightSlot = (_inFlightSlot + 1) % inFlightDepth;
			}
		}
	}
	if (_timings) _timings->End(ticket, stream);
	if constexpr (NativeBackendTiming::Enabled) {
		++_measurements.inference.cpuCalls;
		_measurements.inference.cpuMs += NativeBackendTiming::ElapsedMilliseconds(started);
		if (_timings) _timings->Poll();
	}
	return success;
}
bool NvidiaVfxSession::WaitFor(NvidiaVfxSession& producer) noexcept {
	if (&producer == this) return true;
	if (_context.Handle() != producer._context.Handle()) return false;
	const auto& procs = GetCudaHotProcs();
	if (!procs.eventCreate || !procs.eventRecord || !procs.streamWaitEvent ||
		(!producer._readyEvent && procs.eventCreate(&producer._readyEvent, 2)) ||
		procs.eventRecord(producer._readyEvent, producer.stream) || procs.streamWaitEvent(stream, producer._readyEvent, 0)) {
		Logger::Get().Error("Nvidia VFX cross-stream input/output dependency failed"); return false;
	}
	return true;
}
NvidiaVfxRuntimeMeasurements NvidiaVfxSession::TakeMeasurements() noexcept {
	if constexpr (!NativeBackendTiming::Enabled) return {};
	NvidiaVfxContextScope scope(_context);
	if (scope && _timings) _timings->Poll();
	return std::exchange(_measurements, {});
}
NvidiaVfxSession::OutputD3DCacheEntry* NvidiaVfxSession::_FindOutputCache(ID3D11Texture2D* texture) noexcept {
	for (size_t i = 0; i < OutputD3DCacheCapacity; ++i) {
		if (_outputCache[i].texture.get() == texture) return &_outputCache[i];
	}
	return nullptr;
}
void NvidiaVfxSession::_ClearOutputCache(const char* unregisterStage) noexcept {
	for (size_t i = 0; i < OutputD3DCacheCapacity; ++i) {
		if (!_outputCache[i].texture) continue;
		ID3D11Texture2D* const tex = _outputCache[i].texture.get();
		Call(unregisterStage, [&] { NvCVImage_Dealloc(&_outputCache[i].d3dImage); }, true);
		_outputCache[i].texture = nullptr;
		_outputCache[i].desc = {};
		_ForgetD3DTexture(tex);
	}
	_outputCacheCount = 0;
}
void NvidiaVfxSession::_ForgetD3DTexture(ID3D11Texture2D* texture) noexcept {
	if (!texture || !_context.Handle()) return;
	std::scoped_lock lock(g_d3dInteropRegistryMutex);
	const auto it = g_d3dInteropRegistry.find({ _context.Handle(), texture });
	if (it != g_d3dInteropRegistry.end() && it->second == this) {
		g_d3dInteropRegistry.erase(it);
	}
}
void NvidiaVfxSession::_ReleaseD3DTexture(ID3D11Texture2D* texture) noexcept {
	if (!texture) return;
	const bool hasInput = _inputTexture.get() == texture;
	bool hasOutput = false;
	for (size_t i = 0; i < OutputD3DCacheCapacity; ++i) {
		if (_outputCache[i].texture.get() == texture) {
			hasOutput = true;
			break;
		}
	}
	if (hasInput || hasOutput) {
		if (stream && !Synchronize()) {
			Logger::Get().Warn("Nvidia VFX interop handoff synchronization failed; releasing texture registration");
		}
		if (hasInput) {
			Call("UnregisterHandoffD3D", [&] { NvCVImage_Dealloc(&_inputD3D); }, true);
			_inputTexture = nullptr;
			_inputDesc = {};
		}
		if (hasOutput) {
			for (size_t i = 0; i < OutputD3DCacheCapacity; ++i) {
				if (_outputCache[i].texture.get() != texture) continue;
				Call("UnregisterHandoffD3D", [&] { NvCVImage_Dealloc(&_outputCache[i].d3dImage); }, true);
				_outputCache[i].texture = nullptr;
				_outputCache[i].desc = {};
				if (_outputCacheCount > 0) --_outputCacheCount;
			}
		}
	}
	_ForgetD3DTexture(texture);
}
bool NvidiaVfxSession::_ClaimD3DTexture(ID3D11Texture2D* texture) noexcept {
	if (!texture || !_context.Handle()) return false;
	const D3DTextureInteropKey key{ _context.Handle(), texture };
	NvidiaVfxSession* prevOwner = nullptr;
	{
		std::scoped_lock lock(g_d3dInteropRegistryMutex);
		if (const auto it = g_d3dInteropRegistry.find(key); it != g_d3dInteropRegistry.end()) {
			prevOwner = it->second;
		}
	}
	if (prevOwner) {
		prevOwner->_ReleaseD3DTexture(texture);
	}
	{
		std::scoped_lock lock(g_d3dInteropRegistryMutex);
		g_d3dInteropRegistry[key] = this;
	}
	return true;
}
NvidiaVfxSession::OutputD3DCacheEntry* NvidiaVfxSession::_BindOutputD3D(ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& desc) noexcept {
	if (auto* existing = _FindOutputCache(texture)) return existing;
	size_t slotIndex = OutputD3DCacheCapacity;
	for (size_t i = 0; i < OutputD3DCacheCapacity; ++i) {
		if (!_outputCache[i].texture) {
			slotIndex = i;
			break;
		}
	}
	if (slotIndex >= OutputD3DCacheCapacity) {
		if (!Synchronize()) return nullptr;
		_ClearOutputCache("UnregisterReboundD3D");
		slotIndex = 0;
	}
	if (!_ClaimD3DTexture(texture)) return nullptr;
	auto& slot = _outputCache[slotIndex];
	Logger::Get().Info(fmt::format("Nvidia VFX interop binding: output DXGI={} {}x{} texture={:#x} slot={}",
		uint32_t(desc.Format), desc.Width, desc.Height, uintptr_t(texture), slotIndex));
	if (!NvidiaVfxSucceeded(Call("InitFromD3D11Texture", [&] { return NvCVImage_InitFromD3D11Texture(&slot.d3dImage, texture); }, true), "InitFromD3D11Texture")) {
		NvCVImage_Dealloc(&slot.d3dImage);
		_ForgetD3DTexture(texture);
		return nullptr;
	}
	slot.texture.copy_from(texture);
	slot.desc = desc;
	++_outputCacheCount;
	return &slot;
}
bool NvidiaVfxSession::_PrepareD3D(ID3D11Texture2D* texture, NvCVImage& image, bool importing, bool& outConvert, NvCVImage*& outWrapper) noexcept {
	outWrapper = nullptr;
	if (!texture) return false;
	OutputD3DCacheEntry* cachedOutput = importing ? nullptr : _FindOutputCache(texture);
	D3D11_TEXTURE2D_DESC desc{};
	if (importing) {
		if (_inputTexture.get() == texture) {
			desc = _inputDesc;
		} else {
			texture->GetDesc(&desc);
		}
	} else if (cachedOutput) {
		desc = cachedOutput->desc;
	} else {
		texture->GetDesc(&desc);
	}
	const auto encoding = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ? NVCV_RGBA :
		desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ? NVCV_BGRA : NVCV_FORMAT_UNKNOWN;
	const auto component = NVCV_U8;
	const bool linearSdr = image.pixelFormat == NVCV_RGBA || image.pixelFormat == NVCV_BGRA;
	const bool textureSdr = encoding == NVCV_RGBA || encoding == NVCV_BGRA;
	const bool convert = image.pixelFormat != encoding;
	outConvert = convert;
	if (encoding == NVCV_FORMAT_UNKNOWN || desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1 ||
		image.width != desc.Width || image.height != desc.Height || image.componentType != component ||
		image.planar != NVCV_INTERLEAVED || image.gpuMem != NVCV_GPU || !image.pixels ||
		image.pixelBytes != 4 || image.pitch < int(uint64_t(desc.Width) * 4) ||
		(convert && !(linearSdr && textureSdr))) {
		Logger::Get().Error(fmt::format("Nvidia VFX {} image contract mismatch: DXGI={} {}x{} NvCV={}/{} layout={} pitch={} {}x{}",
			importing ? "import" : "export", uint32_t(desc.Format), desc.Width, desc.Height,
			int(image.pixelFormat), int(image.componentType), uint32_t(image.planar), image.pitch, image.width, image.height));
		return false;
	}
	NvCVImage* wrapper = nullptr;
	if (importing) {
		if (_inputTexture.get() != texture) {
			if (!Synchronize()) return false;
			ID3D11Texture2D* const prevInput = _inputTexture.get();
			Call("UnregisterReboundD3D", [&] { NvCVImage_Dealloc(&_inputD3D); }, true);
			_inputTexture = nullptr;
			_inputDesc = {};
			if (prevInput) _ForgetD3DTexture(prevInput);
			if (!_ClaimD3DTexture(texture)) return false;
			Logger::Get().Info(fmt::format("Nvidia VFX interop binding: input DXGI={} {}x{} texture={:#x}",
				uint32_t(desc.Format), desc.Width, desc.Height, uintptr_t(texture)));
			if (!NvidiaVfxSucceeded(Call("InitFromD3D11Texture", [&] { return NvCVImage_InitFromD3D11Texture(&_inputD3D, texture); }, true), "InitFromD3D11Texture")) {
				NvCVImage_Dealloc(&_inputD3D);
				_ForgetD3DTexture(texture);
				return false;
			}
			_inputTexture.copy_from(texture);
			_inputDesc = desc;
		}
		wrapper = &_inputD3D;
	} else {
		if (!cachedOutput) {
			cachedOutput = _BindOutputD3D(texture, desc);
			if (!cachedOutput) return false;
		}
		wrapper = &cachedOutput->d3dImage;
	}
	const bool valid = wrapper->width == desc.Width && wrapper->height == desc.Height && wrapper->pixelFormat == encoding &&
		wrapper->componentType == component && wrapper->planar == NVCV_INTERLEAVED &&
		wrapper->gpuMem == NVCV_CUDA_ARRAY && wrapper->pixelBytes == 4;
	if (!valid) {
		Logger::Get().Error("Nvidia VFX D3D wrapper does not match the texture encoding");
		return false;
	}
	auto& bridge = importing ? _inputBridge : _outputBridge;
	if (convert && (bridge.width != desc.Width || bridge.height != desc.Height || bridge.pixelFormat != encoding)) {
		if (!Synchronize()) return false;
		NvCVImage_Dealloc(&bridge);
		if (!NvidiaVfxSucceeded(NvCVImage_Alloc(&bridge, desc.Width, desc.Height, encoding, NVCV_U8,
			NVCV_INTERLEAVED, NVCV_GPU, 32), "Alloc color bridge")) return false;
	}
	outWrapper = wrapper;
	return true;
}

bool NvidiaVfxSession::ExecuteD3D11(ID3D11Texture2D* inputTex, ID3D11Texture2D* outputTex, std::string_view operation) noexcept {
	if (!inputTex || !outputTex || inputTex == outputTex) return false;
	bool convertIn = false;
	bool convertOut = false;
	NvCVImage* inputWrapper = nullptr;
	NvCVImage* outputWrapper = nullptr;
	if (!_PrepareD3D(inputTex, input, true, convertIn, inputWrapper) ||
		!_PrepareD3D(outputTex, output, false, convertOut, outputWrapper)) {
		return false;
	}
	const bool first = _diagnostics && _diagnostics->frame.load(std::memory_order_relaxed) == 0;
	bool ok = false;
	Call("ExecuteD3D11", [&]() -> int {
		bool inputMapped = false;
		bool outputMapped = false;
		bool unmapOk = true;
		int status = 0;
		auto record = [&](NvCV_Status s, std::string_view op) noexcept -> bool {
			if (NvidiaVfxSucceeded(s, op)) return true;
			if (status == 0) status = int(s);
			return false;
		};
		auto unmapGuard = wil::scope_exit([&] {
			if (outputMapped) {
				unmapOk &= record(NvCVImage_UnmapResource(outputWrapper, stream), "UnmapResource");
			}
			if (inputMapped) {
				unmapOk &= record(NvCVImage_UnmapResource(inputWrapper, stream), "UnmapResource");
			}
		});
		if (!record(NvCVImage_MapResource(inputWrapper, stream), "MapResource")) {
			return status;
		}
		inputMapped = true;
		if (!record(NvCVImage_MapResource(outputWrapper, stream), "MapResource")) {
			return status;
		}
		outputMapped = true;

		auto& inTransfer = convertIn ? _inputBridge : input;
		if (!record(NvCVImage_Transfer(inputWrapper, &inTransfer, 1.f, stream, &_temporary), "Transfer")) {
			return status;
		}
		if (convertIn && !record(NvCVImage_Transfer(&_inputBridge, &input, 1.f, stream, &_temporary), "Convert import encoding")) {
			return status;
		}
		if (!Run(operation)) {
			return status != 0 ? status : ((_diagnostics && _diagnostics->nestedStatus != 0) ? _diagnostics->nestedStatus : -1);
		}
		if (convertOut && !record(NvCVImage_Transfer(&output, &_outputBridge, 1.f, stream, &_temporary), "Convert export encoding")) {
			return status;
		}
		auto& outTransfer = convertOut ? _outputBridge : output;
		if (!record(NvCVImage_Transfer(&outTransfer, outputWrapper, 1.f, stream, &_temporary), "Transfer")) {
			return status;
		}
		unmapGuard.reset();
		ok = unmapOk && (VfxAsyncEnabled || Synchronize());
		if (!ok) {
			return status != 0 ? status : ((_diagnostics && _diagnostics->nestedStatus != 0) ? _diagnostics->nestedStatus : -1);
		}
		return status;
	}, first);
	return ok;
}

bool NvidiaVfxSession::_Transfer(ID3D11Texture2D* texture, NvCVImage& image, bool importing) noexcept {
	if (!texture) return false;
	OutputD3DCacheEntry* cachedOutput = importing ? nullptr : _FindOutputCache(texture);
	D3D11_TEXTURE2D_DESC desc{};
	if (importing) {
		if (_inputTexture.get() == texture) {
			desc = _inputDesc;
		} else {
			texture->GetDesc(&desc);
		}
	} else if (cachedOutput) {
		desc = cachedOutput->desc;
	} else {
		texture->GetDesc(&desc);
	}
	const auto encoding = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ? NVCV_RGBA :
		desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ? NVCV_BGRA : NVCV_FORMAT_UNKNOWN;
	const auto component = NVCV_U8;
	const bool linearSdr = image.pixelFormat == NVCV_RGBA || image.pixelFormat == NVCV_BGRA;
	const bool textureSdr = encoding == NVCV_RGBA || encoding == NVCV_BGRA;
	const bool convert = image.pixelFormat != encoding;
	if (encoding == NVCV_FORMAT_UNKNOWN || desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1 ||
		image.width != desc.Width || image.height != desc.Height || image.componentType != component ||
		image.planar != NVCV_INTERLEAVED || image.gpuMem != NVCV_GPU || !image.pixels ||
		image.pixelBytes != 4 || image.pitch < int(uint64_t(desc.Width) * 4) ||
		(convert && !(linearSdr && textureSdr))) {
		Logger::Get().Error(fmt::format("Nvidia VFX {} image contract mismatch: DXGI={} {}x{} NvCV={}/{} layout={} pitch={} {}x{}",
			importing ? "import" : "export", uint32_t(desc.Format), desc.Width, desc.Height,
			int(image.pixelFormat), int(image.componentType), uint32_t(image.planar), image.pitch, image.width, image.height));
		return false;
	}
	const auto started = NativeBackendTiming::Now();
	auto& stage = importing ? _measurements.importImage : _measurements.exportImage;
	const int ticket = _timings ? _timings->Begin(stage, stream) : -1;
	bool timingEnded = false;
	auto timing = wil::scope_exit([&] {
		if (_timings) { if (!timingEnded) _timings->End(ticket, stream); _timings->Poll(); }
		if constexpr (NativeBackendTiming::Enabled) {
			++stage.cpuCalls; stage.cpuMs += NativeBackendTiming::ElapsedMilliseconds(started);
		}
	});
	NvCVImage* wrapper = nullptr;
	if (importing) {
		if (_inputTexture.get() != texture) {
			if (!Synchronize()) return false;
			ID3D11Texture2D* const prevInput = _inputTexture.get();
			Call("UnregisterReboundD3D", [&] { NvCVImage_Dealloc(&_inputD3D); }, true);
			_inputTexture = nullptr;
			_inputDesc = {};
			if (prevInput) _ForgetD3DTexture(prevInput);
			if (!_ClaimD3DTexture(texture)) return false;
			Logger::Get().Info(fmt::format("Nvidia VFX interop binding: input DXGI={} {}x{} texture={:#x}",
				uint32_t(desc.Format), desc.Width, desc.Height, uintptr_t(texture)));
			if (!NvidiaVfxSucceeded(Call("InitFromD3D11Texture", [&] { return NvCVImage_InitFromD3D11Texture(&_inputD3D, texture); }, true), "InitFromD3D11Texture")) {
				NvCVImage_Dealloc(&_inputD3D);
				_ForgetD3DTexture(texture);
				return false;
			}
			_inputTexture.copy_from(texture);
			_inputDesc = desc;
		}
		wrapper = &_inputD3D;
	} else {
		if (!cachedOutput) {
			cachedOutput = _BindOutputD3D(texture, desc);
			if (!cachedOutput) return false;
		}
		wrapper = &cachedOutput->d3dImage;
	}
	const auto wrapperValid = [&] {
		return wrapper->width == desc.Width && wrapper->height == desc.Height && wrapper->pixelFormat == encoding &&
			wrapper->componentType == component && wrapper->planar == NVCV_INTERLEAVED &&
			wrapper->gpuMem == NVCV_CUDA_ARRAY && wrapper->pixelBytes == 4;
	};
	if (!wrapperValid()) {
		Logger::Get().Error("Nvidia VFX D3D wrapper does not match the texture encoding"); return false;
	}
	auto& bridge = importing ? _inputBridge : _outputBridge;
	if (convert && (bridge.width != desc.Width || bridge.height != desc.Height || bridge.pixelFormat != encoding)) {
		if (!Synchronize()) return false;
		NvCVImage_Dealloc(&bridge);
		if (!NvidiaVfxSucceeded(NvCVImage_Alloc(&bridge, desc.Width, desc.Height, encoding, NVCV_U8,
			NVCV_INTERLEAVED, NVCV_GPU, 32), "Alloc color bridge")) return false;
	}
	// Cross-encoding conversion is confined to linear GPU images. Mapped D3D
	// arrays only copy to/from a matching encoding, in either direction.
	if (convert && !importing && !NvidiaVfxSucceeded(
		Call("ConvertExportEncoding", [&] { return NvCVImage_Transfer(&image, &bridge, 1.f, stream, &_temporary); }), "Convert export encoding")) return false;
	if (!NvidiaVfxSucceeded(Call(importing ? "MapInput" : "MapOutput", [&] { return NvCVImage_MapResource(wrapper, stream); }), "MapResource")) return false;
	auto& transferImage = convert ? bridge : image;
	const bool mappedValid = wrapperValid();
	if (!mappedValid) Logger::Get().Error("Nvidia VFX mapped wrapper encoding changed unexpectedly");
	const bool transferred = mappedValid && NvidiaVfxSucceeded(Call(importing ? "TransferInput" : "TransferOutput", [&] { return importing
		? NvCVImage_Transfer(wrapper, &transferImage, 1.f, stream, &_temporary)
		: NvCVImage_Transfer(&transferImage, wrapper, 1.f, stream, &_temporary); }), "Transfer");
	const bool unmapped = NvidiaVfxSucceeded(Call(importing ? "UnmapInput" : "UnmapOutput", [&] { return NvCVImage_UnmapResource(wrapper, stream); }), "UnmapResource");
	const bool converted = transferred && unmapped && (!convert || !importing || NvidiaVfxSucceeded(
		Call("ConvertImportEncoding", [&] { return NvCVImage_Transfer(&bridge, &image, 1.f, stream, &_temporary); }), "Convert import encoding"));
	if (_timings) { _timings->End(ticket, stream); timingEnded = true; }
	// Experimental async builds rely on same-stream map/transfer/unmap ordering.
	// Rebinding and destruction still drain. Default builds retain the CPU wait.
	return converted && (VfxAsyncEnabled || Synchronize());
}
bool NvidiaVfxSession::Import(ID3D11Texture2D* texture, NvCVImage& image) noexcept { return _Transfer(texture, image, true); }
bool NvidiaVfxSession::Export(NvCVImage& image, ID3D11Texture2D* texture) noexcept { return _Transfer(texture, image, false); }
bool NvidiaVfxSession::CopyCudaImage(NvCVImage& src, NvCVImage& dst) noexcept {
	return NvidiaVfxSucceeded(Call("CopyCudaImage", [&] {
		return NvCVImage_Transfer(&src, &dst, 1.f, stream, &_temporary);
	}), "CopyCudaImage");
}
#ifdef MP_ENABLE_NVIDIA_VFX
bool NvidiaVfxSession::ExportPackedHdr10(NvCVImage& image, ID3D11Texture2D* texture) noexcept {
	D3D11_TEXTURE2D_DESC desc{};
	if (texture) {
		if (const auto* cached = _FindOutputCache(texture)) {
			desc = cached->desc;
		} else {
			texture->GetDesc(&desc);
		}
	}
	if (!texture || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || image.pixelFormat != NVCV_RGB10A2 ||
		image.componentType != NVCV_P32 || image.planar != NVCV_INTERLEAVED || image.gpuMem != NVCV_GPU ||
		image.pixelBytes != 4 || !image.pixels) {
		Logger::Get().Error("Nvidia VFX packed HDR10 export requires an RGBA8 byte carrier and RGB10A2/P32 GPU image"); return false;
	}
	// NvCV Init creates a non-owning view. Same-format transfer copies all four
	// bytes without unpacking, quantizing, or changing the model's descriptor.
	NvCVImage bytes;
	if (!NvidiaVfxSucceeded(NvCVImage_Init(&bytes, image.width, image.height, image.pitch, image.pixels,
		NVCV_RGBA, NVCV_U8, NVCV_INTERLEAVED, NVCV_GPU), "Init packed HDR10 byte view")) return false;
	return _Transfer(texture, bytes, false);
}
#endif

} // namespace Magpie
#endif
