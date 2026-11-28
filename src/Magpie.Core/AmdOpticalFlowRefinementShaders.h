#pragma once

// SPDX-License-Identifier: GPL-3.0-only
// Phase-correlation pyramid and affine planes adapted from elefterian's Veyra patch.
// https://github.com/Likely7/Veyra-NRVideo/issues/391#issuecomment-7229480680

namespace Magpie::AmdOpticalFlowRefinementShaders {

constexpr char LUMA[] = R"(
// Capture luma at half resolution. Clamp taps on the last row or column of an odd image.
Texture2D<float4> color : register(t0);
RWTexture2D<float> luma : register(u0);
cbuffer Constants : register(b0) { uint2 inputExtent, outputExtent; };

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= outputExtent)) return;
    const uint2 p = id.xy * 2;
    const uint2 q = min(p + 1, inputExtent - 1);
    const float3 rgb = color[p].rgb + color[uint2(q.x, p.y)].rgb
                     + color[uint2(p.x, q.y)].rgb + color[q].rgb;
    luma[id.xy] = dot(rgb, float3(0.299, 0.587, 0.114)) * (255.0 * 0.25);
}
)";

constexpr char DOWNSAMPLE[] = R"(
// Only the incoming frame needs a new luma pyramid. The previous one is already cached.
Texture2D<float> inputLuma : register(t0);
RWTexture2D<float> outputLuma : register(u0);
cbuffer Constants : register(b0) { uint2 inputExtent, outputExtent; };

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= outputExtent)) return;
    const uint2 p = id.xy * 2;
    const uint2 q = min(p + 1, inputExtent - 1);
    outputLuma[id.xy] = (inputLuma[p] + inputLuma[uint2(q.x, p.y)]
                      + inputLuma[uint2(p.x, q.y)] + inputLuma[q]) * 0.25;
}
)";

constexpr char PHASE_FFT[] = R"(
// Separable 128-point FFT over overlap-aligned Hann windows. Each window owns
// a 128x256 atlas tile, with current and previous spectra stacked vertically.
// The FFT always reads an SRV and writes a separate UAV to avoid typed UAV loads.
Texture2D<float> currentLuma : register(t0);
Texture2D<float> previousLuma : register(t1);
Texture2D<float2> spectrum : register(t2);
RWTexture2D<float2> transformed : register(u0);

cbuffer Constants : register(b0)
{
    uint mode;
    uint winX;      // windows per row
    uint imgW;      // 1/8 image size
    uint imgH;
};

static const float PI = 3.14159265358979;
groupshared float2 line_[128];

uint rev7(uint i)
{
    return reversebits(i) >> 25;
}

float hann(uint n)
{
    return 0.5 - 0.5 * cos(2.0 * PI * n / 128.0);
}

[numthreads(64, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    const uint ln = gid.x, w = gid.y, img = gid.z, t = tid.x;
    const uint wx = w % winX, wy = w / winX;
    const uint ox = min(wx * 64, imgW - 128), oy = min(wy * 64, imgH - 128);
    const uint2 tile = uint2(wx * 128, wy * 256);
    // load two elements into bit-reversed positions
    [unroll] for (uint k = 0; k < 2; ++k)
    {
        const uint i = t + k * 64;
        float2 v;
        if (mode == 0)
        {
            const float a = img == 0 ? currentLuma[uint2(ox + i, oy + ln)] : previousLuma[uint2(ox + i, oy + ln)];
            v = float2(a * hann(i) * hann(ln), 0);
        }
        else if (mode == 1) v = spectrum[tile + uint2(ln, img * 128 + i)];
        else if (mode == 2) v = spectrum[tile + uint2(i, ln)];
        else v = spectrum[tile + uint2(ln, i)];
        line_[rev7(i)] = v;
    }
    GroupMemoryBarrierWithGroupSync();
    const float sgn = mode < 2 ? -1.0 : 1.0;
    [unroll] for (uint s = 1; s <= 7; ++s)
    {
        const uint half_ = 1u << (s - 1);
        const uint g = t / half_, k = t % half_;
        const uint i = g * 2 * half_ + k, j = i + half_;
        float sn, cs;
        sincos(sgn * PI * k / half_, sn, cs);
        const float2 b = line_[j];
        const float2 tw = float2(b.x * cs - b.y * sn, b.x * sn + b.y * cs);
        const float2 a = line_[i];
        GroupMemoryBarrierWithGroupSync();
        line_[i] = a + tw;
        line_[j] = a - tw;
        GroupMemoryBarrierWithGroupSync();
    }
    [unroll] for (uint k2 = 0; k2 < 2; ++k2)
    {
        const uint i = t + k2 * 64;
        const float2 v = line_[i];
        if (mode == 0) transformed[tile + uint2(i, img * 128 + ln)] = v;
        else if (mode == 1) transformed[tile + uint2(ln, img * 128 + i)] = v;
        else if (mode == 2) transformed[tile + uint2(i, ln)] = v;
        else transformed[tile + uint2(ln, i)] = v;
    }
}
)";

constexpr char PHASE_CROSS[] = R"(
// Remove the mean of each Hann window and normalize Fprevious * conj(Fcurrent).
// The resulting inverse transform peaks at the current-to-previous displacement.
Texture2D<float2> spec : register(t0);
RWTexture2D<float2> crossSpec : register(u0);

float h1(uint k)
{
    return k == 0 ? 64.0 : (k == 1 || k == 127) ? -32.0 : 0.0;
}

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint u = id.x % 128, v = id.y % 128;
    const uint2 tile = uint2(id.x - u, (id.y / 128) * 256);
    const float hh = h1(u) * h1(v) / 4096.0;
    const float2 a = spec[tile + uint2(u, v)] - spec[tile] * hh;
    const float2 b = spec[tile + uint2(u, 128 + v)] - spec[tile + uint2(0, 128)] * hh;
    const float2 c = float2(b.x * a.x + b.y * a.y, b.y * a.x - b.x * a.y);
    // Near-Nyquist bins from the decimated luma can pick the wrong period for
    // a half-sample pan. Taper their contribution to the coarse correlation.
    // The subsequent window and block searches still use unfiltered luma.
    const uint2 bin = uint2(u, v);
    const float2 frequency = float2(min(bin, 128u - bin));
    const float weight = 1.0 - smoothstep(32.0 * 32.0, 48.0 * 48.0, dot(frequency, frequency));
    crossSpec[tile + uint2(u, v)] = c * (weight / (length(c) + 1e-6));
}
)";

constexpr char PHASE_PEAK[] = R"(
// Recover the integer peak of the inverse transform, in full-resolution (dy, dx).
Texture2D<float2> crossSpec : register(t0);
RWTexture2D<float2> field : register(u0);

cbuffer Constants : register(b0)
{
    uint scale;
};

groupshared float bestV[256];
groupshared uint bestI[256];

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    const uint t = tid.x;
    const uint2 tile = gid.xy * uint2(128, 256);
    float bv = -1e30; uint bi = 0;
    for (uint i = t; i < 16384; i += 256)
    {
        const float v = crossSpec[tile + uint2(i & 127, i >> 7)].x;
        if (v > bv) { bv = v; bi = i; }
    }
    bestV[t] = bv; bestI[t] = bi;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128; s > 0; s >>= 1)
    {
        if (t < s)
        {
            const float o = bestV[t + s]; const uint oi = bestI[t + s];
            if (o > bestV[t] || (o == bestV[t] && oi < bestI[t])) { bestV[t] = o; bestI[t] = oi; }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (t == 0)
    {
        int dy = int(bestI[0] >> 7), dx = int(bestI[0] & 127);
        if (dy > 64) dy -= 128;
        if (dx > 64) dx -= 128;
        field[gid.xy] = float2(dy, dx) * scale;
    }
}
)";

constexpr char PYRAMID_GRID[] = R"(
// The last window aligns to the far edge, so its center can have a shorter stride.
float CentreOf(uint i, uint window, uint extent)
{
    const uint halfWidth = window / 2;
    return min(halfWidth + i * halfWidth, extent - halfWidth);
}

float GridIndex(float position, uint count, uint window, uint extent)
{
    if (count <= 1) return 0;
    const float stride = window / 2;
    const uint left = min(uint(max(position - stride, 0.0) / stride), count - 2);
    const float a = CentreOf(left, window, extent), b = CentreOf(left + 1, window, extent);
    return float(left) + saturate((position - a) / max(b - a, 1.0));
}

float2 FlowAt(Texture2D<float2> field, float2 xy, uint window, uint2 grid, uint2 extent)
{
    const float2 uv = float2(GridIndex(xy.x, grid.x, window, extent.x),
                             GridIndex(xy.y, grid.y, window, extent.y));
    const uint2 first = uint2(uv), next = min(first + 1, grid - 1);
    const float2 f = frac(uv);
    return lerp(lerp(field[first], field[uint2(next.x, first.y)], f.x),
                lerp(field[uint2(first.x, next.y)], field[next], f.x), f.y);
}
)";

constexpr char WINDOW_SEARCH[] = R"(
// Each window refines its parent motion by testing a small SAD corridor.
Texture2D<float> currentLevel : register(t0);
Texture2D<float> previousLevel : register(t1);
Texture2D<float2> parentField : register(t2);
RWTexture2D<float2> outField : register(u0);

cbuffer Constants : register(b0)
{
    uint2 levelExtent;
    uint scale, window;
    uint2 fullExtent;
    uint parentWindow, radius;
    uint2 parentGrid;
    uint step;
};

groupshared float costs[128];
groupshared uint winners[128];

uint OffsetPriority(uint candidate, uint side)
{
    const int2 offset = int2(candidate / side, candidate % side) - int(side / 2);
    return uint(offset.x * offset.x + offset.y * offset.y) * 128 + candidate;
}

[numthreads(128, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    const uint t = tid.x;
    const float2 center = float2(CentreOf(gid.x, window, fullExtent.x),
                                 CentreOf(gid.y, window, fullExtent.y));
    const int2 topLeft = int2((center - window / 2) / scale);
    const int2 parent = int2(round(FlowAt(parentField, center, parentWindow, parentGrid, fullExtent).yx / scale));
    const int size = int(window / scale);
    const uint side = radius * 2 + 1;
    float cost = 1e30;
    if (t < side * side)
    {
        const int2 offset = int2(t % side, t / side) - int(radius);
        const int2 prevStart = topLeft + parent + offset;
        // Compare only the real overlap so a pan can still win at the image edge.
        const uint2 start = uint2(max(0, -prevStart));
        const int2 first = int2((start + step - 1) / step * step);
        const int2 end = min(size, int2(levelExtent) - prevStart);
        const int2 overlap = max(0, end - first);
        if (overlap.x * overlap.y * 4 >= size * size * 3)
        {
            float sum = 0;
            uint samples = 0;
            for (int y = first.y; y < end.y; y += int(step))
                for (int x = first.x; x < end.x; x += int(step))
                {
                    const int2 p = int2(x, y);
                    sum += abs(currentLevel[topLeft + p] - previousLevel[prevStart + p]);
                    ++samples;
                }
            cost = sum / samples;
        }
    }
    costs[t] = cost;
    winners[t] = t;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 64; stride > 0; stride >>= 1)
    {
        if (t < stride)
        {
            const float other = costs[t + stride];
            const uint candidate = winners[t + stride];
            if (other < costs[t] || (other == costs[t] &&
                OffsetPriority(candidate, side) < OffsetPriority(winners[t], side)))
            {
                costs[t] = other;
                winners[t] = candidate;
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (t == 0)
    {
        const int2 best = int2(winners[0] % side, winners[0] / side) - int(radius);
        const int2 offset = costs[0] < 1e29 ? best : 0;
        outField[gid.xy] = float2((parent + offset).yx) * scale;
    }
}
)";

constexpr char BLOCK_FLOW[] = R"(
// Choose a motion vector for each 8x8 block. A candidate far from the pyramid
// requires a larger error reduction to displace it, avoiding period-sized aliases.
Texture2D<float> currentHalf : register(t0);
Texture2D<float> previousHalf : register(t1);
Texture2D<float2> pyrField : register(t2);
Texture2D<float2> prevField : register(t3);
Texture2D<int2> amdRaw : register(t4);
Texture2D<uint> sceneChange : register(t5);
RWTexture2D<float2> outField : register(u0);

cbuffer Constants : register(b0)
{
    uint2 grid, halfExtent, fullExtent, finestGrid;
    uint temporalValid;
};

float cost(uint2 b, float2 v, int ctx)
{
    const int cy = int((b.y * 8 + 4) / 2), cx = int((b.x * 8 + 4) / 2);
    const int vy = int(round(v.x / 2)), vx = int(round(v.y / 2));
    float s = 0; float n = 0;
    const int st = 4;
    for (int i = -ctx / 2; i < ctx / 2; i += st)
    {
        const int y = clamp(cy + i, 0, int(halfExtent.y) - 1), yp = clamp(cy + i + vy, 0, int(halfExtent.y) - 1);
        for (int j = -ctx / 2; j < ctx / 2; j += st)
        {
            const int x = clamp(cx + j, 0, int(halfExtent.x) - 1), xp = clamp(cx + j + vx, 0, int(halfExtent.x) - 1);
            s += abs(currentHalf[uint2(x, y)] - previousHalf[uint2(xp, yp)]);
            n += 1;
        }
    }
    return s / n;
}

// The pyramid search (+-2 px, 3x3 candidates) keeps its 16x16 costs; the temporal search reuses
// every candidate the two 3x3 sets share (same 2 px grid), and skips the 32x32 cost when the
// temporal winner is the pyramid's. Same choices as evaluating everything.
float2 localSearch(uint2 b, float2 base, int rad, float2 knownBase, float knownCost[9], bool useKnown)
{
    base = round(base / 2) * 2;
    float best = 1e30; float2 out_ = base;
    for (int dy = -rad; dy <= rad; dy += 2)
        for (int dx = -rad; dx <= rad; dx += 2)
        {
            const float2 v = base + float2(dy, dx);
            const float2 d = (v - knownBase) / 2;
            float c;
            if (useKnown && all(abs(d) <= 1))
            {
                const int k = int(d.x + 1) * 3 + int(d.y + 1);
                c = knownCost[0];
                [unroll] for (int i = 1; i < 9; ++i) if (k == i) c = knownCost[i];
            }
            else c = cost(b, v, 16);
            if (c < best || (c == best && dx == 0 && dy == 0)) { best = c; out_ = v; }
        }
    return out_;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= grid)) return;
    const uint2 b = id.xy;
    // FidelityFX SCD history bit zero describes this frame, bit one the last one.
    const uint cut = sceneChange[uint2(1, 0)];
    if ((cut & 1u) != 0)
    {
        outField[b] = 0;
        return;
    }
    const int2 r = amdRaw[b];
    const float2 amd = float2(r.y, r.x);
    const float2 pb = round(FlowAt(pyrField, float2(b) * 8 + 4, 64, finestGrid, fullExtent) / 2) * 2;
    float pc[9];
    float2 pyr = pb; float pbest = 1e30;
    [unroll] for (int i = 0; i < 9; ++i)
    {
        const float2 v = pb + float2((i / 3 - 1) * 2, (i % 3 - 1) * 2);
        pc[i] = cost(b, v, 16);
        if (pc[i] < pbest || (pc[i] == pbest && i == 4)) { pbest = pc[i]; pyr = v; }
    }
    // On a periodic facade a vector one floor away costs about the same as the right one (SAD does
    // not tell floors apart; the phase-correlation pyramid does). A candidate more than 4 px from
    // the pyramid's vector therefore has to be clearly cheaper to win (ADVICE-4 1.2).
    const float farT = 0.8, farA = 0.3, fAmd = 0.7, fPyr = 0.8;
    const float ca = cost(b, amd, 32);
    const float cp = all(pyr == amd) ? ca : cost(b, pyr, 32);
    const bool amdFar = any(abs(amd - pyr) > 4);
    const bool amdWins = ca < (amdFar ? farA : fAmd) * cp;
    float2 pm = amdWins ? amd : pyr;
    float2 v = pm;
    if (temporalValid != 0 && (cut & 2u) == 0)
    {
        v = localSearch(b, prevField[b], 2, pb, pc, true);
        float cv = all(v == pyr) ? cp : (all(v == amd) ? ca : cost(b, v, 32));
        const float cpm = amdWins ? ca : cp;
        if (any(abs(v - pyr) > 4)) { if (!(cv < farT * cpm)) { v = pm; cv = cpm; } }
        else if (cpm < fPyr * cv) { v = pm; cv = cpm; }
        if (!all(v == amd) && ca < (any(abs(amd - pyr) > 4) ? farA : fAmd) * cv) v = amd;
    }
    outField[b] = v;
}
)";

constexpr char PLANE_FIT[] = R"(
// Fit an affine motion model per 16x16 block tile using contrast-weighted least
// squares. Photometric residuals protect another surface's own motion or admit
// a second model if sufficient blocks disagree with the first.
Texture2D<float> currentHalf : register(t0);
Texture2D<float> previousHalf : register(t1);
Texture2D<float2> blockField : register(t2);   // final block vectors (dy, dx)
Texture2D<float2> level64 : register(t3);      // 64 px window level (dy, dx)
Texture2D<uint> sceneChange : register(t4);
RWTexture2D<float2> planeField : register(u0);

cbuffer Constants : register(b0)
{
    uint2 grid, halfExtent, fullExtent, finestGrid;
};
static const float residualThreshold = 0.35;

#define TS 16
#define NT (TS * TS)
groupshared float red[12][NT];
groupshared float sol[6];
groupshared uint cnt[2];

float prevAt(float y, float x)
{
    y = clamp(y, 0, float(halfExtent.y) - 1.001); x = clamp(x, 0, float(halfExtent.x) - 1.001);
    const uint y0 = uint(y), x0 = uint(x); const float ty = y - y0, tx = x - x0;
    return lerp(lerp(previousHalf[uint2(x0, y0)], previousHalf[uint2(x0 + 1, y0)], tx),
                lerp(previousHalf[uint2(x0, y0 + 1)], previousHalf[uint2(x0 + 1, y0 + 1)], tx), ty);
}

// normalised SAD of block b with vector v; cur samples and contrast are the caller's
float residual(uint2 b, float2 v, float c[16], float con)
{
    const float cy = (b.y * 8 + 4) / 2.0, cx = (b.x * 8 + 4) / 2.0;
    float s = 0; int n = 0;
    [unroll] for (int i = -8; i < 8; i += 4)
        [unroll] for (int j = -8; j < 8; j += 4)
        {
            s += abs(c[n] - prevAt(cy + i + v.x / 2, cx + j + v.y / 2)); ++n;
        }
    return s / 16.0 / con;
}

float2 model(float2 X)
{
    return float2(sol[0] * X.x + sol[1] * X.y + sol[2], sol[3] * X.x + sol[4] * X.y + sol[5]);
}

// weighted least squares of V over (X.x, X.y, 1); keeps the previous solution when the system
// is degenerate, falls back to the weighted mean when the slopes are not determined
void fit(uint t, float w, float2 X, float2 V)
{
    red[0][t] = w * X.x * X.x; red[1][t] = w * X.x * X.y; red[2][t] = w * X.x;
    red[3][t] = w * X.y * X.y; red[4][t] = w * X.y;       red[5][t] = w;
    red[6][t] = w * X.x * V.x; red[7][t] = w * X.y * V.x; red[8][t] = w * V.x;
    red[9][t] = w * X.x * V.y; red[10][t] = w * X.y * V.y; red[11][t] = w * V.y;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = NT / 2; s > 0; s >>= 1)
    {
        if (t < s) [unroll] for (int k = 0; k < 12; ++k) red[k][t] += red[k][t + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (t == 0 && red[5][0] > 1e-4)
    {
        const float a = red[0][0], b = red[1][0], c = red[2][0], d = red[3][0], e = red[4][0], f = red[5][0];
        // symmetric [[a b c][b d e][c e f]]
        const float A00 = d * f - e * e, A01 = c * e - b * f, A02 = b * e - c * d;
        const float A11 = a * f - c * c, A12 = b * c - a * e, A22 = a * d - b * b;
        const float det = a * A00 + b * A01 + c * A02;
        if (abs(det) > 1e-6 * f * f * f)
        {
            [unroll] for (int comp = 0; comp < 2; ++comp)
            {
                const float r0 = red[6 + comp * 3][0], r1 = red[7 + comp * 3][0], r2 = red[8 + comp * 3][0];
                sol[comp * 3 + 0] = (A00 * r0 + A01 * r1 + A02 * r2) / det;
                sol[comp * 3 + 1] = (A01 * r0 + A11 * r1 + A12 * r2) / det;
                sol[comp * 3 + 2] = (A02 * r0 + A12 * r1 + A22 * r2) / det;
            }
        }
        else
        {
            sol[0] = sol[1] = sol[3] = sol[4] = 0;
            sol[2] = red[8][0] / f; sol[5] = red[11][0] / f;
        }
    }
    GroupMemoryBarrierWithGroupSync();
}

uint countIf(uint t, bool v, uint slot)
{
    if (t == 0) cnt[slot] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (v) InterlockedAdd(cnt[slot], 1);
    GroupMemoryBarrierWithGroupSync();
    const uint n = cnt[slot];
    GroupMemoryBarrierWithGroupSync();
    return n;
}

[numthreads(NT, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    if ((sceneChange[uint2(1, 0)] & 1u) != 0) return;
    const uint t = tid.x;
    const uint2 b = uint2(gid.x * TS + t % TS, gid.y * TS + t / TS);
    const bool valid = all(b < grid);
    const uint2 bc = min(b, grid - 1);
    const float2 X = float2((float(t / TS) - TS / 2) / TS, (float(t % TS) - TS / 2) / TS);   // (y, x)
    const float2 own = blockField[bc];
    const float2 v64 = FlowAt(level64, float2(bc) * 8 + 4, 64, finestGrid, fullExtent);

    float c[16]; float mean = 0; int n = 0;
    const float cy = (bc.y * 8 + 4) / 2.0, cx = (bc.x * 8 + 4) / 2.0;
    [unroll] for (int i = -8; i < 8; i += 4)
        [unroll] for (int j = -8; j < 8; j += 4)
        {
            c[n] = currentHalf[uint2(clamp(int(cx) + j, 0, int(halfExtent.x) - 1), clamp(int(cy) + i, 0, int(halfExtent.y) - 1))];
            mean += c[n]; ++n;
        }
    mean /= 16; float con = 0;
    [unroll] for (int k = 0; k < 16; ++k) con += abs(c[k] - mean);
    con = con / 16 + 2.0;
    const float w = valid ? min(con, 40.0) : 0.0;
    const float rOwn = residual(bc, own, c, con);
    const uint nValid = countIf(t, valid, 0);

    // model 1
    if (t == 0) { [unroll] for (int k = 0; k < 6; ++k) sol[k] = 0; }
    GroupMemoryBarrierWithGroupSync();
    fit(t, valid ? 1.0 : 0.0, X, v64);
    [loop] for (int it = 0; it < 3; ++it)
    {
        const float2 m = model(X);
        const bool inl = valid && max(abs(own.x - m.x), abs(own.y - m.y)) <= 2.0;
        if (countIf(t, inl, 1) < 6) break;
        fit(t, inl ? w : 0.0, X, own);
    }
    const float2 m1 = model(X);
    const float rM1 = residual(bc, m1, c, con);
    float2 res = rM1 < residualThreshold ? m1 : (rOwn < residualThreshold ? own : m1);
    const bool unexpl = valid && rM1 >= residualThreshold;

    // model 2
    const uint nUn = countIf(t, unexpl, 0);
    if (nUn >= 12 && float(nUn) > 0.12 * float(nValid))
    {
        fit(t, unexpl ? w : 0.0, X, own);
        [loop] for (int it2 = 0; it2 < 3; ++it2)
        {
            const float2 m = model(X);
            const bool inl = unexpl && max(abs(own.x - m.x), abs(own.y - m.y)) <= 2.0;
            if (countIf(t, inl, 1) < 6) break;
            fit(t, inl ? w : 0.0, X, own);
        }
        const float2 m2 = model(X);
        const float rM2 = residual(bc, m2, c, con);
        if (unexpl && rM2 < residualThreshold && rM2 < rOwn + 0.05) res = m2;
    }
    if (valid) planeField[b] = res;
}
)";

constexpr char PLANE_EXPAND[] = R"(
// Interpolate within a coherent motion surface without smoothing across a
// boundary. The consumer gets current-to-previous vectors in source pixels.
Texture2D<float2> planeField : register(t0);   // (dy, dx) full flow px per 8x8 block
Texture2D<uint> sceneChange : register(t1);
RWTexture2D<float2> motion : register(u0);
RWTexture2D<float> confidence : register(u1);

cbuffer Constants : register(b0)
{
    uint2 grid, extent;
};

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= extent)) return;
    if ((sceneChange[uint2(1, 0)] & 1u) != 0)
    {
        motion[id.xy] = 0;
        confidence[id.xy] = 0;
        return;
    }
    const float2 p = float2(id.xy) + 0.5;
    const float2 f = clamp(p / 8.0 - 0.5, 0, float2(grid.x - 1, grid.y - 1));
    const uint2 o = uint2(round(f));
    const float2 vo = planeField[o];
    const uint x0 = uint(f.x), y0 = uint(f.y), x1 = min(x0 + 1, grid.x - 1), y1 = min(y0 + 1, grid.y - 1);
    const float tx = f.x - x0, ty = f.y - y0;
    const uint2 q[4] = { uint2(x0, y0), uint2(x1, y0), uint2(x0, y1), uint2(x1, y1) };
    const float wq[4] = { (1 - tx) * (1 - ty), tx * (1 - ty), (1 - tx) * ty, tx * ty };
    float2 s = 0; float ws = 0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        const float2 v = planeField[q[i]];
        if (max(abs(v.x - vo.x), abs(v.y - vo.y)) <= 1.5) { s += wq[i] * v; ws += wq[i]; }
    }
    const float2 v = ws > 1e-4 ? s / ws : vo;                                    // (dy, dx) flow px
    motion[id.xy] = v.yx;
    confidence[id.xy] = 0.65;
}
)";

}
