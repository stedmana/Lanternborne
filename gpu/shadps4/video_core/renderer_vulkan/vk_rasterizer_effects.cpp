// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S1-F90): the rasterizer's per-draw hooks for the optional visual effects
// (vk_visual_effects.h). They run only when `effects_wanted` is set (an effect switch is on);
// otherwise each draw pays one branch on that member.
#include <bit>

#include "video_core/renderer_vulkan/vk_effect_shaders.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_visual_effects.h"

namespace Vulkan {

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
    }
}

} // namespace Vulkan
