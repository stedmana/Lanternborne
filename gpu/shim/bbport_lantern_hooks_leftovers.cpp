// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine items finished after wave 3 (lane leftovers); see bbport_lantern_hooks_leftovers.h.
//
// - Job node cache (Lantern gpu/shim/engine/main_jobs.cpp OnPop / OnNodeAlloc / OnNodeFree, node_cache.h; S3-8's second
//   half; BB_JOB_NODE_CACHE=1, off): a work pool of the job system (its job list at +0x10: sentinel +0x18, count +0x20,
//   allocator +0x28; its queue lock +0x30) takes and gives back a 0x18-byte list node from the game's general
//   allocator (the object at 0x5540420, vtable 0x53aefa0: alloc slot +0x58, free slot +0x70) for each job, under the
//   queue lock. At the pool's ProcessOne (entry slot 0x2032370) the pool's allocator pointer is swapped (one CAS) for a
//   stand-in allocator: a copy of the general allocator's 28-slot vtable whose alloc and free are host functions
//   (guest_cpu_host_function), and the general allocator's heap word at +8 (the only fields the game's allocator code
//   reads, as in Lantern). Freed nodes are kept on a list (up to 1024 per pool) and handed out again while the pool's
//   queue lock is held by the calling thread; anything else (other sizes, the lock not held, a full cache) goes to the
//   game's own alloc/free (guest_cpu_call). When the pool's sentinel node is freed (the pool ends) the kept nodes go back
//   to the general allocator and the stand-in is free for another pool. 32 stand-ins in all, in memory below 1 TiB
//   (runtime_low_map), since the game holds pointers to them.
//   Lantern did this with tail stubs written into memory; on Android the vtable slots point at guest-callable host
//   functions and the original is called with guest_cpu_call, which a host function called by guest code may nest.
//   Checks: the slot's entry bytes, and the FNV-1a hashes of ProcessOne, Append, the general alloc and free, and the
//   adaptive mutex's Lock/TryLock/Unlock (whose word the held check reads) against Lantern's 1.09 hashes (Append's two
//   TLS reads masked, as Lantern does). At run time a pool is adopted only when its allocator is the general one with
//   the 1.09 vtable, alloc, free and queue-lock vtable (Lantern's Adopt).
#include "bbport_lantern_hooks_leftovers.h"
#include "bbport_hook_sites.h"
#include "../../src/guest_cpu.h"

#include <sys/mman.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

extern "C" void* runtime_low_map(size_t size, int prot);

namespace BbLanternLeftovers {
namespace {
using u64 = std::uint64_t;
using u32 = std::uint32_t;
using u8 = std::uint8_t;

#ifdef BB_HOOK_SITE_DUMP
constexpr bool Dump = true; ///< the catalog generator: every site is declared, whatever the switches
#else
constexpr bool Dump = false;
#endif

u64 image_base = 0;
u64 image_size = 0;

template <typename T> T Load(u64 at) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof(v));
    return v;
}
template <typename T> void Store(u64 at, T v) {
    std::memcpy(reinterpret_cast<void*>(at), &v, sizeof(v));
}
bool Matches(u64 offset, const u8* code, std::size_t length) {
    return offset + length <= image_size && std::memcmp(reinterpret_cast<const void*>(image_base + offset), code, length) == 0;
}
/// A switch off by default: `1` turns it on.
bool On(const char* name) {
    const char* v = std::getenv(name);
    return Dump || (v && v[0] == '1');
}

/// The prologue `push rbp; mov rbp, rsp; push r15` the entry slots replace (6 bytes, as the other patchers' entries).
constexpr std::size_t EntryLength = 6;

/// Sets `fn` at a checked site: "on", or why not. `no_slot` counts the features the library has no slot for.
const char* Install(u64 offset, const u8* code, std::size_t check, GuestHookEx fn, int& no_slot) {
    if (!Matches(offset, code, check)) return "off (the game's code there is not 1.09's)";
    if (!BbHookSites::Available(image_base + offset)) {
        ++no_slot;
        return "inactive (no hook slot)";
    }
    return BbHookSites::Slot(image_base + offset, image_base, EntryLength, fn, nullptr) ? "on" : "not installed";
}

// ---- Job node cache (Lantern Engine main_jobs.cpp, node_cache.h) ----
namespace NodeCache {
constexpr u64 ProcessOne = 0x2032370;
constexpr std::array<u8, 17> ProcessOneEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                                0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18};
constexpr u64 GeneralAlloc = 0x1fc5f30, GeneralFree = 0x1fc5fc0;
constexpr u64 GeneralAllocatorSlot = 0x5540420, GeneralVtable = 0x53aefa0, QueueLockVtable = 0x53a19b0;
constexpr u64 SelfStub = 0x2bbfe78;
constexpr std::size_t AllocatorSlots = 28, AllocSlot = 0x58 / 8, FreeSlot = 0x70 / 8;
constexpr u64 PoolSentinel = 0x18, PoolAllocator = 0x28, PoolQueueLock = 0x30, MutexWord = 0x18;
constexpr u64 OwnerMask = 0xffffffffffull;
constexpr u64 NodeSize = 0x18, NodeAlign = 8;
constexpr u32 Cap = 1024;
constexpr int Caches = 32;

/// Lantern's kBodies (FNV-1a 64; `tls`: 9-byte TLS reads left out of the hash).
struct Body {
    u64 start, end, hash;
    const char* name;
    std::array<u64, 2> tls{};
};
constexpr Body Bodies[] = {
    {0x20368c0, 0x20369a8, 0xd42072c375950c3dull, "Lock"},
    {0x20369b0, 0x2036a37, 0x29a3d110e9f8030eull, "TryLock"},
    {0x2036a40, 0x2036ad4, 0xe9182e976eb081f7ull, "Unlock"},
    {0x2032370, 0x2032531, 0x0089e985d5e53c89ull, "ProcessOne"},
    {0x2032780, 0x2032869, 0xf71b95942c0aef94ull, "Append", {0x20327cc, 0x203283d}},
    {0x1fc5f30, 0x1fc5f95, 0x9ab1a342656f33a9ull, "the general allocator's alloc"},
    {0x1fc5fc0, 0x1fc600f, 0x9e4edb1beacc7fefull, "the general allocator's free"},
};
constexpr u64 TlsReadBytes = 9;

u64 BodyHash(const Body& b) {
    u64 h = 0xcbf29ce484222325ull;
    for (u64 at = b.start; at < b.end; ++at) {
        bool masked = false;
        for (const u64 tls : b.tls) masked = masked || (tls && at >= tls && at < tls + TlsReadBytes);
        if (!masked) h = (h ^ Load<u8>(image_base + at)) * 0x100000001b3ull;
    }
    return h;
}
const char* FirstChanged() {
    for (const Body& b : Bodies) {
        if (b.end > image_size) return b.name;
        for (const u64 tls : b.tls) {
            const u8 first = Load<u8>(image_base + tls);
            if (tls && first != 0x64 && first != 0x65) return b.name;
        }
        if (BodyHash(b) != b.hash) return b.name;
    }
    return nullptr;
}

enum class State : u32 { Free, Claimed, InUse };

/// The stand-in allocator the game calls through (its vtable at +0, the general allocator's heap at +8: what the game's
/// allocator code reads), in memory below 1 TiB.
struct alignas(64) Cache {
    u64 vtable = 0;
    u64 heap = 0;
    u64 general = 0;
    u64 pool = 0;
    u64 sentinel = 0;
    u64 top = 0;
    std::atomic<u32> kept{0};
    std::atomic<u32> state{u32(State::Free)};
    std::array<u64, AllocatorSlots> slots{};
};
static_assert(offsetof(Cache, vtable) == 0 && offsetof(Cache, heap) == 8, "the game reads the stand-in's vtable and heap");

Cache* caches = nullptr; ///< Caches of them (runtime_low_map)
u64 alloc_stub = 0, free_stub = 0;
bool installed = false;

enum Counter : u8 { AllocHit, AllocPassed, FreeKept, FreePassed, NotHeld, PoolsAdopted, PoolsEnded, PoolsRefused, NodesGivenBack,
                    BrokenLists, Counters };
struct Tally {
    std::array<u64, Counters> n{};
    u32 since = 0;
};
std::array<std::atomic<u64>, Counters> totals{};
std::atomic<long long> last_report{0};
thread_local Tally tally;
thread_local u64 self_handle = 0;

void Report() {
    u32 live = 0;
    u64 kept_now = 0;
    for (int i = 0; i < Caches; ++i) {
        if (caches[i].state.load(std::memory_order_acquire) != u32(State::InUse)) continue;
        ++live;
        kept_now += caches[i].kept.load(std::memory_order_relaxed);
    }
    const auto n = [](Counter c) { return static_cast<unsigned long long>(totals[c].load(std::memory_order_relaxed)); };
    std::printf("Lantern leftovers: job node cache: %llu pools (%u live, holding %llu nodes; %llu ended; %llu found every cache "
                "taken); allocs %llu from a cache, %llu passed on; frees %llu kept, %llu passed on; %llu calls without the "
                "pool's lock; %llu nodes given back, %llu lists broken\n",
                n(PoolsAdopted), live, static_cast<unsigned long long>(kept_now), n(PoolsEnded), n(PoolsRefused), n(AllocHit),
                n(AllocPassed), n(FreeKept), n(FreePassed), n(NotHeld), n(NodesGivenBack), n(BrokenLists));
    std::fflush(stdout);
}
void Publish(Tally& t) {
    for (std::size_t i = 0; i < Counters; ++i) {
        if (t.n[i]) totals[i].fetch_add(t.n[i], std::memory_order_relaxed);
        t.n[i] = 0;
    }
    t.since = 0;
    const long long now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    long long last = last_report.load(std::memory_order_relaxed);
    if (now - last >= 60 && last_report.compare_exchange_strong(last, now, std::memory_order_relaxed)) Report();
}
void Count(Counter c) {
    Tally& t = tally;
    ++t.n[c];
    if (++t.since >= 4096) Publish(t);
}
/// Rare events (pools, broken lists): counted at once.
void CountNow(Counter c, u64 n = 1) {
    totals[c].fetch_add(n, std::memory_order_relaxed);
}

/// This thread's handle (the game's scePthreadSelf through its import stub; it never changes for a thread).
u64 Self() {
    if (!self_handle) self_handle = guest_cpu_call(static_cast<uintptr_t>(image_base + SelfStub), 0, nullptr);
    return self_handle;
}

Cache* CacheOf(u64 object) {
    const auto first = reinterpret_cast<u64>(caches);
    const auto end = reinterpret_cast<u64>(caches + Caches);
    if (!caches || object < first || object >= end || (object - first) % sizeof(Cache)) return nullptr;
    return reinterpret_cast<Cache*>(object);
}

/// The pool's queue lock is held by this thread (the adaptive mutex's owner, the low 40 bits of its word).
bool PoolLockHeld(const Cache& c) {
    if (c.pool == 0) return false;
    const u64 self = Self();
    if (self == 0 || self > OwnerMask) return false;
    const u64 word = __atomic_load_n(reinterpret_cast<const u64*>(c.pool + PoolQueueLock + MutexWord), __ATOMIC_RELAXED);
    return (word & OwnerMask) == self;
}

u64 GameAlloc(u64 allocator, u64 size, u64 align) {
    const std::uint64_t args[3] = {allocator, size, align};
    return guest_cpu_call(static_cast<uintptr_t>(image_base + GeneralAlloc), 3, args);
}
void GameFree(u64 allocator, u64 p) {
    const std::uint64_t args[2] = {allocator, p};
    guest_cpu_call(static_cast<uintptr_t>(image_base + GeneralFree), 2, args);
}

/// The stand-in's alloc (vtable +0x58; rdi: the stand-in, rsi: size, rdx: alignment). Lantern's OnNodeAlloc.
u64 NodeAlloc(u64 object, u64 size, u64 align) {
    Cache* c = CacheOf(object);
    if (!c) return GameAlloc(object, size, align); // never: only the stand-ins have this vtable
    const bool held = PoolLockHeld(*c);
    if (held && size == NodeSize && align <= NodeAlign && c->kept.load(std::memory_order_relaxed) != 0 && c->top != 0) {
        const u64 node = c->top;
        c->top = Load<u64>(node);
        c->kept.fetch_sub(1, std::memory_order_relaxed);
        Count(AllocHit);
        return node;
    }
    Count(held ? AllocPassed : NotHeld);
    return GameAlloc(c->general, size, align);
}

/// The kept nodes back to the general allocator (the pool ended).
void GiveBack(Cache& c) {
    u64 given = 0;
    const u32 kept = c.kept.load(std::memory_order_relaxed);
    for (u32 n = kept; n != 0 && c.top; --n) {
        const u64 node = c.top;
        c.top = Load<u64>(node);
        GameFree(c.general, node);
        ++given;
    }
    if (given != kept) CountNow(BrokenLists);
    CountNow(NodesGivenBack, given);
    c.top = 0;
    c.kept.store(0, std::memory_order_relaxed);
}

/// The stand-in's free (vtable +0x70; rdi: the stand-in, rsi: the block). Lantern's OnNodeFree / NodeCache::OnFree.
u64 NodeFree(u64 object, u64 p) {
    Cache* c = CacheOf(object);
    if (!c) {
        GameFree(object, p); // never: only the stand-ins have this vtable
        return 0;
    }
    const u64 general = c->general;
    if (p != 0 && p == c->sentinel) {
        // The pool's list ends (its sentinel node goes): the kept nodes go back and the stand-in is free again. The
        // pool's allocator pointer keeps pointing here, as in Lantern: the stand-in forwards to the general allocator.
        GiveBack(*c);
        c->sentinel = 0;
        c->pool = 0;
        CountNow(PoolsEnded);
        c->state.store(u32(State::Free), std::memory_order_release);
        GameFree(general, p);
        return 0;
    }
    const bool held = p != 0 && PoolLockHeld(*c);
    if (held && c->kept.load(std::memory_order_relaxed) < Cap) {
        Store<u64>(p, c->top);
        c->top = p;
        c->kept.fetch_add(1, std::memory_order_relaxed);
        Count(FreeKept);
        return 0;
    }
    if (p != 0) Count(held ? FreePassed : NotHeld);
    GameFree(general, p);
    return 0;
}

/// A pool whose allocator is the general one, with the 1.09 vtable, alloc, free and queue lock: a free stand-in takes
/// its place (Lantern's FactsOf / NodeCache::Adopt / Adopt).
void Adopt(u64 pool) {
    const u64 slot = __atomic_load_n(reinterpret_cast<const u64*>(pool + PoolAllocator), __ATOMIC_RELAXED);
    const u64 general = __atomic_load_n(reinterpret_cast<const u64*>(image_base + GeneralAllocatorSlot), __ATOMIC_RELAXED);
    if (slot == 0 || slot != general) return;
    const u64 vtable = Load<u64>(general);
    if (vtable != image_base + GeneralVtable || Load<u64>(vtable + 8 * AllocSlot) != image_base + GeneralAlloc ||
        Load<u64>(vtable + 8 * FreeSlot) != image_base + GeneralFree ||
        Load<u64>(pool + PoolQueueLock) != image_base + QueueLockVtable) {
        return;
    }
    const u64 sentinel = Load<u64>(pool + PoolSentinel);
    if (sentinel == 0) return;
    for (int i = 0; i < Caches; ++i) {
        Cache& c = caches[i];
        u32 free = u32(State::Free);
        if (!c.state.compare_exchange_strong(free, u32(State::Claimed), std::memory_order_acquire, std::memory_order_relaxed)) {
            continue;
        }
        for (std::size_t s = 0; s < AllocatorSlots; ++s) c.slots[s] = Load<u64>(vtable + 8 * s);
        c.slots[AllocSlot] = alloc_stub;
        c.slots[FreeSlot] = free_stub;
        c.vtable = reinterpret_cast<u64>(c.slots.data());
        c.heap = Load<u64>(general + 8);
        c.general = general;
        c.pool = pool;
        c.sentinel = sentinel;
        c.top = 0;
        c.kept.store(0, std::memory_order_relaxed);
        c.state.store(u32(State::InUse), std::memory_order_release);
        u64 expected = general;
        if (__atomic_compare_exchange_n(reinterpret_cast<u64*>(pool + PoolAllocator), &expected, reinterpret_cast<u64>(&c), false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            CountNow(PoolsAdopted);
            return;
        }
        c.pool = 0;
        c.sentinel = 0;
        c.state.store(u32(State::Free), std::memory_order_release);
        return;
    }
    CountNow(PoolsRefused);
}

/// ProcessOne's entry (rdi: the pool).
std::uint32_t OnPop(void*, GuestRegsEx* r) {
    const u64 pool = r->gpr[GUEST_RDI];
    if (pool != 0 && installed) Adopt(pool);
    return GUEST_HOOK_CONTINUE;
}

const char* Install(int& no_slot) {
    if (!On("BB_JOB_NODE_CACHE")) return "off (BB_JOB_NODE_CACHE=1 turns it on)";
    if (const char* changed = FirstChanged()) {
        static char why[96];
        std::snprintf(why, sizeof(why), "off (the game's %s is not 1.09's)", changed);
        return why;
    }
    if (!Dump) {
        void* memory = runtime_low_map(sizeof(Cache) * Caches, PROT_READ | PROT_WRITE);
        if (!memory || reinterpret_cast<u64>(memory) + sizeof(Cache) * Caches > (u64(1) << 40)) {
            return "off (no memory below 1 TiB for the stand-in allocators)";
        }
        caches = new (memory) Cache[Caches];
        alloc_stub = static_cast<u64>(guest_cpu_host_function(reinterpret_cast<void*>(&NodeAlloc)));
        free_stub = static_cast<u64>(guest_cpu_host_function(reinterpret_cast<void*>(&NodeFree)));
        if (!alloc_stub || !free_stub) return "off (no guest-callable stubs for the stand-in allocators)";
    }
    const char* result = BbLanternLeftovers::Install(ProcessOne, ProcessOneEntry.data(), ProcessOneEntry.size(), OnPop, no_slot);
    installed = !Dump && std::strcmp(result, "on") == 0;
    return result;
}
} // namespace NodeCache
} // namespace

void PatchImage(unsigned char* image, std::uint64_t size) {
    image_base = reinterpret_cast<u64>(image);
    image_size = size;
    if (size < 0x5600000) return;
    int no_slot = 0;
    const char* nodes = NodeCache::Install(no_slot);
    std::printf("Lantern leftovers: job node cache %s%s\n", nodes,
                no_slot ? " (the libbbaot.so predates these hook sites: rebuild it with a newer Rebuild Tool)" : "");
}
} // namespace BbLanternLeftovers
