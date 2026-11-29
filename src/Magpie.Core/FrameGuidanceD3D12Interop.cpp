#include "pch.h"
#include "FrameGuidanceD3D12Interop.h"
#include "Logger.h"
#include <array>

namespace Magpie {

bool FrameGuidanceD3D12Interop::Initialize(
	ID3D12Device* device,
	ID3D12Fence* consumerFence
) noexcept {
	_cache = {};
	_activeMotion12 = nullptr;
	_activeDepth12 = nullptr;
	_useSerial = 0;
	_lastConsumerFenceValue = 0;
	_device = device;
	_consumerFence = consumerFence;
	return _device && _consumerFence;
}

bool FrameGuidanceD3D12Interop::_WaitForConsumer() noexcept {
	if (_consumerFence->GetCompletedValue() == UINT64_MAX) return false;
	if (!_lastConsumerFenceValue ||
		_consumerFence->GetCompletedValue() >= _lastConsumerFenceValue) {
		return true;
	}
	wil::unique_event_nothrow event;
	if (FAILED(event.create()) || FAILED(_consumerFence->SetEventOnCompletion(
		_lastConsumerFenceValue, event.get()))) {
		return false;
	}
	event.wait();
	return _consumerFence->GetCompletedValue() != UINT64_MAX;
}

bool FrameGuidanceD3D12Interop::_OpenShared(
	ID3D11Texture2D* texture11,
	winrt::com_ptr<ID3D12Resource>& texture12
) noexcept {
	winrt::com_ptr<IDXGIResource1> dxgiResource;
	HRESULT hr = texture11->QueryInterface(IID_PPV_ARGS(dxgiResource.put()));
	if (FAILED(hr)) return false;
	HANDLE rawHandle = nullptr;
	hr = dxgiResource->CreateSharedHandle(
		nullptr, GENERIC_ALL, nullptr, &rawHandle);
	if (FAILED(hr)) return false;
	wil::unique_handle handle(rawHandle);
	return SUCCEEDED(_device->OpenSharedHandle(
		handle.get(), IID_PPV_ARGS(texture12.put())));
}

ID3D12Resource* FrameGuidanceD3D12Interop::_LookupOrOpen(
	ID3D11Texture2D* texture11
) noexcept {
	if (!texture11) return nullptr;
	for (auto& entry : _cache) {
		if (entry.key == texture11 && entry.resource) {
			entry.lastUsed = ++_useSerial;
			return entry.resource.get();
		}
	}
	CacheEntry* target = nullptr;
	for (auto& entry : _cache) {
		if (!entry.key) {
			target = &entry;
			break;
		}
	}
	if (!target) {
		// Evicting an existing shared D3D12 resource requires the consumer
		// queue to have retired any command lists still referencing it.
		if (!_WaitForConsumer()) return nullptr;
		target = &_cache[0];
		for (size_t i = 1; i < _cache.size(); ++i) {
			if (_cache[i].lastUsed < target->lastUsed) {
				target = &_cache[i];
			}
		}
	}
	winrt::com_ptr<ID3D12Resource> opened;
	if (!_OpenShared(texture11, opened)) return nullptr;
	target->key = texture11;
	target->resource = std::move(opened);
	target->lastUsed = ++_useSerial;
	return target->resource.get();
}

bool FrameGuidanceD3D12Interop::Update(
	const FrameGuidanceView& view,
	FrameGuidanceFrameId frameId,
	FrameGuidanceExtent extent
) noexcept {
	if (!view.IsValidFor(frameId, extent) ||
		view.motionDirection != FrameGuidanceMotionDirection::CurrentToPrevious ||
		view.motionUnit != FrameGuidanceMotionUnit::SourcePixels) {
		return false;
	}
	ID3D12Resource* motion = _LookupOrOpen(view.motion.texture);
	ID3D12Resource* depth = motion ? _LookupOrOpen(view.depth.texture) : nullptr;
	if (!motion || !depth) {
		Logger::Get().Warn("Open Frame Guidance D3D11/D3D12 resources failed");
		return false;
	}
	_activeMotion12 = motion;
	_activeDepth12 = depth;
	return true;
}

bool FrameGuidanceD3D12Interop::WaitForProducer(
	ID3D11DeviceContext4* context,
	const FrameGuidanceView& view,
	bool includeConfidence
) noexcept {
	// Downsampling also consumes confidence. Merge equal producer fences and
	// wait on the highest value once, preserving every resource dependency.
	std::array<FrameGuidanceSyncPoint, 3> waits{};
	size_t count = 0;
	for (const FrameGuidanceResource* resource : { &view.motion, &view.depth, &view.confidence }) {
		if (resource == &view.confidence && !includeConfidence) continue;
		const auto sync = resource->metadata.sync;
		if (!sync.fence || !sync.value) continue;
		size_t i = 0;
		while (i < count && waits[i].fence != sync.fence) ++i;
		if (i == count) waits[count++] = sync;
		else waits[i].value = std::max(waits[i].value, sync.value);
	}
	for (size_t i = 0; i < count; ++i)
		if (FAILED(context->Wait(waits[i].fence, waits[i].value))) return false;
	return true;
}

void FrameGuidanceD3D12Interop::Transition(
	ID3D12GraphicsCommandList* commandList,
	D3D12_RESOURCE_STATES before,
	D3D12_RESOURCE_STATES after
) noexcept {
	D3D12_RESOURCE_BARRIER barriers[2]{};
	for (uint32_t i = 0; i < ARRAYSIZE(barriers); ++i) {
		barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barriers[i].Transition = {
			i == 0 ? _activeMotion12 : _activeDepth12,
			D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after
		};
	}
	commandList->ResourceBarrier(ARRAYSIZE(barriers), barriers);
}

}
