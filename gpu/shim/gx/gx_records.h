// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine gpu/shim/engine/gx_records.h (S3-32 stage 5, GX records; BB_GX_RECORDS on Android), Android port.
// At each GX draw with no hull, domain or geometry shader the hooks (bbport_lantern_hooks_gx_native.cpp) read what the
// draw has pending (shaders, state objects, targets, the descriptors the shaders' input tables name, constant buffers
// at their current address) into a record (GxBindings::State) and key it by a hash of what picks the draw's pipeline.
// Lantern writes the record's key into the draw packet (its native Gnm writers, BB_NATIVE_CALLS); here the game's own
// writers stay and the record waits under the packet's address (the trace's way), with the packet's kind and index
// count as its check. The command processor takes it at the draw packet (liverpool.cpp) and the rasterizer compares it
// with the registers (BB_GX_RECORDS=2, vk_gx_apply.cpp) or uses it: the pipeline cache looks the pipeline up by the key
// (BB_GX_DRAWS, vk_gx_pipelines.cpp) and the stage's flattened user data are filled from the record (BB_GX_NATIVE=1) or
// compared with the walker's (BB_GX_NATIVE=2). BB_GX_RECORDS=1 builds and takes them without comparing.
// Not ported: the whole-draw feed (GX_WHOLE: owed registers, stage A/B from the record), see gx5.md.
#pragma once
#include "gx/gx_bindings.h"
#include <cstddef>
#include <cstdint>

namespace BbEngine::GxRecords {
/// The draw writers' kinds: a record waits for a packet of its writer's opcode and index count.
enum Writer : std::uint8_t { WriterAuto, WriterIndex, WriterIndexOffset, kWriters };

/// The modes of the parts that ride on the records (every one 0 for off):
/// - `records` (BB_GX_RECORDS): 1 records built and taken (counted), 2 also compared with the registers (render state,
///   targets, index base);
/// - `native` (BB_GX_NATIVE): 1 the bindings come from the record (the walker is skipped where the record covers them; it
///   needs the pipeline from the record, so it implies `draws` 1), 2 compared with the walker's (the flattened user data
///   and the vertex streams' V#s);
/// - `draws` (BB_GX_DRAWS): 1 the pipeline comes from the record (the registers' key and the shaders' specialization are
///   skipped for a record seen before), 2 compared with the registers' choice.
struct Modes {
    int records = 0, native = 0, draws = 0;
};
/// Before the hooks (`image`: the guest image's base). False when the records stay off.
bool Start(std::uint64_t image, const Modes& modes);
bool On();
bool Compared();
bool BindingsCompared();
bool BindingsUsed();
bool PipelinesUsed();
bool PipelinesCompared();

/// At the entry of GX's four draw methods (Draw, DrawIndexed, DrawInstanced, DrawIndexedInstanced): the context,
/// its pending state and the draw's count (a direct draw's, edx).
void OnDraw(std::uint64_t context, std::uint64_t pending, std::uint32_t count);
/// At the entry of GX's bind (0x26bc320, rdi: its bind state): where the spill words, the shared block and the vertex
/// table of the draw being made are (the record reads them with the draw's other state).
void NoteBound(std::uint64_t state);
/// In a Gnm draw writer, where the packet goes (`record_address`), with its index count.
void Stamp(std::uint64_t record_address, std::uint32_t count, Writer writer);
/// The command processor at a draw packet (`address`: its guest address, `writer`: its opcode's, `count`: its index
/// count): the record's key, or 0 when GX made none for it. A rect list draw (GX's own) is counted and gives 0.
std::uint64_t Take(std::uint64_t address, Writer writer, std::uint32_t count, bool rect_list);
/// The record's state while the draw is handled (null when it was overwritten meanwhile).
const GxBindings::State* Taken(std::uint64_t record);
/// Still the same after it was read.
bool Intact();

void NoteDraw(GxBindings::Reason bindings, std::uint32_t kept, bool render);
void NoteWord(std::uint32_t stage, std::uint32_t flat, std::uint32_t ours, std::uint32_t old, std::uint64_t program);
void NoteRegister(std::uint16_t index, std::uint32_t ours, std::uint32_t old);
void NoteTarget(int target, std::uint64_t ours, std::uint64_t old);
} // namespace BbEngine::GxRecords
