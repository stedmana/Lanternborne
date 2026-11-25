// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's ApplyGxRecord (vk_rasterizer.cpp, S3-32 stage 5), Android port; see vk_gx_apply.h.
#include "video_core/renderer_vulkan/vk_gx_apply.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "gx/gx_bindings.h"
#include "gx/gx_records.h"
#include "shader_recompiler/info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

namespace Vulkan::GxApply {
namespace {
namespace Gx = BbEngine::GxBindings;
using Shader::Native::TablePlan;

static_assert(sizeof(Gx::Entry) == sizeof(TablePlan::Entry), "GxBindings::Entry is the table plan's entry");

constexpr Shader::SwStage kStages[Gx::kStages] = {Shader::SwStage::Vertex, Shader::SwStage::Fragment};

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

/// Where each word of a shader's flattened user data comes from in a record: per GX shader object and shader program.
struct FillOp {
    u16 flat;
    u8 dynamic;
    Gx::Fill fill;
    u32 offset;
};
struct FillPlan {
    const Shader::Info* info = nullptr;
    u64 shader = 0;
    u64 inputs_hash = 0;
    u32 size = 0;
    std::vector<FillOp> ops;
    Gx::Reason reason = Gx::Covered;
};

/// The record's bindings for the stages' flattened user data. A stage in `unfilled` (BB_GX_NATIVE=1: the pipeline was
/// restored without the walker) gets its words from the record, or the walker when the record cannot (a word with no
/// source, an unbound slot: counted by reason). With `compare` (BB_GX_NATIVE=2) the words go into a copy and are
/// compared with what the walker made. Returns the first reason a stage's bindings are not covered, Covered when all are.
Gx::Reason FillStages(const Gx::State& state, const GraphicsPipeline* pipeline, u32 unfilled, bool compare) {
    thread_local std::unordered_map<u64, FillPlan> plans;
    thread_local std::vector<Gx::Fill> fills;
    thread_local std::vector<u32> scratch;
    Gx::Reason bindings = Gx::Covered;
    for (u32 s = 0; s < Gx::kStages; ++s) {
        const bool fill = (unfilled >> s) & 1;
        if (!fill && !compare) {
            continue;
        }
        Shader::Info* const info = const_cast<Shader::Info*>(pipeline->GetStages()[u32(kStages[s])]);
        if (!info) {
            continue;
        }
        const Gx::Stage& stage = state.stages[s];
        std::vector<u32>& flat = info->flattened_ud_buf;
        const TablePlan& table_plan = info->table_plan;
        const u32 size = u32(flat.size());
        if (plans.size() > 8192) {
            plans.clear();
        }
        FillPlan& plan = plans[reinterpret_cast<u64>(info) * 0x9E3779B97F4A7C15ull ^ stage.shader];
        if (plan.info != info || plan.shader != stage.shader || plan.inputs_hash != stage.inputs_hash ||
            plan.size != size) {
            plan.info = info;
            plan.shader = stage.shader;
            plan.inputs_hash = stage.inputs_hash;
            plan.size = size;
            plan.ops.clear();
            fills.assign(size, Gx::Fill{});
            const Gx::Plan entries{reinterpret_cast<const Gx::Entry*>(table_plan.entries.data()),
                                   u32(table_plan.entries.size()), table_plan.valid};
            plan.reason = size > 0xffff ? Gx::Outside : Gx::Prepare(stage, entries, size, fills.data());
            for (u32 f = 0; f < size && plan.reason == Gx::Covered; ++f) {
                if (fills[f].from == Gx::FromNone) {
                    continue;
                }
                const bool table = f >= TablePlan::FirstFlat;
                const TablePlan::Entry* entry = table ? &table_plan.entries[f - TablePlan::FirstFlat] : nullptr;
                plan.ops.push_back({u16(f), u8(entry && entry->expr_len), fills[f], entry ? entry->offset : 0});
            }
        }
        Gx::Reason reason = state.reason != Gx::Covered ? static_cast<Gx::Reason>(state.reason) : plan.reason;
        // A comparison puts the record's words in a copy: the draw keeps the walker's.
        u32* out = flat.data();
        if (!fill) {
            scratch.assign(flat.begin(), flat.end());
            out = scratch.data();
        }
        for (const FillOp& op : plan.ops) {
            if (reason != Gx::Covered) {
                break;
            }
            const u32 offset = op.dynamic ? table_plan.Offset(table_plan.entries[op.flat - TablePlan::FirstFlat], out) : op.offset;
            reason = Gx::Value(state, s, op.fill, offset, out[op.flat]);
        }
        if (reason != Gx::Covered) {
            bindings = bindings == Gx::Covered ? reason : bindings;
            if (fill) {
                info->RefreshFlatBuf(); // (some words may be filled already: the walker overwrites them all)
            }
            continue;
        }
        if (!fill) {
            for (const FillOp& op : plan.ops) {
                BbEngine::GxRecords::NoteWord(s, op.flat, out[op.flat], flat[op.flat], info->pgm_hash);
            }
        }
    }
    return bindings;
}

/// The vertex streams' V#s the record holds against what the rasterizer reads from the tables for the fetch shader.
void CompareVertexStreams(const Gx::State& state, const GraphicsPipeline* pipeline) {
    const auto& fetch = pipeline->GetFetchShader();
    if (!fetch) {
        return;
    }
    const Shader::Info& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    for (const auto& attrib : fetch->attributes) {
        u32 words[4];
        if (!Gx::VertexWords(state, attrib.dword_offset, words)) {
            continue;
        }
        AmdGpu::Buffer ours{};
        std::memcpy(&ours, words, sizeof words);
        ours.base_address += attrib.inst_offset;
        if (attrib.data_format) {
            ours.data_format = attrib.data_format;
            ours.num_format = attrib.num_format;
        }
        const AmdGpu::Buffer old = attrib.GetSharp(vs);
        for (u32 w = 0; w < 4; ++w) {
            BbEngine::GxRecords::NoteWord(2, attrib.dword_offset + w, reinterpret_cast<const u32*>(&ours)[w],
                                          reinterpret_cast<const u32*>(&old)[w], vs.pgm_hash);
        }
    }
}
} // namespace

void Run(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, u64 gx_record, bool is_indexed, u32 unfilled) {
    static const bool layout = RegisterLayoutMatches(regs);
    const Gx::State* taken = BbEngine::GxRecords::Taken(gx_record);
    // The record is copied out of its pool slot (a later draw may reuse it while it is read); Intact tells whether it
    // held meanwhile, and a record that did not is not used (the stages it should have filled take the walker).
    thread_local Gx::State copy;
    if (taken) {
        std::memcpy(&copy, taken, sizeof copy);
    }
    if (!taken || !BbEngine::GxRecords::Intact()) {
        for (u32 s = 0; s < Gx::kStages; ++s) {
            if ((unfilled >> s) & 1) {
                const_cast<Shader::Info*>(pipeline->GetStages()[u32(kStages[s])])->RefreshFlatBuf();
            }
        }
        BbEngine::GxRecords::NoteDraw(Gx::NoState, 0, false);
        return;
    }
    const Gx::State& state = copy;
    const Gx::Render& render = state.render;
    Gx::Reason bindings = Gx::Covered;
    if (unfilled || BbEngine::GxRecords::BindingsCompared()) {
        bindings = FillStages(state, pipeline, unfilled, BbEngine::GxRecords::BindingsCompared());
        if (BbEngine::GxRecords::BindingsCompared() && bindings == Gx::Covered) {
            CompareVertexStreams(state, pipeline);
        }
    }
    if (BbEngine::GxRecords::Compared()) {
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
    }
    BbEngine::GxRecords::NoteDraw(bindings, 0, layout);
}
} // namespace Vulkan::GxApply
