// SPDX-License-Identifier: GPL-2.0-or-later
// bbport writetrack: switches of the write-tracking lane (analysis/progress/writetrack.md). MERGE and DEFER are on by
// default (=0 turns each off: the old behaviour); VERIFY, its SELFTEST and BB_PROTECT_TRACE are debug switches, off.
//   BB_WT_MERGE (default 1) a write fault / write announcement un-protects its page(s) and the fault window around
//                          them in one region-state change: one mprotect per run instead of two.
//   BB_WT_VERIFY=1         (debug, slow) the buffer cache hashes every page it protects again after an upload; each
//                          binding hashes the pages it does not upload (neither CPU- nor GPU-modified, protected) again
//                          and counts a page whose bytes changed as a missed write (a stale upload).
//   BB_WT_DEFER (default 1) the draw recording thread's upload re-protects are collected per region and applied merged
//                          (one mprotect per run of pages) before anything can read the uploaded guest memory: when
//                          it hands recorded commands (with their guest copies) to the recording threads, before a
//                          copy it runs at once, when it runs out of packets, and before any other protection change
//                          of that region. A write between the upload and the protection lands in the copy.
//   BB_WT_VERIFY_SELFTEST=N (debug, needs BB_WT_VERIFY) every Nth upload re-protect leaves its first page writable
//                          behind the tracker's back: VERIFY must report misses (proves the check works).
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sys/uio.h>
#include <unistd.h>
#include <xxhash.h>

extern "C" void runtime_memory_gpu_protect(std::uintptr_t address, std::uint64_t size, int read, int write);
extern "C" unsigned runtime_memory_trap_reasons(std::uintptr_t address);
extern "C" int runtime_memory_vma_info(std::uintptr_t address, int* prot, int* type, std::uintptr_t* end);

namespace BbWriteTrack {

inline bool EnvOn(const char* name) {
    const char* env = std::getenv(name);
    return env && env[0] == '1';
}
/// On unless the variable is set to "0".
inline bool EnvDefaultOn(const char* name) {
    const char* env = std::getenv(name);
    return !(env && env[0] == '0');
}
/// Default on (2026-11-27: A/B vs base, 0 missed writes in every VERIFY run, soak, user playtest); BB_WT_MERGE=0 off.
inline bool Merge() {
    static const bool on = EnvDefaultOn("BB_WT_MERGE");
    return on;
}
/// Default on (as Merge); BB_WT_DEFER=0 off.
inline bool Defer() {
    static const bool on = EnvDefaultOn("BB_WT_DEFER");
    return on;
}
/// BB_WT_DEFER: set on the draw recording thread (the only thread that defers); defer_scope while it runs an
/// upload's re-protect.
inline thread_local bool defer_thread = false;
inline thread_local bool defer_scope = false;
/// The deferred protections, applied (MemoryTracker::FlushDeferred, registered by the buffer cache). They belong
/// to the command stream's producer: the draw recording thread defers while it records, and whichever thread
/// records next (it, or the GPU command thread once stage B is idle: the two never record at the same time) applies
/// them before it hands recorded commands over or runs a copy at once. So stage B going idle does not apply them.
inline void (*flush_hook)() = nullptr;
inline std::atomic<bool> deferred_any{false};
/// Flushes by site (0 hand-over, 1 small copy run at once, 2 twin check, 3 big or synchronous upload).
inline std::array<std::atomic<std::uint64_t>, 4> flush_sites{};
inline void FlushDeferred(unsigned site = 0) {
    if (deferred_any.load(std::memory_order_acquire) && flush_hook) {
        flush_sites[site & 3].fetch_add(1, std::memory_order_relaxed);
        flush_hook();
    }
}
inline std::atomic<std::uint64_t> defer_deferred{0}, defer_flushes{0}, defer_applied_regions{0};
inline bool Verify() {
    static const bool on = EnvOn("BB_WT_VERIFY");
    return on;
}
inline std::uint32_t SelfTest() {
    static const std::uint32_t n = [] {
        const char* env = std::getenv("BB_WT_VERIFY_SELFTEST");
        const long v = env ? std::atol(env) : 0;
        return std::uint32_t(v < 0 ? 0 : v);
    }();
    return Verify() ? n : 0;
}

/// Logs the switches once.
inline void LogSwitches() {
    static std::atomic<bool> logged{false};
    if (logged.exchange(true)) {
        return;
    }
    std::printf("Write tracking lane: merged fault un-protect %s (BB_WT_MERGE), deferred upload re-protect %s "
                "(BB_WT_DEFER), verify %s (BB_WT_VERIFY%s)\n",
                Merge() ? "on" : "off", Defer() ? "on" : "off", Verify() ? "on" : "off",
                SelfTest() ? ", SELFTEST: misses are made on purpose" : "");
}

inline std::atomic<std::uint64_t> verify_recorded{0}, verify_checked{0}, verify_misses{0}, verify_unreadable{0},
    verify_sabotaged{0}, verify_direct{0};

/// A page process_vm_readv cannot read (dma-buf mappings: UMA granules are not reachable for the kernel's
/// page walk) is read directly when that cannot fault: mapped and readable for the guest, no trap that denies
/// reads (homed textures, VRAM data), and the caller knows the page manager does not deny reads (no GPU data).
inline bool DirectReadable(std::uintptr_t page) {
    if (runtime_memory_trap_reasons(page) & 0xf0u) {
        return false;
    }
    int prot = 0, type = 0;
    std::uintptr_t end = 0;
    return runtime_memory_vma_info(page, &prot, &type, &end) && (prot & 1) && end >= page + 4096;
}

/// Hashes `pages` 4 KiB pages from `address` into out[i] (never 0; 0 = unreadable: denied reads or unmapped).
/// Read with process_vm_readv: a protected or missing page is an error, never a fault on this thread; then
/// directly where DirectReadable allows it and `direct` (the caller: no GPU data on the page) does.
inline void HashPages(std::uintptr_t address, std::size_t pages, std::uint64_t* out, bool direct = true) {
    constexpr std::size_t Chunk = 16;
    thread_local std::array<std::uint8_t, Chunk * 4096> buffer;
    for (std::size_t done = 0; done < pages;) {
        const std::size_t n = std::min(Chunk, pages - done);
        iovec local{buffer.data(), n * 4096};
        iovec remote{reinterpret_cast<void*>(address + done * 4096), n * 4096};
        const ssize_t got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        const std::size_t whole = got > 0 ? std::size_t(got) / 4096 : 0;
        for (std::size_t i = 0; i < n; ++i) {
            std::uint64_t h = 0;
            if (i < whole) {
                h = XXH3_64bits(buffer.data() + i * 4096, 4096);
                h = h ? h : 1;
            } else if (n > 1) {
                HashPages(address + (done + i) * 4096, 1, &h, direct); // past a hole: page by page
            } else if (direct && DirectReadable(address + done * 4096)) {
                h = XXH3_64bits(reinterpret_cast<const void*>(address + done * 4096), 4096);
                h = h ? h : 1;
                verify_direct.fetch_add(1, std::memory_order_relaxed);
            }
            if (!h) {
                verify_unreadable.fetch_add(1, std::memory_order_relaxed);
            }
            out[done + i] = h;
        }
        done += n;
    }
}

/// Misses found by this thread, printed by FlushMisses (outside the region locks).
struct Miss {
    std::uintptr_t page;
    std::uint32_t recorded_frame, frame;
};
inline thread_local std::array<Miss, 16> pending_misses;
inline thread_local std::size_t num_pending_misses = 0;
inline void NoteMiss(std::uintptr_t page, std::uint32_t recorded_frame, std::uint32_t frame) {
    verify_misses.fetch_add(1, std::memory_order_relaxed);
    if (num_pending_misses < pending_misses.size()) {
        pending_misses[num_pending_misses++] = {page, recorded_frame, frame};
    }
}
inline void FlushMisses(std::uint32_t frame) {
    static std::atomic<std::uint32_t> printed{0};
    static std::atomic<std::uint32_t> last_summary{0};
    for (std::size_t i = 0; i < num_pending_misses; ++i) {
        const auto& m = pending_misses[i];
        if (printed.fetch_add(1, std::memory_order_relaxed) < 64) {
            std::printf("WT verify: MISS page %#llx (protected at frame %u, changed by frame %u)\n",
                        static_cast<unsigned long long>(m.page), m.recorded_frame, m.frame);
        }
    }
    num_pending_misses = 0;
    std::uint32_t last = last_summary.load(std::memory_order_relaxed);
    if (frame >= last + 600 && last_summary.compare_exchange_strong(last, frame)) {
        std::printf("WT verify: frame %u: %llu pages recorded, %llu checked, %llu misses, %llu unreadable, "
                    "%llu sabotaged (selftest), %llu read directly; deferred %llu, flushes %llu, regions "
                    "applied %llu (flush sites: hand-over %llu, small copy %llu, twins %llu, upload %llu)\n",
                    frame, static_cast<unsigned long long>(verify_recorded.load()),
                    static_cast<unsigned long long>(verify_checked.load()),
                    static_cast<unsigned long long>(verify_misses.load()),
                    static_cast<unsigned long long>(verify_unreadable.load()),
                    static_cast<unsigned long long>(verify_sabotaged.load()),
                    static_cast<unsigned long long>(verify_direct.load()),
                    static_cast<unsigned long long>(defer_deferred.load()),
                    static_cast<unsigned long long>(defer_flushes.load()),
                    static_cast<unsigned long long>(defer_applied_regions.load()),
                    static_cast<unsigned long long>(flush_sites[0].load()),
                    static_cast<unsigned long long>(flush_sites[1].load()),
                    static_cast<unsigned long long>(flush_sites[2].load()),
                    static_cast<unsigned long long>(flush_sites[3].load()));
    }
}

/// SELFTEST: whether this upload re-protect is one to undo (every Nth).
inline bool SabotageNow() {
    static std::atomic<std::uint64_t> count{0};
    const std::uint32_t n = SelfTest();
    return n != 0 && count.fetch_add(1, std::memory_order_relaxed) % n == n - 1;
}

} // namespace BbWriteTrack
