// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: game-logic, stability and CPU hooks ported from Lantern Engine (GPL-3.0-or-later: gpu/shim/engine/*.cpp,
// start/patches.cpp, start/game_heaps.h), as native hook slots of the recompiled units (bbport_hook_sites.h). Lantern
// writes jumps into the game's code; here nothing is written to code: each hook is a slot callback, and each fixed code
// patch a value slot (the callback does what the patched instruction would and continues after it). Addresses are
// image offsets (Lantern's eboot vaddrs minus 0x400000 where Lantern used vaddrs).
//
// - GX range (Lantern start/patches.cpp kGxRegion, game_heaps.h; BB_GX_REGION_MB): the GX range allocator's size
//   (`mov dword [rbx + 0x88], 0x8000000` at 0x1d9933d, 160 MiB in all) is the game's own; Ebrietas' second phase ran it
//   out (a GPU crash, Lantern 0.9.37 beta 8). A value slot stores the larger size, and the graphics private heap (the
//   heap table at 0x4736dd8, a data word) grows by as much when the table holds the PS4 sizes; a heap patch part that
//   already made the heap at least that much larger is left as it is. Only when the heaps then fit the direct memory
//   (BB_DMEM_MB, Lantern's need: 0x42c00000 + both heaps + 0x16100000). Default 288 MiB with 12 GB of RAM or more
//   (MemTotal >= 10 GiB), the game's below; BB_GX_REGION_MB=160 keeps the game's, =288 (up to 416) asks for it. The
//   direct memory pool does not grow: the range comes out of room the PS4 sizes leave (4722 of 5056 MiB).
// - Own-world repair (Lantern online_fixes.cpp OwnWorldRepair, kept_travel.h; BB_FIX_OWN_WORLD): a summoned phantom's
//   character type (1, 2, 12, 13) kept as the hunter's own type in its own world is repaired at the player step
//   (0x1939470) and kept out of the save (0x14ea560). On by default, except with BBSC seamless co-op (BB_ONLINE=1,
//   BB_BBSC=1): BBSC's kept death swaps the type the game restores ([[0x553b188] + 4]) to the phantom's on purpose,
//   and the save guard would undo that (BB_FIX_OWN_WORLD=1 installs it anyway, =0 never).
// - Main-jobs barrier (Lantern main_jobs_barrier*.{h,cpp}; BB_MAIN_JOBS_BARRIER=1, off): at the GX job barrier's step
//   (0x21b9980) the game's step runs (called from the callback: a thread-local flag lets the nested entry through), and
//   when the main thread's own deque is then empty it takes queued jobs from the other participants through the
//   game's own steal (0xe47d20). A job system of another shape turns it off for the session.
// - Job lock (Lantern main_jobs.cpp OnLock, job_lock.h; BB_JOB_LOCK=1, off): the job system's adaptive mutex
//   (0x20368c0) waits on a plain load with YIELD and swaps only to take the word or to count in as a sleeper (the game
//   swaps on every turn). The budget is in the game's own counter (guest_cpu_tsc, as its rdtsc). Lantern's node cache
//   is not ported (it needs host-function stubs in a stand-in allocator vtable the game calls through).
// - Camera timing (Lantern camera_timing.cpp; BB_CAMERA_TIMING=1, off as in Lantern): nine places in the follow camera
//   blend by a rate per 30 FPS frame; the rate r becomes 1 - (1 - r)^(dt * 30) with the frame's step time (Lantern
//   used its eased frame time; the port has the step's, BbFrameRate::StepTime). Only with the frame rate hooks on;
//   all sites or none. The lock-on distance rate (0x143c30f) is a value slot that loads the scaled rate instead of
//   Lantern's swap-and-restore of the field, so the camera's memory is never changed.
// - Effect timing (Lantern effect_timing.cpp; BB_EFFECT_TIMING=1, diagnostics): the status-effect update (0x18bc980)
//   counts updates and effect time per character and caller; a report every 10 s.
// - Ground trace (Lantern ground_trace.cpp; BB_GROUND_TRACE=1, diagnostics): the ground probe (0x1a4a730) logs the
//   hunter's position, velocity, slope and ground flags on each frame it moves (40000 lines at most).
#include "bbport_lantern_hooks_engine.h"
#include "bbport_cpu.h"
#include "bbport_frame_rate.h"
#include "bbport_hook_sites.h"
#include "../../src/guest_cpu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

extern "C" int runtime_memory_is_mapped(uintptr_t address, uint64_t size);

namespace BbLanternEngineHooks {
namespace {
using u64 = std::uint64_t;
using u32 = std::uint32_t;
using u8 = std::uint8_t;
using i32 = std::int32_t;

#ifdef BB_HOOK_SITE_DUMP
constexpr bool Dump = true; ///< the catalog generator: every site is declared, whatever the switches
#else
constexpr bool Dump = false;
#endif

u64 image_base = 0;
u64 image_size = 0;

/// A pointer the game could hold: non-null, 8-byte aligned, below 1 TiB (the guest's pointers fit in 40 bits).
bool Plausible(u64 p) {
    return p >= 0x10000 && p < (u64(1) << 40) && (p & 7) == 0;
}
template <typename T> T Load(u64 at) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof(v));
    return v;
}
template <typename T> void Store(u64 at, T v) {
    std::memcpy(reinterpret_cast<void*>(at), &v, sizeof(v));
}
/// A read of guest memory that may not be mapped (a pointer chain the game may have torn down): `fallback` then.
template <typename T> T Read(u64 at, T fallback = T{}) {
    if (at < 0x10000 || !runtime_memory_is_mapped(static_cast<uintptr_t>(at), sizeof(T))) return fallback;
    return Load<T>(at);
}
u64 Global(u64 offset) {
    return Load<u64>(image_base + offset);
}
float Lane(const GuestRegsEx* r, unsigned xmm, unsigned lane = 0) {
    float v;
    std::memcpy(&v, r->ymm[xmm] + 4 * lane, 4);
    return v;
}
void SetLane(GuestRegsEx* r, unsigned xmm, unsigned lane, float v) {
    std::memcpy(r->ymm[xmm] + 4 * lane, &v, 4);
}
bool Matches(u64 offset, const u8* code, std::size_t length) {
    return offset + length <= image_size && std::memcmp(reinterpret_cast<const void*>(image_base + offset), code, length) == 0;
}
template <std::size_t N> bool Matches(u64 offset, const std::array<u8, N>& code) {
    return Matches(offset, code.data(), N);
}
const char* Env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}
/// A switch off by default: `1` turns it on.
bool On(const char* name) {
    return Dump || Env(name)[0] == '1';
}
/// The first few times and then at powers of two.
bool Say(std::atomic<int>& count) {
    const int n = count.fetch_add(1, std::memory_order_relaxed);
    return n < 4 || (n & (n + 1)) == 0;
}

/// Sets `fn` at a checked site: "on", or why not. `no_slot` counts the features the library has no slot for.
const char* Install(u64 offset, const u8* code, std::size_t check, std::size_t length, GuestHookEx fn, void* context,
                    int& no_slot, std::initializer_list<u64> resume = {}) {
    if (!Matches(offset, code, check)) return "off (the game's code there is not 1.09's)";
    if (!BbHookSites::Available(image_base + offset)) {
        ++no_slot;
        return "inactive (no hook slot)";
    }
    return BbHookSites::Slot(image_base + offset, image_base, length, fn, context, resume) ? "on" : "not installed";
}

/// The prologue `push rbp; mov rbp, rsp; push r15` the entry slots replace (6 bytes, as the other patchers' entries).
constexpr std::size_t EntryLength = 6;

/// The phone's RAM (MemTotal) in KiB, 0 when unknown.
u64 MemTotalKib() {
    FILE* f = std::fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[128];
    u64 kib = 0;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "MemTotal:", 9) == 0) {
            kib = std::strtoull(line + 9, nullptr, 10);
            break;
        }
    }
    std::fclose(f);
    return kib;
}

// ---- GX range allocator (Lantern Engine start/patches.cpp kGxRegion, start/game_heaps.h) ----
namespace GxRange {
/// mov dword [rbx + 0x88], 0x8000000 (the allocator's first range, 128 of its 160 MiB).
constexpr u64 Site = 0x1d9933d;
constexpr std::array<u8, 10> SiteCode = {0xc7, 0x83, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08};
constexpr u64 Field = 0x88;
constexpr unsigned GameMib = 160, DefaultMib = 288, MostMib = 416;
/// The heap table (game_heaps.h): the graphics private heap and heap B, 64-bit sizes.
constexpr u64 HeapTable = 0x4736dd8;
constexpr u64 PrivatePs4 = 0x8ef00000, PrivateBPs4 = 0x37600000;
constexpr u64 HeapsStart = 0x42c00000, HeapsAfterB = 0x16100000;
constexpr u64 Mib = u64(1) << 20;
constexpr u64 PoolPs4Mib = 5056; ///< run-bionic.sh's direct memory at the game's own heap sizes
/// 12 GB phones report about 11 GiB of MemTotal, 8 GB ones about 7.5.
constexpr u64 DefaultRamKib = u64(10) << 20;

u32 range = 0; ///< the first range's size in bytes

/// Instead of the store of 128 MiB: the larger range, then the next instruction.
std::uint32_t SetRange(void*, GuestRegsEx* r) {
    Store<u32>(r->gpr[GUEST_RBX] + Field, range);
    r->rip = image_base + Site + SiteCode.size();
    return GUEST_HOOK_JUMP;
}

/// BB_GX_REGION_MB as a size in MiB, 0 when unset (not all digits counts as unset, as in Lantern).
unsigned Asked() {
    const char* v = Env("BB_GX_REGION_MB");
    if (!*v) return 0;
    for (const char* c = v; *c; ++c) {
        if (*c < '0' || *c > '9') return 0;
    }
    return unsigned(std::min<unsigned long long>(std::strtoull(v, nullptr, 10), 100000));
}

const char* Install(int& no_slot) {
    static char text[160];
    unsigned mib = Asked();
    if (!Dump) {
        if (mib && mib <= GameMib) return "the game's 160 MiB (BB_GX_REGION_MB)";
        if (!mib) {
            const u64 ram = MemTotalKib();
            if (ram < DefaultRamKib) return "the game's 160 MiB (below 12 GB of RAM; BB_GX_REGION_MB=288 enlarges it)";
            mib = DefaultMib;
        }
    } else {
        mib = DefaultMib;
    }
    mib = std::min(mib, MostMib);
    const u64 extra = u64(mib - GameMib) * Mib;
    if (!Matches(Site, SiteCode)) return "the game's 160 MiB (its code is not 1.09's)";
    // The heaps: the PS4's sizes grow by the extra range (Lantern Plan, Base::Ps4); sizes a heap patch part wrote stay
    // when they already hold that much more (Lantern: the patch owns the table).
    const u64 heap_private = Load<u64>(image_base + HeapTable), heap_b = Load<u64>(image_base + HeapTable + 8);
    const bool ps4 = heap_private == PrivatePs4 && heap_b == PrivateBPs4;
    if (!ps4 && !(heap_private >= PrivatePs4 + extra && heap_private < (u64(1) << 34) && heap_b >= PrivateBPs4 &&
                  heap_b < (u64(1) << 34))) {
        return "the game's 160 MiB (the heap table is neither the PS4's nor a known larger one)";
    }
    const u64 new_private = ps4 ? heap_private + extra : heap_private;
    const char* dmem_env = Env("BB_DMEM_MB");
    u64 dmem_mib = *dmem_env ? std::strtoull(dmem_env, nullptr, 10) : PoolPs4Mib;
    // runtime_memory.c's pool_size_bytes: out-of-range values give the PS4's 5056 MiB.
    if (dmem_mib < PoolPs4Mib || dmem_mib > 16384) dmem_mib = PoolPs4Mib;
    const u64 need = HeapsStart + new_private + heap_b + HeapsAfterB;
    if (!Dump && (dmem_mib == 0 || need > dmem_mib * Mib)) {
        std::snprintf(text, sizeof(text), "the game's 160 MiB (the heaps would need %llu of %llu MiB direct memory)",
                      static_cast<unsigned long long>(need / Mib), static_cast<unsigned long long>(dmem_mib));
        return text;
    }
    range = u32((mib - GameMib + 128) * Mib);
    const char* what = BbLanternEngineHooks::Install(Site, SiteCode.data(), SiteCode.size(), SiteCode.size(), SetRange, nullptr, no_slot,
                                                     {image_base + Site + SiteCode.size()});
    if (std::strcmp(what, "on") != 0) return what;
#ifndef BB_HOOK_SITE_DUMP
    // A data word (rodata: the loader sets the image's protection after bbgpu_patch_image). The catalog generator
    // prints the bytes the patchers write, and rodata is no code: nothing is written there.
    if (new_private != heap_private) Store<u64>(image_base + HeapTable, new_private);
#endif
    std::snprintf(text, sizeof(text), "%u MiB (the game's 160; graphics heap %llu MiB, %llu of %llu MiB direct memory)", mib,
                  static_cast<unsigned long long>(new_private / Mib), static_cast<unsigned long long>(need / Mib),
                  static_cast<unsigned long long>(dmem_mib));
    return text;
}
} // namespace GxRange

// ---- Own-world repair (Lantern Engine online_fixes.cpp OwnWorldRepair, kept_travel.h) ----
namespace OwnWorld {
constexpr u64 PlayerStep = 0x1939470, SaveWrite = 0x14ea560;
constexpr std::array<u8, 17> PlayerStepEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                                0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18};
constexpr std::array<u8, 17> SaveWriteEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                               0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};
constexpr u64 GameDataMan = 0x553b130, ReloadRules = 0x553d6d0, Transition = 0x5556678, HomeTypeHolder = 0x553b188,
              WorldChrMan = 0x553e878;
constexpr u64 HomeType = 4, RememberedType = 0xa4, GuestType = 0x8c, ReloadPhase = 0x84, TransitionOwnWorld = 0x1592;
constexpr i32 NoType = -1, OwnType = 0, OwnGreyType = 8;
constexpr int PhaseSummonedLoad = 3;

constexpr bool PhantomType(i32 type) {
    return type >= 0 && type < 14 && (0x3006u >> type & 1) != 0;
}
constexpr bool WrongTypeForOwnWorld(int phase, bool own_world, i32 remembered, i32 pending) {
    if (phase == PhaseSummonedLoad || !own_world) return false;
    return pending == NoType ? PhantomType(remembered) : PhantomType(pending);
}
constexpr i32 OwnWorldType(i32 home) {
    return home == OwnGreyType ? OwnGreyType : OwnType;
}
static_assert(PhantomType(1) && PhantomType(2) && PhantomType(12) && PhantomType(13) && !PhantomType(0) && !PhantomType(8));

std::atomic<int> repaired{0}, guarded{0};

/// The save write's entry: a phantom's type is not saved as this hunter's own.
std::uint32_t OnSaveWrite(void*, GuestRegsEx*) {
    const u64 data = Global(GameDataMan), rules = Global(ReloadRules), transition = Global(Transition), holder = Global(HomeTypeHolder);
    const u64 record = Read<u64>(data + 8);
    if (holder && runtime_memory_is_mapped(static_cast<uintptr_t>(holder + HomeType), 4)) {
        const i32 home = Load<i32>(holder + HomeType);
        if (PhantomType(home)) {
            Store<i32>(holder + HomeType, OwnWorldType(home));
            if (Say(guarded)) {
                std::printf("Lantern fixes: own world: a summoned guest's character type (%d) was about to be saved as this "
                            "hunter's own: saved as a normal hunter\n", home);
            }
        }
    }
    if (!record || !rules || !transition || Read<i32>(rules + ReloadPhase, PhaseSummonedLoad) == PhaseSummonedLoad ||
        !Read<u8>(transition + TransitionOwnWorld)) {
        return GUEST_HOOK_CONTINUE;
    }
    if (!runtime_memory_is_mapped(static_cast<uintptr_t>(record + RememberedType), 4) ||
        !runtime_memory_is_mapped(static_cast<uintptr_t>(data + GuestType), 4)) {
        return GUEST_HOOK_CONTINUE;
    }
    const i32 remembered = Load<i32>(record + RememberedType), pending = Load<i32>(data + GuestType);
    if (PhantomType(remembered)) {
        Store<i32>(record + RememberedType, OwnWorldType(Read<i32>(holder + HomeType, OwnType)));
        if (Say(guarded)) {
            std::printf("Lantern fixes: own world: type %d kept out of this save: this hunter is in its own world\n", remembered);
        }
    }
    if (PhantomType(pending)) Store<i32>(data + GuestType, NoType);
    return GUEST_HOOK_CONTINUE;
}

/// The player step's entry, before the hunter exists (a load): a save holding a phantom's type loads as a normal hunter.
std::uint32_t OnPlayerStep(void*, GuestRegsEx*) {
    if (Read<u64>(Global(WorldChrMan) + 0x60)) return GUEST_HOOK_CONTINUE;
    const u64 data = Global(GameDataMan), rules = Global(ReloadRules), transition = Global(Transition);
    const u64 record = Read<u64>(data + 8);
    if (!record || !rules || !transition) return GUEST_HOOK_CONTINUE;
    if (!runtime_memory_is_mapped(static_cast<uintptr_t>(record + RememberedType), 4) ||
        !runtime_memory_is_mapped(static_cast<uintptr_t>(data + GuestType), 4)) {
        return GUEST_HOOK_CONTINUE;
    }
    const i32 remembered = Load<i32>(record + RememberedType), pending = Load<i32>(data + GuestType);
    if (!WrongTypeForOwnWorld(Read<i32>(rules + ReloadPhase, PhaseSummonedLoad), Read<u8>(transition + TransitionOwnWorld) != 0,
                              remembered, pending)) {
        return GUEST_HOOK_CONTINUE;
    }
    const u64 holder = Global(HomeTypeHolder);
    const i32 type = OwnWorldType(Read<i32>(holder + HomeType, OwnType));
    if (holder && runtime_memory_is_mapped(static_cast<uintptr_t>(holder + HomeType), 4)) Store<i32>(holder + HomeType, type);
    Store<i32>(data + GuestType, type);
    if (Say(repaired)) {
        std::printf("Lantern fixes: own world: this hunter's save held a summoned guest's character type (%d, pending %d): "
                    "loading as a normal hunter (type %d)\n", remembered, pending, type);
    }
    return GUEST_HOOK_CONTINUE;
}

const char* Install(int& no_slot) {
    const char* asked = Env("BB_FIX_OWN_WORLD");
    if (!Dump) {
        if (asked[0] == '0') return "off (BB_FIX_OWN_WORLD=0)";
        const bool bbsc = std::strcmp(Env("BB_ONLINE"), "1") == 0 && Env("BB_BBSC")[0] == '1';
        if (bbsc && asked[0] != '1') return "off (BBSC seamless co-op swaps the restored type itself; BB_FIX_OWN_WORLD=1 installs it)";
    }
    if (!Matches(PlayerStep, PlayerStepEntry) || !Matches(SaveWrite, SaveWriteEntry)) return "off (the game's code there is not 1.09's)";
    if (!BbHookSites::Available(image_base + PlayerStep) || !BbHookSites::Available(image_base + SaveWrite)) {
        ++no_slot;
        return "inactive (no hook slot)";
    }
    const char* step = BbLanternEngineHooks::Install(PlayerStep, PlayerStepEntry.data(), PlayerStepEntry.size(), EntryLength, OnPlayerStep,
                                                     nullptr, no_slot);
    const char* save = BbLanternEngineHooks::Install(SaveWrite, SaveWriteEntry.data(), SaveWriteEntry.size(), EntryLength, OnSaveWrite,
                                                     nullptr, no_slot);
    return std::strcmp(step, save) == 0 ? step : "partly installed";
}
} // namespace OwnWorld

// ---- Main-jobs barrier: work stealing (Lantern Engine main_jobs_barrier.h, main_jobs_barrier_hook.cpp) ----
namespace Barrier {
/// GX's job barrier step (rdi: the participant). It pops its own deque (0xe47b60), steals one job when that is empty
/// (0xe47d20 at 0x21b9a13) and runs what it got. The caller (0x21b8790) loops on it while the barrier holds.
constexpr u64 Step = 0x21b9980;
constexpr std::array<u8, 17> StepEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                          0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18};
constexpr u64 Steal = 0xe47d20;
constexpr std::array<u8, 13> StealEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
constexpr u64 StepStealCall = 0x21b9a13;
constexpr std::array<u8, 5> StepStealCallBytes = {0xe8, 0x08, 0xe3, 0xc8, 0xfe};
constexpr u64 BarrierStepCall = 0x21b8790;
constexpr std::array<u8, 8> BarrierStepCallBytes = {0x48, 0x8b, 0x3b, 0xe8, 0xe8, 0x11, 0x00, 0x00};
/// The participant: its job system (+0x8), its deque (+0x18) and that deque's count (+0x38), its index (+0xa0), 0x530
/// bytes each; the system: the participants (+0x0) and their count (+0x8).
constexpr u64 System = 0x8, Deque = 0x18, DequeCount = 0x38, Index = 0xa0, ParticipantBytes = 0x530;
constexpr u64 Participants = 0x0, Count = 0x8;
constexpr u32 MostParticipants = 64;

enum class Check : u8 { Ok, NoSystem, NoParticipants, CountOutOfRange, NotInArray, NotOnBoundary, IndexDiffers };
struct Shape {
    u64 self = 0, system = 0, base = 0;
    u32 count = 0, index = 0;
};

u64 Load64(u64 at) {
    return __atomic_load_n(reinterpret_cast<const u64*>(at), __ATOMIC_RELAXED);
}
u32 Load32(u64 at) {
    return __atomic_load_n(reinterpret_cast<const u32*>(at), __ATOMIC_RELAXED);
}

Shape ReadShape(u64 self) {
    Shape s;
    s.self = self;
    s.system = Load64(self + System);
    if (!Plausible(s.system)) {
        s.system = 0;
        return s;
    }
    s.base = Load64(s.system + Participants);
    s.count = Load32(s.system + Count);
    s.index = Load32(self + Index);
    return s;
}

Check CheckShape(const Shape& s) {
    if (!s.system) return Check::NoSystem;
    if (!s.base) return Check::NoParticipants;
    if (s.count == 0 || s.count > MostParticipants) return Check::CountOutOfRange;
    if (s.self < s.base || s.self - s.base >= u64(s.count) * ParticipantBytes) return Check::NotInArray;
    if ((s.self - s.base) % ParticipantBytes != 0) return Check::NotOnBoundary;
    if (u64(s.index) != (s.self - s.base) / ParticipantBytes) return Check::IndexDiffers;
    return Check::Ok;
}

const char* Describe(Check check) {
    switch (check) {
    case Check::Ok: return "ok";
    case Check::NoSystem: return "no job system";
    case Check::NoParticipants: return "no participant array";
    case Check::CountOutOfRange: return "participant count out of range";
    case Check::NotInArray: return "caller not in the participant array";
    case Check::NotOnBoundary: return "caller not on a participant boundary";
    case Check::IndexDiffers: return "participant index differs from its place";
    }
    return "unknown";
}

std::atomic<bool> on{false};
std::atomic<bool> refused{false};
std::atomic<u64> steps{0}, took{0};
/// Set while this thread runs the game's own step from the callback: the nested entry continues into the game's code.
thread_local bool inside = false;

void Refuse(const Shape& s, Check check) {
    on.store(false, std::memory_order_relaxed);
    if (refused.exchange(true, std::memory_order_relaxed)) return;
    std::printf("Lantern engine: main jobs barrier off for this session, the game's step runs: %s (participant %#llx, system %#llx, "
                "array %#llx, count %u, index %u)\n",
                Describe(check), static_cast<unsigned long long>(s.self), static_cast<unsigned long long>(s.system),
                static_cast<unsigned long long>(s.base), s.count, s.index);
}

/// The other participants' deques, from a place that differs per call, until one job comes over (or our deque has some).
bool SweepOthers(u64 self) {
    u64 system = Load64(self + System);
    u32 count = Load32(system + Count);
    if (count == 0) return false;
    const u32 start = u32((u64(Load32(self + Index)) + BbCpu::Cycles()) % count);
    const u64 own = self + Deque;
    for (u32 i = 0; i < count;) {
        const u64 at = Load64(system + Participants) + u64((start + i) % count) * ParticipantBytes;
        if (at != self) {
            const std::uint64_t args[2] = {at + Deque, own};
            const bool stole = (guest_cpu_call(static_cast<uintptr_t>(image_base + Steal), 2, args) & 0xff) != 0;
            if (stole || Load64(self + DequeCount) != 0) return true;
            system = Load64(self + System);
        }
        ++i;
        count = Load32(system + Count);
    }
    return false;
}

/// The step's entry: the game's step, then a sweep of the others' deques when ours is empty; returns for the game's step.
std::uint32_t OnStep(void*, GuestRegsEx* r) {
    if (inside || !on.load(std::memory_order_acquire)) return GUEST_HOOK_CONTINUE;
    const u64 self = r->gpr[GUEST_RDI];
    if (!Plausible(self)) return GUEST_HOOK_CONTINUE;
    const Shape shape = ReadShape(self);
    const Check check = CheckShape(shape);
    if (check != Check::Ok) {
        Refuse(shape, check);
        return GUEST_HOOK_CONTINUE;
    }
    const bool was = inside;
    inside = true;
    const std::uint64_t args[1] = {self};
    guest_cpu_call(static_cast<uintptr_t>(image_base + Step), 1, args);
    inside = was;
    const u64 n = steps.fetch_add(1, std::memory_order_relaxed) + 1;
    if (Load64(self + DequeCount) == 0 && SweepOthers(self)) took.fetch_add(1, std::memory_order_relaxed);
    if ((n & ((u64(1) << 20) - 1)) == 0) {
        std::printf("Lantern engine: main jobs barrier: %llu steps, %llu took the GX workers' queued jobs\n",
                    static_cast<unsigned long long>(n), static_cast<unsigned long long>(took.load(std::memory_order_relaxed)));
    }
    r->gpr[GUEST_RAX] = 0;
    return GUEST_HOOK_RETURN;
}

const char* Install(int& no_slot) {
    if (!On("BB_MAIN_JOBS_BARRIER")) return "off (BB_MAIN_JOBS_BARRIER=1 turns it on)";
    if (!Matches(Steal, StealEntry) || !Matches(StepStealCall, StepStealCallBytes) || !Matches(BarrierStepCall, BarrierStepCallBytes)) {
        return "off (GX's job barrier is not 1.09's)";
    }
    const char* what = BbLanternEngineHooks::Install(Step, StepEntry.data(), StepEntry.size(), EntryLength, OnStep, nullptr, no_slot);
    if (std::strcmp(what, "on") == 0) on.store(true, std::memory_order_release);
    return what;
}
} // namespace Barrier

// ---- Main-jobs lock (Lantern Engine main_jobs.cpp OnLock / TakeLock, job_lock.h) ----
namespace JobLock {
constexpr u64 Lock = 0x20368c0;
constexpr std::array<u8, 14> LockEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x49, 0x89, 0xfe};
/// The bodies whose protocol the hook follows (FNV-1a 64 of their bytes, Lantern's kBodies): Lock, TryLock, Unlock.
struct Body {
    u64 start, end, hash;
};
constexpr Body Bodies[] = {
    {0x20368c0, 0x20369a8, 0xd42072c375950c3dull},
    {0x20369b0, 0x2036a37, 0x29a3d110e9f8030eull},
    {0x2036a40, 0x2036ad4, 0xe9182e976eb081f7ull},
};
constexpr u64 SelfStub = 0x2bbfe78, WaitSemaStub = 0x2bbec78, Panic = 0x20b55b0, PanicFile = 0x493b017, PanicText = 0x493b0cb;
constexpr i32 PanicLine = 0xa9;
constexpr u64 MutexVtables[] = {0x53a19b0, 0x53aed80, 0x53b1ab0};
/// The adaptive mutex: its spin budget in counter ticks (+0x8, i32), its semaphore (+0x10), its word (+0x18: the
/// owner's thread handle in the low 40 bits, the sleepers counted above).
constexpr u64 MutexBudget = 0x8, MutexSema = 0x10, MutexWord = 0x18;
constexpr u64 OwnerMask = 0xffffffffffull, SleepersMask = ~OwnerMask, OneSleeper = OwnerMask + 1;

u64 BodyHash(const Body& b) {
    u64 h = 0xcbf29ce484222325ull;
    for (u64 at = b.start; at < b.end; ++at) h = (h ^ Load<u8>(image_base + at)) * 0x100000001b3ull;
    return h;
}

enum Counter : u8 { First, Again, Spun, Slept, Passed, Counters };
struct Tally {
    std::array<u64, Counters> n{};
    u32 since = 0;
};
std::array<std::atomic<u64>, Counters> totals{};
std::atomic<long long> last_report{0};
thread_local Tally tally;
thread_local u64 self_handle = 0;

void Publish(Tally& t) {
    for (std::size_t i = 0; i < Counters; ++i) {
        if (t.n[i]) totals[i].fetch_add(t.n[i], std::memory_order_relaxed);
        t.n[i] = 0;
    }
    t.since = 0;
    const long long now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    long long last = last_report.load(std::memory_order_relaxed);
    if (now - last >= 60 && last_report.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
        std::printf("Lantern engine: job lock: %llu taken at once, %llu re-taken by their owner, %llu after spinning, %llu after "
                    "sleeping, %llu left to the game's lock (not an adaptive mutex)\n",
                    static_cast<unsigned long long>(totals[First].load()), static_cast<unsigned long long>(totals[Again].load()),
                    static_cast<unsigned long long>(totals[Spun].load()), static_cast<unsigned long long>(totals[Slept].load()),
                    static_cast<unsigned long long>(totals[Passed].load()));
    }
}
void CountOne(Counter c) {
    Tally& t = tally;
    ++t.n[c];
    if (++t.since >= 4096) Publish(t);
}

/// This thread's handle (the game's scePthreadSelf through its import stub; it never changes for a thread).
u64 Self() {
    if (!self_handle) self_handle = guest_cpu_call(static_cast<uintptr_t>(image_base + SelfStub), 0, nullptr);
    return self_handle;
}

bool IsAdaptiveMutex(u64 m) {
    if (!Plausible(m)) return false;
    const u64 vtable = Load<u64>(m);
    for (const u64 v : MutexVtables) {
        if (vtable == image_base + v) return true;
    }
    return false;
}

/// The game's wait on the mutex's semaphore (count 1, no timeout); a failure is the game's own panic.
void Sleep(u64 m) {
    const std::uint64_t args[3] = {Load<u64>(m + MutexSema), 1, 0};
    const i32 result = i32(guest_cpu_call(static_cast<uintptr_t>(image_base + WaitSemaStub), 3, args));
    if (result != 0) {
        const std::uint64_t panic[3] = {image_base + PanicFile, u64(PanicLine), image_base + PanicText};
        guest_cpu_call(static_cast<uintptr_t>(image_base + Panic), 3, panic);
    }
}

/// The game's protocol (an owner of 0 or this thread takes the word; within the budget wait; past it count in as a
/// sleeper and wait on the semaphore), but the wait reads the word and swaps only to take it or to count in.
Counter TakeLock(u64 m, u64 self) {
    u64* word = reinterpret_cast<u64*>(m + MutexWord);
    u64 old = __atomic_load_n(word, __ATOMIC_RELAXED);
    u64 start = 0;
    bool timed = false;
    for (;;) {
        const bool within = !timed || guest_cpu_tsc() < start + u64(std::int64_t(Load<i32>(m + MutexBudget)));
        for (;;) {
            const u64 owner = old & OwnerMask;
            u64 want;
            bool count_in = false;
            if (owner == 0 || owner == self) {
                want = (old & SleepersMask) | self;
            } else if (within) {
                break; // watch the word
            } else {
                want = old + OneSleeper;
                count_in = true;
            }
            const u64 seen = old;
            if (!__atomic_compare_exchange_n(word, &old, want, true, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
            if (count_in) {
                Sleep(m);
                return Slept;
            }
            return timed ? Spun : (seen & OwnerMask) == self ? Again : First;
        }
        if (!timed) {
            start = guest_cpu_tsc();
            timed = true;
            continue;
        }
        BbCpu::Pause();
        old = __atomic_load_n(word, __ATOMIC_RELAXED);
    }
}

/// The lock's entry (rdi: the mutex): an adaptive mutex is taken here and the game's lock returns 0.
std::uint32_t OnLock(void*, GuestRegsEx* r) {
    const u64 m = r->gpr[GUEST_RDI];
    if (!IsAdaptiveMutex(m)) {
        CountOne(Passed);
        return GUEST_HOOK_CONTINUE;
    }
    // A handle of 0 (no answer) or above 40 bits (it would never match the masked owner, runtime_thread.c keeps them
    // below): the game's own lock.
    const u64 self = Self();
    if (self == 0 || self > OwnerMask) {
        CountOne(Passed);
        return GUEST_HOOK_CONTINUE;
    }
    CountOne(TakeLock(m, self));
    r->gpr[GUEST_RAX] = 0;
    return GUEST_HOOK_RETURN;
}

const char* Install(int& no_slot) {
    if (!On("BB_JOB_LOCK")) return "off (BB_JOB_LOCK=1 turns it on)";
    for (const Body& b : Bodies) {
        if (b.end > image_size || BodyHash(b) != b.hash) return "off (the job lock's code is not 1.09's)";
    }
    return BbLanternEngineHooks::Install(Lock, LockEntry.data(), LockEntry.size(), EntryLength, OnLock, nullptr, no_slot);
}
} // namespace JobLock

// ---- Camera timing (Lantern Engine camera_timing.cpp) ----
namespace CameraTiming {
enum class Take : u8 {
    Rate,  ///< xmm[n] lane 0 is the rate
    Rates, ///< xmm[n] holds the rate in its four lanes (lane 0 scaled, broadcast)
    Step,  ///< xmm[n] lane 0 is multiplied by the rate at [r13 + field] next: scaled by its ratio
    Load,  ///< `vmovss xmm10, [r13 + field]` (9 bytes): loads the scaled rate instead, then the next instruction
};
struct Site {
    u64 offset;
    Take take;
    unsigned xmm;
    u64 field;
    std::size_t length; ///< the instruction at the site
    std::array<u8, 21> code; ///< Lantern's checked bytes (hook_entries.h), zero-padded
    std::size_t check;
};
constexpr Site Sites[] = {
    {0x143ae7e, Take::Rate, 4, 0, 4,
     {0xc5, 0xf2, 0x5c, 0xca, 0xc5, 0xf2, 0x59, 0xcc, 0xc5, 0xea, 0x58, 0xc9, 0xc4, 0xc1, 0x7a, 0x11, 0x8d, 0x88, 0x01, 0x00, 0x00}, 21},
    {0x143baa0, Take::Rates, 3, 0, 4,
     {0xc5, 0xe8, 0x59, 0xd3, 0xc5, 0xd8, 0x58, 0xe2, 0xc4, 0xc1, 0x78, 0x29, 0xa5, 0x90, 0x00, 0x00, 0x00}, 17},
    {0x143c30f, Take::Load, 10, 0x240, 9,
     {0xc4, 0x41, 0x7a, 0x10, 0x95, 0x40, 0x02, 0x00, 0x00, 0xc4, 0xc1, 0x2a, 0x59, 0xc3}, 14},
    {0x143c78d, Take::Rate, 5, 0, 4,
     {0xc5, 0xea, 0x5c, 0xe3, 0xc5, 0xf8, 0x50, 0xcc, 0xc1, 0xe1, 0x1f, 0x81, 0xc9, 0xdb, 0x0f, 0x49, 0x40}, 17},
    {0x143cef0, Take::Step, 0, 0x1a8, 9,
     {0xc4, 0xc1, 0x7a, 0x59, 0x85, 0xa8, 0x01, 0x00, 0x00, 0xc5, 0xf2, 0x58, 0xc0, 0xc5, 0xf8, 0x50, 0xc0}, 17},
    {0x143e7ef, Take::Rates, 1, 0, 4,
     {0xc5, 0xf8, 0x59, 0xc1, 0xc5, 0xd8, 0x58, 0xc0, 0xc5, 0xf8, 0x28, 0xa5, 0xb0, 0xfd, 0xff, 0xff}, 16},
    {0x143f97e, Take::Step, 0, 0x23c, 9,
     {0xc4, 0xc1, 0x7a, 0x59, 0x85, 0x3c, 0x02, 0x00, 0x00, 0xc5, 0xda, 0x58, 0xd0, 0xc5, 0xfa, 0x11, 0x95, 0xc8, 0xfd, 0xff, 0xff}, 21},
    {0x143fa9f, Take::Step, 1, 0x23c, 9,
     {0xc4, 0xc1, 0x72, 0x59, 0x8d, 0x3c, 0x02, 0x00, 0x00, 0xc5, 0xda, 0x58, 0xc9, 0xc5, 0xf8, 0x2e, 0xc1}, 17},
};
/// Lantern's LockDone site (its swap's restore; not needed with the Load slot): checked as part of the 1.09 code.
constexpr u64 LockDone = 0x143c31d;
constexpr std::array<u8, 16> LockDoneCode = {0xc5, 0x92, 0x58, 0xc0, 0xc5, 0xf8, 0x50, 0xc0, 0xc1, 0xe0, 0x1f, 0x0d, 0xdb, 0x0f, 0x49, 0x40};
constexpr float GameStep = 1.0f / 30.0f;

/// A blend rate per 30 FPS frame, for this frame's time.
float ForFrame(float rate) {
    if (!(rate > 0.0f) || rate >= 1.0f) return rate;
    const float frame = BbFrameRate::StepTime();
    if (!(frame > 0.0f) || frame >= GameStep) return rate;
    return 1.0f - std::pow(1.0f - rate, frame / GameStep);
}

std::uint32_t Apply(void* context, GuestRegsEx* r) {
    const Site& s = *static_cast<const Site*>(context);
    switch (s.take) {
    case Take::Rate: SetLane(r, s.xmm, 0, ForFrame(Lane(r, s.xmm))); break;
    case Take::Rates: {
        const float v = ForFrame(Lane(r, s.xmm));
        for (unsigned lane = 0; lane < 4; ++lane) SetLane(r, s.xmm, lane, v);
        break;
    }
    case Take::Step: {
        const float field = Load<float>(r->gpr[GUEST_R13] + s.field);
        if (field > 0.0f) SetLane(r, s.xmm, 0, Lane(r, s.xmm) * (ForFrame(field) / field));
        break;
    }
    case Take::Load: {
        const float v = ForFrame(Load<float>(r->gpr[GUEST_R13] + s.field));
        std::memset(r->ymm[s.xmm], 0, sizeof(r->ymm[s.xmm])); // a VEX scalar load clears the rest of the register
        SetLane(r, s.xmm, 0, v);
        r->rip = image_base + s.offset + s.length;
        return GUEST_HOOK_JUMP;
    }
    }
    return GUEST_HOOK_CONTINUE;
}

const char* Install(int& no_slot) {
    if (!On("BB_CAMERA_TIMING")) return "off (BB_CAMERA_TIMING=1 turns it on)";
    if (!Dump && !BbFrameRate::Unlocked()) return "off (the frame rate hooks are off)";
    if (!Matches(LockDone, LockDoneCode)) return "off (the camera's code is not 1.09's)";
    for (const Site& s : Sites) {
        if (!Matches(s.offset, s.code.data(), s.check)) return "off (the camera's code is not 1.09's)";
    }
    for (const Site& s : Sites) {
        if (!BbHookSites::Available(image_base + s.offset)) {
            ++no_slot;
            return "inactive (no hook slots)"; // all or none
        }
    }
    int set = 0;
    for (const Site& s : Sites) {
        const bool load = s.take == Take::Load;
        const u64 next = image_base + s.offset + s.length;
        if (load ? BbHookSites::Slot(image_base + s.offset, image_base, s.length, Apply, const_cast<Site*>(&s), {next})
                 : BbHookSites::Slot(image_base + s.offset, image_base, s.length, Apply, const_cast<Site*>(&s))) {
            ++set;
        }
    }
    return set == int(std::size(Sites)) ? "on" : "partly installed";
}
} // namespace CameraTiming

// ---- Effect timing (Lantern Engine effect_timing.cpp; diagnostics) ----
namespace EffectTiming {
/// The status-effect advance (rdi: the character, xmm0: the step). Lantern: 0x1cbc980 (an eboot vaddr).
constexpr u64 Advance = 0x18bc980;
constexpr std::array<u8, 17> AdvanceEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                             0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x58};
struct Caller {
    u64 calls = 0;
    double seconds = 0;
    std::unordered_set<u64> chrs;
};
std::mutex mutex;
std::unordered_map<u64, Caller> callers;
std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();

std::uint32_t OnAdvance(void*, GuestRegsEx* r) {
    const float dt = Lane(r, 0);
    const u64 chr = r->gpr[GUEST_RDI];
    const u64 ret = Read<u64>(r->gpr[GUEST_RSP]);
    const u64 site = ret > image_base && ret < image_base + image_size ? ret - image_base : 0;
    std::lock_guard<std::mutex> lock(mutex);
    Caller& caller = callers[site];
    ++caller.calls;
    caller.seconds += dt;
    caller.chrs.insert(chr);
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(now - since).count();
    if (elapsed >= 10.0) {
        for (const auto& [at, c] : callers) {
            const double chrs = double(c.chrs.size());
            std::printf("Lantern diagnostics: effect timing: from +%#llx, %.1f updates a second per character, %.2f s of effect time a "
                        "second per character (%zu characters, %.4f s a step)\n",
                        static_cast<unsigned long long>(at), double(c.calls) / chrs / elapsed, c.seconds / chrs / elapsed,
                        c.chrs.size(), c.calls ? c.seconds / double(c.calls) : 0.0);
        }
        callers.clear();
        since = now;
    }
    return GUEST_HOOK_CONTINUE;
}

const char* Install(int& no_slot) {
    if (!On("BB_EFFECT_TIMING")) return "off";
    return BbLanternEngineHooks::Install(Advance, AdvanceEntry.data(), AdvanceEntry.size(), EntryLength, OnAdvance, nullptr, no_slot);
}
} // namespace EffectTiming

// ---- Ground trace (Lantern Engine ground_trace.cpp; diagnostics) ----
namespace GroundTrace {
/// The ground probe (rdi: the character's proxy, rsi: the step, its time at +8).
constexpr u64 Probe = 0x1a4a730;
constexpr std::array<u8, 20> ProbeEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                           0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xe8, 0x09, 0x00, 0x00};
constexpr u64 WorldChrMan = 0x553e878;
constexpr u32 MaxLines = 40000;

std::atomic<u32> lines{0};
const auto start = std::chrono::steady_clock::now();
std::mutex mutex;
float last_y = 0.0f;
u64 last_proxy = 0;

std::uint32_t OnProbe(void*, GuestRegsEx* r) {
    const u64 proxy = r->gpr[GUEST_RDI], step = r->gpr[GUEST_RSI];
    const u64 local = Read<u64>(Global(WorldChrMan) + 0x60);
    if (!proxy || !local || Read<u64>(proxy + 8) != local) return GUEST_HOOK_CONTINUE;
    std::lock_guard<std::mutex> lock(mutex);
    const float x = Read<float>(proxy + 0x1e0), y = Read<float>(proxy + 0x1e4), z = Read<float>(proxy + 0x1e8);
    if (proxy == last_proxy && std::fabs(y - last_y) < 1e-5f && std::fabs(Read<float>(proxy + 0x1a4)) < 1e-5f) {
        const float vx = Read<float>(proxy + 0x250), vz = Read<float>(proxy + 0x258);
        if (vx * vx + vz * vz < 1e-6f) return GUEST_HOOK_CONTINUE;
    }
    last_proxy = proxy;
    last_y = y;
    const u32 n = lines.fetch_add(1, std::memory_order_relaxed);
    if (n >= MaxLines) {
        if (n == MaxLines) std::printf("Lantern diagnostics: ground trace: %u lines written; the rest of the session is not traced\n", MaxLines);
        return GUEST_HOOK_CONTINUE;
    }
    const u64 display = Read<u64>(Read<u64>(proxy + 0x218) + 0x38);
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("Ground: t %.4f dt %.5f pos %.4f %.4f %.4f snap %.4f move %.4f shown %.4f vel %.3f %.3f %.3f "
                "slide %.3f %.3f %.3f slope %.1f flag %u grounded %u touched %u riding %u radius %.3f reach %.3f %.3f w %.3f\n",
                t, double(Read<float>(step + 8)), double(x), double(y), double(z), double(Read<float>(proxy + 0x274)),
                double(Read<float>(proxy + 0x2e4)), display ? double(Read<float>(display + 0x74)) : -9999.0,
                double(Read<float>(proxy + 0x250)), double(Read<float>(proxy + 0x254)), double(Read<float>(proxy + 0x258)),
                double(Read<float>(proxy + 0x1a0)), double(Read<float>(proxy + 0x1a4)), double(Read<float>(proxy + 0x1a8)),
                double(Read<float>(proxy + 0x1bc)), unsigned(Read<u8>(proxy + 0x1b8)), unsigned(Read<u8>(proxy + 0x212)),
                unsigned(Read<u8>(proxy + 0x321)), unsigned(Read<u8>(proxy + 0x328)), double(Read<float>(proxy + 0x358)),
                double(Read<float>(proxy + 0x294)), double(Read<float>(proxy + 0x298)), double(Read<float>(proxy + 0x31c)));
    return GUEST_HOOK_CONTINUE;
}

const char* Install(int& no_slot) {
    if (!On("BB_GROUND_TRACE")) return "off";
    return BbLanternEngineHooks::Install(Probe, ProbeEntry.data(), ProbeEntry.size(), EntryLength, OnProbe, nullptr, no_slot);
}
} // namespace GroundTrace
} // namespace

void PatchImage(unsigned char* image, std::uint64_t size) {
    image_base = reinterpret_cast<u64>(image);
    image_size = size;
    if (size < 0x5600000) return;
    int no_slot = 0;
    const char* gx = GxRange::Install(no_slot);
    const char* own = OwnWorld::Install(no_slot);
    const char* barrier = Barrier::Install(no_slot);
    const char* lock = JobLock::Install(no_slot);
    const char* camera = CameraTiming::Install(no_slot);
    const char* effects = EffectTiming::Install(no_slot);
    const char* ground = GroundTrace::Install(no_slot);
    std::printf("Lantern engine hooks: GX range allocator %s; own-world type repair %s; main jobs barrier %s; job lock %s; camera "
                "timing %s; effect timing %s; ground trace %s%s\n",
                gx, own, barrier, lock, camera, effects, ground,
                no_slot ? " (the libbbaot.so predates these hook sites: rebuild it with a newer Rebuild Tool)" : "");
}
} // namespace BbLanternEngineHooks
