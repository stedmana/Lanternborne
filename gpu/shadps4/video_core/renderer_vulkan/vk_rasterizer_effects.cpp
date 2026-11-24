// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S1-F90): the rasterizer's per-draw hooks for the optional visual effects
// (vk_visual_effects.h). They run only when `effects_wanted` is set (an effect switch is on);
// otherwise each draw pays one branch on that member.
#include <bit>
#include <cstring>

#include "video_core/renderer_vulkan/vk_contact_shadow.h"
#include "video_core/renderer_vulkan/vk_effect_shaders.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_ssgi.h"
#include "video_core/renderer_vulkan/vk_visual_effects.h"
#include "video_core/renderer_vulkan/vk_volumetric_light.h"

namespace Vulkan {

namespace {
// Lantern Engine's program hashes (the same GCN program hash here: SsaoHash matches too, and the
// 1.09 shader bundles hold programs with these hashes, tools/lifter_lab).
constexpr u64 ShadowResolveHash = 0xf55643de;    ///< sun shadow mask from the cascades (S1-F87)
constexpr u64 ShadowBlurHash = 0x11ffdfb5;       ///< the game's blur of that mask
constexpr u64 DirectionalTableHash = 0xd92266b9; ///< resolved sun lighting table (S1-F88 tint)
constexpr u64 SceneTargetHash = 0x32e47788;      ///< a draw into the HDR scene (S1-F88)
constexpr u64 HdrPostHash = 0xccbf44a6;          ///< the game's HDR post pass (S1-F88 composite)

u64 FragmentHash(const GraphicsPipeline* pipeline) {
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    return ps ? ps->pgm_hash : 0;
}

/// PushData::buf_offsets[0..3] as one word (the shaders take byte 0 and byte 1).
u32 PackedOffsets(const Shader::PushData& push) {
    static_assert(offsetof(Shader::PushData, buf_offsets) == 80);
    u32 word = 0;
    std::memcpy(&word, push.buf_offsets.data(), sizeof(word));
    return word;
}
} // namespace

void Rasterizer::EffectsBeforeTargets(const GraphicsPipeline* pipeline) {
    const u64 hash = FragmentHash(pipeline);
    if (volumetric_light) {
        volumetric_light->Flush(); // first: it reads the depth binding as the earlier draw left it
        if (hash == HdrPostHash) {
            volumetric_light->Composite();
        }
    }
    if (contact_shadow) {
        contact_shadow->Flush(hash == ShadowBlurHash);
    }
}

void Rasterizer::EffectsAfterTargets(const GraphicsPipeline* pipeline) {
    const bool gbuffer = std::popcount(pipeline->GetGraphicsKey().mrt_mask) >= 5 && db_desc.first;
    if (gbuffer && volumetric_light) {
        volumetric_light->Reset();
    }
    if (!ssgi) {
        return;
    }
    // S1-F89: the G-buffer pass (5+ targets; target 0 albedo, target 2 normals) and the AO target
    // (only known when GTAO replaced the game's SSAO, as in Lantern).
    if (gbuffer) {
        ssgi->OnGBufferDraw(db_desc.first, cb_descs[2].first, cb_descs[0].first);
    }
    if (cb_descs[0].first && EffectShaders::GtaoActive() &&
        FragmentHash(pipeline) == EffectShaders::SsaoHash) {
        ssgi->OnAoDraw(cb_descs[0].first);
    }
}

void Rasterizer::EffectsBlendedScene() {
    if (ssgi) {
        ssgi->OnOpaqueScene(cb_descs[0].first, db_desc.first, upscaler->Jitter());
    }
}

void Rasterizer::EffectsOnFrameStart() {
    if (contact_shadow) {
        contact_shadow->Drop();
    }
    if (ssgi) {
        ssgi->OnFrameEnd();
    }
    if (volumetric_light) {
        volumetric_light->Reset();
    }
}

void Rasterizer::EffectsBeforeBind(const GraphicsPipeline* pipeline) {
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    if (!ps) {
        return;
    }
    // S1-F83: gtao.frag reads its strength from PushData::motion_param (offset 120). The AO pass
    // is not a motion draw and not a UI pass on another aspect ratio (UiEdgeStretch), so nothing
    // else uses that word for it; the checks keep it that way.
    if (ps->pgm_hash == EffectShaders::SsaoHash && EffectShaders::GtaoActive() &&
        !pipeline->GetGraphicsKey().motion_vectors && ui_placement.edge_x == 0.0f) {
        push_data.motion_param = std::bit_cast<u32>(VisualEffects::Get().gtao_strength);
        return;
    }
    if (!cb_descs[0].first || (!contact_shadow && !volumetric_light)) {
        return;
    }
    if (ps->pgm_hash == ShadowBlurHash) {
        if (contact_shadow) {
            contact_shadow->OnBlurDraw(
                cb_descs[0].first, ps->images.empty() ? 0 : ps->images[0].GetSharp(*ps).Address());
        }
        return;
    }
    if (ps->pgm_hash == SceneTargetHash) {
        if (volumetric_light) {
            volumetric_light->Scene(cb_descs[0].first);
        }
        return;
    }
    const bool resolve = ps->pgm_hash == ShadowResolveHash;
    const bool table = ps->pgm_hash == DirectionalTableHash;
    if (!resolve && !table) {
        return;
    }
    // Lantern reads these draws' descriptors by position. Here the fragment stage binds first
    // (SwStage order), with one buffer_infos entry per buffer and, without mip arrays, one
    // image_infos entry per image. Everything else is checked; when it does not hold, the draw is
    // left alone with a log line.
    const u32 offsets = PackedOffsets(push_data);
    const vk::DeviceSize alignment = instance.StorageMinAlignment();
    const bool paged_layer = VideoCore::BufferCache::LayerPagedActive();
    const auto usable = [&](u32 i, vk::DeviceSize bytes) {
        if (i >= ps->buffers.size() || i >= buffer_infos.size()) {
            return false;
        }
        const auto& desc = ps->buffers[i];
        const auto& info = buffer_infos[i];
        if (desc.IsSpecial() || !info.buffer || info.range == VK_WHOLE_SIZE) {
            return false;
        }
        // A paged binding's descriptor is a 32-byte page-table record, not the data.
        if (!desc.is_uniform && Shader::IsPagedBuffer(paged_layer, desc.GetSharp(*ps))) {
            return false;
        }
        const vk::DeviceSize first = (offsets >> (8 * i)) & 0xffu;
        return info.offset % alignment == 0 && info.range >= first + bytes;
    };
    if (table) {
        // S1-F88 tint: buffer 0 holds 72-float records from byte buf_offsets[0].
        if (volumetric_light) {
            if (usable(0, 72 * sizeof(float))) {
                volumetric_light->QueueTint(buffer_infos[0], offsets & 255u);
            } else {
                ContactShadow::Declined("sun shafts: lighting table buffer 0 is not a plain binding");
            }
        }
        return;
    }
    // The shadow resolve: buffer 0 the constants (camera, cascades and splits, dwords 0..83 from
    // its offset), buffer 1 the uniforms (fade, dwords 72 and 73), image 0 the scene depth and
    // image 1 the shadow atlas.
    if (!usable(0, 84 * 4)) {
        ContactShadow::Declined("the constants buffer is not a plain binding of 336+ bytes");
        return;
    }
    ContactShadow::Inputs inputs{
        .constants = buffer_infos[0].buffer,
        .constants_offset = buffer_infos[0].offset,
        .constants_range = buffer_infos[0].range,
        .constants_offset_word = offsets,
    };
    const bool images = ps->images.size() >= 2 && image_infos.size() >= 2 &&
                        ps->images[0].mip_fallback_mode !=
                            Shader::MipStorageFallbackMode::DynamicIndex;
    const bool atlas = images && image_infos[1].imageView && [&] {
        const auto sharp = ps->images[1].GetSharp(*ps);
        const u32 width = sharp.width + 1, height = sharp.height + 1;
        return width == height && width >= 1024;
    }();
    const bool full = usable(1, 74 * 4) && atlas;
    if (full) {
        inputs.uniforms = buffer_infos[1].buffer;
        inputs.uniforms_offset = buffer_infos[1].offset;
        inputs.uniforms_range = buffer_infos[1].range;
        inputs.shadow_map = image_infos[1].imageView;
        inputs.shadow_layout = image_infos[1].imageLayout;
    } else if (VisualEffects::Get().pcss || volumetric_light) {
        ContactShadow::Declined("PCSS / sun shafts: no plain uniforms binding or square atlas at "
                                "image 1");
    }
    static u32 shadow_frame = 0; // the GPU command thread only
    inputs.frame_index = shadow_frame++;
    if (contact_shadow) {
        contact_shadow->OnShadowDraw(cb_descs[0].first, inputs);
    }
    if (volumetric_light && full) {
        // Image 0 must be the scene depth: the size of the mask being resolved.
        const auto& target = texture_cache.GetImage(cb_descs[0].first);
        const auto depth = ps->images[0].GetSharp(*ps);
        if (image_infos[0].imageView && depth.width + 1u == target.info.size.width &&
            depth.height + 1u == target.info.size.height) {
            volumetric_light->QueueIntegrate(cb_descs[0].first, image_infos[0], inputs);
        } else {
            ContactShadow::Declined("sun shafts: image 0 is not a depth of the mask's size");
        }
    }
}

} // namespace Vulkan
