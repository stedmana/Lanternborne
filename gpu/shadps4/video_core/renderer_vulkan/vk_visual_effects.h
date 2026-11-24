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
    /// BB_FX_CONTACT_SHADOWS=1 (S1-F87): short screen-space rays toward the sun darken the game's
    /// sun shadow mask where the shadow map is too coarse (feet, props). A compute pass on the
    /// mask after the game's blur; declines with a log line when the draw does not look as expected.
    bool contact_shadows = false;
    /// BB_FX_PCSS=1 (S1-F87): the sun shadow mask refiltered from the shadow map with a
    /// blocker-distance penumbra (Lantern: 32 blocker / 12-32 filter taps; here 16 / 8-16).
    bool pcss = false;
    /// BB_FX_SSGI=1 (S1-F89): screen-space indirect light, gathered at half the scene size and
    /// composited into the scene color when the transparents start. Needs the camera tracking
    /// (not BB_UPSCALER=none) and an upscaler pass in use (the scene-color hook lives there).
    bool ssgi = false;
    /// BB_FX_SSGI_STRENGTH (0..12, default 6 as Lantern's graphics_gi_strength).
    float ssgi_strength = 6.0f;
    /// BB_FX_SUN_SHAFTS=1 (S1-F88, sun part): volumetric sunlight ray-marched from the sun shadow
    /// map at half resolution, added into the scene before the HDR post pass. Lamp fog is not
    /// ported.
    bool sun_shafts = false;
    /// BB_FX_SUN_SHAFTS_INTENSITY (0..3, default 1, Lantern's graphics_volumetric_intensity).
    float sun_shafts_intensity = 1.0f;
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
        s.contact_shadows = on("BB_FX_CONTACT_SHADOWS");
        s.pcss = on("BB_FX_PCSS");
        s.ssgi = on("BB_FX_SSGI");
        if (const char* value = std::getenv("BB_FX_SSGI_STRENGTH")) {
            const float k = std::strtof(value, nullptr);
            s.ssgi_strength = std::isfinite(k) ? std::clamp(k, 0.0f, 12.0f) : 6.0f;
        }
        s.sun_shafts = on("BB_FX_SUN_SHAFTS");
        if (const char* value = std::getenv("BB_FX_SUN_SHAFTS_INTENSITY")) {
            const float k = std::strtof(value, nullptr);
            s.sun_shafts_intensity = std::isfinite(k) ? std::clamp(k, 0.0f, 3.0f) : 1.0f;
        }
        return s;
    }();
    return switches;
}

/// S1-F87: either part of the sun shadow refinement is on.
inline bool SunShadowPass() {
    const auto& s = Get();
    return s.contact_shadows || s.pcss;
}

/// Whether any effect that needs the rasterizer's per-draw hooks is on (read once). When false the
/// hooks cost one predictable branch on a member bool per draw.
inline bool AnyDrawHooks() {
    const auto& s = Get();
    return s.gtao || SunShadowPass() || s.ssgi || s.sun_shafts;
}

} // namespace Vulkan::VisualEffects
