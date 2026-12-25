#include <windows.h>
#include <cassert>
#include <iostream>
#include <map>
#include <string>
#include <vector>
#include "../src/Magpie.Core/include/XeSSFGParameters.h"
#include "../src/Magpie.Core/include/OpticalFlowDefaults.h"
#include "../src/Magpie.Core/XeSSFGTiming.h"
#include "../src/Magpie.Core/XeSSFGCompatibility.h"

using namespace Magpie;
using namespace Magpie::XeSSFGCompatibility;
struct Effect { std::wstring name; std::map<std::wstring, float> parameters; int scale = 7; };
struct Mode { std::wstring name; std::vector<Effect> effects; };

static void Migration() {
    // Legacy x2 allows {0, 1, 2, 3, 4}; legacy MFG allows {0, 1, 3, 4} and maps 2 -> 0 (never clamped to 3/4).
    for (const auto* id : {L"XeSSFG\\XeSS_FrameGeneration_x2_ZeroMV", L"XeSSFG\\XeSS_MultiFrameGeneration_ZeroMV"}) {
        const bool isMfg = std::wstring_view(id) == L"XeSSFG\\XeSS_MultiFrameGeneration_ZeroMV";
        for (int method = 0; method <= 4; ++method)
        for (int amd = 0; amd <= AMD_OPTICAL_FLOW_MAX_QUALITY; ++amd)
        for (int nv = 1; nv <= NVIDIA_OPTICAL_FLOW_MAX_QUALITY; ++nv)
        for (int lam = 0; lam <= LAMINAR_OPTICAL_FLOW_MAX_QUALITY; ++lam) {
            std::vector<Mode> modes{{L"Custom", {{L"First"}, {id, {{L"multiplier",4.0f},
                {L"opticalFlowMethod",float(method)}, {L"amdOpticalFlowMode",float(amd)},
                {L"nvidiaOpticalFlowQuality",float(nv)}, {L"laminarOpticalFlowQuality",float(lam)}}},
                {L"Last"}, {id}}}};
            assert(MigrateXeSSFGEffects(modes));
            uint32_t oldFlowVersion = 0;
            ApplyOpticalFlowDefaultsMigration(modes, oldFlowVersion);
            auto& e = modes[0].effects[1];
            const int expectedMethod = (isMfg && method == 2) ? 0 : method;
            assert(modes.size()==1 && modes[0].name==L"Custom" && modes[0].effects.size()==3);
            assert(e.name==XESS_FG_EFFECT && e.scale==7 && e.parameters[L"multiplier"]==2);
            assert(e.parameters[L"opticalFlowMethod"]==expectedMethod &&
                e.parameters[L"amdOpticalFlowMode"]==amd &&
                e.parameters[L"nvidiaOpticalFlowQuality"]==nv &&
                e.parameters[L"laminarOpticalFlowQuality"]==lam);
            e.parameters[L"multiplier"] = 4;
            assert(!MigrateXeSSFGEffects(modes));
            assert(e.parameters[L"multiplier"]==4);
        }
        std::vector<Mode> missing{{L"Missing", {{id}}}};
        assert(MigrateXeSSFGEffects(missing));
        assert(missing[0].effects[0].parameters[L"opticalFlowMethod"]==0);
        assert(missing[0].effects[0].parameters[L"laminarOpticalFlowQuality"]==
            float(static_cast<uint8_t>(LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY)));
    }
    // Existing v4e selections on unified XeSS_FrameGeneration keep valid 0/1 AMD modes and
    // normalize removed amdOpticalFlowMode=2 -> 1 (Quality), while missing laminarOpticalFlowQuality defaults to 2 (Quality).
    for (int method : {0, 1, 2, 3, 4}) {
        std::vector<Mode> existing{{L"Existing", {{std::wstring(XESS_FG_EFFECT),
            {{L"multiplier", 2.0f}, {L"opticalFlowMethod", float(method)},
             {L"amdOpticalFlowMode", 2.0f}, {L"nvidiaOpticalFlowQuality", 4.0f}}}}}};
        assert(MigrateXeSSFGEffects(existing));
        auto& ep = existing[0].effects[0].parameters;
        assert(ep[L"opticalFlowMethod"] == float(method));
        assert(ep[L"amdOpticalFlowMode"] == 1.0f && ep[L"nvidiaOpticalFlowQuality"] == 4.0f);
        assert(ep[L"laminarOpticalFlowQuality"] == float(static_cast<uint8_t>(LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY)));
        assert(!MigrateXeSSFGEffects(existing));
    }
    std::vector<Mode> fresh{{L"New", {{std::wstring(XESS_FG_EFFECT)}}}};
    assert(MigrateXeSSFGEffects(fresh));
    auto& p=fresh[0].effects[0].parameters;
    assert(p[L"multiplier"]==2 && p[L"opticalFlowMethod"]==0 && p[L"amdOpticalFlowMode"]==1 &&
        p[L"laminarOpticalFlowQuality"]==float(static_cast<uint8_t>(LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY)));
    p[L"opticalFlowMethod"] = NAN;
    p[L"laminarOpticalFlowQuality"] = 9.0f;
    p[L"multiplier"] = 3.5f;
    assert(MigrateXeSSFGEffects(fresh));
    assert(p[L"opticalFlowMethod"]==0 && p[L"multiplier"]==2 &&
        p[L"laminarOpticalFlowQuality"]==float(static_cast<uint8_t>(LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY)));
    p[L"opticalFlowMethod"] = 5.0f;
    p[L"laminarOpticalFlowQuality"] = -1.0f;
    assert(MigrateXeSSFGEffects(fresh));
    assert(p[L"opticalFlowMethod"]==0 &&
        p[L"laminarOpticalFlowQuality"]==float(static_cast<uint8_t>(LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY)));
}
struct FaultBackend {
    std::array<uint8_t, 8> memory{};
    int reject = -1, fail = -1, rollbackFail = -1, writes = 0;
    bool Preflight(Patch& p) noexcept { return int(p.rva)!=reject && memory[p.rva]==p.original[0]; }
    bool Write(Patch& p, bool restore) noexcept {
        ++writes;
        memory[p.rva] = restore ? p.original[0] : p.replacement[0];
        return int(p.rva)!=(restore?rollbackFail:fail);
    }
};
static void Transactions() {
    std::array<Patch,8> patches{};
    for(uint32_t i=0;i<8;++i) { patches[i].rva=i; patches[i].size=1; patches[i].replacement[0]=9; }
    for(int i=0;i<8;++i) {
        FaultBackend rejected; rejected.reject=i;
        assert(InstallPatches(patches,rejected)==PatchResult::Rejected && rejected.writes==0);
        FaultBackend failed; failed.fail=i;
        assert(InstallPatches(patches,failed)==PatchResult::RolledBack);
        for(auto v:failed.memory) assert(v==0);
        failed.rollbackFail=i;
        assert(InstallPatches(patches,failed)==PatchResult::Poisoned);
    }
    FaultBackend ok;
    assert(InstallPatches(patches,ok)==PatchResult::Success);
    assert(RestorePatches(patches,ok));
    for(auto v:ok.memory) assert(v==0);
}
static void Timing() {
    XeSSFGTiming clock;
    assert(clock.Submit({1,1,1,100000},100,0).reset);
    auto x=clock.Submit({2,1,1,300000},160,40);
    assert(x.captured && x.sourceMs==20 && x.fedMs==20); // independent capture ignores Present wait
    x=clock.Submit({4,1,1,700000},220,40);
    assert(!x.reset && !x.captured && x.sourceMs==40 && x.fedMs==20); // skipped frame, same session
    assert(clock.Submit({5,2,1,900000},240,0).reset); // capture restarted
    x=clock.Submit({6,2,1,1100000},260,0);
    assert(!x.reset && x.captured && x.fedMs==20); // recover on the next frame
    assert(clock.Submit({7,2,2,1300000},280,0).reset); // resource recreated
    assert(clock.Submit({8,2,2,1200000},300,0).reset); // time goes backwards
    assert(clock.Submit({9,2,2,1400000},1000,0).reset); // long pause
    clock.Reset();
    assert(clock.Submit({1,1,1,0},100,0).reset);
    assert(clock.Submit({2,1,1,0},150,30).fedMs==20);
    assert(clock.Submit({2,1,1,0},170,0).reset); // repeated source identity
    clock.Reset();
    unsigned resets = 0;
    for (uint64_t frame = 1; frame <= 120; ++frame) {
        x = clock.Submit({frame,1,1,1000000 + static_cast<int64_t>(frame)*166667},
            1000 + static_cast<double>(frame)*16.6667, 0);
        resets += x.reset;
        if (frame > 1) assert(x.captured && std::abs(x.fedMs-16.6667)<0.0001);
    }
    assert(resets==1); // production capture sequence remains constant for all 120 frames
    // Startup outlier, real low FPS, sustained rate change and pause recovery.
    for (const int period : {16, 25, 33, 100, 250}) {
        clock.Reset();
        int64_t timestamp = 1000000;
        double now = 1000;
        clock.Submit({1,1,1,timestamp},now,0);
        timestamp += 4000000; now += 400;
        assert(clock.Submit({2,1,1,timestamp},now,0).fedMs == 400);
        for (uint64_t f = 3; f <= 14; ++f) {
            timestamp += period * 10000; now += period;
            assert(clock.Submit({f,1,1,timestamp},now,0).fedMs == period);
        }
        for (uint64_t f = 15; f <= 25; ++f) {
            timestamp += 2000000; now += 200;
            x = clock.Submit({f,1,1,timestamp},now,0);
        }
        assert(x.fedMs == 200); // no permanent clamp to the earlier fast rate
        timestamp += 10000000; now += 1000;
        assert(clock.Submit({26,1,1,timestamp},now,0).reset);
        timestamp += period * 10000; now += period;
        assert(clock.Submit({27,1,1,timestamp},now,0).fedMs == period);
    }

    // Bimodal {16.667, 33.333} (40 FPS @ 60 Hz / 60->40 Auto sync, minPeriodMs = 0).
    {
        clock.Reset();
        int64_t ts = 1000000;
        double now = 1000.0;
        const std::array<double, 2> pattern{ 16.667, 33.333 };
        assert(clock.Submit({1,1,1,ts}, now, 0, 0.0).reset);
        for (uint64_t f = 2; f <= 80; ++f) {
            const double dt = pattern[(f - 2) % pattern.size()];
            ts += static_cast<int64_t>(std::llround(dt * 10000.0));
            now += dt;
            x = clock.Submit({f,1,1,ts}, now, 0, 0.0);
            assert(!x.reset);
            if (f == 5 || f >= 13) {
                assert(std::abs(x.fedMs - 25.0) < 0.01);
            }
        }
    }

    // Non-divisor cadences (minPeriodMs = 0): 45@120, 50@120, 60@144.
    {
        struct CadenceCase { std::vector<double> pattern; double expectedMs; double tolMs; };
        const std::vector<CadenceCase> cases{
            { { 25.0, 25.0, 16.667 }, 22.222, 0.8 },
            { { 16.667, 16.667, 25.0, 16.667, 25.0 }, 20.000, 0.5 },
            { { 13.889, 13.889, 20.833, 13.889, 20.833 }, 16.667, 0.5 },
        };
        for (const auto& c : cases) {
            clock.Reset();
            int64_t ts = 1000000;
            double now = 1000.0;
            assert(clock.Submit({1,1,1,ts}, now, 0, 0.0).reset);
            const double minDt = *std::min_element(c.pattern.begin(), c.pattern.end());
            const double maxDt = *std::max_element(c.pattern.begin(), c.pattern.end());
            double steadySum = 0.0;
            int steadyCount = 0;
            for (uint64_t f = 2; f <= 72; ++f) {
                const double dt = c.pattern[(f - 2) % c.pattern.size()];
                ts += static_cast<int64_t>(std::llround(dt * 10000.0));
                now += dt;
                x = clock.Submit({f,1,1,ts}, now, 0, 0.0);
                assert(!x.reset);
                if (f >= 13) {
                    steadySum += x.fedMs;
                    ++steadyCount;
                    assert(x.fedMs > minDt && x.fedMs < maxDt);
                }
            }
            assert(steadyCount == 60);
            assert(std::abs(steadySum / steadyCount - c.expectedMs) <= c.tolMs);
        }
    }

    // Transient dual spikes at 30 FPS: trimmed mean ignores 2 consecutive high spikes.
    {
        clock.Reset();
        int64_t ts = 1000000;
        double now = 1000.0;
        assert(clock.Submit({1,1,1,ts}, now, 0, 0.0).reset);
        for (uint64_t f = 2; f <= 15; ++f) {
            ts += 333340; now += 33.334;
            x = clock.Submit({f,1,1,ts}, now, 0, 0.0);
            assert(!x.reset && std::abs(x.fedMs - 33.334) < 0.001);
        }
        ts += 416680; now += 41.668;
        x = clock.Submit({16,1,1,ts}, now, 0, 0.0);
        assert(!x.reset && std::abs(x.fedMs - 33.334) < 0.001);
        ts += 500000; now += 50.000;
        x = clock.Submit({17,1,1,ts}, now, 0, 0.0);
        assert(!x.reset && std::abs(x.fedMs - 33.334) < 0.001);
    }

    // XeLL minPeriodMs floor.
    {
        clock.Reset();
        int64_t ts = 1000000;
        double now = 1000.0;
        x = clock.Submit({1,1,1,ts}, now, 0, 25.0);
        assert(x.reset && x.fedMs == 0.0);
        ts += 166670; now += 16.667;
        x = clock.Submit({2,1,1,ts}, now, 0, 25.0);
        assert(!x.reset && std::abs(x.fedMs - 25.0) < 0.001);
        // Frame Sync OFF (minPeriodMs = 0) reports raw 16.667.
        clock.Reset();
        ts = 1000000; now = 1000.0;
        assert(clock.Submit({1,1,1,ts}, now, 0, 0.0).reset);
        ts += 166670; now += 16.667;
        x = clock.Submit({2,1,1,ts}, now, 0, 0.0);
        assert(!x.reset && std::abs(x.fedMs - 16.667) < 0.001);
        // Slower 30 FPS (33.334) is not clamped down by 25.0 floor.
        clock.Reset();
        ts = 1000000; now = 1000.0;
        assert(clock.Submit({1,1,1,ts}, now, 0, 25.0).reset);
        ts += 333340; now += 33.334;
        x = clock.Submit({2,1,1,ts}, now, 0, 25.0);
        assert(!x.reset && std::abs(x.fedMs - 33.334) < 0.001);
    }

    // Alternating frameId +1 / +2 (captured toggling true/false) must not wipe rolling window.
    {
        clock.Reset();
        uint64_t fid = 1;
        int64_t ts = 1000000;
        double now = 1000.0;
        assert(clock.Submit({fid,1,1,ts}, now, 0, 0.0).reset);
        for (int i = 0; i < 20; ++i) {
            const bool stepTwo = (i % 2) == 1;
            fid += stepTwo ? 2 : 1;
            const double dt = stepTwo ? 33.333 : 16.667;
            ts += static_cast<int64_t>(std::llround(dt * 10000.0));
            now += dt;
            x = clock.Submit({fid,1,1,ts}, now, 0, 0.0);
            assert(!x.reset);
            assert(x.captured == !stepTwo);
            if (i >= 11) {
                // If captured toggling wiped the buffer to 1 sample, fedMs would snap to 16.667 or 33.333.
                assert(std::abs(x.fedMs - 25.0) < 0.01);
            }
        }
    }
}
static void* NativeTimestamp(void*, int64_t* out, void*, void*, uint32_t, uint32_t) { *out=100000000; return out; }
static void Deadlines() {
    Pacing::g_enabled = true;
    Pacing::g_tsNative=&NativeTimestamp;
    QueryPerformanceFrequency(&Pacing::g_freq);
    std::array<uint8_t, 0x400> ctx{};
    float measured=4;
    memcpy(ctx.data()+Pacing::RingOffset+Pacing::RingMeasuredOffset,&measured,4);
    Pacing::EnterContext(ctx.data());
    int64_t timing[2]{9,20000000}, out=0;
    Pacing::TsDetour(nullptr,&out,nullptr,timing,1,4);
    assert(out==104000000); // restores 5 ms step versus native 1 ms clamp
    Pacing::TsDetour(nullptr,&out,nullptr,timing,2,4);
    assert(out==109000000);
    Pacing::sourcePeriodNs.store(16000000);
    timing[1]=200000000; // inflated SDK ring must not stretch the source cadence
    Pacing::TsDetour(nullptr,&out,nullptr,timing,1,4);
    assert(out==103000000);
    Pacing::TsDetour(nullptr,&out,nullptr,timing,2,4);
    assert(out==107000000);
    // Delay beyond the whole burst: deadlines stay in the SDK time domain.
    // The old QPC reanchor appended a fresh full interval after this delay.
    Sleep(30);
    Pacing::TsDetour(nullptr,&out,nullptr,timing,3,4);
    assert(out==111000000);
    Pacing::TsDetour(nullptr,&out,nullptr,timing,1,4);
    assert(out==103000000); // next burst has no inherited lateness
    Pacing::TsDetour(nullptr,&out,nullptr,timing,3,4);
    assert(out==111000000); // skipped index preserves the original slot
    timing[1] = 24000000;
    Pacing::sourcePeriodNs.store(24000000);
    Pacing::TsDetour(nullptr,&out,nullptr,timing,1,3);
    assert(out==106666667);
    Sleep(30);
    Pacing::TsDetour(nullptr,&out,nullptr,timing,2,3);
    assert(out==114666667);
    // Fallback must also leave expired slots expired, not add a full interval.
    Pacing::g_intervalQpc = Pacing::QpcFromNs(10000000);
    Pacing::g_periodNs = 30000000;
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    const auto expired = now.QuadPart - Pacing::QpcFromNs(100000000);
    Pacing::g_targetQpc = expired;
    Pacing::PaceFrame(2,3);
    assert(Pacing::g_targetQpc == expired + Pacing::g_intervalQpc);
    Pacing::sourcePeriodNs.store(0);
    Pacing::resetEpoch.fetch_add(1);
    Pacing::EnterContext(ctx.data());
    assert(Pacing::g_nextDeadlineNs==0 && Pacing::g_lastTsIndex==0);
    timing[1]=20000000;
    Pacing::TsDetour(nullptr,&out,nullptr,timing,2,4);
    assert(out==108000000); // first observed callback can be a later slot
    Pacing::TsDetour(nullptr,&out,nullptr,timing,3,3);
    assert(out==100000000); // invalid slot must retain native output
    Pacing::g_enabled = false;
}
static void Runtime(const wchar_t* path) {
    HMODULE module=LoadLibraryW(path);
    assert(module && KnownFile(module));
    const auto* entry=reinterpret_cast<const void*>(GetProcAddress(module,"xefgSwapChainD3D12CreateContext"));
    ImageBackend backend{reinterpret_cast<uint8_t*>(module),0x015ED000};
    for(uint32_t multiplier:{3u,4u,3u,4u}) {
        Lease lease, duplicate;
        assert(lease.Acquire(true,multiplier,entry));
        assert(!duplicate.Acquire(false,2,entry));
        assert(lease.Release(true));
        auto original=MakePatches(multiplier-1);
        for(auto& p:original) assert(backend.Preflight(p));
        assert(duplicate.Acquire(false,2,entry));
        assert(duplicate.ObservesOutput() && !duplicate.Patched() && !Pacing::g_enabled);
        for(size_t i=0;i<original.size();++i)if(i!=5)assert(backend.Preflight(original[i]));
        assert(duplicate.Release(true));
        for(auto& p:original)assert(backend.Preflight(p));
    }
    Lease unknown;
    assert(!unknown.Acquire(true,4,reinterpret_cast<const void*>(&Runtime)));
    assert(!unknown.Acquire(true,5,entry));
    assert(unknown.Acquire(false,2,reinterpret_cast<const void*>(&Runtime)));
    assert(!unknown.ObservesOutput() && !unknown.Patched());
    assert(unknown.Release(true));
    Lease uncertain;
    assert(uncertain.Acquire(false,2,entry));
    assert(!uncertain.Release(false));
    assert(!unknown.Acquire(false,2,entry));
    FreeLibrary(module);
}
int wmain(int argc,wchar_t** argv) {
    Migration(); Transactions(); Timing(); Deadlines();
    if(argc>1) Runtime(argv[1]);
    std::cout<<"XeSSFG migration, rollback faults, timing, deadlines and requested runtime checks passed\n";
}
