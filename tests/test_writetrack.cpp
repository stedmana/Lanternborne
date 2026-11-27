// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the writetrack lane's buffer-cache changes (gpu/shadps4/video_core/buffer_cache/region_manager.h):
//  1. BB_WT_MERGE: a write fault handled as one region-state change (MarkCpuWriteWithWindow) ends in exactly the
//     state of the old two steps (ChangeRegionState<CPU, true> of the page, then ExtendWriteFault of its window), for
//     random sequences of faults, uploads, GPU writes and downloads; and needs no more protection calls.
//  3. BB_WT_DEFER: upload re-protects deferred on the recording thread and applied at FlushDeferred (or by the next
//     protection change of the region) end in the state of the immediate ones, with no more protection calls.
//  2. BB_WT_VERIFY: a write the tracking did not see is reported; writes it saw, GPU data and unreadable pages are not.
// Build and run: tests/run_writetrack_test.sh (WSL, g++). The page manager is a fake (counts, no mprotect).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <sys/mman.h>

#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/buffer_cache/region_manager.h"

// The runtime's globals the GPU headers read (bbport_toggles.h).
extern "C" {
std::uint64_t runtime_disabled_optimizations = 0;
std::uint64_t runtime_experiment_bits = 0;
}
extern "C" void runtime_memory_gpu_protect(std::uintptr_t address, std::uint64_t size, int read, int write) {
    mprotect(reinterpret_cast<void*>(address), size, (read ? PROT_READ : 0) | (write ? PROT_READ | PROT_WRITE : 0));
}
// The runtime's region table, for VERIFY's direct reads: the test's real memory, minus one page denied reads.
static std::uintptr_t mapped_lo = 0, mapped_hi = 0, denied_page = 0;
extern "C" unsigned runtime_memory_trap_reasons(std::uintptr_t) {
    return 0;
}
extern "C" int runtime_memory_vma_info(std::uintptr_t address, int* prot, int* type, std::uintptr_t* end) {
    if (address < mapped_lo || address >= mapped_hi) {
        return 0;
    }
    *prot = (address & ~std::uintptr_t{4095}) == denied_page ? 0 : 3;
    *type = 0;
    *end = mapped_hi;
    return 1;
}

using namespace VideoCore;
static int failures = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                  \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

constexpr u64 Page = TRACKER_BYTES_PER_PAGE;
constexpr u64 Window = 256 * 1024;

static bool SameState(RegionManager& a, PageManager& pa, RegionManager& b, PageManager& pb, VAddr base) {
    for (size_t p = 0; p < NUM_PAGES_PER_REGION; ++p) {
        if (a.GetRegionBits<Type::CPU>().Get(p) != b.GetRegionBits<Type::CPU>().Get(p) ||
            a.GetRegionBits<Type::GPU>().Get(p) != b.GetRegionBits<Type::GPU>().Get(p) ||
            pa.WriteProtected((base >> 12) + p) != pb.WriteProtected((base >> 12) + p)) {
            std::printf("  differs at page %zu\n", p);
            return false;
        }
    }
    return true;
}

static void TestMerge() {
    const VAddr base = 0x100000000ull; // 4 MiB aligned; never dereferenced (no VERIFY in this test)
    u64 old_calls = 0, new_calls = 0, ops = 0;
    for (int seed = 1; seed <= 200; ++seed) {
        PageManager pa, pb;
        RegionManager a(&pa, base), b(&pb, base);
        std::mt19937_64 rng(seed);
        auto noop = [](VAddr, u64) {};
        for (int step = 0; step < 400; ++step) {
            const u64 kind = rng() % 10;
            const u64 page = rng() % NUM_PAGES_PER_REGION;
            const u64 pages = 1 + rng() % 96;
            const VAddr addr = base + page * Page;
            const u64 size = std::min<u64>(pages * Page, base + TRACKER_HIGHER_PAGE_SIZE - addr);
            ++ops;
            if (kind < 4) { // a write fault (8 bytes)
                const VAddr at = addr + (rng() % (Page - 8));
                const VAddr window = at & ~(Window - 1);
                const u64 before_a = pa.protect_calls, before_b = pb.protect_calls;
                if (!a.IsRegionModified<Type::GPU>(at - base, 8)) {
                    a.ChangeRegionState<Type::CPU, true>(at, 8);
                    a.ExtendWriteFault(window, Window);
                    b.MarkCpuWriteWithWindow(at, 8, window, Window);
                    b.ExtendWriteFault(window, Window); // as OnWriteFault still calls it: must be a no-op
                }
                old_calls += pa.protect_calls - before_a;
                new_calls += pb.protect_calls - before_b;
            } else if (kind < 7) { // an upload of a binding
                a.ForEachModifiedRange<Type::CPU, true>(addr, s64(size), noop);
                b.ForEachModifiedRange<Type::CPU, true>(addr, s64(size), noop);
            } else if (kind < 9) { // GPU writes
                a.ChangeRegionState<Type::GPU, true>(addr, size);
                b.ChangeRegionState<Type::GPU, true>(addr, size);
            } else { // a download (readback) clears GPU bits
                a.ForEachModifiedRange<Type::GPU, true>(addr, s64(size), noop);
                b.ForEachModifiedRange<Type::GPU, true>(addr, s64(size), noop);
            }
            if (!SameState(a, pa, b, pb, base)) {
                std::printf("FAIL merge: seed %d step %d kind %llu\n", seed, step, (unsigned long long)kind);
                ++failures;
                return;
            }
        }
    }
    std::printf("merge: %llu ops, fault protection calls old %llu -> merged %llu (%.0f%%)\n",
                (unsigned long long)ops, (unsigned long long)old_calls, (unsigned long long)new_calls,
                old_calls ? 100.0 * double(new_calls) / double(old_calls) : 0.0);
    CHECK(new_calls <= old_calls);
}

static void TestVerify() {
    // A 4 MiB aligned region of real memory: VERIFY reads it with process_vm_readv.
    void* raw = mmap(nullptr, 2 * TRACKER_HIGHER_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(raw != MAP_FAILED);
    const VAddr base = (reinterpret_cast<VAddr>(raw) + TRACKER_HIGHER_PAGE_SIZE - 1) & ~(TRACKER_HIGHER_PAGE_SIZE - 1);
    auto* mem = reinterpret_cast<unsigned char*>(base);
    std::memset(mem, 0x5a, TRACKER_HIGHER_PAGE_SIZE);
    mapped_lo = base;
    mapped_hi = base + TRACKER_HIGHER_PAGE_SIZE;
    PageManager pm;
    RegionManager r(&pm, base);
    auto noop = [](VAddr, u64) {};
    auto misses = [] { return BbWriteTrack::verify_misses.load(); };
    auto next_frame = [] { BbStats::frame_number.fetch_add(1); };
    // Everything starts CPU-modified: one upload of the region protects and records it.
    r.ForEachModifiedRange<Type::CPU, true>(base, TRACKER_HIGHER_PAGE_SIZE, noop);
    CHECK(BbWriteTrack::verify_recorded.load() == NUM_PAGES_PER_REGION);
    next_frame();
    r.VerifyCheck(base, TRACKER_HIGHER_PAGE_SIZE);
    CHECK(misses() == 0);
    // 1. A write nobody saw (the fake page manager does not protect): a miss.
    mem[5 * Page + 100] = 1;
    next_frame();
    r.VerifyCheck(base, TRACKER_HIGHER_PAGE_SIZE);
    CHECK(misses() == 1);
    // ... counted once, not again next frame.
    next_frame();
    r.VerifyCheck(base, TRACKER_HIGHER_PAGE_SIZE);
    CHECK(misses() == 1);
    // 2. A write the tracking saw (the fault marks it first): no miss, and after its upload none either.
    r.MarkCpuWriteWithWindow(base + 7 * Page + 8, 8, base, Window);
    mem[7 * Page + 8] = 2;
    next_frame();
    r.VerifyCheck(base, TRACKER_HIGHER_PAGE_SIZE);
    CHECK(misses() == 1);
    r.ForEachModifiedRange<Type::CPU, true>(base, Window, noop);
    next_frame();
    r.VerifyCheck(base, TRACKER_HIGHER_PAGE_SIZE);
    CHECK(misses() == 1);
    // 3. GPU data read back into guest memory: forgotten, no miss.
    r.ChangeRegionState<Type::GPU, true>(base + 9 * Page, Page);
    mem[9 * Page] = 3;
    r.ForEachModifiedRange<Type::GPU, true>(base + 9 * Page, Page, noop);
    next_frame();
    r.VerifyCheck(base, TRACKER_HIGHER_PAGE_SIZE);
    CHECK(misses() == 1);
    // 4. An unreadable page: counted as unreadable, not a miss.
    const u64 unreadable = BbWriteTrack::verify_unreadable.load();
    mprotect(mem + 13 * Page, Page, PROT_NONE);
    denied_page = base + 13 * Page;
    next_frame();
    r.VerifyCheck(base, TRACKER_HIGHER_PAGE_SIZE);
    CHECK(misses() == 1);
    CHECK(BbWriteTrack::verify_unreadable.load() > unreadable);
    mprotect(mem + 13 * Page, Page, PROT_READ | PROT_WRITE);
    // 5. Only the queried range is checked.
    mem[600 * Page] = 4;
    next_frame();
    r.VerifyCheck(base, 64 * Page);
    CHECK(misses() == 1);
    r.VerifyCheck(base + 600 * Page, Page);
    CHECK(misses() == 2);
    BbWriteTrack::FlushMisses(BbStats::frame_number.load());
    std::printf("verify: %llu recorded, %llu checked, %llu misses (2 expected)\n",
                (unsigned long long)BbWriteTrack::verify_recorded.load(),
                (unsigned long long)BbWriteTrack::verify_checked.load(), (unsigned long long)misses());
    mapped_lo = mapped_hi = denied_page = 0;
    munmap(raw, 2 * TRACKER_HIGHER_PAGE_SIZE);
}

static void TestDefer() {
    const VAddr base = 0x200000000ull;
    u64 now_calls = 0, deferred_calls = 0, ops = 0;
    BbWriteTrack::defer_thread = true;
    for (int seed = 1; seed <= 200; ++seed) {
        PageManager pa, pb;
        MemoryTracker tracker_b(pb); // registers the flush hook
        RegionManager a(&pa, base), b(&pb, base);
        std::mt19937_64 rng(seed * 7919);
        auto noop = [](VAddr, u64) {};
        for (int step = 0; step < 400; ++step) {
            const u64 kind = rng() % 12;
            const u64 page = rng() % NUM_PAGES_PER_REGION;
            const u64 pages = 1 + rng() % 64;
            const VAddr addr = base + page * Page;
            const u64 size = std::min<u64>(pages * Page, base + TRACKER_HIGHER_PAGE_SIZE - addr);
            ++ops;
            const u64 ca = pa.protect_calls, cb = pb.protect_calls;
            if (kind < 3) { // a write fault: B applies its deferred protections first
                const VAddr at = addr + (rng() % (Page - 8));
                if (!a.IsRegionModified<Type::GPU>(at - base, 8)) {
                    a.ChangeRegionState<Type::CPU, true>(at, 8);
                    a.ExtendWriteFault(at & ~(Window - 1), Window);
                    b.ChangeRegionState<Type::CPU, true>(at, 8);
                    b.ExtendWriteFault(at & ~(Window - 1), Window);
                }
            } else if (kind < 8) { // an upload: B defers
                a.ForEachModifiedRange<Type::CPU, true>(addr, s64(size), noop);
                BbWriteTrack::defer_scope = true;
                b.ForEachModifiedRange<Type::CPU, true>(addr, s64(size), noop);
                BbWriteTrack::defer_scope = false;
            } else if (kind < 9) { // GPU writes
                a.ChangeRegionState<Type::GPU, true>(addr, size);
                b.ChangeRegionState<Type::GPU, true>(addr, size);
            } else if (kind < 10) { // a download
                a.ForEachModifiedRange<Type::GPU, true>(addr, s64(size), noop);
                b.ForEachModifiedRange<Type::GPU, true>(addr, s64(size), noop);
            } else { // a hand-over: everything deferred is applied
                BbWriteTrack::FlushDeferred();
                if (!SameState(a, pa, b, pb, base)) {
                    std::printf("FAIL defer: seed %d step %d after flush\n", seed, step);
                    ++failures;
                    return;
                }
            }
            now_calls += pa.protect_calls - ca;
            deferred_calls += pb.protect_calls - cb;
            // The bits always agree; pages B has not protected yet are exactly its pending ones
            // (never a page protected that A leaves writable).
            for (size_t p = 0; p < NUM_PAGES_PER_REGION; ++p) {
                const bool pa_prot = pa.WriteProtected((base >> 12) + p);
                const bool pb_prot = pb.WriteProtected((base >> 12) + p);
                if (a.GetRegionBits<Type::CPU>().Get(p) != b.GetRegionBits<Type::CPU>().Get(p) ||
                    (pb_prot && !pa_prot)) {
                    std::printf("FAIL defer: seed %d step %d page %zu\n", seed, step, p);
                    ++failures;
                    return;
                }
            }
        }
        BbWriteTrack::FlushDeferred();
        if (!SameState(a, pa, b, pb, base)) {
            std::printf("FAIL defer: seed %d at the end\n", seed);
            ++failures;
            return;
        }
    }
    BbWriteTrack::defer_thread = false;
    std::printf("defer: %llu ops, protection calls immediate %llu -> deferred %llu (%.0f%%)\n",
                (unsigned long long)ops, (unsigned long long)now_calls, (unsigned long long)deferred_calls,
                now_calls ? 100.0 * double(deferred_calls) / double(now_calls) : 0.0);
    CHECK(deferred_calls <= now_calls);
}

int main() {
    setenv("BB_WT_VERIFY", "1", 1);
    setenv("BB_WT_MERGE", "1", 1);
    TestVerify();
    TestMerge();
    TestDefer();
    std::printf(failures ? "writetrack test: %d FAILED\n" : "writetrack test: ok\n", failures);
    return failures ? 1 : 0;
}
