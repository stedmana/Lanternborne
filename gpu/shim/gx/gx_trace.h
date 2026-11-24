// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine gpu/shim/engine/gx_trace.h (S3-32 stage 3, LANTERN_GX_TRACE; BB_GX_TRACE=1 on Android). The
// hooks are native hook slots in bbport_lantern_hooks_gx_native.cpp: GX's nine draw and dispatch methods (OnMethod)
// and, instead of Lantern's native Gnm draw writers (BB_NATIVE_CALLS), observe-only slots in the game's three Gnm
// draw writers where the packet's place is known (Stamp: its address in the command buffer). The command processor
// (liverpool.cpp) checks each draw packet against what GX had pending (Check); the rasterizer matches the resources
// of the draw's shaders against GX's slots (TakeSample, NoteResource). Observation and comparison only.
#pragma once
#include <cstddef>
#include <cstdint>

namespace BbEngine::GxTrace {
struct Seen {
    std::uint64_t programs[6];
    std::uint64_t index_base;
    std::uint64_t color[8];
    std::uint64_t depth;
    std::uint32_t index_count;
    std::uint32_t index_type;
    std::uint32_t primitive;
    std::uint32_t indexed;
    float viewport[4];
    const std::uint32_t* user_data[5];
};

enum Method { Dispatch, DispatchIndirect, Draw, DrawIndexed, DrawInstanced, DrawIndexedInstanced, DrawInstancedIndirect,
              DrawIndexedInstancedIndirect, CommitState, kMethods };

/// Before the hooks: the image's base (the rename lookup is called in it) and the sample pools.
void Start(std::uint64_t image);
bool On();
/// At a GX method's entry (rdi: the context, rsi: its pending state, edx: the count of a direct draw).
void OnMethod(int method, std::uint64_t context, std::uint64_t pending, std::uint32_t count);
/// In a Gnm draw writer, where the packet goes (`record_address`), with its index count.
void Stamp(std::uint64_t record_address, std::uint32_t count);
/// The command processor at that draw packet (its guest address).
void Check(std::uint64_t record_address, const Seen& seen);
const void* TakeSample();
enum ResourceKind { ResourceImage, ResourceBuffer, ResourceSampler };
void NoteResource(const void* sample, ResourceKind kind, const void* sharp, bool wide);
} // namespace BbEngine::GxTrace
