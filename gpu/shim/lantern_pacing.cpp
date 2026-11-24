// SPDX-License-Identifier: GPL-2.0-or-later
// Precise pacing from Lantern Engine (gpu/shim/lantern_pacing.cpp), see lantern_pacing.h.
#include "lantern_pacing.h"
#include "bbport_cpu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <thread>
#include <time.h>

namespace LanternPacing {
namespace {
using namespace std::chrono_literals;

/// The last 32 sleeps' overshoot (us): the spin margin is their p90 + 50 us.
struct Lateness {
    static constexpr std::size_t Size = 32;
    std::array<std::atomic<std::uint32_t>, Size> us{};
    std::atomic<std::uint32_t> next{0};

    Lateness() {
        for (auto& v : us) {
            v.store(300, std::memory_order_relaxed);
        }
    }
    void Add(std::chrono::nanoseconds late) {
        const auto value = std::clamp<std::int64_t>(late.count() / 1000, 0, 4000);
        us[next.fetch_add(1, std::memory_order_relaxed) % Size].store(static_cast<std::uint32_t>(value),
                                                                     std::memory_order_relaxed);
    }
    std::chrono::nanoseconds Margin() const {
        std::array<std::uint32_t, Size> copy;
        for (std::size_t i = 0; i < Size; ++i) {
            copy[i] = us[i].load(std::memory_order_relaxed);
        }
        constexpr std::size_t P90 = Size * 9 / 10;
        std::nth_element(copy.begin(), copy.begin() + P90, copy.end());
        return std::chrono::microseconds(copy[P90] + 50);
    }
};
Lateness lateness;
} // namespace

bool Enabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_PRECISE_PACING");
        if (env && env[0]) {
            return !(env[0] == '0' || env[0] == 'n' || env[0] == 'N' || env[0] == 'f' || env[0] == 'F');
        }
        return true;
    }();
    return on;
}

bool Sleep(std::chrono::nanoseconds duration) {
    if (duration <= 0ns) {
        std::this_thread::yield();
        return true;
    }
    timespec ts{static_cast<time_t>(duration.count() / 1'000'000'000),
                static_cast<long>(duration.count() % 1'000'000'000)};
    return nanosleep(&ts, nullptr) == 0;
}

void WaitUntil(Clock::time_point deadline, bool exact, std::chrono::nanoseconds max_spin) {
    max_spin = std::clamp<std::chrono::nanoseconds>(max_spin, 0ns, MaxSpin);
    const auto margin =
        exact ? std::clamp<std::chrono::nanoseconds>(lateness.Margin(), std::min<std::chrono::nanoseconds>(100us, max_spin),
                                                     max_spin)
              : 0ns;
    // bbport: a sleep cut short (a signal) sleeps again instead of spinning the rest: the spin stays
    // within `margin` (<= MaxSpin).
    for (auto now = Clock::now(); deadline - now > margin; now = Clock::now()) {
        const auto sleep = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now - margin);
        if (Sleep(sleep) && exact) {
            lateness.Add(Clock::now() - now - sleep);
        }
    }
    if (!exact) {
        return;
    }
    while (Clock::now() < deadline) {
        BbCpu::Pause();
    }
}
} // namespace LanternPacing
