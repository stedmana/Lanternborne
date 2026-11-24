// SPDX-License-Identifier: GPL-2.0-or-later
// Precise pacing from Lantern Engine (gpu/shim/lantern_pacing.h): a flip cadence that neither drifts nor
// saws, and a sleep-then-spin wait whose spin margin is learned from the sleeps' own overshoot.
//
// bbport (Android, AArch64): the Windows parts (D3DKMT vblank watch, waitable timers) are left out; the
// sleep is nanosleep, the spin is BbCpu::Pause (YIELD), and the spin is capped at MaxSpin (200 us by
// default): a spinning core on a phone is battery and heat. BB_PRECISE_PACING=0 turns it off (the
// present thread then uses its previous sleep_until slots).
#pragma once

#include <chrono>
#include <cstdint>

namespace LanternPacing {
using Clock = std::chrono::steady_clock;

/// The longest spin a wait ends with (Android: 200 us).
inline constexpr std::chrono::nanoseconds MaxSpin = std::chrono::microseconds(200);

/// BB_PRECISE_PACING (default on: 1/y/t on, 0/n/f off).
bool Enabled();

/// Sleeps `duration` (nanosleep); false when the sleep was cut short.
bool Sleep(std::chrono::nanoseconds duration);

/// Waits until `deadline`. `exact`: sleeps to the deadline minus a learned margin (the p90 of the last
/// 32 sleep overshoots + 50 us, within 100 us .. max_spin) and spins the rest; else sleeps only.
void WaitUntil(Clock::time_point deadline, bool exact, std::chrono::nanoseconds max_spin = MaxSpin);

/// Flip slots one period apart. A flip taken on time moves the slot by exactly one period (no drift);
/// one more than a quarter period late starts the slots again from it (no "late then early" saw).
class Cadence {
public:
    explicit Cadence(std::chrono::nanoseconds period, Clock::time_point start = Clock::now())
        : period{period}, slot{start} {}

    void SetPeriod(std::chrono::nanoseconds new_period) {
        period = new_period;
    }
    [[nodiscard]] std::chrono::nanoseconds Period() const {
        return period;
    }
    [[nodiscard]] Clock::time_point Slot() const {
        return slot;
    }
    [[nodiscard]] bool Ready(Clock::time_point now) const {
        return now + period / 16 >= slot;
    }
    void Taken(Clock::time_point now) {
        slot = now - slot > period / 4 ? now + period : slot + period;
    }
    void Tick(Clock::time_point now) {
        slot = now - slot > period ? now + period : slot + period;
    }
    void Align(Clock::time_point vblank, std::chrono::nanoseconds refresh, std::chrono::nanoseconds offset) {
        const std::int64_t r = refresh.count();
        const auto target = vblank + offset;
        const std::int64_t ahead = (slot - target).count();
        const std::int64_t k = ahead >= 0 ? (ahead + r / 2) / r : -((-ahead + r / 2) / r);
        slot = target + refresh * k;
    }

private:
    std::chrono::nanoseconds period;
    Clock::time_point slot;
};
} // namespace LanternPacing
