// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <boost/container/small_vector.hpp>

namespace Shader {
struct Info;
struct PushData;
} // namespace Shader

namespace Vulkan {

static constexpr auto AllGraphicsStageBits =
    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eTessellationControl |
    vk::ShaderStageFlagBits::eTessellationEvaluation | vk::ShaderStageFlagBits::eGeometry |
    vk::ShaderStageFlagBits::eFragment;

class Instance;
class Scheduler;
class DescriptorHeap;

/// bbport (Lantern S1-F02, docs/pipeline_compiles.md): pipelines first created during play are
/// created on compile threads (BB_ASYNC_PIPELINES=0: where they are selected, as before).
bool AsyncPipelinesEnabled();
/// Runs `job`, which creates `owner`, on a compile thread, first in, first out.
void SubmitPipelineJob(const void* owner, std::function<void()> job);
/// `owner`'s job when no compile thread has started it yet (the caller runs it), else empty
/// (BB_PIPELINE_TAKE=0: always empty).
std::function<void()> TakePipelineJob(const void* owner);
/// The number of compile threads (BB_PIPELINE_THREADS).
u32 PipelineCompileThreads();
/// bbport: pipelines handed to compile threads and not created yet (the driver cache is not
/// saved during play while any are: S1-F01).
std::uint64_t PipelineJobsUnfinished();

/// bbport (Lantern S1-F02): what a draw does with a pipeline still compiling. A draw the
/// pipeline cache may leave out (PipelineCache::AsyncSkippable) is left out for at most this long
/// (BB_SKIP_UNCOMPILED_MS, default 1000; BB_SKIP_UNCOMPILED=0: never, 0 returned).
u64 SkipUncompiledBudgetNs();
/// Other draws and dispatches bind it on the recording threads, which wait for it there
/// (BB_LATE_PIPELINE_BIND=0: the thread recording the draw waits, as before).
bool LatePipelineBindEnabled();

/// bbport (Lantern S1-F03): the start's cached pipelines are created on several threads
/// (PipelineCache::WarmUp, BB_WARMUP_THREADS). While this is set on the thread that rebuilds
/// them, a pipeline that would be created at once hands its creation over instead (its handle
/// waits as for a compile thread's); a job returns false when the driver refuses the pipeline (a
/// damaged cache entry).
struct WarmupJobs {
    std::vector<std::function<bool()>> jobs;
};
inline thread_local WarmupJobs* warmup_jobs = nullptr;

class Pipeline {
public:
    Pipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
             const Shader::Profile& profile, vk::PipelineCache pipeline_cache,
             bool is_compute = false);
    virtual ~Pipeline();

    /// bbport: a pipeline may still be created on another thread (WarmupJobs, compile threads):
    /// the first caller that needs the handle waits for it.
    vk::Pipeline Handle() const noexcept {
        if (!ready.load(std::memory_order_acquire)) [[unlikely]] {
            WaitReady();
        }
        return *pipeline;
    }

    /// bbport: false while the pipeline is still being created on another thread.
    [[nodiscard]] bool IsReady() const noexcept {
        return ready.load(std::memory_order_acquire);
    }

    /// bbport: the handle once the pipeline is created, else null without waiting (the caller
    /// leaves the draw out or binds the pipeline on a recording thread).
    [[nodiscard]] vk::Pipeline HandleIfReady() const noexcept {
        return ready.load(std::memory_order_acquire) ? *pipeline : vk::Pipeline{};
    }

    /// bbport (Lantern S1-F02): the handle for the draw or dispatch being recorded to bind. For a
    /// pipeline still compiling, records its bind as a command of its own, which a recording
    /// thread runs once the pipeline is there (it waits for it, or compiles it when still queued),
    /// and returns null: the command then binds nothing. Recording on this thread (or
    /// BB_LATE_PIPELINE_BIND=0): waits here and returns the handle.
    [[nodiscard]] vk::Pipeline BindWhenCompiled(vk::PipelineBindPoint bind_point) const;

    /// bbport: when a draw of this pipeline was first left out while it compiled (0: never).
    /// Only the GPU command thread uses it (PipelineCache::GetGraphicsPipeline).
    mutable u64 first_skip_ns = 0;

    vk::PipelineLayout GetLayout() const noexcept {
        return *pipeline_layout;
    }

    auto GetStages() const {
        static_assert(static_cast<u32>(Shader::SwStage::Compute) == Shader::MaxStageTypes - 1);
        if (is_compute) {
            return std::span{stages.cend() - 1, stages.cend()};
        } else {
            return std::span{stages.cbegin(), stages.cend() - 1};
        }
    }

    const Shader::Info& GetStage(Shader::SwStage stage) const noexcept {
        return *stages[u32(stage)];
    }

    bool IsCompute() const {
        return is_compute;
    }

    using DescriptorWrites = std::vector<vk::WriteDescriptorSet>;
    /// `image_infos` and `buffer_infos`: the arrays the writes point into, if known (their
    /// descriptors are then copied for the recording thread in one piece each).
    void BindResources(DescriptorWrites& set_writes, const Shader::PushData& push_data,
                       std::span<const vk::DescriptorImageInfo> image_infos = {},
                       std::span<const vk::DescriptorBufferInfo> buffer_infos = {}) const;

protected:
    [[nodiscard]] std::string GetDebugString() const;
    /// bbport: blocks until another thread has stored `pipeline` (Handle, destructors); runs
    /// the job itself when no compile thread has started it (TakePipelineJob).
    void WaitReady() const noexcept;
    /// bbport: the creating thread stores `pipeline`, then sets this (release) and wakes waiters.
    void MarkReady() noexcept;

    /// bbport: cleared by a pipeline whose creation went to another thread.
    std::atomic<bool> ready{true};
    const Instance& instance;
    Scheduler& scheduler;
    DescriptorHeap& desc_heap;
    const Shader::Profile& profile;
    vk::UniquePipeline pipeline;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniqueDescriptorSetLayout desc_layout;
    std::array<const Shader::Info*, Shader::MaxStageTypes> stages{};
    bool uses_push_descriptors{};
    bool is_compute;
};

} // namespace Vulkan
