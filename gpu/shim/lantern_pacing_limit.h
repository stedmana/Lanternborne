// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the frame limit the present thread holds, from Lantern Engine's video out
// (gpu/shim/lantern_video_out.cpp: LimitFromSettings, LimitWithFrameGeneration).
//
// Android has no window system to ask for the display's refresh: the app passes it at start
// (MainActivity.addDisplayRefresh): BB_DISPLAY_HZ, the fastest mode at the display's size.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace LanternPacingLimit {

/// BB_DISPLAY_HZ (the app), 0 when unknown or implausible.
inline double DisplayHz() {
    static const double hz = [] {
        const char* env = std::getenv("BB_DISPLAY_HZ");
        const double v = env && *env ? std::strtod(env, nullptr) : 0.0;
        return v >= 20.0 && v <= 1000.0 ? v : 0.0;
    }();
    return hz;
}

/// The display's refresh in whole Hz (119.88 -> 120), 0 when unknown.
inline std::uint32_t DisplayRefreshHz() {
    return std::uint32_t(std::lround(DisplayHz()));
}

/// BB_CAP_TO_REFRESH (default on; 0 keeps the limit above the display's refresh).
inline bool CapToRefresh() {
    static const bool on = [] {
        const char* env = std::getenv("BB_CAP_TO_REFRESH");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// The frame limit with the display's refresh as its ceiling: no limit, or one above the refresh,
/// becomes the refresh (every frame over it is rendered and never shown on a phone: pure heat).
/// Android has no immediate (tearing) present mode, so this applies in either of the app's modes;
/// as in Lantern only with the uncapped vblank (flips at once: BB_VBLANK_HZ=480, the frame hooks),
/// not with the game's own vblank-timed flips.
inline std::uint32_t LimitFromSettings(std::uint32_t limit, bool uncapped_vblank) {
    const std::uint32_t refresh = DisplayRefreshHz();
    if (!uncapped_vblank || !CapToRefresh() || refresh < 30 || (limit != 0 && limit <= refresh)) {
        return limit;
    }
    std::printf("VideoOut: frame limit %u FPS lowered to the display's %u Hz (BB_CAP_TO_REFRESH=0 keeps it)\n",
                limit, refresh);
    return refresh;
}

} // namespace LanternPacingLimit
