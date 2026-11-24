// SPDX-License-Identifier: GPL-2.0-or-later
// bbport diagnostic (BB_DIAG_VKSYNC, off by default): checks Vulkan's external synchronisation of
// command pools on the driver entry points the recording threads use, and of push descriptors.
//   BB_DIAG_VKSYNC=1  report (game log, first 40) two threads inside the driver at once with
//                     command buffers of the same VkCommandPool (a spec violation), and two
//                     threads inside vkCmdPushDescriptorSetKHR at once (legal with two pools)
//   BB_DIAG_VKSYNC=2  as 1, and vkCmdPushDescriptorSetKHR calls are serialised process-wide
// The wrappers replace the dispatcher's pointers once, after the device is created.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <pthread.h>
#include <unistd.h>
#include <unordered_map>

#include "video_core/renderer_vulkan/vk_common.h"

namespace BbVkSyncDiag {
namespace {
int mode = 0;
std::mutex map_mutex;
std::unordered_map<VkCommandBuffer, VkCommandPool> pool_of;
struct PoolUse {
    int depth = 0;
    pid_t tid = 0;
    char name[16]{};
};
std::unordered_map<VkCommandPool, PoolUse> uses;
std::atomic<int> reports{0};
std::atomic<int> push_inside{0};
std::atomic<pid_t> push_tid{0};
std::mutex push_mutex;

PFN_vkAllocateCommandBuffers real_allocate;
PFN_vkFreeCommandBuffers real_free;
PFN_vkBeginCommandBuffer real_begin;
PFN_vkEndCommandBuffer real_end;
PFN_vkResetCommandPool real_reset_pool;
PFN_vkCmdPushDescriptorSetKHR real_push;
PFN_vkCmdBindPipeline real_bind_pipeline;
PFN_vkCmdDispatch real_dispatch;
PFN_vkCmdDraw real_draw;
PFN_vkCmdDrawIndexed real_draw_indexed;

void Report(const char* what, const char* other, pid_t other_tid, const void* object) {
    if (reports.fetch_add(1, std::memory_order_relaxed) >= 40) {
        return;
    }
    char self[16] = "?";
    pthread_getname_np(pthread_self(), self, sizeof(self));
    std::printf("VkSyncDiag: %s: %p used by %s (tid %d) while %s (tid %d) is inside\n", what,
                object, self, int(gettid()), other, int(other_tid));
    std::fflush(stdout);
}

/// Marks the pool of `cmdbuf` (or `pool`) used by this thread for the scope.
struct PoolScope {
    VkCommandPool pool = VK_NULL_HANDLE;
    PoolScope(VkCommandBuffer cmdbuf, VkCommandPool direct, const char* what) {
        std::scoped_lock lk{map_mutex};
        if (direct) {
            pool = direct;
        } else {
            const auto it = pool_of.find(cmdbuf);
            if (it == pool_of.end()) {
                return;
            }
            pool = it->second;
        }
        PoolUse& use = uses[pool];
        const pid_t self = gettid();
        if (use.depth > 0 && use.tid != self) {
            Report(what, use.name, use.tid, (const void*)pool);
        }
        if (use.depth++ == 0) {
            use.tid = self;
            pthread_getname_np(pthread_self(), use.name, sizeof(use.name));
        }
    }
    ~PoolScope() {
        if (!pool) {
            return;
        }
        std::scoped_lock lk{map_mutex};
        PoolUse& use = uses[pool];
        if (--use.depth == 0) {
            use.tid = 0;
        }
    }
};

VKAPI_ATTR VkResult VKAPI_CALL Allocate(VkDevice device, const VkCommandBufferAllocateInfo* info,
                                        VkCommandBuffer* out) {
    const VkResult r = real_allocate(device, info, out);
    if (r == VK_SUCCESS) {
        std::scoped_lock lk{map_mutex};
        for (uint32_t i = 0; i < info->commandBufferCount; ++i) {
            pool_of[out[i]] = info->commandPool;
        }
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL Free(VkDevice device, VkCommandPool pool, uint32_t count,
                                const VkCommandBuffer* bufs) {
    PoolScope scope{VK_NULL_HANDLE, pool, "vkFreeCommandBuffers"};
    real_free(device, pool, count, bufs);
}
VKAPI_ATTR VkResult VKAPI_CALL Begin(VkCommandBuffer cmdbuf, const VkCommandBufferBeginInfo* info) {
    PoolScope scope{cmdbuf, VK_NULL_HANDLE, "vkBeginCommandBuffer"};
    return real_begin(cmdbuf, info);
}
VKAPI_ATTR VkResult VKAPI_CALL End(VkCommandBuffer cmdbuf) {
    PoolScope scope{cmdbuf, VK_NULL_HANDLE, "vkEndCommandBuffer"};
    return real_end(cmdbuf);
}
VKAPI_ATTR VkResult VKAPI_CALL ResetPool(VkDevice device, VkCommandPool pool,
                                         VkCommandPoolResetFlags flags) {
    PoolScope scope{VK_NULL_HANDLE, pool, "vkResetCommandPool"};
    return real_reset_pool(device, pool, flags);
}
VKAPI_ATTR void VKAPI_CALL BindPipeline(VkCommandBuffer cmdbuf, VkPipelineBindPoint point,
                                        VkPipeline pipeline) {
    PoolScope scope{cmdbuf, VK_NULL_HANDLE, "vkCmdBindPipeline"};
    real_bind_pipeline(cmdbuf, point, pipeline);
}
VKAPI_ATTR void VKAPI_CALL Dispatch(VkCommandBuffer cmdbuf, uint32_t x, uint32_t y, uint32_t z) {
    PoolScope scope{cmdbuf, VK_NULL_HANDLE, "vkCmdDispatch"};
    real_dispatch(cmdbuf, x, y, z);
}
VKAPI_ATTR void VKAPI_CALL Draw(VkCommandBuffer cmdbuf, uint32_t a, uint32_t b, uint32_t c,
                                uint32_t d) {
    PoolScope scope{cmdbuf, VK_NULL_HANDLE, "vkCmdDraw"};
    real_draw(cmdbuf, a, b, c, d);
}
VKAPI_ATTR void VKAPI_CALL DrawIndexed(VkCommandBuffer cmdbuf, uint32_t a, uint32_t b, uint32_t c,
                                       int32_t d, uint32_t e) {
    PoolScope scope{cmdbuf, VK_NULL_HANDLE, "vkCmdDrawIndexed"};
    real_draw_indexed(cmdbuf, a, b, c, d, e);
}
VKAPI_ATTR void VKAPI_CALL Push(VkCommandBuffer cmdbuf, VkPipelineBindPoint point,
                                VkPipelineLayout layout, uint32_t set, uint32_t count,
                                const VkWriteDescriptorSet* writes) {
    PoolScope scope{cmdbuf, VK_NULL_HANDLE, "vkCmdPushDescriptorSetKHR"};
    std::unique_lock<std::mutex> serial;
    if (mode >= 2) {
        serial = std::unique_lock{push_mutex};
    }
    const pid_t self = gettid();
    if (push_inside.fetch_add(1, std::memory_order_acq_rel) > 0) {
        Report("vkCmdPushDescriptorSetKHR (any pool)", "another push", push_tid.load(),
               (const void*)cmdbuf);
    }
    push_tid.store(self, std::memory_order_relaxed);
    real_push(cmdbuf, point, layout, set, count, writes);
    push_inside.fetch_sub(1, std::memory_order_acq_rel);
}

template <class T>
void Swap(T& slot, T& real, T wrapper) {
    if (slot) {
        real = slot;
        slot = wrapper;
    }
}
} // namespace

void Install() {
    const char* env = std::getenv("BB_DIAG_VKSYNC");
    mode = env ? std::atoi(env) : 0;
    if (mode <= 0) {
        return;
    }
    auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    Swap(d.vkAllocateCommandBuffers, real_allocate, &Allocate);
    Swap(d.vkFreeCommandBuffers, real_free, &Free);
    Swap(d.vkBeginCommandBuffer, real_begin, &Begin);
    Swap(d.vkEndCommandBuffer, real_end, &End);
    Swap(d.vkResetCommandPool, real_reset_pool, &ResetPool);
    Swap(d.vkCmdPushDescriptorSetKHR, real_push, &Push);
    Swap(d.vkCmdBindPipeline, real_bind_pipeline, &BindPipeline);
    Swap(d.vkCmdDispatch, real_dispatch, &Dispatch);
    Swap(d.vkCmdDraw, real_draw, &Draw);
    Swap(d.vkCmdDrawIndexed, real_draw_indexed, &DrawIndexed);
    std::printf("VkSyncDiag: on (mode %d): command pool and push descriptor use checked%s\n", mode,
                mode >= 2 ? "; push descriptors serialised" : "");
}

} // namespace BbVkSyncDiag
