// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S1-F87): contact shadows and PCSS on the game's sun shadow mask, a
// compute pass after the game's shadow resolve (and its blur). Lantern's ray-traced sun shadow
// path (RtShadow) is not ported. Switches: BB_FX_CONTACT_SHADOWS, BB_FX_PCSS (vk_visual_effects.h).

#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {
class CameraMotion;
class Instance;
class Runtime;
class SceneTargets;
class Scheduler;

class ContactShadow {
public:
    ContactShadow(const Instance& instance, Scheduler& scheduler,
                  VideoCore::TextureCache& texture_cache, Runtime& runtime,
                  SceneTargets& scene_targets, CameraMotion& camera_motion);
    ~ContactShadow();

    /// The shadow-resolve draw's resources, checked by the rasterizer (vk_rasterizer_effects.cpp).
    struct Inputs {
        vk::Buffer constants;
        vk::DeviceSize constants_offset = 0;
        vk::DeviceSize constants_range = 0;
        vk::Buffer uniforms;
        vk::DeviceSize uniforms_offset = 0;
        vk::DeviceSize uniforms_range = 0;
        vk::ImageView shadow_map;
        vk::ImageLayout shadow_layout = vk::ImageLayout::eUndefined;
        u32 constants_offset_word = 0;
        u32 frame_index = 0;
    };

    void OnShadowDraw(VideoCore::ImageId target, const Inputs& inputs);
    void OnBlurDraw(VideoCore::ImageId target, VAddr source);

    /// Records the pass for the mask queued by OnShadowDraw/OnBlurDraw, before the next draw's
    /// targets (`native_blur`: the next draw is the game's blur of that mask: wait for it).
    void Flush(bool native_blur = false);
    /// The frame ended with a mask still queued: forget it (its bindings are this frame's).
    void Drop() {
        pending = {};
    }

    /// Logs (a few times) why a shadow-resolve draw was left alone, and keeps the game's mask.
    static void Declined(const char* why);

private:
    bool Ready();

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    SceneTargets& scene_targets;
    CameraMotion& camera_motion;

    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    vk::UniquePipeline pipeline;
    vk::UniqueSampler sampler;
    VideoCore::ImageId pending;
    Inputs pending_inputs;
    u32 pending_frame = 0; ///< bbport: BbStats::frame_number at OnShadowDraw; stale ones are dropped
    bool use_contact = false;
    bool use_pcss = false;
    bool use_filter = false;
    float length_m = 0.6f;
    float thickness_m = 0.35f;
    float strength = 0.75f;
    float flip = 1.0f;
    u32 debug = 0;
    float light_tan = 0.02f;
    float max_penumbra_m = 0.3f;
    float min_penumbra_m = 0.0f;
    float bias_m = 0.04f;
    bool tried = false;
    bool failed = false;
    u64 skipped_flushes = 0;
};

} // namespace Vulkan
