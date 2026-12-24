#include "pch.h"
#include "FrameGuidanceService.h"
#include "DeviceResources.h"
#include "Logger.h"
#include "DirectXHelper.h"
#include "NativeBackendTiming.h"
#include "ScalingWindow.h"
#include "AmdOpticalFlowProvider.h"
#include "LaminarOpticalFlowProvider.h"
#include "NvidiaOpticalFlowProvider.h"

namespace Magpie {

namespace {

constexpr char ADAPT_MOTION_HLSL[] = R"(
Texture2D<float2> SourceMotion : register(t0);
SamplerState LinearClamp : register(s0);
RWTexture2D<float2> TargetMotion : register(u0);

cbuffer Params : register(b0) {
    uint2 TargetExtent;
    float2 InvTargetExtent;
    float2 MotionScale;
    uint2 Padding;
};

[numthreads(8, 8, 1)]
void AdaptMotion(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= TargetExtent)) return;
    float2 uv = (float2(tid.xy) + 0.5) * InvTargetExtent;
    TargetMotion[tid.xy] = SourceMotion.SampleLevel(LinearClamp, uv, 0) * MotionScale;
}
)";

constexpr char ADAPT_GUIDANCE_HLSL[] = R"(
Texture2D<float2> SourceMotion : register(t0);
Texture2D<float> SourceDepth : register(t1);
SamplerState LinearClamp : register(s0);
RWTexture2D<float2> TargetMotion : register(u0);
RWTexture2D<float> TargetDepth : register(u1);

cbuffer Params : register(b0) {
    uint2 TargetExtent;
    float2 InvTargetExtent;
    float2 MotionScale;
    uint2 Padding;
};

[numthreads(8, 8, 1)]
void Adapt(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= TargetExtent)) return;
    float2 uv = (float2(tid.xy) + 0.5) * InvTargetExtent;
    TargetMotion[tid.xy] = SourceMotion.SampleLevel(LinearClamp, uv, 0) * MotionScale;
    TargetDepth[tid.xy] = SourceDepth.SampleLevel(LinearClamp, uv, 0);
}
)";

FrameGuidanceRegion ScaleRegion(
	FrameGuidanceRegion region,
	FrameGuidanceExtent source,
	FrameGuidanceExtent target
) noexcept {
	const auto scaleFloor = [](uint32_t value, uint32_t numerator,
		uint32_t denominator) noexcept {
		return static_cast<uint32_t>(
			(uint64_t(value) * numerator) / denominator);
	};
	const auto scaleCeil = [](uint32_t value, uint32_t numerator,
		uint32_t denominator) noexcept {
		return static_cast<uint32_t>(
			(uint64_t(value) * numerator + denominator - 1) / denominator);
	};
	const uint32_t left = std::min(
		scaleFloor(region.x, target.width, source.width), target.width);
	const uint32_t top = std::min(
		scaleFloor(region.y, target.height, source.height), target.height);
	const uint32_t right = std::min(
		scaleCeil(region.x + region.width, target.width, source.width),
		target.width);
	const uint32_t bottom = std::min(
		scaleCeil(region.y + region.height, target.height, source.height),
		target.height);
	return { left, top, right - left, bottom - top };
}

FrameGuidanceMetadata AdaptMetadata(
	const FrameGuidanceMetadata& source,
	FrameGuidanceExtent targetExtent,
	ID3D11Fence* fence,
	uint64_t fenceValue,
	bool forceReset = false
) noexcept {
	FrameGuidanceMetadata result = source;
	result.validRegion = ScaleRegion(
		source.validRegion, source.sourceExtent, targetExtent);
	result.sourceExtent = targetExtent;
	result.sync = { fence, fenceValue };
	result.requiresHistoryReset = source.requiresHistoryReset || forceReset;
	return result;
}

FrameGuidanceMetadata MakeTargetZeroMetadata(
	FrameGuidanceFrameId frameId,
	FrameGuidanceExtent extent,
	ID3D11Fence* fence,
	uint64_t fenceValue,
	FrameGuidanceResetReason reason,
	bool requiresHistoryReset
) noexcept {
	return {
		.frameId = frameId,
		.sourceExtent = extent,
		.validRegion = FrameGuidanceRegion::Full(extent),
		.sync = { fence, fenceValue },
		.resetReason = reason,
		.valid = true,
		.isZero = true,
		.requiresHistoryReset = requiresHistoryReset
	};
}

bool SameResource(const FrameGuidanceResource& a, const FrameGuidanceResource& b) noexcept {
	const auto& x = a.metadata; const auto& y = b.metadata;
	return a.texture == b.texture && a.format == b.format && x.frameId == y.frameId &&
		x.captureSequence == y.captureSequence && x.resourceGeneration == y.resourceGeneration &&
		x.timestamp100ns == y.timestamp100ns && x.sourceExtent == y.sourceExtent &&
		x.validRegion == y.validRegion && x.sync.fence == y.sync.fence && x.sync.value == y.sync.value &&
		x.resetReason == y.resetReason && x.valid == y.valid && x.isZero == y.isZero &&
		x.requiresHistoryReset == y.requiresHistoryReset;
}

bool SameView(const FrameGuidanceView& a, const FrameGuidanceView& b) noexcept {
	return SameResource(a.depth,b.depth) && SameResource(a.motion,b.motion) &&
		SameResource(a.confidence,b.confidence) && SameResource(a.reverseMotion,b.reverseMotion) &&
		SameResource(a.reverseConfidence,b.reverseConfidence) && a.motionPair == b.motionPair &&
		a.motionDirection == b.motionDirection && a.motionUnit == b.motionUnit &&
		a.requiresHistoryReset == b.requiresHistoryReset && a.motionAvailability == b.motionAvailability;
}

FrameGuidanceAvailability Availability(const FrameGuidanceView& view) noexcept {
	if (view.motionAvailability != FrameGuidanceAvailability::Unavailable) return view.motionAvailability;
	const auto& meta = view.motion.metadata;
	if (!view.motion.texture || !meta.valid) return FrameGuidanceAvailability::Unavailable;
	if (!meta.isZero) return FrameGuidanceAvailability::Valid;
	return FrameGuidanceAvailability::Unavailable;
}

bool HasFallbackProvenance(const FrameGuidanceView& view) noexcept {
	const auto value = Availability(view);
	return value != FrameGuidanceAvailability::Valid && value != FrameGuidanceAvailability::Unavailable;
}

}

struct FrameGuidanceService::AdapterCache {
	struct Entry {
		MotionVectorRequest request{};
		FrameGuidanceExtent extent{};
		std::array<winrt::com_ptr<ID3D11Texture2D>, 3> adaptedTextures;
		std::array<winrt::com_ptr<ID3D11Texture2D>, 3> zeroTextures;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 2> adaptedUavs;
		std::array<ID3D11Texture2D*, 2> sourceTextures{};
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 2> sourceSrvs;
		winrt::com_ptr<ID3D11Buffer> params;
		FrameGuidanceExtent paramsSourceExtent{};
		FrameGuidanceView sourceIdentity{}, zeroIdentity{};
		FrameGuidanceView produced{};
		FrameGuidanceView zero{};
		FrameGuidanceFrameId frameId = 0;
		bool hasFrame = false;
		bool fallbackActive = false;
	};

	bool Initialize(DeviceResources& resources) noexcept {
		device = resources.GetD3DDevice();
		context = resources.GetD3DDC();
		winrt::com_ptr<ID3DBlob> motionBlob;
		winrt::com_ptr<ID3DBlob> blob;
		if (!device || !context ||
			!DirectXHelper::CompileComputeShader(
				ADAPT_MOTION_HLSL, "AdaptMotion", motionBlob.put(),
				"FrameGuidance/AdaptMotionToConsumer.hlsl") ||
			FAILED(device->CreateComputeShader(
				motionBlob->GetBufferPointer(), motionBlob->GetBufferSize(), nullptr,
				motionShader.put())) ||
			!DirectXHelper::CompileComputeShader(
				ADAPT_GUIDANCE_HLSL, "Adapt", blob.put(),
				"FrameGuidance/AdaptToConsumer.hlsl") ||
			FAILED(device->CreateComputeShader(
				blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
				shader.put()))) {
			Logger::Get().Error("Create Frame Guidance consumer adapter shader failed");
			return false;
		}
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()))) {
			Logger::Get().Error("Create Frame Guidance consumer adapter sampler failed");
			return false;
		}
		return true;
	}

	void Reset() noexcept {
		entries.clear();
	}

	Entry* GetOrCreate(
		FrameGuidanceExtent extent,
		MotionVectorRequest request
	) noexcept {
		for (const auto& entry : entries) {
			if (entry->extent == extent && entry->request == request) return entry.get();
		}
		auto entry = std::make_unique<Entry>();
		entry->extent = extent;
		entry->request = request;
		constexpr std::array<DXGI_FORMAT, 3> FORMATS{
			DXGI_FORMAT_R16G16_FLOAT,
			DXGI_FORMAT_R32_FLOAT,
			DXGI_FORMAT_R8_UNORM
		};
		constexpr UINT UAV_BIND_FLAGS =
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		constexpr UINT RTV_BIND_FLAGS =
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		constexpr std::array<std::string_view, 3> ADAPTED_ROLES{
			"Adapter/Motion", "Adapter/Depth", "Adapter/Confidence"
		};
		constexpr std::array<std::string_view, 3> ZERO_ROLES{
			"Adapter/Zero/Motion", "Adapter/Zero/Depth", "Adapter/Zero/Confidence"
		};
		winrt::com_ptr<ID3D11RenderTargetView> adaptedConfidenceRtv;
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, 3> zeroRtvs;
		for (size_t i = 0; i < FORMATS.size(); ++i) {
			// Skip allocating adaptedTextures[1] (depth) unless non-zero depth arrives.
			if (i == 0) {
				entry->adaptedTextures[i] = DirectXHelper::CreateSharedTexture2D(
					device, FORMATS[i], extent.width, extent.height, UAV_BIND_FLAGS,
					ADAPTED_ROLES[i]);
				const HRESULT hr = entry->adaptedTextures[i]
					? device->CreateUnorderedAccessView(
						entry->adaptedTextures[i].get(), nullptr,
						entry->adaptedUavs[i].put())
					: E_FAIL;
				if (FAILED(hr)) {
					Logger::Get().ComError(fmt::format(
						"Create Frame Guidance adapter resource failed: role={} format={} extent={}x{}",
						ADAPTED_ROLES[i], static_cast<uint32_t>(FORMATS[i]),
						extent.width, extent.height), hr);
					return nullptr;
				}
			} else if (i == 2) {
				entry->adaptedTextures[i] = DirectXHelper::CreateSharedTexture2D(
					device, FORMATS[i], extent.width, extent.height, RTV_BIND_FLAGS,
					ADAPTED_ROLES[i]);
				const HRESULT hr = entry->adaptedTextures[i]
					? device->CreateRenderTargetView(
						entry->adaptedTextures[i].get(), nullptr,
						adaptedConfidenceRtv.put())
					: E_FAIL;
				if (FAILED(hr)) {
					Logger::Get().ComError(fmt::format(
						"Create Frame Guidance adapter resource failed: role={} format={} extent={}x{}",
						ADAPTED_ROLES[i], static_cast<uint32_t>(FORMATS[i]),
						extent.width, extent.height), hr);
					return nullptr;
				}
			}
			entry->zeroTextures[i] = DirectXHelper::CreateSharedTexture2D(
				device, FORMATS[i], extent.width, extent.height, RTV_BIND_FLAGS,
				ZERO_ROLES[i]);
			const HRESULT zeroHr = entry->zeroTextures[i]
				? device->CreateRenderTargetView(
					entry->zeroTextures[i].get(), nullptr,
					zeroRtvs[i].put())
				: E_FAIL;
			if (FAILED(zeroHr)) {
				Logger::Get().ComError(fmt::format(
					"Create Frame Guidance adapter resource failed: role={} format={} extent={}x{}",
					ZERO_ROLES[i], static_cast<uint32_t>(FORMATS[i]),
					extent.width, extent.height), zeroHr);
				return nullptr;
			}
		}
		const D3D11_BUFFER_DESC bufferDesc{
			.ByteWidth = 32,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER
		};
		if (FAILED(device->CreateBuffer(&bufferDesc, nullptr, entry->params.put()))) {
			Logger::Get().Error("Create Frame Guidance adapter constant buffer failed");
			return nullptr;
		}
		static constexpr float ZERO[4]{};
		static constexpr float ONE[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
		const float* depthClear = (!ScalingWindow::Get().Options().hdrComponents.enabled && ScalingWindow::Get().Options().IsHdrCompatibilityEnabled())
			? ONE : ZERO;
		for (size_t i = 0; i < zeroRtvs.size(); ++i) {
			context->ClearRenderTargetView(
				zeroRtvs[i].get(), i == 1 ? depthClear : ZERO);
		}
		context->ClearRenderTargetView(adaptedConfidenceRtv.get(), ONE);
		Entry* result = entry.get();
		entries.push_back(std::move(entry));
		Logger::Get().Info(fmt::format(
			"Frame Guidance consumer adapter created: target={}x{}",
			extent.width, extent.height));
		return result;
	}

	FrameGuidanceConsumerViews Adapt(
		const FrameGuidanceView& source,
		const FrameGuidanceView& sourceZero,
		FrameGuidanceFrameId frameId,
		FrameGuidanceExtent sourceExtent,
		FrameGuidanceExtent targetExtent,
		MotionVectorRequest request
	) noexcept {
		Entry* entry = GetOrCreate(targetExtent, request);
		if (!entry) return {};
		if (entry->hasFrame && entry->frameId == frameId &&
			SameView(entry->sourceIdentity,source) && SameView(entry->zeroIdentity,sourceZero)) {
			return { entry->produced, entry->zero, true, entry->fallbackActive ||
				HasFallbackProvenance(entry->produced) ||
				(request.method != OpticalFlowMethod::None && entry->produced.motion.metadata.isZero), Availability(entry->produced) };
		}

		const bool sourceValid = source.IsValidFor(frameId, sourceExtent);
		const bool sourceZeroValid = sourceZero.IsValidFor(frameId, sourceExtent);
		const bool depthIsZero = sourceValid && source.depth.metadata.isZero;
		const bool allZero = sourceValid && depthIsZero &&
			source.motion.metadata.isZero && source.confidence.metadata.isZero;
		bool converted = sourceValid && sourceZeroValid;
		if (converted && !allZero) {
			const auto motionSync = source.motion.metadata.sync;
			if (motionSync.fence && motionSync.value &&
				FAILED(context->Wait(motionSync.fence, motionSync.value))) {
				converted = false;
			}
			if (converted && !depthIsZero) {
				const auto depthSync = source.depth.metadata.sync;
				if (depthSync.fence && depthSync.value &&
					FAILED(context->Wait(depthSync.fence, depthSync.value))) {
					converted = false;
				}
			}
		}
		if (converted && !allZero && !depthIsZero && !entry->adaptedTextures[1]) {
			constexpr UINT BIND_FLAGS =
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			entry->adaptedTextures[1] = DirectXHelper::CreateSharedTexture2D(
				device, DXGI_FORMAT_R32_FLOAT, targetExtent.width, targetExtent.height,
				BIND_FLAGS, "Adapter/Depth");
			if (!entry->adaptedTextures[1] ||
				FAILED(device->CreateUnorderedAccessView(
					entry->adaptedTextures[1].get(), nullptr,
					entry->adaptedUavs[1].put()))) {
				entry->adaptedTextures[1] = nullptr;
				entry->adaptedUavs[1] = nullptr;
				converted = false;
			}
		}
		if (converted && !allZero) {
			const std::array<ID3D11Texture2D*, 2> sourceTextures{
				source.motion.texture, depthIsZero ? nullptr : source.depth.texture
			};
			for (size_t i = 0; i < sourceTextures.size(); ++i) {
				if (!sourceTextures[i]) continue;
				if (entry->sourceTextures[i] == sourceTextures[i] &&
					entry->sourceSrvs[i]) continue;
				entry->sourceSrvs[i] = nullptr;
				if (FAILED(device->CreateShaderResourceView(
					sourceTextures[i], nullptr, entry->sourceSrvs[i].put()))) {
					converted = false;
					break;
				}
				entry->sourceTextures[i] = sourceTextures[i];
			}
		}

		if (converted && !allZero) {
			if (entry->paramsSourceExtent != sourceExtent) {
				struct Params {
					uint32_t targetWidth, targetHeight;
					float invTargetWidth, invTargetHeight;
					float motionScaleX, motionScaleY;
					uint32_t padding[2];
				};
				const Params values{
					targetExtent.width, targetExtent.height,
					1.0f / float(targetExtent.width), 1.0f / float(targetExtent.height),
					float(targetExtent.width) / float(sourceExtent.width),
					float(targetExtent.height) / float(sourceExtent.height), { 0, 0 }
				};
				context->UpdateSubresource(entry->params.get(), 0, nullptr, &values, 0, 0);
				entry->paramsSourceExtent = sourceExtent;
			}
			ID3D11Buffer* buffers[]{ entry->params.get() };
			ID3D11SamplerState* samplers[]{ linearClampSampler.get() };
			context->CSSetConstantBuffers(0, 1, buffers);
			context->CSSetSamplers(0, 1, samplers);
			if (depthIsZero) {
				ID3D11ShaderResourceView* srvs[]{ entry->sourceSrvs[0].get() };
				ID3D11UnorderedAccessView* uavs[]{ entry->adaptedUavs[0].get() };
				context->CSSetShader(motionShader.get(), nullptr, 0);
				context->CSSetShaderResources(0, 1, srvs);
				context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
				context->Dispatch(
					(targetExtent.width + 7) / 8,
					(targetExtent.height + 7) / 8, 1);
				ID3D11ShaderResourceView* nullSrv = nullptr;
				ID3D11UnorderedAccessView* nullUav = nullptr;
				context->CSSetShaderResources(0, 1, &nullSrv);
				context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			} else {
				ID3D11ShaderResourceView* srvs[]{
					entry->sourceSrvs[0].get(), entry->sourceSrvs[1].get()
				};
				ID3D11UnorderedAccessView* uavs[]{
					entry->adaptedUavs[0].get(), entry->adaptedUavs[1].get()
				};
				context->CSSetShader(shader.get(), nullptr, 0);
				context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
				context->CSSetUnorderedAccessViews(
					0, ARRAYSIZE(uavs), uavs, nullptr);
				context->Dispatch(
					(targetExtent.width + 7) / 8,
					(targetExtent.height + 7) / 8, 1);
				ID3D11ShaderResourceView* nullSrvs[2]{};
				ID3D11UnorderedAccessView* nullUavs[2]{};
				context->CSSetShaderResources(0, ARRAYSIZE(nullSrvs), nullSrvs);
				context->CSSetUnorderedAccessViews(
					0, ARRAYSIZE(nullUavs), nullUavs, nullptr);
			}
		}

		const bool wasFallback = entry->fallbackActive;
		entry->fallbackActive = !converted;
		const bool fallbackTransition = wasFallback != entry->fallbackActive;
		auto adaptZeroMetadata = [&](const FrameGuidanceMetadata& metadata) noexcept {
			FrameGuidanceMetadata result = sourceZeroValid ?
				AdaptMetadata(metadata, targetExtent, nullptr, 0,
					fallbackTransition) :
				MakeTargetZeroMetadata(
					frameId, targetExtent, nullptr, 0,
					fallbackTransition ? FrameGuidanceResetReason::ProviderFailure :
						FrameGuidanceResetReason::None,
					fallbackTransition);
			if (fallbackTransition) {
				result.resetReason = FrameGuidanceResetReason::ProviderFailure;
			}
			return result;
		};
		const FrameGuidanceMetadata zeroDepthMetadata =
			adaptZeroMetadata(sourceZero.depth.metadata);
		const FrameGuidanceMetadata zeroMotionMetadata =
			adaptZeroMetadata(sourceZero.motion.metadata);
		const FrameGuidanceMetadata zeroConfidenceMetadata =
			adaptZeroMetadata(sourceZero.confidence.metadata);
		entry->zero = {
			.depth = {
				entry->zeroTextures[1].get(), DXGI_FORMAT_R32_FLOAT,
				zeroDepthMetadata },
			.motion = {
				entry->zeroTextures[0].get(), DXGI_FORMAT_R16G16_FLOAT,
				zeroMotionMetadata },
			.confidence = {
				entry->zeroTextures[2].get(), DXGI_FORMAT_R8_UNORM,
				zeroConfidenceMetadata },
			.requiresHistoryReset =
				zeroDepthMetadata.requiresHistoryReset ||
				zeroMotionMetadata.requiresHistoryReset ||
				zeroConfidenceMetadata.requiresHistoryReset
		};
		if (!converted) {
			entry->produced = entry->zero;
		} else {
			const bool recovered = fallbackTransition;
			// A provider's zero output still carries its own reset metadata.
			// Reusing the zero textures must not discard failure/recovery edges.
			const auto texture = [&](size_t i) noexcept {
				return (allZero || (i == 1 && depthIsZero)) ?
					entry->zeroTextures[i].get() : entry->adaptedTextures[i].get();
			};
			entry->produced = {
				.depth = {
					texture(1), DXGI_FORMAT_R32_FLOAT,
					AdaptMetadata(source.depth.metadata, targetExtent,
						nullptr, 0, recovered) },
				.motion = {
					texture(0), DXGI_FORMAT_R16G16_FLOAT,
					AdaptMetadata(source.motion.metadata, targetExtent,
						nullptr, 0, recovered) },
				.confidence = {
					texture(2), DXGI_FORMAT_R8_UNORM,
					AdaptMetadata(source.confidence.metadata, targetExtent,
						nullptr, 0, recovered) },
				.requiresHistoryReset = source.requiresHistoryReset || recovered
			};
			entry->produced.motionDirection = source.motionDirection;
			entry->produced.motionUnit = source.motionUnit;
			entry->produced.motionPair = source.motionPair;
			entry->produced.motionAvailability = Availability(source);
		}
		if (!converted) entry->produced.motionAvailability = FrameGuidanceAvailability::SynchronizationFailed;
		entry->sourceIdentity = source; entry->zeroIdentity = sourceZero;
		entry->frameId = frameId;
		entry->hasFrame = true;
		if (!converted && fallbackTransition) {
			Logger::Get().Warn(fmt::format(
				"Frame Guidance adaptation failed at frameId={} ({}x{} -> {}x{}); "
				"using target-size Zero guidance",
				frameId, sourceExtent.width, sourceExtent.height,
				targetExtent.width, targetExtent.height));
		}
		return { entry->produced, entry->zero, true, !converted ||
			HasFallbackProvenance(entry->produced) ||
			(request.method != OpticalFlowMethod::None && entry->produced.motion.metadata.isZero), Availability(entry->produced) };
	}

	ID3D11Device5* device = nullptr;
	ID3D11DeviceContext4* context = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> motionShader;
	winrt::com_ptr<ID3D11ComputeShader> shader;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler;
	std::vector<std::unique_ptr<Entry>> entries;
};

struct FrameGuidanceService::GpuTiming {
	struct Slot {
		winrt::com_ptr<ID3D11Query> disjoint, start, end;
		uint64_t generation = 0, sequence = 0;
#ifdef MP_ENABLE_NATIVE_BACKEND_TIMING
		FrameGuidanceFrameId frameId = 0;
		uint64_t captureSequence = 0, resourceGeneration = 0;
#endif
		bool pending = false;
	};
	std::array<Slot, 8> slots;
	uint64_t generation = 1, sequence = 0, sample = 0;
	double milliseconds = 0;

	bool Initialize(ID3D11Device* device) noexcept {
		for (auto& slot : slots) {
			D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
			if (FAILED(device->CreateQuery(&desc, slot.disjoint.put()))) return false;
			desc.Query = D3D11_QUERY_TIMESTAMP;
			if (FAILED(device->CreateQuery(&desc, slot.start.put())) ||
				FAILED(device->CreateQuery(&desc, slot.end.put()))) return false;
		}
		return true;
	}
	void Reset() noexcept { ++generation; milliseconds = 0; sample = 0; }
	Slot* Begin(ID3D11DeviceContext* context, [[maybe_unused]] const FrameGuidanceFrame& frame) noexcept {
		for (auto& slot : slots) {
			if (!slot.pending) continue;
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
			uint64_t start = 0, end = 0;
			if (context->GetData(slot.disjoint.get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context->GetData(slot.start.get(), &start, sizeof(start), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				context->GetData(slot.end.get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
			slot.pending = false;
			if (slot.generation == generation && slot.sequence > sample &&
				!disjoint.Disjoint && disjoint.Frequency && end >= start) {
				milliseconds = double(end - start) * 1000.0 / double(disjoint.Frequency);
				sample = slot.sequence;
#ifdef MP_ENABLE_NATIVE_BACKEND_TIMING
				// This is the completed query's original input, never the capture
				// active while the delayed result is polled. The existing scope
				// brackets _Produce, including GPU dependencies of its providers.
				if (sample <= 4 || sample % 120 == 0) Logger::Get().Info(fmt::format(
					"Frame Guidance GPU sample: frameId={} sample={} captureSequence={} resourceGeneration={} scope=FrameGuidanceService::_Produce timestampValid=true ms={:.6f}",
					slot.frameId, sample, slot.captureSequence, slot.resourceGeneration, milliseconds));
#endif
			}
		}
		if (++sequence % 4 != 0) return nullptr;
		for (auto& slot : slots) {
			if (slot.pending) continue;
			slot.sequence = sequence; slot.generation = generation; slot.pending = true;
#ifdef MP_ENABLE_NATIVE_BACKEND_TIMING
			slot.frameId = frame.frameId;
			slot.captureSequence = frame.captureSequence;
			slot.resourceGeneration = frame.resourceGeneration;
#endif
			context->Begin(slot.disjoint.get()); context->End(slot.start.get());
			return &slot;
		}
		return nullptr;
	}
	static void End(ID3D11DeviceContext* context, Slot* slot) noexcept {
		if (!slot) return;
		context->End(slot->end.get()); context->End(slot->disjoint.get());
	}
};

IMotionVectorProvider* FrameGuidanceService::_ActiveMotionProvider() const noexcept {
	if (_selectedMotionRequest.method == OpticalFlowMethod::None) return nullptr;
	const auto it = std::ranges::find(_providers, _selectedMotionRequest, &ProviderEntry::request);
	return (it != _providers.end() && it->ready) ? it->provider.get() : nullptr;
}

double FrameGuidanceService::LastGpuMilliseconds() const noexcept {
	if (const auto* provider = _ActiveMotionProvider()) {
		const double providerMs = provider->LastGpuMilliseconds();
		if (providerMs >= 0.0) return providerMs;
	}
	return _gpuTiming ? _gpuTiming->milliseconds : 0;
}

uint64_t FrameGuidanceService::LastGpuSample() const noexcept {
	if (const auto* provider = _ActiveMotionProvider()) {
		if (provider->LastGpuMilliseconds() >= 0.0) {
			return provider->LastGpuSampleCount();
		}
	}
	return _gpuTiming ? _gpuTiming->sample : 0;
}

static FrameGuidanceExtent GetTextureExtent(ID3D11Texture2D* texture) noexcept {
	if (!texture) {
		return {};
	}
	D3D11_TEXTURE2D_DESC desc{};
	texture->GetDesc(&desc);
	return { desc.Width, desc.Height };
}

static std::string_view ResetReasonName(
	FrameGuidanceResetReason reason
) noexcept {
	switch (reason) {
	case FrameGuidanceResetReason::None: return "None";
	case FrameGuidanceResetReason::Initialize: return "Initialize";
	case FrameGuidanceResetReason::Resize: return "Resize";
	case FrameGuidanceResetReason::SceneChange: return "SceneChange";
	case FrameGuidanceResetReason::CaptureInterrupted: return "CaptureInterrupted";
	case FrameGuidanceResetReason::DeviceRecreated: return "DeviceRecreated";
	case FrameGuidanceResetReason::LongPause: return "LongPause";
	case FrameGuidanceResetReason::ProviderFailure: return "ProviderFailure";
	default: return "Unknown";
	}
}

FrameGuidanceService::FrameGuidanceService() noexcept :
	_zeroDepthProvider(_zeroResources),
	_zeroMotionProvider(_zeroResources) {}

FrameGuidanceService::~FrameGuidanceService() = default;

void FrameGuidanceService::_RollbackInitialization() noexcept {
	_adapterCache.reset();
	_gpuTiming.reset();
	_providers.clear();
	_selectedMotionRequest = {};
	_preparedMotionRequest = {};
	_zeroResources.Reset();
	_resources = nullptr;
	_sourceExtent = {};
	_view = {};
	_zeroView = {};
	_cachedRequirements = {};
	_cachedFrameId = 0;
	_hasCachedFrame = false;
	_hasLoggedRequirements = false;
}

bool FrameGuidanceService::SetMotionVectorProvider(
	MotionVectorRequest request, std::unique_ptr<IMotionVectorProvider> provider
) noexcept {
	if (IsInitialized() || !provider || request.method == OpticalFlowMethod::None) return false;
	for (const auto& entry : _providers) if (entry.request == request) return false;
	_providers.push_back({ request, std::move(provider) });
	return true;
}

bool FrameGuidanceService::SetMotionVectorProvider(
	MotionVectorRequest request, std::unique_ptr<AmdOpticalFlowProvider> provider
) noexcept {
	if (IsInitialized() || !provider || request.method == OpticalFlowMethod::None) return false;
	for (const auto& entry : _providers) if (entry.request == request) return false;
	provider->SetTimingEnabled(_timingEnabled);
	_providers.push_back({
		request,
		std::move(provider),
		[](IMotionVectorProvider* p, bool enabled) noexcept {
			static_cast<AmdOpticalFlowProvider*>(p)->SetTimingEnabled(enabled);
		}
	});
	return true;
}

bool FrameGuidanceService::SetMotionVectorProvider(
	MotionVectorRequest request, std::unique_ptr<NvidiaOpticalFlowProvider> provider
) noexcept {
	if (IsInitialized() || !provider || request.method == OpticalFlowMethod::None) return false;
	for (const auto& entry : _providers) if (entry.request == request) return false;
	provider->SetTimingEnabled(_timingEnabled);
	_providers.push_back({
		request,
		std::move(provider),
		[](IMotionVectorProvider* p, bool enabled) noexcept {
			static_cast<NvidiaOpticalFlowProvider*>(p)->SetTimingEnabled(enabled);
		}
	});
	return true;
}

bool FrameGuidanceService::SetMotionVectorProvider(
	MotionVectorRequest request, std::unique_ptr<LaminarOpticalFlowProvider> provider
) noexcept {
	if (IsInitialized() || !provider || request.method == OpticalFlowMethod::None) return false;
	for (const auto& entry : _providers) if (entry.request == request) return false;
	provider->SetTimingEnabled(_timingEnabled);
	_providers.push_back({
		request,
		std::move(provider),
		[](IMotionVectorProvider* p, bool enabled) noexcept {
			static_cast<LaminarOpticalFlowProvider*>(p)->SetTimingEnabled(enabled);
		}
	});
	return true;
}

void FrameGuidanceService::SetTimingEnabled(bool enabled) noexcept {
	_timingEnabled = enabled;
	for (auto& entry : _providers) {
		if (entry.provider && entry.setTimingEnabled) {
			entry.setTimingEnabled(entry.provider.get(), enabled);
		}
	}
}

bool FrameGuidanceService::Initialize(
	DeviceResources& resources,
	ID3D11Texture2D* sourceFrame,
	const FrameGuidanceRequirements& requirements
) noexcept {
	_selectedMotionRequest = requirements.PreferredMotion();
	_initializationFailedMethod = OpticalFlowMethod::None;
	_initializationError = OpticalFlowInitializationError::None;
	_resources = &resources;
	_sourceExtent = GetTextureExtent(sourceFrame);
	if (!_sourceExtent.IsValid() ||
		!_zeroDepthProvider.Initialize(resources, _sourceExtent) ||
		!_zeroMotionProvider.Initialize(resources, _sourceExtent)) {
		Logger::Get().Error("Initialize Frame Guidance zero providers failed");
		_RollbackInitialization();
		return false;
	}
	bool initialized = true;
	requirements.ForEachMotion([&](MotionVectorRequest request) {
		if (!initialized) return;
		if (PrepareMotionRequest(request)) return;
		auto it = std::ranges::find(_providers, request, &ProviderEntry::request);
		initialized = false;
		_initializationFailedMethod = request.method;
		if (_initializationError == OpticalFlowInitializationError::None)
			_initializationError = it != _providers.end() && it->provider ? it->provider->InitializationError() :
				OpticalFlowInitializationError::ProviderUnavailable;
		Logger::Get().Error(fmt::format("Frame Guidance initialization failed: method={} quality={}",
			uint32_t(request.method), request.quality));
	});
	if (!initialized) {
		_RollbackInitialization();
		return false;
	}
	if (requirements.HasMotion()) {
		_gpuTiming = std::make_unique<GpuTiming>();
		if (!_gpuTiming->Initialize(resources.GetD3DDevice())) {
			_gpuTiming.reset();
			Logger::Get().Warn("Frame Guidance GPU timing queries unavailable");
		}
	}

	// The frame-source output is only an allocation at this point; capture has
	// not started yet, so its contents are undefined. Keep every provider in its
	// Initialize reset state and let the first real capture frame seed history.
	_hasCachedFrame = false;
	_view = {};
	_zeroView = {};
	return true;
}

bool FrameGuidanceService::PrepareMotionRequest(MotionVectorRequest request) noexcept {
	if (request.method == OpticalFlowMethod::None) return true;
	if (!_resources || !_sourceExtent.IsValid()) return false;
	FrameGuidanceRequirements check;
	check.Add(request);
	if (!check.Contains(request)) return false;
	auto it = std::ranges::find(_providers, request, &ProviderEntry::request);
	if (it != _providers.end() && it->ready) {
		_preparedMotionRequest = request;
		return true;
	}
	ProviderEntry candidate{.request = request};
#ifdef MP_ENABLE_NVIDIA_OPTICAL_FLOW
	if (request.method == OpticalFlowMethod::Nvidia) {
		candidate.provider = std::make_unique<NvidiaOpticalFlowProvider>(static_cast<NvidiaOpticalFlowQuality>(request.quality));
		candidate.setTimingEnabled = [](IMotionVectorProvider* p, bool enabled) noexcept {
			static_cast<NvidiaOpticalFlowProvider*>(p)->SetTimingEnabled(enabled);
		};
	}
#endif
#ifdef MP_ENABLE_AMD_OPTICAL_FLOW
	if (request.method == OpticalFlowMethod::Amd) {
		candidate.provider = std::make_unique<AmdOpticalFlowProvider>(static_cast<AmdOpticalFlowMode>(request.quality));
		candidate.setTimingEnabled = [](IMotionVectorProvider* p, bool enabled) noexcept {
			static_cast<AmdOpticalFlowProvider*>(p)->SetTimingEnabled(enabled);
		};
	}
#endif
#if MAGPIE_HAVE_LAMINAR_OPTICAL_FLOW
	if (IsLaminarOpticalFlowMethod(request.method)) {
		candidate.provider = std::make_unique<LaminarOpticalFlowProvider>(
			request.method, static_cast<LaminarOpticalFlowQuality>(request.quality));
		candidate.setTimingEnabled = [](IMotionVectorProvider* p, bool enabled) noexcept {
			static_cast<LaminarOpticalFlowProvider*>(p)->SetTimingEnabled(enabled);
		};
	}
#endif
	// Keep injected providers available to the existing tests and callers.
	if (it != _providers.end() && it->provider) {
		candidate.provider = std::move(it->provider);
		candidate.setTimingEnabled = it->setTimingEnabled;
	}
	if (!candidate.provider) return false;
	if (candidate.setTimingEnabled) candidate.setTimingEnabled(candidate.provider.get(), _timingEnabled);
	if (!candidate.provider->Initialize(*_resources, _sourceExtent)) {
		_initializationFailedMethod = request.method;
		_initializationError = candidate.provider->InitializationError();
		// Failed candidate creation does not retire a currently usable provider.
		return false;
	}
	candidate.ready = true;
	if (it != _providers.end()) *it = std::move(candidate);
	else _providers.push_back(std::move(candidate));
	_preparedMotionRequest = request;
	if (_hasCachedFrame) std::erase_if(_providers, [&](const ProviderEntry& entry) {
		return !_cachedRequirements.Contains(entry.request) && entry.request != request;
	});
	Logger::Get().Info(fmt::format("Frame Guidance estimator prepared: method={} quality={} capture={}x{}",
		uint32_t(request.method), request.quality, _sourceExtent.width, _sourceExtent.height));
	return true;
}

const FrameGuidanceView& FrameGuidanceService::BeginFrame(
	FrameGuidanceFrameId frameId,
	ID3D11Texture2D* sourceFrame,
	const FrameGuidanceRequirements& requirements,
	uint64_t captureSequence,
	uint64_t resourceGeneration,
	int64_t timestamp100ns,
	const ColorDescription& colorDescription
) noexcept {
	const FrameGuidanceExtent extent = GetTextureExtent(sourceFrame);
	if (_hasCachedFrame && _cachedFrameId == frameId && extent == _sourceExtent &&
		requirements == _cachedRequirements) {
		return _view;
	}
	if (extent != _sourceExtent) {
		if (!Resize(extent, requirements)) {
			return _view;
		}
	}
	if (requirements != _cachedRequirements) {
		bool ready = true;
		requirements.ForEachMotion([&](auto request) {
			if (!PrepareMotionRequest(request)) ready = false;
		});
		if (!ready) { _view = {}; _hasCachedFrame = false; return _view; }
		_selectedMotionRequest = requirements.PreferredMotion();
		// Retain current consumers plus at most one prepared candidate, rather
		// than accumulating one estimator and adapter for every resolution used.
		std::erase_if(_providers, [&](const ProviderEntry& entry) {
			return !requirements.Contains(entry.request) && entry.request != _preparedMotionRequest;
		});
		if (_adapterCache) _adapterCache->Reset();
		if (_gpuTiming) _gpuTiming->Reset();
	}
	return _Produce({
		.color = sourceFrame,
		.frameId = frameId,
		.captureSequence = captureSequence,
		.resourceGeneration = resourceGeneration,
		.timestamp100ns = timestamp100ns,
		.colorDescription = colorDescription,
		.sourceExtent = _sourceExtent,
		.validRegion = FrameGuidanceRegion::Full(_sourceExtent)
	}, requirements);
}

bool FrameGuidanceService::Resize(
	FrameGuidanceExtent sourceExtent,
	const FrameGuidanceRequirements& requirements
) noexcept {
	if (!sourceExtent.IsValid() || !_resources) {
		return false;
	}
	if (!_zeroDepthProvider.Resize(sourceExtent) ||
		!_zeroMotionProvider.Resize(sourceExtent)) {
		Logger::Get().Error("Resize Frame Guidance zero providers failed");
		return false;
	}
	for (auto& entry : _providers) {
		if (requirements.Contains(entry.request) && entry.ready &&
			!entry.provider->Resize(sourceExtent)) {
			entry.ready = false;
			_zeroMotionProvider.Reset(FrameGuidanceResetReason::ProviderFailure);
			Logger::Get().Warn(fmt::format("Frame Guidance resize failed: method={} quality={}; using Zero Motion",
				uint32_t(entry.request.method), entry.request.quality));
		}
		entry.view = {};
	}

	_sourceExtent = sourceExtent;
	if (_adapterCache) _adapterCache->Reset();
	if (_gpuTiming) _gpuTiming->Reset();
	_hasCachedFrame = false;
	_view = {};
	_zeroView = {};
	return true;
}

FrameGuidanceConsumerViews FrameGuidanceService::GetConsumerViews(
	FrameGuidanceFrameId frameId,
	FrameGuidanceExtent targetExtent,
	MotionVectorRequest request
) noexcept {
	// Every enabled consumer uses the session's selected provider. Disabled
	// consumers still get Zero guidance, regardless of other effects' requests.
	request = FrameGuidanceRequirements::ResolveConsumer(request, _selectedMotionRequest);
	const auto it = std::ranges::find(_providers, request, &ProviderEntry::request);
	const FrameGuidanceView& requestedView = it != _providers.end() ? it->view : _zeroView;
	// Preserve provider failure provenance even if adaptation/coherence fails.
	const auto finish = [&](FrameGuidanceConsumerViews result) noexcept {
		if (request.method == OpticalFlowMethod::None || it == _providers.end()) {
			result.motionAvailability = FrameGuidanceAvailability::Unavailable;
			result.produced.motionAvailability = FrameGuidanceAvailability::Unavailable;
			return result;
		}
		if (!it->ready) result.motionAvailability = FrameGuidanceAvailability::ProviderStopped;
		else if (it->consecutiveFailures) result.motionAvailability = FrameGuidanceAvailability::ProviderFailed;
		else if (result.produced.IsValidFor(frameId, targetExtent)) {
			const auto& motion = result.produced.motion.metadata;
			if (!motion.isZero) result.motionAvailability = FrameGuidanceAvailability::Valid;
			else if (motion.requiresHistoryReset && motion.resetReason != FrameGuidanceResetReason::ProviderFailure)
				result.motionAvailability = FrameGuidanceAvailability::ResetOnly;
		}
		result.produced.motionAvailability = result.motionAvailability;
		return result;
	};
	if (!targetExtent.IsValid() ||
		!requestedView.IsValidFor(frameId, _sourceExtent) ||
		!_zeroView.IsValidFor(frameId, _sourceExtent)) {
		return finish({});
	}
	if (targetExtent == _sourceExtent) {
		return finish({ requestedView, _zeroView, false,
			request.method != OpticalFlowMethod::None &&
			requestedView.motion.metadata.isZero });
	}
	if (!_adapterCache) {
		_adapterCache = std::make_unique<AdapterCache>();
		if (!_resources || !_adapterCache->Initialize(*_resources)) {
			_adapterCache.reset();
			Logger::Get().Warn(
				"Frame Guidance consumer-size adaptation is unavailable");
			return finish({});
		}
	}
	return finish(_adapterCache->Adapt(
		requestedView, _zeroView, frameId, _sourceExtent, targetExtent,
		request));
}

FrameGuidanceConsumerViews FrameGuidanceService::AdaptConsumerViews(
	const FrameGuidanceView& produced, const FrameGuidanceView& zero,
	FrameGuidanceExtent targetExtent) noexcept {
	const auto frameId = zero.depth.metadata.frameId;
	const auto sourceExtent = zero.depth.metadata.sourceExtent;
	if (!targetExtent.IsValid() || !produced.IsValidFor(frameId,sourceExtent) ||
		!zero.IsValidFor(frameId,sourceExtent)) return {};
	const auto availability = Availability(produced);
	if (targetExtent == sourceExtent) {
		return {produced,zero,false,availability != FrameGuidanceAvailability::Valid &&
			availability != FrameGuidanceAvailability::Unavailable,availability};
	}
	if (!_adapterCache) {
		if (!_resources) return {};
		auto cache = std::make_unique<AdapterCache>();
		if (!cache->Initialize(*_resources)) return {};
		_adapterCache = std::move(cache);
	}
	// This view is already the selected, retained provider result. Do not resolve
	// a request against the current physical frame's provider or source extent.
	return _adapterCache->Adapt(produced,zero,frameId,sourceExtent,targetExtent,{});
}

void FrameGuidanceService::ResetHistory(
	FrameGuidanceResetReason reason
) noexcept {
	Logger::Get().Info(fmt::format(
		"Frame Guidance history reset: reason={}", ResetReasonName(reason)));
	_zeroDepthProvider.Reset(reason);
	_zeroMotionProvider.Reset(reason);
	for (auto& entry : _providers) {
		if (entry.provider) entry.provider->Reset(reason);
		entry.view = {};
	}
	_view = {};
	if (_adapterCache) _adapterCache->Reset();
	if (_gpuTiming) _gpuTiming->Reset();
	_hasCachedFrame = false;
}

const FrameGuidanceView& FrameGuidanceService::_Produce(
	const FrameGuidanceFrame& frame,
	const FrameGuidanceRequirements& requirements
) noexcept {
	auto* dc = _resources->GetD3DDC();
	const auto* activeProvider = _ActiveMotionProvider();
	const bool providerHasOwnTiming = activeProvider && activeProvider->LastGpuMilliseconds() >= 0.0;
	auto* timing = (_gpuTiming && (_timingEnabled || NativeBackendTiming::Enabled) && !providerHasOwnTiming) ? _gpuTiming->Begin(dc, frame) : nullptr;
	auto endTiming = wil::scope_exit([&] { GpuTiming::End(dc, timing); });
	if (!_hasLoggedRequirements || requirements != _lastLoggedRequirements) {
		Logger::Get().Info(fmt::format("Frame Guidance selected shared provider: method={} quality={} instances={}",
			uint32_t(_selectedMotionRequest.method), _selectedMotionRequest.quality, _providers.size()));
		_lastLoggedRequirements = requirements;
		_hasLoggedRequirements = true;
	}
	DepthProviderOutput zeroDepth;
	MotionVectorProviderOutput zeroMotion;
	if (!_zeroDepthProvider.BeginFrame(frame, zeroDepth) ||
		!_zeroMotionProvider.BeginFrame(frame, zeroMotion) ||
		!zeroDepth.depth.IsValid(
			DXGI_FORMAT_R32_FLOAT, frame.frameId, frame.sourceExtent) ||
		!zeroMotion.motion.IsValid(
			DXGI_FORMAT_R16G16_FLOAT, frame.frameId, frame.sourceExtent) ||
		!zeroMotion.confidence.IsValid(
			DXGI_FORMAT_R8_UNORM, frame.frameId, frame.sourceExtent)) {
		Logger::Get().Error("Produce zero Frame Guidance failed");
		_view = {};
		_zeroView = {};
		_hasCachedFrame = false;
		return _view;
	}
	_zeroView = {
		.depth = zeroDepth.depth,
		.motion = zeroMotion.motion,
		.confidence = zeroMotion.confidence,
		.requiresHistoryReset =
			zeroDepth.depth.metadata.requiresHistoryReset ||
			zeroMotion.motion.metadata.requiresHistoryReset
	};

	const auto produceMethod = [&](const FrameGuidanceFrame& providerFrame,
		const FrameGuidanceView& providerZero, IMotionVectorProvider* provider, bool& ready,
		bool& fallbackActive, uint32_t& consecutiveFailures, bool requested,
		std::string_view methodName) noexcept {
		if (!requested) return providerZero;

		MotionVectorProviderOutput motion;
		const bool attempted = ready && provider;
		const bool valid = attempted && provider->BeginFrame(providerFrame, motion) &&
			motion.motion.IsValid(
				DXGI_FORMAT_R16G16_FLOAT, providerFrame.frameId, providerFrame.sourceExtent) &&
			motion.confidence.IsValid(
				DXGI_FORMAT_R8_UNORM, providerFrame.frameId, providerFrame.sourceExtent) &&
			motion.motion.metadata.validRegion ==
				motion.confidence.metadata.validRegion &&
			motion.motion.metadata.validRegion == providerZero.depth.metadata.validRegion;
		const bool transition = fallbackActive != !valid;
		fallbackActive = !valid;
		if (!valid) {
			motion = {providerZero.motion, providerZero.confidence};
			if (attempted && ++consecutiveFailures >= 3) {
				ready = false;
				Logger::Get().Warn(fmt::format(
					"Frame Guidance {} stopped after {} consecutive failures; "
					"using Zero Motion for this scaling session",
					methodName, consecutiveFailures));
			}
		} else {
			consecutiveFailures = 0;
		}
		if (transition) {
			for (auto* resource : { &motion.motion, &motion.confidence, &motion.reverseMotion, &motion.reverseConfidence }) {
				resource->metadata.resetReason = FrameGuidanceResetReason::ProviderFailure;
				resource->metadata.requiresHistoryReset = true;
			}
		}

		FrameGuidanceView result{
			.depth = providerZero.depth,
			.motion = motion.motion,
			.confidence = motion.confidence,
			.requiresHistoryReset =
				providerZero.depth.metadata.requiresHistoryReset ||
				motion.motion.metadata.requiresHistoryReset ||
				motion.confidence.metadata.requiresHistoryReset
		};
		result.reverseMotion = motion.reverseMotion;
		result.reverseConfidence = motion.reverseConfidence;
		result.motionPair = motion.motionPair;
		result.motionAvailability = !valid ? (ready ? FrameGuidanceAvailability::ProviderFailed : FrameGuidanceAvailability::ProviderStopped) :
			(!motion.motion.metadata.isZero ? FrameGuidanceAvailability::Valid :
			(motion.motion.metadata.requiresHistoryReset ? FrameGuidanceAvailability::ResetOnly : FrameGuidanceAvailability::Unavailable));
		if (!result.IsValidFor(providerFrame.frameId, providerFrame.sourceExtent)) {
			Logger::Get().Warn(fmt::format(
				"Frame Guidance {} coherence failure at frameId={}; using Zero",
				methodName, providerFrame.frameId));
			result = providerZero;
			result.requiresHistoryReset = true;
			result.motionAvailability = FrameGuidanceAvailability::ProviderFailed;
		}
		return result;
	};

	const auto methodDisplayName = [](OpticalFlowMethod method) noexcept -> std::string_view {
		switch (method) {
		case OpticalFlowMethod::Nvidia: return "NVOF";
		case OpticalFlowMethod::Amd: return "AMD OF";
		case OpticalFlowMethod::LaminarDis: return "Laminar OF (DIS++)";
		case OpticalFlowMethod::LaminarCpmLk: return "Laminar OF (CPM-LK)";
		default: return "Unknown OF";
		}
	};
	for (auto& entry : _providers) {
		if (!requirements.Contains(entry.request)) continue;
		entry.view = produceMethod(frame, _zeroView, entry.provider.get(), entry.ready, entry.fallbackActive,
			entry.consecutiveFailures, true, methodDisplayName(entry.request.method));
	}
	const auto primary = std::ranges::find(_providers, requirements.FirstMotion(), &ProviderEntry::request);
	_view = primary == _providers.end() ? _zeroView : primary->view;
	_cachedFrameId = frame.frameId;
	_cachedRequirements = requirements;
	_hasCachedFrame = true;
	return _view;
}

}
