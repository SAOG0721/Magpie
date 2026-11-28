// Captured-frame, no-jitter approximation of SMAA 4x for Magpie.
// It cycles the official four subsample-index sets without shifting the image.
// Native SMAA 4x also requires 2x MSAA scene subsamples, which are unavailable.

//!MAGPIE EFFECT
//!VERSION 4
//!SORT_NAME SMAA_7_4X_NO_JITTER_EXPERIMENTAL
//!USE _DYNAMIC

//!PARAMETER
//!LABEL History weight
//!DEFAULT 0.75
//!MIN 0.0
//!MAX 0.95
//!STEP 0.05
float historyWeight;

//!PARAMETER
//!LABEL History rejection
//!DEFAULT 8.0
//!MIN 0.0
//!MAX 32.0
//!STEP 0.5
float historyRejection;

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
Texture2D OUTPUT;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R8G8_UNORM
Texture2D edgesTex;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R8G8B8A8_UNORM
Texture2D blendTex;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R16G16B16A16_FLOAT
Texture2D currentTex;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R16G16B16A16_FLOAT
Texture2D historyTex;

//!TEXTURE
//!SOURCE AreaTex.dds
//!FORMAT R8G8B8A8_UNORM
Texture2D areaTex;

//!TEXTURE
//!SOURCE SearchTex.dds
//!FORMAT R8_UNORM
Texture2D searchTex;

//!SAMPLER
//!FILTER POINT
SamplerState PointSampler;

//!SAMPLER
//!FILTER LINEAR
SamplerState LinearSampler;

//!COMMON

#define SMAA_RT_METRICS float4(GetInputPt(), GetInputSize())
#define SMAA_LINEAR_SAMPLER LinearSampler
#define SMAA_POINT_SAMPLER PointSampler
#define SMAA_PRESET_ULTRA
#include "SMAA.hlsli"

float4 TemporalSubsampleIndices() {
	switch (GetFrameCount() & 3) {
	case 0: return float4(5, 3, 1, 3);
	case 1: return float4(4, 6, 2, 3);
	case 2: return float4(3, 5, 1, 4);
	default: return float4(6, 4, 2, 4);
	}
}

//!PASS 1
//!DESC Luma edge detection without jitter
//!STYLE PS
//!IN INPUT
//!OUT edgesTex

float2 Pass1(float2 pos) {
	return SMAALumaEdgeDetectionPS(pos, INPUT);
}

//!PASS 2
//!DESC Four-phase blending weights
//!STYLE PS
//!IN edgesTex, areaTex, searchTex
//!OUT blendTex

float4 Pass2(float2 pos) {
	return SMAABlendingWeightCalculationPS(
		pos, edgesTex, areaTex, searchTex, TemporalSubsampleIndices());
}

//!PASS 3
//!DESC Neighborhood blending
//!STYLE PS
//!IN INPUT, blendTex
//!OUT currentTex

float4 Pass3(float2 pos) {
	return SMAANeighborhoodBlendingPS(pos, INPUT, blendTex);
}

//!PASS 4
//!DESC Clamped temporal resolve
//!STYLE PS
//!IN currentTex, historyTex
//!OUT OUTPUT

float4 Pass4(float2 pos) {
	const float2 pt = GetInputPt();
	float4 current = currentTex.SampleLevel(PointSampler, pos, 0);
	float3 neighborhoodMin = current.rgb;
	float3 neighborhoodMax = current.rgb;

	[unroll]
	for (int y = -1; y <= 1; ++y) {
		[unroll]
		for (int x = -1; x <= 1; ++x) {
			float3 sampleColor = currentTex.SampleLevel(
				PointSampler, pos + float2(x, y) * pt, 0).rgb;
			neighborhoodMin = min(neighborhoodMin, sampleColor);
			neighborhoodMax = max(neighborhoodMax, sampleColor);
		}
	}

	float4 history = historyTex.SampleLevel(PointSampler, pos, 0);
	history.rgb = clamp(history.rgb, neighborhoodMin, neighborhoodMax);
#ifdef MP_HDR_COMPATIBILITY
	float3 difference = abs(history.rgb / (1.0 + abs(history.rgb)) - current.rgb / (1.0 + abs(current.rgb)));
#else
	float3 difference = abs(history.rgb - current.rgb);
#endif
	float maxDifference = max(difference.r, max(difference.g, difference.b));
	float confidence = saturate(1.0 - maxDifference * historyRejection);
	float validHistory = step(0.5, history.a);
	float weight = historyWeight * confidence * validHistory;

	return float4(lerp(current.rgb, history.rgb, weight), 1.0);
}

//!PASS 5
//!DESC Store history
//!STYLE PS
//!IN OUTPUT
//!OUT historyTex

float4 Pass5(float2 pos) {
	return OUTPUT.SampleLevel(PointSampler, pos, 0);
}
