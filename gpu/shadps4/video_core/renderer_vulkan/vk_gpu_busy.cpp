// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: GPU busy time for the bottleneck meter (vk_gpu_busy.h).
#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>

#include "bbport_timeline.h"
#include "lantern_meter.h"
#include "video_core/renderer_vulkan/vk_gpu_busy.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan::GpuBusy {
namespace {

constexpr u32 kSlots = 512; ///< submissions in flight that can be stamped

struct Pool {
    std::mutex mutex;
    vk::Device device;
    vk::QueryPool queries;
    vk::CommandPool commands;
    std::array<vk::CommandBuffer, kSlots * 2> cmdbufs{}; ///< per slot: begin, end
    std::array<u64, kSlots> ticks{};
    u64 head = 0; ///< next slot to use
    u64 tail = 0; ///< oldest slot in flight
    const Scheduler* watched = nullptr;
    Semaphore* semaphore = nullptr;
    double period_ns = 1.0;
    u64 mask = ~u64{0};
    u64 covered_until = 0; ///< device ticks
    u64 busy_ticks = 0;
    u64 lost = 0;
    bool failed = false;
};

std::atomic<Pool*> g_pool{nullptr};

/// Reads the done submissions' spans in order (Pool::mutex held).
void CollectLocked(Pool& p) {
    u64 done = p.semaphore->KnownGpuTick();
    // The known tick is only refreshed by waits and pending-op polls. With none of those (GPU-bound
    // play, loading) it went stale for minutes: no slot was collected, all 512 filled, nothing was
    // stamped and GPU busy read 0%. Ask the semaphore when the oldest slot does not look done.
    if (p.tail < p.head && done < p.ticks[p.tail % kSlots]) {
        p.semaphore->Refresh();
        done = p.semaphore->KnownGpuTick();
    }
    while (p.tail < p.head && !p.failed) {
        const u32 slot = u32(p.tail % kSlots);
        if (done < p.ticks[slot]) {
            break;
        }
        std::array<u64, 4> words{};
        const vk::Result result = p.device.getQueryPoolResults(
            p.queries, slot * 2, 2, sizeof(words), words.data(), 2 * sizeof(u64),
            vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        if (result != vk::Result::eSuccess && result != vk::Result::eNotReady) {
            std::printf("Limit: GPU timestamps could not be read (%s); GPU busy reads ?\n",
                        vk::to_string(result).c_str());
            p.failed = true;
            Lantern::Meter::SetGpuCollect(nullptr);
            break;
        }
        if (words[1] && words[3]) {
            const u64 begin = words[0] & p.mask;
            u64 end = words[2] & p.mask;
            // BB_TIMELINE: the GPU's own span of this submission (device ns), for the offline gaps.
            BbTimeline::Note(BbTimeline::GpuSpanBegin, p.ticks[slot], u64(double(begin) * p.period_ns));
            BbTimeline::Note(BbTimeline::GpuSpanEnd, p.ticks[slot], u64(double(end) * p.period_ns));
            if (end < begin && p.mask != ~u64{0}) {
                end += p.mask + 1;
            }
            // In-order queue: spans overlap only where a submission starts before the previous
            // one has finished; count that time once.
            if (p.covered_until > end + (u64(1) << 40)) {
                p.covered_until = 0; // the counter wrapped
            }
            const u64 start = begin > p.covered_until ? begin : p.covered_until;
            if (end > start) {
                p.busy_ticks += end - start;
            }
            if (end > p.covered_until) {
                p.covered_until = end;
            }
        } else {
            ++p.lost;
        }
        ++p.tail;
    }
    Lantern::Meter::PublishGpuBusy(u64(double(p.busy_ticks) * p.period_ns));
}

void Collect() {
    if (Pool* p = g_pool.load(std::memory_order_acquire)) {
        std::scoped_lock lock{p->mutex};
        CollectLocked(*p);
    }
}

} // namespace

void Init(const Instance& instance, Scheduler& watched) {
    if (!(Lantern::Meter::On() || BbTimeline::Get().path) || g_pool.load(std::memory_order_acquire)) {
        return;
    }
    const vk::PhysicalDevice gpu = instance.GetPhysicalDevice();
    const auto families = gpu.getQueueFamilyProperties();
    const u32 family = instance.GetGraphicsQueueFamilyIndex();
    const u32 bits = family < families.size() ? families[family].timestampValidBits : 0;
    if (!bits) {
        std::printf("Limit: GPU busy not measured (the graphics queue has no timestamps)\n");
        return;
    }
    auto* p = new Pool;
    p->device = instance.GetDevice();
    auto [qresult, queries] = p->device.createQueryPool({
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = kSlots * 2,
    });
    if (qresult != vk::Result::eSuccess) {
        std::printf("Limit: GPU busy not measured (query pool: %s)\n",
                    vk::to_string(qresult).c_str());
        delete p;
        return;
    }
    p->queries = queries;
    auto [cresult, commands] = p->device.createCommandPool({.queueFamilyIndex = family});
    if (cresult != vk::Result::eSuccess) {
        std::printf("Limit: GPU busy not measured (command pool: %s)\n",
                    vk::to_string(cresult).c_str());
        p->device.destroyQueryPool(p->queries);
        delete p;
        return;
    }
    p->commands = commands;
    auto [aresult, cmdbufs] = p->device.allocateCommandBuffers({
        .commandPool = p->commands,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = kSlots * 2,
    });
    if (aresult != vk::Result::eSuccess) {
        std::printf("Limit: GPU busy not measured (command buffers: %s)\n",
                    vk::to_string(aresult).c_str());
        p->device.destroyCommandPool(p->commands);
        p->device.destroyQueryPool(p->queries);
        delete p;
        return;
    }
    // Recorded once, submitted again and again (never two submissions of a slot in flight).
    for (u32 slot = 0; slot < kSlots; ++slot) {
        const vk::CommandBuffer begin = cmdbufs[slot * 2], end = cmdbufs[slot * 2 + 1];
        (void)begin.begin(vk::CommandBufferBeginInfo{});
        begin.resetQueryPool(p->queries, slot * 2, 2);
        begin.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, p->queries, slot * 2);
        (void)begin.end();
        (void)end.begin(vk::CommandBufferBeginInfo{});
        end.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, p->queries, slot * 2 + 1);
        (void)end.end();
        p->cmdbufs[slot * 2] = begin;
        p->cmdbufs[slot * 2 + 1] = end;
    }
    p->period_ns = gpu.getProperties().limits.timestampPeriod;
    p->mask = bits >= 64 ? ~u64{0} : (u64{1} << bits) - 1;
    p->watched = &watched;
    p->semaphore = watched.GetWorkSemaphore();
    g_pool.store(p, std::memory_order_release);
    Lantern::Meter::SetGpuCollect(&Collect);
    std::printf("Limit: GPU busy measured with timestamps around each submission\n");
}

u32 Wrap(const Scheduler* owner, vk::CommandBuffer* cmdbufs, u32 count, u64 tick) {
    Pool* p = g_pool.load(std::memory_order_acquire);
    if (!p || owner != p->watched || count == 0) {
        return count;
    }
    std::scoped_lock lock{p->mutex};
    if (p->failed) {
        return count;
    }
    CollectLocked(*p);
    if (p->head - p->tail >= kSlots) {
        return count; // every slot in flight: this submission is not stamped
    }
    const u32 slot = u32(p->head % kSlots);
    ++p->head;
    p->ticks[slot] = tick;
    BbTimeline::Note(BbTimeline::QueueSubmit, tick, count);
    for (u32 i = count; i > 0; --i) {
        cmdbufs[i] = cmdbufs[i - 1];
    }
    cmdbufs[0] = p->cmdbufs[slot * 2];
    cmdbufs[count + 1] = p->cmdbufs[slot * 2 + 1];
    return count + 2;
}

} // namespace Vulkan::GpuBusy
