// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S1-F90): game shaders replaced by host shaders, by program hash. The
// replacement is chosen when the module is created (a new compile or a load from the shader
// cache); the cache keeps the recompiler's own SPIR-V, so turning an effect on or off needs no
// cache rebuild.
#pragma once

#include <span>

#include "common/types.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"

namespace Vulkan::EffectShaders {

inline constexpr u64 SsaoHash = 0xcbbca5dc; ///< the game's SSAO pixel shader (S1-F83)
inline constexpr u64 MotionBlurHash = 0x29e06868; ///< the game's motion blur pixel shader (S1-F91)

/// The host shader to create in place of this program's SPIR-V, or empty for the game's own.
/// `start` is where the stage's bindings begin (before EmitSPIRV advanced them).
std::span<const u32> Replacement(const Shader::Info& info, const Shader::Profile& profile,
                                 const Shader::Backend::Bindings& start);

/// GTAO replaced the game's SSAO in some module: its draws then need the strength in
/// PushData::motion_param (Rasterizer::EffectsBeforeBind).
bool GtaoActive();

}// namespace Vulkan::EffectShaders
