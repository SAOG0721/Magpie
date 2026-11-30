// 自适应锐化算法（groupshared 分块 + O(n) 极值 + FP16 优化）
// 移植自 https://github.com/libretro/slang-shaders/blob/master/sharpen/shaders/adaptive-sharpen.slang
//
// Adaptive sharpen - version 2015-05-15 - (requires ps >= 3.0)
// Tuned for use post resize, EXPECTS FULL RANGE GAMMA LIGHT


//!MAGPIE EFFECT
//!VERSION 4
//!CAPABILITY FP16

#include "../StubDefs.hlsli"


//!PARAMETER
//!LABEL Sharpness
//!DEFAULT 0.8
//!MIN 0
//!MAX 2
//!STEP 0.01

// Main control of sharpening strength [>0]
// 0.3 <-> 2.0 is a reasonable range of values
float curveHeight;

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
Texture2D OUTPUT;

//!SAMPLER
//!FILTER POINT
SamplerState sam;


//!PASS 1
//!IN INPUT
//!OUT OUTPUT
//!BLOCK_SIZE 8
//!NUM_THREADS 64

// Defined values under this row are "optimal" DO NOT CHANGE IF YOU ARE NOT SURE!

#define curveslope      (curveHeight*1.5f)   // Sharpening curve slope, edge region
#define D_overshoot     0.016f                // Max dark overshoot before max compression
#define D_comp_ratio    0.250f                // Max compression ratio, dark overshoot (1/0.25=4x)
#define L_overshoot     0.004f                // Max light overshoot before max compression
#define L_comp_ratio    0.167f                // Max compression ratio, light overshoot (1/0.167=6x)
#define max_scale_lim   10.0f                 // Abs change before max compression (1/10=+-10%)

// Colour to greyscale, fast approx gamma
MF CtG(MF3 RGB) { return sqrt(MF(1.0f / 3.0f) * dot(RGB, RGB)); }

#ifdef MP_HDR_COMPATIBILITY
float3 AsHdrToWork(float3 c) {
	float3 a = abs(c);
	return sign(c) * sqrt(a / (1.0f + a));
}

float3 AsWorkToHdr(float3 y) {
	float3 clamped = clamp(y, -0.9995f, 0.9995f);
	float3 u = clamped * clamped;
	return sign(clamped) * (u / max(1.0f - u, 1e-4f));
}
#endif

groupshared MF4 sTile[14][14];

void UpdateExtrema(MF v, inout MF min1, inout MF min2, inout MF max1, inout MF max2) {
	if (v < min1) {
		min2 = min1;
		min1 = v;
	} else if (v < min2) {
		min2 = v;
	}
	if (v > max1) {
		max2 = max1;
		max1 = v;
	} else if (v > max2) {
		max2 = v;
	}
}

void Pass1(uint2 blockStart, uint3 threadId) {
	const float2 inputPt = GetInputPt();
	const int2 tileOrigin = int2(blockStart) - 3;

	// Cooperatively load 14x14 = 196 pixels across 64 threads (<= 4 samples/thread)
	[unroll]
	for (uint idx = threadId.x; idx < 196u; idx += 64u) {
		const uint ty = idx / 14u;
		const uint tx = idx - ty * 14u;
		const float2 uv = (float2(tileOrigin + int2(tx, ty)) + 0.5f) * inputPt;
		float3 rgb = INPUT.SampleLevel(sam, uv, 0).rgb;
#ifdef MP_HDR_COMPATIBILITY
		rgb = AsHdrToWork(rgb);
#endif
		const MF3 mrgb = MF3(rgb);
		sTile[ty][tx] = MF4(mrgb, CtG(mrgb));
	}

	GroupMemoryBarrierWithGroupSync();

	const uint lx = threadId.x & 7u;
	const uint ly = threadId.x >> 3u;
	const uint2 destPos = blockStart + uint2(lx, ly);
	const uint2 outputSize = GetOutputSize();
	if (destPos.x >= outputSize.x || destPos.y >= outputSize.y) {
		return;
	}

	const uint cx = lx + 3u;
	const uint cy = ly + 3u;

	const MF4 c0 = sTile[cy][cx];
	const MF4 c1 = sTile[cy - 1][cx - 1];
	const MF4 c2 = sTile[cy - 1][cx];
	const MF4 c3 = sTile[cy - 1][cx + 1];
	const MF4 c4 = sTile[cy][cx - 1];
	const MF4 c5 = sTile[cy][cx + 1];
	const MF4 c6 = sTile[cy + 1][cx - 1];
	const MF4 c7 = sTile[cy + 1][cx];
	const MF4 c8 = sTile[cy + 1][cx + 1];

	const MF4 c9  = sTile[cy - 2][cx];
	const MF4 c10 = sTile[cy][cx - 2];
	const MF4 c11 = sTile[cy][cx + 2];
	const MF4 c12 = sTile[cy + 2][cx];

	const MF k13 = sTile[cy + 3][cx].w;
	const MF k14 = sTile[cy + 2][cx + 1].w;
	const MF k15 = sTile[cy + 2][cx - 1].w;
	const MF k16 = sTile[cy][cx + 3].w;
	const MF k17 = sTile[cy + 1][cx + 2].w;
	const MF k18 = sTile[cy - 1][cx + 2].w;
	const MF k19 = sTile[cy][cx - 3].w;
	const MF k20 = sTile[cy + 1][cx - 2].w;
	const MF k21 = sTile[cy - 1][cx - 2].w;
	const MF k22 = sTile[cy - 3][cx].w;
	const MF k23 = sTile[cy - 2][cx + 1].w;
	const MF k24 = sTile[cy - 2][cx - 1].w;

	// Blur, gauss 3x3
	const MF3 blur = (MF(2.0f) * (c2.rgb + c4.rgb + c5.rgb + c7.rgb) +
		(c1.rgb + c3.rgb + c6.rgb + c8.rgb) + MF(4.0f) * c0.rgb) * MF(1.0f / 16.0f);
	const float blur_Y = float(blur.r + blur.g + blur.b) * (1.0f / 3.0f);

	// Edge detection
	const MF3 diffSum = abs(blur - c0.rgb) + abs(blur - c1.rgb) + abs(blur - c2.rgb) + abs(blur - c3.rgb) +
		abs(blur - c4.rgb) + abs(blur - c5.rgb) + abs(blur - c6.rgb) + abs(blur - c7.rgb) + abs(blur - c8.rgb) +
		MF(0.25f) * (abs(blur - c9.rgb) + abs(blur - c10.rgb) + abs(blur - c11.rgb) + abs(blur - c12.rgb));
	float edge = length(float3(diffSum)) * (1.0f / 3.0f);
	edge *= min(0.8f + 2.7f * exp2(-7.4f * blur_Y), 3.2f);

	const MF c0_Y = c0.w;

	// Partial laplacian outer pixel weighting scheme
	const float mdiff_c0 = 0.03f + 4.0f * float(
		abs(c0_Y - c2.w) + abs(c0_Y - c4.w) + abs(c0_Y - c5.w) + abs(c0_Y - c7.w) +
		MF(0.25f) * (abs(c0_Y - c1.w) + abs(c0_Y - c3.w) + abs(c0_Y - c6.w) + abs(c0_Y - c8.w)));

	const float mdiff_c9 = float(
		abs(c9.w - c2.w) + abs(c9.w - k24) + abs(c9.w - k23) + abs(c9.w - k22) +
		MF(0.5f) * (abs(c9.w - c1.w) + abs(c9.w - c3.w)));

	const float mdiff_c10 = float(
		abs(c10.w - k20) + abs(c10.w - k19) + abs(c10.w - k21) + abs(c10.w - c4.w) +
		MF(0.5f) * (abs(c10.w - c1.w) + abs(c10.w - c6.w)));

	const float mdiff_c11 = float(
		abs(c11.w - k17) + abs(c11.w - c5.w) + abs(c11.w - k18) + abs(c11.w - k16) +
		MF(0.5f) * (abs(c11.w - c3.w) + abs(c11.w - c8.w)));

	const float mdiff_c12 = float(
		abs(c12.w - k13) + abs(c12.w - k15) + abs(c12.w - c7.w) + abs(c12.w - k14) +
		MF(0.5f) * (abs(c12.w - c6.w) + abs(c12.w - c8.w)));

	const float4 weights = float4(
		min(mdiff_c0 / mdiff_c9, 2.0f),
		min(mdiff_c0 / mdiff_c10, 2.0f),
		min(mdiff_c0 / mdiff_c11, 2.0f),
		min(mdiff_c0 / mdiff_c12, 2.0f));

	const float neg_laplace = (
		0.25f * float(c2.w + c4.w + c5.w + c7.w) +
		float(c1.w + c3.w + c6.w + c8.w) +
		float(c9.w) * weights.x + float(c10.w) * weights.y +
		float(c11.w) * weights.z + float(c12.w) * weights.w)
		/ (5.0f + weights.x + weights.y + weights.z + weights.w);

	const float sharpen_val = 0.01f + (curveHeight / (curveslope * pow(edge, 3.5f) + 0.5f))
		- (curveHeight / (8192.0f * pow(edge * 2.2f, 4.5f) + 0.5f));

	float sharpdiff = (float(c0_Y) - neg_laplace) * (sharpen_val * 0.8f);

	// Exact top-2 / bottom-2 across all 25 kernel luma values (mathematically identical to partial cocktail sort)
	MF min1 = min(c0_Y, c1.w);
	MF min2 = max(c0_Y, c1.w);
	MF max1 = min2;
	MF max2 = min1;
	UpdateExtrema(c2.w,  min1, min2, max1, max2);
	UpdateExtrema(c3.w,  min1, min2, max1, max2);
	UpdateExtrema(c4.w,  min1, min2, max1, max2);
	UpdateExtrema(c5.w,  min1, min2, max1, max2);
	UpdateExtrema(c6.w,  min1, min2, max1, max2);
	UpdateExtrema(c7.w,  min1, min2, max1, max2);
	UpdateExtrema(c8.w,  min1, min2, max1, max2);
	UpdateExtrema(c9.w,  min1, min2, max1, max2);
	UpdateExtrema(c10.w, min1, min2, max1, max2);
	UpdateExtrema(c11.w, min1, min2, max1, max2);
	UpdateExtrema(c12.w, min1, min2, max1, max2);
	UpdateExtrema(k13,   min1, min2, max1, max2);
	UpdateExtrema(k14,   min1, min2, max1, max2);
	UpdateExtrema(k15,   min1, min2, max1, max2);
	UpdateExtrema(k16,   min1, min2, max1, max2);
	UpdateExtrema(k17,   min1, min2, max1, max2);
	UpdateExtrema(k18,   min1, min2, max1, max2);
	UpdateExtrema(k19,   min1, min2, max1, max2);
	UpdateExtrema(k20,   min1, min2, max1, max2);
	UpdateExtrema(k21,   min1, min2, max1, max2);
	UpdateExtrema(k22,   min1, min2, max1, max2);
	UpdateExtrema(k23,   min1, min2, max1, max2);
	UpdateExtrema(k24,   min1, min2, max1, max2);

	const float nmax = max(float(max1 + max2) * 0.5f, float(c0_Y));
	const float nmin = min(float(min1 + min2) * 0.5f, float(c0_Y));

	const float nmax_scale = max(1.0f / ((nmax - float(c0_Y)) + L_overshoot), max_scale_lim);
	const float nmin_scale = max(1.0f / ((float(c0_Y) - nmin) + D_overshoot), max_scale_lim);

	const float posDiff = max(sharpdiff, 0.0f);
	const float negDiff = min(sharpdiff, 0.0f);
	sharpdiff = lerp(tanh(posDiff * nmax_scale) / nmax_scale, posDiff, L_comp_ratio)
		+ lerp(tanh(negDiff * nmin_scale) / nmin_scale, negDiff, D_comp_ratio);

#ifdef MP_HDR_COMPATIBILITY
	OUTPUT[destPos] = float4(AsWorkToHdr(float3(c0.rgb) + sharpdiff), 1.0f);
#else
	OUTPUT[destPos] = float4(float3(c0.rgb) + sharpdiff, 1.0f);
#endif
}
