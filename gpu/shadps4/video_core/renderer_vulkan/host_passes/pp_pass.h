//  SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Frame;
}

namespace Vulkan::HostPasses {

class PostProcessingPass {
public:
    struct Settings {
        float gamma = 1.0f;
        u32 hdr = 0;
        u32 srgb_input = 0;
        // bbport (Lantern S1-F92): HDR10 output (post_process.frag); the levels in nits.
        // 2: native HDR mode with this frame's gain map (the HDR_NATIVE pipeline, Render's `gain`).
        u32 hdr10 = 0;
        float paper_white = 200.0f;
        float peak = 1000.0f;
        float boost = 0.25f;
    };
    static_assert(sizeof(Settings) == 28, "post_process.frag's push constant block");

    void Create(vk::Device device, vk::Format surface_format);

    /// `gain` (bbport, native HDR, with settings.hdr10 == 2): the frame's gain map, sampled in
    /// General layout by the HDR_NATIVE variant of the pass. Without it the pass is as before.
    void Render(vk::CommandBuffer cmdbuf, vk::ImageView input, vk::Extent2D input_size,
                Frame& output, Settings settings, vk::ImageView gain = {});

    /// bbport: the HDR_NATIVE variant exists (made only when native HDR mode is requested).
    [[nodiscard]] bool HasNative() const noexcept {
        return bool(native_pipeline);
    }

private:
    vk::UniquePipeline pipeline{};
    vk::UniquePipelineLayout pipeline_layout{};
    vk::UniqueDescriptorSetLayout desc_set_layout{};
    vk::UniquePipeline native_pipeline{};
    vk::UniquePipelineLayout native_pipeline_layout{};
    vk::UniqueDescriptorSetLayout native_desc_set_layout{};
    vk::UniqueSampler sampler{};
};

} // namespace Vulkan::HostPasses
