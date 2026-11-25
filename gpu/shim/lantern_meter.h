// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's bottleneck meter (S4-26), adapted. Every frame-stats window (5 s,
// BB_FRAME_STATS=1; BB_METER=0 turns it off) it prints a "Limit:" line naming the stage that holds
// the frame rate back, from the inputs the Android port has:
//   GPU      the graphics queue's busy time (timestamp queries around each submission, vk_gpu_busy)
//   stage B  the draw recording thread's busy share (DrawPipe::busy_cycles)
//   stage A  the GPU command thread (shadPS4:GpuComm): CPU, idle and blocked time (BbStats)
//   main     the game's main thread: running + run-queue time (/proc/self/task/<tid>/schedstat)
//   cap      the frame limit holding a ready frame back (present thread slot waits, frame-start
//            pacing waits) while the rate sits at the limit
// Lantern's GX worker / engine-hook inputs are not ported. The verdict of the last window is
// readable with Verdict() (ADPF prefers power efficiency while it is Capped).
#pragma once

#include <atomic>
#include <cstdint>

namespace Lantern::Meter {
using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum class Stage : std::uint8_t {
    Unknown,  ///< no window yet, or the meter is off
    NoFrames, ///< no flip in the window
    Stall,    ///< frames of 100 ms and more take a quarter of the window
    Capped,   ///< the frame limit
    Present,  ///< the frame preparation waits for an earlier frame on the GPU
    Gpu,      ///< the GPU is busy all the time
    StageB,   ///< the draw recording thread
    StageA,   ///< the GPU command thread
    Main,     ///< the game's main thread
    Mixed,    ///< nothing alone
};

[[nodiscard]] const char* Name(Stage stage) noexcept;

/// BB_FRAME_STATS=1 and not BB_METER=0.
[[nodiscard]] bool On() noexcept;

/// The verdict of the last window (Unknown before the first one or when the meter is off).
[[nodiscard]] Stage Verdict() noexcept;

// ---- inputs ----
/// GPU busy time so far (ns, the union of the submissions' GPU spans), from vk_gpu_busy.
void PublishGpuBusy(u64 total_ns) noexcept;
/// vk_gpu_busy's collector, run before each report (fresh GPU spans).
void SetGpuCollect(void (*collect)()) noexcept;
/// A ready frame or the game's next frame start held back by the frame limit for `ns`.
void NoteCapWait(u64 ns) noexcept;
/// The frame limit in force (present thread: cap to refresh, frame generation cap), 0 = none.
void SetFlipCap(u32 fps) noexcept;
[[nodiscard]] u32 FlipCap() noexcept;
/// The game's main thread (BbAdpf::RegisterMainThread).
void SetMainTid(int tid) noexcept;
/// Stage B's busy counter (BbCpu::Cycles units).
void WatchPipe(const std::atomic<u64>* stage_b_busy_cycles) noexcept;

// ---- the frame-stats block (videoout driver) ----
/// Every flip.
void OnFlip() noexcept;
/// At the end of a frame-stats window, before its counters are reset: prints the Limit line.
void Report(double window_s, u64 frames) noexcept;
/// The GPU busy time so far (ns), after collecting the latest spans: false when the meter or the spans are off. The flip
/// thread only (the collector is the one Report runs); the benchmark (bbport_bench.cpp) reads it at its window edges.
bool GpuBusyTotal(u64& ns) noexcept;

} // namespace Lantern::Meter
