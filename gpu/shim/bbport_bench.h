// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the in-game benchmark (BB_BENCH_CAM, BB_BENCH_INPUT, BB_BENCH_STOPS; docs in analysis/progress/bench.md). A scripted camera
// flythrough (the debug camera driven from a recorded path, by time) and a scripted controller sequence (injected at
// the pad layer), with a per-lap summary of the frame times, and a stops route (the hunter warped to the same places, a measuring window at each,
// the camera turning around it). Everything is off unless BB_BENCH_CAM, BB_BENCH_INPUT or BB_BENCH_STOPS is set: no hook is installed and the pad and flip calls return at once.
#pragma once

#include <cstddef>
#include <cstdint>

namespace BbBench {
/// At load, with the other hook installers (bbgpu_patch_image): reads the switches and, when the benchmark is on, hooks
/// the camera director's update (hook slot at 0x15715f0, a site of the BBSC catalog).
void PatchImage(unsigned char* image, std::uint64_t size);
/// The video-out thread, at every flip: the frame times of the open measuring window. A no-op when the benchmark is off.
void OnFlip();
/// The measuring window the last flip belonged to (frame log column bench_win): 0 none/paused, 1.. camera lap N, 9 input, 11.. stop N (10 + N).
int WindowId();
enum HudStyle { HudArmed = 0, HudRec = 1, HudToast = 2, HudPlay = 3 };
/// The overlay, every present: the benchmark's indicator line (UTF-8) and its style. False (nothing written) when the
/// benchmark is off or has nothing to say; then the cost is one relaxed atomic load.
bool HudLine(char* out, std::size_t size, int* style);
} // namespace BbBench
