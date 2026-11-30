// Lanczos6 插值算法（分离双通道 FP16 优化）
// 移植自 https://github.com/libretro/common-shaders/blob/master/windowed/shaders/lanczos6.cg

//!MAGPIE EFFECT
//!VERSION 4
//!CAPABILITY FP16

#include "StubDefs.hlsli"

//!PARAMETER
//!LABEL Anti-ringing Strength
//!DEFAULT 0.5
//!MIN 0
//!MAX 1
//!STEP 0.01
float ARStrength;

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
//!WIDTH OUTPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R16G16B16A16_FLOAT
Texture2D tempTex;

//!TEXTURE
Texture2D OUTPUT;

//!SAMPLER
//!FILTER POINT
SamplerState sam;


//!PASS 1
//!STYLE PS
//!IN INPUT
//!OUT tempTex

#define FIX(c) max(abs(c), 1e-5)
#define PI 3.14159265359

float3 weight3(float x) {
	const float rcpRadius = 1.0f / 3.0f;
	float3 s = FIX(2.0f * PI * float3(x - 1.5f, x - 0.5f, x + 0.5f));
	return sin(s) * sin(s * rcpRadius) * rcp(s * s);
}

MF4 Pass1(float2 pos) {
	const float2 inputSize = GetInputSize();
	const float2 inputPt = GetInputPt();

	const float px = pos.x * inputSize.x;
	const float fx = frac(px + 0.5f);
	float3 taps1 = weight3(0.5f - fx * 0.5f);
	float3 taps2 = weight3(1.0f - fx * 0.5f);
	const float sum = dot(taps1, float3(1, 1, 1)) + dot(taps2, float3(1, 1, 1));
	const MF3 w1 = MF3(taps1 / sum);
	const MF3 w2 = MF3(taps2 / sum);

	const float baseX = px - fx - 2.0f;
	const MF3 s0 = MF3(INPUT.SampleLevel(sam, float2((baseX + 0.0f) * inputPt.x, pos.y), 0).rgb);
	const MF3 s1 = MF3(INPUT.SampleLevel(sam, float2((baseX + 1.0f) * inputPt.x, pos.y), 0).rgb);
	const MF3 s2 = MF3(INPUT.SampleLevel(sam, float2((baseX + 2.0f) * inputPt.x, pos.y), 0).rgb);
	const MF3 s3 = MF3(INPUT.SampleLevel(sam, float2((baseX + 3.0f) * inputPt.x, pos.y), 0).rgb);
	const MF3 s4 = MF3(INPUT.SampleLevel(sam, float2((baseX + 4.0f) * inputPt.x, pos.y), 0).rgb);
	const MF3 s5 = MF3(INPUT.SampleLevel(sam, float2((baseX + 5.0f) * inputPt.x, pos.y), 0).rgb);

	MF3 color = s0 * w1.x + s1 * w2.x + s2 * w1.y + s3 * w2.y + s4 * w1.z + s5 * w2.z;

	const MF3 minS = min(s2, s3);
	const MF3 maxS = max(s2, s3);
	color = lerp(color, clamp(color, minS, maxS), MF(ARStrength));

	return MF4(color, 1.0h);
}


//!PASS 2
//!STYLE PS
//!IN tempTex
//!OUT OUTPUT

#define FIX(c) max(abs(c), 1e-5)
#define PI 3.14159265359

float3 weight3(float x) {
	const float rcpRadius = 1.0f / 3.0f;
	float3 s = FIX(2.0f * PI * float3(x - 1.5f, x - 0.5f, x + 0.5f));
	return sin(s) * sin(s * rcpRadius) * rcp(s * s);
}

MF4 Pass2(float2 pos) {
	const float2 inputSize = GetInputSize();
	const float2 inputPt = GetInputPt();

	const float py = pos.y * inputSize.y;
	const float fy = frac(py + 0.5f);
	float3 taps1 = weight3(0.5f - fy * 0.5f);
	float3 taps2 = weight3(1.0f - fy * 0.5f);
	const float sum = dot(taps1, float3(1, 1, 1)) + dot(taps2, float3(1, 1, 1));
	const MF3 w1 = MF3(taps1 / sum);
	const MF3 w2 = MF3(taps2 / sum);

	const float baseY = py - fy - 2.0f;
	const MF3 s0 = MF3(tempTex.SampleLevel(sam, float2(pos.x, (baseY + 0.0f) * inputPt.y), 0).rgb);
	const MF3 s1 = MF3(tempTex.SampleLevel(sam, float2(pos.x, (baseY + 1.0f) * inputPt.y), 0).rgb);
	const MF3 s2 = MF3(tempTex.SampleLevel(sam, float2(pos.x, (baseY + 2.0f) * inputPt.y), 0).rgb);
	const MF3 s3 = MF3(tempTex.SampleLevel(sam, float2(pos.x, (baseY + 3.0f) * inputPt.y), 0).rgb);
	const MF3 s4 = MF3(tempTex.SampleLevel(sam, float2(pos.x, (baseY + 4.0f) * inputPt.y), 0).rgb);
	const MF3 s5 = MF3(tempTex.SampleLevel(sam, float2(pos.x, (baseY + 5.0f) * inputPt.y), 0).rgb);

	MF3 color = s0 * w1.x + s1 * w2.x + s2 * w1.y + s3 * w2.y + s4 * w1.z + s5 * w2.z;

	const MF3 minS = min(s2, s3);
	const MF3 maxS = max(s2, s3);
	color = lerp(color, clamp(color, minS, maxS), MF(ARStrength));

	return MF4(color, 1.0h);
}
