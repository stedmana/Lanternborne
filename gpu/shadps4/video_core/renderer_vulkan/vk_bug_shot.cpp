// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_bug_shot.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include <vk_mem_alloc.h>

#include "bbport_bug_report.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

void RecordBugScreenshot(const Instance& instance, Scheduler& scheduler, vk::Image image,
                         vk::ImageLayout layout, u32 width, u32 height, vk::Format format,
                         std::string prefix) {
    const bool bgra = format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb;
    const bool rgba = format == vk::Format::eR8G8B8A8Unorm || format == vk::Format::eR8G8B8A8Srgb;
    if ((!bgra && !rgba) || width == 0 || height == 0) {
        std::printf("Bug report: screenshot skipped (display format %s)\n", vk::to_string(format).c_str());
        BugReport::ScreenshotDone(false, {});
        return;
    }
    const VkDeviceSize size = VkDeviceSize(width) * height * 4;
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
    };
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation, &info) !=
        VK_SUCCESS) {
        std::printf("Bug report: no host memory for the screenshot\n");
        BugReport::ScreenshotDone(false, {});
        return;
    }
    scheduler.Record([image, layout, buffer, width, height](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
        const vk::BufferImageCopy region{
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {width, height, 1},
        };
        cmdbuf.copyImageToBuffer(image, layout, buffer, region);
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    });
    char tail[64];
    std::snprintf(tail, sizeof(tail), "_%ux%u_%s.raw", width, height, bgra ? "bgra" : "rgba");
    // After the GPU: the pixels copied out and the buffer freed here (the scheduler's priority thread, a few ms
    // for 1080p); the file written by a thread of its own, so no frame waits for the storage.
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info, size,
                                      file = prefix + tail] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        auto pixels = std::make_shared<std::vector<unsigned char>>(size);
        std::memcpy(pixels->data(), info.pMappedData, size);
        vmaDestroyBuffer(allocator, buffer, allocation);
        std::thread([pixels, file] {
            bool ok = false;
            const std::string temp = file + ".tmp";
            if (FILE* f = std::fopen(temp.c_str(), "wb")) {
                ok = std::fwrite(pixels->data(), 1, pixels->size(), f) == pixels->size();
                ok = std::fclose(f) == 0 && ok;
                ok = ok && std::rename(temp.c_str(), file.c_str()) == 0;
                if (!ok) std::remove(temp.c_str());
            }
            BugReport::ScreenshotDone(ok, file);
        }).detach();
    });
}

} // namespace Vulkan
