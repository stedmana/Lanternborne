// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: see bbport_vblank_lock.h. The learning loop is Lantern Engine's WatchVblanks
// (gpu/shim/lantern_pacing.cpp) without the D3DKMT wait: the times come from the app.
#include "bbport_vblank_lock.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "lantern_vblank_watch.h"

namespace BbVblankLock {

namespace {
std::atomic<std::int64_t> last_ns{0}, period_ns{0}, fed_ns{0};
std::atomic<bool> steady{false};

std::int64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

bool Enabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_VBLANK_PACING");
        return env && (env[0] == '1' || env[0] == 'y' || env[0] == 'Y' || env[0] == 't' || env[0] == 'T');
    }();
    return on;
}

void Feed(std::int64_t vsync_ns) {
    static LanternVblankWatch::Learner learner;
    static std::int64_t previous = 0;
    static int reports = 0;
    static bool announced = false;
    if (!Enabled() || vsync_ns <= 0) {
        return;
    }
    fed_ns.store(NowNs(), std::memory_order_relaxed);
    if (vsync_ns <= previous) {
        return; // the same refresh again, or out of order: not a new vblank
    }
    if (previous != 0 && vsync_ns - previous > 1'000'000'000) {
        // A second or more without vsyncs (the app paused, no frames shown): learn again from here rather
        // than count it as a refresh that varies.
        learner.Restart(0);
        steady.store(false, std::memory_order_relaxed);
    }
    previous = vsync_ns;
    auto event = learner.Wake(double(vsync_ns));
    if (event != LanternVblankWatch::Event::None && reports < 8) {
        ++reports;
        if (event == LanternVblankWatch::Event::Varies) {
            std::printf("VideoOut: the display's refresh varies (a mode change or a variable refresh): "
                        "flips are not locked to its vblanks\n");
        } else {
            std::printf("VideoOut: the display's refresh is steady again (%.3f Hz)\n", 1e9 / learner.period);
        }
        std::fflush(stdout);
    }
    if (!learner.measured) {
        return;
    }
    period_ns.store(std::int64_t(learner.period), std::memory_order_relaxed);
    last_ns.store(std::int64_t(learner.predicted), std::memory_order_relaxed);
    steady.store(learner.published, std::memory_order_relaxed);
    if (learner.published && !announced) {
        announced = true;
        std::printf("VideoOut: the display's vblanks are followed (%.3f Hz, from the app's vsync times)\n",
                    1e9 / learner.period);
        std::fflush(stdout);
    }
}

std::optional<Time> Current() {
    if (!steady.load(std::memory_order_relaxed)) {
        return std::nullopt;
    }
    const std::int64_t fed = fed_ns.load(std::memory_order_relaxed);
    if (fed == 0 || NowNs() - fed > 1'000'000'000) {
        return std::nullopt; // the app stopped sending (no frames shown): the phase may be stale
    }
    const Time time{last_ns.load(std::memory_order_relaxed), period_ns.load(std::memory_order_relaxed)};
    if (time.period_ns <= 0) {
        return std::nullopt;
    }
    return time;
}

} // namespace BbVblankLock
