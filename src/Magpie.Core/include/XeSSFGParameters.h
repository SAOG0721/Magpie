#pragma once
#include "../MotionVectorRequest.h"
#include <cmath>
#include <string>
#include <string_view>

namespace Magpie {
inline constexpr std::wstring_view XESS_FG_EFFECT = L"XeSSFG\\XeSS_FrameGeneration";

// Shared by startup and import. Run before historical optical-flow migrations.
template<class ModeRange>
bool MigrateXeSSFGEffects(ModeRange& modes) {
    bool changed = false;
    for (auto& mode : modes) {
        bool found = false;
        for (auto it = mode.effects.begin(); it != mode.effects.end();) {
            auto& effect = *it;
            const bool legacyX2 = effect.name == L"XeSSFG\\XeSS_FrameGeneration_x2_ZeroMV";
            const bool legacyMfg = effect.name == L"XeSSFG\\XeSS_MultiFrameGeneration_ZeroMV";
            const bool legacy = legacyX2 || legacyMfg;
            if (!legacy && effect.name != XESS_FG_EFFECT) { ++it; continue; }
            if (found) { it = mode.effects.erase(it); changed = true; continue; }
            found = true;
            if (legacy) {
                effect.name = XESS_FG_EFFECT;
                effect.parameters[L"multiplier"] = 2.0f;
                changed = true;
            }
            const auto normalize = [&](const wchar_t* key, float lo, float hi, float fallback) {
                auto [param, inserted] = effect.parameters.try_emplace(key, fallback);
                changed |= inserted;
                const float v = param->second;
                if (!std::isfinite(v) || v < lo || v > hi || std::floor(v) != v) {
                    param->second = fallback;
                    changed = true;
                }
            };
            // Missing or invalid optical flow defaults to None (0).
            // Legacy MFG never allowed NVOF (2); reject 2 -> 0 rather than clamping to Laminar.
            {
                auto [param, inserted] = effect.parameters.try_emplace(L"opticalFlowMethod", 0.0f);
                changed |= inserted;
                const float v = param->second;
                const bool validMethod = std::isfinite(v) && v >= 0.0f && v <= 4.0f &&
                    std::floor(v) == v && (!legacyMfg || v != 2.0f);
                if (!validMethod) {
                    param->second = 0.0f;
                    changed = true;
                }
            }
            normalize(L"amdOpticalFlowMode", 0, AMD_OPTICAL_FLOW_MAX_QUALITY, 1);
            normalize(L"nvidiaOpticalFlowQuality", 1, NVIDIA_OPTICAL_FLOW_MAX_QUALITY, 2);
            normalize(L"laminarOpticalFlowQuality", 0, LAMINAR_OPTICAL_FLOW_MAX_QUALITY,
                float(static_cast<uint8_t>(LAMINAR_OPTICAL_FLOW_DEFAULT_QUALITY)));
            normalize(L"multiplier", 2, 4, 2);
            ++it;
        }
    }
    return changed;
}
}
