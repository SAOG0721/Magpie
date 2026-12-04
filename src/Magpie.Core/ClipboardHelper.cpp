#include "pch.h"
#include "ClipboardHelper.h"
#include "include/TextureExportPixels.h"
#include "Logger.h"
#include <wincodec.h>
#include <objbase.h>
#include <cstring>
#include <limits>
#include <vector>
#include <span>

namespace Magpie {

static HGLOBAL BuildDibHGlobal(
	uint32_t width,
	uint32_t height,
	const std::vector<uint8_t>& rgbaPixels
) noexcept {
	const size_t rowBytes = static_cast<size_t>(width) * 4;
	const size_t imageBytes = rowBytes * height;
	const size_t dibBytes = sizeof(BITMAPINFOHEADER) + imageBytes;

	HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, dibBytes);
	if (!hDib) {
		Logger::Get().Win32Error("ClipboardHelper: GlobalAlloc for CF_DIB failed");
		return nullptr;
	}
	auto freeDib = wil::scope_exit([&] {
		if (hDib) {
			GlobalFree(hDib);
		}
	});

	auto* dibPtr = static_cast<uint8_t*>(GlobalLock(hDib));
	if (!dibPtr) {
		Logger::Get().Win32Error("ClipboardHelper: GlobalLock for CF_DIB failed");
		return nullptr;
	}

	BITMAPINFOHEADER bih{};
	bih.biSize = sizeof(BITMAPINFOHEADER);
	bih.biWidth = static_cast<LONG>(width);
	bih.biHeight = static_cast<LONG>(height); // positive height: bottom-up DIB
	bih.biPlanes = 1;
	bih.biBitCount = 32;
	bih.biCompression = BI_RGB;
	bih.biSizeImage = static_cast<DWORD>(imageBytes);
	std::memcpy(dibPtr, &bih, sizeof(bih));

	uint8_t* dstPixels = dibPtr + sizeof(bih);
	for (uint32_t y = 0; y < height; ++y) {
		const uint8_t* srcRow = rgbaPixels.data() + static_cast<size_t>(y) * rowBytes;
		uint8_t* dstRow = dstPixels + static_cast<size_t>(height - 1 - y) * rowBytes;
		for (uint32_t x = 0; x < width; ++x) {
			const size_t offset = static_cast<size_t>(x) * 4;
			dstRow[offset + 0] = srcRow[offset + 2]; // B
			dstRow[offset + 1] = srcRow[offset + 1]; // G
			dstRow[offset + 2] = srcRow[offset + 0]; // R
			dstRow[offset + 3] = 255;
		}
	}

	GlobalUnlock(hDib);

	HGLOBAL result = hDib;
	hDib = nullptr;
	return result;
}

static HGLOBAL EncodePngHGlobal(
	uint32_t width,
	uint32_t height,
	const std::vector<uint8_t>& rgbaPixels
) noexcept {
	try {
		std::vector<uint8_t> bgraPixels(rgbaPixels.size());
		for (size_t i = 0; i < rgbaPixels.size(); i += 4) {
			bgraPixels[i + 0] = rgbaPixels[i + 2]; // B
			bgraPixels[i + 1] = rgbaPixels[i + 1]; // G
			bgraPixels[i + 2] = rgbaPixels[i + 0]; // R
			bgraPixels[i + 3] = 255;
		}

		const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		const bool shouldUninit = (comHr == S_OK || comHr == S_FALSE);
		if (FAILED(comHr) && comHr != RPC_E_CHANGED_MODE) {
			Logger::Get().ComWarn("ClipboardHelper: CoInitializeEx failed", comHr);
			return nullptr;
		}
		// Destroy all COM objects before CoUninitialize runs.
		const auto comCleanup = wil::scope_exit([shouldUninit] {
			if (shouldUninit) {
				CoUninitialize();
			}
		});

		winrt::com_ptr<IWICImagingFactory2> wicFactory;
		HRESULT hr = CoCreateInstance(
			CLSID_WICImagingFactory,
			nullptr,
			CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(wicFactory.put())
		);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: Create IWICImagingFactory2 failed", hr);
			return nullptr;
		}

		winrt::com_ptr<IStream> stream;
		hr = CreateStreamOnHGlobal(nullptr, TRUE, stream.put());
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: CreateStreamOnHGlobal failed", hr);
			return nullptr;
		}

		winrt::com_ptr<IWICBitmapEncoder> encoder;
		hr = wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put());
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: CreateEncoder(PNG) failed", hr);
			return nullptr;
		}

		hr = encoder->Initialize(stream.get(), WICBitmapEncoderNoCache);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapEncoder::Initialize failed", hr);
			return nullptr;
		}

		winrt::com_ptr<IWICBitmapFrameEncode> frameEncoder;
		hr = encoder->CreateNewFrame(frameEncoder.put(), nullptr);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: CreateNewFrame failed", hr);
			return nullptr;
		}

		hr = frameEncoder->Initialize(nullptr);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::Initialize failed", hr);
			return nullptr;
		}

		hr = frameEncoder->SetSize(width, height);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::SetSize failed", hr);
			return nullptr;
		}

		const WICPixelFormatGUID srcFormat = GUID_WICPixelFormat32bppBGRA;
		WICPixelFormatGUID destFormat = srcFormat;
		hr = frameEncoder->SetPixelFormat(&destFormat);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::SetPixelFormat failed", hr);
			return nullptr;
		}

		const UINT stride = width * 4;
		const UINT bufferSize = static_cast<UINT>(bgraPixels.size());
		if (destFormat == srcFormat) {
			hr = frameEncoder->WritePixels(height, stride, bufferSize, bgraPixels.data());
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::WritePixels failed", hr);
				return nullptr;
			}
		} else {
			winrt::com_ptr<IWICBitmap> memBmp;
			hr = wicFactory->CreateBitmapFromMemory(
				width,
				height,
				srcFormat,
				stride,
				bufferSize,
				bgraPixels.data(),
				memBmp.put()
			);
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: CreateBitmapFromMemory failed", hr);
				return nullptr;
			}

			winrt::com_ptr<IWICFormatConverter> converter;
			hr = wicFactory->CreateFormatConverter(converter.put());
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: CreateFormatConverter failed", hr);
				return nullptr;
			}

			hr = converter->Initialize(
				memBmp.get(),
				destFormat,
				WICBitmapDitherTypeNone,
				nullptr,
				0.0,
				WICBitmapPaletteTypeMedianCut
			);
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: IWICFormatConverter::Initialize failed", hr);
				return nullptr;
			}

			hr = frameEncoder->WriteSource(converter.get(), nullptr);
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::WriteSource failed", hr);
				return nullptr;
			}
		}

		hr = frameEncoder->Commit();
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::Commit failed", hr);
			return nullptr;
		}

		hr = encoder->Commit();
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapEncoder::Commit failed", hr);
			return nullptr;
		}

		STATSTG stat{};
		hr = stream->Stat(&stat, STATFLAG_NONAME);
		if (FAILED(hr) || stat.cbSize.QuadPart == 0 ||
			stat.cbSize.QuadPart > std::numeric_limits<ULONG>::max()) {
			Logger::Get().ComWarn("ClipboardHelper: IStream::Stat failed or invalid PNG size", hr);
			return nullptr;
		}

		const ULONG pngSize = static_cast<ULONG>(stat.cbSize.QuadPart);
		LARGE_INTEGER seekOrigin{};
		hr = stream->Seek(seekOrigin, STREAM_SEEK_SET, nullptr);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IStream::Seek failed", hr);
			return nullptr;
		}

		HGLOBAL hPng = GlobalAlloc(GMEM_MOVEABLE, pngSize);
		if (!hPng) {
			Logger::Get().Win32Warn("ClipboardHelper: GlobalAlloc for PNG failed");
			return nullptr;
		}
		auto freePng = wil::scope_exit([&] {
			if (hPng) {
				GlobalFree(hPng);
			}
		});

		auto* pngPtr = static_cast<uint8_t*>(GlobalLock(hPng));
		if (!pngPtr) {
			Logger::Get().Win32Warn("ClipboardHelper: GlobalLock for PNG failed");
			return nullptr;
		}

		ULONG totalRead = 0;
		while (totalRead < pngSize) {
			ULONG chunkRead = 0;
			hr = stream->Read(pngPtr + totalRead, pngSize - totalRead, &chunkRead);
			if (FAILED(hr) || chunkRead == 0) {
				GlobalUnlock(hPng);
				Logger::Get().ComWarn("ClipboardHelper: IStream::Read failed", hr);
				return nullptr;
			}
			totalRead += chunkRead;
		}
		GlobalUnlock(hPng);

		HGLOBAL result = hPng;
		hPng = nullptr;
		return result;
	} catch (...) {
		Logger::Get().Warn("ClipboardHelper: Unexpected exception while encoding clipboard PNG");
		return nullptr;
	}
}

bool ClipboardHelper::CopyProcessedImageToClipboard(
	uint32_t width,
	uint32_t height,
	DXGI_FORMAT format,
	std::span<const uint8_t> pixels,
	uint32_t rowPitch,
	const ColorDescription* hdrColor
) noexcept {
	try {
		if (width == 0 || height == 0 ||
			width > static_cast<uint32_t>(std::numeric_limits<LONG>::max()) ||
			height > static_cast<uint32_t>(std::numeric_limits<LONG>::max())) {
			Logger::Get().Error("ClipboardHelper: Invalid image dimensions");
			return false;
		}

		std::vector<uint8_t> rgbaPixels;
		if (!PreparePngPixels(width, height, format, pixels, rowPitch, hdrColor, rgbaPixels)) {
			Logger::Get().Error("ClipboardHelper: PreparePngPixels failed");
			return false;
		}

		// Force opaque alpha so D3D/GDI backbuffers with A=0 paste opaque everywhere.
		for (size_t i = 3; i < rgbaPixels.size(); i += 4) {
			rgbaPixels[i] = 255;
		}

		HGLOBAL hDib = BuildDibHGlobal(width, height, rgbaPixels);
		if (!hDib) {
			return false;
		}
		auto freeDib = wil::scope_exit([&] {
			if (hDib) {
				GlobalFree(hDib);
			}
		});

		const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
		HGLOBAL hPng = pngFmt ? EncodePngHGlobal(width, height, rgbaPixels) : nullptr;
		auto freePng = wil::scope_exit([&] {
			if (hPng) {
				GlobalFree(hPng);
			}
		});

		bool opened = false;
		for (int attempt = 0; attempt < 5; ++attempt) {
			if (OpenClipboard(nullptr)) {
				opened = true;
				break;
			}
			Sleep(10);
		}
		if (!opened) {
			Logger::Get().Win32Error("ClipboardHelper: OpenClipboard failed after retries");
			return false;
		}
		const auto closeClipboard = wil::scope_exit([] { CloseClipboard(); });

		if (!EmptyClipboard()) {
			Logger::Get().Win32Error("ClipboardHelper: EmptyClipboard failed");
			return false;
		}

		bool dibCopied = false;
		if (SetClipboardData(CF_DIB, hDib) != nullptr) {
			hDib = nullptr;
			dibCopied = true;
		} else {
			Logger::Get().Win32Error("ClipboardHelper: SetClipboardData(CF_DIB) failed");
		}

		if (pngFmt != 0 && hPng != nullptr) {
			if (SetClipboardData(pngFmt, hPng) != nullptr) {
				hPng = nullptr;
			} else {
				Logger::Get().Win32Warn("ClipboardHelper: SetClipboardData(PNG) failed");
			}
		}

		return dibCopied;
	} catch (...) {
		Logger::Get().Error("ClipboardHelper: Unexpected exception copying image to clipboard");
		return false;
	}
}

}
