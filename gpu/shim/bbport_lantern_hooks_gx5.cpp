// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: hooks of Lantern Engine's GX stage 5 (gpu/shim/engine/gx_records.cpp, gx_draws.cpp, GPL-3.0-or-later; S3-32),
// as native hook slots of the recompiled units (bbport_hook_sites.h): nothing is written into the game's code, each hook
// is a slot callback, every site is checked byte for byte against the 1.09 eboot and, without a slot (a libbbaot.so made
// by an older Rebuild Tool), the part stays off with a log line. The draw methods and Gnm writers the records ride on are
// in bbport_lantern_hooks_gx_native.cpp (stage 3's sites); the catalog of this file's sites is
// tools/recomp/variants/hooks-gx5.txt, made by running this patcher built with BB_HOOK_SITE_DUMP (variants/gen_gx5.cpp,
// whose header has the command: every site is declared there whatever the switches say).
//
// - GX's bind (0x26bc320; rdi its bind state, rsi the context, rdx the pending state; Lantern kBind): observed at its
//   entry (BB_GX_NATIVE=1 or 2). GX's bind keeps the draw's spill words (the inputs that do not fit the user data
//   registers), the copy of its shared block and the vertex table in the bind state; the record (gx/gx_records.cpp)
//   reads them there when the draw's packet is written. (Lantern's own bind, gx_draws.cpp, replaces this function and
//   keeps the same state; it is not ported, see gx5.md.)
#include "bbport_lantern_hooks_gx5.h"
#include "bbport_hook_sites.h"
#include "gx/gx_records.h"
#include "../../src/guest_cpu.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace BbLanternGx5 {
namespace {
using u64 = std::uint64_t;
using u8 = std::uint8_t;

u64 image_base = 0;
u64 image_size = 0;

bool Matches(u64 offset, const u8* code, std::size_t length) {
    return offset + length <= image_size && std::memcmp(reinterpret_cast<const void*>(image_base + offset), code, length) == 0;
}
/// The value of a switch: its first character, or `fallback` when it is not set.
char Switch(const char* name, char fallback = '0') {
    const char* v = std::getenv(name);
    return v && v[0] ? v[0] : fallback;
}

// ---- GX's bind (Lantern gx_records.cpp / gx_draws.cpp kBind) ----
namespace Bind {
constexpr u64 Entry = 0x26bc320;
/// push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx; sub rsp, 0x128 (Lantern kGxDrawsBindEntry)
constexpr std::array<u8, 20> EntryCode = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                          0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x28, 0x01, 0x00, 0x00};

std::uint32_t OnEntry(void*, GuestRegsEx* r) {
    if (BbEngine::GxRecords::On()) BbEngine::GxRecords::NoteBound(r->gpr[GUEST_RDI]);
    return GUEST_HOOK_CONTINUE;
}

const char* Install(int& no_slot) {
    if (!Matches(Entry, EntryCode.data(), EntryCode.size())) return "off (GX's bind is not 1.09's)";
    if (!BbHookSites::Available(image_base + Entry)) {
        ++no_slot;
        return "inactive (no hook slot)";
    }
    return BbHookSites::Slot(image_base + Entry, image_base, 6, OnEntry, nullptr) ? "on" : "not installed";
}
} // namespace Bind
} // namespace

void PatchImage(unsigned char* image, std::uint64_t size) {
    image_base = reinterpret_cast<u64>(image);
    image_size = size;
    if (size < 0x5600000) return;
#ifdef BB_HOOK_SITE_DUMP
    constexpr bool every_site = true; // the catalog generator: every site, whatever the switches
#else
    constexpr bool every_site = false;
#endif
    const char native = Switch("BB_GX_NATIVE");
    const bool want_bind = every_site || ((native == '1' || native == '2') && BbEngine::GxRecords::On());
    if (!want_bind) return;
    int no_slot = 0;
    const char* bind = Bind::Install(no_slot);
    std::printf("Lantern GX stage 5: GX's bind (BB_GX_NATIVE=%c) %s%s\n", native, bind,
                no_slot ? " (the libbbaot.so predates this hook site: rebuild it with a newer Rebuild Tool)" : "");
}
} // namespace BbLanternGx5
