// SPDX-License-Identifier: GPL-2.0-or-later
// bbport BB_TIMELINE=<file>: a timeline of the frame's way to the GPU (guest submissions and
// waits, decoding, Vulkan submissions, GPU completion), to see where the GPU waits for work.
// Recording starts BB_TIMELINE_START seconds (default 30) after the first event and stops when
// the buffer is full (~15 s of play) or BB_TIMELINE_SECS (default: none) seconds later; the file is
// then written once: "ns event arg arg2" per line. With it GpuBusy stamps every submission (the
// queue submit time, and the GPU's own begin/end of it in device ns: GpuSpanBegin/GpuSpanEnd).
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

namespace BbTimeline {

enum Event : std::uint32_t {
    GuestSubmit,       ///< arg: queue (0 graphics), arg2: submission number
    GuestSubmitDone,   ///< arg: frame
    GuestWaitBegin,    ///< the guest waits for the previous frame
    GuestWaitEnd,
    DecodeBegin,       ///< arg: queue, arg2: decoded submissions so far
    DecodeEnd,
    PipeTask,          ///< arg: 0 signals flush, 1 frame retired, 2 idle signal, 3 end of frame
    VulkanSubmit,      ///< arg: tick, arg2: 1 on the recording thread
    GpuDone,           ///< arg: tick the GPU has reached
    FrameRetired,      ///< arg: frame
    DecoderIdleBegin,  ///< the GPU command thread has nothing to decode
    DecoderIdleEnd,
    QueueSubmit,       ///< vkQueueSubmit about to be called: arg: tick, arg2: command buffers
    GpuSpanBegin,      ///< the GPU started the submission of `arg` (tick): arg2: device ns
    GpuSpanEnd,        ///< the GPU finished it: arg2: device ns
    FlipSubmit,        ///< the guest's sceVideoOutSubmitFlip: arg: flips pending, arg2: flip arg
    FlipEvent,         ///< the flip done, its event triggered: arg: flip count, arg2: flip arg
    EqueueWaitBegin,   ///< the guest waits on an event queue: arg: 1 FlipEventQueue, else 0
    EqueueWaitEnd,     ///< arg: as above, arg2: events returned
    FlipStatusRead,    ///< sceVideoOutGetFlipStatus: arg: count, arg2: pending
    FlipTaskBegin,     ///< the draw recording thread reached the frame's flip task (every draw before it recorded)
    FlipTaskWaited,    ///< ... its WaitDeferredSignals returned (the recording thread signalled every fence)
    FlipTaskEnd,       ///< ... the GfxFlip interrupt returned
    PresentBegin,      ///< the swap thread starts Presenter::Present of a game frame
    PresentEnd,
    SwapAcquireBegin,  ///< vkAcquireNextImageKHR
    SwapAcquireEnd,
    SwapPresentBegin,  ///< vkQueuePresentKHR
    SwapPresentEnd,
    Flip,              ///< the video-out flip (the frame the benchmark counts): arg: bench window id (0 none)
    TimerSlow,         ///< a BbStats::Timer section over 0.3 ms: arg: which (1 protect, 2 write fault, 3 read fault, 4 resident, 5 refresh, 6 other), arg2: tid << 40 | ns
    LockWait,          ///< a region/page lock wait over 0.3 ms: arg: the caller's address (low 32 bits), arg2: tid << 40 | ns
    // writetrack (BB_PROTECT_TRACE=1, diagnostic; ns = the start of the call, see bbport_protect_trace.h):
    Protect,           ///< one mprotect: arg: site | ctx << 4 | prot << 6 | pages << 9; arg2: page | us << 28 | tid << 48
    Fault,             ///< a write fault (kind 1) or write announcement (kind 2): arg: kind | pages << 4 | us << 16; arg2: page | tid << 48
};

struct Entry {
    std::uint64_t ns;
    std::uint32_t event;
    std::uint32_t arg;
    std::uint64_t arg2;
};

/// Entries (24 bytes each). BB_TIMELINE_CAP=<n> raises it (the memory is calloc'ed: pages are touched only as
/// they fill), e.g. 4000000 for a 3 minute run.
inline std::uint64_t CapacityFromEnv() {
    const char* env = std::getenv("BB_TIMELINE_CAP");
    const long long n = env ? std::atoll(env) : 0;
    return n >= 1000 ? std::uint64_t(n) : 400000ull;
}
inline const std::uint64_t Capacity = CapacityFromEnv();
struct FreeDeleter {
    void operator()(void* p) const { std::free(p); }
};

struct State {
    const char* path = std::getenv("BB_TIMELINE");
    std::int64_t start_ns = [] {
        const char* env = std::getenv("BB_TIMELINE_START");
        return std::int64_t(env ? std::atof(env) * 1e9 : 30e9);
    }();
    std::atomic<std::int64_t> first_ns{0};
    std::atomic<std::uint64_t> next{0};
    std::int64_t secs_ns = [] {
        const char* env = std::getenv("BB_TIMELINE_SECS");
        return std::int64_t(env ? std::atof(env) * 1e9 : 0.0);
    }();
    std::atomic<bool> written{false};
    /// BB_TIMELINE_WINDOWS=all|lap1|input: record only while that benchmark window is open (BbBench), and write
    /// the file when the run ends (synchronously, after the window: no hitch inside it).
    const char* windows = std::getenv("BB_TIMELINE_WINDOWS");
    std::atomic<bool> window_open{false};
    std::unique_ptr<Entry[], FreeDeleter> entries{path ? static_cast<Entry*>(std::calloc(Capacity, sizeof(Entry))) : nullptr};
};

inline State& Get() {
    static State state;
    return state;
}

inline std::int64_t Now() {
    return std::chrono::steady_clock::now().time_since_epoch().count();
}

inline void WriteNow(State& s) {
    if (FILE* f = std::fopen(s.path, "w")) {
        // thread names and the library map, to name the tids and callers of TimerSlow / LockWait
        if (FILE* t = std::fopen("/proc/self/maps", "r")) {
            char line[512];
            while (std::fgets(line, sizeof(line), t)) {
                if (std::strstr(line, "libbbgpu") && std::strstr(line, "r-xp")) {
                    std::fprintf(f, "# map %s", line);
                }
            }
            std::fclose(t);
        }
        for (int tid = 1; tid < 1 << 16; ++tid) {
            char path[64], name[64] = {};
            std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
            if (FILE* c = std::fopen(path, "r")) {
                if (std::fgets(name, sizeof(name), c)) {
                    std::fprintf(f, "# thread %d %s", tid, name);
                }
                std::fclose(c);
            }
        }
        const std::uint64_t used = std::min<std::uint64_t>(s.next.load(), Capacity);
        for (std::uint64_t i = 0; i < used; ++i) {
            const auto& e = s.entries[i];
            std::fprintf(f, "%llu %u %u %llu\n", (unsigned long long)e.ns, e.event, e.arg,
                         (unsigned long long)e.arg2);
        }
        std::fclose(f);
        std::printf("Timeline: %llu events written to %s\n", (unsigned long long)used, s.path);
    }
}

/// Written once, by a helper thread: the thread that fills the buffer is a game or render thread and
/// must not stall for the file (a long write would be a hitch of its own in the timeline).
inline void Write(State& s) {
    if (s.written.exchange(true)) {
        return;
    }
    std::thread([&s] { WriteNow(s); }).detach();
}

inline void Note(Event event, std::uint64_t arg = 0, std::uint64_t arg2 = 0) {
    auto& s = Get();
    if (!s.path) {
        return;
    }
    if (s.windows && !s.window_open.load(std::memory_order_relaxed)) {
        return;
    }
    const std::int64_t now = Now();
    std::int64_t first = s.first_ns.load(std::memory_order_relaxed);
    if (first == 0) {
        s.first_ns.compare_exchange_strong(first, now);
        first = s.first_ns.load(std::memory_order_relaxed);
    }
    if (!s.windows && now - first < s.start_ns) {
        return;
    }
    if (!s.windows && s.secs_ns && now - first > s.start_ns + s.secs_ns) {
        Write(s);
        return;
    }
    const std::uint64_t index = s.next.fetch_add(1, std::memory_order_relaxed);
    if (index < Capacity) {
        s.entries[index] = {std::uint64_t(now), std::uint32_t(event), std::uint32_t(arg), arg2};
        if (index == Capacity - 1) {
            Write(s);
        }
    }
}

/// Note with the caller's own time stamp (steady_clock ns: the clock of Now() and of the runtime's
/// CLOCK_MONOTONIC), for events noted after the section they time.
inline void NoteAt(std::int64_t ns, Event event, std::uint64_t arg = 0, std::uint64_t arg2 = 0) {
    auto& s = Get();
    if (!s.path) {
        return;
    }
    if (s.windows && !s.window_open.load(std::memory_order_relaxed)) {
        return;
    }
    const std::int64_t first = s.first_ns.load(std::memory_order_relaxed);
    if (!s.windows && (first == 0 || ns - first < s.start_ns)) {
        return;
    }
    const std::uint64_t index = s.next.fetch_add(1, std::memory_order_relaxed);
    if (index < Capacity) {
        s.entries[index] = {std::uint64_t(ns), std::uint32_t(event), std::uint32_t(arg), arg2};
        if (index == Capacity - 1) {
            Write(s);
        }
    }
}

/// The benchmark opens and closes its measuring windows (label: lap1.., input).
inline void WindowOpen(const char* label, bool open) {
    auto& s = Get();
    if (!s.path || !s.windows) {
        return;
    }
    const bool wanted = !std::strcmp(s.windows, "all") || !std::strcmp(s.windows, "1") || !std::strcmp(s.windows, label);
    if (wanted) {
        s.window_open.store(open, std::memory_order_relaxed);
    }
}

/// The benchmark is over: write the file now (BB_TIMELINE_WINDOWS only).
inline void WindowsFinish() {
    auto& s = Get();
    if (s.path && s.windows && !s.written.exchange(true)) {
        s.window_open.store(false);
        WriteNow(s);
    }
}

} // namespace BbTimeline
