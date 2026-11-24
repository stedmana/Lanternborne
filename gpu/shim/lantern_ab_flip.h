// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's A/B switch flip (S4-29), adapted. With BB_AB_FLIP=N (seconds; 0 or
// unset: off) and the bottleneck meter on (BB_FRAME_STATS=1), the registered switches flip between
// their value as set (A) and their flipped value (B) every N seconds, at a meter window's end, and
// keep alternating (A, B, A, B...) so slow thermal drift weighs on both sides alike (Lantern flips
// once). The meter adds a "Limit A/B" line with each side's averages. Only switches read live can
// take part; they register with the atomic they are read from. BB_AB_SWITCH=a,b limits the flip to
// the named ones. Registered now: adpf_hints (ADPF work reports on/off) and adpf_power_efficient
// (the cap-bound power-efficiency preference on/off).
#pragma once

#include <atomic>
#include <cstdint>

namespace Lantern::AbFlip {

enum class Half : std::uint8_t { None, Before, After }; ///< Before: A (as set), After: B (flipped)
enum class Registered : std::uint8_t { Added, Off, Full };

/// `value` holds the switch as set; B stores `flipped` into it.
[[nodiscard]] Registered Register(const char* name, std::atomic<int>* value, int flipped);

/// The side the switches are on now (None when off or nothing is registered).
[[nodiscard]] Half Current() noexcept;

/// The meter, at a window's end (`now_ns`: steady clock): flips when the period is over. True
/// when it flipped (the next window is the first on the new side).
bool Advance(std::uint64_t now_ns);

/// The registered switches (for the A/B line), and a side's name.
[[nodiscard]] const char* Switches() noexcept;
[[nodiscard]] const char* SideName(Half half) noexcept;

} // namespace Lantern::AbFlip
