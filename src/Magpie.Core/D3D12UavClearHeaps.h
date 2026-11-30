#pragma once
#include <d3d12.h>
#include <winrt/base.h>

namespace Magpie {

// Holds the paired D3D12 descriptor heaps required by
// ID3D12GraphicsCommandList::ClearUnorderedAccessViewFloat:
// - gpuHeap (SHADER_VISIBLE) supplies ViewGPUHandleInCurrentHeap
// - cpuHeap (NONE) supplies ViewCPUHandle
// Passing a CPU handle from a SHADER_VISIBLE heap violates the D3D12 spec
// (INVALID_DESCRIPTOR_HANDLE #646) and crashes on drivers such as NVIDIA Pascal.
struct D3D12UavClearHeaps {
	winrt::com_ptr<ID3D12DescriptorHeap> gpuHeap;
	winrt::com_ptr<ID3D12DescriptorHeap> cpuHeap;
	UINT descriptorSize = 0;
	UINT capacity = 0;

	void Reset() noexcept {
		gpuHeap = nullptr;
		cpuHeap = nullptr;
		descriptorSize = 0;
		capacity = 0;
	}

	HRESULT Initialize(ID3D12Device* device, UINT numDescriptors) noexcept {
		Reset();
		if (!device || numDescriptors == 0) {
			return E_INVALIDARG;
		}

		D3D12_DESCRIPTOR_HEAP_DESC desc{};
		desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		desc.NumDescriptors = numDescriptors;
		desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		HRESULT hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(gpuHeap.put()));
		if (FAILED(hr)) {
			Reset();
			return hr;
		}

		desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
		hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(cpuHeap.put()));
		if (FAILED(hr)) {
			Reset();
			return hr;
		}

		descriptorSize = device->GetDescriptorHandleIncrementSize(
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		capacity = numDescriptors;
		return S_OK;
	}

	bool Bind(ID3D12GraphicsCommandList* commandList) const noexcept {
		if (!commandList || !gpuHeap) {
			return false;
		}
		ID3D12DescriptorHeap* heaps[]{ gpuHeap.get() };
		commandList->SetDescriptorHeaps(1, heaps);
		return true;
	}

	// Creates a 2D UAV in the non-shader-visible CPU heap, copies it into the
	// matching slot of the shader-visible heap, and records ClearUnorderedAccessViewFloat.
	bool ClearTexture2DFloat(
		ID3D12Device* device,
		ID3D12GraphicsCommandList* commandList,
		UINT slotIndex,
		ID3D12Resource* resource,
		DXGI_FORMAT format,
		const float clearValue[4]
	) const noexcept {
		if (!device || !commandList || !resource || !gpuHeap || !cpuHeap ||
			slotIndex >= capacity || !clearValue) {
			return false;
		}

		const SIZE_T offset = static_cast<SIZE_T>(slotIndex) * descriptorSize;
		D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle = cpuHeap->GetCPUDescriptorHandleForHeapStart();
		cpuHandle.ptr += offset;
		D3D12_CPU_DESCRIPTOR_HANDLE shaderCpuHandle = gpuHeap->GetCPUDescriptorHandleForHeapStart();
		shaderCpuHandle.ptr += offset;
		D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle = gpuHeap->GetGPUDescriptorHandleForHeapStart();
		gpuHandle.ptr += static_cast<UINT64>(offset);

		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = format;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device->CreateUnorderedAccessView(resource, nullptr, &uav, cpuHandle);
		device->CopyDescriptorsSimple(
			1, shaderCpuHandle, cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		commandList->ClearUnorderedAccessViewFloat(
			gpuHandle, cpuHandle, resource, clearValue, 0, nullptr);
		return true;
	}
};

} // namespace Magpie
