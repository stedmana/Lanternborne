// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the hooks of Lantern Engine's GX native path (gpu/shim/engine/gx_*.cpp, GPL-3.0-or-later; S3-32 / S1-F76) as
// native hook slots of the recompiled units (bbport_hook_sites.h). Lantern writes entry jumps into the game's code; here
// nothing is written: each hook is a slot callback. Every site is checked byte for byte against the 1.09 eboot, and
// without a slot (a libbbaot.so made by an older Rebuild Tool) the part stays off with a log line.
//
// The catalog of these sites is tools/recomp/variants/hooks-gx-native.txt (a file of its own, so the other patchers'
// generated hooks-patchers.txt is untouched). It is what this file declares when built with BB_HOOK_SITE_DUMP, where
// every site is declared whatever the switches say: see that file's header for the command.
//
// Parts (all off by default on Android: Lantern measured no FPS gain from them yet):
// - Upload pool (Lantern gx_objects.cpp OnUploadPool): an entry slot at 0x26a9b50, where GX's device makes the pool of
//   its upload heap (rdx: the arena, ecx: its size). Every renamed constant buffer, Map rename and ring allocation of GX
//   lives in that arena. Installed for ring constants (BB_RING_CONSTANTS=1 or 2, S3-28): the rasterizer copies constant
//   buffers in the arena without the read tracking (gx/ring_constants.h, Rasterizer::CollectRingBindings).
#include "bbport_lantern_hooks_gx_native.h"
#include "bbport_hook_sites.h"
#include "gx/gx_objects.h"
#include "../../src/guest_cpu.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace BbLanternGx {
namespace {
using u64 = std::uint64_t;
using u8 = std::uint8_t;

u64 image_base = 0;
u64 image_size = 0;

bool Matches(u64 offset, const u8* code, std::size_t length) {
    return offset + length <= image_size && std::memcmp(reinterpret_cast<const void*>(image_base + offset), code, length) == 0;
}
template <std::size_t N> bool Matches(u64 offset, const std::array<u8, N>& code) {
    return Matches(offset, code.data(), N);
}
/// The value of a switch: its first character, or `fallback` when it is not set.
char Switch(const char* name, char fallback = '0') {
    const char* v = std::getenv(name);
    return v && v[0] ? v[0] : fallback;
}

/// Sets `fn` at a checked site: "on", or why not. `no_slot` counts the sites the library has no slot for.
const char* Install(u64 offset, const u8* code, std::size_t length, std::size_t slot_length, GuestHookEx fn, void* context,
                    int& no_slot) {
    if (!Matches(offset, code, length)) return "off (the game's code there is not 1.09's)";
    if (!BbHookSites::Available(image_base + offset)) {
        ++no_slot;
        return "inactive (no hook slot)";
    }
    return BbHookSites::Slot(image_base + offset, image_base, slot_length, fn, context) ? "on" : "not installed";
}

// ---- Upload pool (Lantern Engine gx_objects.cpp OnUploadPool) ----
namespace UploadPool {
constexpr u64 Entry = 0x26a9b50;
/// push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx; push rax (Lantern kGxObjectsUploadPoolEntry)
constexpr std::array<u8, 14> EntryCode = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50};
/// then: mov r12, rcx; mov rbx, rdi; mov r15d, edx (the size in rcx, the arena in rdx)
constexpr std::array<u8, 9> ArgsCode = {0x49, 0x89, 0xcc, 0x48, 0x89, 0xfb, 0x41, 0x89, 0xd7};

std::uint32_t OnEntry(void*, GuestRegsEx* r) {
    const u64 base = r->gpr[GUEST_RDX], bytes = r->gpr[GUEST_RCX] & 0xffffffff;
    BbEngine::GxObjects::NoteUploadArena(base, bytes);
    std::printf("GX buffers: the upload pool takes %#llx, %llu bytes\n", static_cast<unsigned long long>(base),
                static_cast<unsigned long long>(bytes));
    return GUEST_HOOK_CONTINUE;
}

const char* Install(int& no_slot) {
    if (!Matches(Entry + EntryCode.size(), ArgsCode)) return "off (the upload pool is not 1.09's)";
    return BbLanternGx::Install(Entry, EntryCode.data(), EntryCode.size(), 6, OnEntry, nullptr, no_slot);
}
} // namespace UploadPool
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
    int no_slot = 0;
    const char ring = Switch("BB_RING_CONSTANTS");
    const bool want_ring = ring == '1' || ring == '2';
    const char* pool = every_site || want_ring ? UploadPool::Install(no_slot) : "off";
    std::printf("Lantern GX: upload pool %s (ring constants: BB_RING_CONSTANTS=%c)%s\n", pool, want_ring ? ring : '0',
                no_slot ? " (the libbbaot.so predates these hook sites: rebuild it with a newer Rebuild Tool)" : "");
}
} // namespace BbLanternGx
