// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's ApplyGxRecord (vk_rasterizer.cpp, S3-32 stage 5), Android port; see vk_gx_apply.h.
#include "video_core/renderer_vulkan/vk_gx_apply.h"

#include <array>
#include <cstdio>

#include "gx/gx_bindings.h"
#include "gx/gx_records.h"
#include "video_core/amdgpu/liverpool.h"

namespace Vulkan::GxApply {
namespace {
namespace Gx = BbEngine::GxBindings;

/// Whether the registers' layout is the one GX's flushes write (Lantern's check of the same offsets): else the record's
/// render state is not compared.
bool RegisterLayoutMatches(const AmdGpu::Regs& regs) {
    const auto at = [&](const void* field) {
        return u32(reinterpret_cast<const u32*>(field) - regs.reg_array.data()) - AmdGpu::Regs::ContextRegWordOffset;
    };
    const bool same = at(&regs.color_target_mask) == 0x8e && at(&regs.blend_control[0]) == 0x1e0 &&
                      at(&regs.blend_constants) == 0x105 && at(&regs.depth_control) == 0x200 &&
                      at(&regs.stencil_control) == 0x10b && at(&regs.stencil_ref_front) == 0x10c &&
                      at(&regs.stencil_ref_back) == 0x10d && at(&regs.clipper_control) == 0x204 &&
                      at(&regs.polygon_control) == 0x205 && at(&regs.viewports[0]) == 0x10f &&
                      at(&regs.viewport_depths[0]) == 0xb4 && at(&regs.viewport_scissors[0]) == 0x94 &&
                      at(&regs.color_buffers[0]) == 0x318 && at(&regs.depth_buffer) == 0x10;
    if (!same) {
        std::printf("GX records: the register layout is not GX's; render state is not compared\n");
    }
    return same;
}
} // namespace

void Compare(const AmdGpu::Regs& regs, u64 gx_record, bool is_indexed) {
    static const bool layout = RegisterLayoutMatches(regs);
    const Gx::State* state = BbEngine::GxRecords::Taken(gx_record);
    if (!state) {
        BbEngine::GxRecords::NoteDraw(Gx::NoState, 0, false);
        return;
    }
    // The record is copied out of its pool slot (a later draw may reuse it); Intact tells whether it held meanwhile.
    const Gx::Render render = state->render;
    if (!BbEngine::GxRecords::Intact()) {
        BbEngine::GxRecords::NoteDraw(Gx::NoState, 0, false);
        return;
    }
    if (render.index_known && is_indexed) {
        BbEngine::GxRecords::NoteTarget(-2, render.index_base, regs.index_base_address.Address());
    }
    if (layout) {
        std::array<Gx::Register, Gx::kMaxRegisters> list;
        const u32 count = Gx::Registers(render, list.data());
        for (u32 i = 0; i < count; ++i) {
            BbEngine::GxRecords::NoteRegister(list[i].index, list[i].value,
                                              regs.reg_array[AmdGpu::Regs::ContextRegWordOffset + list[i].index]);
        }
    }
    for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS && i < 8; ++i) {
        if (render.color[i]) {
            BbEngine::GxRecords::NoteTarget(int(i), render.color[i], regs.color_buffers[i].Address());
        }
    }
    if (render.depth) {
        BbEngine::GxRecords::NoteTarget(-1, render.depth, regs.depth_buffer.DepthAddress());
    }
    BbEngine::GxRecords::NoteDraw(Gx::Covered, 0, layout);
}
} // namespace Vulkan::GxApply
