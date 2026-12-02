Texture2D<float4> sceneTex : register(t0);
Texture2D<float4> uiTex : register(t1);

float DecodePq(float value) {
	const float m1 = 2610.0 / 16384.0;
	const float m2 = 2523.0 / 32.0;
	const float c1 = 3424.0 / 4096.0;
	const float c2 = 2413.0 / 128.0;
	const float c3 = 2392.0 / 128.0;
	float p = pow(max(saturate(value), 0.0), 1.0 / m2);
	return pow(max(max(p - c1, 0.0) / max(c2 - c3 * p, 1e-6), 0.0), 1.0 / m1) * 10000.0;
}

float EncodePq(float value) {
	const float m1 = 2610.0 / 16384.0;
	const float m2 = 2523.0 / 32.0;
	const float c1 = 3424.0 / 4096.0;
	const float c2 = 2413.0 / 128.0;
	const float c3 = 2392.0 / 128.0;
	float p = pow(max(value, 0.0) / 10000.0, m1);
	return saturate(pow(max((c1 + c2 * p) / (1.0 + c3 * p), 0.0), m2));
}

float3 Rec709ToRec2020(float3 value) {
	return float3(
		dot(value, float3(0.6274040, 0.3292820, 0.0433136)),
		dot(value, float3(0.0690970, 0.9195400, 0.0113612)),
		dot(value, float3(0.0163916, 0.0880132, 0.8955950)));
}

struct PsOutput {
	float4 backBuffer : SV_Target0;
	float4 uiPq : SV_Target1;
};

PsOutput main(float4 pos : SV_POSITION) {
	int3 coord = int3(int2(pos.xy), 0);
	float4 scenePq = sceneTex.Load(coord);
	float4 ui = uiTex.Load(coord);

	float3 scene2020 = float3(
		DecodePq(scenePq.r),
		DecodePq(scenePq.g),
		DecodePq(scenePq.b));
	float3 ui2020 = max(Rec709ToRec2020(ui.rgb * 80.0), 0.0);
	float uiAlpha = saturate(ui.a);
	float3 blended2020 = ui2020 + (1.0 - uiAlpha) * scene2020;

	PsOutput output;
	output.backBuffer = float4(
		EncodePq(blended2020.r),
		EncodePq(blended2020.g),
		EncodePq(blended2020.b),
		1.0);
	output.uiPq = float4(
		EncodePq(ui2020.r),
		EncodePq(ui2020.g),
		EncodePq(ui2020.b),
		uiAlpha);
	return output;
}
