// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the A/B switch flip (lantern_ab_flip.h), from Lantern Engine's lantern_ab_flip.
#include "lantern_ab_flip.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "lantern_meter.h"

namespace Lantern::AbFlip {
namespace {

constexpr std::size_t kMaxSwitches = 8;

struct Entry {
    const char* name = "";
    std::atomic<int>* value = nullptr;
    int as_set = 0;
    int flipped = 0;
};

struct Registry {
    std::mutex mutex;
    std::array<Entry, kMaxSwitches> entries{};
    std::size_t used = 0;
    std::uint64_t since_ns = 0; ///< the current side began
    std::uint32_t flips = 0;
    char names[256] = {};
    std::atomic<Half> half{Half::None};
};
Registry g_registry;

long FlipAfterS() {
    static const long seconds = [] {
        const char* env = std::getenv("BB_AB_FLIP");
        return env ? std::atol(env) : 0L;
    }();
    return seconds;
}

} // namespace

Registered Register(const char* name, std::atomic<int>* value, int flipped) {
    if (FlipAfterS() <= 0 || !value) {
        return Registered::Off;
    }
    // BB_AB_SWITCH=a,b: only these take part (unset: every registered switch).
    if (const char* only = std::getenv("BB_AB_SWITCH"); only && only[0] && name) {
        const std::size_t length = std::strlen(name);
        bool listed = false;
        for (const char* at = std::strstr(only, name); at && !listed; at = std::strstr(at + 1, name)) {
            listed = (at == only || at[-1] == ',') && (at[length] == 0 || at[length] == ',');
        }
        if (!listed) {
            return Registered::Off;
        }
    }
    if (!Meter::On()) {
        static std::once_flag told;
        std::call_once(told, [] {
            std::printf("A/B flip: BB_AB_FLIP is set but the bottleneck meter is off "
                        "(BB_FRAME_STATS=1 needed), so nothing flips\n");
        });
        return Registered::Off;
    }
    std::scoped_lock lock(g_registry.mutex);
    if (g_registry.used == kMaxSwitches) {
        return Registered::Full;
    }
    Entry& e = g_registry.entries[g_registry.used++];
    e = {name ? name : "?", value, value->load(std::memory_order_acquire), flipped};
    const std::size_t at = std::strlen(g_registry.names);
    std::snprintf(g_registry.names + at, sizeof(g_registry.names) - at, "%s%s=%d/%d",
                  at ? " " : "", e.name, e.as_set, e.flipped);
    g_registry.half.store(Half::Before, std::memory_order_release);
    std::printf("A/B flip: %s takes part (A %d, B %d; sides alternate every %ld s)\n", e.name,
                e.as_set, e.flipped, FlipAfterS());
    return Registered::Added;
}

Half Current() noexcept {
    return g_registry.half.load(std::memory_order_acquire);
}

bool Advance(std::uint64_t now_ns) {
    std::scoped_lock lock(g_registry.mutex);
    if (!g_registry.used) {
        return false;
    }
    if (!g_registry.since_ns) {
        g_registry.since_ns = now_ns;
        return false;
    }
    if (now_ns - g_registry.since_ns < std::uint64_t(FlipAfterS()) * 1'000'000'000ull) {
        return false;
    }
    g_registry.since_ns = now_ns;
    ++g_registry.flips;
    const Half next = Current() == Half::After ? Half::Before : Half::After;
    for (std::size_t i = 0; i < g_registry.used; ++i) {
        const Entry& e = g_registry.entries[i];
        e.value->store(next == Half::After ? e.flipped : e.as_set, std::memory_order_release);
    }
    g_registry.half.store(next, std::memory_order_release);
    std::printf("A/B flip %u: side %s (%s)\n", g_registry.flips, SideName(next), g_registry.names);
    return true;
}

const char* Switches() noexcept {
    return g_registry.names;
}

const char* SideName(Half half) noexcept {
    switch (half) {
    case Half::Before:
        return "A (as set)";
    case Half::After:
        return "B (flipped)";
    case Half::None:
        break;
    }
    return "";
}

} // namespace Lantern::AbFlip
