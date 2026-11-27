// SPDX-License-Identifier: GPL-2.0-or-later
// bbport writetrack: switches of the write-tracking lane (analysis/progress/writetrack.md), all off by default.
//   BB_WT_MERGE=1          a write fault / write announcement un-protects its page(s) and the fault window around
//                          them in one region-state change: one mprotect per run instead of two.
//   BB_WT_VERIFY=1         (debug, slow) the buffer cache hashes every page it protects again after an upload; each
//                          binding hashes the pages it does not upload (neither CPU- nor GPU-modified, protected) again
//                          and counts a page whose bytes changed as a missed write (a stale upload).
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

namespace BbWriteTrack {

inline bool EnvOn(const char* name) {
    const char* env = std::getenv(name);
    return env && env[0] == '1';
}
inline bool Merge() {
    static const bool on = EnvOn("BB_WT_MERGE");
    return on;
}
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
    std::printf("Write tracking lane: merged fault un-protect %s (BB_WT_MERGE), verify %s (BB_WT_VERIFY%s)\n",
                Merge() ? "on" : "off", Verify() ? "on" : "off",
                SelfTest() ? ", SELFTEST: misses are made on purpose" : "");
}

inline std::atomic<std::uint64_t> verify_recorded{0}, verify_checked{0}, verify_misses{0}, verify_unreadable{0},
    verify_sabotaged{0};

/// Hashes `pages` 4 KiB pages from `address` into out[i] (never 0; 0 = unreadable: denied reads or unmapped).
/// Read with process_vm_readv: a protected or missing page is an error, never a fault on this thread.
inline void HashPages(std::uintptr_t address, std::size_t pages, std::uint64_t* out) {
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
                HashPages(address + (done + i) * 4096, 1, &h); // past a hole: page by page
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
                    "%llu sabotaged (selftest)\n",
                    frame, static_cast<unsigned long long>(verify_recorded.load()),
                    static_cast<unsigned long long>(verify_checked.load()),
                    static_cast<unsigned long long>(verify_misses.load()),
                    static_cast<unsigned long long>(verify_unreadable.load()),
                    static_cast<unsigned long long>(verify_sabotaged.load()));
    }
}

/// SELFTEST: whether this upload re-protect is one to undo (every Nth).
inline bool SabotageNow() {
    static std::atomic<std::uint64_t> count{0};
    const std::uint32_t n = SelfTest();
    return n != 0 && count.fetch_add(1, std::memory_order_relaxed) % n == n - 1;
}

} // namespace BbWriteTrack
