// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S1-F90): the optional visual effects ported from Lantern Engine, all off
// by default. Each switch is read once, at first use (the launcher passes them at game start, as
// for the engine's other BB_* switches). The menu (bbport_settings.h) is not involved: these are
// unmeasured on phones, so they stay environment switches until a device run says otherwise.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace Vulkan::VisualEffects {

struct Switches {
    /// BB_FX_GTAO=1 (S1-F83): GTAO in place of the game's SSAO shader, at the game's own
    /// (half-resolution) AO size. Needs BB_NATIVE_SHADERS=1 (dword uniform buffers): the
    /// replacement is written against that layout and declines otherwise, with a log line.
    bool gtao = false;
    /// BB_FX_GTAO_STRENGTH (0..1, default 1): blends GTAO toward no occlusion.
    float gtao_strength = 1.0f;
    /// BB_FX_MOTION_BLUR_HQ=1 (S1-F91): the game's motion blur with up to 8 adaptive samples per side
    /// (Lantern: 16) in place of its 2. Same BB_NATIVE_SHADERS=1 requirement as GTAO.
    bool motion_blur_hq = false;
};

inline const Switches& Get() {
    static const Switches switches = [] {
        const auto on = [](const char* name) {
            const char* value = std::getenv(name);
            return value && value[0] == '1';
        };
        Switches s;
        s.gtao = on("BB_FX_GTAO");
        if (const char* value = std::getenv("BB_FX_GTAO_STRENGTH")) {
            const float k = std::strtof(value, nullptr);
            s.gtao_strength = std::isfinite(k) ? std::clamp(k, 0.0f, 1.0f) : 1.0f;
        }
        s.motion_blur_hq = on("BB_FX_MOTION_BLUR_HQ");
        return s;
    }();
    return switches;
}

/// Whether any effect that needs the rasterizer's per-draw hooks is on (read once). When false the
/// hooks cost one predictable branch on a member bool per draw.
inline bool AnyDrawHooks() {
    const auto& s = Get();
    return s.gtao;
}

} // namespace Vulkan::VisualEffects
