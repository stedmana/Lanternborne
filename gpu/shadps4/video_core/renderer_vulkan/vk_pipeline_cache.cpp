// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_set>
#include <signal.h>
#include <unistd.h>

#include "common/elf_info.h"
#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/native/capture.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "gx/gx_records.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_file.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/driver_cache_save.h"
#include "video_core/renderer_vulkan/pipeline_cache_blob.h"
#include "video_core/renderer_vulkan/vk_pipeline_lifter.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/motion_history.h"
#include "video_core/renderer_vulkan/pipeline_compile_queue.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "bbport_display.h"
#include "video_core/renderer_vulkan/vk_effect_shaders.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "bbport_guest_memory.h"
#include "bbport_settings.h"
#include "game_profile.h"
#include "bbport_toggles.h"

namespace Vulkan {

namespace {
/// bbport (Lantern S1-F81): every live PipelineCache, for SaveAllForShutdown.
struct CacheRegistry {
    std::mutex mutex;
    std::vector<PipelineCache*> caches;
    std::mutex driver_cache_save_mutex;
};

CacheRegistry& Registry() {
    // Process lifetime: presenters may be destroyed from another TU's static destructor.
    static auto* registry = new CacheRegistry;
    return *registry;
}

DriverCache::Identity DriverIdentity(const Instance& instance) {
    DriverCache::Identity id{instance.GetVendorID(), instance.GetDeviceID(),
                             instance.GetDriverVersion(), u32(instance.GetDriverID()), {}};
    const auto uuid = instance.GetPipelineCacheUUID();
    std::copy(uuid.begin(), uuid.end(), id.uuid.begin());
    return id;
}

/// bbport: one file per driver kind (the stock Qualcomm driver and the bundled Turnip builds
/// report other driver ids), so switching between them keeps each one's cache; an update of the
/// same driver replaces its file (the identity no longer matches: DriverCache::Decode).
std::filesystem::path DriverCachePath(const Instance& instance) {
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           fmt::format("{}-drv{}.vkcache", Common::ElfInfo::Instance().GameSerial(),
                       u32(instance.GetDriverID()));
}

u64 SteadyNowNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

u64 OwnProcessId() {
    return u64(getpid());
}

bool ProcessAlive(u64 pid) {
    // Signal 0 only checks that the process exists (EPERM: it exists, another user's).
    return pid != 0 && pid <= DriverCacheSave::MaxProcessId &&
           (kill(pid_t(pid), 0) == 0 || errno == EPERM);
}

std::string NameBytes(const std::filesystem::path& path) {
    const auto name = path.filename().u8string();
    return std::string(name.begin(), name.end());
}

void RemoveStaleDriverCacheTemporaries(const std::filesystem::path& target) {
    const auto target_name = NameBytes(target);
    const u64 own = OwnProcessId();
    u32 removed = 0, kept = 0, failed = 0;
    std::error_code error;
    std::filesystem::directory_iterator it{target.parent_path(), error};
    for (; !error && it != std::filesystem::directory_iterator{}; it.increment(error)) {
        const auto owner = DriverCacheSave::TemporaryOwner(NameBytes(it->path()), target_name);
        if (!owner) {
            continue;
        }
        if (!DriverCacheSave::RemoveTemporary(*owner, own, *owner != own && ProcessAlive(*owner))) {
            ++kept;
            continue;
        }
        std::error_code remove_error;
        if (std::filesystem::remove(it->path(), remove_error)) {
            ++removed;
        } else {
            ++failed;
        }
    }
    if (removed || failed) {
        std::printf("GPU cache: removed %u unfinished driver cache files of ended runs (%u could not be "
                    "removed, %u of running ones kept)\n",
                    removed, failed, kept);
        std::fflush(stdout);
    }
}

/// bbport: BB_DRIVER_CACHE_SAVE=0: the driver cache is not saved during play, only by
/// SaveAllForShutdown and the destructor, which Android never reaches (the app ends the game
/// with SIGKILL). On by default.
bool DriverCacheSaveInPlay() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DRIVER_CACHE_SAVE");
        return !(env && env[0] == '0');
    }();
    return enabled;
}
} // namespace

std::mutex PipelineCache::progress_mutex;
PrecacheProgress PipelineCache::precache_progress;

PrecacheProgress PipelineCache::GetPrecacheProgress() {
    std::scoped_lock lock{progress_mutex};
    return precache_progress;
}

void PipelineCache::SaveAllForShutdown() {
    std::scoped_lock lock{Registry().mutex};
    for (auto* cache : Registry().caches) {
        cache->Sync();
    }
}

bool PipelineCache::SaveAllNow(std::chrono::milliseconds wait) {
    const auto start = std::chrono::steady_clock::now();
    bool wrote = false;
    {
        std::scoped_lock lock{Registry().mutex};
        for (auto* cache : Registry().caches) {
            wrote = cache->SaveDriverCacheNow() || wrote;
        }
    }
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    const bool records = Storage::DataBase::Instance().WaitForWrites(
        std::max(std::chrono::milliseconds{0}, wait - spent));
    std::printf("GPU cache: saved for the app's pause (%s, record writes %s) in %lld ms\n",
                wrote ? "driver cache written" : "driver cache unchanged",
                records ? "done" : "still running", static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start).count()));
    std::fflush(stdout);
    return wrote;
}

/// bbport: the driver cache now, whatever the in-play rules (interval, count, compiles) say: the
/// app is about to stop the process. Only when the in-play saver runs (BB_DRIVER_CACHE_SAVE) and
/// has not stopped, failed or lost the device, and only with pipelines new since the last save.
/// Counts as an in-play save (the saver's next one starts from here).
bool PipelineCache::SaveDriverCacheNow() {
    if (!driver_cache_save_in_play || driver_cache_device_lost.load(std::memory_order_relaxed) ||
        driver_cache_shutdown.load(std::memory_order_acquire)) {
        return false;
    }
    std::scoped_lock lock{DriverCacheSaveMutex()};
    auto& saves = driver_cache_saves;
    const u64 through = driver_cache_created.load(std::memory_order_acquire);
    if (saves.closed || saves.failed != 0 || through == saves.saved_through) {
        return false;
    }
    const u64 now = SteadyNowNs();
    const auto snapshot = SnapshotDriverCache();
    if (snapshot.status != DriverCacheRead::Read) {
        return false;
    }
    const auto file_data = DriverCache::Encode(snapshot.payload, DriverIdentity(instance));
    if (file_data.empty() || !Storage::ReplaceCacheFile(DriverCachePath(instance), file_data)) {
        return false; // the file stays as it was; the in-play saver tries again later
    }
    saves.saved_through = through;
    saves.last_save_ns = now;
    ++saves.saved;
    return true;
}

void PipelineCache::CreateNativeCache() {
    std::vector<u8> file_data;
    std::span<const u8> initial_data;
    if (EmulatorSettings.IsPipelineCacheEnabled()) {
        const auto path = DriverCachePath(instance);
        RemoveStaleDriverCacheTemporaries(path);
        const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read};
        const auto size = file.IsOpen() ? file.GetSize() : 0;
        if (size >= DriverCache::HeaderBytes && size <= DriverCache::MaxBytes + DriverCache::HeaderBytes) {
            file_data.resize(size);
            if (file.Read(file_data) == file_data.size()) {
                initial_data = DriverCache::Decode(file_data, DriverIdentity(instance));
            }
        }
        if (size && initial_data.empty()) {
            LOG_INFO(Render_Vulkan, "Ignoring incompatible or incomplete Vulkan driver cache");
        }
        std::printf("GPU cache: driver pipeline cache %s (%s, %.1f MB)\n",
                    !initial_data.empty() ? "loaded"
                    : size                ? "from another driver or damaged: starts empty"
                                          : "starts empty",
                    path.filename().string().c_str(), double(initial_data.size()) / 1e6);
        std::fflush(stdout);
    }
    const vk::PipelineCacheCreateInfo info{
        .initialDataSize = initial_data.size(),
        .pInitialData = initial_data.empty() ? nullptr : initial_data.data(),
    };
    auto [result, cache] = instance.GetDevice().createPipelineCacheUnique(info);
    bool loaded = !initial_data.empty();
    if (result != vk::Result::eSuccess && !initial_data.empty()) {
        LOG_WARNING(Render_Vulkan, "Driver rejected its pipeline cache: {}", vk::to_string(result));
        auto [retry_result, retry_cache] = instance.GetDevice().createPipelineCacheUnique({});
        result = retry_result;
        cache = std::move(retry_cache);
        loaded = false;
    }
    ASSERT_MSG(result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(result));
    pipeline_cache = std::move(cache);
    driver_cache_loaded = loaded;
}

std::mutex& PipelineCache::DriverCacheSaveMutex() {
    return Registry().driver_cache_save_mutex;
}

PipelineCache::DriverCacheSnapshot PipelineCache::SnapshotDriverCache() {
    DriverCacheSnapshot snapshot;
    if (!pipeline_cache || !EmulatorSettings.IsPipelineCacheEnabled()) {
        return snapshot;
    }
    snapshot.status = DriverCacheRead::Failed;
    size_t size{};
    const auto device = instance.GetDevice();
    snapshot.result = device.getPipelineCacheData(*pipeline_cache, &size, nullptr);
    if (snapshot.result != vk::Result::eSuccess) {
        if (snapshot.result == vk::Result::eErrorDeviceLost) {
            driver_cache_device_lost.store(true, std::memory_order_relaxed);
        }
        return snapshot;
    }
    size = std::min(size, DriverCache::MaxBytes);
    snapshot.payload.resize(size);
    snapshot.result = device.getPipelineCacheData(*pipeline_cache, &size, snapshot.payload.data());
    // Vulkan explicitly guarantees that even VK_INCOMPLETE data is a usable cache blob.
    // Bounding the snapshot avoids unbounded disk/allocation growth on long sessions.
    if (snapshot.result != vk::Result::eSuccess && snapshot.result != vk::Result::eIncomplete) {
        if (snapshot.result == vk::Result::eErrorDeviceLost) {
            driver_cache_device_lost.store(true, std::memory_order_relaxed);
        }
        snapshot.payload.clear();
        return snapshot;
    }
    snapshot.payload.resize(size);
    snapshot.status = DriverCacheRead::Read;
    return snapshot;
}

void PipelineCache::SaveNativeCache() {
    if (!driver_cache_saves.closed) {
        driver_cache_saves.closed = true;
        ReportDriverCacheSaves();
    }
    if (!DriverCacheSave::ExitSaveNeeded(driver_cache_save_in_play && driver_cache_saves.failed == 0 &&
                                             driver_cache_saves.saved != 0,
                                         driver_cache_created.load(std::memory_order_acquire) -
                                             driver_cache_saves.saved_through,
                                         PipelineJobsUnfinished())) {
        std::printf("GPU cache: nothing new since the last driver cache save during play; the save at "
                    "the end is skipped\n");
        std::fflush(stdout);
        return;
    }
    const auto snapshot = SnapshotDriverCache();
    if (snapshot.status == DriverCacheRead::Off) {
        return;
    }
    if (snapshot.status == DriverCacheRead::Failed) {
        LOG_WARNING(Render_Vulkan, "Cannot read Vulkan driver cache: {}", vk::to_string(snapshot.result));
        return;
    }
    const auto file_data = DriverCache::Encode(snapshot.payload, DriverIdentity(instance));
    if (!file_data.empty() && !Storage::ReplaceCacheFile(DriverCachePath(instance), file_data)) {
        LOG_WARNING(Render_Vulkan, "Cannot save Vulkan driver cache; keeping the previous file");
    }
}

void PipelineCache::NoteDriverCachePipeline() noexcept {
    driver_cache_created.fetch_add(1, std::memory_order_release);
    driver_cache_last_new_ns.store(SteadyNowNs(), std::memory_order_relaxed);
}

void PipelineCache::StartDriverCacheSaver() {
    if (!DriverCacheSaveInPlay() || !pipeline_cache || !EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }
    const u64 now = SteadyNowNs();
    {
        std::scoped_lock lock{DriverCacheSaveMutex()};
        driver_cache_saves.last_save_ns = now;
    }
    if (!driver_cache_loaded) {
        // The warm-up's pipelines are new to an empty driver cache: they count for a save too.
        driver_cache_created.fetch_add(GetPrecacheProgress().loaded, std::memory_order_relaxed);
        driver_cache_last_new_ns.store(now, std::memory_order_relaxed);
    }
    driver_cache_save_in_play = true;
    driver_cache_saver = std::jthread{[this](std::stop_token stop) { RunDriverCacheSaver(stop); }};
    std::printf("GPU cache: the driver cache is saved during play (BB_DRIVER_CACHE_SAVE=0: off): "
                "at most every %llu s, after %llu new pipelines and %llu s without one\n",
                static_cast<unsigned long long>(DriverCacheSave::MinIntervalNs / DriverCacheSave::NsPerSecond),
                static_cast<unsigned long long>(DriverCacheSave::MinNewPipelines),
                static_cast<unsigned long long>(DriverCacheSave::CompileQuietNs / DriverCacheSave::NsPerSecond));
    std::fflush(stdout);
}

void PipelineCache::StopDriverCacheSaver() {
    if (driver_cache_saver.joinable()) {
        driver_cache_saver.request_stop();
        {
            std::scoped_lock lock{driver_cache_wake_mutex};
        }
        driver_cache_wake.notify_all();
        driver_cache_saver.join();
    }
}

void PipelineCache::RunDriverCacheSaver(std::stop_token stop) {
    Common::SetCurrentThreadName("bb:DriverCache");
    const auto poll = std::chrono::nanoseconds(DriverCacheSave::PollIntervalNs);
    while (!stop.stop_requested()) {
        {
            // Not the stop_token overload of wait_for: libc++ may lack it (polyfill_thread.h).
            std::unique_lock lock{driver_cache_wake_mutex};
            driver_cache_wake.wait_for(lock, poll, [&] { return stop.stop_requested(); });
        }
        if (stop.stop_requested()) {
            return;
        }
        if (TrySaveDriverCache() == DriverCacheSave::Step::Stop) {
            std::printf("GPU cache: the GPU device was lost; no more driver cache saves during play\n");
            std::fflush(stdout);
            return;
        }
    }
}

DriverCacheSave::Step PipelineCache::TrySaveDriverCache() {
    struct Host {
        PipelineCache& cache;
        u64 through = 0;
        struct Data {
            DriverCacheSnapshot snapshot;
            std::vector<u8> file_data;
        };
        std::mutex& SaveMutex() { return DriverCacheSaveMutex(); }
        bool DeviceLost() { return cache.driver_cache_device_lost.load(std::memory_order_relaxed); }
        bool Closed() { return cache.driver_cache_saves.closed; }
        bool ShuttingDown() { return cache.driver_cache_shutdown.load(std::memory_order_acquire); }
        DriverCacheSave::Inputs Read() {
            const auto& saves = cache.driver_cache_saves;
            through = cache.driver_cache_created.load(std::memory_order_acquire);
            return {
                .now_ns = SteadyNowNs(),
                .last_save_ns = saves.last_save_ns,
                .last_new_pipeline_ns = cache.driver_cache_last_new_ns.load(std::memory_order_relaxed),
                .new_pipelines = through - saves.saved_through,
                .compiles_unfinished = PipelineJobsUnfinished(),
                .closed = saves.closed || saves.failed != 0 || ShuttingDown(),
            };
        }
        void Skipped(DriverCacheSave::Verdict verdict) {
            auto& saves = cache.driver_cache_saves;
            switch (verdict) {
            case DriverCacheSave::Verdict::TooFew:
                ++saves.too_few;
                break;
            case DriverCacheSave::Verdict::TooSoon:
                ++saves.too_soon;
                break;
            case DriverCacheSave::Verdict::Compiling:
                ++saves.compiling;
                break;
            default:
                break;
            }
        }
        Data Snapshot() {
            Data data{.snapshot = cache.SnapshotDriverCache()};
            if (data.snapshot.status == DriverCacheRead::Read) {
                data.file_data = DriverCache::Encode(data.snapshot.payload, DriverIdentity(cache.instance));
            }
            return data;
        }
        void Dropped() { ++cache.driver_cache_saves.dropped; }
        bool Write(const Data& data) {
            return !data.file_data.empty() &&
                   Storage::ReplaceCacheFile(DriverCachePath(cache.instance), data.file_data);
        }
        void Record(DriverCacheSave::Step step, const DriverCacheSave::Inputs& inputs) {
            auto& saves = cache.driver_cache_saves;
            if (step == DriverCacheSave::Step::Failed) {
                ++saves.failed;
                return;
            }
            saves.saved_through = through;
            saves.last_save_ns = inputs.now_ns;
            ++saves.saved;
        }
        void Report(DriverCacheSave::Step step, const DriverCacheSave::Inputs& inputs, const Data& data) {
            if (step == DriverCacheSave::Step::Failed) {
                const std::string reason = data.snapshot.status != DriverCacheRead::Read
                                               ? vk::to_string(data.snapshot.result)
                                               : data.file_data.empty() ? "the driver's data has another header"
                                                                        : "the file could not be replaced";
                std::printf("GPU cache: the driver cache could not be saved during play (%s); no more saves "
                            "during play\n",
                            reason.c_str());
            } else {
                std::printf("GPU cache: driver cache saved during play (%llu new pipelines, %.1f MB, %.0f ms)\n",
                            static_cast<unsigned long long>(inputs.new_pipelines),
                            double(data.file_data.size()) / 1e6, double(SteadyNowNs() - inputs.now_ns) / 1e6);
            }
            std::fflush(stdout);
        }
    } host{*this};
    return DriverCacheSave::PlaySave(host);
}

void PipelineCache::ReportDriverCacheSaves() const {
    if (!driver_cache_save_in_play) {
        return;
    }
    const auto& saves = driver_cache_saves;
    std::printf("GPU cache: driver cache saves during play: %llu saved, %llu failed, %llu dropped at the "
                "end; skipped %llu times with too few new pipelines, %llu within the interval, %llu "
                "while pipelines compiled\n",
                static_cast<unsigned long long>(saves.saved),
                static_cast<unsigned long long>(saves.failed),
                static_cast<unsigned long long>(saves.dropped),
                static_cast<unsigned long long>(saves.too_few),
                static_cast<unsigned long long>(saves.too_soon),
                static_cast<unsigned long long>(saves.compiling));
    std::fflush(stdout);
}

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 8192}, // Lantern S2-F8
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(PipelineSelection& sel, HwStage stage,
                                                             SwStage l_stage) {
    auto& info = sel.runtime_infos[u32(l_stage)];
    const auto& regs = (*sel.regs);
    const auto BuildCommon = [&](const auto& program) {
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = sel.infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        info.hw.vs.motion_vectors = sel.motion;
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        info.hw.fs.motion_vectors = sel.motion;
        // bbport (Lantern S2-F10): BB_EARLY_Z=1 follows the game's DEPTH_BEFORE_SHADER.
        info.hw.fs.depth_first =
            profile.early_fragment_tests && regs.depth_shader_control.depth_before_shader;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u8(ps_inputs[i].input_offset),
                .is_default = bool(ps_inputs[i].use_default),
                .is_flat = bool(ps_inputs[i].flat_shade),
                .default_value = u8(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = sel.graphics_key.color_buffers[i];
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->GetCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = sel.draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = sel.draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

// bbport (Lantern S2-F8, S1-F10): constant-only guest buffers as uniform buffers ("native
// shaders"). Off by default on Android until measured on a device: BB_NATIVE_SHADERS=1 turns it
// on (one switch; the rest have defaults). Every field is part of the profile the shader cache is
// checked against, so a change rebuilds the cache.
void PipelineCache::SetupNativeShaderProfile() {
    const auto env_is = [](const char* name, char value) {
        const char* env = std::getenv(name);
        return env && env[0] == value;
    };
    // bbport (Lantern S2-F10): opt-in, as in Lantern (measured slower there on NVIDIA; on Adreno
    // it may keep early-Z/LRZ for alpha-tested draws: unmeasured).
    profile.early_fragment_tests = env_is("BB_EARLY_Z", '1');
    if (profile.early_fragment_tests) {
        std::puts("Early depth: DEPTH_BEFORE_SHADER honoured (BB_EARLY_Z=1)");
    }
    const auto& limits = instance.GetPhysicalDevice().getProperties().limits;
    const vk::DriverId driver = instance.GetDriverID();
    const bool tiler = driver == vk::DriverId::eQualcommProprietary ||
                       driver == vk::DriverId::eMesaTurnip;
    // bbport: BB_BUFFER_OFFSETS = auto (default: the push-data offsets exist when
    // minStorageBufferOffsetAlignment > 4) / 1 (on: a binding is aligned down and the shader adds
    // the remainder; on Turnip, which reports 4, every remainder of a storage binding is 0) /
    // 0 (off). BB_NATIVE_SHADERS=1 needs the offsets and turns them on by itself unless 0.
    // Everything that reads them follows profile.needs_buffer_offsets (never the alignment).
    const bool native_requested = env_is("BB_NATIVE_SHADERS", '1');
    const char* offsets_env = std::getenv("BB_BUFFER_OFFSETS");
    const bool offsets_on = offsets_env && offsets_env[0] == '1';
    const bool offsets_off = offsets_env && offsets_env[0] == '0';
    const bool offsets_auto = profile.needs_buffer_offsets; // the device's rule
    const char* offsets_why = "auto: device rule";
    if (offsets_off) {
        profile.needs_buffer_offsets = false;
        offsets_why = "BB_BUFFER_OFFSETS=0";
    } else if (offsets_on) {
        profile.needs_buffer_offsets = true;
        offsets_why = "BB_BUFFER_OFFSETS=1";
    } else if (native_requested) {
        profile.needs_buffer_offsets = true;
        offsets_why = "forced on by BB_NATIVE_SHADERS=1";
    }
    if (offsets_env || native_requested || profile.needs_buffer_offsets) {
        std::printf("Buffer offsets in push data: %s (%s; device rule %s, "
                    "minStorageBufferOffsetAlignment %llu)\n",
                    profile.needs_buffer_offsets ? "on" : "off", offsets_why,
                    offsets_auto ? "on" : "off", (unsigned long long)instance.StorageMinAlignment());
    }
    if (native_requested) {
        // Uniform buffers need the per-buffer offset in the push data (a uniform-aligned
        // binding leaves a remainder of at most 255 bytes), the 64 KiB range the shaders declare,
        // and room for every guest buffer of a stage as a uniform buffer.
        const char* missing =
            !profile.needs_buffer_offsets ? "buffer offsets are off (BB_BUFFER_OFFSETS=0)"
            : instance.UniformMinAlignment() > 256 ? "minUniformBufferOffsetAlignment > 256"
            : limits.maxUniformBufferRange < 65536 ? "maxUniformBufferRange < 65536"
            : limits.maxPerStageDescriptorUniformBuffers < Shader::NUM_BUFFERS
                ? "maxPerStageDescriptorUniformBuffers too small"
            : limits.maxDescriptorSetUniformBuffers < Shader::NUM_BUFFERS
                ? "maxDescriptorSetUniformBuffers too small"
                : nullptr;
        if (missing) {
            if (!offsets_on && !offsets_off) {
                profile.needs_buffer_offsets = offsets_auto; // declined: back to the device rule
            }
            std::printf("Native shaders: off, the device does not allow them (%s; "
                        "maxUniformBufferRange %u, minUniformBufferOffsetAlignment %llu)\n",
                        missing, limits.maxUniformBufferRange,
                        (unsigned long long)instance.UniformMinAlignment());
        } else {
            profile.uniform_constant_buffers = true;
        }
    }
    if (profile.uniform_constant_buffers) {
        const auto vk12 = instance.GetPhysicalDevice()
                              .getFeatures2<vk::PhysicalDeviceFeatures2,
                                            vk::PhysicalDeviceVulkan12Features>()
                              .get<vk::PhysicalDeviceVulkan12Features>();
        profile.uniform_dword_layout =
            vk12.uniformBufferStandardLayout && !env_is("BB_UBO_DWORDS", '0');
        // Lantern's BB_UBO_EXACT (bind at the V#'s exact address) stays off: the constant
        // buffers the GPU wrote then need a GPU copy each, which ends the render pass (tile
        // store and load on Adreno). Rasterizer::BindBuffers has no copy path for it here.
        profile.uniform_exact_base = false;
        if (env_is("BB_UBO_EXACT", '1')) {
            std::printf("Native shaders: BB_UBO_EXACT=1 ignored (%s)\n",
                        tiler ? "a tiler: its copies would end render passes"
                              : "not supported on Android");
        }
        // Which stages take uniform buffers, to find where they cost GPU time. BB_UBO_STAGES
        // lists them (fs, vs, gs, tcs, tes, cs; "none" for none); unset, all of them.
        if (const char* ubo_stages = std::getenv("BB_UBO_STAGES")) {
            static constexpr std::pair<const char*, Shader::SwStage> names[] = {
                {"fs", Shader::SwStage::Fragment},
                {"vs", Shader::SwStage::Vertex},
                {"gs", Shader::SwStage::Geometry},
                {"tcs", Shader::SwStage::TessellationControl},
                {"tes", Shader::SwStage::TessellationEval},
                {"cs", Shader::SwStage::Compute},
            };
            const std::string list = std::string(",") + ubo_stages + ",";
            u8 skip = 0;
            for (const auto& [name, stage] : names) {
                if (list.find(std::string(",") + name + ",") == std::string::npos) {
                    skip |= u8(1u << static_cast<u32>(stage));
                }
            }
            profile.uniform_stage_skip = skip;
        }
        profile.flatbuf_storage = env_is("BB_UBO_FLATBUF", '0');
        const char* stages = std::getenv("BB_UBO_STAGES");
        std::printf("Native shaders: constant buffers as uniform buffers (BB_NATIVE_SHADERS=1), "
                    "%s, %s, stages: %s (BB_UBO_STAGES), user data in %s (BB_UBO_FLATBUF); "
                    "maxUniformBufferRange %u, minUniformBufferOffsetAlignment %llu\n",
                    profile.uniform_dword_layout ? "dwords (BB_UBO_DWORDS=0: uvec4s)" : "uvec4s",
                    "offset in push data",
                    stages ? stages : "all",
                    profile.flatbuf_storage ? "a storage buffer" : "a uniform buffer",
                    limits.maxUniformBufferRange,
                    (unsigned long long)instance.UniformMinAlignment());
    }
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    sel.regs = &liverpool->regs;
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        // bbport: older NVIDIA (Pascal) has no barycentrics; BB_INTERP_INT_FIX=0/1 overrides.
        .needs_integer_interpolation_fix = [&] {
            if (const char* env = std::getenv("BB_INTERP_INT_FIX")) {
                return env[0] == '1';
            }
            return !instance.IsFragmentShaderBarycentricSupported() &&
                   instance.GetDriverID() == vk::DriverId::eNvidiaProprietary;
        }(),
        .needs_lds_barriers = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
        // bbport BB_LAYER_MEMORY: buffers over nearly all memory go through the page table.
        .paged_buffers = VideoCore::BufferCache::LayerPagedActive(),
        // The game's buffer copy shader, from its profile (games/).
        .buffer_copy_shader_hash = Game::BufferCopyShader(),
        // bbport: another aspect ratio than 16:9 (part of the profile the shader cache is checked against).
        .ui_edge_stretch = BbDisplay::NonNative(),
    };
    SetupNativeShaderProfile();
    // bbport (Lantern S1-F01): the driver cache exists before the warm-up, whose pipelines go
    // into it (Android created an empty one after the warm-up and never saved it).
    CreateNativeCache();
    WarmUp();
    StartDriverCacheSaver();
    std::scoped_lock lock{Registry().mutex};
    Registry().caches.push_back(this);
}

PipelineCache::~PipelineCache() {
    StopDriverCacheSaver();
    {
        std::scoped_lock lock{Registry().mutex};
        std::erase(Registry().caches, this);
    }
    Sync();
}

// bbport: shader/pipeline compile time on the GPU thread, reported by BB_FRAME_STATS.
std::atomic<u64> g_bb_compile_ns;
std::atomic<u32> g_bb_compiles;
namespace {
struct CompileTimer {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CompileTimer() {
        g_bb_compile_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - start)
                                   .count());
        ++g_bb_compiles;
    }
};
} // namespace

// bbport: programs that are not whole in the CPU's view (upstream bloodborne_pc 0.6, #144, #165):
// the game copies some programs into place with the GPU (DMA), which in copy mode reaches the
// game's memory only when read back, or the memory was reused. The header search found the next
// program's header (or none: an assertion) and the translator decoded garbage (decode.cpp
// assertions): the game ended with code 23 while areas streamed in. Now what the GPU wrote there is
// read back once, and a draw whose program still is not one is skipped.
bool PipelineCache::SyncProgramMemory(VAddr address, u64 size) {
    if (!program_memory_sync) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (const auto tried = program_sync_tried.find(address);
        tried != program_sync_tried.end() && now - tried->second < std::chrono::milliseconds(100)) {
        return false;
    }
    if (program_sync_tried.size() >= 4096) {
        program_sync_tried.clear();
    }
    program_sync_tried[address] = now;
    program_memory_sync(address, size);
    return true;
}

bool PipelineCache::LooksLikeProgram(const u32* code, Shader::HwStage stage, bool may_sync) {
    // Its header where its first instruction says: a header found further on (the search) may be
    // the next program's while this one is still being copied in.
    if (AmdGpu::DirectBinaryInfo(code)) {
        return true;
    }
    const u32 first = code[0];
    if (may_sync && SyncProgramMemory(reinterpret_cast<VAddr>(code), 0x10000)) {
        if (AmdGpu::DirectBinaryInfo(code)) {
            static std::atomic<u32> told{0};
            if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_INFO(Render_Vulkan, "stage {} program at {} arrived from the GPU's writes",
                         u32(stage), fmt::ptr(code));
            }
            return true;
        }
        // Read back and still no header in place: a program laid out differently (the header
        // searched for, as before), else not a program.
        if (first == 0xBEEB03FF && code[0] == 0xBEEB03FF && AmdGpu::FindBinaryInfo(code)) {
            return true;
        }
    }
    static std::atomic<u32> reported{0};
    if (may_sync && reported.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_WARNING(Render_Vulkan,
                    "stage {} program at {} is not a whole program ({:#010x} {:#010x} {:#010x} "
                    "{:#010x}): draw skipped",
                    u32(stage), fmt::ptr(code), code[0], code[1], code[2], code[3]);
    }
    return false;
}

bool PipelineCache::ProgramDecodes(const Shader::ShaderParams& params, Shader::HwStage stage) {
    size_t bad = 0;
    if (Shader::Gcn::ProgramDecodes(params.code, &bad)) {
        return true;
    }
    const u32 word = params.code[bad];
    const bool synced = SyncProgramMemory(params.Base(), params.code.size_bytes());
    const bool decodes = synced && Shader::Gcn::ProgramDecodes(params.code, &bad);
    static std::atomic<u32> reported{0};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_WARNING(Render_Vulkan,
                    "stage {} program {:#x} at {:#x} ({} bytes): word {:#010x} at dword {} does not "
                    "decode; {}",
                    u32(stage), params.hash, params.Base(), params.code.size_bytes(), word, bad,
                    decodes ? "decodes after reading back what the GPU wrote"
                            : "draw skipped");
    }
    return decodes;
}

bool PipelineCache::PrepareGraphicsPipeline(PipelineSelection& worker_sel) {
    // Tessellation stages read constant buffers from memory at selection time: not prepared.
    if (worker_sel.regs->stage_enable.hs_en) {
        return false;
    }
    return RefreshGraphicsKey(worker_sel) && !worker_sel.worker->failed;
}

const GraphicsPipeline* PipelineCache::TryPreparedPipeline(const PreparedDraw& prepared) {
    if (prepared.state.load(std::memory_order_acquire) != PreparedDraw::Ready ||
        prepared.reg_checksum != liverpool->gfx_reg_checksum) {
        return nullptr;
    }
    // Same registers; the stage programs and their flattened user data (which also covers
    // everything read from guest memory for the specialization) must match as well. This is
    // the per-stage work GetProgram does on the regular path.
    const auto& regs = liverpool->regs;
    for (u32 i = 0; i < prepared.num_stages; ++i) {
        const auto& stage = prepared.stages[i];
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(stage.hw_stage));
        // bbport: not a whole program now: the regular path decides (LooksLikeProgram).
        if (!pgm || !pgm->Address<u32*>() || !AmdGpu::DirectBinaryInfo(pgm->Address<u32*>())) {
            return nullptr;
        }
        const auto params = AmdGpu::GetParams(*pgm);
        if (params.hash != stage.hash) {
            return nullptr;
        }
        auto& info = const_cast<Program*>(stage.program)->info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        if (info.pgm_base != stage.pgm_base || info.flattened_ud_buf.size() != stage.flat_size ||
            std::memcmp(info.flattened_ud_buf.data(), stage.flat,
                        stage.flat_size * sizeof(u32)) != 0) {
            return nullptr;
        }
    }
    const auto it = graphics_pipelines.find(prepared.key);
    return it != graphics_pipelines.end() ? it->second.get() : nullptr;
}

namespace {
/// bbport BB_ASYNC_PIPELINES: per render target (its address), how many frames in a row draws
/// went to it. Only the GPU thread (pipeline selection) touches it.
struct TargetStreak {
    u32 last_frame = ~0u;
    u32 frames = 0;
};
std::unordered_map<u64, TargetStreak> target_streaks;

/// The draw's render target: its first color buffer written, else its depth buffer, else 0.
u64 DrawTarget(const AmdGpu::Regs& regs) {
    if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable) {
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) {
                return regs.color_buffers[cb].Address();
            }
        }
    }
    return regs.depth_buffer.DepthValid() ? regs.depth_buffer.DepthAddress() : 0;
}

/// Counts the frames in a row a target is drawn to (once per frame and target).
void NoteDrawTarget(const AmdGpu::Regs& regs) {
    static u64 last_target = 0;
    static u32 last_frame = ~0u;
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 target = DrawTarget(regs);
    if (target == 0 || (target == last_target && frame == last_frame)) {
        return;
    }
    last_target = target;
    last_frame = frame;
    auto& streak = target_streaks[target];
    if (streak.last_frame != frame) {
        streak.frames = streak.last_frame + 1 == frame ? streak.frames + 1 : 1;
        streak.last_frame = frame;
    }
}
} // namespace

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params,
                                                           const PreparedDraw* prepared,
                                                           bool indirect, u64 gx_record) {
    if (!gx_record || !(BbEngine::GxRecords::PipelinesUsed() || BbEngine::GxRecords::PipelinesCompared())) [[likely]] {
        return SelectGraphicsPipeline(params, prepared, indirect);
    }
    // bbport (Lantern Engine GX records, BB_GX_DRAWS): a record seen before gives its pipeline at once, without the
    // registers' key and the shaders' specialization; a new one goes the registers' way and is remembered.
    // BB_GX_DRAWS=2 always goes the registers' way and counts a record that would have chosen another pipeline.
    gx_pipelines.ClearUnfilled();
    if (BbEngine::GxRecords::PipelinesUsed()) {
        if (const auto* pipeline = gx_pipelines.Route(liverpool->regs, gx_record,
                                                      BbEngine::GxRecords::BindingsUsed())) {
            used_prepared = nullptr;
            NoteDrawTarget(liverpool->regs);
            return SkipUncompiled(pipeline, indirect) ? nullptr : pipeline;
        }
    }
    const GraphicsPipeline* pipeline = SelectGraphicsPipeline(params, prepared, indirect);
    gx_pipelines.Note(liverpool->regs, gx_record, pipeline, BbEngine::GxRecords::PipelinesCompared());
    return pipeline;
}

const GraphicsPipeline* PipelineCache::SelectGraphicsPipeline(const DrawIndirectParams params,
                                                              const PreparedDraw* prepared,
                                                              bool indirect) {
    used_prepared = nullptr;
    NoteDrawTarget(liverpool->regs);
    if (prepared) {
        if (const auto* pipeline = TryPreparedPipeline(*prepared)) {
            used_prepared = prepared;
            return SkipUncompiled(pipeline, indirect) ? nullptr : pipeline;
        }
    }
    sel.draw_indirect_params = params;
    if (!RefreshGraphicsKey(sel)) {
        return nullptr;
    }
    // bbport (Lantern S1-F02, BB_ASYNC_PIPELINES): a new pipeline is created on a compile thread
    // (GraphicsPipeline's constructor hands the driver's part over); the draw binds it on a
    // recording thread once it is there, or is left out for a while (SkipUncompiled).
    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
        CompileTimer timer;

        GraphicsPipeline::SerializationSupport sdata{};
        std::scoped_lock cache_lock{native_cache_mutex};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
            sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, false);

        RegisterPipelineData(sel.graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;
        NoteDriverCachePipeline();

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (sel.infos[stage]) {
                    auto& m = sel.modules[stage];
                    module_related_pipelines[m].emplace_back(sel.graphics_key);
                }
            }
        }
        sel.fetch_shader.reset();
    }
    const GraphicsPipeline* pipeline = it->second.get();
    return SkipUncompiled(pipeline, indirect) ? nullptr : pipeline;
}

bool PipelineCache::SkipUncompiled(const GraphicsPipeline* pipeline, bool indirect) {
    if (pipeline->IsReady() || !AsyncSkippable(sel, indirect)) {
        return false;
    }
    // bbport (Lantern S1-F02): for a bounded time only (BB_SKIP_UNCOMPILED_MS): past it the draw
    // binds the pipeline on a recording thread, which waits for it (or compiles it itself), so a
    // compile that does not end shows as a stall, not as geometry missing for good.
    const bool first = pipeline->first_skip_ns == 0;
    const u64 now = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    if (!WithinSkipBudget(pipeline->first_skip_ns, now, SkipUncompiledBudgetNs())) {
        return false;
    }
    pipeline_compile_stats.skipped_draws.fetch_add(1, std::memory_order_relaxed);
    if (first) {
        pipeline_compile_stats.skipped_pipelines.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

bool PipelineCache::AsyncSkippable(const PipelineSelection& selection, bool indirect) {
    // Only a pass drawn every frame may go without a draw for a frame or two (its render target
    // drawn to in each of the last frames, below). A one-time render compiles at once, as during
    // loading screens (a frame of fewer than 300 draws before this one). The pipeline must not
    // depend on the draw's vertex buffers (VK_EXT_vertex_input_dynamic_state). A size rule (the
    // scene's, the output's) missed most passes: many set a 16384 scissor.
    if (!AsyncPipelinesEnabled() || !instance.IsVertexInputDynamicState() || !selection.regs) {
        return false;
    }
    static u32 frame_seen = ~0u;
    static u64 draws_at_start = 0, last_frame_draws = 0;
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 draws = BbStats::draws.load(std::memory_order_relaxed);
    if (frame != frame_seen) {
        last_frame_draws = draws - draws_at_start;
        draws_at_start = draws;
        frame_seen = frame;
        static u32 printed = 0;
        const u32 second = BbStats::coarse_second.load(std::memory_order_relaxed);
        auto& stats = pipeline_compile_stats;
        if (stats.background.load(std::memory_order_relaxed) != 0 && second - printed >= 5) {
            printed = second;
            const u64 waits = stats.waits.exchange(0, std::memory_order_relaxed);
            const u64 wait_ns = stats.wait_ns.exchange(0, std::memory_order_relaxed);
            std::printf("GPU: %llu pipelines compiled in the background (%llu by the thread that "
                        "needed them); %llu draws (of %llu pipelines) went without theirs meanwhile, %llu bound "
                        "it on a recording thread; %llu waits (%.1f ms, longest %.1f ms)\n",
                        (unsigned long long)stats.background.exchange(0, std::memory_order_relaxed),
                        (unsigned long long)stats.taken.exchange(0, std::memory_order_relaxed),
                        (unsigned long long)stats.skipped_draws.exchange(0, std::memory_order_relaxed),
                        (unsigned long long)stats.skipped_pipelines.exchange(0, std::memory_order_relaxed),
                        (unsigned long long)stats.late_binds.exchange(0, std::memory_order_relaxed),
                        (unsigned long long)waits, double(wait_ns) / 1e6,
                        double(stats.longest_wait_ns.exchange(0, std::memory_order_relaxed)) / 1e6);
        }
    }
    if (last_frame_draws < 300) {
        return false;
    }
    // A full-screen pass (one triangle or quad: lighting, fog, post-processing) waits for its
    // pipeline: going without one for a frame left whole frames grey. So does an indirect draw
    // (its size unknown here). What may go without is geometry, which shows a frame later.
    constexpr u32 FullScreenIndices = 12;
    if (indirect || selection.regs->num_indices <= FullScreenIndices) {
        return false;
    }
    // A pass drawn every frame: its render target drawn to in each of the last 8 frames (the
    // scene, the output, shadow maps, half-size and depth-only passes alike). A one-time render
    // (a face baked for a character, a texture made once) goes to a target new or used now and
    // then: compiled at once, as before.
    constexpr u32 PerFrameStreak = 8;
    const u64 target = DrawTarget(*selection.regs);
    const auto streak = target_streaks.find(target);
    return target != 0 && streak != target_streaks.end() && streak->second.frames >= PerFrameStreak;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);
        CompileTimer timer;

        ComputePipeline::SerializationSupport sdata{};
        std::scoped_lock cache_lock{native_cache_mutex};
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key, *sel.infos[0],
                                                       sel.modules[0], sdata, false);
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;
        NoteDriverCachePipeline();

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = sel.modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    return it->second.get();
}

bool PipelineCache::RefreshGraphicsKey(PipelineSelection& sel) {
    std::memset(&sel.graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // Only potentially animated G-buffer draws may use the extra motion attachment. The
    // ordinary stage variant is needed first to inspect the vertex shader's resources.
    bool motion_possible = false;
    {
        u32 bound = 0;
        for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
            bound += (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) ? 1 : 0;
        }
        motion_possible = object_motion_enabled && bound >= 5 &&
                          !regs.color_buffers[Shader::MotionVectors::Output] &&
                          regs.depth_buffer.DepthValid() &&
                          regs.depth_buffer.NumSamples() == 1 && !regs.IsClipDisabled() &&
                          regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs;
    }
    sel.motion = false;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages(sel)) {
        return false;
    }
    if (motion_possible) {
        const auto* vs = sel.infos[static_cast<u32>(Shader::SwStage::Vertex)];
        if (vs) {
            // Shaders with a bone palette (motion_history.h). Small skeletons (weapons,
            // props) also include static world pieces: the rasterizer gives those
            // history only while their constants change.
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                if (buffer.Valid() && buffer.GetStride() == 16 &&
                    Motion::ClassifyBuffer(buffer.GetSize()) != Motion::BufferRole::Other) {
                    sel.motion = true;
                    break;
                }
            }
        }
        // BB_MOTION_SELECT_LOG=1: each G-buffer vertex shader once, with its buffer sizes
        // and the selection, to find animated models that the size rule leaves out.
        static const bool select_log = [] {
            const char* value = std::getenv("BB_MOTION_SELECT_LOG");
            return value && value[0] == '1';
        }();
        if (select_log && vs) {
            std::string sizes;
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                sizes += fmt::format(" {}/{}", buffer.GetSize(), buffer.GetStride());
            }
            static std::mutex log_mutex;
            static std::unordered_set<u64> logged;
            std::scoped_lock lock{log_mutex};
            if (logged.insert(vs->pgm_hash ^ std::hash<std::string>{}(sizes)).second) {
                std::printf("Motion select: vs %016llx %s, buffers (size/stride):%s\n",
                            static_cast<unsigned long long>(vs->pgm_hash),
                            sel.motion ? "ON " : "off", sizes.c_str());
            }
        }
        // Keep the old broad path available for visual A/B tests.
        static const bool all_motion = [] {
            const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        if (all_motion) {
            sel.motion = true;
        }
        if (sel.motion && !RefreshGraphicsStages(sel)) {
            return false;
        }
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    if (sel.motion) {
        constexpr u32 mv = Shader::MotionVectors::Output;
        key.motion_vectors = 1;
        key.mrt_mask |= 1u << mv;
        key.num_color_attachments = mv + 1;
        auto& color_buffer = key.color_buffers[mv];
        color_buffer.data_format = AmdGpu::DataFormat::Format32_32_32_32;
        color_buffer.num_format = AmdGpu::NumberFormat::Float;
        color_buffer.swizzle = AmdGpu::IdentityMapping;
        key.write_masks[mv] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        key.color_samples[mv] = 1;
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages(PipelineSelection& sel) {
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;
    sel.fetch_shader = std::nullopt;

    Shader::Backend::Bindings binding{};
    bool not_a_program = false; // bbport: a stage's program is not one (yet): the draw is skipped
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        // bbport: a whole program (and, for a geometry stage, the copy shader its runtime info
        // reads); new ones decode whole. A worker leaves such a draw to the GPU command thread.
        const auto not_one = [&] {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            not_a_program = true;
            if (sel.worker) {
                sel.worker->failed = true;
            }
            return false;
        };
        if (!LooksLikeProgram(pgm->Address<u32*>(), stage_in, !sel.worker) ||
            (stage_in == HwStage::Geometry &&
             (!regs.vs_program.Address<u32*>() ||
              !LooksLikeProgram(regs.vs_program.Address<u32*>(), HwStage::Vertex, !sel.worker)))) {
            return not_one();
        }
        const auto params = AmdGpu::GetParams(*pgm);
        if (!sel.worker && program_cache.find(params.hash) == program_cache.end() &&
            !ProgramDecodes(params, stage_in)) {
            return not_one();
        }
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader_;
        std::tie(sel.infos[stage_out_idx], sel.modules[stage_out_idx], fetch_shader_,
                 key.stage_hashes[stage_out_idx]) =
            GetProgram(sel, stage_in, stage_out, params, binding);
        if (!sel.infos[stage_out_idx]) {
            return not_one(); // its fetch shader is not one (GetProgram)
        }
        if (fetch_shader_) {
            sel.fetch_shader = fetch_shader_;
        }
        return true;
    };

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);

    const auto* fs_info = sel.infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }

    if (not_a_program) {
        return false;
    }
    const auto* vs_info = sel.infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && sel.fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : sel.fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    // bbport: as for the graphics stages (LooksLikeProgram, ProgramDecodes): skipped otherwise.
    if (!cs_pgm.Address<u32*>() || !LooksLikeProgram(cs_pgm.Address<u32*>(), HwStage::Compute, true)) {
        return false;
    }
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    if (program_cache.find(cs_params.hash) == program_cache.end() &&
        !ProgramDecodes(cs_params, HwStage::Compute)) {
        return false;
    }
    std::tie(sel.infos[0], sel.modules[0], sel.fetch_shader, compute_key.value) =
        GetProgram(sel, HwStage::Compute, SwStage::Compute, cs_params, binding);
    return sel.infos[0] != nullptr;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");
    CompileTimer timer;

    // bbport (Lantern S2-F14): BB_SHADER_STATES=1 keeps the compile inputs beside the cached
    // permutation; the runtime info as it was before the compile (which may change it).
    // bbport (Lantern S2-F17): the lifter needs it as well.
    const auto lifter_mode = Lifter::GetMode();
    std::optional<Shader::RuntimeInfo> runtime_before;
    if (Shader::Native::StatesEnabled() || lifter_mode != Lifter::Mode::Off) {
        runtime_before = runtime_info;
    }
    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    if (runtime_before && Shader::Native::StatesEnabled()) {
        Shader::Native::StoreState(info, *runtime_before, code, perm_idx);
    }
    const auto binding_before = binding; // lifter, and bbport (Lantern S1-F90): EffectShaders::Replacement
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    if (lifter_mode != Lifter::Mode::Off) {
        // BB_LIFTER=1 replaces spv with the lifter's module; 2 (compare) only checks it.
        if (const auto lifted = LiftShader(info, *runtime_before, profile, binding_before, code,
                                           lifter_mode, spv)) {
            DumpShader(*lifted, info.pgm_hash, info.hw_stage, perm_idx, "lifted.spv");
        }
    }
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    // bbport (Lantern S1-F90): an optional effect's host shader; the cache keeps `spv`.
    const auto effect_shader =
        is_patched ? std::span<const u32>{} : EffectShaders::Replacement(info, profile, binding_before);
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice());
    } else if (!effect_shader.empty()) {
        module = CompileSPV(effect_shader, instance.GetDevice());
    } else {
        module = CompileSPV(spv, instance.GetDevice());
    }

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::RegisterModuleSpirv(module,
                                is_patched              ? std::span<const u32>{*patch}
                                : !effect_shader.empty() ? effect_shader
                                                         : std::span<const u32>{spv},
                                name);
    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);

    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    return module;
}

PipelineCache::Result PipelineCache::GetProgram(PipelineSelection& sel, HwStage hw_stage,
                                                SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    auto runtime_info = BuildRuntimeInfo(sel, hw_stage, sw_stage);
    if (sel.worker) {
        // bbport: draw-preparation worker: look up only, with the worker's own Info copy.
        auto& worker = *sel.worker;
        std::shared_lock lk{programs_mutex};
        const auto found_program = program_cache.find(params.hash);
        if (found_program == program_cache.end() || !found_program->second->info_template) {
            worker.failed = true;
            return {};
        }
        const Program* program = found_program->second.get();
        auto [it_info, new_info] = worker.infos.try_emplace(program, *program->info_template);
        auto& info = it_info->second;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        // The walk of resource tables and the fetch shader parse read guest memory through
        // pointers in the registers; ahead of the GPU thread that memory may already be
        // reused. A fault returns here (runtime_fault_recover) and the draw is left to the GPU
        // thread. A jump out of the specialization leaks its partial allocations (rare).
        // bbport (S1-F29): the worker's own recovery point for the whole draw
        // (DrawPreparation::WorkerLoop) comes back after this one: jumping there would leave
        // programs_mutex locked.
        sigjmp_buf* const outer_recover = runtime_fault_recover;
        sigjmp_buf recover;
        if (sigsetjmp(recover, 0)) {
            runtime_fault_recover = outer_recover;
            worker.failed = true;
            return {};
        }
        runtime_fault_recover = &recover;
        info.RefreshFlatBuf();
        // bbport: a fetch shader that does not decode: the GPU command thread reads back what
        // the GPU wrote there, or skips the draw.
        if (info.has_fetch_shader &&
            !Shader::Gcn::FetchShaderDecodes(
                Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base))) {
            runtime_fault_recover = outer_recover;
            worker.failed = true;
            return {};
        }
        auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
        runtime_fault_recover = outer_recover;
        const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
        if (it == program->modules.end()) {
            worker.failed = true;
            return {};
        }
        info.AddBindings(binding);
        const size_t perm_idx = std::distance(program->modules.begin(), it);
        worker.stages.push_back(
            {program, params.hash, hw_stage, info.pgm_base, &info.flattened_ud_buf});
        return std::make_tuple(&info, it->module, it->spec.fetch_shader_data,
                               HashCombine(params.hash, perm_idx));
    }

    auto it_pgm = program_cache.find(params.hash); // this thread is the only writer
    if (it_pgm == program_cache.end()) {
        auto new_program = std::make_unique<Program>(hw_stage, sw_stage, params);
        auto start = binding;
        const auto module =
            CompileModule(new_program->info, runtime_info, params.code, 0, binding);
        auto spec = Shader::StageSpecialization(new_program->info, runtime_info, profile, start);
        const auto perm_hash = HashCombine(params.hash, 0);

        RegisterShaderMeta(new_program->info, spec.fetch_shader_data, spec, perm_hash, 0);
        new_program->AddPermut(module, std::move(spec));
        new_program->info_template = std::make_unique<Shader::Info>(new_program->info);
        Program* program = new_program.get();
        {
            std::unique_lock lk{programs_mutex};
            program_cache.emplace(params.hash, std::move(new_program));
        }
        return std::make_tuple(&program->info, module, program->modules[0].spec.fetch_shader_data,
                               perm_hash);
    }

    auto& program = it_pgm.value();
    if (!program->info_template) {
        // Programs loaded by the pipeline cache warm-up get their template on first use.
        std::unique_lock lk{programs_mutex};
        program->info_template = std::make_unique<Shader::Info>(program->info);
    }
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    info.RefreshFlatBuf();
    // bbport: the fetch shader it calls (through a pointer in its user data) decodes up to its
    // s_setpc_b64, or the draw is skipped (memory the game is still filling, or reused: the parse
    // asserted, or indexed past its table). Read back once first (LooksLikeProgram).
    if (info.has_fetch_shader) {
        const u32* fetch = Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base);
        if (!Shader::Gcn::FetchShaderDecodes(fetch)) {
            if (!fetch || !SyncProgramMemory(reinterpret_cast<VAddr>(fetch), 4096) ||
                !Shader::Gcn::FetchShaderDecodes(fetch)) {
                static std::atomic<u32> reported{0};
                if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan,
                                "program {:#x}: its fetch shader at {} does not decode: draw "
                                "skipped",
                                params.hash, fmt::ptr(fetch));
                }
                return {};
            }
        }
    }
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    // bbport: consecutive draws of a program almost always use the same permutation.
    auto it = program->last_used < program->modules.size() &&
                      program->modules[program->last_used].spec == spec
                  ? program->modules.begin() + program->last_used
                  : std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (it != program->modules.end()) {
        program->last_used = std::distance(program->modules.begin(), it);
    }
    if (it == program->modules.end()) {
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        module = CompileModule(new_info, runtime_info, params.code, perm_idx, binding);

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        std::unique_lock lk{programs_mutex};
        program->AddPermut(module, std::move(spec));
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    return std::make_tuple(&program->info, module,
                           program->modules[perm_idx].spec.fetch_shader_data, perm_hash);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    std::optional<vk::ShaderModule> new_module{};
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        gx_pipelines.Clear(); // bbport (BB_GX_DRAWS): pipelines are erased below
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan
