#pragma once
#include "DLSSNRLocalHistoryShader.h"
#include <string>

namespace Magpie {
// All history samples stay in their original source coordinates. Motion is
// composed by sampling each older vector at the already displaced position.
inline const std::string DLSSNR_PERFORMANCE_HLSL = std::string(DLSSNR_LOCAL_HISTORY_HLSL) + R"hlsl(
cbuffer Settings : register(b0) {
    uint2 Extent;
    uint2 SourceExtent;
    uint Age;
    uint Reproject;
    uint HasHistory;
    uint ProcessingMode;
    uint ConfidenceBits;
    uint RecoverNvidiaResidual;
    uint UseSourceGuide;
    uint Hdr;
    float HdrWhiteScale;
    uint3 Padding;
};
Texture2D<float4> CurrentColor : register(t0);
Texture2D<float4> HistoryDelta : register(t1);
Texture2D<float4> HistoryColor : register(t2);
Texture2D<float2> Motion0 : register(t3);
Texture2D<float2> Motion1 : register(t4);
Texture2D<float2> Motion2 : register(t5);
Texture2D<float2> Motion3 : register(t6);
Texture2D<float> Confidence0 : register(t7);
Texture2D<float> Confidence1 : register(t8);
Texture2D<float> Confidence2 : register(t9);
Texture2D<float> Confidence3 : register(t10);
Texture2D<float4> FullOutput : register(t11);
Texture2D<float4> CurrentSourceColor : register(t12);
Texture2D<float4> HistorySourceColor : register(t13);
SamplerState LinearClamp : register(s0);
RWTexture2D<float4> Output : register(u0);
RWTexture2D<float> Validity : register(u1);
RWByteAddressBuffer Invalid : register(u2);
RWTexture2D<float2> MotionOut : register(u3);

float2 Displace(float2 uv, out float motionConfidence, out float reuseAcceptance, out bool supported) {
    motionConfidence = reuseAcceptance = 1;
    supported = true;
    if (!Reproject) return uv;
    [unroll] for (uint i=0;i<4;++i) {
        if (i>=Age) break;
        float2 mv = i==0 ? Motion0.SampleLevel(LinearClamp,uv,0) :
            i==1 ? Motion1.SampleLevel(LinearClamp,uv,0) :
            i==2 ? Motion2.SampleLevel(LinearClamp,uv,0) : Motion3.SampleLevel(LinearClamp,uv,0);
        float confidence = (ConfidenceBits & (1u<<i)) == 0 ? 1 :
            i==0 ? Confidence0.SampleLevel(LinearClamp,uv,0) :
            i==1 ? Confidence1.SampleLevel(LinearClamp,uv,0) :
            i==2 ? Confidence2.SampleLevel(LinearClamp,uv,0) : Confidence3.SampleLevel(LinearClamp,uv,0);
        if (!all(isfinite(mv)) || !isfinite(confidence)) {
            motionConfidence=reuseAcceptance=0; supported=false; return uv;
        }
        motionConfidence *= saturate(confidence);
        // Provider confidence is not NR strength: AMD's valid-motion baseline
        // is .65 even on a static image. Accept coherent motion at full strength
        // while retaining a soft rejection band for weak evidence. Keep raw
        // confidence separate for the motion field submitted to NGX.
        reuseAcceptance *= smoothstep(.1,.5,confidence);
        uv += mv/float2(SourceExtent);
        if (any(uv < .5/float2(SourceExtent)) || any(uv > 1-.5/float2(SourceExtent))) {
            motionConfidence=reuseAcceptance=0; supported=false; return uv;
        }
    }
    return uv;
}
float2 Displace(float2 uv, out float motionConfidence, out float reuseAcceptance) {
    bool supported;
    return Displace(uv,motionConfidence,reuseAcceptance,supported);
}
float3 PerfGuide(float3 c) {
    // Working-resolution CurrentColor/HistoryColor are already [0, 1] log-sRGB
    // proxy values under HDR Scheme B and [0, 1] sRGB under SDR.
    return c;
}
float3 SourceGuide(float3 c) {
    float scale = HdrWhiteScale > 0.0 ? HdrWhiteScale : 1.0;
    return Hdr != 0 ? c / (scale + abs(c)) : c;
}
float3 CurrentGuideColor(uint2 p, bool sourceGuide) {
    return sourceGuide ? SourceGuide(CurrentSourceColor.SampleLevel(LinearClamp,(p+.5)/float2(Extent),0).rgb) :
                         PerfGuide(CurrentColor.Load(int3(p,0)).rgb);
}
float3 HistoryGuideColor(float2 uv, bool sourceGuide) {
    return sourceGuide ? SourceGuide(HistorySourceColor.SampleLevel(LinearClamp,uv,0).rgb) :
                         PerfGuide(HistoryColor.SampleLevel(LinearClamp,uv,0).rgb);
}
float HistoryWeight(uint2 p, float3 current, out float2 historyUV, out bool supported,
                    out float3 historyDelta, out float3 previousColor) {
    historyUV=(p+.5)/float2(Extent);
    supported=false;
    historyDelta=0;
    previousColor=0;
    if (!HasHistory) return 0;
    if (Age==0) {
        historyDelta=HistoryDelta.Load(int3(p,0)).rgb;
        supported=all(isfinite(historyDelta));
        if (!supported) historyDelta=0;
        return supported ? 1 : 0;
    }
    float motionConfidence, trust;
    historyUV=Displace(historyUV,motionConfidence,trust,supported);
    if (!supported) return 0;
    supported=false;
    historyDelta=HistoryDelta.SampleLevel(LinearClamp,historyUV,0).rgb;
    if (!all(isfinite(historyDelta))) { historyDelta=0; return 0; }
    previousColor=HistoryColor.SampleLevel(LinearClamp,historyUV,0).rgb;
    if (!all(isfinite(current)) || !all(isfinite(previousColor))) { historyDelta=0; return 0; }
    supported=true;
    float error=LocalHistoryColorError(PerfGuide(current),PerfGuide(previousColor));
    // Image-only confidence is deliberately conservative: no surface/depth claim.
    return trust*(1-smoothstep(.035,.12,error));
}
float HistoryWeight(uint2 p, out float2 historyUV) {
    bool supported;
    float3 historyDelta, previousColor;
    float3 current=(HasHistory && Age>0) ? CurrentColor.Load(int3(p,0)).rgb : 0;
    return HistoryWeight(p,current,historyUV,supported,historyDelta,previousColor);
}

bool StationaryGuideMatch(uint2 pixel, float3 current, bool sourceGuide, out float3 stationaryDelta) {
    stationaryDelta=0;
    if (any(pixel==0) || any(pixel+1>=Extent)) return false;
    const float2 uv=(pixel+.5)/float2(Extent);
    float3 delta=HistoryDelta.Load(int3(pixel,0)).rgb;
    if (LocalHistoryColorError(current,HistoryGuideColor(uv,sourceGuide))>LocalHistoryExactError ||
        !all(isfinite(delta))) return false;
    // Match the complete neighborhood so a same-colored center on a moving
    // edge cannot recover the old surface's enhancement.
    [unroll] for (int y=-1;y<=1;++y) {
        [unroll] for (int x=-1;x<=1;++x) {
            if (x==0 && y==0) continue;
            uint2 p=int2(pixel)+int2(x,y);
            float2 previous=(p+.5)/float2(Extent);
            if (LocalHistoryColorError(CurrentGuideColor(p,sourceGuide),
                                       HistoryGuideColor(previous,sourceGuide))>LocalHistoryExactError) return false;
        }
    }
    if (!all(isfinite(current))) return false;
    stationaryDelta=delta;
    return true;
}

float3 ContinuousResidual(float2 historyUV, float3 current, float3 previous, float3 history, float weight, bool supported) {
    if (!supported) return 0;
    if (Age==0 || weight>=0.995) return history;
    // This is an actual binomial low-pass of the immutable source residual.
    // Weak evidence retains only bounded slow correction; full-frequency detail
    // returns with pixel trust. Neither this output nor its low-pass is a new NR
    // observation, so the host's original source-age/epoch limit remains active.
    float3 guidedCurrent=PerfGuide(current);
    float3 difference=abs(guidedCurrent-PerfGuide(previous));
    float support=1-smoothstep(.12,.25,max(difference.r,max(difference.g,difference.b)));
    float3 low=0;
    float total=0;
    [unroll] for (int y=-1;y<=1;++y) {
        [unroll] for (int x=-1;x<=1;++x) {
            float2 uv=historyUV+float2(x,y)/float2(Extent);
            if (any(uv<.5/float2(Extent)) || any(uv>1-.5/float2(Extent))) continue;
            float3 value=HistoryDelta.SampleLevel(LinearClamp,uv,0).rgb;
            float3 reference=HistoryColor.SampleLevel(LinearClamp,uv,0).rgb;
            if (!all(isfinite(value)) || !all(isfinite(reference))) continue;
            float3 localDifference=abs(guidedCurrent-PerfGuide(reference));
            float localSupport=1-smoothstep(.12,.25,max(localDifference.r,max(localDifference.g,localDifference.b)));
            float tap=(x==0 ? 2 : 1)*(y==0 ? 2 : 1)*localSupport;
            low+=value*tap;
            total+=tap;
        }
    }
    float lowLimit=.08;
    low=total>0 ? clamp(low/total,-lowLimit,lowLimit)*(.5*support) : 0;
    return lerp(low,history,weight);
}
[numthreads(8,8,1)]
void PublishEnhancement(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy>=Extent)) return;
    float3 residual=FullOutput.Load(int3(tid.xy,0)).rgb-CurrentColor.Load(int3(tid.xy,0)).rgb;
    Output[tid.xy]=float4(residual,0);
}
groupshared uint GroupInvalid;
[numthreads(8,8,1)]
void CheckReuse(uint3 tid : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
    if (lane==0) GroupInvalid=0;
    GroupMemoryBarrierWithGroupSync();
    if (all(tid.xy<Extent)) {
        float2 uv;
        float weight=HistoryWeight(tid.xy,uv);
        if (weight<1) InterlockedOr(GroupInvalid,1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane==0 && GroupInvalid) { uint unused; Invalid.InterlockedOr(0,1,unused); }
}
void ComposePixel(uint2 pixel, uint2 group, uint lane, bool allowRecovery) {
    bool active=all(pixel<Extent);
    bool sourceGuide=allowRecovery && UseSourceGuide;
    bool supported=false;
    float2 historyUV=0;
    float4 currentSample=active ? CurrentColor.Load(int3(pixel,0)) : 0;
    float3 current=currentSample.rgb;
    float3 history=0;
    float3 previousColor=0;
    float weight=active ? HistoryWeight(pixel,current,historyUV,supported,history,previousColor) : 0;
    if (allowRecovery && HasHistory && Reproject && Age>0) {
        float2 offset;
        float patchError;
        float3 guide=active ? (sourceGuide ? CurrentGuideColor(pixel,true) : PerfGuide(current)) : 0;
        const bool needsPatch=weight<.75;
        float3 stationaryDelta=0;
        if (active && needsPatch && StationaryGuideMatch(pixel,guide,sourceGuide,stationaryDelta)) {
            historyUV=(pixel+.5)/float2(Extent);
            weight=1;
            supported=true;
            history=stationaryDelta;
        }
        // Every lane participates in the tile search. Each output pixel still
        // needs its own color match before accepting the recovered alignment.
        bool rejected=active && weight<1;
        const LocalHistoryPatch patch={int2(group*8),Extent,uint4(0,0,Extent),float2(Extent)/float2(SourceExtent),
                                       int(min(6u,3*Age)),false,sourceGuide,sourceGuide && (Hdr!=0),
                                       HdrWhiteScale > 0.0 ? HdrWhiteScale : 1.0};
        bool found;
        if (sourceGuide)
            found=FindLocalHistoryOffset(HistorySourceColor,LinearClamp,patch,lane,guide,needsPatch,offset,patchError);
        else
            found=FindLocalHistoryOffset(HistoryColor,LinearClamp,patch,lane,guide,needsPatch,offset,patchError);
        if (found && rejected) {
            float2 previous=pixel+offset;
            if (all(previous>=0) && all(previous<=float2(Extent)-1)) {
                float2 uv=(previous+.5)/float2(Extent);
                float pixelError=LocalHistoryColorError(guide,HistoryGuideColor(uv,sourceGuide));
                float recovered=LocalHistoryTrust(max(patchError,pixelError));
                if (recovered>weight) {
                    float3 recoveredDelta=HistoryDelta.SampleLevel(LinearClamp,uv,0).rgb;
                    if (all(isfinite(recoveredDelta))) {
                        historyUV=uv;
                        weight=recovered;
                        supported=true;
                        history=recoveredDelta;
                        if (weight<0.995) previousColor=HistoryColor.SampleLevel(LinearClamp,uv,0).rgb;
                    }
                }
            }
        }
    }
    if (!active) return;
    bool continuous=ProcessingMode==1 || ProcessingMode==2;
    if (!all(isfinite(history))) { history=0; weight=0; }
    float3 residual=continuous ? ContinuousResidual(historyUV,current,previousColor,history,weight,supported) : history*weight;
    float3 composed=Hdr!=0 ? saturate(current+residual) : (current+residual);
    Output[pixel]=float4(composed,currentSample.a);
    Validity[pixel]=weight;
}
[numthreads(8,8,1)]
void ComposeCurrent(uint3 tid : SV_DispatchThreadID) {
    ComposePixel(tid.xy,0,0,false);
}
[numthreads(8,8,1)]
void ComposeNvidiaAlternating(uint3 tid : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    ComposePixel(tid.xy,group.xy,lane,true);
}
[numthreads(8,8,1)]
void MeasureCoverage(uint3 tid : SV_DispatchThreadID) {
    uint2 p=tid.xy*8;
    if (any(p>=Extent)) return;
    float2 uv;
    float weight=RecoverNvidiaResidual ? FullOutput.Load(int3(p,0)).r : HistoryWeight(p,uv);
    uint unused;
    Invalid.InterlockedAdd(0,1,unused);
    if (weight<=0) Invalid.InterlockedAdd(4,1,unused);
    Invalid.InterlockedAdd(8,(uint)round(saturate(weight)*1024),unused);
}
[numthreads(8,8,1)]
void ComposeMotion(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy>=Extent)) return;
    float2 uv=(tid.xy+.5)/float2(Extent);
    float trust, reuseAcceptance;
    float2 previous=Displace(uv,trust,reuseAcceptance);
    MotionOut[tid.xy]=(previous-uv)*float2(SourceExtent);
    Validity[tid.xy]=trust;
}
)hlsl";
}
