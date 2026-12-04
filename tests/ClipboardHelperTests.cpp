#include "pch.h"
#include "ClipboardHelper.h"
#include "Logger.h"
#include <wincodec.h>
#include <objbase.h>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

// Minimal Logger stubs so this test links directly with ClipboardHelper.cpp.
thread_local Logger::DiagnosticCapture* Logger::_diagnosticCapture = nullptr;
void Logger::_CaptureSystemError(uint32_t) noexcept {}
void Logger::_Log(spdlog::level::level_enum, std::string_view, const SourceLocation&) noexcept {}

namespace {

struct DecodedImage {
	uint32_t width = 0;
	uint32_t height = 0;
	std::vector<uint8_t> bgra;
};

DecodedImage DecodePngBytes(const uint8_t* data, size_t size) {
	assert(data != nullptr && size > 8);
	constexpr std::array<uint8_t, 8> kPngSig{ 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
	assert(std::memcmp(data, kPngSig.data(), kPngSig.size()) == 0);

	HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, size);
	assert(hMem != nullptr);
	{
		void* ptr = GlobalLock(hMem);
		assert(ptr != nullptr);
		std::memcpy(ptr, data, size);
		GlobalUnlock(hMem);
	}

	winrt::com_ptr<IStream> stream;
	HRESULT hr = CreateStreamOnHGlobal(hMem, TRUE, stream.put());
	assert(SUCCEEDED(hr));

	winrt::com_ptr<IWICImagingFactory2> factory;
	hr = CoCreateInstance(
		CLSID_WICImagingFactory,
		nullptr,
		CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(factory.put())
	);
	assert(SUCCEEDED(hr));

	winrt::com_ptr<IWICBitmapDecoder> decoder;
	hr = factory->CreateDecoderFromStream(
		stream.get(),
		nullptr,
		WICDecodeMetadataCacheOnLoad,
		decoder.put()
	);
	assert(SUCCEEDED(hr));

	winrt::com_ptr<IWICBitmapFrameDecode> frame;
	hr = decoder->GetFrame(0, frame.put());
	assert(SUCCEEDED(hr));

	UINT width = 0;
	UINT height = 0;
	hr = frame->GetSize(&width, &height);
	assert(SUCCEEDED(hr));

	winrt::com_ptr<IWICFormatConverter> converter;
	hr = factory->CreateFormatConverter(converter.put());
	assert(SUCCEEDED(hr));

	hr = converter->Initialize(
		frame.get(),
		GUID_WICPixelFormat32bppBGRA,
		WICBitmapDitherTypeNone,
		nullptr,
		0.0,
		WICBitmapPaletteTypeCustom
	);
	assert(SUCCEEDED(hr));

	DecodedImage result;
	result.width = width;
	result.height = height;
	result.bgra.resize(static_cast<size_t>(width) * height * 4);
	hr = converter->CopyPixels(
		nullptr,
		width * 4,
		static_cast<UINT>(result.bgra.size()),
		result.bgra.data()
	);
	assert(SUCCEEDED(hr));
	return result;
}

void ReadClipboardFormats(
	BITMAPINFOHEADER& outHeader,
	std::vector<uint8_t>& outDibPixels,
	DecodedImage& outPng
) {
	const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
	assert(pngFmt != 0);

	assert(OpenClipboard(nullptr));
	const auto closeGuard = wil::scope_exit([] { CloseClipboard(); });

	HANDLE hDib = GetClipboardData(CF_DIB);
	assert(hDib != nullptr);
	const SIZE_T dibSize = GlobalSize(hDib);
	assert(dibSize >= sizeof(BITMAPINFOHEADER));
	{
		const auto* ptr = static_cast<const uint8_t*>(GlobalLock(hDib));
		assert(ptr != nullptr);
		std::memcpy(&outHeader, ptr, sizeof(BITMAPINFOHEADER));
		const size_t pixelBytes = static_cast<size_t>(outHeader.biWidth) *
			static_cast<size_t>(outHeader.biHeight) * 4;
		assert(dibSize >= sizeof(BITMAPINFOHEADER) + pixelBytes);
		outDibPixels.assign(
			ptr + sizeof(BITMAPINFOHEADER),
			ptr + sizeof(BITMAPINFOHEADER) + pixelBytes
		);
		GlobalUnlock(hDib);
	}

	HANDLE hPng = GetClipboardData(pngFmt);
	assert(hPng != nullptr);
	const SIZE_T pngSize = GlobalSize(hPng);
	assert(pngSize > 8);
	std::vector<uint8_t> pngBytes(pngSize);
	{
		const auto* ptr = static_cast<const uint8_t*>(GlobalLock(hPng));
		assert(ptr != nullptr);
		std::memcpy(pngBytes.data(), ptr, pngSize);
		GlobalUnlock(hPng);
	}

	outPng = DecodePngBytes(pngBytes.data(), pngBytes.size());
}

void TestSdrBgraOpaqueAlpha() {
	using namespace Magpie;
	constexpr uint32_t kWidth = 16;
	constexpr uint32_t kHeight = 8;
	constexpr uint32_t kRowPitch = kWidth * 4;

	std::vector<uint8_t> src(static_cast<size_t>(kRowPitch) * kHeight);
	for (uint32_t y = 0; y < kHeight; ++y) {
		for (uint32_t x = 0; x < kWidth; ++x) {
			const size_t idx = (static_cast<size_t>(y) * kWidth + x) * 4;
			src[idx + 0] = static_cast<uint8_t>((x * 13 + y * 5) & 0xFF);  // B
			src[idx + 1] = static_cast<uint8_t>((x * 7 + y * 29) & 0xFF);  // G
			src[idx + 2] = static_cast<uint8_t>((x * 19 + y * 11) & 0xFF); // R
			src[idx + 3] = 0;                                               // A == 0 in source
		}
	}

	const bool copied = ClipboardHelper::CopyProcessedImageToClipboard(
		kWidth, kHeight, DXGI_FORMAT_B8G8R8A8_UNORM, src, kRowPitch, nullptr);
	assert(copied);

	BITMAPINFOHEADER bih{};
	std::vector<uint8_t> dibPixels;
	DecodedImage png;
	ReadClipboardFormats(bih, dibPixels, png);

	assert(bih.biSize == sizeof(BITMAPINFOHEADER));
	assert(bih.biWidth == static_cast<LONG>(kWidth));
	assert(bih.biHeight == static_cast<LONG>(kHeight)); // positive => bottom-up
	assert(bih.biPlanes == 1);
	assert(bih.biBitCount == 32);
	assert(bih.biCompression == BI_RGB);
	assert(bih.biSizeImage == kWidth * kHeight * 4);

	assert(png.width == kWidth && png.height == kHeight);

	for (uint32_t y = 0; y < kHeight; ++y) {
		for (uint32_t x = 0; x < kWidth; ++x) {
			const size_t topIdx = (static_cast<size_t>(y) * kWidth + x) * 4;
			const size_t bottomIdx = (static_cast<size_t>(kHeight - 1 - y) * kWidth + x) * 4;

			// Verify bottom-up CF_DIB BGRA + forced opaque alpha
			assert(dibPixels[bottomIdx + 0] == src[topIdx + 0]);
			assert(dibPixels[bottomIdx + 1] == src[topIdx + 1]);
			assert(dibPixels[bottomIdx + 2] == src[topIdx + 2]);
			assert(dibPixels[bottomIdx + 3] == 255);

			// Verify WIC-decoded PNG BGRA + forced opaque alpha
			assert(png.bgra[topIdx + 0] == src[topIdx + 0]);
			assert(png.bgra[topIdx + 1] == src[topIdx + 1]);
			assert(png.bgra[topIdx + 2] == src[topIdx + 2]);
			assert(png.bgra[topIdx + 3] == 255);
		}
	}
}

void TestLinearHdrFp16() {
	using namespace Magpie;
	constexpr uint32_t kWidth = 8;
	constexpr uint32_t kHeight = 4;
	constexpr uint32_t kRowPitch = kWidth * 8;

	// IEEE-754 binary16 constants: 2.0f, 1.0f, 0.5f, 0.0f
	constexpr uint16_t kHalf2_0 = 0x4000;
	constexpr uint16_t kHalf1_0 = 0x3C00;
	constexpr uint16_t kHalf0_5 = 0x3800;
	constexpr uint16_t kHalf0_0 = 0x0000;

	std::vector<uint8_t> src(static_cast<size_t>(kRowPitch) * kHeight);
	for (uint32_t y = 0; y < kHeight; ++y) {
		for (uint32_t x = 0; x < kWidth; ++x) {
			const std::array<uint16_t, 4> pixel{ kHalf2_0, kHalf1_0, kHalf0_5, kHalf0_0 };
			const size_t byteOffset = static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 8;
			std::memcpy(src.data() + byteOffset, pixel.data(), sizeof(pixel));
		}
	}

	ColorDescription hdrColor{};
	hdrColor.transfer = HdrTransferFunction::Linear;
	hdrColor.primaries = HdrColorPrimaries::Rec709;
	hdrColor.sdrWhiteNits = 203.0f;

	const bool copied = ClipboardHelper::CopyProcessedImageToClipboard(
		kWidth, kHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, src, kRowPitch, &hdrColor);
	assert(copied);

	BITMAPINFOHEADER bih{};
	std::vector<uint8_t> dibPixels;
	DecodedImage png;
	ReadClipboardFormats(bih, dibPixels, png);

	assert(bih.biSize == sizeof(BITMAPINFOHEADER));
	assert(bih.biWidth == static_cast<LONG>(kWidth));
	assert(bih.biHeight == static_cast<LONG>(kHeight));
	assert(bih.biPlanes == 1);
	assert(bih.biBitCount == 32);
	assert(bih.biCompression == BI_RGB);
	assert(bih.biSizeImage == kWidth * kHeight * 4);

	assert(png.width == kWidth && png.height == kHeight);

	for (uint32_t y = 0; y < kHeight; ++y) {
		for (uint32_t x = 0; x < kWidth; ++x) {
			const size_t topIdx = (static_cast<size_t>(y) * kWidth + x) * 4;
			const size_t bottomIdx = (static_cast<size_t>(kHeight - 1 - y) * kWidth + x) * 4;

			const uint8_t b = png.bgra[topIdx + 0];
			const uint8_t g = png.bgra[topIdx + 1];
			const uint8_t r = png.bgra[topIdx + 2];
			const uint8_t a = png.bgra[topIdx + 3];

			// Tone-mapped non-black pixels preserving R > G > B ordering and opaque alpha
			assert(r > g && g > b && b > 0);
			assert(a == 255);

			// CF_DIB matches PNG bytes (with bottom-up row order)
			assert(dibPixels[bottomIdx + 0] == b);
			assert(dibPixels[bottomIdx + 1] == g);
			assert(dibPixels[bottomIdx + 2] == r);
			assert(dibPixels[bottomIdx + 3] == 255);
		}
	}
}

} // namespace

int main() {
	const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	assert(SUCCEEDED(comHr) || comHr == RPC_E_CHANGED_MODE);
	const auto comCleanup = wil::scope_exit([comHr] {
		if (comHr == S_OK || comHr == S_FALSE) {
			CoUninitialize();
		}
	});

	TestSdrBgraOpaqueAlpha();
	TestLinearHdrFp16();

	std::cout << "PASS: ClipboardHelper CF_DIB + PNG verified for SDR BGRA (A=0->255) and Linear HDR FP16\n";
	return 0;
}
