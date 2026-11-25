// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <shared_mutex>
#include <variant>
#include <boost/container/static_vector.hpp>
#include <tsl/robin_map.h>
#include "common/polyfill_thread.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/driver_cache_save.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_gx_pipelines.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
}

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Vulkan {

class Instance;
class Scheduler;
class ShaderCache;

struct Program {
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};
    size_t last_used = 0; ///< bbport: permutation of the previous lookup, compared first
    /// bbport: `info` as translated, for draw-preparation workers (they must not read `info`,
    /// whose user data the GPU thread rewrites every draw). Guarded by programs_mutex.
    std::unique_ptr<Shader::Info> info_template;

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec) {
        modules.emplace_back(module, std::move(spec));
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        modules[perm_idx] = {module, std::move(spec)};
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

} // namespace Vulkan

namespace AmdGpu {
union Regs;
}

namespace Vulkan {

/// bbport: state of one graphics/compute pipeline selection. The GPU thread owns one
/// (PipelineCache::sel); draw-preparation workers use their own with their register copies.
struct PipelineSelection {
    const AmdGpu::Regs* regs{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    GraphicsPipelineKey graphics_key{};
    bool motion = false;
    DrawIndirectParams draw_indirect_params{};
    struct PrepWorker* worker{}; ///< set: read-only selection for a draw-preparation worker
};

/// bbport: a draw-preparation worker's own program state (see vk_draw_prep.h).
struct PrepWorker {
    struct Stage {
        const Program* program;
        u64 hash;
        Shader::HwStage hw_stage;
        VAddr pgm_base;
        const std::vector<u32>* flat;
    };
    // Node-based: stages keep pointers to these Infos while later stages are inserted.
    std::unordered_map<const Program*, Shader::Info> infos;
    boost::container::static_vector<Stage, MaxShaderStages> stages;
    bool failed = false;
};

struct PreparedDraw;

/// bbport (Lantern S1-F81): how far the start's pipeline warm-up is (a loading screen's bar).
struct PrecacheProgress {
    u32 total{};
    u32 loaded{};
    u32 rejected{};
    bool complete{};

    float Fraction() const {
        return total ? float(loaded + rejected) / total : (complete ? 1.0f : 0.0f);
    }
};

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    void WarmUp();
    void Sync();

    /// bbport (Lantern S1-F81): available even while the renderer constructor runs WarmUp().
    static PrecacheProgress GetPrecacheProgress();
    /// bbport: saves every pipeline cache now (Sync). For exit paths that end the process
    /// without destructors (_Exit); the caches stay usable for nothing after it.
    static void SaveAllForShutdown();
    /// bbport (the app's SAVE before it stops or ends the game, bb_present_proto.h): saves the
    /// driver cache of every pipeline cache now when it has new pipelines, and waits (at most
    /// `wait`) for the queued record writes. Unlike SaveAllForShutdown the caches stay in use.
    /// True when something was written.
    static bool SaveAllNow(std::chrono::milliseconds wait);

    bool LoadComputePipeline(Serialization::Archive& ar);
    bool LoadGraphicsPipeline(Serialization::Archive& ar);
    /// `expected_hash`: the permutation hash the key names (bbport, Lantern S1-F05: a record
    /// of another permutation or program is not loaded).
    bool LoadPipelineStage(Serialization::Archive& ar, size_t stage, u64 expected_hash);

    /// `indirect`: the draw's arguments are in memory (bbport: never skipped while compiling).
    /// `gx_record`: the key of the record GX made for the draw (bbport, BB_GX_DRAWS: vk_gx_pipelines.h), 0 for none.
    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {},
                                                const PreparedDraw* prepared = nullptr,
                                                bool indirect = false, u64 gx_record = 0);
    /// bbport (BB_GX_NATIVE=1): the stages (bit 0 vertex, bit 1 pixel) whose flattened user data the last
    /// GetGraphicsPipeline left for the draw's record to fill.
    [[nodiscard]] u32 GxUnfilled() const noexcept {
        return gx_pipelines.Unfilled();
    }

    /// bbport: worker side of draw preparation: selects the pipeline key for `sel.regs` without
    /// creating anything. False when a program or permutation does not exist yet.
    bool PrepareGraphicsPipeline(PipelineSelection& sel);

    /// bbport: GPU-thread side: the pipeline for a prepared draw after checking that registers
    /// and flattened user data match; null to take the regular path.
    const GraphicsPipeline* TryPreparedPipeline(const PreparedDraw& prepared);

    /// bbport: the prepared draw the last GetGraphicsPipeline used, or null (regular path).
    [[nodiscard]] const PreparedDraw* UsedPrepared() const noexcept {
        return used_prepared;
    }

    const ComputePipeline* GetComputePipeline();

    using Result = std::tuple<const Shader::Info*, vk::ShaderModule,
                              std::optional<Shader::Gcn::FetchShaderData>, u64>;
    Result GetProgram(PipelineSelection& sel, Shader::HwStage stage, Shader::SwStage l_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

    /// bbport (Lantern S1-F45): motion pipelines are selected only while object motion is on
    /// (their set 1 is then bound by ObjectMotion::BindAddresses).
    void SetObjectMotionEnabled(bool enabled) {
        if (object_motion_enabled != enabled) {
            gx_pipelines.Clear(); // (bbport, BB_GX_DRAWS: remembered pipelines were chosen the other way)
        }
        object_motion_enabled = enabled;
    }

    /// bbport: makes what the GPU wrote to [address, address + size) visible to the CPU (the
    /// rasterizer's: drain, finish, read back). Called on the GPU command thread for a program
    /// that is not whole in the CPU's view (a copy into place by the GPU).
    std::function<void(VAddr, u64)> program_memory_sync;

private:
    /// bbport (Lantern S1-F01): the driver's VkPipelineCache, kept in <serial>-drv<id>.vkcache (a BPBC
    /// envelope: vendor, device, driver version and id, cache UUID, checksum) and saved during
    /// play (Android ends the game with SIGKILL: no save at exit is ever reached there).
    void CreateNativeCache();
    void SaveNativeCache();
    enum class DriverCacheRead : u8 { Read, Off, Failed };
    struct DriverCacheSnapshot {
        DriverCacheRead status = DriverCacheRead::Off;
        vk::Result result = vk::Result::eSuccess;
        std::vector<u8> payload;
    };
    [[nodiscard]] DriverCacheSnapshot SnapshotDriverCache();
    static std::mutex& DriverCacheSaveMutex();
    void NoteDriverCachePipeline() noexcept;
    void StartDriverCacheSaver();
    void StopDriverCacheSaver();
    void RunDriverCacheSaver(std::stop_token stop);
    DriverCacheSave::Step TrySaveDriverCache();
    bool SaveDriverCacheNow();
    void ReportDriverCacheSaves() const;
    // Only pipeline creation and shutdown snapshots take this lock, never cache hits.
    std::mutex native_cache_mutex;

    /// bbport: whether `code` is a whole program (its header where its first instruction says);
    /// `may_sync` (GPU command thread): what the GPU wrote there is read back once first.
    bool LooksLikeProgram(const u32* code, Shader::HwStage stage, bool may_sync);
    /// bbport: whether a new program decodes whole (else read back once and tried again).
    bool ProgramDecodes(const Shader::ShaderParams& params, Shader::HwStage stage);
    /// bbport: program_memory_sync, at most once per address every 100 ms. False: not tried.
    bool SyncProgramMemory(VAddr address, u64 size);
    std::unordered_map<VAddr, std::chrono::steady_clock::time_point> program_sync_tried;

    /// The registers' way of GetGraphicsPipeline (the prepared draw, else the key).
    const GraphicsPipeline* SelectGraphicsPipeline(const DrawIndirectParams params,
                                                   const PreparedDraw* prepared, bool indirect);
    bool RefreshGraphicsKey(PipelineSelection& sel);
    bool RefreshGraphicsStages(PipelineSelection& sel);
    bool RefreshComputeKey();

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    const Shader::RuntimeInfo& BuildRuntimeInfo(PipelineSelection& sel, Shader::HwStage stage,
                                                Shader::SwStage l_stage);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

    static std::mutex progress_mutex;
    static PrecacheProgress precache_progress;

private:
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    /// bbport: exclusive for program/permutation insertions, shared for worker lookups.
    std::shared_mutex programs_mutex;
    u64 prepared_hits = 0, prepared_misses = 0;
    const PreparedDraw* used_prepared = nullptr;
    GxPipelines gx_pipelines; ///< bbport (BB_GX_DRAWS): the pipelines GX's records chose
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    PipelineSelection sel{}; ///< GPU thread selection state
    /// bbport (Lantern S1-F05): the warm-up's loaded stages: where each one's bindings start (its
    /// specialization) and how many it has; `warmup_mip_bindings`: one has an image bound per
    /// mip level, whose count needs the draw's descriptor.
    std::array<Shader::Backend::Bindings, MaxShaderStages> warmup_start{}, warmup_count{};
    bool warmup_mip_bindings = false;
    bool object_motion_enabled = false;
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;

    /// bbport BB_ASYNC_PIPELINES: a new pipeline is created on compile threads (Lantern S1-F02:
    /// vk_graphics_pipeline.cpp, pipeline_compile_queue.h) instead of the game standing still for
    /// the driver (18 ms a pipeline on a GTX 1060, 1-4 s hitches on a first session). A draw of a
    /// pass drawn every frame (AsyncSkippable) goes without it for at most
    /// BB_SKIP_UNCOMPILED_MS (SkipUncompiled); every other draw binds it on a recording thread
    /// (Pipeline::BindWhenCompiled).
    bool AsyncSkippable(const PipelineSelection& sel, bool indirect);
    /// bbport (Lantern S2-F8/F10): the native shader fields of the profile from the switches
    /// (BB_NATIVE_SHADERS, BB_UBO_*, BB_EARLY_Z) and the device's limits.
    void SetupNativeShaderProfile();
    bool SkipUncompiled(const GraphicsPipeline* pipeline, bool indirect);

    struct DriverCacheSaves {
        u64 last_save_ns = 0;
        u64 saved_through = 0;
        u64 saved = 0;
        u64 failed = 0;
        u64 too_few = 0;
        u64 too_soon = 0;
        u64 compiling = 0;
        u64 dropped = 0;
        bool closed = false;
    };
    DriverCacheSaves driver_cache_saves;
    std::atomic<u64> driver_cache_created{0};
    std::atomic<u64> driver_cache_last_new_ns{0};
    bool driver_cache_loaded = false;
    bool driver_cache_save_in_play = false;
    std::atomic<bool> driver_cache_device_lost{false};
    std::atomic<bool> driver_cache_shutdown{false};
    std::mutex driver_cache_wake_mutex;
    std::condition_variable_any driver_cache_wake;
    std::jthread driver_cache_saver; ///< last: stopped first (it reads the members above)
};

} // namespace Vulkan
