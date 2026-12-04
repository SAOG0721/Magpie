#pragma once
#include <string_view>
#include <string>
#include "DLSSNRColorShader.h"
#include "DLSSNRLocalHistoryShader.h"

namespace Magpie {
inline const std::string DLSSNR_TEMPORAL_SHADER = std::string(DLSSNR_COLOR_HLSL) + std::string(DLSSNR_LOCAL_HISTORY_HLSL) + R"hlsl(
Texture2D<float4> Input : register(t0);
Texture2D<float4> Base : register(t1);
Texture2D<float4> Raw : register(t2);
Texture2D<float4> History : register(t3);
Texture2D<float4> PreviousGuide : register(t4);
Texture2D<float2> Motion : register(t5);
Texture2D<float4> LowResidual : register(t6);
Texture2D<float4> LowGuide : register(t7);
Texture2D<float> ReuseValidity : register(t8);
RWTexture2D<float4> Output : register(u0);
RWTexture2D<float4> NextHistory : register(u1);
RWTexture2D<float4> NextGuide : register(u2);
SamplerState LinearClamp : register(s0);
cbuffer Settings : register(b0) {
    uint2 Size; uint UseMotion; uint Hdr;
    float HistoryWeight; uint Route; uint2 LowSize;
    uint4 Region; // x, y, exclusive right, exclusive bottom
    float ChromaStrength; uint EnforceZero; uint UseReuseValidity; float HdrWhiteScale;
};
groupshared float4 TileInput[100];
groupshared float4 TileResidual[100];
groupshared float2 TileMotion[100];
groupshared float2 TileRawMeta[100];
bool EnforceZeroEnabled() { return (EnforceZero & 1) != 0; }
bool RawIsResidual() { return (EnforceZero & 2) != 0; }
bool BaseEqualsInput() { return (EnforceZero & 4) != 0; }
bool BypassHistoryEnabled() { return (EnforceZero & 8) != 0; }
void LoadTemporalTileSample(uint idx, int2 tileOrigin, bool rawIsResidual, bool baseEqualsInput) {
    uint ty = idx / 10;
    uint tx = idx % 10;
    int2 coord = clamp(tileOrigin + int2(tx, ty), int2(0, 0), int2(Size) - 1);
    float4 inVal = Input.Load(int3(coord, 0));
    float4 rawVal = Raw.Load(int3(coord, 0));
    float3 baseRgb = (rawIsResidual || baseEqualsInput) ? inVal.rgb : Base.Load(int3(coord, 0)).rgb;
    float3 resVal = rawIsResidual ? rawVal.rgb : (rawVal.rgb - baseRgb);
    TileInput[idx] = inVal;
    TileResidual[idx] = float4(resVal, all(isfinite(resVal)) ? 1.0 : 0.0);
    TileRawMeta[idx] = float2(rawVal.a, all(isfinite(rawVal)) ? 1.0 : 0.0);
    if (UseMotion != 0) TileMotion[idx] = Motion.Load(int3(coord, 0));
}
void LoadTemporalTile(uint2 group, uint lane) {
    [branch] if (HistoryWeight > 0 && !BypassHistoryEnabled()) {
        int2 tileOrigin = int2(group * 8) - 1;
        bool rawIsResidual = RawIsResidual();
        bool baseEqualsInput = BaseEqualsInput();
        LoadTemporalTileSample(lane, tileOrigin, rawIsResidual, baseEqualsInput);
        if (lane < 36) LoadTemporalTileSample(lane + 64, tileOrigin, rawIsResidual, baseEqualsInput);
    }
    GroupMemoryBarrierWithGroupSync();
}
float4 FinalTemporalColor(float4 color) {
    float3 result = color.rgb;
    [branch] if (Hdr) result = clamp(color.rgb,-65504,65504);
    else result = FinalizeSDRColor(color.rgb);
    return float4(result,color.a);
}
float3 Guide(float3 c) {
    float scale = HdrWhiteScale > 0.0 ? HdrWhiteScale : 1.0;
    return Hdr ? c / (scale + abs(c)) : c;
}
bool Inside(int2 p) { return all(p >= int2(Region.xy)) && all(p < int2(Region.zw)); }
bool PreviousFootprintInside(float2 previous) {
    return all(previous >= float2(Region.xy)) && all(previous <= float2(Region.zw) - 1);
}
bool PreviousPositionTile(int2 p, uint tileIdx, out float2 previous) {
    previous = p;
    if (!Inside(p)) return false;
    if (UseMotion) {
        float2 mv = TileMotion[tileIdx];
        if (!all(isfinite(mv))) return false;
        previous += mv;
    }
    // Validate the entire bilinear footprint before a history/guide read.
    return PreviousFootprintInside(previous);
}
// G: signed half-resolution observations, upsampled with original-color guidance.
// Return support explicitly: a failed reconstruction must not publish history.
bool Reconstruct(int2 p, float3 color, out float3 residual) {
    int2 a = clamp(int2(floor(float2(p)*.5-.25)), 0, int2(LowSize)-1);
    int2 b = clamp(int2(floor(float2(p)*.5-.25))+1, 0, int2(LowSize)-1);
    float2 ca = min(float2(a)*2+.5, float2(Size)-1);
    float2 cb = min(float2(b)*2+.5, float2(Size)-1);
    float2 f = saturate((float2(p)-ca)/max(cb-ca, 1));
    residual = 0;
    float mass = 0;
    [unroll] for (int y=0; y<2; ++y) {
        [unroll] for (int x=0; x<2; ++x) {
            int2 n = int2(x ? b.x : a.x, y ? b.y : a.y);
            float4 r = LowResidual.Load(int3(n,0));
            float4 g = LowGuide.Load(int3(n,0));
            if (!all(isfinite(r)) || !all(isfinite(g)) || r.a < .999 || g.a < .999) continue;
            float3 delta = abs(color-g.rgb);
            float accept = 1-smoothstep(.02,.10,max(delta.r,max(delta.g,delta.b)));
            float w = (x ? f.x : 1-f.x)*(y ? f.y : 1-f.y)*accept;
            if (w <= 0) continue;
            residual += w*r.rgb; mass += w;
        }
    }
    if (mass < .05) return false;
    residual /= mass;
    return true;
}
// G validates individual history taps before interpolation to limit edge leaks.
bool GatherHistory(float2 previous, float3 color, out float4 result) {
    int2 a = int2(floor(previous));
    float2 f = frac(previous);
    result = 0;
    float mass = 0;
    [unroll] for (int y=0; y<2; ++y) {
        [unroll] for (int x=0; x<2; ++x) {
            int2 n = a+int2(x,y);
            float w = (x ? f.x : 1-f.x)*(y ? f.y : 1-f.y);
            if (w <= 0 || !Inside(n)) continue;
            float4 g = PreviousGuide.Load(int3(n,0));
            float4 h = History.Load(int3(n,0));
            if (!all(isfinite(g)) || !all(isfinite(h)) || g.a < .999 || h.a < .999) continue;
            float3 delta = abs(color-g.rgb);
            w *= 1-smoothstep(.025,.10,max(delta.r,max(delta.g,delta.b)));
            if (w <= 0) continue;
            result += w*h; mass += w;
        }
    }
    if (mass < .25) return false;
    result /= mass;
    return true;
}
struct TemporalPatch {
    float2 previous;
    float3 lo, hi;
    float confidence;
};
bool TemporalPositionTile(int2 p, uint tileIdx, bool localMatch, float2 offset, out float2 previous) {
    if (!localMatch) return PreviousPositionTile(p,tileIdx,previous);
    previous=p+offset;
    return Inside(p) && PreviousFootprintInside(previous);
}
float4 FetchPreviousGuide(float2 previous, bool useLoad) {
    float4 result = 0;
    if (useLoad) result = PreviousGuide.Load(int3(int2(previous), 0));
    else result = PreviousGuide.SampleLevel(LinearClamp, (previous + .5) / Size, 0);
    return result;
}
TemporalPatch MatchTemporalPatch(int2 p, uint2 local, float3 current, bool localMatch, float2 offset, float errorLimit) {
    TemporalPatch patch;
    patch.lo=patch.hi=current;
    patch.confidence=0;
    uint centerIdx=(local.y+1)*10+(local.x+1);
    if (!TemporalPositionTile(p,centerIdx,localMatch,offset,patch.previous)) return patch;
    const bool useLoad = !UseMotion && (!localMatch || all(frac(offset) == 0));
    // Test center pixel (0,0) first to reject mismatched/disoccluded pixels early.
    float4 input0=TileInput[centerIdx];
    float4 res0=TileResidual[centerIdx];
    float4 old0=FetchPreviousGuide(patch.previous, useLoad);
    if (all(isfinite(input0)) && all(isfinite(old0)) && old0.a>=.999 && res0.a>=.5) {
        float e0=LocalHistoryColorError(Guide(input0.rgb),old0.rgb);
        if (e0<=errorLimit && e0<.10) {
            float error=e0/9, maximumError=e0;
            patch.lo=min(patch.lo,res0.rgb);
            patch.hi=max(patch.hi,res0.rgb);
            bool valid=true;
            [loop] for (int y=-1; y<=1; ++y) {
                [unroll] for (int x=-1; x<=1; ++x) {
                    if (x==0 && y==0) continue;
                    int2 n=p+int2(x,y);
                    uint tileIdx=uint(int(local.y)+1+y)*10+uint(int(local.x)+1+x);
                    float2 previousN;
                    if (!TemporalPositionTile(n,tileIdx,localMatch,offset,previousN)) { valid=false; continue; }
                    // Keep patches on the same side of a motion discontinuity.
                    if (!localMatch && UseMotion && any(abs((previousN-n)-(patch.previous-p))>2)) {
                        valid=false; continue;
                    }
                    float4 inputN=TileInput[tileIdx];
                    float4 old=FetchPreviousGuide(previousN, useLoad);
                    float4 resN=TileResidual[tileIdx];
                    if (!all(isfinite(inputN)) || !all(isfinite(old)) || old.a<.999 || resN.a<.5) { valid=false; continue; }
                    float e=LocalHistoryColorError(Guide(inputN.rgb),old.rgb);
                    error+=e/9;
                    maximumError=max(maximumError,e);
                    patch.lo=min(patch.lo,resN.rgb);
                    patch.hi=max(patch.hi,resN.rgb);
                }
            }
            if (valid && maximumError<=errorLimit)
                patch.confidence=(1-smoothstep(.008,.04,error))*(1-smoothstep(.025,.10,maximumError));
        }
    }
    return patch;
}
)hlsl" + R"hlsl(
void ProcessTemporal(uint2 pixel, uint2 local, bool recoverNvidiaHistory, float2 offset, float recoveryTrust) {
    int2 p=pixel;
    if (any(pixel>=Size)) return;
    const bool rawIsResidual = RawIsResidual();
    const bool baseEqualsInput = BaseEqualsInput();
    const bool bypassHistory = BypassHistoryEnabled();
    const bool tileLoaded = HistoryWeight > 0 && !bypassHistory;
    float4 original, base, rawColor;
    float3 current;
    bool finiteInput, finiteCurrent;
    if (tileLoaded) {
        uint centerIdx = (local.y + 1) * 10 + (local.x + 1);
        original = TileInput[centerIdx];
        base = (rawIsResidual || baseEqualsInput) ? original : Base.Load(int3(p,0));
        float4 tileRes = TileResidual[centerIdx];
        float2 rawMeta = TileRawMeta[centerIdx];
        current = tileRes.rgb;
        rawColor = float4(base.rgb + current, rawIsResidual ? original.a : rawMeta.x);
        finiteInput = all(isfinite(original));
        finiteCurrent = finiteInput && (rawIsResidual || baseEqualsInput || all(isfinite(base))) &&
            rawMeta.y >= .5 && tileRes.a >= .5;
    } else {
        original = Input.Load(int3(p,0));
        base = (rawIsResidual || baseEqualsInput) ? original : Base.Load(int3(p,0));
        float4 raw = Raw.Load(int3(p,0));
        rawColor = rawIsResidual ? float4(base.rgb + raw.rgb, original.a) : raw;
        finiteInput = all(isfinite(original));
        finiteCurrent = finiteInput && (rawIsResidual || baseEqualsInput || all(isfinite(base))) && all(isfinite(raw));
        current = rawIsResidual ? raw.rgb : (raw.rgb - base.rgb);
    }
    NextGuide[p] = finiteInput ? float4(Guide(original.rgb),1) : 0;
    if (!finiteCurrent) {
        NextHistory[p] = 0;
        Output[p] = all(isfinite(base)) ? base : (finiteInput ? original : float4(0,0,0,1));
        return;
    }
    if (bypassHistory) {
        NextHistory[p] = 0;
        Output[p] = FinalTemporalColor(rawColor);
        return;
    }
    // Invalid or only partially trusted enhancement must not be resurrected
    // through the post-filter. Current-frame lightweight NR remains intact.
    float reuse = 1;
    if ((UseReuseValidity & 1) != 0) {
        float validity = ReuseValidity.SampleLevel(LinearClamp,(p+.5)/Size,0);
        bool sparse = (UseReuseValidity & 2) != 0;
        if (!isfinite(validity) || (sparse ? validity <= 0 : validity < .999)) {
            NextHistory[p] = 0;
            Output[p] = FinalTemporalColor(rawColor);
            return;
        }
        if (sparse) reuse = saturate(validity);
    }
    // Sparse streams transport a repeated observation with weight=1; a new NR
    // observation uses its own elapsed time. Soft confidence cannot resurrect
    // a completely rejected correction. Legacy flags 0/1 retain their gate.
    float historyWeight = HistoryWeight * reuse;
    // New SDR detail mode has an exact zero-current contract. Do not retain a
    // prior correction at pixels where the total correction has vanished.
    if (EnforceZeroEnabled() && all(current == 0)) {
        NextHistory[p] = 0;
        Output[p] = FinalTemporalColor(rawColor);
        return;
    }
    float3 detail = 0;
    if (Route == 4) {
        float3 low;
        if (!Reconstruct(p, Guide(original.rgb), low)) {
            NextHistory[p] = 0;
            Output[p] = FinalTemporalColor(rawColor);
            return;
        }
        detail = current-low; // Exact current high-frequency complement, not temporally filtered.
        current = low;
    }
    // F stores conditional amplitude in RGB and 1+support in alpha. Missing
    // observations update support only; they never average zeros into amplitude.
    float3 delta = abs(Guide(rawColor.rgb)-Guide(base.rgb));
    float observed = smoothstep(.005,.02,max(delta.r,max(delta.g,delta.b)));
    float support = observed;
    float3 result = current;
    if (historyWeight > 0) {
        TemporalPatch patch=MatchTemporalPatch(p,local,current,false,0,1);
        if (recoverNvidiaHistory && patch.confidence<.5) {
            if (recoveryTrust>0) {
                TemporalPatch localPatch=MatchTemporalPatch(p,local,current,true,offset,1);
                localPatch.confidence*=recoveryTrust;
                if (localPatch.confidence>patch.confidence) patch=localPatch;
            }
            // A stationary patch needs no textured landmark. Verify every
            // color in the footprint before keeping history at this pixel.
            if (patch.confidence<.5 && Inside(p)) {
                float4 same=PreviousGuide.Load(int3(p,0));
                if (all(isfinite(same)) && same.a>=.999 &&
                    LocalHistoryColorError(Guide(original.rgb),same.rgb)<=LocalHistoryExactError) {
                    TemporalPatch stationary=MatchTemporalPatch(p,local,current,true,0,LocalHistoryExactError);
                    if (stationary.confidence>patch.confidence) patch=stationary;
                }
            }
        }
        float q=patch.confidence;
        if (q>0) {
            float2 previous=patch.previous;
            float4 old = 0;
            bool historyValid = true;
            if (Route == 4) historyValid = GatherHistory(previous, Guide(original.rgb), old);
            else if (UseMotion == 0) old = History.Load(int3(int2(previous), 0));
            else old = History.SampleLevel(LinearClamp, (previous+.5)/Size, 0);
            if (historyValid && all(isfinite(old)) && old.a >= .999) {
                // Include the center and permit a stable correction to decay even
                // when the current residual vanishes. A tight variance box would
                // erase the very on/off history this filter needs to stabilize.
                float3 margin = .02 + q * abs(old.rgb);
                float3 safe = clamp(old.rgb, patch.lo-margin, patch.hi+margin);
                if (Route == 3) {
                    float oldSupport = saturate(old.a-1);
                    // 60 ms attack / 180 ms release, derived from the same capture
                    // interval as the 80 ms amplitude EMA. q is applied once.
                    float memory = pow(abs(historyWeight), .08/(observed > oldSupport ? .06 : .18))*q;
                    support = lerp(observed, oldSupport, memory);
                    if (oldSupport <= .001) result = current;
                    else if (observed > 0 && dot(current, old.rgb) < 0) {
                        // An opposite direction starts a new support episode.
                        support = observed*(1-pow(abs(historyWeight),.08/.06)*q);
                        result = current;
                    } else {
                        float update = (1-historyWeight*q)*observed;
                        result = lerp(safe, current, update);
                    }
                } else result = lerp(current, safe, historyWeight*q);
                if (!Hdr && ChromaStrength > 0) {
                    // Reuse the same validated history, footprint and confidence.
                    // Existing luma result is retained; additional memory only
                    // affects Lab chroma. Signed RGB history remains the storage.
                    float3 nowLab = RGBToLab(base.rgb+detail+(Route == 3 ? support*result : result));
                    float3 oldLab = RGBToLab(base.rgb+detail+safe);
                    float extra = ChromaStrength*historyWeight*q*(Route == 3 ? min(observed,support) : 1);
                    nowLab.yz = lerp(nowLab.yz,oldLab.yz,extra);
                    float gamutScale;
                    float3 extraResidual = MapLab(nowLab,gamutScale)-base.rgb-detail;
                    if (Route == 3 && support > 1e-6) result = extraResidual/support;
                    else if (Route != 3) result = extraResidual;
                }
            }
        }
    }
    // FP16 history is signed; its alpha marks a valid observation, not opacity.
    NextHistory[p] = float4(clamp(result,-65504,65504),Route == 3 ? 1+support : 1);
    float3 color = base.rgb + detail + (Route == 3 ? support*result : result);
    Output[p] = FinalTemporalColor(float4(color,rawColor.a));
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    LoadTemporalTile(group.xy, lane);
    ProcessTemporal(id.xy, uint2(lane % 8, lane / 8), false, 0, 0);
}
[numthreads(8,8,1)]
void mainNvidiaAlternating(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    LoadTemporalTile(group.xy, lane);
    float2 offset=0;
    float patchError=1;
    bool recovered=false;
    bool allowRecovery=UseMotion && HistoryWeight>0 && !BypassHistoryEnabled();
    if (allowRecovery) {
        float3 color=0;
        bool needsRecovery=false;
        if (IsLocalHistoryAnchor(lane) && all(id.xy<Size)) {
            int2 p=id.xy;
            uint centerIdx=(lane/8+1)*10+(lane%8+1);
            color=Guide(TileInput[centerIdx].rgb);
            float2 previous;
            needsRecovery=!PreviousPositionTile(p,centerIdx,previous);
            if (!needsRecovery) {
                float4 guide=PreviousGuide.SampleLevel(LinearClamp,(previous+.5)/Size,0);
                needsRecovery=guide.a<.999 || !all(isfinite(guide)) ||
                              LocalHistoryColorError(color,guide.rgb)>.02;
            }
        }
        // This guide and history always belong to the previous output frame,
        // including when a fresh reconstruction replaces the older residual.
        const LocalHistoryPatch patch={int2(group.xy*8),Size,Region,float2(1,1),3,true,false,false,1.0};
        recovered=FindLocalHistoryOffset(PreviousGuide,LinearClamp,patch,lane,color,needsRecovery,offset,patchError);
    }
    ProcessTemporal(id.xy, uint2(lane % 8, lane / 8), allowRecovery, offset, recovered ? LocalHistoryTrust(patchError) : 0);
}
)hlsl";

// G's observations come from the exact post-chain difference, including every
// pass's controls, clipping and quantization. This does not change NGX inputs.
inline constexpr std::string_view DLSSNR_TEMPORAL_REDUCE_SHADER = R"hlsl(
Texture2D<float4> Input : register(t0);
Texture2D<float4> Base : register(t1);
Texture2D<float4> Raw : register(t2);
RWTexture2D<float4> Residual : register(u0);
RWTexture2D<float4> Guide : register(u1);
cbuffer Settings : register(b0) {
    uint2 Size; uint UseMotion; uint Hdr;
    float HistoryWeight; uint Route; uint2 LowSize;
    uint4 Region;
    float ChromaStrength; uint EnforceZero; uint UseReuseValidity; float HdrWhiteScale;
};
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= LowSize)) return;
    float3 r = 0, g = 0;
    float count = 0;
    bool valid = true;
    const bool rawIsResidual = (EnforceZero & 2) != 0;
    const bool baseEqualsInput = (EnforceZero & 4) != 0;
    const float whiteScale = HdrWhiteScale > 0.0 ? HdrWhiteScale : 1.0;
    [unroll] for (uint y=0; y<2; ++y) {
        [unroll] for (uint x=0; x<2; ++x) {
            uint2 p = id.xy*2+uint2(x,y);
            if (any(p >= Size)) continue; // Odd dimensions retain their last sample.
            if (any(p < Region.xy) || any(p >= Region.zw)) { valid = false; continue; }
            float4 i = Input.Load(int3(p,0));
            float4 o = Raw.Load(int3(p,0));
            if (rawIsResidual) {
                if (!all(isfinite(i)) || !all(isfinite(o))) { valid = false; continue; }
                r += o.rgb;
            } else {
                float4 b = baseEqualsInput ? i : Base.Load(int3(p,0));
                if (!all(isfinite(i)) || (!baseEqualsInput && !all(isfinite(b))) || !all(isfinite(o))) { valid = false; continue; }
                r += o.rgb-b.rgb;
            }
            g += Hdr ? i.rgb/(whiteScale+abs(i.rgb)) : i.rgb;
            count += 1;
        }
    }
    if (!valid || count == 0) { Residual[id.xy] = 0; Guide[id.xy] = 0; return; }
    Residual[id.xy] = float4(clamp(r/count,-65504,65504),1);
    Guide[id.xy] = float4(g/count,1);
}
)hlsl";
}
