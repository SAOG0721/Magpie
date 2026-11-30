#pragma once
#include "FrameGuidanceTypes.h"
#include <array>
#include <d3d12.h>

namespace Magpie {

// Reusable ownership boundary for sharing Renderer-owned D3D11 guidance with
// D3D12 consumers. It validates coherence, opens NT handles, tracks the last
// consumer fence value and emits matching state transitions.
class FrameGuidanceD3D12Interop {
public:
	bool Initialize(ID3D12Device* device, ID3D12Fence* consumerFence) noexcept;
	bool Update(
		const FrameGuidanceView& view,
		FrameGuidanceFrameId frameId,
		FrameGuidanceExtent extent
	) noexcept;
	bool WaitForProducer(
		ID3D11DeviceContext4* context,
		const FrameGuidanceView& view,
		bool includeConfidence = false
	) noexcept;
	void Transition(
		ID3D12GraphicsCommandList* commandList,
		D3D12_RESOURCE_STATES before,
		D3D12_RESOURCE_STATES after
	) noexcept;
	void MarkSubmitted(uint64_t fenceValue) noexcept {
		_lastConsumerFenceValue = fenceValue;
	}

	ID3D12Resource* Motion() const noexcept { return _activeMotion12; }
	ID3D12Resource* Depth() const noexcept { return _activeDepth12; }

private:
	static constexpr size_t CACHE_CAPACITY = 12;
	struct CacheEntry {
		ID3D11Texture2D* key = nullptr;
		winrt::com_ptr<ID3D12Resource> resource;
		uint64_t lastUsed = 0;
	};

	bool _WaitForConsumer() noexcept;
	bool _OpenShared(
		ID3D11Texture2D* texture11,
		winrt::com_ptr<ID3D12Resource>& texture12
	) noexcept;
	ID3D12Resource* _LookupOrOpen(ID3D11Texture2D* texture11) noexcept;

	ID3D12Device* _device = nullptr;
	ID3D12Fence* _consumerFence = nullptr;
	std::array<CacheEntry, CACHE_CAPACITY> _cache{};
	ID3D12Resource* _activeMotion12 = nullptr;
	ID3D12Resource* _activeDepth12 = nullptr;
	uint64_t _useSerial = 0;
	uint64_t _lastConsumerFenceValue = 0;
};

}
