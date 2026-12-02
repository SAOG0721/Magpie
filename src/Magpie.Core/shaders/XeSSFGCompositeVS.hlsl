float4 main(uint vertexId : SV_VertexID) : SV_POSITION {
	float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
	return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
