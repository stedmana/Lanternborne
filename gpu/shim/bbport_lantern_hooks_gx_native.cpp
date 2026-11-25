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
// - Objects (Lantern gx_objects.cpp, BB_GX_OBJECTS=1; BB_GX_TEXTURES=1 also widens texture-cache images to whole GX
//   textures, the memory part): entry slots at GX's 13 device creators, YEBIS's two texture creators and the swap
//   chain's creator run the original through guest_cpu_call (Lantern's OriginalStub: a thread_local bypass lets the
//   slot's second hit continue) and record the object it made; entry slots at the complete and deleting destructor of
//   each of the seven object vtables record releases. Lantern points those vtable slots at host stubs instead: possible
//   here too (guest_cpu_host_function gives a guest-callable address, and a host function may call the original
//   through guest_cpu_call), but a slot needs no data write, also sees direct calls of a destructor, and keeps every
//   hook of the part in the catalog. With the method slots the objects bound at each draw are checked against the table.
// - Records (Lantern gx_records.cpp, BB_GX_RECORDS=1 or 2; stage 5): no sites of their own. The draw methods' slots (the
//   four draws among the nine) read the pending state at the draw's entry (OnDraw), the Gnm writers' slots (Stamp)
//   capture the record for the packet they are about to write: its descriptors, constant buffers at their current
//   address and render state (gx/gx_records.cpp). liverpool.cpp takes it at the draw packet, the rasterizer compares it
//   with the registers (BB_GX_RECORDS=2). Needs the object table and both slot sets, which it asks for.
#include "bbport_lantern_hooks_gx_native.h"
#include "bbport_hook_sites.h"
#include "gx/gx_objects.h"
#include "gx/gx_records.h"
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
    if constexpr (M >= BbEngine::GxTrace::Draw && M <= BbEngine::GxTrace::DrawIndexedInstanced) {
        if (BbEngine::GxRecords::On()) {
            BbEngine::GxRecords::OnDraw(r->gpr[GUEST_RDI], r->gpr[GUEST_RSI], static_cast<std::uint32_t>(r->gpr[GUEST_RDX]));
        }
    }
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

/// `W`: the writer's index in Writers (BbEngine::GxRecords::Writer).
template <int W> std::uint32_t OnPacket(void*, GuestRegsEx* r) {
    // The writers are also hooked for the records alone (BB_GX_RECORDS without BB_GX_TRACE): the trace's slot table
    // exists only after GxTrace::Start, so stamp it only while the trace is on.
    if (BbEngine::GxTrace::On()) {
        BbEngine::GxTrace::Stamp(r->gpr[GUEST_RAX], static_cast<std::uint32_t>(r->gpr[GUEST_R14]));
    }
    if (BbEngine::GxRecords::On()) {
        BbEngine::GxRecords::Stamp(r->gpr[GUEST_RAX], static_cast<std::uint32_t>(r->gpr[GUEST_R14]),
                                   static_cast<BbEngine::GxRecords::Writer>(W));
    }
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
    constexpr GuestHookEx callbacks[3] = {OnPacket<0>, OnPacket<1>, OnPacket<2>};
    int set = 0;
    for (int i = 0; i < 3; ++i) set += BbHookSites::Slot(image_base + Writers[i].site, image_base, 3, callbacks[i], nullptr) ? 1 : 0;
    return set == 3 ? "on" : set ? "partly installed" : "not installed";
}
} // namespace GnmDraws

// ---- GX objects: creators, YEBIS, swap chain, destructors (Lantern Engine gx_objects.cpp) ----
namespace Objects {
namespace Gx = BbEngine::GxObjects;
/// Lantern's entry checks (hook_entries.h): ... push rbx; sub rsp, 0x58 (kGxObjectsPushes58) and the like.
constexpr std::array<u8, 17> Pushes58 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                         0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x58};
constexpr std::array<u8, 17> Creator0 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                         0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x68};
constexpr std::array<u8, 16> Creator1 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x81, 0xec, 0x38, 0x01, 0x00, 0x00};
constexpr std::array<u8, 16> Creator2 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x81, 0xec, 0x28, 0x01, 0x00, 0x00};
constexpr std::array<u8, 16> Creator3 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x81, 0xec, 0x58, 0x01, 0x00, 0x00};
constexpr std::array<u8, 20> Yebis0 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                       0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18, 0x4d, 0x89, 0xcd};
constexpr std::array<u8, 20> Yebis1 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                       0x41, 0x54, 0x53, 0x50, 0x4d, 0x89, 0xce, 0x45, 0x89, 0xc4};
constexpr u64 SwapChain = 0x26d5e90;
constexpr std::array<u8, 20> SwapChainEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                               0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x98, 0x01, 0x00, 0x00};
struct Code {
    const u8* bytes;
    std::size_t length;
};
template <std::size_t N> constexpr Code Of(const std::array<u8, N>& a) {
    return {a.data(), N};
}
/// The entry checks of Gx::kCreators, in its order.
constexpr Code CreatorCode[Gx::kCreatorCount] = {Of(Pushes58), Of(Pushes58), Of(Pushes58), Of(Creator0), Of(Pushes58),
                                                 Of(Pushes58), Of(Pushes58), Of(Creator1), Of(Creator2), Of(Creator2),
                                                 Of(Creator3), Of(Creator2), Of(Creator2)};
constexpr Code YebisCode[Gx::kYebisCreatorCount] = {Of(Yebis0), Of(Yebis1)};
/// The destructors' first bytes (complete, deleting per vtable): the Buffer's complete one starts with
/// lea rax, [rip + ...] (its base vtable), the others with push rbp; mov rbp, rsp; push ...
constexpr std::array<u8, 7> BufferComplete = {0x48, 0x8d, 0x05, 0x59, 0x25, 0x1f, 0x03};
constexpr std::array<u8, 7> PushRbx = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48};          // push rbx; push rax; mov rbx, rdi
constexpr std::array<u8, 7> PushR14 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53};          // push r14; push rbx
constexpr std::array<u8, 7> PushR15 = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41};          // push r15; push r14 ...
constexpr Code DestructorCode[Gx::kVtableCount][2] = {
    {Of(BufferComplete), Of(PushRbx)}, {Of(PushRbx), Of(PushRbx)}, {Of(PushRbx), Of(PushRbx)}, {Of(PushR14), Of(PushR15)},
    {Of(PushR14), Of(PushR15)},        {Of(PushR14), Of(PushR15)}, {Of(PushR14), Of(PushR15)}};

/// "Call the original" (Lantern's OriginalStub): a slot callback runs the function's own body by calling its entry
/// through guest_cpu_call; the slot fires again there, sees this thread's bypass for that address and lets the
/// original run (CONTINUE). The result goes back as the function's (RETURN, rax). The bypass is taken by the first
/// re-entry, so a creator the original body calls (even the same one) is watched as usual.
thread_local u64 bypass = 0;
bool Bypassed(u64 site) {
    if (bypass != site) return false;
    bypass = 0;
    return true;
}
/// Runs the original at `site` with the entry's arguments (six registers and `stack_args` from the guest stack).
std::int64_t CallOriginal(u64 site, const GuestRegsEx* r, unsigned stack_args) {
    std::uint64_t args[8] = {r->gpr[GUEST_RDI], r->gpr[GUEST_RSI], r->gpr[GUEST_RDX],
                             r->gpr[GUEST_RCX], r->gpr[GUEST_R8],  r->gpr[GUEST_R9]};
    // At the entry rsp points at the return address; the stack arguments follow it.
    for (unsigned i = 0; i < stack_args && i < 2; ++i) {
        std::memcpy(&args[6 + i], reinterpret_cast<const void*>(r->gpr[GUEST_RSP] + 8 + 8 * i), 8);
    }
    bypass = site;
    const std::int64_t result = static_cast<std::int64_t>(guest_cpu_call(static_cast<std::uintptr_t>(site), 6 + stack_args, args));
    bypass = 0; // (taken already, unless the slot did not fire)
    return result;
}

/// A creator (rdi the device, rsi where the object goes, rdx its description, rcx CreateBuffer's initial data; a
/// seventh argument on the stack): the original, then the object it made.
template <std::size_t C> std::uint32_t OnCreate(void*, GuestRegsEx* r) {
    const u64 site = image_base + Gx::kCreators[C].offset;
    if (Bypassed(site)) return GUEST_HOOK_CONTINUE;
    const std::int64_t result = CallOriginal(site, r, 1);
    Gx::NoteCreated(C, result, r->gpr[GUEST_RSI], r->gpr[GUEST_RDX], r->gpr[GUEST_RCX]);
    r->gpr[GUEST_RAX] = static_cast<u64>(result);
    return GUEST_HOOK_RETURN;
}
/// YEBIS's texture creators (rcx the description, r9 where the texture goes; six arguments).
template <std::size_t C> std::uint32_t OnYebisCreate(void*, GuestRegsEx* r) {
    const u64 site = image_base + Gx::kYebisCreators[C];
    if (Bypassed(site)) return GUEST_HOOK_CONTINUE;
    const std::int64_t result = CallOriginal(site, r, 0);
    Gx::NoteYebisCreated(C, result, r->gpr[GUEST_R9], r->gpr[GUEST_RCX]);
    r->gpr[GUEST_RAX] = static_cast<u64>(result);
    return GUEST_HOOK_RETURN;
}
/// The swap chain's creator (rdi the chain; seven arguments).
std::uint32_t OnSwapChain(void*, GuestRegsEx* r) {
    const u64 site = image_base + SwapChain;
    if (Bypassed(site)) return GUEST_HOOK_CONTINUE;
    const std::int64_t result = CallOriginal(site, r, 1);
    Gx::NoteSwapChain(r->gpr[GUEST_RDI], result);
    r->gpr[GUEST_RAX] = static_cast<u64>(result);
    return GUEST_HOOK_RETURN;
}
/// A destructor (rdi the object): observed, then it runs.
template <std::size_t V> std::uint32_t OnRelease(void*, GuestRegsEx* r) {
    Gx::NoteRelease(V, r->gpr[GUEST_RDI]);
    return GUEST_HOOK_CONTINUE;
}

template <std::size_t... I> constexpr std::array<GuestHookEx, sizeof...(I)> CreateCallbacks(std::index_sequence<I...>) {
    return {OnCreate<I>...};
}
template <std::size_t... I> constexpr std::array<GuestHookEx, sizeof...(I)> YebisCallbacks(std::index_sequence<I...>) {
    return {OnYebisCreate<I>...};
}
template <std::size_t... I> constexpr std::array<GuestHookEx, sizeof...(I)> ReleaseCallbacks(std::index_sequence<I...>) {
    return {OnRelease<I>...};
}

struct Site {
    u64 offset;
    std::size_t slot_length;
    GuestHookEx fn;
};

/// Every site of the part, checked: the creators, YEBIS's, the swap chain and both destructors of every vtable.
/// Outside the catalog generator the vtables must hold those destructors (relocated: image + offset).
const char* Install(int& no_slot, bool every_site) {
    static constexpr auto creates = CreateCallbacks(std::make_index_sequence<Gx::kCreatorCount>{});
    static constexpr auto yebis = YebisCallbacks(std::make_index_sequence<Gx::kYebisCreatorCount>{});
    static constexpr auto releases = ReleaseCallbacks(std::make_index_sequence<Gx::kVtableCount>{});
    std::array<Site, Gx::kCreatorCount + Gx::kYebisCreatorCount + 1 + 2 * Gx::kVtableCount> sites{};
    std::size_t n = 0;
    for (std::size_t c = 0; c < Gx::kCreatorCount; ++c) {
        if (!Matches(Gx::kCreators[c].offset, CreatorCode[c].bytes, CreatorCode[c].length)) return "off (GX's creators are not 1.09's)";
        sites[n++] = {Gx::kCreators[c].offset, 6, creates[c]};
    }
    for (std::size_t c = 0; c < Gx::kYebisCreatorCount; ++c) {
        if (!Matches(Gx::kYebisCreators[c], YebisCode[c].bytes, YebisCode[c].length)) return "off (YEBIS's creators are not 1.09's)";
        sites[n++] = {Gx::kYebisCreators[c], 6, yebis[c]};
    }
    if (!Matches(SwapChain, SwapChainEntry)) return "off (the swap chain's creator is not 1.09's)";
    sites[n++] = {SwapChain, 6, OnSwapChain};
    for (std::size_t v = 0; v < Gx::kVtableCount; ++v) {
        const Gx::Vtable& t = Gx::kVtables[v];
        if (!every_site) {
            u64 slots[2];
            if (t.offset + sizeof(slots) > image_size) return "off (GX's object tables are not 1.09's)";
            std::memcpy(slots, reinterpret_cast<const void*>(image_base + t.offset), sizeof(slots));
            if (slots[0] != image_base + t.complete || slots[1] != image_base + t.deleting) return "off (GX's object tables are not 1.09's)";
        }
        for (int d = 0; d < 2; ++d) {
            const u64 at = d ? t.deleting : t.complete;
            if (!Matches(at, DestructorCode[v][d].bytes, DestructorCode[v][d].length)) return "off (GX's destructors are not 1.09's)";
            sites[n++] = {at, at == 0x216ce40 ? std::size_t(7) : std::size_t(4), releases[v]};
        }
    }
    for (const Site& s : sites) {
        if (!BbHookSites::Available(image_base + s.offset)) {
            ++no_slot;
            return "inactive (no hook slot)";
        }
    }
    std::size_t set = 0;
    for (const Site& s : sites) set += BbHookSites::Slot(image_base + s.offset, image_base, s.slot_length, s.fn, nullptr) ? 1 : 0;
    // A creator without its slot only goes unseen (its objects count as unknown at draws); nothing breaks.
    return set == sites.size() ? "on" : set ? "partly installed" : "not installed";
}
} // namespace Objects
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
    const bool want_trace = Switch("BB_GX_TRACE") == '1';
    const bool want_textures = Switch("BB_GX_TEXTURES") == '1';
    const char native = Switch("BB_GX_NATIVE");
    const char draws = Switch("BB_GX_DRAWS");
    // BB_GX_NATIVE and BB_GX_DRAWS (the bindings and the pipeline from the record, or compared) need the records: built,
    // and compared with the registers only when BB_GX_RECORDS=2.
    const bool wants_parts = native == '1' || native == '2' || draws == '1' || draws == '2';
    const char records = Switch("BB_GX_RECORDS", wants_parts ? '1' : '0');
    const bool want_records = records == '1' || records == '2';
    // (GX records need the object table, and GX's methods and the Gnm draw writers.)
    const bool want_objects = want_textures || want_records || Switch("BB_GX_OBJECTS") == '1';
    // (The game does not run yet: the table and the trace start after their hooks are set, before any can fire.)
    const char* objects = every_site || want_objects ? Objects::Install(no_slot, every_site) : "off";
    const bool objects_on = std::strcmp(objects, "on") == 0;
    // The texture cache widens only with every creator watched; a partly watched table still counts.
    if (want_objects && (objects_on || std::strcmp(objects, "partly installed") == 0)) {
        BbEngine::GxObjects::Start(want_textures && objects_on, !want_trace);
    }
    if (want_trace) BbEngine::GxTrace::Start(image_base);
    const char* pool = every_site || want_ring || want_objects ? UploadPool::Install(no_slot) : "off";
    const char* methods = every_site || want_trace || want_objects ? Methods::Install(no_slot) : "off";
    const char* writers = every_site || want_trace || want_records ? GnmDraws::Install(no_slot) : "off";
    const char* stage5 = "off";
    if (want_records) {
        if (std::strcmp(methods, "on") != 0 || std::strcmp(writers, "on") != 0) stage5 = "off (needs all of GX's methods and Gnm draw writers)";
        else {
            BbEngine::GxRecords::Modes modes;
            modes.records = records - '0';
            modes.native = native == '1' || native == '2' ? native - '0' : 0;
            modes.draws = draws == '1' || draws == '2' ? draws - '0' : 0;
            stage5 = BbEngine::GxRecords::Start(image_base, modes) ? "on" : "off (see above)";
        }
    }
    std::printf("Lantern GX: upload pool %s (ring constants: BB_RING_CONSTANTS=%c); objects (BB_GX_OBJECTS / BB_GX_TEXTURES=%c) %s; "
                "trace (BB_GX_TRACE=%c): GX methods %s, Gnm draw writers %s; records (BB_GX_RECORDS=%c, BB_GX_NATIVE=%c, BB_GX_DRAWS=%c) %s%s\n",
                pool, want_ring ? ring : '0', want_textures && objects_on ? '1' : '0', objects, want_trace ? '1' : '0', methods,
                writers, want_records ? records : '0', native, draws, stage5,
                no_slot ? " (the libbbaot.so predates these hook sites: rebuild it with a newer Rebuild Tool)" : "");
}
} // namespace BbLanternGx
