// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S1-F88, sun part): volumetric sunlight. Ray-marched in-scattering from
// the game's sun shadow map at half resolution (integrated after the shadow-resolve draw), tinted
// with the scene's resolved sun colour (the directional lighting table draw), filtered and added
// into the RGBA16F scene before the game's HDR post pass. Lantern's lamp fog (point_volumetric,
// lamp_fog_lights.h, RtLamps::TileFamily) is not ported: its image stays zero.
// Switch: BB_FX_SUN_SHAFTS (vk_visual_effects.h).

#pragma once

#include <chrono>
#include <initializer_list>
#include <memory>
#include <span>

#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_contact_shadow.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {
class Instance;
class Runtime;
class SceneTargets;
class Scheduler;

class VolumetricLight {
public:
    VolumetricLight(const Instance& instance, Scheduler& scheduler,
                    VideoCore::TextureCache& texture_cache, Runtime& runtime,
                    SceneTargets& scene_targets);
    ~VolumetricLight();

    /// A new G-buffer pass or frame: what the last integration found no longer applies.
    void Reset() {
        ready = tinted = false;
        scene = {};
        queued_integrate = queued_tint = false;
    }
    /// bbport: the shadow-resolve and lighting-table draws queue their pass from the bind hook;
    /// it is recorded before the next draw's targets (Flush), outside any rendering.
    void QueueIntegrate(VideoCore::ImageId shadow_target, const vk::DescriptorImageInfo& depth,
                        const ContactShadow::Inputs& inputs) {
        queued_integrate = true;
        queued_target = shadow_target;
        queued_depth = depth;
        queued_inputs = inputs;
    }
    void QueueTint(const vk::DescriptorBufferInfo& lighting, u32 offset_bytes) {
        queued_tint = true;
        queued_lighting = lighting;
        queued_offset = offset_bytes;
    }
    void Flush() {
        const bool tint_now = queued_tint; // Integrate's Reset clears the queue
        queued_tint = false;
        if (queued_integrate) {
            queued_integrate = false;
            Integrate(queued_target, queued_depth, queued_inputs);
        }
        if (tint_now) {
            Tint(queued_lighting, queued_offset);
        }
    }
    /// The shadow-resolve draw's inputs (checked by the rasterizer) and its scene depth binding.
    void Integrate(VideoCore::ImageId shadow_target, const vk::DescriptorImageInfo& depth,
                   const ContactShadow::Inputs& inputs);
    /// The directional lighting table draw: its first buffer and its byte offset.
    void Tint(const vk::DescriptorBufferInfo& lighting, u32 offset_bytes);
    void Scene(VideoCore::ImageId color);
    /// Before the game's HDR post pass: adds the light into the scene noted by Scene().
    void Composite();

private:
    struct Pass {
        vk::UniqueDescriptorSetLayout set;
        vk::UniquePipelineLayout layout;
        vk::UniquePipeline pipeline;
    };
    bool Ready();
    bool CreatePass(Pass& pass, std::initializer_list<vk::DescriptorType> types,
                    std::span<const u32> code, u32 push_size, const char* name);
    void EnsureImage(u32 width, u32 height);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    SceneTargets& scene_targets;
    Pass integrate, repair, tint, filter, composite;
    std::unique_ptr<VideoCore::Buffer> tint_state;
    std::chrono::steady_clock::time_point tint_time{};
    vk::UniqueSampler sampler;
    VideoCore::UniqueImage fog;
    vk::UniqueImageView fog_view;
    VideoCore::UniqueImage filtered_fog;
    vk::UniqueImageView filtered_view;
    VideoCore::UniqueImage repair_fog;
    vk::UniqueImageView repair_view;
    VideoCore::UniqueImage point_fog; ///< lamp fog's target in Lantern: cleared, read as zero
    vk::UniqueImageView point_view;
    VideoCore::UniqueImage depth_snapshot;
    vk::UniqueImageView depth_view;
    VideoCore::ImageId scene{};
    u64 scene_uid = 0;
    bool queued_integrate = false, queued_tint = false;
    VideoCore::ImageId queued_target{};
    vk::DescriptorImageInfo queued_depth{};
    ContactShadow::Inputs queued_inputs{};
    vk::DescriptorBufferInfo queued_lighting{};
    u32 queued_offset = 0;
    u32 depth_width = 0, depth_height = 0;
    u32 width = 0, height = 0;
    float strength = 0.08f;
    float reach = 40.0f;
    float density = 0.025f;
    float anisotropy = 0.4f;
    u32 steps = 16; ///< Lantern: 32 (Adreno: half)
    bool ready = false;
    bool tinted = false;
    bool tried = false;
    bool failed = false;
    u64 skipped_frames = 0;
    bool composite_reported = false;
    bool tint_reported = false;
};

} // namespace Vulkan
