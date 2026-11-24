// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine F64's frame generation overload guard (vk_frame_generation.cpp,
// FrameGenerator::OnRealPresented), for Android's in-upscaler FSR 3.1 frame generation
// (BB_FRAME_GEN=1). The present thread (VideoOutDriver::Flip) shows the generated frame, waits
// half the game's frame interval and shows the real one; both presents should fit in the game's
// interval. When they steadily do not (the average cycle over 1.15x the interval for 30 flips; one
// slow flip weighs at most 2x, so hitches alone do not trip it), frame generation pauses for 3 s:
// TemporalUpscaler neither captures its inputs nor records the generated frame, and starts over
// with a reset afterwards. Off by default: BB_FRAME_GEN_OVERLOAD_GUARD=1. Lossless Scaling frame
// generation (vk_lsfg) and Bloodframe are separate and unaffected.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace FrameGenOverload {

using Clock = std::chrono::steady_clock;

inline bool Enabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_FRAME_GEN_OVERLOAD_GUARD");
        return env && env[0] == '1';
    }();
    return on;
}

namespace Detail {
inline std::atomic<std::int64_t> paused_until_ns{0};
inline std::int64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
        .count();
}
} // namespace Detail

/// Frame generation is paused now (any thread).
inline bool Paused() {
    const std::int64_t until = Detail::paused_until_ns.load(std::memory_order_relaxed);
    return until != 0 && Detail::NowNs() < until;
}

/// The present thread, after a flip that showed a generated frame: `cycle_ms` from the generated
/// frame's present to the end of the real one's, `interval_ms` the game's smoothed flip interval.
inline void NoteCycle(double cycle_ms, double interval_ms) {
    if (!Enabled() || interval_ms <= 0.0) {
        return;
    }
    static double load_avg = 0.0;
    static int over_frames = 0;
    load_avg = load_avg * 0.9 + std::min(cycle_ms / interval_ms, 2.0) * 0.1;
    over_frames = load_avg > 1.15 ? over_frames + 1 : 0;
    if (over_frames >= 30) {
        Detail::paused_until_ns.store(
            Detail::NowNs() + std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::seconds(3))
                                  .count(),
            std::memory_order_relaxed);
        std::printf("Frame generation: paused for 3 s: presenting both frames took %.1f ms of the "
                    "game's %.1f ms frame interval\n",
                    cycle_ms, interval_ms);
        std::fflush(stdout);
        load_avg = 0.0;
        over_frames = 0;
    }
}

} // namespace FrameGenOverload
