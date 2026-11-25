// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: push descriptors emulated with ordinary descriptor sets (BB_PUSH_DESCRIPTORS).
//
// The phone's stock Qualcomm Adreno driver (vk::DriverId::eQualcommProprietary, seen with 512.676.53)
// frees its own storage inside vkCmdPushDescriptorSetKHR and keeps writing push-descriptor records into
// it: a use-after-free that corrupts our heap and crashes at the title screen within minutes (see
// analysis/progress/memhunt.md). Turnip is not affected.
//
//   BB_PUSH_DESCRIPTORS=auto (default, or unset)  off on the stock Adreno driver, on elsewhere
//   BB_PUSH_DESCRIPTORS=0                          off: the emulation below on any driver
//   BB_PUSH_DESCRIPTORS=1                          on: the driver's push descriptors (old behaviour)
//   BB_PUSH_DESCRIPTORS=main | passes              diagnostics: off for the main pipelines only, or
//                                                  the host passes' pushes emulated only
//
// With push descriptors off:
//  - Instance::MaxPushDescriptors() is 0, so the main pipelines use their descriptor-set path
//    (Pipeline::uses_push_descriptors false -> DescriptorHeap).
//  - The ~25 host passes (tile manager, blit helper, upscalers, ...) still call
//    vkCmdPushDescriptorSetKHR. The dispatcher's entry points are replaced once, after the device is
//    created and before any layout exists:
//      vkCreateDescriptorSetLayout   drops VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR and
//                                    remembers the layout ("emulated layout")
//      vkCreatePipelineLayout        remembers which set indices use an emulated layout
//      vkCmdPushDescriptorSetKHR     for an emulated set: allocates a set from a descriptor pool owned
//                                    by the command buffer, vkUpdateDescriptorSets with the same writes,
//                                    vkCmdBindDescriptorSets at the same bind point, layout and index
//      vkBeginCommandBuffer          resets that command buffer's pools (it is not pending then)
//      vkFreeCommandBuffers, vkDestroyCommandPool   destroy them
//      vkDestroyDescriptorSetLayout  deferred while a pipeline layout still names the layout
//      vkGetDeviceProcAddr           hands out these wrappers for our device (fsr411 and FFX fetch
//                                    their entry points that way)
//    Push descriptors on a layout we did not change (made before Install, or through another table)
//    go to the driver unchanged.
// Threads: command buffers and their pools are externally synchronised by the caller (Vulkan rules),
// and each command buffer owns its descriptor pools, so a pool is only touched by the thread recording
// that command buffer. The lookup tables are behind mutexes.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/vk_common.h"

namespace BbPushDescFallback {
namespace {

// Descriptor types an emulated layout may hold (the ones push descriptors allow, without extensions).
constexpr std::array<VkDescriptorType, 9> kTypes = {
    VK_DESCRIPTOR_TYPE_SAMPLER,
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
};
using TypeCounts = std::array<uint32_t, kTypes.size()>;

int TypeIndex(VkDescriptorType type) {
    for (size_t i = 0; i < kTypes.size(); ++i) {
        if (kTypes[i] == type) {
            return int(i);
        }
    }
    return -1;
}

struct SetLayoutInfo {
    TypeCounts counts{}; // descriptors of each type in one set
    // VK_DESCRIPTOR_TYPE_SAMPLER bindings with immutable samplers: a write to them is legal in a
    // push but not in vkUpdateDescriptorSets (VUID-VkWriteDescriptorSet-descriptorType-02752).
    std::vector<uint32_t> immutable_samplers;
    uint32_t users = 0;  // pipeline layouts naming it
    bool destroy_pending = false;
};
struct PipelineLayoutInfo {
    std::vector<VkDescriptorSetLayout> sets; // VK_NULL_HANDLE where the set is not emulated
};
struct CmdState {
    VkCommandPool owner = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> pools; // sizes grow with the index
    size_t current = 0;                  // the pool allocations come from
};

VkDevice our_device = VK_NULL_HANDLE;

std::shared_mutex layout_mutex;
std::unordered_map<VkDescriptorSetLayout, SetLayoutInfo> set_layouts;
std::unordered_map<VkPipelineLayout, PipelineLayoutInfo> pipeline_layouts;

std::mutex cmd_mutex;
std::unordered_map<VkCommandBuffer, VkCommandPool> pool_of;
std::unordered_map<VkCommandBuffer, std::unique_ptr<CmdState>> states;

PFN_vkGetDeviceProcAddr real_get_proc;
PFN_vkCreateDescriptorSetLayout real_create_set_layout;
PFN_vkDestroyDescriptorSetLayout real_destroy_set_layout;
PFN_vkCreatePipelineLayout real_create_pipeline_layout;
PFN_vkDestroyPipelineLayout real_destroy_pipeline_layout;
PFN_vkCmdPushDescriptorSetKHR real_push;
PFN_vkAllocateCommandBuffers real_allocate_cmdbufs;
PFN_vkFreeCommandBuffers real_free_cmdbufs;
PFN_vkBeginCommandBuffer real_begin;
PFN_vkDestroyCommandPool real_destroy_cmd_pool;
PFN_vkCreateDescriptorPool real_create_pool;
PFN_vkDestroyDescriptorPool real_destroy_pool;
PFN_vkResetDescriptorPool real_reset_pool;
PFN_vkAllocateDescriptorSets real_allocate_sets;
PFN_vkUpdateDescriptorSets real_update_sets;
PFN_vkCmdBindDescriptorSets real_bind_sets;

void ErrorOnce(const char* what, VkResult result) {
    static std::atomic<int> reported{0};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
        std::printf("Vulkan: push descriptor emulation: %s failed (VkResult %d)\n", what,
                    int(result));
        std::fflush(stdout);
    }
}

void DestroyPools(VkDevice device, CmdState& state) {
    for (VkDescriptorPool pool : state.pools) {
        real_destroy_pool(device, pool, nullptr);
    }
    state.pools.clear();
    state.current = 0;
}

// ---- layouts ----

VKAPI_ATTR VkResult VKAPI_CALL CreateSetLayout(VkDevice device,
                                               const VkDescriptorSetLayoutCreateInfo* info,
                                               const VkAllocationCallbacks* allocator,
                                               VkDescriptorSetLayout* out) {
    if (!(info->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR) ||
        device != our_device) {
        return real_create_set_layout(device, info, allocator, out);
    }
    SetLayoutInfo layout_info;
    for (uint32_t i = 0; i < info->bindingCount; ++i) {
        const VkDescriptorSetLayoutBinding& b = info->pBindings[i];
        const int t = TypeIndex(b.descriptorType);
        if (t < 0) {
            // A type the pools below do not carry: leave this layout to the driver.
            return real_create_set_layout(device, info, allocator, out);
        }
        layout_info.counts[t] += b.descriptorCount;
        if (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER && b.pImmutableSamplers) {
            layout_info.immutable_samplers.push_back(b.binding);
        }
    }
    VkDescriptorSetLayoutCreateInfo plain = *info;
    plain.flags &= ~VkDescriptorSetLayoutCreateFlags(
        VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
    const VkResult result = real_create_set_layout(device, &plain, allocator, out);
    if (result == VK_SUCCESS) {
        std::unique_lock lk{layout_mutex};
        set_layouts[*out] = layout_info;
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroySetLayout(VkDevice device, VkDescriptorSetLayout layout,
                                            const VkAllocationCallbacks* allocator) {
    if (layout != VK_NULL_HANDLE) {
        std::unique_lock lk{layout_mutex};
        const auto it = set_layouts.find(layout);
        if (it != set_layouts.end()) {
            if (it->second.users > 0) {
                // A pipeline layout still names it, and pushes through that pipeline layout
                // allocate sets of it: destroyed with the last such pipeline layout.
                it->second.destroy_pending = true;
                return;
            }
            set_layouts.erase(it);
        }
    }
    real_destroy_set_layout(device, layout, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL CreatePipelineLayout(VkDevice device,
                                                    const VkPipelineLayoutCreateInfo* info,
                                                    const VkAllocationCallbacks* allocator,
                                                    VkPipelineLayout* out) {
    const VkResult result = real_create_pipeline_layout(device, info, allocator, out);
    if (result != VK_SUCCESS || device != our_device) {
        return result;
    }
    std::unique_lock lk{layout_mutex};
    PipelineLayoutInfo layout_info;
    bool any = false;
    for (uint32_t i = 0; i < info->setLayoutCount; ++i) {
        const VkDescriptorSetLayout set = info->pSetLayouts[i];
        const auto it = set == VK_NULL_HANDLE ? set_layouts.end() : set_layouts.find(set);
        if (it == set_layouts.end()) {
            layout_info.sets.push_back(VK_NULL_HANDLE);
            continue;
        }
        ++it->second.users;
        layout_info.sets.push_back(set);
        any = true;
    }
    if (any) {
        pipeline_layouts[*out] = std::move(layout_info);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyPipelineLayout(VkDevice device, VkPipelineLayout layout,
                                                 const VkAllocationCallbacks* allocator) {
    std::vector<VkDescriptorSetLayout> to_destroy;
    if (layout != VK_NULL_HANDLE) {
        std::unique_lock lk{layout_mutex};
        const auto it = pipeline_layouts.find(layout);
        if (it != pipeline_layouts.end()) {
            for (VkDescriptorSetLayout set : it->second.sets) {
                if (set == VK_NULL_HANDLE) {
                    continue;
                }
                const auto s = set_layouts.find(set);
                if (s != set_layouts.end() && --s->second.users == 0 &&
                    s->second.destroy_pending) {
                    set_layouts.erase(s);
                    to_destroy.push_back(set);
                }
            }
            pipeline_layouts.erase(it);
        }
    }
    real_destroy_pipeline_layout(device, layout, allocator);
    for (VkDescriptorSetLayout set : to_destroy) {
        real_destroy_set_layout(device, set, nullptr);
    }
}

// ---- command buffers ----

VKAPI_ATTR VkResult VKAPI_CALL AllocateCmdbufs(VkDevice device,
                                               const VkCommandBufferAllocateInfo* info,
                                               VkCommandBuffer* out) {
    const VkResult result = real_allocate_cmdbufs(device, info, out);
    if (result == VK_SUCCESS && device == our_device) {
        std::scoped_lock lk{cmd_mutex};
        for (uint32_t i = 0; i < info->commandBufferCount; ++i) {
            pool_of[out[i]] = info->commandPool;
            // A handle the driver reuses must not inherit an old state.
            states.erase(out[i]);
        }
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL FreeCmdbufs(VkDevice device, VkCommandPool pool, uint32_t count,
                                       const VkCommandBuffer* cmdbufs) {
    if (device == our_device) {
        std::vector<std::unique_ptr<CmdState>> dead;
        {
            std::scoped_lock lk{cmd_mutex};
            for (uint32_t i = 0; i < count; ++i) {
                if (cmdbufs[i] == VK_NULL_HANDLE) {
                    continue;
                }
                pool_of.erase(cmdbufs[i]);
                const auto it = states.find(cmdbufs[i]);
                if (it != states.end()) {
                    dead.push_back(std::move(it->second));
                    states.erase(it);
                }
            }
        }
        for (auto& state : dead) {
            DestroyPools(device, *state);
        }
    }
    real_free_cmdbufs(device, pool, count, cmdbufs);
}

VKAPI_ATTR void VKAPI_CALL DestroyCmdPool(VkDevice device, VkCommandPool pool,
                                          const VkAllocationCallbacks* allocator) {
    if (device == our_device && pool != VK_NULL_HANDLE) {
        std::vector<std::unique_ptr<CmdState>> dead;
        {
            std::scoped_lock lk{cmd_mutex};
            for (auto it = pool_of.begin(); it != pool_of.end();) {
                if (it->second != pool) {
                    ++it;
                    continue;
                }
                const auto s = states.find(it->first);
                if (s != states.end()) {
                    dead.push_back(std::move(s->second));
                    states.erase(s);
                }
                it = pool_of.erase(it);
            }
        }
        for (auto& state : dead) {
            DestroyPools(device, *state);
        }
    }
    real_destroy_cmd_pool(device, pool, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL BeginCmdbuf(VkCommandBuffer cmdbuf,
                                           const VkCommandBufferBeginInfo* info) {
    CmdState* state = nullptr;
    {
        std::scoped_lock lk{cmd_mutex};
        const auto it = states.find(cmdbuf);
        if (it != states.end()) {
            state = it->second.get();
        }
    }
    // The command buffer is not pending (a rule of vkBeginCommandBuffer), so neither are the sets
    // of its last recording.
    if (state) {
        for (VkDescriptorPool pool : state->pools) {
            real_reset_pool(our_device, pool, 0);
        }
        state->current = 0;
    }
    return real_begin(cmdbuf, info);
}

// ---- push descriptors ----

VkDescriptorPool NewPool(size_t index, const TypeCounts& need) {
    // 64, 128, 256, then 512 sets per pool; an average of 4 descriptors of each used type per set,
    // and at least what this set needs.
    const uint32_t sets = 64u << std::min<size_t>(index, 3);
    std::array<VkDescriptorPoolSize, kTypes.size()> sizes{};
    for (size_t i = 0; i < kTypes.size(); ++i) {
        sizes[i] = {kTypes[i], std::max(sets * 4, need[i])};
    }
    VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    ci.maxSets = sets;
    ci.poolSizeCount = uint32_t(sizes.size());
    ci.pPoolSizes = sizes.data();
    VkDescriptorPool pool = VK_NULL_HANDLE;
    const VkResult result = real_create_pool(our_device, &ci, nullptr, &pool);
    if (result != VK_SUCCESS) {
        ErrorOnce("vkCreateDescriptorPool", result);
        return VK_NULL_HANDLE;
    }
    return pool;
}

VkDescriptorSet Allocate(CmdState& state, VkDescriptorSetLayout layout, const TypeCounts& need) {
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    constexpr size_t kMaxPools = 64; // per command buffer: 64 + 128 + 256 + 61 * 512 sets
    while (state.current < kMaxPools) {
        bool fresh = false;
        if (state.current == state.pools.size()) {
            const VkDescriptorPool pool = NewPool(state.pools.size(), need);
            if (pool == VK_NULL_HANDLE) {
                return VK_NULL_HANDLE;
            }
            state.pools.push_back(pool);
            fresh = true;
        }
        ai.descriptorPool = state.pools[state.current];
        VkDescriptorSet set = VK_NULL_HANDLE;
        const VkResult result = real_allocate_sets(our_device, &ai, &set);
        if (result == VK_SUCCESS) {
            return set;
        }
        if (fresh ||
            (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)) {
            ErrorOnce("vkAllocateDescriptorSets", result);
            return VK_NULL_HANDLE;
        }
        ++state.current; // full: the next pool, or a new, larger one
    }
    ErrorOnce("vkAllocateDescriptorSets (all pools of the command buffer full)",
              VK_ERROR_OUT_OF_POOL_MEMORY);
    return VK_NULL_HANDLE;
}

VKAPI_ATTR void VKAPI_CALL Push(VkCommandBuffer cmdbuf, VkPipelineBindPoint bind_point,
                                VkPipelineLayout layout, uint32_t set_index, uint32_t count,
                                const VkWriteDescriptorSet* writes) {
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    TypeCounts need{};
    thread_local std::vector<uint32_t> immutable;
    immutable.clear();
    {
        std::shared_lock lk{layout_mutex};
        const auto it = pipeline_layouts.find(layout);
        if (it != pipeline_layouts.end() && set_index < it->second.sets.size()) {
            set_layout = it->second.sets[set_index];
            if (set_layout != VK_NULL_HANDLE) {
                const SetLayoutInfo& info = set_layouts.at(set_layout);
                need = info.counts;
                immutable = info.immutable_samplers;
            }
        }
    }
    if (set_layout == VK_NULL_HANDLE) {
        // A real push descriptor layout: the driver's own push.
        real_push(cmdbuf, bind_point, layout, set_index, count, writes);
        return;
    }
    CmdState* state;
    {
        std::scoped_lock lk{cmd_mutex};
        auto& slot = states[cmdbuf];
        if (!slot) {
            slot = std::make_unique<CmdState>();
            const auto owner = pool_of.find(cmdbuf);
            slot->owner = owner != pool_of.end() ? owner->second : VK_NULL_HANDLE;
        }
        state = slot.get();
    }
    const VkDescriptorSet set = Allocate(*state, set_layout, need);
    if (set == VK_NULL_HANDLE) {
        return; // reported; the dispatch or draw runs with the previous set
    }
    thread_local std::vector<VkWriteDescriptorSet> copies;
    copies.clear();
    for (uint32_t i = 0; i < count; ++i) {
        const VkWriteDescriptorSet& write = writes[i];
        if (write.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER &&
            std::find(immutable.begin(), immutable.end(), write.dstBinding) != immutable.end()) {
            continue; // the layout's own sampler is already in the set
        }
        copies.push_back(write);
        copies.back().dstSet = set;
    }
    real_update_sets(our_device, uint32_t(copies.size()), copies.data(), 0, nullptr);
    real_bind_sets(cmdbuf, bind_point, layout, set_index, 1, &set, 0, nullptr);
}

// ---- entry points handed out by name ----

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
    if (device == our_device && name) {
        struct Entry {
            const char* name;
            PFN_vkVoidFunction function;
        };
        static const Entry entries[] = {
            {"vkCreateDescriptorSetLayout", PFN_vkVoidFunction(&CreateSetLayout)},
            {"vkDestroyDescriptorSetLayout", PFN_vkVoidFunction(&DestroySetLayout)},
            {"vkCreatePipelineLayout", PFN_vkVoidFunction(&CreatePipelineLayout)},
            {"vkDestroyPipelineLayout", PFN_vkVoidFunction(&DestroyPipelineLayout)},
            {"vkCmdPushDescriptorSetKHR", PFN_vkVoidFunction(&Push)},
            {"vkCmdPushDescriptorSet", PFN_vkVoidFunction(&Push)},
            {"vkAllocateCommandBuffers", PFN_vkVoidFunction(&AllocateCmdbufs)},
            {"vkFreeCommandBuffers", PFN_vkVoidFunction(&FreeCmdbufs)},
            {"vkBeginCommandBuffer", PFN_vkVoidFunction(&BeginCmdbuf)},
            {"vkDestroyCommandPool", PFN_vkVoidFunction(&DestroyCmdPool)},
        };
        for (const Entry& e : entries) {
            if (std::strcmp(e.name, name) == 0) {
                return real_get_proc(device, name) ? e.function : nullptr;
            }
        }
    }
    return real_get_proc(device, name);
}

template <class T>
bool Take(T& slot, T& real) {
    real = slot;
    return slot != nullptr;
}

} // namespace

/// Decides BB_PUSH_DESCRIPTORS and, when push descriptors are off, installs the emulation in the
/// default dispatcher. Returns true when they are off (Instance::MaxPushDescriptors() is then 0).
bool Install(VkDevice device, vk::DriverId driver) {
    const char* env = std::getenv("BB_PUSH_DESCRIPTORS");
    const std::string value = env ? env : "";
    const bool stock_adreno = driver == vk::DriverId::eQualcommProprietary;
    bool off;
    // Diagnostics (tests on a driver whose push descriptors work): "main" turns them off for the
    // main pipelines only (DescriptorHeap), "passes" emulates the host passes' pushes only.
    bool main_off, emulate;
    const char* why;
    if (value == "0") {
        off = true;
        why = "BB_PUSH_DESCRIPTORS=0";
    } else if (value == "1") {
        off = false;
        why = "BB_PUSH_DESCRIPTORS=1";
    } else if (value == "main" || value == "passes") {
        off = true;
        why = value == "main" ? "BB_PUSH_DESCRIPTORS=main (diagnostic)"
                              : "BB_PUSH_DESCRIPTORS=passes (diagnostic)";
    } else {
        off = stock_adreno;
        why = stock_adreno ? "auto: the stock Adreno driver corrupts memory with them"
                           : "auto: not the stock Adreno driver";
    }
    main_off = off && value != "passes";
    emulate = off && value != "main";
    auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    if (emulate) {
        const bool complete =
            Take(d.vkGetDeviceProcAddr, real_get_proc) &&
            Take(d.vkCreateDescriptorSetLayout, real_create_set_layout) &&
            Take(d.vkDestroyDescriptorSetLayout, real_destroy_set_layout) &&
            Take(d.vkCreatePipelineLayout, real_create_pipeline_layout) &&
            Take(d.vkDestroyPipelineLayout, real_destroy_pipeline_layout) &&
            Take(d.vkCmdPushDescriptorSetKHR, real_push) &&
            Take(d.vkAllocateCommandBuffers, real_allocate_cmdbufs) &&
            Take(d.vkFreeCommandBuffers, real_free_cmdbufs) &&
            Take(d.vkBeginCommandBuffer, real_begin) &&
            Take(d.vkDestroyCommandPool, real_destroy_cmd_pool) &&
            Take(d.vkCreateDescriptorPool, real_create_pool) &&
            Take(d.vkDestroyDescriptorPool, real_destroy_pool) &&
            Take(d.vkResetDescriptorPool, real_reset_pool) &&
            Take(d.vkAllocateDescriptorSets, real_allocate_sets) &&
            Take(d.vkUpdateDescriptorSets, real_update_sets) &&
            Take(d.vkCmdBindDescriptorSets, real_bind_sets);
        if (!complete) {
            off = main_off = emulate = false;
            why = "the driver lacks an entry point the emulation needs";
        } else {
            our_device = device;
            d.vkGetDeviceProcAddr = &GetDeviceProcAddr;
            d.vkCreateDescriptorSetLayout = &CreateSetLayout;
            d.vkDestroyDescriptorSetLayout = &DestroySetLayout;
            d.vkCreatePipelineLayout = &CreatePipelineLayout;
            d.vkDestroyPipelineLayout = &DestroyPipelineLayout;
            d.vkCmdPushDescriptorSetKHR = &Push;
            d.vkAllocateCommandBuffers = &AllocateCmdbufs;
            d.vkFreeCommandBuffers = &FreeCmdbufs;
            d.vkBeginCommandBuffer = &BeginCmdbuf;
            d.vkDestroyCommandPool = &DestroyCmdPool;
        }
    }
    std::printf("Vulkan: push descriptors %s (%s)%s%s\n", off ? "OFF" : "on", why,
                main_off ? ": main pipelines bind descriptor sets" : "",
                emulate ? (main_off ? ", host passes' pushes emulated with descriptor sets"
                                    : ": host passes' pushes emulated with descriptor sets")
                        : "");
    if (stock_adreno) {
        std::printf("WARNING: the phone's own (stock) Adreno Vulkan driver is in use. It corrupts "
                    "memory with push descriptors (%s). The bundled Turnip driver (GPU driver: "
                    "Automatic) is recommended.\n",
                    off ? "worked around: they are emulated" : "NOT worked around: expect crashes");
    }
    std::fflush(stdout);
    return main_off;
}

} // namespace BbPushDescFallback
