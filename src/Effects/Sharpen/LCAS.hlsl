// This is a combination of linear interpolation and light version of cas

//!MAGPIE EFFECT
//!VERSION 4

//!PARAMETER
//!LABEL Sharpness
//!DEFAULT 0.5
//!MIN 0
//!MAX 1
//!STEP 0.01
float sharpness;

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
Texture2D OUTPUT;

//!SAMPLER
//!FILTER LINEAR
SamplerState sam;

//!PASS 1
//!IN INPUT
//!OUT OUTPUT
//!BLOCK_SIZE 16
//!NUM_THREADS 64

#ifdef MP_HDR_COMPATIBILITY
float3 LcasHdrToWork(float3 c) {
	return c / (1.0 + abs(c));
}

float3 LcasWorkToHdr(float3 y) {
	return y / max(1.0 - abs(y), 1e-4);
}
#endif

float3 LCAS(uint2 ip, float peak) {

	float2 pos = (ip + 0.5f) * GetOutputPt();
	float2 inputPt = GetInputPt();

	// fetch a 3x3 neighborhood around the pixel 'e',
	//	a b c
	//	d(e)f
	//	g h i
	float3 a = INPUT.SampleLevel(sam, pos + float2(-inputPt.x, -inputPt.y), 0).rgb;
	float3 b = INPUT.SampleLevel(sam, pos + float2(0, -inputPt.y), 0).rgb;
	float3 c = INPUT.SampleLevel(sam, pos + float2(inputPt.x, -inputPt.y), 0).rgb;
	float3 d = INPUT.SampleLevel(sam, pos + float2(-inputPt.x, 0), 0).rgb;
	float3 f = INPUT.SampleLevel(sam, pos + float2(inputPt.x, 0), 0).rgb;
	float3 g = INPUT.SampleLevel(sam, pos + float2(-inputPt.x, inputPt.y), 0).rgb;
	float3 h = INPUT.SampleLevel(sam, pos + float2(0, inputPt.y), 0).rgb;
	float3 i = INPUT.SampleLevel(sam, pos + float2(inputPt.x, inputPt.y), 0).rgb;

#ifdef MP_HDR_COMPATIBILITY
	a = LcasHdrToWork(a);
	b = LcasHdrToWork(b);
	c = LcasHdrToWork(c);
	d = LcasHdrToWork(d);
	f = LcasHdrToWork(f);
	g = LcasHdrToWork(g);
	h = LcasHdrToWork(h);
	i = LcasHdrToWork(i);
#endif

	float3 x = a + c + g + i;
	float3 y = b + d + f + h;
	
#ifdef MP_HDR_COMPATIBILITY
	float3 e = LcasHdrToWork(INPUT.SampleLevel(sam, pos + float2(inputPt.x * 0.25, inputPt.y * 0.5), 0).rgb);
	e += LcasHdrToWork(INPUT.SampleLevel(sam, pos + float2(-inputPt.x * 0.25, -inputPt.y * 0.5), 0).rgb);
	e += LcasHdrToWork(INPUT.SampleLevel(sam, pos + float2(inputPt.x * 0.5, -inputPt.y * 0.25), 0).rgb);
	e += LcasHdrToWork(INPUT.SampleLevel(sam, pos + float2(-inputPt.x * 0.5, inputPt.y * 0.25), 0).rgb);
	e /= 4;
#else
	float3 e = INPUT.SampleLevel(sam, pos + float2(inputPt.x * 0.25, inputPt.y * 0.5), 0).rgb;
	e += INPUT.SampleLevel(sam, pos + float2(-inputPt.x * 0.25, -inputPt.y * 0.5), 0).rgb;
	e += INPUT.SampleLevel(sam, pos + float2(inputPt.x * 0.5, -inputPt.y * 0.25), 0).rgb;
	e += INPUT.SampleLevel(sam, pos + float2(-inputPt.x * 0.5, inputPt.y * 0.25), 0).rgb;
	e /= 4;
#endif

	// Soft min and max.
	//  a b c
	//  d e f
	//  g h i
	float3 mnRGB = min(min(min(min(d, e), min(f, b)), h), min(min(a, i), min(c, g)));

	float3 mxRGB = max(max(max(max(d, e), max(f, b)), h), max(max(a, i), max(c, g)));

	// Shaping amount of sharpening.
#ifdef MP_HDR_COMPATIBILITY
	float3 wRGB = sqrt(saturate(min(mnRGB, 1.0 - mxRGB) / max(mxRGB, 1e-6))) * peak;
#else
	float3 wRGB = sqrt(min(mnRGB, 1.0 - mxRGB) / mxRGB) * peak;
#endif

	// Filter shape.
	//  w w w 
	//  w 1 w
	//  w w w 
	float3 color = ((x + y) * wRGB + (e * 5.0 - (x + y * 2.0 + e * 4.0) / 4.0)) / (1.0 + 8.0 * wRGB);
#ifdef MP_HDR_COMPATIBILITY
	return LcasWorkToHdr(clamp((color + clamp(color, mnRGB, mxRGB) * 4.0) / 5.0, -0.9999, 0.9999));
#else
	return (color + clamp(color, mnRGB, mxRGB) * 4.0) / 5.0;
#endif
}

void Pass1(uint2 blockStart, uint3 threadId) {
	uint2 gxy = blockStart + Rmp8x8(threadId.x);

	const uint2 outputSize = GetOutputSize();
	if (gxy.x >= outputSize.x || gxy.y >= outputSize.y) {
		return;
	}

	const float peak = lerp(0, -0.1111111111111111, sharpness);

	OUTPUT[gxy] = float4(LCAS(gxy, peak), 1);

	gxy.x += 8u;
	OUTPUT[gxy] = float4(LCAS(gxy, peak), 1);

	gxy.y += 8u;
	OUTPUT[gxy] = float4(LCAS(gxy, peak), 1);

	gxy.x -= 8u;
	OUTPUT[gxy] = float4(LCAS(gxy, peak), 1);
}
