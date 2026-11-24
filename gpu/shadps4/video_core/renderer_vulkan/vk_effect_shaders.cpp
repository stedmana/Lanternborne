// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/renderer_vulkan/vk_effect_shaders.h"

#include <algorithm>
#include <atomic>
#include <cstdio>

#include "video_core/host_shaders/gtao_frag.h"
#include "video_core/host_shaders/native_motion_blur_frag.h"
#include "video_core/renderer_vulkan/vk_visual_effects.h"

namespace Vulkan::EffectShaders {

namespace {
std::atomic<bool> gtao_active{false};

/// The replacements are written against the recompiler's layout for these programs: the
/// fragment stage's bindings start at 0, every buffer is a dword uniform buffer (BB_NATIVE_SHADERS=1)
/// read at the base it is bound with, and the resource counts are exactly these.
bool Fits(const Shader::Info& info, const Shader::Profile& profile,
          const Shader::Backend::Bindings& start, size_t buffers, size_t images, size_t samplers) {
    return info.sw_stage == Shader::SwStage::Fragment && start.unified == 0 && start.buffer == 0 &&
           profile.uniform_dword_layout && !profile.uniform_exact_base &&
           info.buffers.size() == buffers && info.images.size() == images &&
           info.samplers.size() == samplers &&
           std::ranges::all_of(info.buffers, [](const auto& buffer) { return buffer.is_uniform; });
}

void Declined(const char* name, const Shader::Info& info, const Shader::Profile& profile,
              const Shader::Backend::Bindings& start) {
    static std::atomic<u32> printed{0};
    if (printed.fetch_add(1, std::memory_order_relaxed) < 8) {
        std::printf("%s: left off, shader %08x does not have the expected layout here (start %u, "
                    "%zu buffers, %zu images, %zu samplers, dword uniforms %d; BB_NATIVE_SHADERS=1 "
                    "is needed)\n",
                    name, u32(info.pgm_hash), start.unified, info.buffers.size(),
                    info.images.size(), info.samplers.size(), int(profile.uniform_dword_layout));
        std::fflush(stdout);
    }
}
} // namespace

std::span<const u32> Replacement(const Shader::Info& info, const Shader::Profile& profile,
                                 const Shader::Backend::Bindings& start) {
    if (info.hw_stage != Shader::HwStage::Fragment) {
        return {};
    }
    const auto& fx = VisualEffects::Get();
    if (info.pgm_hash == SsaoHash && fx.gtao) {
        if (Fits(info, profile, start, 3, 3, 3)) {
            if (!gtao_active.exchange(true, std::memory_order_relaxed)) {
                std::printf("GTAO: in use in place of the game's SSAO shader (strength %.2f)\n",
                            fx.gtao_strength);
                std::fflush(stdout);
            }
            return GTAO_FRAG;
        }
        Declined("GTAO", info, profile, start);
    } else if (info.pgm_hash == MotionBlurHash && fx.motion_blur_hq) {
        if (Fits(info, profile, start, 1, 2, 2)) {
            static std::atomic<bool> printed{false};
            if (!printed.exchange(true, std::memory_order_relaxed)) {
                std::printf("Motion blur quality: up to 8 adaptive samples per side in place of 2\n");
                std::fflush(stdout);
            }
            return NATIVE_MOTION_BLUR_FRAG;
        }
        Declined("Motion blur quality", info, profile, start);
    }
    return {};
}

bool GtaoActive() {
    return gtao_active.load(std::memory_order_relaxed);
}

} // namespace Vulkan::EffectShaders
