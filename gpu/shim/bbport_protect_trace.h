// SPDX-License-Identifier: GPL-2.0-or-later
// bbport writetrack (diagnostic, no behaviour change): BB_PROTECT_TRACE=1 with BB_TIMELINE notes every
// mprotect of the write tracking (BbTimeline::Protect) and every write fault / write announcement
// (BbTimeline::Fault), with why it was made (the site), on which thread, the range and the time it took.
// The runtime's mprotect calls (runtime_memory.c) call Callback through a hook; the page manager's go
// through runtime_memory_gpu_protect (site 0), whose reason is the GPU side's per-thread Scope.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <sys/syscall.h>
#include <unistd.h>

#include "bbport_timeline.h"

namespace BbProtectTrace {

/// Sites. 1-9: the page manager's protections by caller (Scope); 10-15: the runtime's own mprotects.
enum Site : std::uint8_t {
    Unknown = 0,  ///< page manager, no Scope set (reported as 9)
    Upload = 1,   ///< buffer cache: CPU-modified pages uploaded, protected again (ForEachModifiedRange)
    FaultPage = 2, ///< buffer cache: a write fault / announcement unprotects its pages (ChangeRegionState CPU)
    Window = 3,   ///< buffer cache: the fault window around a write fault (ExtendWriteFault)
    Hot = 4,      ///< buffer cache: hot pages promoted / expired
    GpuData = 5,  ///< buffer cache: GPU-modified pages (readback protection, GPU writes)
    TexTrack = 6, ///< texture cache: an image's pages watched
    TexUntrack = 7, ///< texture cache: an image's pages let go
    UmaSplit = 8, ///< page manager: pages let go inside UMA-watched blocks (UmaProtect)
    Other = 9,
    Trap = 10,    ///< runtime: write traps (runtime_memory_trap: UMA watch, images, VRAM data, homes)
    Alias = 11,   ///< runtime: UMA promote / demote alias protection
    Compact = 12, ///< runtime: UMA mapping compaction
    Home = 13,    ///< runtime: BB_TEX_HOME traps
    Restore = 14, ///< runtime: fault-storm breaker / restore access
    Guest = 15,   ///< runtime: the game's own sceKernelMprotect (traps kept)
};
/// What the thread is doing: 1 a write fault (signal handler), 2 a write announcement (HLE memcpy/memset),
/// 3 the userfaultfd handler thread.
enum Context : std::uint8_t { None = 0, InFault = 1, InPrepare = 2, InUffd = 3 };

inline thread_local std::uint8_t site = 0;
inline thread_local std::uint8_t context = 0;

struct Scope {
    std::uint8_t previous;
    explicit Scope(std::uint8_t s) : previous{site} {
        site = s;
    }
    ~Scope() {
        site = previous;
    }
};
struct ContextScope {
    std::uint8_t previous;
    explicit ContextScope(std::uint8_t c) : previous{context} {
        context = c;
    }
    ~ContextScope() {
        context = previous;
    }
};

inline bool Enabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_PROTECT_TRACE");
        return env && env[0] == '1' && std::getenv("BB_TIMELINE");
    }();
    return on;
}

inline std::uint64_t Tid() {
    static thread_local std::uint64_t tid = std::uint64_t(::syscall(SYS_gettid));
    return tid;
}

/// One mprotect (runtime hook; async-signal-safe: a store into the timeline buffer).
/// runtime_site: 0 for the page manager's calls (the thread's Scope names it), else 10-15.
inline void Callback(unsigned runtime_site, std::uintptr_t address, std::uint64_t size, int prot,
                     std::uint64_t start_ns, std::uint64_t ns) {
    const unsigned s = runtime_site ? runtime_site : (site ? site : unsigned(Other));
    const std::uint64_t pages = std::min<std::uint64_t>((size + 4095) >> 12, (1u << 23) - 1);
    const std::uint64_t us = std::min<std::uint64_t>(ns / 1000, (1u << 20) - 1);
    BbTimeline::NoteAt(std::int64_t(start_ns), BbTimeline::Protect,
                       (s & 15) | (unsigned(context & 3) << 4) | (unsigned(prot & 7) << 6) |
                           unsigned(pages << 9),
                       ((address >> 12) & ((1ull << 28) - 1)) | (us << 28) | ((Tid() & 0xffff) << 48));
}

/// A write fault (kind 1) or a write announcement (kind 2) handled in [start_ns, start_ns + ns).
inline void NoteFault(unsigned kind, std::uintptr_t address, std::uint64_t size, std::int64_t start_ns,
                      std::int64_t ns) {
    const std::uint64_t pages = std::min<std::uint64_t>((size + 4095) >> 12, 4095);
    const std::uint64_t us = std::min<std::uint64_t>(std::uint64_t(ns > 0 ? ns : 0) / 1000, 65535);
    BbTimeline::NoteAt(start_ns, BbTimeline::Fault, (kind & 15) | unsigned(pages << 4) | unsigned(us << 16),
                       ((address >> 12) & ((1ull << 28) - 1)) | ((Tid() & 0xffff) << 48));
}

} // namespace BbProtectTrace
