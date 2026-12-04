#pragma once
#include <string_view>

namespace Magpie {
// Appended after the resample cbuffer declaration. Working textures
// stay signed RGB FP16; Lab deltas are never added directly to stored RGB.
inline constexpr std::string_view DLSSNR_DETAIL_HLSL = R"hlsl(
groupshared float3 DetailTileColor[100];
groupshared float3 DetailTileDenoised[100];

float EncodeSrgbScalar(float v) {
    v = saturate(v);
    return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(max(v, 0.0), 1.0 / 2.4) - 0.055;
}
float DecodeSrgbScalar(float v) {
    v = saturate(v);
    return v <= 0.04045 ? v / 12.92 : pow(max((v + 0.055) / 1.055, 0.0), 2.4);
}
float3 EncodeProxyNormalized(float3 normLinear) {
    float peak = max(HdrPeakScale, 1.0);
    float shoulder = max(HdrShoulder, 0.001);
    float logDenom = HdrLogPeakDenom > 0.0 ? HdrLogPeakDenom : log(1.0 + peak / shoulder);
    float invLogDenom = HdrInvLogPeakDenom > 0.0 ? HdrInvLogPeakDenom : (logDenom > 0.0 ? rcp(logDenom) : 0.0);
    float3 safe = float3(
        isfinite(normLinear.r) ? normLinear.r : 0.0,
        isfinite(normLinear.g) ? normLinear.g : 0.0,
        isfinite(normLinear.b) ? normLinear.b : 0.0);
    float3 clamped = clamp(safe, 0.0, peak);
    float3 mapped = saturate(log(1.0 + clamped / shoulder) * invLogDenom);
    return float3(EncodeSrgbScalar(mapped.r), EncodeSrgbScalar(mapped.g), EncodeSrgbScalar(mapped.b));
}
float3 DecodeProxyNormalized(float3 proxy) {
    float peak = max(HdrPeakScale, 1.0);
    float shoulder = max(HdrShoulder, 0.001);
    float logDenom = HdrLogPeakDenom > 0.0 ? HdrLogPeakDenom : log(1.0 + peak / shoulder);
    float3 safe = float3(
        isfinite(proxy.r) ? proxy.r : 0.0,
        isfinite(proxy.g) ? proxy.g : 0.0,
        isfinite(proxy.b) ? proxy.b : 0.0);
    float3 mapped = float3(DecodeSrgbScalar(safe.r), DecodeSrgbScalar(safe.g), DecodeSrgbScalar(safe.b));
    float3 normLinear = shoulder * (exp(mapped * logDenom) - 1.0);
    return min(max(normLinear, 0.0), peak);
}

float3 DetailToLab(float3 c) {
    return LinearToLab(Hdr != 0 ? c : DecodeRGB(c));
}
float3 DetailFromLab(float3 lab) {
    float3 lin = LabToLinear(lab);
    return Hdr != 0 ? lin : EncodeRGB(lin);
}
float3 DetailGuide(float3 c) {
    return Hdr != 0 ? c / (1 + abs(c)) : c;
}
float3 ResidualZones(float lightness) {
    float shadow = 1-smoothstep(.08,.35,lightness);
    float hiStart = Hdr != 0 ? .85 : .72;
    float hiEnd = Hdr != 0 ? (HdrHiEnd > 0 ? HdrHiEnd : max(pow(max(HdrPeakScale,1.5),1.0/3.0),1.35)) : .98;
    float highlight = smoothstep(hiStart,hiEnd,lightness);
    return float3(shadow,max(1-shadow-highlight,0),highlight);
}
float3 ApplyOklabControls(float3 original, float3 denoised, out float4 metrics) {
    metrics = float4(0,1,1,1); // delta L, protection, compression, gamut scale
    float3 residual = denoised-original;
    if (all(residual == 0)) return original;
    float3 o = DetailToLab(original);
    // Extended sRGB (SDR) or linear FP16 (HDR) with signed cube roots retain the unclipped RGB candidate.
    float3 d = DetailToLab(original+residual)-o;
    float lScale = Hdr != 0 ? max(o.x,1.0) : 1.0;
    d.x = (min(d.x,0)*ShadowStructureMultiplier + max(d.x,0)*ReflectionGlowMultiplier)*ResidualLightness;
    float3 zones = ResidualZones(o.x);
    d.x *= 1+(MidtoneStrength-1)*zones.y;
    d.yz *= ResidualSaturation;
    if (HueProtection > 0) {
        float c = length(o.yz);
        // Smoothly vanish near gray. No arbitrary hue or angle wrap.
        float weight = HueProtection*smoothstep(0,.02*lScale,c);
        float2 n = o.yz/max(c,1e-12);
        float2 target = o.yz+d.yz;
        // Projection cannot overshoot through the origin into the opposite hue.
        float2 protectedColor = n*max(dot(target,n),0);
        d.yz = lerp(target,protectedColor,weight)-o.yz;
    }
    // Protect original color in every hue range, independently of lightness.
    // At one, both a/b deltas vanish; hue and chroma changes are suppressed.
    d.yz *= 1-saturate(ChromaProtection);
    float dark = DarkProtection*zones.x;
    float bright = HighlightProtection*zones.z;
    [branch] if (HighlightProtection > 0 && zones.z > 0) {
        // White-area darkening can recover detail: protect it at half strength.
        // Saturated channels with no outward headroom receive extra protection.
        float peakRgb = Hdr != 0 ? max(HdrPeakScale,1.0) : 1.0;
        float3 outward = max(DetailFromLab(o+d)-original,0);
        float3 denom = max(peakRgb-original,1e-4);
        float headroom = max(outward.r/denom.r,max(outward.g/denom.g,outward.b/denom.b));
        bright *= lerp(.5,1,smoothstep(0,.02*lScale,d.x));
        bright = max(bright,HighlightProtection*zones.z*smoothstep(.5,2,headroom));
    }
    metrics.y = (1-dark)*(1-bright);
    d *= metrics.y;
    float knee = .04*lScale;
    float magnitude = length(d);
    float excess = max(magnitude-knee,0);
    // Identity below the knee, matching first derivative at the knee.
    float compressed = knee + excess/(1+excess/(.12*lScale));
    metrics.z = lerp(1,compressed/max(magnitude,1e-12),LocalCompression);
    if (magnitude <= knee) metrics.z = 1;
    d *= metrics.z;
    metrics.x = d.x;
    return DetailFromLab(o+d);
}
float3 ControlledColor(uint2 local, float3 o, float3 n, out float4 metrics) {
    metrics = float4(0,1,1,1);
    if (!all(isfinite(o))) return 0;
    if (!all(isfinite(n))) return o;
    float3 residual = n-o;
    if (ResidualMultiplier == 0 || all(residual == 0)) return o;
    // Reconstruct frequency bands before any nonlinear color/protection work.
    // Each neighbor contributes its raw total NR correction exactly once.
    if (LowFrequencyGain != 1 || DetailGain != 1) {
        float3 low = 0;
        float mass = 0;
        float3 guidedO = DetailGuide(o);
        [unroll] for (int y=-1;y<=1;++y) {
            [unroll] for (int x=-1;x<=1;++x) {
                uint tileIdx = uint(int(local.y)+1+y)*10 + uint(int(local.x)+1+x);
                float3 guide = DetailTileColor[tileIdx];
                float3 result = DetailTileDenoised[tileIdx];
                if (!all(isfinite(guide)) || !all(isfinite(result))) continue;
                float3 diff = DetailGuide(guide)-guidedO;
                float spatial = (x==0 ? 2 : 1)*(y==0 ? 2 : 1);
                float weight = spatial*exp(-dot(diff,diff)/.005);
                low += (result-guide)*weight;
                mass += weight;
            }
        }
        low /= max(mass,1e-12);
        residual = LowFrequencyGain*low+DetailGain*(residual-low);
        n = o+residual;
    }
    if (ResidualMultiplier != 1) {
        residual *= ResidualMultiplier;
        if (all(residual == 0)) return o;
        n = o+residual;
    }
    // Exact neutral Oklab controls: no Lab round-trip work even when
    // ResidualMultiplier != 1, since scaling linear RGB residual before Lab
    // is identity when all Lab controls are neutral.
    if (ResidualSaturation == 1 && ResidualLightness == 1 &&
        ShadowStructureMultiplier == 1 && ReflectionGlowMultiplier == 1 && MidtoneStrength == 1 &&
        HueProtection == 0 && DarkProtection == 0 && HighlightProtection == 0 &&
        ChromaProtection == 0 &&
        LocalCompression == 0 && DebugView == 0) return n;
    return ApplyOklabControls(o,n,metrics);
}
void LoadDetailTileSample(uint idx, int2 tileOrigin) {
    uint ty = idx / 10;
    uint tx = idx % 10;
    int2 q = clamp(tileOrigin + int2(tx, ty), int2(0, 0), int2(TargetExtent) - 1);
    float3 o = ReducedColor.Load(int3(q, 0)).rgb;
    float3 n = ReducedDenoised.Load(int3(q, 0)).rgb;
    if (Hdr != 0) {
        o = DecodeProxyNormalized(o);
        n = DecodeProxyNormalized(n);
    }
    DetailTileColor[idx] = o;
    DetailTileDenoised[idx] = n;
}
[numthreads(8,8,1)]
void PrepareResidual(uint3 tid : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    if (LowFrequencyGain != 1 || DetailGain != 1) {
        int2 tileOrigin = int2(group.xy * 8) - 1;
        LoadDetailTileSample(lane, tileOrigin);
        if (lane < 36) LoadDetailTileSample(lane + 64, tileOrigin);
        GroupMemoryBarrierWithGroupSync();
    }
    if (any(tid.xy >= TargetExtent)) return;
    int2 p = tid.xy;
    uint2 local = uint2(lane % 8, lane / 8);
    if (Hdr != 0) {
        float4 rawO = ReducedColor.Load(int3(p, 0));
        float4 rawN = ReducedDenoised.Load(int3(p, 0));
        float3 origNorm = DecodeProxyNormalized(rawO.rgb);
        float3 denoisedNorm = DecodeProxyNormalized(rawN.rgb);
        bool zeroChange = (ResidualMultiplier <= 0.0) || all(rawN.rgb == rawO.rgb);
        float4 metrics = float4(0, 1, 1, 1);
        float3 controlledNorm = zeroChange ? origNorm : ControlledColor(local, origNorm, denoisedNorm, metrics);
        float3 residualNorm = zeroChange ? 0.0 : (controlledNorm - origNorm);
        float whiteScale = HdrWhiteScale > 0.0 ? HdrWhiteScale : 1.0;
        float invExposure = HdrInvExposure > 0.0 ? HdrInvExposure : 1.0;
        float3 deltaScrgb = zeroChange ? 0.0 : (residualNorm * whiteScale * invExposure);
        if ((FinalizeOutput & 2) != 0 && DebugView == 0) {
            float4 origFull = OriginalColor.Load(int3(p, 0));
            float3 safeOrig = float3(
                isfinite(origFull.r) ? origFull.r : 0.0,
                isfinite(origFull.g) ? origFull.g : 0.0,
                isfinite(origFull.b) ? origFull.b : 0.0);
            float3 sum = safeOrig + deltaScrgb;
            float3 outColor = clamp(all(isfinite(sum)) ? sum : safeOrig, -65504.0, 65504.0);
            ControlledResidual[p] = float4(outColor, origFull.a);
            return;
        }
        if ((FinalizeOutput & 4) != 0 && (DebugView == 0 || DebugView == 6)) {
            float3 deltaProxy = 0.0;
            if (!zeroChange) {
                bool neutralControls =
                    LowFrequencyGain == 1.0 && DetailGain == 1.0 && ResidualMultiplier == 1.0 &&
                    ResidualSaturation == 1.0 && ResidualLightness == 1.0 &&
                    ShadowStructureMultiplier == 1.0 && ReflectionGlowMultiplier == 1.0 &&
                    MidtoneStrength == 1.0 && HueProtection == 0.0 && ChromaProtection == 0.0 &&
                    DarkProtection == 0.0 && HighlightProtection == 0.0 && LocalCompression == 0.0;
                float3 safeRawO = float3(
                    isfinite(rawO.r) ? saturate(rawO.r) : 0.0,
                    isfinite(rawO.g) ? saturate(rawO.g) : 0.0,
                    isfinite(rawO.b) ? saturate(rawO.b) : 0.0);
                if (neutralControls) {
                    float3 safeRawN = float3(
                        isfinite(rawN.r) ? saturate(rawN.r) : safeRawO.r,
                        isfinite(rawN.g) ? saturate(rawN.g) : safeRawO.g,
                        isfinite(rawN.b) ? saturate(rawN.b) : safeRawO.b);
                    deltaProxy = safeRawN - safeRawO;
                } else {
                    deltaProxy = EncodeProxyNormalized(controlledNorm) - safeRawO;
                }
            }
            ControlledResidual[p] = float4(deltaProxy, 0.0);
            return;
        }
        if (DebugView != 0 && DebugView != 6) {
            float3 raw = denoisedNorm - origNorm;
            float diagScale = max(1.0, max(origNorm.r, max(origNorm.g, origNorm.b)));
            float3 diagColor = origNorm;
            if (DebugView == 1) diagColor = saturate(.5 + (raw / diagScale) * 4);
            else if (DebugView == 2) diagColor = saturate(.5 + (residualNorm / diagScale) * 4);
            else if (DebugView == 3) diagColor = saturate(.5 + metrics.x * 4);
            else if (DebugView == 4) diagColor = saturate(length((DetailToLab(origNorm + residualNorm) - DetailToLab(origNorm)).yz) * 4);
            else if (DebugView == 5) diagColor = metrics.y;
            else if (DebugView == 7) diagColor = metrics.z;
            ControlledResidual[p] = float4(diagColor, 0);
            return;
        }
        ControlledResidual[p] = float4(clamp(all(isfinite(deltaScrgb)) ? deltaScrgb : 0.0, -65504.0, 65504.0), 0);
        return;
    }
    float4 origSample = ReducedColor.Load(int3(p,0));
    float3 o = origSample.rgb;
    float3 n = ReducedDenoised.Load(int3(p,0)).rgb;
    float4 metrics;
    float3 color = ControlledColor(local,o,n,metrics);
    if (!all(isfinite(o))) o = 0;
    float3 residual = color-o;
    if ((FinalizeOutput & 2) != 0 && DebugView == 0) {
        float3 outColor = color;
        if ((FinalizeOutput & 1) != 0) outColor = FinalizeSDRColor(outColor);
        ControlledResidual[p] = float4(outColor, origSample.a);
        return;
    }
    // Views are opt-in; no extra NR evaluation. Temporal output is bypassed
    // while viewing diagnostics, preserving the NR chain's raw observations.
    if (DebugView != 0 && DebugView != 6) {
        float3 raw = n-o;
        if (DebugView == 1) color = saturate(.5+raw*4);
        else if (DebugView == 2) color = saturate(.5+residual*4);
        else if (DebugView == 3) color = saturate(.5+metrics.x*4);
        else if (DebugView == 4) color = saturate(length((DetailToLab(o+residual)-DetailToLab(o)).yz)*4);
        else if (DebugView == 5) color = metrics.y;
        else if (DebugView == 7) color = metrics.z;
        residual = color-o;
    }
    // Gamut diagnostics are measured after interpolation against the full-size
    // base, so this view carries the same unbounded residual as normal output.
    ControlledResidual[p] = float4(DebugView != 0 && DebugView != 6 ? color : residual,0);
}
)hlsl";
}
