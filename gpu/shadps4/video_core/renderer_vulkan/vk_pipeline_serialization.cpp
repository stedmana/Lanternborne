// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <sched.h>
#include "bbport_threads.h"
#include "common/hash.h"
#include "common/serdes.h"
#include "core/emulator_settings.h"
#include "lifter/bridge.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/gpu_cache_identity.h"
#include "video_core/renderer_vulkan/vk_effect_shaders.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
// 12: the Lantern Engine port (shader settings record in the profile, S3-30; recompiler changes
// ported with it). Any version change rebuilds the whole cache once (WarmUp).
static constexpr u32 ShaderBinaryVersion = 12u;
// bbport: 7 ImageResource::needs_native; 8 serdes writer no longer pads records (Lantern port);
// 9 the table plan (BB_NATIVE_TABLES) is stored after the SRT info (Lantern port);
// 10 BufferResource::only_const_reads/is_uniform (native shaders, Lantern S2-F8);
// 11 HwFragmentRuntimeInfo::depth_first (BB_EARLY_Z, Lantern S2-F10).
static constexpr u32 ShaderMetaVersion = 11u;
static constexpr u32 PipelineKeyVersion = 5u; // bbport: Info layout (ImageResource::needs_native)
// bbport (Lantern S1-F45): the binary version of a motion vertex shader's record. Those read the
// object-motion addresses from set 1 (MotionVectors::Addresses) instead of SPIR-V constants, so
// they load in a later process. Older motion records (process-local addresses, stored with
// ShaderBinaryVersion) are refused by the version, without rebuilding the rest of the cache.
static constexpr u32 MotionShaderBinaryVersion = ShaderBinaryVersion | 0x10000u;
} // namespace Serialization

namespace Vulkan {

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    const bool vertex_motion =
        info.hw_stage == Shader::HwStage::Vertex && spec.runtime_info.hw.vs.motion_vectors;
    meta.Write(vertex_motion ? Serialization::MotionShaderBinaryVersion
                             : Serialization::ShaderBinaryVersion);

    meta.Write(perm_hash);
    meta.Write(perm_idx);

    spec.Serialize(ar);
    info.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, size_t& perm_idx, u64 expected_hash) {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion &&
        binary_version != Serialization::MotionShaderBinaryVersion) {
        return false;
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);

    if (!spec.Deserialize(ar)) {
        return false;
    }
    // bbport: e.g. an SRT walker for another host (x86-64 code on arm64): recompiled instead.
    if (!info.Deserialize(ar)) {
        return false;
    }
    // bbport (Lantern S1-F05): the record of the permutation the key names: a damaged index or
    // a record of another program or permutation is not loaded.
    if (perm_idx >= 4096 || perm_hash_ar != expected_hash ||
        HashCombine(info.pgm_hash, perm_idx) != expected_hash) {
        return false;
    }

    // bbport (Lantern S1-F45): motion vertex shaders load their addresses from set 1 and are
    // cacheable; one stored before that (ShaderBinaryVersion) embeds a previous process's
    // addresses and is compiled again.
    const bool vertex_motion =
        info.hw_stage == Shader::HwStage::Vertex && spec.runtime_info.hw.vs.motion_vectors;
    if (binary_version != (vertex_motion ? Serialization::MotionShaderBinaryVersion
                                         : Serialization::ShaderBinaryVersion)) {
        return false;
    }

    // bbport: only a stage with a fetch shader (the vertex stage's) sets it: a later stage
    // without one (geometry) emptied it, and pipelines with a geometry shader loaded from the
    // disk cache got no fetch shader (upstream bloodborne_pc 0.6-pre1).
    if (spec.fetch_shader_data) {
        fetch_shader_data = spec.fetch_shader_data;
    }
    return true;
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0, compute_key.value) ||
        sel.infos[0]->hw_stage != Shader::HwStage::Compute) {
        return false;
    }

    // bbport (Lantern S1-F05): two records of one key (their names differ) load it once.
    if (compute_pipelines.contains(compute_key)) {
        sel.infos.fill(nullptr);
        sel.modules.fill(nullptr);
        return true;
    }
    // bbport: built before it is inserted: a pipeline the driver rejects while preloading throws
    // (Serialization::CorruptData) and leaves no empty entry behind.
    auto pipeline =
        std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile, *pipeline_cache,
                                          compute_key, *sel.infos[0], sel.modules[0], sdata, true);
    compute_pipelines.emplace(compute_key, std::move(pipeline));

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    // bbport (Lantern S1-F05): the vectors' sizes and the multisample state's pointers are bytes
    // of the file here: a damaged record must not index past the vectors or hand the driver a
    // pointer of another process.
    if (vertex_attributes.size() > vertex_attributes.capacity() ||
        vertex_bindings.size() > vertex_bindings.capacity() ||
        divisors.size() > divisors.capacity()) {
        throw Serialization::CorruptData{"invalid cached vertex input count"};
    }
    sdata.Read(multisampling);
    if (multisampling.pNext || multisampling.pSampleMask) {
        return false;
    }
    sdata.Read(tcs);
    sdata.Read(tes);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    sel.fetch_shader.reset(); // bbport: set by its stages only (LoadShaderMeta)
    sel.graphics_key.Deserialize(ar);
    if (sel.graphics_key.motion_vectors &&
        !instance.GetPhysicalDevice().getFeatures().vertexPipelineStoresAndAtomics) {
        return false;
    }

    GraphicsPipeline::SerializationSupport sdata{};
    if (!sdata.Deserialize(ar)) {
        return false;
    }

    warmup_mip_bindings = false;
    // bbport (Lantern S1-F05): each stage's bindings start where the stages before it end (the
    // fragment shader's first, as RefreshGraphicsStages compiles them and BuildDescSetLayout lays
    // them out).
    Shader::Backend::Bindings expected{};
    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = sel.graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx, hash) ||
            u32(sel.infos[stage_idx]->sw_stage) != u32(stage_idx)) {
            return false;
        }
        // A key of a module compiled after another fragment shader (StageSpecialization ignored
        // the start of stages without guest resources) has a layout its shaders do not match:
        // invalid Vulkan (AMD's driver ended the process on it; Turnip may hang). Left out, it
        // compiles again in play. So is one with an image bound per mip level: its binding count
        // needs the draw's descriptor, which the warm-up does not have. The layout is built from
        // the program's Info (the first permutation loaded): it must have the bindings of this
        // permutation's own record.
        const auto& layout_info = *sel.infos[stage_idx];
        if (warmup_mip_bindings || warmup_start[stage_idx].unified != expected.unified ||
            warmup_start[stage_idx].buffer != expected.buffer ||
            layout_info.buffers.size() != warmup_count[stage_idx].buffer ||
            layout_info.buffers.size() + layout_info.images.size() + layout_info.samplers.size() !=
                warmup_count[stage_idx].unified) {
            return false;
        }
        expected.unified += warmup_count[stage_idx].unified;
        expected.buffer += warmup_count[stage_idx].buffer;
    }
    // Without dynamic vertex input the vertex input is baked into the pipeline from the record: a
    // record made where it was dynamic has none, and the vertex shader's attributes would read
    // nothing (validation: Input-07904).
    if (!instance.IsVertexInputDynamicState() && sel.fetch_shader &&
        !sel.fetch_shader->attributes.empty() && sdata.vertex_attributes.empty()) {
        return false;
    }
    // bbport (Lantern S1-F05, motion part): a fragment shader that reads the motion varyings
    // needs a vertex shader that writes them, and a vertex shader that writes them needs the
    // motion key (its set 1 is in that key's layout only).
    const auto& fs_runtime = sel.runtime_infos[u32(Shader::SwStage::Fragment)];
    const auto& vs_runtime = sel.runtime_infos[u32(Shader::SwStage::Vertex)];
    const bool vs_motion = sel.graphics_key.stage_hashes[u32(Shader::SwStage::Vertex)] &&
                           vs_runtime.hw_stage == Shader::HwStage::Vertex &&
                           vs_runtime.hw.vs.motion_vectors;
    if (sel.graphics_key.stage_hashes[u32(Shader::SwStage::Fragment)] &&
        fs_runtime.hw.fs.motion_vectors && !vs_motion) {
        return false;
    }
    if (vs_motion && !sel.graphics_key.motion_vectors) {
        return false;
    }

    // Two records of one key (their names differ) load it once.
    if (graphics_pipelines.contains(sel.graphics_key)) {
        sel.infos.fill(nullptr);
        sel.modules.fill(nullptr);
        sel.fetch_shader.reset();
        return true;
    }
    auto pipeline = std::make_unique<GraphicsPipeline>(
        instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
        sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, true);
    graphics_pipelines.emplace(sel.graphics_key, std::move(pipeline));

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage, u64 expected_hash) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    if (!LoadShaderMeta(ar, program->info, sel.fetch_shader, spec, perm_idx, expected_hash)) {
        return false;
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", program->info.pgm_hash, perm_idx),
                                       spv);
    // bbport: a SPIR-V binary starts with its magic number and a 5-word header; anything else is
    // a damaged file (crash or power loss while it was written) the driver must not see.
    if (spv.size() < 5 || spv[0] != 0x07230203u) {
        if (!spv.empty()) {
            throw Serialization::CorruptData{"damaged SPIR-V in the shader cache"};
        }
        return false;
    }
    // bbport (Lantern S1-F05): no instruction may run past the end (a cut-short binary must not
    // reach the driver).
    for (size_t word = 5; word < spv.size();) {
        const u32 count = spv[word] >> 16;
        if (!count || count > spv.size() - word) {
            throw Serialization::CorruptData{"truncated SPIR-V in the shader cache"};
        }
        word += count;
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    vk::ShaderModule module{};
    // bbport: a module the driver rejects is a damaged entry (WarmUp rebuilds the cache), not a
    // fatal error as in CompileSPV.
    const auto compile = [&] {
        // bbport (Lantern S1-F90): an optional effect's host shader in place of the cached one.
        const auto effect_shader = EffectShaders::Replacement(program->info, profile, spec.start);
        const std::span<const u32> code =
            effect_shader.empty() ? std::span<const u32>{spv} : effect_shader;
        auto [result, created] = instance.GetDevice().createShaderModule(
            {.codeSize = code.size_bytes(), .pCode = code.data()});
        if (result != vk::Result::eSuccess) {
            throw Serialization::CorruptData{"cached SPIR-V rejected by the driver"};
        }
        Vulkan::RegisterModuleSpirv(created, code,
                                    fmt::format("cached shader {:#x} perm {}", program->info.pgm_hash, perm_idx));
        return created;
    };

    // bbport (Lantern S1-F05): where this permutation's bindings start and how many it has, from
    // its own record (LoadGraphicsPipeline checks them against the stages before it).
    if (stage < MaxShaderStages) {
        const auto& own = program->info;
        warmup_start[stage] = spec.start;
        warmup_count[stage] = {};
        warmup_count[stage].buffer = u32(own.buffers.size());
        warmup_count[stage].unified =
            u32(own.buffers.size() + own.images.size() + own.samplers.size());
        for (const auto& image : own.images) {
            warmup_mip_bindings |=
                image.mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex;
        }
    }

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = compile();
        it_pgm.value() = std::move(program);
    } else {
        auto& modules = it_pgm.value()->modules;
        if (perm_idx < modules.size() && modules[perm_idx].module) {
            // bbport (Lantern S1-F05): the saved index is part of the pipeline key: the module
            // there must be this specialization. Equal specializations at other indices are not
            // conflicts (equality deliberately ignores some unused bindings).
            if (!(modules[perm_idx].spec == spec)) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} differs from the one loaded at that "
                            "index, skipping preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash);
                return false;
            }
            module = modules[perm_idx].module;
        } else {
            module = compile();
        }
        // Never retain a pointer to the temporary Program in a cached StageSpecialization.
        spec.info = &it_pgm.value()->info;
    }
    // bbport (Lantern): the loaded stage's runtime info (LoadGraphicsPipeline's motion checks and
    // the pipeline built from the selection), not the one of the last selection.
    if (stage < MaxShaderStages) {
        sel.runtime_infos[stage] = spec.runtime_info;
    }
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    sel.infos[stage] = &it_pgm.value()->info;
    sel.modules[stage] = module;

    return true;
}

namespace {
/// bbport (Lantern S1-F03): the cores of the process's CPUs that are not of the slowest cluster
/// (big and mid cores on a phone), from each CPU's capacity, else its highest clock; 0 when
/// neither can be read or every CPU is the same.
u32 FastCoreCount() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) != 0) {
        return 0;
    }
    const auto read_number = [](const std::string& path) -> u64 {
        std::ifstream file{path};
        u64 value = 0;
        return file >> value ? value : 0;
    };
    std::vector<u64> speeds;
    for (u32 cpu = 0; cpu < CPU_SETSIZE && cpu < 1024; ++cpu) {
        if (!CPU_ISSET(cpu, &set)) {
            continue;
        }
        const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(cpu);
        u64 speed = read_number(base + "/cpu_capacity");
        if (!speed) {
            speed = read_number(base + "/cpufreq/cpuinfo_max_freq");
        }
        if (!speed) {
            return 0;
        }
        speeds.push_back(speed);
    }
    if (speeds.empty()) {
        return 0;
    }
    const u64 slowest = *std::ranges::min_element(speeds);
    const auto fast = std::ranges::count_if(speeds, [slowest](u64 speed) { return speed > slowest; });
    return u32(fast);
}

/// Threads that create the start's cached pipelines (the driver's compile): BB_WARMUP_THREADS
/// (1-16), else the big and mid cores, at most 4 (thermals; Lantern uses the hardware threads
/// minus one, at most 8, on a desktop), else the hardware threads minus one, at most 4.
u32 WarmupThreads() {
    if (const char* env = std::getenv("BB_WARMUP_THREADS"); env && env[0]) {
        return u32(std::clamp(std::atoi(env), 1, 16));
    }
    if (const u32 fast = FastCoreCount(); fast != 0) {
        return std::clamp<u32>(fast, 1, 4);
    }
    const u32 available = BbThreads::Available();
    return std::clamp<u32>(available > 1 ? available - 1 : 1, 1, 4);
}
} // namespace

namespace {
/// bbport (Lantern S3-30): settings outside Shader::Profile that change the compiled shaders,
/// saved after the profile: a cache built with other values is rebuilt, not reused (its shaders
/// would read guest memory another way). A "BCS1" record: its words are the settings' values.
struct ShaderSettings {
    static constexpr std::array<const char*, 1> Names = {"BB_DIRECT_MEMORY_ACCESS"};
    std::array<u32, 1 + Names.size()> words{};
    /// bbport (Lantern S2-F17): the lifter's mode (Lifter::Mode: 0 off, 1 on, 2 compare) sits
    /// in bits 8-15 of the first setting's word, so the record keeps its size and a cache made
    /// with the lifter off (zero there) is still the same; a change of mode rebuilds the cache.
    static constexpr u32 LifterShift = 8;
    /// bbport: the lifter's revision in bits 16-23, set only while the lifter is on, so a cache
    /// made with it off stays the same. 1: hardware vertex shaders lifted with the UI edge
    /// stretch (earlier they were left to the recompiler on outputs other than 16:9).
    static constexpr u32 LifterRevision = 1;
    static constexpr u32 LifterRevisionShift = 16;
    static constexpr u32 LifterMask = 0xffffu << LifterShift;

    static ShaderSettings Current() {
        ShaderSettings settings;
        settings.words[0] = 0x31534342u; // "BCS1"
        settings.words[1] = u32(EmulatorSettings.IsDirectMemoryAccessEnabled()) |
                            (u32(Lifter::GetMode()) << LifterShift) |
                            (Lifter::GetMode() != Lifter::Mode::Off
                                 ? LifterRevision << LifterRevisionShift
                                 : 0u);
        return settings;
    }
    /// The first setting that differs, or null.
    const char* FirstDifference(const ShaderSettings& other) const {
        if ((words[1] & LifterMask) != (other.words[1] & LifterMask)) {
            return "BB_LIFTER";
        }
        for (size_t i = 0; i < Names.size(); ++i) {
            if (words[1 + i] != other.words[1 + i]) {
                return Names[i];
            }
        }
        return nullptr;
    }
};
} // namespace

namespace {
/// bbport (Lantern S1-F81): the warm-up's progress for the app's start notice: MainActivity shows
/// "GPU cache: precache <done> of <total>" lines as a bar while the game has shown no frame. At most
/// every 250 ms, and the last one always. Called with PipelineCache::progress_mutex held.
void PrintPrecacheProgress(const PrecacheProgress& progress, bool last) {
    static std::chrono::steady_clock::time_point printed{};
    const auto now = std::chrono::steady_clock::now();
    if (progress.total == 0 || (!last && now - printed < std::chrono::milliseconds(250))) {
        return;
    }
    printed = now;
    std::printf("GPU cache: precache %u of %u\n", std::min(progress.loaded + progress.rejected, progress.total),
                progress.total);
    std::fflush(stdout);
}
} // namespace

void PipelineCache::WarmUp() {
    // bbport (Lantern S1-F81): progress for a loading screen (GetPrecacheProgress).
    {
        std::scoped_lock lock{progress_mutex};
        precache_progress = {};
    }
    struct Complete {
        ~Complete() {
            std::scoped_lock lock{progress_mutex};
            precache_progress.rejected = precache_progress.total - precache_progress.loaded;
            precache_progress.complete = true;
            PrintPrecacheProgress(precache_progress, true);
        }
    } complete;
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }

    Storage::DataBase::Instance().Open();
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    // Shader metadata and SPIR-V filenames share permutation indices. After a backend version
    // change, retaining old blobs alongside new ones can associate a valid metadata entry with
    // a different binary at the same index. Migrate the entire cache before loading any modules.
    constexpr std::array<u32, 4> cache_versions{0x42425043u, Serialization::ShaderBinaryVersion,
                                               Serialization::ShaderMetaVersion,
                                               Serialization::PipelineKeyVersion};
    constexpr size_t header_size = sizeof(cache_versions);
    const auto settings = ShaderSettings::Current();
    constexpr size_t settings_size = sizeof(settings.words);
    const auto save_profile = [&] {
        std::vector<u8> current(header_size + sizeof(profile) + settings_size);
        std::memcpy(current.data(), cache_versions.data(), header_size);
        std::memcpy(current.data() + header_size, &profile, sizeof(profile));
        std::memcpy(current.data() + header_size + sizeof(profile), settings.words.data(),
                    settings_size);
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(current));
    };
    // Check both compiler/cache versions and the device profile.
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (profile_data.empty()) {
        // A missing profile also means any remaining blobs have unknown compatibility.
        Storage::DataBase::Instance().Clear();
        Storage::DataBase::Instance().FinishPreload();

        save_profile();
        GpuCacheIdentity::Started(Storage::DataBase::Instance().FolderPath()); // bbport (Lantern S5-2)
        return;
    }
    const bool versions_match =
        profile_data.size() == header_size + sizeof(Shader::Profile) + settings_size &&
        std::memcmp(profile_data.data(), cache_versions.data(), header_size) == 0;
    Shader::Profile cached_profile{};
    ShaderSettings cached_settings{};
    if (versions_match) {
        std::memcpy(&cached_profile, profile_data.data() + header_size, sizeof(cached_profile));
        std::memcpy(cached_settings.words.data(),
                    profile_data.data() + header_size + sizeof(cached_profile), settings_size);
    }
    const char* changed_setting =
        versions_match && cached_settings.words[0] == settings.words[0]
            ? settings.FirstDifference(cached_settings)
            : nullptr;
    if (changed_setting) {
        std::printf("GPU cache: the saved shaders were built with another %s; rebuilding the cache\n",
                    changed_setting);
        std::fflush(stdout);
    }
    if (!versions_match || cached_profile != profile ||
        cached_settings.words[0] != settings.words[0] || changed_setting) {
        // bbport: upstream closed the cache for the session here, so it was never rewritten
        // and every later session compiled every shader again (stutters on each new area).
        // Start a fresh cache for this build and GPU instead.
        LOG_WARNING(Render, "Pipeline cache isn't compatible with current compiler/system: rebuilding it");
        // bbport (Lantern S5-2): BB_GPU_CACHE_KEEP_STALE=1 keeps the old records aside for a recompile.
        GpuCacheIdentity::MoveAside(Storage::DataBase::Instance().FolderPath(),
                                    !versions_match            ? "cache versions changed"
                                    : cached_profile != profile ? "another GPU profile"
                                                                : "shader settings changed");
        Storage::DataBase::Instance().Clear();
        Storage::DataBase::Instance().FinishPreload();
        save_profile();
        GpuCacheIdentity::Started(Storage::DataBase::Instance().FolderPath());
        return;
    }
    // bbport (Lantern S5-2): the records load; a cache built by another shader compiler is marked
    // for the offline recompile to come (gpu_cache_identity.h).
    GpuCacheIdentity::Used(Storage::DataBase::Instance().FolderPath());

    auto& database = Storage::DataBase::Instance();
    const auto names = database.ListBlobs(Storage::BlobType::PipelineKey);
    {
        std::scoped_lock lock{progress_mutex};
        precache_progress.total = static_cast<u32>(names.size());
    }
    const auto count = [](bool loaded) {
        std::scoped_lock lock{progress_mutex};
        loaded ? ++precache_progress.loaded : ++precache_progress.rejected;
        PrintPrecacheProgress(precache_progress, false);
    };
    u32 num_damaged{};

    // bbport (Lantern S1-F04): a GPU driver that crashes building one cached pipeline would end
    // every start the same way. The pipelines being built are written to warmup.running, one a
    // line (the OS keeps the write when the process dies); the next start leaves those pipelines
    // out and builds the others. BB_WARMUP_GUARD=0: not used.
    std::unordered_set<std::string> crashed;
    std::filesystem::path guard_path;
    if (const auto folder = database.FolderPath(); !folder.empty()) {
        const char* guard_env = std::getenv("BB_WARMUP_GUARD");
        if (!(guard_env && guard_env[0] == '0')) {
            guard_path = folder / "warmup.running";
            if (std::ifstream last{guard_path}; last) {
                for (std::string line; std::getline(last, line);) {
                    while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) {
                        line.pop_back();
                    }
                    if (!line.empty()) {
                        crashed.insert(line);
                    }
                }
            }
            for (const auto& name : crashed) {
                database.Remove(Storage::BlobType::PipelineKey, name);
                std::printf("GPU cache: the game ended while cached pipeline %s was built at the last "
                            "start (a GPU driver crash, or the app closed it); it is left out (it "
                            "compiles again when a draw needs it)\n",
                            name.c_str());
            }
        }
    }
    // A driver that crashes in the warm-up may do so on many cached pipelines (Lantern: an RX 9070
    // XT ended each start in it, eight more pipelines left out each time): the warm-up then stays
    // off with this driver and engine build, and the pipelines compile in play. Another driver or
    // engine build tries it again. Android adaptation: the app ends the game with SIGKILL, also
    // during a start's warm-up, which leaves warmup.running as a crash does; so the warm-up is
    // turned off only after two starts in a row ended in it (warmup.off counts them), and a
    // warm-up that completes clears the count.
    std::filesystem::path off_path;
    if (!guard_path.empty()) {
        off_path = guard_path.parent_path() / "warmup.off";
        const std::string off_id = "driver " + std::to_string(instance.GetDriverVersion()) + " (id " +
                                   std::to_string(u32(instance.GetDriverID())) + "), engine built " +
                                   __DATE__ + " " + __TIME__;
        u32 strikes = 0;
        if (std::ifstream last{off_path}; last) {
            std::string line;
            std::getline(last, line);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
                line.pop_back();
            }
            if (line == off_id && !(last >> strikes)) {
                strikes = 0;
            }
        }
        if (!crashed.empty()) {
            ++strikes;
            std::ofstream{off_path, std::ios::trunc} << off_id << '\n' << strikes << '\n';
        } else if (strikes == 0) {
            std::error_code ignored;
            std::filesystem::remove(off_path, ignored);
        }
        if (strikes >= 2) {
            std::error_code ignored;
            std::filesystem::remove(guard_path, ignored);
            {
                std::scoped_lock lock{progress_mutex};
                precache_progress.rejected = precache_progress.total;
            }
            std::printf("GPU cache: not built at the start: %u starts in a row ended in the start's "
                        "warm-up (%s); pipelines compile in play until the driver or the engine "
                        "changes (delete warmup.off in the cache folder to try again)\n",
                        strikes, off_id.c_str());
            std::fflush(stdout);
            database.FinishPreload();
            return;
        }
    }
    std::mutex guard_mutex;
    std::vector<std::string> building; // under guard_mutex once the driver's threads run
    // Written over in place (spaces over what a longer list left; the reader skips blank lines).
    std::fstream guard;
    if (!guard_path.empty()) {
        guard.open(guard_path, std::ios::out | std::ios::trunc);
    }
    size_t guard_size = 0;
    const auto write_guard = [&] {
        if (!guard.is_open()) {
            return;
        }
        std::string text;
        for (const auto& name : building) {
            text += name;
            text += '\n';
        }
        const size_t size = text.size();
        text.resize(std::max(size, guard_size), ' ');
        guard_size = size;
        guard.seekp(0);
        guard << text;
        guard.flush();
    };

    // bbport (Lantern S1-F03, docs/pipeline_compiles.md): how long the start waits for the cached
    // pipelines.
    const auto warmup_started = std::chrono::steady_clock::now();
    database.ReadAhead();
    // The pipelines' state is rebuilt here, one after the other: selection, programs, SRT walker
    // allocation and archive reads are shared. Their creation by the driver (100-300 ms each with
    // its cache cold, after every compiler or driver change) is collected (WarmupJobs) and runs
    // on BB_WARMUP_THREADS threads below; the game starts once all are there, as before.
    WarmupJobs batch;
    std::vector<const std::string*> job_names;
    warmup_jobs = &batch;
    for (const auto& name : names) {
        bool loaded = false;
        // No stage of a key rejected before is left in the selection.
        sel.infos.fill(nullptr);
        sel.modules.fill(nullptr);
        sel.fetch_shader.reset();
        if (crashed.contains(name)) {
            count(false);
            continue;
        }
        building.assign(1, name);
        write_guard();
        const size_t jobs_before = batch.jobs.size();
        // bbport: a damaged entry (cut short by a crash or a power loss, or rejected by the
        // driver) used to stop the game at every start until the cache was deleted by hand
        // (issues #28, #38, #39). It is counted here and the cache is rebuilt below.
        try {
            std::vector<u8> data;
            database.Load(Storage::BlobType::PipelineKey, name, data);
            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            if (version == Serialization::PipelineKeyVersion) {
                u32 is_compute{};
                pldata.Read(is_compute);
                loaded = is_compute ? LoadComputePipeline(ar) : LoadGraphicsPipeline(ar);
            }
        } catch (const std::exception& e) {
            if (num_damaged++ == 0) {
                LOG_WARNING(Render, "Pipeline cache: damaged entry {} ({})", name, e.what());
            }
        }
        job_names.resize(batch.jobs.size(), &name);
        if (batch.jobs.size() != jobs_before) {
            continue; // counted when its job has run
        }
        count(loaded);
    }
    warmup_jobs = nullptr;
    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    const auto rebuilt_at = std::chrono::steady_clock::now();
    const u32 threads = u32(std::min<size_t>(WarmupThreads(), std::max<size_t>(batch.jobs.size(), 1)));
    std::atomic<size_t> next_job{0};
    std::atomic<u32> refused{0};
    const auto worker = [&] {
        for (size_t i; (i = next_job.fetch_add(1)) < batch.jobs.size();) {
            {
                std::scoped_lock lock{guard_mutex};
                building.push_back(*job_names[i]);
                write_guard();
            }
            const bool created = batch.jobs[i]();
            {
                std::scoped_lock lock{guard_mutex};
                building.erase(std::find(building.begin(), building.end(), *job_names[i]));
                write_guard();
            }
            if (!created) {
                refused.fetch_add(1);
                LOG_WARNING(Render, "Skipping pipeline {}: the driver refused it", *job_names[i]);
            }
            count(created);
        }
    };
    building.clear();
    write_guard();
    std::vector<std::thread> pool;
    for (u32 t = 1; t < threads; ++t) {
        pool.emplace_back(worker);
    }
    worker();
    for (auto& thread : pool) {
        thread.join();
    }
    // A pipeline the driver refuses is a damaged cache entry, as one whose record fails to load.
    num_damaged += refused.load();
    if (guard.is_open()) {
        guard.close();
        std::error_code ignored;
        std::filesystem::remove(guard_path, ignored);
        // The warm-up completed: a start that ended in it before no longer counts.
        if (!off_path.empty()) {
            std::filesystem::remove(off_path, ignored);
        }
    }

    if (num_damaged) {
        // Nothing preloaded is trusted: modules of a damaged entry may sit in programs that later
        // lookups would reuse. Start as with no cache and write a fresh one.
        LOG_WARNING(Render, "Pipeline cache: {} damaged entries, rebuilding it", num_damaged);
        graphics_pipelines.clear();
        compute_pipelines.clear();
        std::unordered_set<VkShaderModule> modules;
        for (const auto& [_, program] : program_cache) {
            if (!program) {
                continue;
            }
            for (const auto& permutation : program->modules) {
                if (permutation.module) {
                    modules.insert(VkShaderModule(permutation.module));
                }
            }
        }
        for (const VkShaderModule module : modules) {
            instance.GetDevice().destroyShaderModule(vk::ShaderModule{module});
        }
        program_cache.clear();
        database.Clear();
        database.FinishPreload();
        save_profile();
        GpuCacheIdentity::Started(database.FolderPath());
        std::scoped_lock lock{progress_mutex};
        precache_progress.loaded = 0;
        return;
    }

    const auto status = GetPrecacheProgress();
    LOG_INFO(Render, "Preloaded {} of {} pipelines ({} rejected)", status.loaded, status.total,
             status.rejected);
    std::printf("GPU cache: %u of %u cached pipelines built at the start in %.1f s (%u left out; "
                "their state %.1f s, then the driver on %u threads, BB_WARMUP_THREADS)\n",
                status.loaded, status.total,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - warmup_started).count(),
                status.rejected, std::chrono::duration<double>(rebuilt_at - warmup_started).count(),
                threads);
    std::fflush(stdout);

    database.FinishPreload();
}

void PipelineCache::Sync() {
    // bbport (Lantern S1-F01): the driver cache is saved with the records (once: the saver
    // during play stops for good here).
    driver_cache_shutdown.store(true, std::memory_order_release);
    StopDriverCacheSaver();
    std::scoped_lock save_lock{DriverCacheSaveMutex()};
    std::scoped_lock lock{native_cache_mutex};
    try {
        SaveNativeCache();
        Storage::DataBase::Instance().Close();
    } catch (const std::exception& error) {
        LOG_WARNING(Render, "Pipeline cache shutdown save failed: {}", error.what());
    }
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(flattened_ud_buf);
    srt_info.Serialize(ar);
    // bbport (Lantern S2-F1b): last in the record (nothing when the plan is invalid), so a
    // cached shader runs its plan with BB_NATIVE_TABLES=1.
    table_plan.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);

    if (!srt_info.Deserialize(ar)) {
        return false;
    }
    // bbport (Lantern S2-F1b): a record without a plan ends here (its shader runs the walker).
    // Zero bytes to the end are padding an older writer left, not a plan.
    table_plan = {};
    if (ar.IsEoS()) {
        return true;
    }
    const u8* rest = ar.CurrPtr();
    if (std::all_of(rest, rest + ar.Remaining(), [](u8 byte) { return byte == 0; })) {
        return true;
    }
    return table_plan.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    // bbport: no walker (one from the cache that this host could not use): stored without code.
    const auto* code = static_cast<const u8*>(SrtWalkerCode(walker_func));
    if (walker_func_size && !code) {
        PersistentSrtInfo copy = *this;
        copy.walker_func = {};
        copy.walker_func_size = 0;
        srt.Write(&copy, sizeof(copy));
        return;
    }
    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(code, walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));
    // bbport: the stored walker pointer belonged to the process that wrote the file.
    walker_func = {};

    if (walker_func_size) {
        // bbport: the size is checked before the code is registered (it becomes executable):
        // a cut-short file must not have bytes past its end run as the walker.
        const auto code = ar.CurrPtr();
        ar.Advance(walker_func_size);
        walker_func = RegisterWalkerCode(code, walker_func_size);
        if (!walker_func) {
            walker_func_size = 0;
            return false;
        }
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (fetch_shader_data) {
        spec.Write(sizeof(*fetch_shader_data));
        fetch_shader_data->Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    bitset = std::bitset<MaxStageResources>(bits);

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);

    return true;
}

} // namespace Shader
