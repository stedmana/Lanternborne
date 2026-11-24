// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the frame limit the present thread holds, from Lantern Engine's video out
// (gpu/shim/lantern_video_out.cpp: LimitFromSettings, LimitWithFrameGeneration).
//
// Android has no window system to ask for the display's refresh: the app passes it at start
// (MainActivity.addDisplayRefresh): BB_DISPLAY_HZ, the fastest mode at the display's size.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "lantern_frame_gen_cap.h"
#include "lantern_frame_gen_pacing.h"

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

// ---- Frame generation (Lossless Scaling / MAKO-FG, FSR 3.1): the game at the refresh / the multiplier ----

/// BB_FRAME_GEN_CAP (default on; 0: frame generation does not lower the frame limit).
inline bool FrameGenCap() {
    static const bool on = [] {
        const char* env = std::getenv("BB_FRAME_GEN_CAP");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// FSR 3.1 frame generation (BB_FRAME_GEN=1, set at start): one generated frame per game frame.
inline bool Fsr3FrameGen() {
    static const bool on = [] {
        const char* env = std::getenv("BB_FRAME_GEN");
        return env && env[0] == '1';
    }();
    return on;
}

/// The display's refreshes at its size (BB_DISPLAY_MODES_HZ, "60.00,90.00,120.00", from the app).
/// Read once.
struct DisplayModes {
    static constexpr std::size_t Max = 16;
    double hz[Max] = {};
    std::size_t count = 0;
};
inline const DisplayModes& DisplayModesHz() {
    static const DisplayModes modes = [] {
        DisplayModes m;
        const char* env = std::getenv("BB_DISPLAY_MODES_HZ");
        for (const char* at = env; at && *at && m.count < DisplayModes::Max;) {
            char* end = nullptr;
            const double hz = std::strtod(at, &end);
            if (end == at) {
                break;
            }
            if (hz >= 20.0 && hz <= 1000.0) {
                m.hz[m.count++] = hz;
            }
            at = *end == ',' ? end + 1 : end;
        }
        return m;
    }();
    return modes;
}

/// The refresh the app picks for frame generation (MainActivity.pickRefreshRate): `frames` x the
/// FPS limit setting (40, 45 or 60; 30 for any other but 0, which asks for the fastest) when the
/// display has that mode (within 1 Hz), else its fastest (BB_DISPLAY_HZ).
inline std::uint32_t FrameGenRefreshHz(int frames, std::uint32_t settings_limit) {
    const double per_frame = settings_limit == 40 || settings_limit == 45 || settings_limit == 60 ? double(settings_limit)
                             : settings_limit == 0                                               ? 1000.0
                                                                                                 : 30.0;
    const double target = double(frames) * per_frame;
    const DisplayModes& modes = DisplayModesHz();
    for (std::size_t i = 0; i < modes.count; ++i) {
        if (std::fabs(modes.hz[i] - target) < 1.0) {
            return std::uint32_t(std::lround(modes.hz[i]));
        }
    }
    return DisplayRefreshHz();
}

/// The frame limit with frame generation running `asked` frames per game frame (0 or 1: none): Lantern's
/// LimitWithFrameGeneration for a fixed rate (FixedRateLimit): the refresh's share for the multiplier
/// actually delivered, so every generated frame can be shown and they are paced evenly. `game_fps`: the
/// flips a second (the notes). `delivered` is kept between calls. Notes are logged once each.
inline std::uint32_t WithFrameGeneration(std::uint32_t base, int asked, float game_fps, std::uint32_t settings_limit,
                                         int& delivered) {
    if (asked < 2 || !FrameGenCap()) {
        delivered = 0;
        return base;
    }
    // The shown frames a second are not counted here: the multiplier asked for is taken as delivered.
    delivered = LanternFrameGenCap::DeliveredMultiplier(asked, false, game_fps, 0.0f, delivered);
    const std::uint32_t refresh = FrameGenRefreshHz(asked, settings_limit);
    const std::uint32_t limit = LanternFrameGenCap::FixedRateLimit(base, true, delivered, refresh);
    static unsigned logged = 0;
    const unsigned notes = LanternFrameGenPacing::Notes(base, limit, delivered, refresh, game_fps);
    if (const unsigned fresh = notes & ~logged) {
        logged |= fresh;
        if (fresh & LanternFrameGenPacing::NoteHeld) {
            std::printf("Frame generation: the %u FPS frame rate is above the display's %u Hz / x%d: the game runs at "
                        "%u FPS so every generated frame can be shown\n",
                        base, refresh, delivered, limit);
        }
        if (fresh & LanternFrameGenPacing::NoteUneven) {
            std::printf("Frame generation: %u game frames a second x%d do not divide the display's %u Hz evenly: some "
                        "frames stay on screen longer\n",
                        limit, delivered, refresh);
        }
        if (fresh & LanternFrameGenPacing::NoteUnshowable) {
            std::printf("Frame generation: the display's %u Hz cannot show every generated frame (game frame limit "
                        "%u, x%d): some generated frames are never shown\n",
                        refresh, limit, delivered);
        }
        if (fresh & LanternFrameGenPacing::NoteLowReal) {
            std::printf("Frame generation: the game runs at %.0f FPS (limit %u): generated frames from under %u real "
                        "frames a second look and feel worse\n",
                        double(game_fps), limit, LanternFrameGenPacing::kLowRealFps);
        }
        std::fflush(stdout);
    }
    return limit;
}

} // namespace LanternPacingLimit
