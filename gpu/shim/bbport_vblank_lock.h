// SPDX-License-Identifier: GPL-2.0-or-later
// bbport (Lantern Engine S4-3, vblank phase lock): the display's vsync times reach the game from the app
// (bb_present VSYNC messages, Choreographer; tools/android/present/bb_present_proto.h) instead of Lantern's
// D3DKMT vblank wait. Lantern's Learner (lantern_vblank_watch.h) fits the refresh period and phase, rejects
// outliers and notices a refresh that varies; the present thread (videoout/driver.cpp) then makes a frame
// limit that is a whole share of the refresh exactly k refreshes long and aligns its flip slots to the
// vblanks (Lantern's lock_to_display). BB_VBLANK_PACING=1 turns it on; off by default (not measured on a
// phone yet). Android only: elsewhere nothing feeds it and Current() is always empty.
#pragma once

#include <cstdint>
#include <optional>

namespace BbVblankLock {

/// BB_VBLANK_PACING=1 (read once). Off by default.
bool Enabled();

/// One vsync time (CLOCK_MONOTONIC = steady_clock, ns), in order. Called by one thread only (the
/// swapchain's, which reads the app's messages).
void Feed(std::int64_t vsync_ns);

struct Time {
    std::int64_t last_ns;   ///< a recent vblank (steady_clock, ns), predicted by the fit
    std::int64_t period_ns; ///< the fitted refresh period
};

/// The fitted vblanks when the fit is steady, the refresh does not vary and a vsync came within the last
/// second; else empty (the flips keep their own clock). Any thread.
std::optional<Time> Current();

} // namespace BbVblankLock
