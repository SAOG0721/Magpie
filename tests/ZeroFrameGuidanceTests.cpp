// GPU regression test for GitHub Issue #85:
// Verifies clear-only shared Frame Guidance textures (including R8_UNORM confidence)
// use D3D11_BIND_RENDER_TARGET + ClearRenderTargetView without BIND_UNORDERED_ACCESS,
// produce exact SDR/HDR clear pixels, and open cleanly across D3D11 -> D3D12 shared handles.
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <winrt/base.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

static void Require(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

static void Check(HRESULT hr, const char* operation) {
	if (FAILED(hr)) {
		char message[256]{};
		std::snprintf(message, sizeof(message), "%s: HRESULT 0x%08lx",
			operation, static_cast<unsigned long>(hr));
		throw std::runtime_error(message);
	}
}

static winrt::com_ptr<ID3D11Texture2D> CreateSharedRtvTexture(
	ID3D11Device* device,
	DXGI_FORMAT format,
	uint32_t width,
	uint32_t height
) {
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	winrt::com_ptr<ID3D11Texture2D> texture;
	Check(device->CreateTexture2D(&desc, nullptr, texture.put()), "CreateSharedRtvTexture");

	D3D11_TEXTURE2D_DESC actual{};
	texture->GetDesc(&actual);
	Require((actual.BindFlags & D3D11_BIND_UNORDERED_ACCESS) == 0,
		"Clear-only shared guidance texture must not set BIND_UNORDERED_ACCESS");
	Require((actual.BindFlags & D3D11_BIND_RENDER_TARGET) != 0,
		"Clear-only shared guidance texture must set BIND_RENDER_TARGET");
	Require((actual.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0,
		"Clear-only shared guidance texture must set BIND_SHADER_RESOURCE");
	return texture;
}

static std::vector<uint8_t> ReadTexture(
	ID3D11Device* device,
	ID3D11DeviceContext* context,
	ID3D11Texture2D* texture,
	uint32_t bytesPerPixel
) {
	D3D11_TEXTURE2D_DESC desc{};
	texture->GetDesc(&desc);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.BindFlags = 0;
	desc.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> staging;
	Check(device->CreateTexture2D(&desc, nullptr, staging.put()), "Create staging texture");
	context->CopyResource(staging.get(), texture);
	D3D11_MAPPED_SUBRESOURCE mapped{};
	Check(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped), "Map staging texture");
	std::vector<uint8_t> bytes(size_t(desc.Width) * desc.Height * bytesPerPixel);
	for (uint32_t y = 0; y < desc.Height; ++y) {
		std::memcpy(
			bytes.data() + size_t(y) * desc.Width * bytesPerPixel,
			static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch,
			size_t(desc.Width) * bytesPerPixel
		);
	}
	context->Unmap(staging.get(), 0);
	return bytes;
}

static void VerifyD3D12OpenSharedHandle(
	ID3D12Device* device12,
	ID3D11Texture2D* texture11,
	const char* label
) {
	winrt::com_ptr<IDXGIResource1> dxgiRes;
	Check(texture11->QueryInterface(IID_PPV_ARGS(dxgiRes.put())), "QI IDXGIResource1");
	HANDLE sharedHandle = nullptr;
	Check(dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle),
		"IDXGIResource1::CreateSharedHandle");
	Require(sharedHandle != nullptr, "Shared handle must not be null");
	winrt::com_ptr<ID3D12Resource> resource12;
	const HRESULT hr = device12->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(resource12.put()));
	CloseHandle(sharedHandle);
	Check(hr, label);
	Require(resource12 != nullptr, "Opened D3D12 resource must not be null");
}

static void RunOnDriver(D3D_DRIVER_TYPE driverType, const char* label) {
	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	Check(D3D11CreateDevice(
		nullptr, driverType, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
		device.put(), nullptr, context.put()), "D3D11CreateDevice");

	winrt::com_ptr<IDXGIDevice> dxgiDevice;
	winrt::com_ptr<IDXGIAdapter> adapter;
	Check(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())), "QI IDXGIDevice");
	Check(dxgiDevice->GetAdapter(adapter.put()), "GetAdapter");

	winrt::com_ptr<ID3D12Device> device12;
	Check(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device12.put())),
		"D3D12CreateDevice");

	constexpr uint32_t W = 64, H = 48;
	auto depth = CreateSharedRtvTexture(device.get(), DXGI_FORMAT_R32_FLOAT, W, H);
	auto motion = CreateSharedRtvTexture(device.get(), DXGI_FORMAT_R16G16_FLOAT, W, H);
	auto confidence = CreateSharedRtvTexture(device.get(), DXGI_FORMAT_R8_UNORM, W, H);

	// Verify SRV + RTV creation succeeds on every format.
	winrt::com_ptr<ID3D11ShaderResourceView> depthSrv, motionSrv, confidenceSrv;
	Check(device->CreateShaderResourceView(depth.get(), nullptr, depthSrv.put()), "Depth SRV");
	Check(device->CreateShaderResourceView(motion.get(), nullptr, motionSrv.put()), "Motion SRV");
	Check(device->CreateShaderResourceView(confidence.get(), nullptr, confidenceSrv.put()), "Confidence SRV");

	winrt::com_ptr<ID3D11RenderTargetView> depthRtv, motionRtv, confidenceRtv;
	Check(device->CreateRenderTargetView(depth.get(), nullptr, depthRtv.put()), "Depth RTV");
	Check(device->CreateRenderTargetView(motion.get(), nullptr, motionRtv.put()), "Motion RTV");
	Check(device->CreateRenderTargetView(confidence.get(), nullptr, confidenceRtv.put()), "Confidence RTV");

	// 1. SDR zero clear: depth=0, motion=0, confidence=0.
	static constexpr float ZERO[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	static constexpr float ONE[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	static constexpr float AMD_CONF[4]{ 0.65f, 0.65f, 0.65f, 0.65f };
	context->ClearRenderTargetView(depthRtv.get(), ZERO);
	context->ClearRenderTargetView(motionRtv.get(), ZERO);
	context->ClearRenderTargetView(confidenceRtv.get(), ZERO);

	const auto sdrDepthBytes = ReadTexture(device.get(), context.get(), depth.get(), 4);
	for (size_t i = 0; i < W * H; ++i) {
		float v = 0.0f;
		std::memcpy(&v, sdrDepthBytes.data() + i * 4, 4);
		Require(v == 0.0f, "SDR zero depth pixel mismatch");
	}
	const auto motionBytes = ReadTexture(device.get(), context.get(), motion.get(), 4);
	for (uint8_t b : motionBytes) {
		Require(b == 0u, "Zero motion byte mismatch");
	}
	const auto zeroConfBytes = ReadTexture(device.get(), context.get(), confidence.get(), 1);
	for (uint8_t b : zeroConfBytes) {
		Require(b == 0u, "Zero confidence byte mismatch");
	}

	// 2. HDR-compat depth=1.0, adapter confidence=1.0 (255), AMD OF confidence=0.65 (166).
	context->ClearRenderTargetView(depthRtv.get(), ONE);
	context->ClearRenderTargetView(confidenceRtv.get(), ONE);
	const auto hdrDepthBytes = ReadTexture(device.get(), context.get(), depth.get(), 4);
	for (size_t i = 0; i < W * H; ++i) {
		float v = 0.0f;
		std::memcpy(&v, hdrDepthBytes.data() + i * 4, 4);
		Require(v == 1.0f, "HDR-compat zero depth pixel mismatch");
	}
	const auto oneConfBytes = ReadTexture(device.get(), context.get(), confidence.get(), 1);
	for (uint8_t b : oneConfBytes) {
		Require(b == 255u, "Adapter confidence 1.0f byte mismatch");
	}
	context->ClearRenderTargetView(confidenceRtv.get(), AMD_CONF);
	const auto amdConfBytes = ReadTexture(device.get(), context.get(), confidence.get(), 1);
	for (uint8_t b : amdConfBytes) {
		Require(b == 166u, "AMD confidence 0.65f byte mismatch");
	}

	// 3. D3D11 -> D3D12 OpenSharedHandle interop (exact FrameGuidanceD3D12Interop contract).
	VerifyD3D12OpenSharedHandle(device12.get(), depth.get(), "D3D12 OpenSharedHandle Zero/Depth");
	VerifyD3D12OpenSharedHandle(device12.get(), motion.get(), "D3D12 OpenSharedHandle Zero/Motion");
	VerifyD3D12OpenSharedHandle(device12.get(), confidence.get(), "D3D12 OpenSharedHandle Zero/Confidence");

	context->ClearState();
	context->Flush();
	Check(device->GetDeviceRemovedReason(), "D3D11 device health");
	std::printf("PASS ZeroFrameGuidanceTests (%s): RTV clear (SDR/HDR/1.0/0.65) + D3D12 OpenSharedHandle OK\n", label);
}

int main() try {
	RunOnDriver(D3D_DRIVER_TYPE_WARP, "WARP");
	RunOnDriver(D3D_DRIVER_TYPE_HARDWARE, "HARDWARE");
	return 0;
} catch (const std::exception& error) {
	std::fprintf(stderr, "ZeroFrameGuidanceTests FAILED: %s\n", error.what());
	return 1;
}
