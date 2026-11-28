#include "pch.h"
#include "AmdOpticalFlowRefinement.h"

#ifdef MP_ENABLE_AMD_OPTICAL_FLOW
#include "AmdOpticalFlowRefinementShaders.h"
#include "DirectXHelper.h"
#include "Logger.h"

namespace Magpie {
namespace {

constexpr uint32_t PHASE_SIZE = 128;
constexpr uint32_t MIN_REFINE_DIMENSION = PHASE_SIZE * 2;
constexpr uint32_t CONSTANT_BYTES = 48;

struct SearchLevel {
	uint32_t window;
	uint32_t scale;
	uint32_t radius;
	uint32_t sampleStep;
};
constexpr SearchLevel LEVELS[]{
	{ 1024, 2, 4, 16 },
	{ 512, 4, 4, 8 },
	{ 256, 2, 4, 8 },
	{ 128, 2, 3, 8 },
	{ 64, 2, 2, 4 }
};

FrameGuidanceExtent DivideUp(FrameGuidanceExtent size, uint32_t step) noexcept {
	return { (size.width + step - 1) / step, (size.height + step - 1) / step };
}

FrameGuidanceExtent WindowGrid(FrameGuidanceExtent size, uint32_t window) noexcept {
	const auto count = [window](uint32_t dimension) {
		const uint32_t stride = window / 2;
		return (dimension - window + stride - 1) / stride + 1;
	};
	return { count(size.width), count(size.height) };
}

}

bool AmdOpticalFlowRefinement::SupportsExtent(FrameGuidanceExtent extent) noexcept {
	return std::min(extent.width, extent.height) >= MIN_REFINE_DIMENSION;
}

bool AmdOpticalFlowRefinement::Texture::Create(ID3D11Device* device, DXGI_FORMAT format,
	FrameGuidanceExtent dimensions) noexcept {
	auto texture = DirectXHelper::CreateTexture2D(device, format, dimensions.width,
		dimensions.height, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
	if (!texture) return false;
	HRESULT hr = device->CreateShaderResourceView(texture.get(), nullptr, srv.put());
	if (SUCCEEDED(hr)) hr = device->CreateUnorderedAccessView(texture.get(), nullptr, uav.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("Create AMD optical flow refinement texture views failed", hr);
		return false;
	}
	size = dimensions;
	return true;
}

bool AmdOpticalFlowRefinement::Initialize(ID3D11Device* device, FrameGuidanceExtent extent,
	FrameGuidanceExtent blockGrid) noexcept {
	if (!SupportsExtent(extent) || blockGrid != DivideUp(extent, 8)) return false;
	_extent = extent;
	_blocks = blockGrid;
	const uint32_t shortest = std::min(extent.width, extent.height);
	// Keep a complete 128x128 phase window on smaller inputs, selecting the
	// matching starting level rather than injecting artificial pixels.
	_firstSearch = shortest >= 1024 ? 0 : (shortest >= 512 ? 1 : 2);
	_phaseScale = LEVELS[_firstSearch].window / PHASE_SIZE;
	const size_t phaseLumaIndex = 2 - _firstSearch;
	constexpr DXGI_FORMAT LUMA_FORMAT = DXGI_FORMAT_R16_FLOAT;
	constexpr DXGI_FORMAT MOTION_FORMAT = DXGI_FORMAT_R32G32_FLOAT;
	for (size_t frame = 0; frame < 2; ++frame) {
		for (size_t level = 0; level <= phaseLumaIndex; ++level) {
			if (!_luma[frame][level].Create(device, LUMA_FORMAT,
				DivideUp(_extent, 2u << level))) return false;
		}
		if (!_blockFlow[frame].Create(device, MOTION_FORMAT, _blocks)) return false;
	}
	const auto phaseGrid = WindowGrid(_extent, PHASE_SIZE * _phaseScale);
	const FrameGuidanceExtent atlasSize{
		phaseGrid.width * PHASE_SIZE, phaseGrid.height * PHASE_SIZE };
	for (auto& spectrum : _frameSpectra) {
		if (!spectrum.Create(device, MOTION_FORMAT, atlasSize)) return false;
	}
	for (auto& scratch : _fftScratch) {
		if (!scratch.Create(device, MOTION_FORMAT, atlasSize)) return false;
	}
	if (!_phase.Create(device, MOTION_FORMAT, phaseGrid) ||
		!_planes.Create(device, MOTION_FORMAT, _blocks)) return false;
	for (size_t level = _firstSearch; level < std::size(LEVELS); ++level) {
		if (!_search[level].Create(device, MOTION_FORMAT,
			WindowGrid(_extent, LEVELS[level].window))) return false;
	}

	using namespace AmdOpticalFlowRefinementShaders;
	constexpr struct {
		std::string_view source;
		const char* name;
		bool useGrid;
	} SOURCES[]{
		{ LUMA, "FrameGuidance/AMD_OF_Luma.hlsl", false },
		{ DOWNSAMPLE, "FrameGuidance/AMD_OF_Downsample.hlsl", false },
		{ PHASE_FFT, "FrameGuidance/AMD_OF_PhaseFFT.hlsl", false },
		{ PHASE_CROSS, "FrameGuidance/AMD_OF_PhaseCross.hlsl", false },
		{ PHASE_PEAK, "FrameGuidance/AMD_OF_PhasePeak.hlsl", false },
		{ WINDOW_SEARCH, "FrameGuidance/AMD_OF_WindowSearch.hlsl", true },
		{ BLOCK_FLOW, "FrameGuidance/AMD_OF_BlockFlow.hlsl", true },
		{ PLANE_FIT, "FrameGuidance/AMD_OF_PlaneFit.hlsl", true },
		{ PLANE_EXPAND, "FrameGuidance/AMD_OF_PlaneExpand.hlsl", false }
	};
	static_assert(std::size(SOURCES) == static_cast<size_t>(Shader::Count));
	for (size_t stage = 0; stage < std::size(SOURCES); ++stage) {
		const auto& source = SOURCES[stage];
		std::string assembly;
		std::string_view hlsl = source.source;
		if (source.useGrid) {
			assembly = PYRAMID_GRID;
			assembly += hlsl;
			hlsl = assembly;
		}
		winrt::com_ptr<ID3DBlob> blob;
		if (!DirectXHelper::CompileComputeShader(hlsl, "main", blob.put(), source.name)) return false;
		const HRESULT hr = device->CreateComputeShader(blob->GetBufferPointer(),
			blob->GetBufferSize(), nullptr, _shaders[stage].put());
		if (FAILED(hr)) {
			Logger::Get().ComError(source.name, hr);
			return false;
		}
	}
	const D3D11_BUFFER_DESC constantsDesc{
		.ByteWidth = CONSTANT_BYTES,
		.Usage = D3D11_USAGE_DYNAMIC,
		.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
	};
	const HRESULT hr = device->CreateBuffer(&constantsDesc, nullptr, _constants.put());
	if (FAILED(hr)) Logger::Get().ComError("Create AMD optical flow refinement constants failed", hr);
	return SUCCEEDED(hr);
}

bool AmdOpticalFlowRefinement::Dispatch(ID3D11DeviceContext* context, Shader shader,
	FrameGuidanceExtent groups, uint32_t layers,
	std::initializer_list<ID3D11ShaderResourceView*> inputs,
	std::initializer_list<ID3D11UnorderedAccessView*> outputs,
	std::initializer_list<uint32_t> constants) noexcept {
	if (constants.size() != 0) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = context->Map(_constants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
		if (FAILED(hr)) {
			Logger::Get().ComError("Write AMD optical flow refinement constants failed", hr);
			return false;
		}
		std::copy(constants.begin(), constants.end(), static_cast<uint32_t*>(mapped.pData));
		context->Unmap(_constants.get(), 0);
		ID3D11Buffer* buffer = _constants.get();
		context->CSSetConstantBuffers(0, 1, &buffer);
	}
	context->CSSetShaderResources(0, static_cast<UINT>(inputs.size()), inputs.begin());
	context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.begin(), nullptr);
	context->CSSetShader(_shaders[static_cast<size_t>(shader)].get(), nullptr, 0);
	context->Dispatch(groups.width, groups.height, layers);

	ID3D11ShaderResourceView* emptyInputs[6]{};
	ID3D11UnorderedAccessView* emptyOutputs[2]{};
	context->CSSetShaderResources(0, static_cast<UINT>(inputs.size()), emptyInputs);
	context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), emptyOutputs, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	return true;
}

bool AmdOpticalFlowRefinement::Evaluate(ID3D11DeviceContext* context,
	ID3D11ShaderResourceView* color, ID3D11ShaderResourceView* fidelityFx,
	ID3D11ShaderResourceView* sceneChange, ID3D11UnorderedAccessView* motion,
	ID3D11UnorderedAccessView* confidence, bool resetHistory) noexcept {
	const size_t current = _nextFrame;
	const size_t previous = current ^ 1;
	const auto& luma = _luma[current];
	const auto& prevLuma = _luma[previous];
	const auto half = luma[0].size;
	if (!Dispatch(context, Shader::Luma, DivideUp(half, 16), 1, { color },
		{ luma[0].uav.get() }, { _extent.width, _extent.height, half.width, half.height })) return false;
	const size_t phaseLumaIndex = 2 - _firstSearch;
	for (size_t level = 1; level <= phaseLumaIndex; ++level) {
		const auto input = luma[level - 1].size;
		const auto output = luma[level].size;
		if (!Dispatch(context, Shader::Downsample, DivideUp(output, 16), 1,
			{ luma[level - 1].srv.get() }, { luma[level].uav.get() },
			{ input.width, input.height, output.width, output.height })) return false;
	}
	const auto phaseGrid = _phase.size;
	const auto phaseLuma = luma[phaseLumaIndex].size;
	const FrameGuidanceExtent phaseLines{ PHASE_SIZE, phaseGrid.width * phaseGrid.height };
	const FrameGuidanceExtent crossExtent{ PHASE_SIZE * phaseGrid.width, PHASE_SIZE * phaseGrid.height };
	const auto fft = [&](uint32_t mode, ID3D11ShaderResourceView* lumaInput,
		ID3D11ShaderResourceView* specInput, ID3D11UnorderedAccessView* output) {
		return Dispatch(context, Shader::Fft, phaseLines, 1,
			{ lumaInput, specInput }, { output },
			{ mode, phaseGrid.width, phaseLuma.width, phaseLuma.height });
	};
	if (!fft(0, luma[phaseLumaIndex].srv.get(), nullptr, _fftScratch[0].uav.get()) ||
		!fft(1, nullptr, _fftScratch[0].srv.get(), _frameSpectra[current].uav.get())) {
		return false;
	}
	if (resetHistory || !_previousSpectrumValid) {
		_nextFrame = previous;
		_previousFieldValid = false;
		_previousSpectrumValid = true;
		return true;
	}

	if (!Dispatch(context, Shader::Cross, DivideUp(crossExtent, 16), 1,
			{ _frameSpectra[current].srv.get(), _frameSpectra[previous].srv.get() },
			{ _fftScratch[0].uav.get() }) ||
		!fft(2, nullptr, _fftScratch[0].srv.get(), _fftScratch[1].uav.get()) ||
		!fft(3, nullptr, _fftScratch[1].srv.get(), _fftScratch[0].uav.get()) ||
		!Dispatch(context, Shader::Peak, phaseGrid, 1,
			{ _fftScratch[0].srv.get() }, { _phase.uav.get() }, { _phaseScale })) return false;

	const Texture* parent = &_phase;
	uint32_t parentWindow = PHASE_SIZE * _phaseScale;
	for (size_t level = _firstSearch; level < std::size(LEVELS); ++level) {
		const SearchLevel& config = LEVELS[level];
		const size_t lumaIndex = config.scale == 4 ? 1 : 0;
		const auto image = luma[lumaIndex].size;
		const auto& target = _search[level];
		if (!Dispatch(context, Shader::Search, target.size, 1,
			{ luma[lumaIndex].srv.get(), prevLuma[lumaIndex].srv.get(), parent->srv.get() },
			{ target.uav.get() },
			{ image.width, image.height, config.scale, config.window, _extent.width, _extent.height,
				parentWindow, config.radius, parent->size.width, parent->size.height, config.sampleStep })) {
			return false;
		}
		parent = &target;
		parentWindow = config.window;
	}

	(void)confidence;
	if (!Dispatch(context, Shader::Block, DivideUp(_blocks, 8), 1,
		{ luma[0].srv.get(), prevLuma[0].srv.get(), parent->srv.get(),
			_blockFlow[previous].srv.get(), fidelityFx, sceneChange }, { _blockFlow[current].uav.get() },
		{ _blocks.width, _blocks.height, half.width, half.height, _extent.width, _extent.height,
			parent->size.width, parent->size.height, _previousFieldValid ? 1u : 0u }) ||
		!Dispatch(context, Shader::Fit, DivideUp(_blocks, 16), 1,
			{ luma[0].srv.get(), prevLuma[0].srv.get(), _blockFlow[current].srv.get(), parent->srv.get(),
				sceneChange }, { _planes.uav.get() },
			{ _blocks.width, _blocks.height, half.width, half.height, _extent.width, _extent.height,
				parent->size.width, parent->size.height }) ||
		!Dispatch(context, Shader::Expand, DivideUp(_extent, 16), 1,
			{ _planes.srv.get(), sceneChange }, { motion },
			{ _blocks.width, _blocks.height, _extent.width, _extent.height })) return false;
	_nextFrame = previous;
	_previousFieldValid = true;
	_previousSpectrumValid = true;
	return true;
}

}
#endif
