// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's pipeline-from-a-GX-record route (vk_pipeline_cache.cpp gx_pipelines / RestoreGxPipeline,
// S3-32 stage 5), Android port, in a file of its own so the pipeline cache keeps one wrapper around its selection.
// A GX draw's record (gx/gx_records.h) is keyed by what picks the draw's pipeline: shaders, input layout, topology,
// state objects, targets and the views, samplers and constant buffers the shaders' tables name. A record seen before
// gives its pipeline at once, without the registers' key (RefreshGraphicsKey) and the shaders' specialization; a new one
// goes the registers' way and is remembered. BB_GX_DRAWS=2 always goes the registers' way and counts a record that would
// have chosen another pipeline.
#pragma once

#include <unordered_map>

#include "common/types.h"

namespace AmdGpu {
union Regs;
}

namespace Vulkan {
class GraphicsPipeline;

class GxPipelines {
public:
    /// The pipeline remembered for `record`, its stages' programs (address, user data) set from the registers as the
    /// registers' way sets them. Their flattened user data are refreshed by the walker, or (`fill`: BB_GX_NATIVE=1)
    /// copied from the user data registers only and left for the record to fill (Unfilled: the stages' bits). Null when
    /// the record is new or the draw is not a vertex and pixel draw: take the registers' way.
    const GraphicsPipeline* Route(const AmdGpu::Regs& regs, u64 record, bool fill);
    /// A draw's pipeline chosen the registers' way: remembered for its record; with `compare` a record that chose
    /// another pipeline is counted (and the first ones logged).
    void Note(const AmdGpu::Regs& regs, u64 record, const GraphicsPipeline* pipeline, bool compare);
    /// Bit 0 the vertex stage, bit 1 the pixel stage: their flattened user data wait for the record (after Route).
    [[nodiscard]] u32 Unfilled() const noexcept {
        return unfilled;
    }
    void ClearUnfilled() noexcept {
        unfilled = 0;
    }
    /// Pipelines are chosen another way now (the object motion switch): what was remembered no longer holds.
    void Clear();

private:
    bool Restore(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, bool fill);
    void Report();

    std::unordered_map<u64, const GraphicsPipeline*> memo;
    u32 unfilled = 0;
    u64 hits = 0, misses = 0, differ = 0, unrestorable = 0;
};
} // namespace Vulkan
