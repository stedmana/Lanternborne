// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's pipeline-from-a-GX-record route, Android port; see vk_gx_pipelines.h.
#include "video_core/renderer_vulkan/vk_gx_pipelines.h"

#include <cstdio>
#include <cstring>

#include "shader_recompiler/info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

namespace Vulkan {
namespace {
/// A record is remembered with the pipeline of a vertex and pixel draw only (Lantern's rule).
bool VertexAndPixelOnly(const AmdGpu::Regs& regs) {
    return regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs;
}
} // namespace

bool GxPipelines::Restore(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, bool fill) {
    if (!VertexAndPixelOnly(regs)) {
        return false;
    }
    const auto stages = pipeline->GetStages();
    const auto restore = [&](Shader::SwStage sw, Shader::HwStage hw, u32 bit) {
        auto* info = const_cast<Shader::Info*>(stages[u32(sw)]);
        if (!info) {
            return true;
        }
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(hw));
        if (!pgm || !pgm->Address<u32*>()) {
            return false;
        }
        info->pgm_base = reinterpret_cast<VAddr>(pgm->Address<u32*>());
        info->user_data = pgm->user_data;
        if (fill && info->table_plan.valid && !info->tables_pending &&
            info->table_plan.flat_dwords == info->srt_info.flattened_bufsize_dw) {
            info->flattened_ud_buf.resize(info->srt_info.flattened_bufsize_dw);
            std::memcpy(info->flattened_ud_buf.data(), info->user_data.data(), info->user_data.size_bytes());
            unfilled |= bit;
        } else {
            info->RefreshFlatBuf();
        }
        return true;
    };
    const bool restored = restore(Shader::SwStage::Vertex, Shader::HwStage::Vertex, 1) &&
                          restore(Shader::SwStage::Fragment, Shader::HwStage::Fragment, 2);
    if (!restored) {
        unfilled = 0;
    }
    return restored;
}

const GraphicsPipeline* GxPipelines::Route(const AmdGpu::Regs& regs, u64 record, bool fill) {
    unfilled = 0;
    const auto found = memo.find(record);
    if (found == memo.end()) {
        ++misses;
        Report();
        return nullptr;
    }
    ++hits;
    Report();
    if (!Restore(regs, found->second, fill)) {
        ++unrestorable;
        return nullptr;
    }
    return found->second;
}

void GxPipelines::Note(const AmdGpu::Regs& regs, u64 record, const GraphicsPipeline* pipeline, bool compare) {
    if (!pipeline || !VertexAndPixelOnly(regs)) {
        return;
    }
    const auto found = memo.find(record);
    if (found != memo.end()) {
        if (compare && found->second != pipeline) {
            ++differ;
            if (differ <= 16) {
                std::printf("GX records: a record chose another pipeline than the registers (%llu so far)\n",
                            static_cast<unsigned long long>(differ));
            }
        }
        return;
    }
    if (memo.size() >= (1u << 18)) {
        memo.clear();
    }
    memo.emplace(record, pipeline);
}

void GxPipelines::Clear() {
    memo.clear();
    unfilled = 0;
}

void GxPipelines::Report() {
    if (((hits + misses) & 0xfffff) != 0xfffff) {
        return;
    }
    std::printf("GX records: pipelines %llu from the record, %llu from the registers and remembered (%zu), %llu records not "
                "restorable (a stage without a program), %llu differ\n",
                static_cast<unsigned long long>(hits), static_cast<unsigned long long>(misses), memo.size(),
                static_cast<unsigned long long>(unrestorable), static_cast<unsigned long long>(differ));
    std::fflush(stdout);
}
} // namespace Vulkan
