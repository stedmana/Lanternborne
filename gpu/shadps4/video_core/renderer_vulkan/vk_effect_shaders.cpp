// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/renderer_vulkan/vk_effect_shaders.h"

namespace Vulkan::EffectShaders {

std::span<const u32> Replacement(const Shader::Info& info, const Shader::Profile& profile,
                                 const Shader::Backend::Bindings& start) {
    (void)info;
    (void)profile;
    (void)start;
    return {};
}

} // namespace Vulkan::EffectShaders
