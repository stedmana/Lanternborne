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
// - Trace (Lantern gx_trace.cpp, BB_GX_TRACE=1; observation and comparison only): entry slots at GX's nine draw and
//   dispatch methods (0x21695c0 .. 0x2169ba0: rdi the context, rsi its pending state, edx the count) keep what the
//   draw has pending. Lantern then stamps the record its native Gnm draw writers write (BB_NATIVE_CALLS, S4-18); here
//   observe-only slots inside the game's own three Gnm draw writers (drawIndexAuto 0x10741b0, drawIndex 0x1074360,
//   drawIndexOffset 0x1074420), after their room check, stamp the draw packet's address (rax) with its index count
//   (r14d). liverpool.cpp checks every draw packet at that address against it (count, index address and type,
//   targets, depth, viewport, programs, the user-data registers of sampled draws), and the rasterizer the draw's
//   resources against GX's slots. A report every 10 s.
#include "bbport_lantern_hooks_gx_native.h"
#include "bbport_hook_sites.h"
#include "gx/gx_objects.h"
#include "gx/gx_trace.h"
#include "../../src/guest_cpu.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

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

// ---- GX's draw and dispatch methods (Lantern Engine gx_trace.cpp OnMethod) ----
namespace Methods {
using BbEngine::GxTrace::kMethods;
constexpr u64 Offsets[kMethods] = {0x21695c0, 0x2169640, 0x21696c0, 0x2169780, 0x2169840,
                                   0x2169900, 0x21699d0, 0x2169ab0, 0x2169ba0};
/// push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx; push rax (Lantern kGxTracePushes)
constexpr std::array<u8, 14> Pushes = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50};
/// ... push rbx; sub rsp, 0x18 (DrawIndexedInstanced; Lantern kGxTracePushesWide)
constexpr std::array<u8, 17> PushesWide = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                           0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18};
/// push rbp; mov rbp, rsp; push r15; push r14; push r12; push rbx; mov r14, rsi (Commit; Lantern kGxTraceCommitEntry)
constexpr std::array<u8, 14> CommitEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x49, 0x89, 0xf6};

/// At a method's entry: rdi the context, rsi its pending state, edx the count of a direct draw.
template <int M> std::uint32_t OnEntry(void*, GuestRegsEx* r) {
    BbEngine::GxTrace::OnMethod(M, r->gpr[GUEST_RDI], r->gpr[GUEST_RSI], static_cast<std::uint32_t>(r->gpr[GUEST_RDX]));
    return GUEST_HOOK_CONTINUE;
}
template <int... M> constexpr std::array<GuestHookEx, kMethods> Callbacks(std::integer_sequence<int, M...>) {
    return {OnEntry<M>...};
}

bool Matching() {
    for (int m = 0; m < kMethods; ++m) {
        const bool ok = m == BbEngine::GxTrace::DrawIndexedInstanced ? Matches(Offsets[m], PushesWide)
                        : m == BbEngine::GxTrace::CommitState      ? Matches(Offsets[m], CommitEntry)
                                                                     : Matches(Offsets[m], Pushes);
        if (!ok) return false;
    }
    return true;
}

/// All nine or none.
const char* Install(int& no_slot) {
    if (!Matching()) return "off (GX's draw calls are not 1.09's)";
    for (const u64 offset : Offsets) {
        if (!BbHookSites::Available(image_base + offset)) {
            ++no_slot;
            return "inactive (no hook slot)";
        }
    }
    static constexpr auto callbacks = Callbacks(std::make_integer_sequence<int, kMethods>{});
    int set = 0;
    for (int m = 0; m < kMethods; ++m) set += BbHookSites::Slot(image_base + Offsets[m], image_base, 6, callbacks[m], nullptr) ? 1 : 0;
    return set == kMethods ? "on" : set ? "partly installed" : "not installed";
}
} // namespace Methods

// ---- Gnm draw writers: where the packet goes (instead of Lantern's native writers, BB_NATIVE_CALLS) ----
namespace GnmDraws {
/// drawIndexAuto 0x10741b0, drawIndex 0x1074360, drawIndexOffset 0x1074420 (libGnm in the eboot). Each makes room
/// for its packet (call [cb + 0x18] when [cb + 8] - [cb + 0x10] is too small), then at `mov ecx, [rbx + 0x28]` (the
/// predicate flag) rax holds the packet's address (cb + 0x10, reloaded after the reserve) and r14d its index count.
struct Writer {
    u64 entry, site;
    const u8* code;
    std::size_t length; ///< entry .. the packet header's `or ecx, 0xc0..` (the opcode written there)
};
constexpr std::array<u8, 68> DrawIndexAutoCode = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x41, 0x89, 0xf6, 0x48, 0x89, 0xfb, 0x48, 0x8b, 0x4b, 0x08,
    0x48, 0x8b, 0x43, 0x10, 0x48, 0x29, 0xc1, 0x48, 0xc1, 0xe9, 0x02, 0x83, 0xf9, 0x04, 0x77, 0x17, 0x48,
    0x8b, 0x53, 0x20, 0xbe, 0x05, 0x00, 0x00, 0x00, 0x48, 0x89, 0xdf, 0xff, 0x53, 0x18, 0x84, 0xc0, 0x74,
    0x63, 0x48, 0x8b, 0x43, 0x10, 0x8b, 0x4b, 0x28, 0x83, 0xe1, 0x01, 0x81, 0xc9, 0x00, 0x2d, 0x01, 0xc0};
constexpr std::array<u8, 74> DrawIndexCode = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x49, 0x89, 0xd7, 0x41, 0x89, 0xf6, 0x48, 0x89, 0xfb,
    0x48, 0x8b, 0x4b, 0x08, 0x48, 0x8b, 0x43, 0x10, 0x48, 0x29, 0xc1, 0x48, 0xc1, 0xe9, 0x02, 0x83, 0xf9, 0x07, 0x77,
    0x17, 0x48, 0x8b, 0x53, 0x20, 0xbe, 0x08, 0x00, 0x00, 0x00, 0x48, 0x89, 0xdf, 0xff, 0x53, 0x18, 0x84, 0xc0, 0x74,
    0x78, 0x48, 0x8b, 0x43, 0x10, 0x8b, 0x4b, 0x28, 0x83, 0xe1, 0x01, 0x81, 0xc9, 0x00, 0x27, 0x04, 0xc0};
constexpr std::array<u8, 74> DrawIndexOffsetCode = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x41, 0x89, 0xd6, 0x41, 0x89, 0xf7, 0x48, 0x89, 0xfb,
    0x48, 0x8b, 0x4b, 0x08, 0x48, 0x8b, 0x43, 0x10, 0x48, 0x29, 0xc1, 0x48, 0xc1, 0xe9, 0x02, 0x83, 0xf9, 0x06, 0x77,
    0x17, 0x48, 0x8b, 0x53, 0x20, 0xbe, 0x07, 0x00, 0x00, 0x00, 0x48, 0x89, 0xdf, 0xff, 0x53, 0x18, 0x84, 0xc0, 0x74,
    0x6b, 0x48, 0x8b, 0x43, 0x10, 0x8b, 0x4b, 0x28, 0x83, 0xe1, 0x01, 0x81, 0xc9, 0x00, 0x35, 0x03, 0xc0};
constexpr Writer Writers[3] = {
    {0x10741b0, 0x10741e8, DrawIndexAutoCode.data(), DrawIndexAutoCode.size()},
    {0x1074360, 0x107439e, DrawIndexCode.data(), DrawIndexCode.size()},
    {0x1074420, 0x107445e, DrawIndexOffsetCode.data(), DrawIndexOffsetCode.size()},
};

std::uint32_t OnPacket(void*, GuestRegsEx* r) {
    BbEngine::GxTrace::Stamp(r->gpr[GUEST_RAX], static_cast<std::uint32_t>(r->gpr[GUEST_R14]));
    return GUEST_HOOK_CONTINUE;
}

/// All three or none.
const char* Install(int& no_slot) {
    for (const Writer& w : Writers) {
        if (!Matches(w.entry, w.code, w.length)) return "off (the Gnm draw writers are not 1.09's)";
    }
    for (const Writer& w : Writers) {
        if (!BbHookSites::Available(image_base + w.site)) {
            ++no_slot;
            return "inactive (no hook slot)";
        }
    }
    int set = 0;
    for (const Writer& w : Writers) set += BbHookSites::Slot(image_base + w.site, image_base, 3, OnPacket, nullptr) ? 1 : 0;
    return set == 3 ? "on" : set ? "partly installed" : "not installed";
}
} // namespace GnmDraws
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
    const bool want_trace = Switch("BB_GX_TRACE") == '1';
    if (want_trace) BbEngine::GxTrace::Start(image_base); // before the hooks can call it
    const char* methods = every_site || want_trace ? Methods::Install(no_slot) : "off";
    const char* writers = every_site || want_trace ? GnmDraws::Install(no_slot) : "off";
    std::printf("Lantern GX: upload pool %s (ring constants: BB_RING_CONSTANTS=%c); trace (BB_GX_TRACE=%c): GX methods %s, "
                "Gnm draw writers %s%s\n",
                pool, want_ring ? ring : '0', want_trace ? '1' : '0', methods, writers,
                no_slot ? " (the libbbaot.so predates these hook sites: rebuild it with a newer Rebuild Tool)" : "");
}
} // namespace BbLanternGx
