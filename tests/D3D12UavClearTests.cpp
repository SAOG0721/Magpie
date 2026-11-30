#include "D3D12UavClearHeaps.h"
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

unsigned g_checks = 0;

void Require(bool condition, const char* message) {
	++g_checks;
	if (!condition) {
		throw std::runtime_error(message);
	}
}

void RequireHr(HRESULT hr, const char* message) {
	++g_checks;
	if (FAILED(hr)) {
		throw std::runtime_error(std::string(message) + " (hr=" + std::to_string(static_cast<long>(hr)) + ")");
	}
}

struct CapturedDebugMessages {
	bool sawInvalidDescriptorHandle = false;
	std::vector<std::string> errorsOrWarnings;
};

CapturedDebugMessages DrainInfoQueue(ID3D12InfoQueue* queue) {
	CapturedDebugMessages result;
	if (!queue) {
		return result;
	}
	const UINT64 count = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
	for (UINT64 i = 0; i < count; ++i) {
		SIZE_T bytes = 0;
		queue->GetMessage(i, nullptr, &bytes);
		if (bytes == 0) {
			continue;
		}
		std::vector<uint8_t> storage(bytes);
		auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
		if (FAILED(queue->GetMessage(i, msg, &bytes))) {
			continue;
		}
		if (msg->ID == D3D12_MESSAGE_ID_INVALID_DESCRIPTOR_HANDLE) {
			result.sawInvalidDescriptorHandle = true;
		}
		if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
			msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
			msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
			result.errorsOrWarnings.push_back(
				"ID=" + std::to_string(static_cast<int>(msg->ID)) + " " +
				(msg->pDescription ? msg->pDescription : ""));
		}
	}
	queue->ClearStoredMessages();
	return result;
}

winrt::com_ptr<ID3D12Resource> CreateUavTexture2D(
	ID3D12Device* device,
	DXGI_FORMAT format,
	UINT width,
	UINT height
) {
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;

	winrt::com_ptr<ID3D12Resource> resource;
	RequireHr(device->CreateCommittedResource(
		&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
		IID_PPV_ARGS(resource.put())), "CreateCommittedResource UAV texture failed");
	return resource;
}

winrt::com_ptr<ID3D12Resource> CreateReadbackBuffer(ID3D12Device* device, UINT64 sizeBytes) {
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = sizeBytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_UNKNOWN;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_READBACK;

	winrt::com_ptr<ID3D12Resource> buffer;
	RequireHr(device->CreateCommittedResource(
		&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
		IID_PPV_ARGS(buffer.put())), "CreateCommittedResource readback buffer failed");
	return buffer;
}

void ExecuteAndWait(
	ID3D12Device* device,
	ID3D12CommandQueue* queue,
	ID3D12GraphicsCommandList* cmdList
) {
	RequireHr(cmdList->Close(), "Close command list failed");
	ID3D12CommandList* lists[]{ cmdList };
	queue->ExecuteCommandLists(1, lists);

	winrt::com_ptr<ID3D12Fence> fence;
	RequireHr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())), "CreateFence failed");
	HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	Require(eventHandle != nullptr, "CreateEventW failed");
	RequireHr(queue->Signal(fence.get(), 1), "Queue Signal failed");
	if (fence->GetCompletedValue() < 1) {
		RequireHr(fence->SetEventOnCompletion(1, eventHandle), "SetEventOnCompletion failed");
		const DWORD waitResult = WaitForSingleObject(eventHandle, 10000);
		CloseHandle(eventHandle);
		Require(waitResult == WAIT_OBJECT_0, "GPU fence wait timed out");
	} else {
		CloseHandle(eventHandle);
	}
}

void RunAdapterSuite(IDXGIAdapter1* adapter, const char* adapterLabel, bool debugLayerActive) {
	winrt::com_ptr<ID3D12Device> device;
	RequireHr(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.put())),
		"D3D12CreateDevice failed");

	winrt::com_ptr<ID3D12InfoQueue> infoQueue;
	device->QueryInterface(IID_PPV_ARGS(infoQueue.put()));
	if (debugLayerActive) {
		Require(infoQueue != nullptr, "Expected ID3D12InfoQueue when D3D12 Debug Layer is active");
	}
	DrainInfoQueue(infoQueue.get());

	D3D12_COMMAND_QUEUE_DESC queueDesc{};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	winrt::com_ptr<ID3D12CommandQueue> queue;
	RequireHr(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.put())), "CreateCommandQueue failed");

	winrt::com_ptr<ID3D12CommandAllocator> allocator;
	RequireHr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put())),
		"CreateCommandAllocator failed");

	winrt::com_ptr<ID3D12GraphicsCommandList> cmdList;
	RequireHr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr,
		IID_PPV_ARGS(cmdList.put())), "CreateCommandList failed");

	// 1. Negative proof (recording-only, never executed on GPU): passing a SHADER_VISIBLE
	// CPU handle to ClearUnorderedAccessViewFloat must be flagged by the D3D12 Debug Layer.
	if (debugLayerActive) {
		D3D12_DESCRIPTOR_HEAP_DESC badHeapDesc{};
		badHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		badHeapDesc.NumDescriptors = 1;
		badHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		winrt::com_ptr<ID3D12DescriptorHeap> badHeap;
		RequireHr(device->CreateDescriptorHeap(&badHeapDesc, IID_PPV_ARGS(badHeap.put())),
			"Create bad shader-visible heap failed");
		auto badTex = CreateUavTexture2D(device.get(), DXGI_FORMAT_R32_FLOAT, 4, 4);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R32_FLOAT;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		const D3D12_CPU_DESCRIPTOR_HANDLE badCpu = badHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_GPU_DESCRIPTOR_HANDLE badGpu = badHeap->GetGPUDescriptorHandleForHeapStart();
		device->CreateUnorderedAccessView(badTex.get(), nullptr, &uav, badCpu);
		ID3D12DescriptorHeap* heaps[]{ badHeap.get() };
		cmdList->SetDescriptorHeaps(1, heaps);
		const float one[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
		cmdList->ClearUnorderedAccessViewFloat(badGpu, badCpu, badTex.get(), one, 0, nullptr);
		RequireHr(cmdList->Close(), "Close negative-test command list failed");
		const auto negMsgs = DrainInfoQueue(infoQueue.get());
		Require(negMsgs.sawInvalidDescriptorHandle,
			"Expected D3D12 Debug Layer to report INVALID_DESCRIPTOR_HANDLE (#646) for SHADER_VISIBLE CPU handle");
		RequireHr(allocator->Reset(), "Reset allocator after negative test failed");
		RequireHr(cmdList->Reset(allocator.get(), nullptr), "Reset command list after negative test failed");
		DrainInfoQueue(infoQueue.get());
	}

	// 2. Boundary & null guards on D3D12UavClearHeaps.
	Magpie::D3D12UavClearHeaps heaps;
	Require(FAILED(heaps.Initialize(nullptr, 2)), "Initialize(nullptr, 2) must fail");
	Require(FAILED(heaps.Initialize(device.get(), 0)), "Initialize(device, 0) must fail");
	Require(!heaps.Bind(cmdList.get()), "Bind before Initialize must fail");
	Require(!heaps.Bind(nullptr), "Bind(nullptr) must fail");

	// 3. Full 5-slot positive GPU execution + readback covering every format & clear value
	// used across FSR3, FSR3ZeroMV, XeSS, XeSSZeroMV, XeSSFG, FSR3FG, and DLSSFG.
	RequireHr(heaps.Initialize(device.get(), 5), "D3D12UavClearHeaps::Initialize(5) failed");
	Require(heaps.Bind(cmdList.get()), "D3D12UavClearHeaps::Bind failed");

	struct CaseSpec {
		DXGI_FORMAT format;
		UINT width;
		UINT height;
		float value[4];
	};
	const CaseSpec cases[5]{
		{ DXGI_FORMAT_R32_FLOAT, 16, 16, { 1.0f, 1.0f, 1.0f, 1.0f } },
		{ DXGI_FORMAT_R32_FLOAT, 1, 1, { 1.5f, 1.5f, 1.5f, 1.5f } },
		{ DXGI_FORMAT_R8_UNORM, 16, 16, { 0.5f, 0.5f, 0.5f, 0.5f } },
		{ DXGI_FORMAT_R8_UNORM, 16, 16, { 0.2f, 0.2f, 0.2f, 0.2f } },
		{ DXGI_FORMAT_R16G16_FLOAT, 16, 16, { 0.0f, 0.0f, 0.0f, 0.0f } }
	};

	winrt::com_ptr<ID3D12Resource> textures[5];
	winrt::com_ptr<ID3D12Resource> readbacks[5];
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[5]{};
	D3D12_RESOURCE_BARRIER barriers[5]{};

	for (UINT i = 0; i < 5; ++i) {
		textures[i] = CreateUavTexture2D(device.get(), cases[i].format, cases[i].width, cases[i].height);
		Require(heaps.ClearTexture2DFloat(
			device.get(), cmdList.get(), i, textures[i].get(), cases[i].format, cases[i].value),
			"ClearTexture2DFloat failed");
		barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barriers[i].Transition = {
			textures[i].get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE
		};
	}

	// Out-of-bounds and null guards while initialized.
	Require(!heaps.ClearTexture2DFloat(device.get(), cmdList.get(), 5, textures[0].get(),
		DXGI_FORMAT_R32_FLOAT, cases[0].value), "Out-of-bounds slotIndex must return false");
	Require(!heaps.ClearTexture2DFloat(nullptr, cmdList.get(), 0, textures[0].get(),
		DXGI_FORMAT_R32_FLOAT, cases[0].value), "Null device must return false");
	Require(!heaps.ClearTexture2DFloat(device.get(), nullptr, 0, textures[0].get(),
		DXGI_FORMAT_R32_FLOAT, cases[0].value), "Null commandList must return false");
	Require(!heaps.ClearTexture2DFloat(device.get(), cmdList.get(), 0, nullptr,
		DXGI_FORMAT_R32_FLOAT, cases[0].value), "Null resource must return false");
	Require(!heaps.ClearTexture2DFloat(device.get(), cmdList.get(), 0, textures[0].get(),
		DXGI_FORMAT_R32_FLOAT, nullptr), "Null clearValue must return false");

	cmdList->ResourceBarrier(5, barriers);

	for (UINT i = 0; i < 5; ++i) {
		const D3D12_RESOURCE_DESC desc = textures[i]->GetDesc();
		UINT64 totalBytes = 0;
		device->GetCopyableFootprints(&desc, 0, 1, 0, &footprints[i], nullptr, nullptr, &totalBytes);
		readbacks[i] = CreateReadbackBuffer(device.get(), totalBytes);

		D3D12_TEXTURE_COPY_LOCATION src{};
		src.pResource = textures[i].get();
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.SubresourceIndex = 0;

		D3D12_TEXTURE_COPY_LOCATION dst{};
		dst.pResource = readbacks[i].get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint = footprints[i];

		cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	}

	ExecuteAndWait(device.get(), queue.get(), cmdList.get());

	// Verify exact GPU-cleared texel values across every row and column.
	for (UINT i = 0; i < 5; ++i) {
		void* mapped = nullptr;
		RequireHr(readbacks[i]->Map(0, nullptr, &mapped), "Map readback buffer failed");
		const auto* base = static_cast<const uint8_t*>(mapped) + footprints[i].Offset;
		const UINT pitch = footprints[i].Footprint.RowPitch;
		for (UINT y = 0; y < cases[i].height; ++y) {
			const uint8_t* row = base + static_cast<size_t>(y) * pitch;
			for (UINT x = 0; x < cases[i].width; ++x) {
				if (cases[i].format == DXGI_FORMAT_R32_FLOAT) {
					float v = 0.0f;
					std::memcpy(&v, row + static_cast<size_t>(x) * sizeof(float), sizeof(float));
					Require(std::fabs(v - cases[i].value[0]) < 1e-6f, "R32_FLOAT readback mismatch");
				} else if (cases[i].format == DXGI_FORMAT_R8_UNORM) {
					const uint8_t actual = row[x];
					const int expected = static_cast<int>(std::lround(cases[i].value[0] * 255.0f));
					Require(std::abs(static_cast<int>(actual) - expected) <= 1, "R8_UNORM readback mismatch");
				} else if (cases[i].format == DXGI_FORMAT_R16G16_FLOAT) {
					uint16_t rg[2]{ 0xFFFF, 0xFFFF };
					std::memcpy(rg, row + static_cast<size_t>(x) * sizeof(rg), sizeof(rg));
					Require(rg[0] == 0 && rg[1] == 0, "R16G16_FLOAT zero readback mismatch");
				}
			}
		}
		D3D12_RANGE emptyRange{ 0, 0 };
		readbacks[i]->Unmap(0, &emptyRange);
	}

	// 4. Resize lifecycle (Reset -> Initialize(2) -> Clear 2 slots -> Execute -> Readback).
	heaps.Reset();
	Require(!heaps.Bind(cmdList.get()), "Bind after Reset must return false");
	RequireHr(allocator->Reset(), "Reset allocator for resize test failed");
	RequireHr(cmdList->Reset(allocator.get(), nullptr), "Reset command list for resize test failed");
	RequireHr(heaps.Initialize(device.get(), 2), "Re-Initialize(2) failed");
	Require(heaps.Bind(cmdList.get()), "Re-Bind failed");

	auto motionTex = CreateUavTexture2D(device.get(), DXGI_FORMAT_R16G16_FLOAT, 8, 8);
	auto depthTex = CreateUavTexture2D(device.get(), DXGI_FORMAT_R32_FLOAT, 8, 8);
	const float zero[4]{};
	const float flatDepth[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	Require(heaps.ClearTexture2DFloat(device.get(), cmdList.get(), 0, motionTex.get(),
		DXGI_FORMAT_R16G16_FLOAT, zero), "Resize slot 0 clear failed");
	Require(heaps.ClearTexture2DFloat(device.get(), cmdList.get(), 1, depthTex.get(),
		DXGI_FORMAT_R32_FLOAT, flatDepth), "Resize slot 1 clear failed");
	D3D12_RESOURCE_BARRIER resizeBarriers[2]{};
	resizeBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	resizeBarriers[0].Transition = {
		motionTex.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE
	};
	resizeBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	resizeBarriers[1].Transition = {
		depthTex.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE
	};
	cmdList->ResourceBarrier(2, resizeBarriers);
	const D3D12_RESOURCE_DESC depthDesc = depthTex->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFootprint{};
	UINT64 depthBytes = 0;
	device->GetCopyableFootprints(&depthDesc, 0, 1, 0, &depthFootprint, nullptr, nullptr, &depthBytes);
	auto depthReadback = CreateReadbackBuffer(device.get(), depthBytes);
	D3D12_TEXTURE_COPY_LOCATION depthSrc{};
	depthSrc.pResource = depthTex.get();
	depthSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	D3D12_TEXTURE_COPY_LOCATION depthDst{};
	depthDst.pResource = depthReadback.get();
	depthDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	depthDst.PlacedFootprint = depthFootprint;
	cmdList->CopyTextureRegion(&depthDst, 0, 0, 0, &depthSrc, nullptr);

	ExecuteAndWait(device.get(), queue.get(), cmdList.get());
	void* depthMapped = nullptr;
	RequireHr(depthReadback->Map(0, nullptr, &depthMapped), "Map resize readback failed");
	float firstDepth = 0.0f;
	std::memcpy(&firstDepth, static_cast<const uint8_t*>(depthMapped) + depthFootprint.Offset, sizeof(float));
	D3D12_RANGE emptyRange{ 0, 0 };
	depthReadback->Unmap(0, &emptyRange);
	Require(std::fabs(firstDepth - 1.0f) < 1e-6f, "Resize depth readback mismatch");

	const auto posMsgs = DrainInfoQueue(infoQueue.get());
	if (!posMsgs.errorsOrWarnings.empty()) {
		std::string details = std::string("Unexpected D3D12 Debug Layer messages on ") + adapterLabel + ":";
		for (const auto& m : posMsgs.errorsOrWarnings) {
			details += "\n  " + m;
		}
		throw std::runtime_error(details);
	}
	std::cout << "  [" << adapterLabel << "] PASS (0 Debug Layer warnings/errors; GPU readback verified)\n";
}

} // namespace

int main() {
	try {
		winrt::com_ptr<ID3D12Debug> debug;
		const HRESULT debugHr = D3D12GetDebugInterface(IID_PPV_ARGS(debug.put()));
		const bool debugActive = SUCCEEDED(debugHr) && debug != nullptr;
		Require(debugActive, "D3D12 Debug Layer (d3d12SDKLayers.dll) failed to initialize");
		debug->EnableDebugLayer();

		winrt::com_ptr<IDXGIFactory6> factory;
		RequireHr(CreateDXGIFactory2(DXGI_CREATE_FACTORY_DEBUG, IID_PPV_ARGS(factory.put())),
			"CreateDXGIFactory2 failed");

		winrt::com_ptr<IDXGIAdapter1> hwAdapter;
		for (UINT i = 0; factory->EnumAdapters1(i, hwAdapter.put()) != DXGI_ERROR_NOT_FOUND; ++i) {
			DXGI_ADAPTER_DESC1 desc{};
			if (SUCCEEDED(hwAdapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
				break;
			}
			hwAdapter = nullptr;
		}
		if (hwAdapter) {
			RunAdapterSuite(hwAdapter.get(), "Hardware D3D12", debugActive);
		}

		winrt::com_ptr<IDXGIAdapter1> warpAdapter;
		RequireHr(factory->EnumWarpAdapter(IID_PPV_ARGS(warpAdapter.put())), "EnumWarpAdapter failed");
		RunAdapterSuite(warpAdapter.get(), "WARP D3D12", debugActive);

		std::cout << "D3D12UavClearTests: " << g_checks << " checks passed.\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAILED: " << e.what() << '\n';
		return 1;
	}
}
