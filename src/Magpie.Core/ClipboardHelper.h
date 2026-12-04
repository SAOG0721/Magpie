#pragma once
#include "HdrFrame.h"
#include <cstdint>
#include <dxgiformat.h>
#include <span>

namespace Magpie {

struct ClipboardHelper {
	static bool CopyProcessedImageToClipboard(
		uint32_t width,
		uint32_t height,
		DXGI_FORMAT format,
		std::span<const uint8_t> pixels,
		uint32_t rowPitch,
		const ColorDescription* hdrColor = nullptr
	) noexcept;
};

}
