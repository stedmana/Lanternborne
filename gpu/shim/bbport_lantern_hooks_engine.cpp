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
    const u64 dmem_mib = *dmem_env ? std::strtoull(dmem_env, nullptr, 10) : PoolPs4Mib;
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

} // namespace

void PatchImage(unsigned char* image, std::uint64_t size) {
    image_base = reinterpret_cast<u64>(image);
    image_size = size;
    if (size < 0x5600000) return;
    int no_slot = 0;
    const char* gx = GxRange::Install(no_slot);
    const char* own = OwnWorld::Install(no_slot);
    std::printf("Lantern engine hooks: GX range allocator %s; own-world type repair %s%s\n",
                gx, own,
                no_slot ? " (the libbbaot.so predates these hook sites: rebuild it with a newer Rebuild Tool)" : "");
}
} // namespace BbLanternEngineHooks
