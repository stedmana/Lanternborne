// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine gpu/shim/engine/gx_records.cpp (S3-32 stage 5), Android port; see gx_records.h. The hooks
// moved to bbport_lantern_hooks_gx_native.cpp (OnDraw at GX's draw methods, Stamp in the Gnm draw writers); Lantern's
// x86 sysv_abi callbacks and Call() are slot callbacks and guest_cpu_call; the record NOP its native writers write
// (BB_NATIVE_CALLS) is not here: a record waits under its packet's address (see Take). Not ported: GX_WHOLE (the
// whole-draw feed and its census) and the buffer-update hooks' versions of GX_RECORDS=3 (see gx5.md).
#include "gx/gx_records.h"
#include "gx/gx_objects.h"
#include "gx/gx_record_hash.h"
#include "../../../src/guest_cpu.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

namespace BbEngine::GxRecords {
namespace {
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using GxBindings::Reason;

// GX's pending state (rsi of a draw method), as Lantern's gx_records.cpp reads it.
constexpr std::size_t kLayout = 0, kTopology = 0x8, kRaster = 0x240, kBlend = 0x4d0, kDepthState = 0x4d8;
constexpr std::size_t kTargets = 0x4e0, kDepthTarget = 0x520, kAccess = 0x528;
constexpr std::size_t kViewports = 0x248, kScissors = 0x3c8, kViewportCount = 0x4c8, kScissorCount = 0x4cc;
constexpr std::size_t kBlendFactor = 0x568, kStencilRef = 0x584;
constexpr std::size_t kVertexBlock = 0x598, kHullBlock = 0xa90, kDomainBlock = 0xf88, kGeometryBlock = 0x1480, kPixelBlock = 0x1978;
constexpr std::size_t kBlockSamplers = 0, kBlockViews = 0x80, kBlockBuffers = 0x480, kBlockShader = 0x4f0;
constexpr std::size_t kShaderViewsLow = 0, kShaderViewsHigh = 0x8, kShaderOther = 0x10;
constexpr std::size_t kShaderHasGlobal = 0xd2, kShaderGlobal = 0xf0;
constexpr std::size_t kShaderInputs = 0xe0, kShaderInputCount = 0xe8;
constexpr std::size_t kViewSharp = 0x10, kViewResource = 0x8, kResourceBase = 0x20, kBufferHolder = 0x18, kBufferSize = 0x2c;
constexpr std::size_t kRename = 0x26ae840, kContextRenames = 0xb3c0;
constexpr std::size_t kTargetValid = 0x1086ca0, kDepthValid = 0x1072770, kStencilValid = 0x1072790;
constexpr std::size_t kIndexBuffer = 0x10, kIndexFormat = 0x18, kIndexOffset = 0x1c, kResourceDynamic = 0x40;
constexpr std::size_t kVertexTable = 0xa260, kVertexFirst = 0x28cc, kVertexCount = 0x28cd;
constexpr std::size_t kVertexBuffers = 0x20, kSlotElements = 0x25b8, kElementTable = 0x2638;
constexpr std::size_t kSpillVertex = 0xa8a0, kSpillPixel = 0xa6a0, kSharedCopy = 0xb360; // GX's bind state
constexpr u32 kVertexSlots = 32, kElementCount = 32;
constexpr std::size_t kDefaultSampler = 0x546c8b0, kDefaultBlend = 0x546c8f4, kDefaultDepthState = 0x546ca1c, kDefaultRaster = 0x546ca58;
constexpr u64 kAccessMask = 0xff000000000ull, kBufferMask = 0x3fff0000ull, kGlobalUsed = 0x80000000ull;
constexpr int kAccessShift = 36, kBufferShift = 16;
constexpr u32 kGlobalSlot = 15;
constexpr std::size_t kDepthBounds = 0x578;
constexpr u32 kMixInputs = 256; // the most inputs of a shader its key reads one by one

constexpr u32 kSlotBits = 14;
// A record's payload is a GxBindings::State (about 6 KB): 4096 of them wait for the command processor (calloc: pages
// are only touched as draws use them; a payload overwritten before its draw is taken is counted, see Intact).
constexpr u32 kPoolBits = 12;

struct Slot {
    std::atomic<u64> address{0}, mixed{0}, sequence{0}, key{0};
};
struct Payload {
    std::atomic<u64> sequence;
    GxBindings::State state;
};
Slot* g_slots = nullptr;
Payload* g_pool = nullptr;
std::atomic<u64> g_next{0};
std::atomic<bool> g_on{false}, g_compared{false}, g_bindings_compared{false}, g_bindings_used{false};
std::atomic<bool> g_pipelines_used{false}, g_pipelines_compared{false};
u64 g_image = 0;

struct Current {
    bool set = false;
    u32 count = 0;
    u64 record = 0, pending = 0, context = 0;
};
thread_local Current g_current;
thread_local u64 g_taken_sequence = 0;
/// GX's bind state of the draw being made (the bind's hook, BB_GX_NATIVE), 0 when it did not run.
thread_local u64 g_bound = 0;

struct Difference {
    u64 count = 0;
    u32 ours = 0, old = 0;
};

struct Tally {
    // Stamped by the game threads (atomic), the rest by the command processor.
    std::atomic<u64> stamped{0}, foreign{0};
    u64 takes = 0, taken = 0, stale = 0, lost = 0, unstamped = 0, rect = 0;
    u64 draws = 0, covered = 0, kept_words = 0, render = 0, no_render = 0;
    u64 reasons[GxBindings::kReasons]{};
    u64 words = 0, words_differ = 0;
    u64 registers = 0, registers_differ = 0;
    u64 targets = 0, targets_differ = 0;
    u32 logged = 0;
    std::map<std::string, Difference> register_differences;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
Tally g_tally;

template <typename T> T Peek(u64 address) {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof value);
    return value;
}

/// A call into the game's code (Lantern's Call), nested on the thread of the slot's callback.
template <typename... A> u64 Call(u64 function, A... arguments) {
    const u64 values[] = {static_cast<u64>(arguments)..., 0};
    return guest_cpu_call(static_cast<std::uintptr_t>(function), sizeof...(A), values);
}

using GxRecordHash::Mix;

u64 MixBlock(u64 hash, u64 at) {
    return GxRecordHash::Block(hash, reinterpret_cast<const void*>(at), kBlockShader / 8);
}

Slot& SlotFor(u64 address) {
    return g_slots[((address >> 2) * 0x9E3779B97F4A7C15ull) >> (64 - kSlotBits)];
}

u64 KeyOf(Writer writer, u32 count) {
    return (u64(count) << 2 | writer) + 1; // never 0
}

u64 MixStage(u64 hash, u64 pending, std::size_t block) {
    const u64 at = pending + block;
    const u64 shader = Peek<u64>(at + kBlockShader);
    hash = Mix(hash, shader);
    if (!shader) return hash;
    const u64 inputs = Peek<u64>(shader + kShaderInputs);
    const u32 count = Peek<u32>(shader + kShaderInputCount);
    if (!inputs || count > kMixInputs) return MixBlock(hash, at);
    bool whole = false;
    for (u32 i = 0; i < count && !whole; ++i) {
        const u32 word = Peek<u32>(inputs + u64(i) * 4);
        const u32 kind = word & 0xff, slot = (word >> 16) & 0xff;
        switch (kind) {
        case 0:
        case 1:
            hash = Mix(hash, Peek<u64>(at + kBlockViews + 8 * u64(slot & 0x7f)));
            break;
        case 2:
        case 3:
            hash = Mix(hash, Peek<u64>(pending + kAccess + 8 * u64(slot & 7)));
            break;
        case 4:
            hash = Mix(hash, Peek<u64>(at + kBlockSamplers + 8 * u64(slot & 0xf)));
            break;
        case 5:
            hash = Mix(hash, Peek<u64>(at + kBlockBuffers + 8 * u64(slot & 0xf)));
            break;
        default:
            whole = kind >= 8;
            break;
        }
    }
    return whole ? MixBlock(hash, at) : hash;
}

/// The key of the draw's pipeline-picking state; 0 when GX's draw has a hull, domain or geometry shader.
u64 RecordOf(u64 pending) {
    if (Peek<u64>(pending + kHullBlock + kBlockShader) || Peek<u64>(pending + kDomainBlock + kBlockShader) ||
        Peek<u64>(pending + kGeometryBlock + kBlockShader)) {
        return 0;
    }
    u64 hash = Mix(0xCBF29CE484222325ull, GxObjects::Epoch());
    for (const std::size_t state : {kLayout, kTopology, kRaster, kBlend, kDepthState, kDepthTarget}) hash = Mix(hash, Peek<u64>(pending + state));
    for (int i = 0; i < 8; ++i) hash = Mix(hash, Peek<u64>(pending + kTargets + 8 * i));
    hash = MixStage(hash, pending, kVertexBlock);
    hash = MixStage(hash, pending, kPixelBlock);
    return hash ? hash : 1;
}

u64 ViewBase(u64 view) {
    if (view + 1 <= 1) return 0;
    const u64 resource = Peek<u64>(view + kViewResource);
    return resource ? Peek<u64>(resource + kResourceBase) : 0;
}

void MarkDirect(GxBindings::Stage& stage, u64& views_low, u64& views_high, u64& other) {
    for (u32 i = 0; i < stage.count; ++i) {
        const u32 input = stage.inputs[i];
        const u32 kind = input & 0xff, slot = (input >> 16) & 0xff;
        u32 base = kind;
        if (kind >= GxBindings::SpillView4 && kind <= GxBindings::SpillConstant) base = kind - GxBindings::SpillView4;
        else if (kind > GxBindings::Constant) continue;
        switch (base) {
        case GxBindings::View4:
        case GxBindings::View8:
            if (slot < 64) views_low |= u64(1) << slot;
            else if (slot < 128) views_high |= u64(1) << (slot - 64);
            break;
        case GxBindings::Access4:
        case GxBindings::Access8:
            if (slot < 8) other |= u64(1) << (kAccessShift + slot);
            break;
        case GxBindings::Sampler:
            if (slot < 16) other |= u64(1) << slot;
            break;
        case GxBindings::Constant:
            if (slot < 14) other |= u64(1) << (kBufferShift + slot);
            break;
        default:
            break;
        }
    }
}

void CaptureSpill(GxBindings::Stage& stage, u64 bound, int index) {
    u32 need = 0;
    for (u32 i = 0; i < stage.count; ++i) {
        const u32 input = stage.inputs[i];
        if ((input & 0xff) != GxBindings::Upload) continue;
        const u32 end = ((input >> 16) & 0xff) + (input >> 24);
        need = end > need ? end : need;
    }
    if (!bound || !need) return;
    stage.spill_count = need < GxBindings::kMaxSpill ? need : GxBindings::kMaxSpill;
    std::memcpy(stage.spill, reinterpret_cast<const void*>(bound + (index ? kSpillPixel : kSpillVertex)), stage.spill_count * sizeof(u32));
}

void CaptureStage(GxBindings::State& state, GxBindings::Stage& stage, u64 pending, u64 context, std::size_t block, u64 bound, int index) {
    GxBindings::Clear(stage);
    const u64 at = pending + block;
    const u64 shader = Peek<u64>(at + kBlockShader);
    if (!shader) return;
    stage.shader = shader;
    const u64 inputs = Peek<u64>(shader + kShaderInputs);
    const u32 count = Peek<u32>(shader + kShaderInputCount);
    if (count > GxBindings::kMaxInputs || (count && !inputs)) {
        state.reason = GxBindings::ManyInputs;
        return;
    }
    stage.count = count;
    if (count) std::memcpy(stage.inputs, reinterpret_cast<const void*>(inputs), count * sizeof(u32));
    stage.inputs_hash = GxBindings::InputsHash(stage.inputs, count);
    u64 views_low = Peek<u64>(shader + kShaderViewsLow), views_high = Peek<u64>(shader + kShaderViewsHigh);
    u64 other = Peek<u64>(shader + kShaderOther);
    MarkDirect(stage, views_low, views_high, other);
    for (u32 half = 0; half < 2; ++half) {
        for (u64 bits = half ? views_high : views_low; bits; bits &= bits - 1) {
            const u32 slot = half * 64 + static_cast<u32>(__builtin_ctzll(bits));
            const u64 view = Peek<u64>(at + kBlockViews + 8 * u64(slot));
            if (view + 1 <= 1) continue;
            stage.views[slot] = GxBindings::Add(state, reinterpret_cast<const void*>(view + kViewSharp), 8);
        }
    }
    for (u64 bits = (other & kAccessMask) >> kAccessShift; bits; bits &= bits - 1) {
        const u32 slot = static_cast<u32>(__builtin_ctzll(bits));
        const u64 view = Peek<u64>(pending + kAccess + 8 * u64(slot));
        if (view + 1 <= 1) continue;
        stage.access[slot] = GxBindings::Add(state, reinterpret_cast<const void*>(view + kViewSharp), 8);
    }
    for (u64 bits = other & 0xffff; bits; bits &= bits - 1) {
        const u32 slot = static_cast<u32>(__builtin_ctzll(bits));
        const u64 sampler = Peek<u64>(at + kBlockSamplers + 8 * u64(slot));
        stage.samplers[slot] = GxBindings::Add(state, reinterpret_cast<const void*>(sampler ? sampler : g_image + kDefaultSampler), 4);
    }
    for (u64 bits = (other & kBufferMask) >> kBufferShift; bits; bits &= bits - 1) {
        const u32 slot = static_cast<u32>(__builtin_ctzll(bits));
        const u64 buffer = Peek<u64>(at + kBlockBuffers + 8 * u64(slot));
        if (!buffer) continue;
        // GX's bind builds a constant buffer's descriptor from its current (renamed) address.
        const u64 address = Call(g_image + kRename, context + kContextRenames, buffer + kBufferHolder);
        u32 words[4];
        GxBindings::ConstantWords(address, Peek<u32>(buffer + kBufferSize), words);
        stage.constants[slot] = GxBindings::Add(state, words, 4);
    }
    if ((other & kGlobalUsed) && Peek<std::uint8_t>(shader + kShaderHasGlobal)) {
        stage.constants[kGlobalSlot] = GxBindings::Add(state, reinterpret_cast<const void*>(shader + kShaderGlobal), 4);
    }
    CaptureSpill(stage, bound, index);
}

void Capture(GxBindings::State& state, u64 pending, u64 context, u64 bound) {
    state.reason = GxBindings::Covered;
    state.descriptors = 0;
    state.num_view_keys = 0;
    CaptureStage(state, state.stages[0], pending, context, kVertexBlock, bound, 0);
    CaptureStage(state, state.stages[1], pending, context, kPixelBlock, bound, 1);
    const u64 shared = bound ? Peek<u64>(bound + kSharedCopy) : 0;
    state.shared_valid = shared != 0;
    if (shared) std::memcpy(state.shared, reinterpret_cast<const void*>(shared), sizeof state.shared);
    GxBindings::Render& render = state.render;
    const u64 raster = Peek<u64>(pending + kRaster), blend = Peek<u64>(pending + kBlend), depth = Peek<u64>(pending + kDepthState);
    std::memcpy(render.raster, reinterpret_cast<const void*>(raster ? raster : g_image + kDefaultRaster), sizeof render.raster);
    std::memcpy(render.blend, reinterpret_cast<const void*>(blend ? blend : g_image + kDefaultBlend), sizeof render.blend);
    std::memcpy(render.depth_stencil, reinterpret_cast<const void*>(depth ? depth : g_image + kDefaultDepthState),
                sizeof render.depth_stencil);
    std::memcpy(render.blend_factor, reinterpret_cast<const void*>(pending + kBlendFactor), sizeof render.blend_factor);
    render.stencil_ref = Peek<std::uint8_t>(pending + kStencilRef);
    render.viewports = Peek<u32>(pending + kViewportCount);
    render.scissors = Peek<u32>(pending + kScissorCount);
    std::memcpy(render.viewport, reinterpret_cast<const void*>(pending + kViewports), sizeof render.viewport);
    std::memcpy(render.scissor, reinterpret_cast<const void*>(pending + kScissors), sizeof render.scissor);
    render.color_valid = 0;
    for (int i = 0; i < 8; ++i) {
        const u64 view = Peek<u64>(pending + kTargets + 8 * i);
        render.color[i] = ViewBase(view);
        if (view + 1 <= 1 || !(Call(g_image + kTargetValid, view + kViewSharp) & 0xffffffff)) continue;
        render.color_valid |= 1u << i;
        std::memcpy(render.targets[i], reinterpret_cast<const void*>(view + kViewSharp), sizeof render.targets[i]);
    }
    const u64 depth_view = Peek<u64>(pending + kDepthTarget);
    render.depth = ViewBase(depth_view);
    render.depth_valid = depth_view + 1 > 1 && ((Call(g_image + kDepthValid, depth_view + kViewSharp) & 0xffffffff) ||
                                                 (Call(g_image + kStencilValid, depth_view + kViewSharp) & 0xffffffff));
    if (render.depth_valid) {
        std::memcpy(render.depth_target, reinterpret_cast<const void*>(depth_view + kViewSharp), sizeof render.depth_target);
    }
    const u64 index = Peek<u64>(pending + kIndexBuffer);
    render.index_known = index && !Peek<std::uint8_t>(index + kResourceDynamic);
    render.index_format = Peek<u32>(pending + kIndexFormat);
    render.index_base = render.index_known ? Peek<u64>(index + kResourceBase) + Peek<u32>(pending + kIndexOffset) : 0;
    state.vertex_first = state.vertex_count = 0;
    if (bound) {
        const u32 first = Peek<std::uint8_t>(bound + kVertexFirst), count = Peek<std::uint8_t>(bound + kVertexCount);
        if (first + count <= GxBindings::kMaxVertex) {
            state.vertex_first = first;
            state.vertex_count = count;
            std::memcpy(state.vertex[first], reinterpret_cast<const void*>(bound + kVertexTable + u64(first) * 16), u64(count) * 16);
        }
    }
    std::memset(state.vertex_keys, 0, sizeof state.vertex_keys);
    state.index_key = 0;
}

Payload& PayloadOf(u64 sequence) {
    return g_pool[sequence & ((u64(1) << kPoolBits) - 1)];
}

void Report() {
    Tally& t = g_tally;
    std::printf("GX records: %llu stamped by GX's draws (%llu Gnm draws had no record: hull, domain or geometry shader, YEBIS's or "
                "Scaleform's); of the command processor's %llu draws: %llu taken, %llu rect list (GX's own, not used), %llu stale "
                "(another packet's stamp there), %llu with no stamp at their address, %llu whose stamp was taken already or forgotten\n",
                static_cast<unsigned long long>(t.stamped.load()), static_cast<unsigned long long>(t.foreign.load()),
                static_cast<unsigned long long>(t.takes), static_cast<unsigned long long>(t.taken),
                static_cast<unsigned long long>(t.rect), static_cast<unsigned long long>(t.stale),
                static_cast<unsigned long long>(t.lost), static_cast<unsigned long long>(t.unstamped));
    if (t.draws) {
        std::printf("GX records: %llu draws with a record reached the rasterizer, %llu without their state (overwritten before "
                    "the draw, or none)",
                    static_cast<unsigned long long>(t.draws), static_cast<unsigned long long>(t.reasons[GxBindings::NoState]));
        if (t.words || t.covered) { // compared (BB_GX_NATIVE=2) or used (=1)
            std::printf("; bindings from the record for %llu (%llu vertex-stream words kept)", static_cast<unsigned long long>(t.covered),
                        static_cast<unsigned long long>(t.kept_words));
            for (u32 r = 1; r < GxBindings::kReasons; ++r) {
                if (r != GxBindings::NoState && t.reasons[r]) {
                    std::printf(", %s %llu", GxBindings::ReasonName(static_cast<Reason>(r)), static_cast<unsigned long long>(t.reasons[r]));
                }
            }
        }
        std::printf("; render state from the record for %llu, %llu without it\n", static_cast<unsigned long long>(t.render),
                    static_cast<unsigned long long>(t.no_render));
    }
    if (g_compared.load(std::memory_order_relaxed) || g_bindings_compared.load(std::memory_order_relaxed) || t.words || t.registers || t.targets) {
        std::printf("GX records: compared %llu binding words (%llu differ), %llu registers (%llu differ), %llu targets (%llu differ)\n",
                    static_cast<unsigned long long>(t.words), static_cast<unsigned long long>(t.words_differ),
                    static_cast<unsigned long long>(t.registers), static_cast<unsigned long long>(t.registers_differ),
                    static_cast<unsigned long long>(t.targets), static_cast<unsigned long long>(t.targets_differ));
        for (const auto& [name, d] : t.register_differences) {
            std::printf("GX records: %s differs in %llu draws (first: record %08x, registers %08x)\n", name.c_str(),
                        static_cast<unsigned long long>(d.count), d.ours, d.old);
        }
    }
    std::fflush(stdout);
}

bool LogDifference() {
    if (g_tally.logged >= 48) return false;
    ++g_tally.logged;
    return true;
}
} // namespace

bool Start(std::uint64_t image, const Modes& modes) {
    if (g_on.load(std::memory_order_relaxed) || (modes.records != 1 && modes.records != 2)) return false;
    if (!GxObjects::On()) {
        std::printf("GX records off: they need the object table (BB_GX_OBJECTS)\n");
        return false;
    }
    g_image = image;
    g_slots = new Slot[std::size_t(1) << kSlotBits];
    g_pool = static_cast<Payload*>(std::calloc(std::size_t(1) << kPoolBits, sizeof(Payload)));
    if (!g_pool) {
        delete[] g_slots;
        g_slots = nullptr;
        std::printf("GX records off: no memory for their payloads\n");
        return false;
    }
    g_compared.store(modes.records == 2, std::memory_order_relaxed);
    g_bindings_compared.store(modes.native == 2, std::memory_order_relaxed);
    g_bindings_used.store(modes.native == 1, std::memory_order_relaxed);
    g_pipelines_used.store(modes.native == 1 || modes.draws == 1, std::memory_order_relaxed);
    g_pipelines_compared.store(modes.native != 1 && modes.draws == 2, std::memory_order_relaxed);
    g_on.store(true, std::memory_order_release);
    return true;
}

bool On() {
    return g_on.load(std::memory_order_relaxed);
}

bool Compared() {
    return g_compared.load(std::memory_order_relaxed);
}

bool BindingsCompared() {
    return g_bindings_compared.load(std::memory_order_relaxed);
}

bool BindingsUsed() {
    return g_bindings_used.load(std::memory_order_relaxed);
}

bool PipelinesUsed() {
    return g_pipelines_used.load(std::memory_order_relaxed);
}

bool PipelinesCompared() {
    return g_pipelines_compared.load(std::memory_order_relaxed);
}

void NoteBound(std::uint64_t state) {
    g_bound = state;
}

void OnDraw(std::uint64_t context, std::uint64_t pending, std::uint32_t count) {
    Current& current = g_current;
    g_bound = 0;
    current.pending = pending;
    current.context = context;
    current.record = RecordOf(pending);
    current.count = count;
    current.set = current.record != 0;
}

void Stamp(std::uint64_t record_address, std::uint32_t count, Writer writer) {
    Current& current = g_current;
    Slot& slot = SlotFor(record_address);
    if (!current.set || current.count != count) {
        // Not a GX draw with a record (GX's own draws, YEBIS's, a hull draw): whatever waited here is stale now.
        g_tally.foreign.fetch_add(1, std::memory_order_relaxed);
        if (slot.address.load(std::memory_order_relaxed) == record_address) slot.sequence.store(0, std::memory_order_relaxed);
        return;
    }
    current.set = false;
    const u64 sequence = g_next.fetch_add(1, std::memory_order_relaxed) + 1;
    Payload& payload = PayloadOf(sequence);
    payload.sequence.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    Capture(payload.state, current.pending, current.context, g_bound);
    payload.state.record = current.record;
    payload.sequence.store(sequence, std::memory_order_release);
    // Published: the slot's fields, then its sequence (what Take reads first).
    slot.sequence.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.mixed.store(current.record ^ record_address, std::memory_order_relaxed);
    slot.address.store(record_address, std::memory_order_relaxed);
    slot.key.store(KeyOf(writer, count), std::memory_order_relaxed);
    slot.sequence.store(sequence, std::memory_order_release);
    g_tally.stamped.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t Take(std::uint64_t address, Writer writer, std::uint32_t count, bool rect_list) {
    g_taken_sequence = 0;
    Tally& t = g_tally;
    if (!g_slots) return 0;
    if ((++t.takes & 1023) == 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now - t.last >= std::chrono::seconds(10)) {
            t.last = now;
            Report();
        }
    }
    Slot& slot = SlotFor(address);
    u64 sequence = slot.sequence.load(std::memory_order_acquire);
    const u64 at = slot.address.load(std::memory_order_relaxed);
    const u64 mixed = slot.mixed.load(std::memory_order_relaxed);
    const u64 key = slot.key.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (at != address) {
        ++t.lost;
        return 0;
    }
    if (!sequence) {
        ++t.unstamped;
        return 0;
    }
    // The packet at the stamped address must be the draw the writer wrote there: its opcode and index count.
    if (key != KeyOf(writer, count) || !slot.sequence.compare_exchange_strong(sequence, 0, std::memory_order_relaxed)) {
        ++t.stale;
        return 0;
    }
    if (rect_list) {
        ++t.rect;
        return 0;
    }
    ++t.taken;
    g_taken_sequence = sequence;
    return mixed ^ address;
}

const GxBindings::State* Taken(std::uint64_t record) {
    if (!g_taken_sequence || !record) return nullptr;
    Payload& payload = PayloadOf(g_taken_sequence);
    if (payload.sequence.load(std::memory_order_acquire) != g_taken_sequence || payload.state.record != record) return nullptr;
    return &payload.state;
}

bool Intact() {
    std::atomic_thread_fence(std::memory_order_acquire);
    return g_taken_sequence && PayloadOf(g_taken_sequence).sequence.load(std::memory_order_relaxed) == g_taken_sequence;
}

void NoteDraw(GxBindings::Reason bindings, std::uint32_t kept, bool render) {
    Tally& t = g_tally;
    ++t.draws;
    if (bindings == GxBindings::Covered) ++t.covered;
    else if (bindings < GxBindings::kReasons) ++t.reasons[bindings];
    t.kept_words += kept;
    ++(render ? t.render : t.no_render);
}

void NoteWord(std::uint32_t stage, std::uint32_t flat, std::uint32_t ours, std::uint32_t old, std::uint64_t program) {
    ++g_tally.words;
    if (ours == old) return;
    ++g_tally.words_differ;
    if (LogDifference()) {
        std::printf("GX records: binding differs, shader %016llx stage %u flat word %u: record %08x, old path %08x\n",
                    static_cast<unsigned long long>(program), stage, flat, ours, old);
    }
}

void NoteRegister(std::uint16_t index, std::uint32_t ours, std::uint32_t old) {
    ++g_tally.registers;
    if (ours == old) return;
    ++g_tally.registers_differ;
    Difference& d = g_tally.register_differences[GxBindings::RegisterName(index)];
    if (!d.count++) {
        d.ours = ours;
        d.old = old;
    }
    if (LogDifference()) {
        std::printf("GX records: register %s (%#x) differs: record %08x, registers %08x\n", GxBindings::RegisterName(index), index,
                    ours, old);
    }
}

void NoteTarget(int target, std::uint64_t ours, std::uint64_t old) {
    ++g_tally.targets;
    if (ours == old) return;
    ++g_tally.targets_differ;
    if (LogDifference()) {
        std::printf("GX records: %s target %d differs: record %#llx, registers %#llx\n", target == -2 ? "index" : target < 0 ? "depth" : "color",
                    target, static_cast<unsigned long long>(ours), static_cast<unsigned long long>(old));
    }
}
} // namespace BbEngine::GxRecords
