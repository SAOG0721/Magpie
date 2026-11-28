#pragma once
#include <string>
#include "DLSSNRColorShader.h"

namespace Magpie {
inline const std::string DLSSNR_STACKING_SHADER = std::string(DLSSNR_COLOR_HLSL) + R"hlsl(
Texture2D<float4> Input : register(t0);
Texture2D<float4> Raw : register(t1);
Texture2D<float2> Motion : register(t2);
Texture2D<float> Confidence : register(t3);
Texture2DArray<float4> PastInput : register(t4);
Texture2DArray<float4> PastRaw : register(t5);
Texture2DArray<float2> PastMotion : register(t6);
Texture2DArray<float> PastConfidence : register(t7);
RWTexture2D<float4> Output : register(u0);
SamplerState LinearClamp : register(s0);

cbuffer Settings : register(b0) {
    uint2 Size; uint HistoryCount; uint Route;
    uint4 Region;
    uint4 Slices;
    float4 Weights;
    uint Hdr; uint EnforceZero; uint2 Reserved;
};

bool Inside(float2 p) {
    return all(p >= float2(Region.xy)) && all(p <= float2(Region.zw)-1);
}
float2 UV(float2 p) {
    return (p+.5)/float2(Size);
}
float3 Guide(float3 c) {
    return Hdr ? c/(1+abs(c)) : c;
}
// A bilinear lookup at the midpoint of the local 2x2 footprint is its box average.
float2 LowUV(float2 p) {
    return UV(min(p+.5,float2(Region.zw)-1));
}
float4 FinalColor(float3 color, float alpha) {
    [branch] if (Hdr) color = clamp(color,-65504,65504);
    else color = FinalizeSDRColor(color);
    return float4(color,alpha);
}

void ComposeStack(uint3 id, bool twoLayers) {
    if (any(id.xy >= Size)) return;
    const int3 at = int3(id.xy,0);
    const float4 original = Input.Load(at);
    const float4 current = Raw.Load(at);
    if (!all(isfinite(original)) || !all(isfinite(current))) {
        Output[id.xy] = all(isfinite(original)) ? FinalColor(original.rgb,original.a) : float4(0,0,0,1);
        return;
    }
    const float3 correction = current.rgb-original.rgb;
    float2 position = id.xy;
    if (!HistoryCount || !Inside(position) || (EnforceZero && all(correction == 0))) {
        Output[id.xy] = FinalColor(current.rgb,current.a);
        return;
    }
    float3 historyCorrection = 0;
    float3 before = Guide(original.rgb);
    float trust = 1;
    const float3 today = before;
    const uint count = twoLayers ? min(1,HistoryCount) : HistoryCount;
    [loop] for (uint i=0; i<count; ++i) {
        float2 mv;
        float confidence;
        if (twoLayers || i == 0) {
            mv = Motion.Load(at);
            confidence = Confidence.Load(at);
        } else {
            const float3 uv = float3(UV(position),Slices[i-1]);
            mv = PastMotion.SampleLevel(LinearClamp,uv,0);
            confidence = PastConfidence.SampleLevel(LinearClamp,uv,0);
        }
        if (!all(isfinite(mv)) || !isfinite(confidence)) break;
        position += mv;
        if (!Inside(position)) break;
        const float3 oldUv = float3(UV(position),Slices[i]);
        const float3 old = PastInput.SampleLevel(LinearClamp,oldUv,0).rgb;
        if (!all(isfinite(old))) break;
        const float3 oldGuide = Guide(old);
        // Reject each crossed correspondence as well as accumulated drift from
        // today's image. A broken link also excludes anything older than it.
        const float3 delta = max(abs(oldGuide-before),abs(oldGuide-today));
        const float mismatch = max(delta.r,max(delta.g,delta.b));
        trust *= smoothstep(.1,.5,confidence)*(1-smoothstep(.025,.10,mismatch));
        if (Route == 1) trust *= 1-smoothstep(.5,2.5,length(mv));
        if (trust <= .001) break;
        before = oldGuide;
        float3 layer;
        if (Route == 4) {
            const float3 lowUv = float3(LowUV(position),Slices[i]);
            layer = PastRaw.SampleLevel(LinearClamp,lowUv,0).rgb-PastInput.SampleLevel(LinearClamp,lowUv,0).rgb;
        } else layer = PastRaw.SampleLevel(LinearClamp,oldUv,0).rgb-old;
        if (!all(isfinite(layer)) || (Route == 3 && dot(correction,layer)<0)) continue;
        const float weight = Weights[i]*trust;
        historyCorrection += weight*layer;
    }
    // Add the aligned signed corrections to this frame's full NR result.
    Output[id.xy] = FinalColor(current.rgb + historyCorrection,current.a);
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    ComposeStack(id,false);
}

[numthreads(8,8,1)]
void mainTwoLayers(uint3 id : SV_DispatchThreadID) {
    ComposeStack(id,true);
}
)hlsl";
}
