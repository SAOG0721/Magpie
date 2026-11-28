#pragma once
#include "DLSSNRStackingShader.h"
#include "DLSSNRTemporalState.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "FrameTrace.h"
#include "Logger.h"
#include <array>

namespace Magpie {

// Ring of raw NR observations on the owner D3D11 context. Each entry retains
// the matching original colors and its current-to-previous guidance.
class DLSSNRStacking {
public:
	bool Initialize(DeviceResources& resources, ID3D11Texture2D* input, ID3D11Texture2D* raw,
		ID3D11Texture2D* output, int layers, int mode, bool hdr, float timeMs) noexcept {
		_device = resources.GetD3DDevice();
		_dc = resources.GetD3DDC();
		_capacity = static_cast<unsigned>(layers - 1);
		_mode = static_cast<unsigned>(mode);
		_hdr = hdr;
		_timeMs = NormalizeDLSSNRAntiFlickerTimeMs(timeMs);
		D3D11_TEXTURE2D_DESC inputDesc{}, rawDesc{};
		input->GetDesc(&inputDesc); raw->GetDesc(&rawDesc);
		_extent = {rawDesc.Width, rawDesc.Height};
		_raw = raw;
		if (!SetInput(input)) return false;
		_inputFormat = inputDesc.Format;
		if (!SetOutput(output) ||
			FAILED(_device->CreateShaderResourceView(raw, nullptr, _rawView.put())) ||
			!CreateHistory(_pastInput, inputDesc.Format) || !CreateHistory(_pastRaw, rawDesc.Format))
			return false;
		// Two layers only cross today's motion link.
		if (_capacity > 1 && (!CreateHistory(_pastMotion, DXGI_FORMAT_R16G16_FLOAT) ||
			!CreateHistory(_pastConfidence, DXGI_FORMAT_R8_UNORM))) return false;
		const char* entry = _capacity == 1 ? "mainTwoLayers" : "main";
		winrt::com_ptr<ID3DBlob> code;
		if (!DirectXHelper::CompileComputeShader(DLSSNR_STACKING_SHADER, entry, code.put(), "DLSSNRStacking") ||
			FAILED(_device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, _shader.put())))
			return false;
		D3D11_BUFFER_DESC cb{};
		cb.ByteWidth = sizeof(Constants); cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		if (FAILED(_device->CreateBuffer(&cb, nullptr, _constants.put()))) return false;
		D3D11_SAMPLER_DESC sampler{};
		sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(_device->CreateSamplerState(&sampler, _sampler.put()))) return false;
		Logger::Get().Info(fmt::format("DLSSNR async stacking initialized: layers={} history={}x{} mode={} hdr={}",
			layers, _extent.width, _extent.height, mode, hdr));
		return true;
	}

	void Reset() noexcept { _count = 0; }

	void SetTimeConstant(float timeMs) noexcept {
		_timeMs = NormalizeDLSSNRAntiFlickerTimeMs(timeMs);
	}

	// Can run while NGX command recording owns the worker. No raw result is read here.
	bool Prepare(const NativeEffectDrawContext& context, ID3D11Texture2D* output, bool bypass) noexcept {
		if (!SetInput(context.input) || !SetOutput(output)) return false;
		const auto& guidance = context.frameGuidance;
		const auto& motion = guidance.motion;
		const auto& confidence = guidance.confidence;
		const auto& meta = motion.metadata;
		const auto& zero = context.zeroFrameGuidance.motion.metadata;
		const auto& pair = guidance.motionPair;
		_bypass = bypass;
		_nextFrame = {
			context.frameId, context.captureFrameIndex, context.inputHistoryRevision,
			zero.captureSequence, meta.resourceGeneration,
			meta.timestamp100ns > 0 ? meta.timestamp100ns :
				zero.timestamp100ns > 0 ? zero.timestamp100ns : context.captureAdmissionTime100ns,
			meta.validRegion.IsInside(_extent) ? meta.validRegion : FrameGuidanceRegion::Full(_extent)
		};
		_validLink = !bypass && !context.inputHistoryReset && !context.zeroFrameGuidance.requiresHistoryReset &&
			!zero.requiresHistoryReset && !guidance.requiresHistoryReset &&
			!meta.requiresHistoryReset && !confidence.metadata.requiresHistoryReset &&
			!meta.isZero && !confidence.metadata.isZero &&
			motion.IsValid(DXGI_FORMAT_R16G16_FLOAT, context.frameId, _extent) &&
			confidence.IsValid(DXGI_FORMAT_R8_UNORM, context.frameId, _extent) &&
			confidence.metadata.captureSequence == meta.captureSequence &&
			confidence.metadata.resourceGeneration == meta.resourceGeneration &&
			confidence.metadata.validRegion == meta.validRegion &&
			guidance.motionDirection == FrameGuidanceMotionDirection::CurrentToPrevious &&
			guidance.motionUnit == FrameGuidanceMotionUnit::SourcePixels &&
			pair.valid && pair.currentFrameId == context.frameId &&
			pair.previousFrameId == context.previousCaptureFrameId &&
			pair.currentCaptureSequence == meta.captureSequence &&
			pair.previousCaptureSequence == pair.currentCaptureSequence;
		_values = {};
		_values.width = _extent.width; _values.height = _extent.height;
		_values.route = _mode; _values.hdr = _hdr; _values.enforceZero = !_hdr;
		const auto& region = _nextFrame.region;
		_values.region = {region.x, region.y, region.x+region.width, region.y+region.height};
		if (!_validLink || (_count && !_nextFrame.Continues(
			_frames[PreviousSlot(0)], context.previousCaptureFrameId))) Reset();
		for (unsigned i = 0; i < _count; ++i) {
			const auto slot = PreviousSlot(i);
			const auto age = _nextFrame.timestamp - _frames[slot].timestamp;
			if (age <= 0 || age > DLSSNRSparseTemporalObservation::MAX_IDLE_100NS) break;
			_values.slots[i] = slot;
			_values.weights[i] = float(std::exp(-double(age)*1e-4/_timeMs));
			++_values.historyCount;
		}
		if (!_validLink) return true;
		// Snapshot these resources on the same immediate queue as the output.
		// Their producer may use a different graphics API or queue.
		for (const auto* channel : {&motion, &confidence}) {
			const auto& sync = channel->metadata.sync;
			if (sync.fence && sync.value && FAILED(_dc->Wait(sync.fence, sync.value))) return false;
		}
		return SetView(motion.texture, _motionView, _motionTexture) &&
			SetView(confidence.texture, _confidenceView, _confidenceTexture);
	}

	bool Publish() noexcept {
		FrameTrace::NativeNrScope draw(FrameTrace::NativeNrStage::TemporalDraw, _nextFrame.id, _values.historyCount+1);
		ID3D11ShaderResourceView* srvs[]{
			_inputView.get(), _rawView.get(),
			_validLink ? _motionView.get() : nullptr,
			_validLink ? _confidenceView.get() : nullptr,
			_pastInput.view.get(), _pastRaw.view.get(), _pastMotion.view.get(), _pastConfidence.view.get()
		};
		auto* output = _outputView.get();
		auto* cb = _constants.get();
		auto* sampler = _sampler.get();
		_dc->UpdateSubresource(cb, 0, nullptr, &_values, 0, 0);
		_dc->CSSetShader(_shader.get(), nullptr, 0);
		_dc->CSSetConstantBuffers(0, 1, &cb);
		_dc->CSSetSamplers(0, 1, &sampler);
		_dc->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
		_dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		{
			FrameTrace::NativeNrScope trace(FrameTrace::NativeNrStage::TemporalMainDispatch, _nextFrame.id);
			_dc->Dispatch((_extent.width+7)/8, (_extent.height+7)/8, 1);
		}
		ID3D11ShaderResourceView* emptySrvs[ARRAYSIZE(srvs)]{};
		output = nullptr; cb = nullptr; sampler = nullptr;
		_dc->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
		_dc->CSSetShaderResources(0, ARRAYSIZE(emptySrvs), emptySrvs);
		_dc->CSSetSamplers(0, 1, &sampler);
		_dc->CSSetConstantBuffers(0, 1, &cb);
		_dc->CSSetShader(nullptr, nullptr, 0);
		if (_bypass) return true;

		// GPU ordering allows overwriting the oldest slot after its final use
		// above. The ring stores today's original and raw NR result.
		CopyToNext(_pastInput, _input);
		CopyToNext(_pastRaw, _raw);
		if (_validLink && _capacity > 1) {
			CopyToNext(_pastMotion, _motionTexture);
			CopyToNext(_pastConfidence, _confidenceTexture);
		}
		_frames[_next] = _nextFrame;
		_next = (_next + 1) % _capacity;
		_count = (std::min)(_count+1, _capacity);
		if (_nextFrame.captureIndex && (_nextFrame.captureIndex <= 8 || _nextFrame.captureIndex%120 == 0))
			Logger::Get().Info(fmt::format("DLSSNR async stacking: frame={} capture={} layers={} flowLink={}",
				_nextFrame.id, _nextFrame.captureIndex, _values.historyCount+1, _validLink));
		return true;
	}

private:
	static constexpr unsigned MaxHistory = DLSSNR_MAX_STACK_LAYERS - 1;
	struct Frame {
		uint64_t id, captureIndex, historyRevision, captureSession, generation;
		int64_t timestamp;
		FrameGuidanceRegion region;
		bool Continues(const Frame& previous, uint64_t previousId) const noexcept {
			return id > previous.id && previousId == previous.id &&
				(!captureIndex || !previous.captureIndex || captureIndex == previous.captureIndex + 1) &&
				historyRevision == previous.historyRevision && captureSession == previous.captureSession &&
				generation == previous.generation && region == previous.region &&
				previous.timestamp > 0 && timestamp > previous.timestamp &&
				timestamp - previous.timestamp <= DLSSNRSparseTemporalObservation::MAX_IDLE_100NS;
		}
	};
	struct Constants {
		uint32_t width, height, historyCount, route;
		std::array<uint32_t, 4> region, slots;
		std::array<float, 4> weights;
		uint32_t hdr, enforceZero, reserved[2];
	};
	static_assert(sizeof(Constants) == 80);
	struct HistoryTexture {
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> view;
	};

	bool CreateHistory(HistoryTexture& history, DXGI_FORMAT format) noexcept {
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = _extent.width; desc.Height = _extent.height;
		desc.ArraySize = _capacity; desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Format = format; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = format; srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		srv.Texture2DArray.MipLevels = 1; srv.Texture2DArray.ArraySize = _capacity;
		return SUCCEEDED(_device->CreateTexture2D(&desc, nullptr, history.texture.put())) &&
			SUCCEEDED(_device->CreateShaderResourceView(history.texture.get(), &srv, history.view.put()));
	}
	bool SetInput(ID3D11Texture2D* input) noexcept {
		if (!input) return false;
		if (input == _input) return true;
		D3D11_TEXTURE2D_DESC desc{}; input->GetDesc(&desc);
		if (desc.Width != _extent.width || desc.Height != _extent.height ||
			(_inputFormat != DXGI_FORMAT_UNKNOWN && desc.Format != _inputFormat))
			return false;
		return SetView(input, _inputView, _input);
	}
	bool SetOutput(ID3D11Texture2D* output) noexcept {
		if (!output) return false;
		if (output == _output) return true;
		D3D11_TEXTURE2D_DESC desc{}; output->GetDesc(&desc);
		if (desc.Width != _extent.width || desc.Height != _extent.height) return false;
		winrt::com_ptr<ID3D11UnorderedAccessView> candidate;
		if (FAILED(_device->CreateUnorderedAccessView(output, nullptr, candidate.put()))) return false;
		_outputView = std::move(candidate);
		_output = output;
		return true;
	}
	bool SetView(ID3D11Texture2D* texture, winrt::com_ptr<ID3D11ShaderResourceView>& view,
		ID3D11Texture2D*& cached) noexcept {
		if (texture == cached) return true;
		winrt::com_ptr<ID3D11ShaderResourceView> candidate;
		if (FAILED(_device->CreateShaderResourceView(texture, nullptr, candidate.put()))) return false;
		view = std::move(candidate);
		cached = texture;
		return true;
	}
	void CopyToNext(const HistoryTexture& history, ID3D11Texture2D* source) noexcept {
		_dc->CopySubresourceRegion(history.texture.get(), _next, 0, 0, 0, source, 0, nullptr);
	}
	unsigned PreviousSlot(unsigned age) const noexcept {
		return (_next + _capacity - 1 - age) % _capacity;
	}

	ID3D11Device5* _device = nullptr;
	ID3D11DeviceContext4* _dc = nullptr;
	FrameGuidanceExtent _extent{};
	DXGI_FORMAT _inputFormat = DXGI_FORMAT_UNKNOWN;
	ID3D11Texture2D* _raw = nullptr;
	ID3D11Texture2D* _input = nullptr;
	ID3D11Texture2D* _output = nullptr;
	ID3D11Texture2D* _motionTexture = nullptr;
	ID3D11Texture2D* _confidenceTexture = nullptr;
	winrt::com_ptr<ID3D11ShaderResourceView> _inputView, _rawView, _motionView, _confidenceView;
	winrt::com_ptr<ID3D11UnorderedAccessView> _outputView;
	winrt::com_ptr<ID3D11ComputeShader> _shader;
	winrt::com_ptr<ID3D11Buffer> _constants;
	winrt::com_ptr<ID3D11SamplerState> _sampler;
	HistoryTexture _pastInput, _pastRaw, _pastMotion, _pastConfidence;
	std::array<Frame, MaxHistory> _frames{};
	Frame _nextFrame{};
	Constants _values{};
	unsigned _next = 0, _count = 0, _capacity = 0, _mode = 0;
	bool _bypass = false, _validLink = false, _hdr = false;
	float _timeMs = DLSSNR_ANTI_FLICKER_TIME_DEFAULT_MS;
};

}
