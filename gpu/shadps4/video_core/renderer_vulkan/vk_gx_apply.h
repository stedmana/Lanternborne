// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's ApplyGxRecord (vk_rasterizer.cpp, S3-32 stage 5), Android port, in a file of its own so the
// rasterizer keeps one call: a GX draw's record (gx/gx_records.h) against what the command processor's registers
// hold for the same draw.
#pragma once

#include "common/types.h"

namespace AmdGpu {
union Regs;
}

namespace Vulkan {
class GraphicsPipeline;
}

namespace Vulkan::GxApply {
/// BB_GX_RECORDS=2 (compare): the render state, the render target and index addresses the record holds against the
/// registers, counted by reason (gx/gx_records.h NoteRegister / NoteTarget / NoteDraw; the first differences are logged).
/// BB_GX_NATIVE=2: the record's bindings against the walker's: every word of each stage's flattened user data a fill
/// plan can source from the record (per shader and GX shader object, from the table plan), and the vertex streams' V#s.
/// Reads only: the draw goes on as the registers and the walker say.
void Compare(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, u64 gx_record, bool is_indexed);
} // namespace Vulkan::GxApply
