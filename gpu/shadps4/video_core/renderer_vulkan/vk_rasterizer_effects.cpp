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

namespace Vulkan {

namespace {
// Lantern Engine's program hashes (the same GCN program hash here: SsaoHash matches too, and the
// 1.09 shader bundles hold programs with these hashes, tools/lifter_lab).
constexpr u64 ShadowResolveHash = 0xf55643de; ///< sun shadow mask from the cascades (S1-F87)
constexpr u64 ShadowBlurHash = 0x11ffdfb5;    ///< the game's blur of that mask

u64 FragmentHash(const GraphicsPipeline* pipeline) {
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    return ps ? ps->pgm_hash : 0;
}

/// PushData::buf_offsets[0..3] as one word (the shader takes byte 0 and byte 1).
u32 PackedOffsets(const Shader::PushData& push) {
    static_assert(offsetof(Shader::PushData, buf_offsets) == 80);
    u32 word = 0;
    std::memcpy(&word, push.buf_offsets.data(), sizeof(word));
    return word;
}
} // namespace

void Rasterizer::EffectsBeforeTargets(const GraphicsPipeline* pipeline) {
    if (contact_shadow) {
        contact_shadow->Flush(FragmentHash(pipeline) == ShadowBlurHash);
    }
}

void Rasterizer::EffectsAfterTargets(const GraphicsPipeline* pipeline) {
    if (!ssgi) {
        return;
    }
    // S1-F89: the G-buffer pass (5+ targets; target 0 albedo, target 2 normals) and the AO target
    // (only known when GTAO replaced the game's SSAO, as in Lantern).
    if (std::popcount(pipeline->GetGraphicsKey().mrt_mask) >= 5 && db_desc.first) {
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
    if (!contact_shadow || !cb_descs[0].first) {
        return;
    }
    if (ps->pgm_hash == ShadowBlurHash) {
        contact_shadow->OnBlurDraw(cb_descs[0].first,
                                   ps->images.empty() ? 0 : ps->images[0].GetSharp(*ps).Address());
        return;
    }
    if (ps->pgm_hash != ShadowResolveHash) {
        return;
    }
    // S1-F87. Lantern reads the draw's descriptors by position: buffer 0 the constants (camera,
    // cascades and splits, dwords 0..83 from its offset), buffer 1 the uniforms (fade, dwords 72
    // and 73) and image 1 the shadow atlas. Here the fragment stage binds first (SwStage order),
    // one buffer_infos entry per buffer and, without mip arrays, one image_infos entry per image;
    // everything else is checked and the draw is left alone (a log line) when it does not hold.
    if (ps->buffers.size() < 2 || buffer_infos.size() < 2) {
        ContactShadow::Declined("fewer than two buffers");
        return;
    }
    const u32 offsets = PackedOffsets(push_data);
    const vk::DeviceSize alignment = instance.StorageMinAlignment();
    const bool paged_layer = VideoCore::BufferCache::LayerPagedActive();
    const auto usable = [&](u32 i, vk::DeviceSize dwords) {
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
        return info.offset % alignment == 0 && info.range >= first + dwords * 4;
    };
    if (!usable(0, 84)) {
        ContactShadow::Declined("the constants buffer is not a plain binding of 336+ bytes");
        return;
    }
    ContactShadow::Inputs inputs{
        .constants = buffer_infos[0].buffer,
        .constants_offset = buffer_infos[0].offset,
        .constants_range = buffer_infos[0].range,
        .constants_offset_word = offsets,
    };
    // PCSS also needs the uniforms and the atlas: without them, contact rays only.
    const bool atlas = ps->images.size() >= 2 && image_infos.size() >= 2 &&
                       ps->images[0].mip_fallback_mode != Shader::MipStorageFallbackMode::DynamicIndex &&
                       image_infos[1].imageView && [&] {
                           const auto sharp = ps->images[1].GetSharp(*ps);
                           const u32 width = sharp.width + 1, height = sharp.height + 1;
                           return width == height && width >= 1024;
                       }();
    if (usable(1, 74) && atlas) {
        inputs.uniforms = buffer_infos[1].buffer;
        inputs.uniforms_offset = buffer_infos[1].offset;
        inputs.uniforms_range = buffer_infos[1].range;
        inputs.shadow_map = image_infos[1].imageView;
        inputs.shadow_layout = image_infos[1].imageLayout;
    } else if (VisualEffects::Get().pcss) {
        ContactShadow::Declined("PCSS: no plain uniforms binding or square atlas at image 1");
    }
    static u32 shadow_frame = 0; // the GPU command thread only
    inputs.frame_index = shadow_frame++;
    contact_shadow->OnShadowDraw(cb_descs[0].first, inputs);
}

} // namespace Vulkan
