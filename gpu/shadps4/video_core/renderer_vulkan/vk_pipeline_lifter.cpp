// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S2-F17): see vk_pipeline_lifter.h.

#include <atomic>
#include <cstdio>
#include <map>
#include <set>
#include <utility>
#include "common/logging/log.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/renderer_vulkan/vk_pipeline_lifter.h"

namespace Vulkan {

namespace {

/// What a module shows the pipeline: its resources by (set, binding) with their storage class,
/// and its user-defined input and output locations.
struct Interface {
    bool valid = false;
    u32 version = 0;
    std::map<std::pair<u32, u32>, u32> resources;
    std::set<u32> inputs;
    std::set<u32> outputs;
};

Interface ScanInterface(std::span<const u32> spv) {
    constexpr u32 Magic = 0x07230203u;
    constexpr u32 OpDecorate = 71;
    constexpr u32 OpVariable = 59;
    constexpr u32 DecorationLocation = 30;
    constexpr u32 DecorationBinding = 33;
    constexpr u32 DecorationDescriptorSet = 34;
    constexpr u32 ClassInput = 1;
    constexpr u32 ClassOutput = 3;
    Interface out;
    if (spv.size() < 5 || spv[0] != Magic) {
        return out;
    }
    out.version = spv[1];
    std::map<u32, u32> location, binding, set, storage;
    for (size_t at = 5; at < spv.size();) {
        const u32 count = spv[at] >> 16;
        const u32 op = spv[at] & 0xffffu;
        if (count == 0 || at + count > spv.size()) {
            return out; // malformed
        }
        if (op == OpDecorate && count >= 4) {
            const u32 target = spv[at + 1];
            const u32 decoration = spv[at + 2];
            if (decoration == DecorationLocation) {
                location[target] = spv[at + 3];
            } else if (decoration == DecorationBinding) {
                binding[target] = spv[at + 3];
            } else if (decoration == DecorationDescriptorSet) {
                set[target] = spv[at + 3];
            }
        } else if (op == OpVariable && count >= 4) {
            storage[spv[at + 2]] = spv[at + 3];
        }
        at += count;
    }
    for (const auto& [id, cls] : storage) {
        if (const auto it = binding.find(id); it != binding.end()) {
            const auto s = set.find(id);
            out.resources[{s != set.end() ? s->second : 0u, it->second}] = cls;
        }
        if (const auto it = location.find(id); it != location.end()) {
            if (cls == ClassInput) {
                out.inputs.insert(it->second);
            } else if (cls == ClassOutput) {
                out.outputs.insert(it->second);
            }
        }
    }
    out.valid = true;
    return out;
}

struct Counters {
    std::atomic<u32> lifted{0};
    std::atomic<u32> declined{0};
    std::atomic<u32> android{0};
    std::atomic<u32> rejected{0};
    std::atomic<u64> lifted_words{0};
    std::atomic<u64> recompiled_words{0};
};
Counters g_counters;

void Summary() {
    const u32 total = g_counters.lifted + g_counters.declined + g_counters.android +
                      g_counters.rejected;
    if (total % 64 != 0) {
        return;
    }
    std::printf("Lifter: %u shaders: %u lifted (%llu words against %llu recompiled), %u declined "
                "by the lifter, %u for Android features, %u failed the interface check\n",
                total, g_counters.lifted.load(),
                (unsigned long long)g_counters.lifted_words.load(),
                (unsigned long long)g_counters.recompiled_words.load(), g_counters.declined.load(),
                g_counters.android.load(), g_counters.rejected.load());
    std::fflush(stdout);
}

} // namespace

const char* CheckLiftedInterface(std::span<const u32> lifted, std::span<const u32> recompiled,
                                 u32 max_version) {
    const Interface a = ScanInterface(lifted);
    const Interface b = ScanInterface(recompiled);
    if (!a.valid) {
        return "malformed module";
    }
    if (!b.valid) {
        return "malformed recompiler module";
    }
    if (a.version > max_version) {
        return "SPIR-V version past the device's";
    }
    // Every resource of the lifted module is in the pipeline layout (made from the recompiler's
    // Info) with the same kind of variable.
    for (const auto& [key, cls] : a.resources) {
        const auto it = b.resources.find(key);
        if (it == b.resources.end()) {
            return "resource binding the recompiler does not have";
        }
        if (it->second != cls) {
            return "resource of another storage class";
        }
    }
    // Neighbouring stages may be the recompiler's: write at least what it writes, read at most
    // what it reads.
    for (const u32 loc : b.outputs) {
        if (!a.outputs.contains(loc)) {
            return "an output location the recompiler writes is missing";
        }
    }
    for (const u32 loc : a.inputs) {
        if (!b.inputs.contains(loc)) {
            return "an input location the recompiler does not read";
        }
    }
    return nullptr;
}

std::optional<std::vector<u32>> LiftShader(const Shader::Info& info,
                                           const Shader::RuntimeInfo& runtime_before,
                                           const Shader::Profile& profile,
                                           const Shader::Backend::Bindings& binding_before,
                                           std::span<const u32> code, Lifter::Mode mode,
                                           std::vector<u32>& spv) {
    const bool compare = mode == Lifter::Mode::Compare;
    if (const char* why = Lifter::AndroidDecline(info, runtime_before, profile)) {
        ++g_counters.android;
        LOG_INFO(Render_Vulkan, "Lifter declined {:#x} (Android): {}", info.pgm_hash, why);
        Summary();
        return std::nullopt;
    }
    Lifter::Output lifted;
    try {
        lifted = Lifter::Lift(Lifter::MakeInput(info, runtime_before, profile, binding_before, code));
    } catch (const std::exception& e) {
        lifted.decline = std::string("exception: ") + e.what();
        lifted.spirv.clear();
    }
    if (!lifted.ok()) {
        ++g_counters.declined;
        LOG_INFO(Render_Vulkan, "Lifter declined {:#x}: {}", info.pgm_hash, lifted.decline);
        Summary();
        return std::nullopt;
    }
    // No tone curve on Android (Input::tone_curve is false): a module that uses one would read
    // push data past the 128 bytes the pipeline layout has.
    const char* why = lifted.uses_tone_curve
                          ? "tone curve"
                          : CheckLiftedInterface(lifted.spirv, spv, profile.supported_spirv);
    if (why) {
        ++g_counters.rejected;
        LOG_WARNING(Render_Vulkan, "Lifter output of {:#x} not used: {}", info.pgm_hash, why);
        Summary();
        return compare ? std::optional{std::move(lifted.spirv)} : std::nullopt;
    }
    ++g_counters.lifted;
    g_counters.lifted_words += lifted.spirv.size();
    g_counters.recompiled_words += spv.size();
    if (compare) {
        LOG_INFO(Render_Vulkan, "Lifter compare {:#x}: {} words against {} recompiled",
                 info.pgm_hash, lifted.spirv.size(), spv.size());
        Summary();
        return std::optional{std::move(lifted.spirv)};
    }
    spv = std::move(lifted.spirv);
    Summary();
    return std::nullopt;
}

} // namespace Vulkan
