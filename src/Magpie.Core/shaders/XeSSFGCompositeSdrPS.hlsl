Texture2D<float4> sceneTex : register(t0);
Texture2D<float4> uiTex : register(t1);

float4 main(float4 pos : SV_POSITION) : SV_Target {
	int3 coord = int3(int2(pos.xy), 0);
	float4 scene = sceneTex.Load(coord);
	float4 ui = uiTex.Load(coord);
	float3 outRgb = ui.rgb + (1.0 - saturate(ui.a)) * scene.rgb;
	return float4(saturate(outRgb), 1.0);
}
