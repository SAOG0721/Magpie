#pragma once
#include "FrameGuidanceTypes.h"
#include <initializer_list>

namespace Magpie {

// Refines FidelityFX with phase correlation, local searches and tiled affine motion.
// Both its inputs and finished guidance are ordered on the renderer's D3D11 context.
class AmdOpticalFlowRefinement {
public:
	static bool SupportsExtent(FrameGuidanceExtent extent) noexcept;
	bool Initialize(ID3D11Device* device, FrameGuidanceExtent extent,
		FrameGuidanceExtent blockGrid) noexcept;
	bool Evaluate(ID3D11DeviceContext* context, ID3D11ShaderResourceView* color,
		ID3D11ShaderResourceView* fidelityFx, ID3D11ShaderResourceView* sceneChange,
		ID3D11UnorderedAccessView* motion, ID3D11UnorderedAccessView* confidence,
		bool resetHistory) noexcept;

private:
	enum class Shader { Luma, Downsample, Fft, Cross, Peak, Search, Block, Fit, Expand, Count };

	struct Texture {
		bool Create(ID3D11Device* device, DXGI_FORMAT format,
			FrameGuidanceExtent dimensions) noexcept;
		FrameGuidanceExtent size{};
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	};

	bool Dispatch(ID3D11DeviceContext* context, Shader shader, FrameGuidanceExtent groups,
		uint32_t layers, std::initializer_list<ID3D11ShaderResourceView*> inputs,
		std::initializer_list<ID3D11UnorderedAccessView*> outputs,
		std::initializer_list<uint32_t> constants = {}) noexcept;

	std::array<winrt::com_ptr<ID3D11ComputeShader>, static_cast<size_t>(Shader::Count)> _shaders;
	winrt::com_ptr<ID3D11Buffer> _constants;
	FrameGuidanceExtent _extent{};
	FrameGuidanceExtent _blocks{};
	uint32_t _phaseScale = 0;
	size_t _firstSearch = 0;
	size_t _nextFrame = 0;
	bool _previousFieldValid = false;
	bool _previousSpectrumValid = false;
	Texture _luma[2][3];
	Texture _frameSpectra[2];
	Texture _fftScratch[2];
	Texture _phase;
	Texture _search[5];
	Texture _blockFlow[2];
	Texture _planes;
};

}
