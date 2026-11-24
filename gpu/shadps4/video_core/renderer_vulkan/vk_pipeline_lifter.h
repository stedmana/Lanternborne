// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S2-F17): the GCN to SPIR-V lifter (gpu/shim/lifter) in
// PipelineCache::CompileModule, after the recompiler, whose module stays the fallback.
#pragma once

#include <optional>
#include <span>
#include <vector>
#include "common/types.h"
#include "lifter/bridge.h"

namespace Shader {
struct Info;
struct RuntimeInfo;
struct Profile;
namespace Backend {
struct Bindings;
}
} // namespace Shader

namespace Vulkan {

/// Lifts `code` with the inputs the recompiler had (`runtime_before`, `binding_before`: as they
/// were before the compile). Mode On: `spv` (the recompiler's module) is replaced by the lifted
/// module when the lifter translates the shader and the Android checks pass. Mode Compare: `spv`
/// stays; the lifted module is checked against it and logged. Returns the lifted module in
/// Compare mode (for the shader dump), else nothing.
std::optional<std::vector<u32>> LiftShader(const Shader::Info& info,
                                           const Shader::RuntimeInfo& runtime_before,
                                           const Shader::Profile& profile,
                                           const Shader::Backend::Bindings& binding_before,
                                           std::span<const u32> code, Lifter::Mode mode,
                                           std::vector<u32>& spv);

/// Pure SPIR-V interface checks used by LiftShader (exposed for host tests): a non-empty reason
/// when `lifted` cannot replace `recompiled` in the same pipeline layout.
const char* CheckLiftedInterface(std::span<const u32> lifted, std::span<const u32> recompiled,
                                 u32 max_version);

} // namespace Vulkan
