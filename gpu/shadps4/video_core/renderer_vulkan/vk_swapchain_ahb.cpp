// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: see vk_swapchain_ahb.h.
#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <poll.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <string>
#include <cstdio>
#include <cstdlib>
#include "bb_lsfg_state.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_swapchain_ahb.h"

namespace Vulkan {

namespace {

constexpr u32 SdrFormat = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
constexpr u32 Hdr10Format = AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM; // bbport (Lantern S1-F92)
constexpr u64 AhbUsage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                         AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                         AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

/// bbport (Lantern Engine S1-F92): BB_HDR=1 asks the app for HDR10 frames (off by default). Not
/// with Lossless Scaling frame generation configured for the run (its generated frames reach the
/// buffers without the post process, so they would stay SDR-encoded), and only when the system
/// can allocate 10:10:10:2 buffers for the display.
bool Hdr10Wanted() {
    const char* value = std::getenv("BB_HDR");
    if (!value || value[0] != '1') {
        return false;
    }
    if (BbLsfgState::FilePath()) {
        std::printf("HDR: off - Lossless Scaling frame generation is set up for this run and its "
                    "frames are SDR\n");
        return false;
    }
    const AHardwareBuffer_Desc desc{
        .width = 64,
        .height = 64,
        .layers = 1,
        .format = Hdr10Format,
        .usage = AhbUsage,
    };
    if (!AHardwareBuffer_isSupported(&desc)) {
        std::printf("HDR: off - this device has no 10:10:10:2 display buffers\n");
        return false;
    }
    return true;
}

/// BB_PRESENT_BUFFERS: the number of buffers (3 by default: one shown, one pending, one rendered).
/// With Lossless Scaling frame generation (multiplier 2-4) a cycle holds one buffer per frame it shows
/// (the multiplier) while the app still has the last ones: multiplier + 3.
u32 BufferCount(u32 lsfg_multiplier) {
    if (const char* value = std::getenv("BB_PRESENT_BUFFERS")) {
        const long count = std::strtol(value, nullptr, 10);
        if (count >= 2 && count <= static_cast<long>(8)) {
            return static_cast<u32>(count);
        }
    }
    if (lsfg_multiplier >= 2 && lsfg_multiplier <= 4) {
        return lsfg_multiplier + 3;
    }
    return 3;
}

/// Lantern Engine F60 (present resilience), for the AHB present: a failed buffer creation is
/// retried at most this often (the presenter asks for a recreation on every frame while the
/// swapchain is not presentable).
constexpr auto CreateRetryInterval = std::chrono::milliseconds(500);

/// BB_PRESENT_FENCE_TIMEOUT_MS: the CPU wait for a release fence (only when sync files cannot be
/// imported as semaphores) gives up after this long and the buffer is reused (at worst a torn
/// frame instead of a hang). Default 2000; 0 waits forever (as before).
int FenceTimeoutMs() {
    static const int ms = [] {
        const char* value = std::getenv("BB_PRESENT_FENCE_TIMEOUT_MS");
        const long v = value ? std::strtol(value, nullptr, 10) : 2000;
        return v < 0 ? 2000 : static_cast<int>(std::min<long>(v, 60000));
    }();
    return ms;
}

/// BB_PRESENT_RELEASE_TIMEOUT_MS: when every buffer is at the app and none comes back for this
/// long, the frame is skipped and the buffers are made again (a new generation: the app drops the
/// old set). Default 0: wait for the app as before (FIFO pacing holds releases on purpose).
int ReleaseTimeoutMs() {
    static const int ms = [] {
        const char* value = std::getenv("BB_PRESENT_RELEASE_TIMEOUT_MS");
        const long v = value ? std::strtol(value, nullptr, 10) : 0;
        return v <= 0 ? 0 : static_cast<int>(std::clamp<long>(v, 250, 60000));
    }();
    return ms;
}

/// Waits (up to timeout_ms) for a sync file to signal. True when signaled.
bool WaitSyncFile(int fd, int timeout_ms) {
    pollfd pfd{fd, POLLIN, 0};
    int ready;
    do {
        ready = poll(&pfd, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    return ready > 0;
}

} // namespace

u32 Swapchain::MaxImageCount() {
    return BufferCount(BbLsfgState::FilePath() ? 4 : 0); // the buffer count can follow the live state
}

Swapchain::Swapchain(const Instance& instance_, const Frontend::WindowSDL& window_, u32 lsfg_multiplier)
    : instance{instance_}, window{window_} {
    image_count = BufferCount(lsfg_multiplier);
    const vk::PhysicalDeviceExternalSemaphoreInfo semaphore_info{
        .handleType = vk::ExternalSemaphoreHandleTypeFlagBits::eSyncFd,
    };
    const auto semaphore_props = instance.GetPhysicalDevice().getExternalSemaphoreProperties(semaphore_info);
    ASSERT_MSG(
        (semaphore_props.externalSemaphoreFeatures & vk::ExternalSemaphoreFeatureFlagBits::eExportable) &&
            (semaphore_props.externalSemaphoreFeatures & vk::ExternalSemaphoreFeatureFlagBits::eImportable),
        "The Vulkan driver cannot export and import sync-file semaphores (SYNC_FD): the AHB "
        "swapchain cannot synchronize with the app");
    // bbport (Lantern S1-F81): the app asks for a save before it stops (background) or ends the
    // game (bb_present SAVE): the pipeline caches' new driver data and queued records go to disk.
    // The app waits 300 ms at most; this keeps within 250.
    BbPresent::Client::SetSaveHandler(
        [] { return PipelineCache::SaveAllNow(std::chrono::milliseconds{250}); });
    const bool hdr10_wanted = BbPresent::Client::Configured() && Hdr10Wanted();
    if (BbPresent::Client::Configured()) {
        if (!client.Connect(window.GetWidth(), window.GetHeight(), hdr10_wanted ? Hdr10Format : SdrFormat,
                            image_count, BbPresent::Client::VsyncRequested() || lsfg_multiplier >= 2,
                            hdr10_wanted)) {
            std::printf("Present: no connection to the app: frames are rendered but not shown\n");
        }
    } else {
        std::printf("Present: BB_PRESENT_SOCKET is not set: frames are rendered but not shown\n");
    }
    // bbport (Lantern S1-F92): HDR10 buffers only when the app tags them BT2020_PQ; otherwise the
    // SDR buffers as before (the app takes each buffer's format from the buffer itself).
    hdr10 = hdr10_wanted && client.Connected() && client.Hdr10();
    ahb_format = hdr10 ? Hdr10Format : SdrFormat;
    if (hdr10) {
        surface_format.colorSpace = vk::ColorSpaceKHR::eHdr10St2084EXT;
        // The Vulkan format of AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM. CreateBuffer sets the
        // driver's mapping; this covers a first Create that fails (F60 retries later) so ImGui is
        // not set up for RGBA8 while the buffers are 10:10:10:2.
        surface_format.format = vk::Format::eA2B10G10R10UnormPack32;
    }
    Create(window.GetWidth(), window.GetHeight());
    ImGui::Core::Initialize(instance, window, image_count, surface_format.format);
}

Swapchain::~Swapchain() {
    Destroy();
    client.Disconnect();
}

std::pair<u32, u32> Swapchain::AcquireQueues() const {
    return {VK_QUEUE_FAMILY_FOREIGN_EXT, instance.GetGraphicsQueueFamilyIndex()};
}

std::pair<u32, u32> Swapchain::ReleaseQueues() const {
    return {instance.GetGraphicsQueueFamilyIndex(), VK_QUEUE_FAMILY_FOREIGN_EXT};
}

void Swapchain::Create(u32 width_, u32 height_) {
    width = width_;
    height = height_;
    needs_recreation = false;
    // A 0x0 output (no screen size) has no buffers; they come when the size is back.
    if (width == 0 || height == 0) {
        zero_extent = true;
        needs_recreation = true;
        return;
    }
    zero_extent = false;
    // A creation that failed a moment ago is not retried on every frame (CreateRetryInterval).
    if (create_failed &&
        std::chrono::steady_clock::now() - create_failed_at < CreateRetryInterval) {
        needs_recreation = true;
        return;
    }
    Destroy();
    extent = vk::Extent2D{width, height};
    ++generation;
    if (client.Connected()) {
        if (!client.BeginGeneration(generation, width, height, ahb_format, image_count)) {
            PeerGone();
        }
    }
    const vk::Device device = instance.GetDevice();
    buffers.resize(image_count);
    image_acquired.resize(image_count);
    present_ready.resize(image_count);
    // Lantern Engine F60: a failed creation (out of memory while rotating, a driver refusing the
    // buffer) is not fatal: the set is dropped, frames are skipped (not presentable) and the
    // creation is retried after CreateRetryInterval.
    const auto fail = [&](u32 index, const char* what, const std::string& detail) {
        LOG_ERROR(Render_Vulkan, "AHB swapchain: {} for buffer {} ({}x{}){}; retrying", what, index,
                  width, height, detail);
        Destroy();
        create_failed = true;
        create_failed_at = std::chrono::steady_clock::now();
        needs_recreation = true;
    };
    for (u32 i = 0; i < image_count; ++i) {
        if (const char* error = CreateBuffer(i)) {
            fail(i, error, "");
            return;
        }
        auto [acquired_result, acquired] = device.createSemaphore({});
        if (acquired_result != vk::Result::eSuccess) {
            fail(i, "creating a semaphore failed", ": " + vk::to_string(acquired_result));
            return;
        }
        image_acquired[i] = acquired;
        // The present-ready semaphore is exported as a sync file after its signal is submitted.
        const vk::ExportSemaphoreCreateInfo export_info{
            .handleTypes = vk::ExternalSemaphoreHandleTypeFlagBits::eSyncFd,
        };
        auto [ready_result, ready] = device.createSemaphore({.pNext = &export_info});
        if (ready_result != vk::Result::eSuccess) {
            fail(i, "creating an exportable semaphore failed", ": " + vk::to_string(ready_result));
            return;
        }
        present_ready[i] = ready;
        SetObjectName(device, image_acquired[i], "AHB swapchain image_acquired {}", i);
        SetObjectName(device, present_ready[i], "AHB swapchain present_ready {}", i);
        free_queue.push_back(i);
        if (client.Connected() &&
            !client.SendBuffer(generation, i, width, height, ahb_format, buffers[i].ahb)) {
            PeerGone();
        }
    }
    image_index = 0;
    if (create_failed) {
        LOG_INFO(Render_Vulkan, "AHB swapchain: buffers made again after a failed creation");
        create_failed = false;
    }
    LOG_INFO(Render_Vulkan, "AHB swapchain: {} buffers {}x{} (generation {}, {})", image_count, width,
             height, generation, client.Connected() ? "app connected" : "no app");
}

const char* Swapchain::CreateBuffer(u32 index) {
    const vk::Device device = instance.GetDevice();
    Buffer& buffer = buffers[index];

    const AHardwareBuffer_Desc desc{
        .width = width,
        .height = height,
        .layers = 1,
        .format = ahb_format,
        .usage = AhbUsage,
    };
    const int allocated = AHardwareBuffer_allocate(&desc, &buffer.ahb);
    if (allocated != 0 || !buffer.ahb) {
        LOG_ERROR(Render_Vulkan, "AHardwareBuffer_allocate {}x{} failed: {}", width, height,
                  allocated);
        buffer.ahb = nullptr;
        return "AHardwareBuffer_allocate failed";
    }

    auto [props_result, props_chain] = device.getAndroidHardwareBufferPropertiesANDROID<
        vk::AndroidHardwareBufferPropertiesANDROID, vk::AndroidHardwareBufferFormatPropertiesANDROID>(
        *buffer.ahb);
    if (props_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "vkGetAndroidHardwareBufferPropertiesANDROID failed: {}",
                  vk::to_string(props_result));
        return "reading the AHardwareBuffer's properties failed";
    }
    const auto& props = props_chain.get<vk::AndroidHardwareBufferPropertiesANDROID>();
    const auto& format_props = props_chain.get<vk::AndroidHardwareBufferFormatPropertiesANDROID>();
    ASSERT_MSG(format_props.format != vk::Format::eUndefined,
               "The driver maps the AHardwareBuffer to no Vulkan format (external format {:#x})",
               format_props.externalFormat);
    const auto required = vk::FormatFeatureFlagBits::eColorAttachment | vk::FormatFeatureFlagBits::eBlitDst;
    ASSERT_MSG((format_props.formatFeatures & required) == required,
               "The driver cannot render/blit into the AHardwareBuffer format {} (features {})",
               vk::to_string(format_props.format), vk::to_string(format_props.formatFeatures));
    surface_format.format = format_props.format;

    vk::ImageUsageFlags usage =
        vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst;
    if (format_props.formatFeatures & vk::FormatFeatureFlagBits::eTransferSrc) {
        usage |= vk::ImageUsageFlagBits::eTransferSrc;
    }
    if (format_props.formatFeatures & vk::FormatFeatureFlagBits::eSampledImage) {
        usage |= vk::ImageUsageFlagBits::eSampled;
    }
    const vk::ExternalMemoryImageCreateInfo external_info{
        .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eAndroidHardwareBufferANDROID,
    };
    const vk::ImageCreateInfo image_info{
        .pNext = &external_info,
        .imageType = vk::ImageType::e2D,
        .format = format_props.format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = usage,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    auto [image_result, image] = device.createImage(image_info);
    if (image_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Failed to create the AHB image: {}", vk::to_string(image_result));
        return "creating the image failed";
    }
    buffer.image = image;

    const auto memory_properties = instance.GetPhysicalDevice().getMemoryProperties();
    u32 memory_type = ~0u;
    for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
        if (!(props.memoryTypeBits & (1u << i))) {
            continue;
        }
        if (memory_type == ~0u) {
            memory_type = i;
        }
        if (memory_properties.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal) {
            memory_type = i;
            break;
        }
    }
    ASSERT_MSG(memory_type != ~0u, "No memory type for the AHardwareBuffer (bits {:#x})",
               props.memoryTypeBits);
    const vk::MemoryDedicatedAllocateInfo dedicated{.image = image};
    const vk::ImportAndroidHardwareBufferInfoANDROID import_info{
        .pNext = &dedicated,
        .buffer = buffer.ahb,
    };
    auto [memory_result, memory] = device.allocateMemory({
        .pNext = &import_info,
        .allocationSize = props.allocationSize,
        .memoryTypeIndex = memory_type,
    });
    if (memory_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Failed to import the AHardwareBuffer: {}",
                  vk::to_string(memory_result));
        return "importing the AHardwareBuffer failed";
    }
    buffer.memory = memory;
    const auto bind_result = device.bindImageMemory(image, memory, 0);
    if (bind_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Failed to bind the AHB image: {}", vk::to_string(bind_result));
        return "binding the image failed";
    }

    auto [view_result, view] = device.createImageView({
        .image = image,
        .viewType = vk::ImageViewType::e2D,
        .format = format_props.format,
        .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                             .levelCount = 1,
                             .layerCount = 1},
    });
    if (view_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Failed to create the AHB image view: {}",
                  vk::to_string(view_result));
        return "creating the image view failed";
    }
    buffer.view = view;
    SetObjectName(device, image, "AHB swapchain image {}", index);
    SetObjectName(device, view, "AHB swapchain view {}", index);
    return nullptr;
}

void Swapchain::SetFrameGeneration(u32 lsfg_multiplier) {
    if (client.Connected() &&
        !client.SetFifo(BbPresent::Client::VsyncRequested() || lsfg_multiplier >= 2)) {
        PeerGone();
    }
    const u32 count = BufferCount(lsfg_multiplier);
    if (count != image_count) {
        image_count = count;
        Recreate(width != 0 ? width : window.GetWidth(), height != 0 ? height : window.GetHeight());
    }
}

void Swapchain::Recreate(u32 width_, u32 height_) {
    LOG_DEBUG(Render_Vulkan, "Recreate the AHB swapchain: width={} height={}", width_, height_);
    Create(width_, height_);
}

void Swapchain::Destroy() {
    vk::Device device = instance.GetDevice();
    const auto wait_result = device.waitIdle();
    if (wait_result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Failed to wait for device to become idle: {}",
                    vk::to_string(wait_result));
    }
    for (Buffer& buffer : buffers) {
        device.destroyImageView(buffer.view);
        device.destroyImage(buffer.image);
        device.freeMemory(buffer.memory);
        // The app and the compositor keep the memory while they use it (reference counted).
        if (buffer.ahb) {
            AHardwareBuffer_release(buffer.ahb);
        }
        if (buffer.release_fd >= 0) {
            close(buffer.release_fd);
        }
    }
    buffers.clear();
    for (const auto sem : image_acquired) {
        device.destroySemaphore(sem);
    }
    for (const auto sem : present_ready) {
        device.destroySemaphore(sem);
    }
    image_acquired.clear();
    present_ready.clear();
    free_queue.clear();
}

void Swapchain::PeerGone() const {
    // The app is the game's screen: without it (closed, killed) the process ends, as when the
    // window of the glibc build is closed.
    LOG_INFO(Frontend, "The app closed the frame connection");
    std::fflush(stdout);
    std::_Exit(0);
}

void Swapchain::HandleRelease(BbPresent::Release& release) {
    if (release.generation != generation || release.index >= buffers.size()) {
        if (release.fence_fd >= 0) {
            close(release.fence_fd); // a buffer of a set that is gone
        }
        return;
    }
    Buffer& buffer = buffers[release.index];
    if (buffer.release_fd >= 0) {
        close(buffer.release_fd);
    }
    buffer.release_fd = release.fence_fd;
    free_queue.push_back(release.index);
}

bool Swapchain::AcquireNextImage() {
    if (zero_extent || buffers.empty()) {
        needs_recreation = true;
        return false;
    }
    BbPresent::Release release;
    // Releases that arrived meanwhile.
    while (client.Connected()) {
        const int got = client.WaitRelease(release, 0);
        if (got < 0) {
            PeerGone();
        }
        if (got == 0) {
            break;
        }
        HandleRelease(release);
    }
    // All buffers are at the app: the display is slower than the game. Wait for one.
    const auto wait_start = std::chrono::steady_clock::now();
    bool warned = false;
    const int release_timeout = ReleaseTimeoutMs();
    while (free_queue.empty()) {
        const int got =
            client.WaitRelease(release, release_timeout ? std::min(release_timeout, 1000) : 1000);
        if (got < 0) {
            PeerGone();
        }
        if (got > 0) {
            HandleRelease(release);
            continue;
        }
        const auto waited = std::chrono::steady_clock::now() - wait_start;
        // Lantern Engine F60 (BB_PRESENT_RELEASE_TIMEOUT_MS, off by default): a bounded wait. The
        // frame is skipped and the presenter makes the buffers again (Recreate).
        if (release_timeout && waited >= std::chrono::milliseconds(release_timeout)) {
            LOG_WARNING(Render_Vulkan,
                        "AHB swapchain: no buffer released by the app for {} ms: skipping the "
                        "frame and making the buffers again",
                        release_timeout);
            needs_recreation = true;
            return false;
        }
        if (!warned && waited > std::chrono::seconds(5)) {
            warned = true;
            LOG_WARNING(Render_Vulkan, "AHB swapchain: no buffer released by the app for 5 s");
        }
    }
    image_index = free_queue.front();
    free_queue.pop_front();
    ImportAcquire(image_index);
    return !needs_recreation;
}

void Swapchain::ImportAcquire(u32 index) {
    Buffer& buffer = buffers[index];
    buffer.acquire_imported = false;
    const int fd = buffer.release_fd;
    if (fd < 0) {
        return; // never shown, or released at once: nothing to wait for
    }
    buffer.release_fd = -1;
    if (sync_import_ok) {
        const vk::ImportSemaphoreFdInfoKHR import_info{
            .semaphore = image_acquired[index],
            .flags = vk::SemaphoreImportFlagBits::eTemporary,
            .handleType = vk::ExternalSemaphoreHandleTypeFlagBits::eSyncFd,
            .fd = fd,
        };
        const auto result = instance.GetDevice().importSemaphoreFdKHR(import_info);
        if (result == vk::Result::eSuccess) {
            buffer.acquire_imported = true; // the driver owns the fd now
            return;
        }
        LOG_WARNING(Render_Vulkan,
                    "Importing the release fence failed ({}): waiting for fences on the CPU instead",
                    vk::to_string(result));
        sync_import_ok = false;
    }
    // CPU wait: the fence signals when the display is done with the buffer. Lantern Engine F60:
    // bounded (BB_PRESENT_FENCE_TIMEOUT_MS); a fence that never signals costs a torn frame, not a
    // hang.
    const int timeout = FenceTimeoutMs();
    const auto wait_start = std::chrono::steady_clock::now();
    while (!WaitSyncFile(fd, 1000)) {
        if (timeout && std::chrono::steady_clock::now() - wait_start >=
                           std::chrono::milliseconds(timeout)) {
            LOG_WARNING(Render_Vulkan,
                        "AHB swapchain: release fence of buffer {} pending for {} ms: reusing it",
                        index, timeout);
            break;
        }
        LOG_WARNING(Render_Vulkan, "AHB swapchain: release fence of buffer {} still pending", index);
    }
    close(fd);
}

int Swapchain::ExportPresentReady() {
    const auto [result, fd] = instance.GetDevice().getSemaphoreFdKHR({
        .semaphore = present_ready[image_index],
        .handleType = vk::ExternalSemaphoreHandleTypeFlagBits::eSyncFd,
    });
    if (result != vk::Result::eSuccess) {
        // Without the fence the app would read a half-drawn buffer: wait for the GPU here.
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG_ERROR(Render_Vulkan,
                      "Exporting the present-ready semaphore as a sync file failed ({}): falling "
                      "back to waiting for the GPU on every frame",
                      vk::to_string(result));
        }
        const auto idle = instance.GetDevice().waitIdle();
        if (idle != vk::Result::eSuccess) {
            // Lantern Engine F60: not fatal here; a lost device stops at the next submission.
            LOG_ERROR(Render_Vulkan, "waitIdle failed: {}", vk::to_string(idle));
        }
        return -1;
    }
    return fd; // -1 is possible too: the semaphore was already signaled
}

bool Swapchain::Present() {
    const int fence_fd = ExportPresentReady();
    ++frame_counter;
    if (client.Connected()) {
        if (!client.SendFrame(generation, image_index, frame_counter, width, height, fence_fd)) {
            PeerGone();
        }
        // The buffer is the app's until its release.
    } else {
        // Nobody shows it: the sync file is dropped, the buffer is free at once.
        free_queue.push_back(image_index);
        buffers[image_index].release_fd = -1;
    }
    if (fence_fd >= 0) {
        close(fence_fd);
    }
    buffers[image_index].acquire_imported = false;
    return !needs_recreation;
}

} // namespace Vulkan
#endif // __ANDROID__
