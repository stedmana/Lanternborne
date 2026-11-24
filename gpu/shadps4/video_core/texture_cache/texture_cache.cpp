// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string_view>
#include <thread>
#include <vector>
#ifdef __ANDROID__
#include <sys/sysinfo.h>
#endif
#include <xxhash.h>

#include "bbport_copy.h"
#include "bbport_toggles.h"
#include "bbport_free_check.h"
#include "bbport_gc_budget.h"
#include "bbport_pad_icons.h"
#include "bbport_guest_memory.h"
#include "gx/gx_objects.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/tile_manager.h"

namespace VideoCore {

static constexpr u64 PageShift = 12;
static constexpr u64 NumFramesBeforeRemoval = 32;

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters.
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    pressure_gc_memory = static_cast<u64>(
        std::max<u64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      DEFAULT_PRESSURE_GC_MEMORY));
    critical_gc_memory = static_cast<u64>(
        std::max<u64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      DEFAULT_CRITICAL_GC_MEMORY));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
}

TextureCache::~TextureCache() = default;

std::string TextureCache::DescribeImagesIn(VAddr addr, u64 size) {
    std::unique_lock lock{mutex, std::try_to_lock}; // the caller may hold it already
    if (!lock.owns_lock()) {
        return " [images: not looked up]";
    }
    std::string out;
    int shown = 0;
    ForEachImageInRegion(addr, size, [&](ImageId, Image& image) {
        if (shown++ < 3) {
            out += fmt::format(" [image {:#x}+{:#x} {}x{} fmt {} tile {}{}{}]", image.info.guest_address,
                               image.info.guest_size, image.info.size.width,
                               image.info.size.height, u32(image.info.pixel_format),
                               u32(image.info.tile_mode), image.usage.render_target ? " RT" : "",
                               True(image.flags & ImageFlagBits::GpuModified) ? " gpu" : "");
        }
    });
    if (shown > 3) {
        out += fmt::format(" +{} more", shown - 3);
    }
    return out;
}

bool TextureCache::OverlapsGpuImage(VAddr addr, u64 size) {
    // The binding thread asks; the texture binding helper and the fault handlers hold the lock for
    // short stretches, and no caller of this holds it: a bounded wait, then "can't tell".
    std::unique_lock lock{mutex, std::defer_lock};
    for (int attempt = 0; attempt < 256 && !lock.owns_lock(); ++attempt) {
        if (!lock.try_lock()) {
            std::this_thread::yield();
        }
    }
    if (!lock.owns_lock()) {
        return true;
    }
    bool overlaps = false;
    ForEachImageInRegion(addr, size, [&](ImageId, Image& image) {
        overlaps = True(image.flags & ImageFlagBits::GpuModified) || image.usage.render_target ||
                   image.usage.depth_target || image.usage.storage || image.gpu_write_tick != 0;
        return overlaps;
    });
    return overlaps;
}

void TextureCache::ProcessDownloadImages() {
    // bbport: called for every fence (~450 a frame): the lock only when something is queued.
    if (!downloads_queued.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock lk{download_images_mutex};
    downloads_queued.store(false, std::memory_order_relaxed);
    for (const ImageId image_id : download_images) {
        DownloadImageMemory(image_id, true);
    }
    download_images.clear();
}

/// Lantern Engine: the part of an image's guest memory whose pages the image still watches. A
/// write beside the image on its first or last page (the game's heap header in front of it) ends
/// the watch of that page, and later writes there, inside the image too, go unseen: after the
/// game freed the block, its heap kept the free list in those bytes, and a write-back of the
/// whole image put pixels over it (crash in the game's heap after a death and reload).
/// Those pages are left as the game has them. BB_STORE_UNWATCHED=1: the whole image, as before.
static std::pair<VAddr, u64> WatchedPart(Image& image, VAddr address, u64 size,
                                         const char* outcome) {
    static const bool whole = [] {
        const char* env = std::getenv("BB_STORE_UNWATCHED");
        return env && env[0] == '1';
    }();
    if (whole || !image.IsTracked()) {
        return {address, size};
    }
    const VAddr begin = std::max(address, image.track_addr);
    const VAddr end = std::min(address + size, image.track_addr_end);
    if (begin >= end) {
        return {address, 0};
    }
    if (end - begin != size && outcome != nullptr) {
        static std::atomic<u32> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 6) {
            std::printf("Texture cache: image at %#llx %s: %llu bytes on its first or last page "
                        "are no longer watched (the game wrote beside it there; "
                        "BB_STORE_UNWATCHED=1: all of it)\n",
                        static_cast<unsigned long long>(address), outcome,
                        static_cast<unsigned long long>(size - (end - begin)));
        }
    }
    return {begin, end - begin};
}

/// Lantern Engine (BB_IMAGE_WRITEBACK_GC): GPU-written tiled images are stored into guest memory
/// (StoreTiledImage) and freed under memory pressure instead of staying resident for good.
/// Android: off by default (BB_IMAGE_WRITEBACK_GC=1 enables) until verified on devices with
/// BB_TEX_HOME and BB_UMA; each store waits for the GPU.
static bool StoreTiledImages() {
    static const bool on = [] {
        const char* env = std::getenv("BB_IMAGE_WRITEBACK_GC");
        return env && env[0] == '1';
    }();
    return on;
}

/// Lantern Engine: at most this many stores per collector pass (each is a scheduler.Finish(), a
/// full GPU wait). BB_IMAGE_WRITEBACK_PER_PASS, default 2 on Android (Lantern 4), at most 4.
static size_t MaxStoresPerPass() {
    static const size_t stores = [] {
        const char* env = std::getenv("BB_IMAGE_WRITEBACK_PER_PASS");
        return std::clamp<size_t>(env && env[0] ? std::strtoull(env, nullptr, 10) : 2, 1, 4);
    }();
    return stores;
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    const u32 download_size = image.info.pitch * image.info.size.height * image.info.size.depth *
                              image.info.resources.layers * (image.info.num_bits / 8);
    ASSERT(download_size <= image.info.guest_size);
    image.mip_hashes_current = false; // its data lands in guest memory
    vk::BufferImageCopy image_copy = {
        .bufferOffset = 0,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    // bbport BB_GUEST_IN_PLACE: the GPU copies the image into the game's memory itself, in stream
    // order: before the fences that follow, no wait here and no CPU copy afterwards.
    // Where the memory has a VRAM copy the GPU copies into that copy as well: buffers bound over
    // it read the image's data in stream order (issue #122: motion blur read a render target as a
    // buffer, 0x104ff00000, from a VRAM copy refreshed only once the CPU copy below landed, frames
    // later: the frame smeared while the camera turned). The game's memory still gets it below.
    if (GuestInPlace() && image.info.guest_address != 0) {
        const auto [arena, offset] =
            buffer_cache.ObtainBuffer(image.info.guest_address, download_size, true);
        image_copy.bufferOffset = offset;
        runtime.DownloadImage(&image, arena, std::span{&image_copy, 1});
        if (buffer_cache.IsInPlace(image.info.guest_address, download_size)) {
            return;
        }
    }
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, !sync);
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    if (sync) {
        scheduler.Finish();
        download.Invalidate();
        BbFreeCheck::Check(image.info.guest_address, download_size, download.mapped,
                           BbFreeCheck::ImageDownload);
        // Lantern Engine: the caches' own thread (the collector, fence processing on the GPU
        // side): a readback the range needs runs here, inline (assume_locks), and before the
        // write so it cannot land over the image's data. Sent to the GPU command thread, it
        // waited for that thread, or for this one, which never came back to run it.
        if (!WriteTracking()) {
            buffer_cache.InvalidateMemory(image.info.guest_address, download_size, true);
        }
        // Only the pages the image still watches (WatchedPart).
        const auto watched =
            WatchedPart(image, image.info.guest_address, download_size, "written back without them");
        if (watched.second != 0) {
            Core::Memory::Instance()->TryWriteBacking(
                std::bit_cast<u8*>(watched.first),
                download.mapped + (watched.first - image.info.guest_address), watched.second);
        }
    } else {
        scheduler.DeferPriorityOperation(
            [this, device_addr = image.info.guest_address, download, download_size] {
                download.Invalidate();
                BbFreeCheck::Check(device_addr, download_size, download.mapped,
                                   BbFreeCheck::ImageDownload);
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                          download.mapped, download_size);
                if (!WriteTracking()) {
                    buffer_cache.InvalidateMemory(device_addr, download_size);
                }
                runtime.GetStagingPool().FreeDeferred(download);
            });
    }
}

/// Lantern Engine: a hash of guest memory for the refresh checks. From 1 MiB on, 256 KiB chunks
/// are hashed on the copy threads and then their hashes: a 1080p R32F image the game refreshes
/// every frame (its own compute copy of the depth buffer) cost ~1 ms of hashing on the draw
/// recording thread. Only compared with hashes made here. BB_PARALLEL_IMAGE_HASH=0: one XXH3.
/// Homed pages (BB_TEX_HOME) are rebuilt on this thread first: the copy threads must not fault
/// on them (BbTexHome::BeforeAccess, as the buffer cache's queued copies).
static u64 GuestMemoryHash(const void* data, u64 size) {
    static const bool parallel = [] {
        const char* env = std::getenv("BB_PARALLEL_IMAGE_HASH");
        return !(env && env[0] == '0');
    }();
    constexpr u64 Chunk = 256 * 1024;
    if (!parallel || size < 4 * Chunk || !BbCopy::Enabled()) {
        return XXH3_64bits(data, size);
    }
    BbTexHome::BeforeAccess(reinterpret_cast<std::uintptr_t>(data), size);
    const auto* bytes = static_cast<const u8*>(data);
    const u64 count = (size + Chunk - 1) / Chunk;
    boost::container::small_vector<u64, 128> hashes(count);
    BbCopy::ParallelFor(count, [&](std::size_t i) {
        const u64 offset = i * Chunk;
        hashes[i] = XXH3_64bits(bytes + offset, std::min(Chunk, size - offset));
    });
    return XXH3_64bits(hashes.data(), count * sizeof(u64));
}

/// Lantern Engine: whether a GPU-dirty refresh may keep the mip hashes (RefreshImage).
/// BB_KEEP_MIP_HASHES=0: hashed every time.
static bool KeepMipHashes() {
    static const bool keep = [] {
        const char* env = std::getenv("BB_KEEP_MIP_HASHES");
        return !(env && env[0] == '0');
    }();
    return keep;
}

/// Lantern Engine: the guest memory a MaybeCpuDirty check compares, the same at marking and at
/// refresh (they hashed different ranges, the whole image and its first 8x8 pixels, so the first
/// check never matched). Such an image lies within the faulting page: cheap to hash whole, and a
/// CPU write past its first pixels still counts.
static u64 MaybeDirtyHash(const Image& image) {
    return GuestMemoryHash(std::bit_cast<const u8*>(image.info.guest_address),
                           image.info.guest_size);
}

namespace {
/// Lantern Engine (GPU hang guard): the collector never frees, nor writes back, an image used in
/// the last this many collector passes, one per guest submission and several a frame
/// (BB_GC_RECENT_FRAMES, default 48; 0: off). The memo hits that bind most images (texture sets,
/// binding and target memos) do not touch the LRU, so an image sampled every frame looked idle:
/// it was freed while in use, re-created and uploaded again, and GPU-written render targets went
/// through a synchronous write-back each time (stalls of 0.3-2 s in area loads before a
/// VK_ERROR_DEVICE_LOST in a full-screen blit). The last-resort pass over the critical mark
/// ignores the recent passes (out of memory otherwise) but still never frees an image the GPU
/// has not finished with.
/// Lantern Engine (S3-24, gc_marks.h): with the integrated marks of a live budget (70/85/95 %;
/// phones: BbGcBudget), pressure ends under 95 % of the pressure mark, not at it, so a usage
/// hovering at the mark does not switch the 5 s idle rule and the write-backs on and off every
/// pass. BB_GC_HYSTERESIS=0: as before.
static bool GcHysteresis() {
    static const bool on = [] {
        const char* env = std::getenv("BB_GC_HYSTERESIS");
        return !(env && env[0] == '0');
    }();
    return on;
}
static u64 GcExitMark(u64 pressure) {
    return pressure / 100 * 95;
}

u64 GcRecentFrames() {
    static const u64 frames = [] {
        const char* env = std::getenv("BB_GC_RECENT_FRAMES");
        return std::min<u64>(env && env[0] ? std::strtoull(env, nullptr, 10) : 48, 60);
    }();
    return frames;
}
/// Lantern Engine (GPU hang guard): a deleted image's Vulkan objects outlive its unregistration
/// by this many collector passes (submissions), then the GPU's completion of the tick of that
/// pass (BB_IMAGE_FREE_DELAY_FRAMES; 0: only the GPU tick, as shadPS4). A reference that outlived
/// the registry change (a memo, a proxy, the upscaler) then reads a still valid image instead of
/// freed memory. Android: 16 by default (Lantern 32), a few frames past the frames in flight,
/// to keep the memory peak of area loads on shared-memory phones lower.
u64 ImageFreeDelayFrames() {
    static const u64 frames = [] {
        const char* env = std::getenv("BB_IMAGE_FREE_DELAY_FRAMES");
        return std::min<u64>(env && env[0] ? std::strtoull(env, nullptr, 10) : 16, 240);
    }();
    return frames;
}
} // namespace

// Lantern Engine: freeing a GPU-written tiled image under memory pressure. Its contents exist
// only in VRAM, in linear form; guest memory holds the surface tiled. The image is copied out
// linearly and tiled by the tiling shader into a host buffer that already holds the guest bytes,
// writing only texels inside the image's extent (TileImage's extent_only): padding rows and
// columns, and whatever lies beyond a render target's hinted size, keep the game's bytes. The
// buffer then replaces the guest surface (only the pages the image still watches, WatchedPart).
bool TextureCache::StoreTiledImage(ImageId image_id, bool partial) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return true; // guest memory already has it
    }
    const ImageInfo& info = image.info;
    const VAddr address = info.guest_address;
    const u64 size = info.guest_size;
    // Texture quality's reduced images (skip_levels) do not describe the whole guest surface.
    if (!info.props.is_tiled || address == 0 || size == 0 || !image.backing ||
        info.skip_levels != 0) {
        return false;
    }
    const auto watched = WatchedPart(image, address, size, nullptr);
    if (watched.second == 0 || (watched.second != size && !partial)) {
        return false;
    }

    // What the tiling shader can express: one colour plane, single-sampled, thin tiling, no
    // compression metadata, whole texels of a size it has a pipeline for; not a scene proxy's
    // source (its newest contents may be in the reduced-resolution copy).
    const bool plain_colour =
        image.aspect_mask == vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor} &&
        !info.props.is_depth && !info.props.has_stencil && info.stencil_addr == 0 &&
        !info.props.is_block && !info.props.is_volume && info.num_samples == 1 &&
        AmdGpu::GetMicroTileThickness(info.array_mode) == 1 && !image.scene_proxy &&
        info.meta_info.cmask_addr == 0 && info.meta_info.fmask_addr == 0 &&
        info.meta_info.htile_addr == 0;
    const u32 bits = info.num_bits;
    const bool texel_size =
        bits == 8 || bits == 16 || bits == 32 || bits == 64 || bits == 96 || bits == 128;
    if (!plain_colour || !texel_size) {
        return false;
    }
    const u32 texel_bytes = bits / 8;
    // The shader runs in groups of 64 texels over the whole surface, and finds a texel's mip by
    // walking the mip sizes: the surface must be whole groups, its mips back to back, each
    // pitch x height x layers texels.
    const u32 levels = info.resources.levels;
    const u32 layers = info.resources.layers;
    if (size % (u64{texel_bytes} * 64) != 0 || levels == 0 || layers == 0 ||
        levels > info.mips_layout.size()) {
        return false;
    }
    u64 next_offset = 0;
    for (u32 level = 0; level < levels; ++level) {
        const auto& mip = info.mips_layout[level];
        const u64 expected = u64{mip.pitch} * mip.height * texel_bytes * layers;
        if (mip.pitch == 0 || mip.height == 0 || (mip.pitch | mip.height) % 8 != 0 ||
            mip.offset != next_offset || mip.size != expected) {
            return false;
        }
        next_offset += mip.size;
    }
    if (next_offset != size) {
        return false;
    }

    // Guest memory must take all of it, and nothing else may have GPU data there that storing
    // this image would overwrite (the buffer cache's, or another image's).
    auto* const memory = Core::Memory::Instance();
    if (memory->ClampRangeSize(address, size) != size ||
        buffer_cache.IsRegionGpuModified(address, size)) {
        return false;
    }
    ImageIds others;
    bool others_hold_gpu_data = false;
    ForEachImageInRegion(address, size, [&](ImageId other_id, Image& other) {
        if (other_id != image_id) {
            others.push_back(other_id);
            others_hold_gpu_data |= True(other.flags & ImageFlagBits::GpuModified);
        }
    });
    if (others_hold_gpu_data) {
        return false;
    }

    // The guest bytes first (the shader leaves the padding as it finds it), then the image.
    // CopySparseMemory rebuilds homed pages (BB_TEX_HOME) before reading them.
    const auto host = runtime.GetStagingPool().Request(
        size, MemoryType::HostCached, std::max<u64>(instance.StorageMinAlignment(), 16));
    if (!host.mapped) {
        return false;
    }
    buffer_cache.InvalidateMemory(address, size, true);
    memory->CopySparseMemory(address, host.mapped, size);
    host.Flush();

    boost::container::small_vector<vk::BufferImageCopy, 14> copies;
    for (u32 level = 0; level < levels; ++level) {
        const auto& mip = info.mips_layout[level];
        copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip.offset,
            .bufferRowLength = mip.pitch,
            .bufferImageHeight = mip.height,
            .imageSubresource{vk::ImageAspectFlagBits::eColor, level, 0, layers},
            .imageOffset = {0, 0, 0},
            .imageExtent = {std::min(mip.pitch, std::max(info.size.width >> level, 1u)),
                            std::min(mip.height, std::max(info.size.height >> level, 1u)), 1},
        });
    }
    scheduler.EndRendering();
    tile_manager.TileImage(image, copies, host.buffer, host.offset, std::nullopt,
                           /*extent_only=*/true);
    runtime.FlushBarriers();
    // Waited for here: the image still watches its pages until the store has landed (a store
    // after FreeImage would land over whatever the game put there meanwhile).
    scheduler.Finish();
    host.Invalidate();
    BbFreeCheck::Check(address, size, host.mapped, BbFreeCheck::ImageDownload);
    const bool stored = memory->TryWriteBacking(std::bit_cast<u8*>(watched.first),
                                                host.mapped + (watched.first - address),
                                                watched.second);
    image.mip_hashes_current = false;
    // Guest memory changed under the buffer cache's copies of it (nothing there is GPU-modified:
    // checked above, so no readback).
    buffer_cache.InvalidateMemory(address, size, true);
    // The other images over the range read guest memory again at their next use.
    for (const ImageId other_id : others) {
        Image& other = slot_images[other_id];
        other.flags |= ImageFlagBits::CpuDirty;
        UntrackImage(other_id);
    }
    return stored;
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        // Initialize hash. Lantern Engine: from a copy read by CopySparseMemory (through the
        // backing view where readbacks need it), the same bytes MaybeDirtyHash reads. This runs in
        // the fault handlers with `mutex` held: a direct read of a GPU-written page of the image
        // sent a guest thread to wait for the GPU command thread, which drains the draw
        // recording thread first, which waited for `mutex`.
        std::vector<u8> bytes(image.info.guest_size);
        Core::Memory::Instance()->CopySparseMemory(image.info.guest_address, bytes.data(),
                                                   bytes.size());
        image.hash = GuestMemoryHash(bytes.data(), bytes.size());
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    std::scoped_lock lock{mutex};
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);
    ForEachImageInRegion(pages_start, pages_end - pages_start, [&](ImageId image_id, Image& image) {
        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        image.mip_hashes_current = false;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            image.flags |= ImageFlagBits::CpuDirty;
            PageManager::NoteImageFault(image.info.guest_address, image.info.guest_size,
                                        image.info.size.width, image.info.size.height,
                                        u32(image.info.pixel_format), u32(image.info.tile_mode));
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    });
}

// bbport BB_IMAGE_WATCH=addr (diagnostics): how the image at that address is used (first 300).
void TextureCache::WatchImage(const Image& image, const char* what) {
    static const u64 watched = [] {
        const char* env = std::getenv("BB_IMAGE_WATCH");
        return env ? std::strtoull(env, nullptr, 0) : 0ull;
    }();
    if (!watched || image.info.guest_address != watched) {
        return;
    }
    static std::atomic<u32> printed{0};
    if (printed.fetch_add(1) < 300) {
        std::printf("Image watch %#llx: %s, flags %#x\n", (unsigned long long)watched, what,
                    u32(image.flags));
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size, bool whole_only) {
    std::scoped_lock lock{mutex};
    // bbport: only an image starting at `address` is affected, so the images over its first byte
    // are all there is to look at (the whole range was walked for every GPU write binding).
    ForEachImageInRegion(address, 1, [&](ImageId image_id, Image& image) {
        static const bool log = std::getenv("BB_IMAGE_SYNC_LOG") != nullptr;
        if (log) {
            static std::atomic<u32> printed{0};
            if (printed.fetch_add(1) < 200) {
                std::printf("Image sync: GPU write %#llx+%#llx over image %#llx %ux%u fmt %u flags %#x%s\n",
                            (unsigned long long)address, (unsigned long long)max_size,
                            (unsigned long long)image.info.guest_address, image.info.size.width,
                            image.info.size.height, u32(image.info.pixel_format), u32(image.flags),
                            image.info.guest_address == address ? "" : " (not at its start: kept)");
            }
        }
        // Only consider images that match base address.
        // TODO: Maybe also consider subresources
        if (image.info.guest_address != address || (whole_only && image.info.guest_size > max_size)) {
            return;
        }
        // Ensure image is reuploaded when accessed again.
        WatchImage(image, "GPU write (marked for refresh)");
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    // bbport BB_TEX_HOME: homes in the range back first, without the lock (from a guest thread the GPU
    // command thread does it, and it may need the lock meanwhile). The memory may stay allocated and
    // be mapped again; released memory comes here after its homes are gone (nothing to do then).
    if (homes_count.load(std::memory_order_relaxed) != 0) {
        TexHomeBeforeUnmap(cpu_addr, size);
    }
    std::scoped_lock lk{mutex};

    ImageIds deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it. Lantern Engine: decided
    // from the guest subresource geometry (the lexicographic `resources <` is not containment).
    bool recreate = !requested_info.ViewRejection(cache_image.info).empty();

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        // Lantern Engine: use a real covering allocation's layout. Combining independently larger
        // mip/layer counts (a lexicographic max) or recomputing attachment padding can invent
        // guest memory or shift later mips. The color-channel -> MS depth conversion has different
        // samples/bpp but the same byte footprint; only those two fields are normalized for the
        // geometry check.
        auto source_layout = cache_image.info;
        source_layout.num_bits = requested_info.num_bits;
        source_layout.num_samples = requested_info.num_samples;
        const bool request_covers = source_layout.ViewRejection(requested_info).empty();
        const bool cache_covers = requested_info.ViewRejection(source_layout).empty();
        if (!request_covers && !cache_covers) {
            return {}; // incompatible guest subresource layouts: no conversion
        }
        auto new_info = request_covers ? requested_info : source_layout;
        new_info.pixel_format = requested_info.pixel_format;
        new_info.props.is_depth = requested_info.props.is_depth;
        new_info.props.has_stencil = requested_info.props.has_stencil;
        new_info.meta_info = requested_info.meta_info;
        new_info.stencil_addr = requested_info.stencil_addr;
        new_info.stencil_size = requested_info.stencil_size;
        const auto new_image_id = slot_images.insert(instance, runtime, slot_image_views, new_info);
        RegisterImage(new_image_id);

        // Lantern Engine: SlotVector insertion may relocate images: the source is taken again
        // after the allocation (the reference from before could dangle).
        auto& source_image = slot_images[cache_image_id];
        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = source_image.usage;
        new_image.flags &= ~ImageFlagBits::Dirty;
        RefreshImage(source_image);
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        runtime.CopyColorAndDepth(&source_image, &new_image);

        // Keep bound attachments valid until the renderer notices the replacement.
        if (source_image.binding.is_bound || source_image.binding.is_target) {
            source_image.binding.needs_rebind = 1u;
        }
        new_image.binding.is_target = source_image.binding.is_target;
        // Free the cache image.
        FreeImage(cache_image_id);
        TrackImage(new_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    auto& cache_image = slot_images[cache_image_id];
    // Lantern Engine: an image freed earlier in this search, or a stencil/depth association
    // record (undefined format), is not a candidate.
    if (cache_image_id == merged_image_id || False(cache_image.flags & ImageFlagBits::Registered) ||
        cache_image.info.pixel_format == vk::Format::eUndefined) {
        return {merged_image_id, -1, -1};
    }
    // Lantern Engine: a rejected candidate is retired only while cold, unbound and not written
    // by the GPU (normal GC can write those back): a rejection must not lose GPU data.
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NumFramesBeforeRemoval &&
        !cache_image.binding.is_bound && !cache_image.binding.is_target &&
        False(cache_image.flags & ImageFlagBits::GpuModified);

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool pow2_padding_only =
            image_info.props.is_pow2 != cache_image.info.props.is_pow2 &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.guest_info.size &&
            image_info.pitch == cache_image.guest_info.pitch && image_info.resources.levels == 1 &&
            cache_image.guest_info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.guest_info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || pow2_padding_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            image_info.resources > cache_image.guest_info.resources) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Enhanced debug logging for unreachable case
        // Calculate expected size based on format and dimensions
        u64 expected_size =
            (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
             static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
        LOG_ERROR(Render_Vulkan,
                  "Unresolvable image overlap with equal memory address:\n"
                  "=== OLD IMAGE (cached) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  Last accessed:  tick {}\n"
                  "  Safe to delete: {}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== NEW IMAGE (requested) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== COMPARISON ===\n"
                  "  Same format:           {}\n"
                  "  Same type:             {}\n"
                  "  Same tile mode:        {}\n"
                  "  Same block size:       {}\n"
                  "  Same BlockDim:         {}\n"
                  "  Same pitch:            {}\n"
                  "  Same pow2:             {}\n"
                  "  Same alt tile:         {}\n"
                  "  Old resources <= new:  {} (old: {}, new: {})\n"
                  "  Old size <= new size:  {}\n"
                  "  Expected size (calc):  {} bytes\n"
                  "  Size ratio (new/expected): {:.2f}x\n"
                  "  Size ratio (new/old):  {:.2f}x\n"
                  "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  Merged image ID:       {}\n"
                  "  Binding type:          {}\n"
                  "  Current tick:          {}\n"
                  "  Age (ticks since last access): {}",

                  // Old image details
                  cache_image.info.guest_address, cache_image.info.guest_size,
                  vk::to_string(cache_image.info.pixel_format),
                  static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                  cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                  cache_image.info.resources.levels, cache_image.info.resources.layers,
                  cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                  cache_image.info.num_bits, +cache_image.info.props.is_block,
                  cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                  bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                  // New image details
                  image_info.guest_address, image_info.guest_size,
                  vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                  image_info.size.width, image_info.size.height, image_info.size.depth,
                  image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                  image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                  image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                  bool(image_info.props.is_pow2), image_info.alt_tile,

                  // Comparison
                  (image_info.pixel_format == cache_image.info.pixel_format),
                  (image_info.type == cache_image.info.type),
                  (image_info.tile_mode == cache_image.info.tile_mode),
                  (image_info.num_bits == cache_image.info.num_bits),
                  (image_info.BlockDim() == cache_image.info.BlockDim()),
                  (image_info.pitch == cache_image.info.pitch),
                  (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                  (image_info.alt_tile == cache_image.info.alt_tile),
                  (cache_image.info.resources <= image_info.resources),
                  cache_image.info.resources.levels, image_info.resources.levels,
                  (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                  // Size ratios
                  static_cast<double>(image_info.guest_size) / expected_size,
                  static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                  // Difference between actual and expected sizes with percentages
                  static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                  static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                  merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                  scheduler.CurrentTick() - cache_image.tick_accessed_last);

        // Lantern Engine: no longer fatal (UNREACHABLE): the request gets an image of its own.
        // The cached one is kept (or retired while cold and unwritten).
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }
        return {merged_image_id, -1, -1};
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested.
        // Lantern Engine: the cached mip/array slice (a bound render target too) is copied into
        // the larger image before it is retired; the old code freed a bound target before any
        // larger image or copy existed, and lost a child's GPU data when no larger image had been
        // made yet.
        const int mip = cache_image.info.MipOf(image_info);
        const int slice = mip >= 0 ? cache_image.info.SliceOf(image_info, mip) : -1;
        if (mip < 0 || slice < 0 ||
            !cache_image.info.ViewRejection(image_info, {u32(mip), u32(slice)}).empty() ||
            !IsVulkanFormatCompatible(image_info.pixel_format, cache_image.info.pixel_format)) {
            return {merged_image_id, -1, -1}; // not a covered child: a chance overlap, kept
        }
        if (!merged_image_id) {
            merged_image_id = slot_images.insert(instance, runtime, slot_image_views, image_info);
            RegisterImage(merged_image_id);
            RefreshImage(slot_images[merged_image_id]);
        }
        // Inserting the parent may relocate SlotVector storage.
        auto& source = slot_images[cache_image_id];
        auto& merged = slot_images[merged_image_id];
        RefreshImage(source);
        runtime.CopyMip(&source, &merged, mip, slice);
        if (source.binding.is_bound || source.binding.is_target) {
            source.binding.needs_rebind = 1u;
        }
        merged.binding.is_target |= source.binding.is_target;
        FreeImage(cache_image_id);
        TrackImage(merged_image_id);
    }

    return {merged_image_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const auto new_image_id = slot_images.insert(instance, runtime, slot_image_views, info);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    RefreshImage(new_image);
    // Lantern Engine: the source is brought up to date before it is copied.
    RefreshImage(src_image);
    runtime.CopyImage(&src_image, &new_image);
    new_image.binding.is_target = src_image.binding.is_target;

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    FreeImage(image_id);
    TrackImage(new_image_id);
    return new_image_id;
}

/// bbport texture quality (BB_TEXTURE_QUALITY: full, half, quarter or auto; the Android app sets it
/// from texture_quality in bbport.ini, resolving auto there): the levels skipped, 0, 1 or 2. Auto:
/// half on an Android device with 12 GiB of RAM or less, else full.
static u32 WantedSkipLevels() {
    static const u32 wanted = [] {
        const char* env = std::getenv("BB_TEXTURE_QUALITY");
        const std::string_view quality = env ? env : "";
        u32 skip = 0;
        if (quality == "half") {
            skip = 1;
        } else if (quality == "quarter") {
            skip = 2;
        } else if (quality != "full") {
#ifdef __ANDROID__
            struct sysinfo si {};
            if (sysinfo(&si) == 0 && u64(si.totalram) * si.mem_unit <= (u64{12} << 30)) {
                skip = 1;
            }
#endif
        }
        std::printf("Texture quality: %s (%s; BB_TEXTURE_QUALITY=full|half|quarter|auto)\n",
                    skip == 2 ? "quarter" : skip == 1 ? "half" : "full",
                    quality.empty() || quality == "auto" ? "auto" : "set");
        return skip;
    }();
    return wanted;
}

u32 TextureCache::SkipLevelsFor(const ImageDesc& desc) {
    const u32 wanted = WantedSkipLevels();
    const ImageInfo& info = desc.info;
    // Sampled, block-compressed, mipmapped 2D textures the CPU wrote (the materials): not render
    // targets, storage, depth or lookup tables (whose texel sizes shaders may rely on). Not with
    // BB_TEX_HOME, which tiles an image back from the host image as it is.
    if (wanted == 0 || desc.type != BindingType::Texture || desc.view_info.is_storage ||
        !info.props.is_block || info.props.is_depth || info.props.is_volume ||
        info.num_samples != 1 || info.resources.levels < 3 || BbTexHome::Enabled() ||
        whole_textures.contains(info.guest_address)) {
        return 0;
    }
    u32 skip = 0;
    while (skip < wanted && info.resources.levels - skip >= 3 &&
           std::min(info.size.width, info.size.height) >> skip >= 512) {
        ++skip;
    }
    if (skip != 0 && buffer_cache.IsRegionGpuModified(info.guest_address, info.guest_size)) {
        return 0; // the GPU wrote it: a render to texture
    }
    return skip;
}

void TextureCache::AdjustView(const Image& image, ImageViewInfo& view) {
    const u32 skip = image.info.skip_levels;
    if (skip == 0) {
        return;
    }
    // Guest levels [first, last] -> the image's: those it left out become its level 0.
    const u32 first = view.range.base.level;
    const u32 last = first + std::max(view.range.extent.levels, 1u) - 1;
    const u32 levels = image.info.resources.levels;
    const u32 new_first = std::min(first > skip ? first - skip : 0u, levels - 1);
    const u32 new_last = std::min(last > skip ? last - skip : 0u, levels - 1);
    view.range.base.level = new_first;
    view.range.extent.levels = std::max(new_last, new_first) - new_first + 1;
    view.min_lod = view.min_lod > skip * 256 ? view.min_lod - skip * 256 : 0;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    ASSERT(info.guest_address != 0);

    // bbport (Lantern Engine GX textures, BB_GX_TEXTURES=1, off by default): a request at a GX
    // texture's address asks for the texture's every level and layer, from its description at
    // its creator (gx/gx_objects.h), so one image holds the texture instead of one per range.
    if (BbEngine::GxObjects::TexturesOwned() && desc.type <= BindingType::DepthTarget &&
        info.num_samples == 1 && info.pixel_format != vk::Format::eUndefined) {
        BbEngine::GxObjects::TextureExtent whole;
        const bool known = BbEngine::GxObjects::TextureAt(info.guest_address, &whole);
        if (known && (whole.width != info.size.width || whole.height != info.size.height)) {
            BbEngine::GxObjects::NoteWiden(BbEngine::GxObjects::WidenOtherSize);
        } else if (known && whole.levels <= info.mips_layout.size() &&
                   whole.levels >= info.resources.levels && whole.layers >= info.resources.layers &&
                   (whole.levels > info.resources.levels || whole.layers > info.resources.layers)) {
            ImageInfo wide = info;
            wide.resources.levels = whole.levels;
            wide.resources.layers = whole.layers;
            wide.UpdateSize();
            const u32 before = info.mips_layout[0].size / std::max<u32>(info.resources.layers, 1);
            const u32 after = wide.mips_layout[0].size / std::max<u32>(wide.resources.layers, 1);
            if (before != after || wide.mips_layout[0].pitch != info.mips_layout[0].pitch) {
                BbEngine::GxObjects::NoteWiden(BbEngine::GxObjects::WidenOtherLayout);
            } else if (wide.guest_size > whole.room) {
                BbEngine::GxObjects::NoteWiden(BbEngine::GxObjects::WidenTooLarge);
            } else {
                desc.info = wide;
                BbEngine::GxObjects::NoteWiden(BbEngine::GxObjects::Widened);
            }
        }
    }

    std::scoped_lock lock{mutex};

    u64 key_hash = info.guest_address ^ info.guest_size << 17 ^ u64(info.pixel_format) << 40 ^
                   u64(info.size.width) << 24 ^ info.size.height ^ u64(desc.type) << 58 ^
                   u64(exact_fmt) << 63;
    key_hash = (key_hash ^ key_hash >> 33) * 0xFF51AFD7ED558CCDull;
    key_hash = (key_hash ^ key_hash >> 33) * 0xC4CEB9FE1A85EC53ull;
    key_hash ^= key_hash >> 33;
    auto& cached = find_image_cache[key_hash % find_image_cache.size()];
    // An exact match stays valid while that image is registered with the same description;
    // resolved overlaps (views into other images) only until any image registration changes.
    // Lantern Engine: the slot must still be allocated (a freed slot was returned), and the image
    // must still cover the request's levels and layers with the same guest layout.
    const auto still_exact = [&] {
        if (cached.view_mip >= 0 || cached.view_slice >= 0 || !cached.image_id ||
            !slot_images.is_allocated(cached.image_id)) {
            return false;
        }
        const Image& image = slot_images[cached.image_id];
        return True(image.flags & ImageFlagBits::Registered) &&
               image.guest_info.guest_address == info.guest_address &&
               image.guest_info.guest_size == info.guest_size &&
               image.guest_info.size == info.size &&
               image.guest_info.pixel_format == info.pixel_format &&
               image.guest_info.type == info.type &&
               image.guest_info.resources.Contains(info.resources) &&
               image.guest_info.LayoutKey() == info.LayoutKey();
    };
    if ((cached.generation == registry_generation.load(std::memory_order_relaxed) || still_exact()) &&
        cached.address == info.guest_address &&
        cached.size == info.guest_size && cached.extent == info.size &&
        cached.format == info.pixel_format && cached.type == info.type &&
        cached.exact_fmt == exact_fmt && cached.binding == desc.type &&
        cached.levels == info.resources.levels && cached.layers == info.resources.layers &&
        cached.layout_key == info.LayoutKey() &&
        !BbToggle::Disabled(BbToggle::FindImageCache)) {
        Image& image = slot_images[cached.image_id];
        image.tick_accessed_last = scheduler.CurrentTick();
        TouchImage(image);
        // Lantern Engine: the subresource's location adds to the view's own base (a memo hit
        // overwrote it).
        if (cached.view_mip > 0) {
            desc.view_info.range.base.level += cached.view_mip;
        }
        if (cached.view_slice > 0) {
            desc.view_info.range.base.layer += cached.view_slice;
        }
        AdjustView(image, desc.view_info);
        if (BbEngine::GxObjects::On()) { // bbport: GX objects' statistics (BB_GX_OBJECTS)
            BbEngine::GxObjects::NoteImage(info.guest_address, info.guest_size,
                                           ImageUid(cached.image_id), info.size.width,
                                           info.size.height, static_cast<u32>(info.pixel_format));
        }
        return cached.image_id;
    }

    ImageIds image_ids;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });
    // A texture without its largest levels (texture quality) serves only the sampled binding of
    // that very texture: bound otherwise, or met by another image over it, it goes (made again
    // whole) and its address keeps its textures whole from then on.
    for (auto it = image_ids.begin(); it != image_ids.end();) {
        const Image& reduced = slot_images[*it];
        if (reduced.info.skip_levels == 0) {
            ++it;
            continue;
        }
        const ImageInfo& whole = reduced.guest_info;
        const bool same = desc.type == BindingType::Texture &&
                          whole.guest_address == info.guest_address &&
                          whole.guest_size == info.guest_size && whole.size == info.size &&
                          whole.type == info.type && whole.resources == info.resources &&
                          IsVulkanFormatCompatible(whole.pixel_format, info.pixel_format);
        if (same) {
            ++it;
            continue;
        }
        whole_textures.insert(whole.guest_address);
        const ImageId id = *it;
        it = image_ids.erase(it);
        FreeImage(id);
    }

    ImageId image_id{};

    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        auto& cache_image = slot_images[cache_id];
        const ImageInfo& cached_info = cache_image.guest_info;
        if (cached_info.guest_address != info.guest_address) {
            continue;
        }
        if (cached_info.guest_size != info.guest_size) {
            continue;
        }
        if (cached_info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cached_info.pixel_format, info.pixel_format) ||
            (cached_info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cached_info.pixel_format) {
            continue;
        }
        image_id = cache_id;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.guest_info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (image_resolved.guest_info.resources < info.resources) {
            // The image was clearly picked up wrong.
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    if (!image_id) {
        if (const u32 skip = SkipLevelsFor(desc)) {
            image_id = slot_images.insert(instance, runtime, slot_image_views, info.Reduced(skip));
            slot_images[image_id].guest_info = info;
        } else {
            image_id = slot_images.insert(instance, runtime, slot_image_views, info);
        }
        RegisterImage(image_id);
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location
    // (added to the view's own base: Lantern Engine).
    if (view_mip > 0) {
        desc.view_info.range.base.level += view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer += view_slice;
    }
    AdjustView(image, desc.view_info);
    if (BbEngine::GxObjects::On()) { // bbport: GX objects' statistics (BB_GX_OBJECTS)
        BbEngine::GxObjects::NoteImage(info.guest_address, info.guest_size, ImageUid(image_id),
                                       info.size.width, info.size.height,
                                       static_cast<u32>(info.pixel_format));
    }

    cached = FindImageCacheEntry{
        .address = info.guest_address,
        .size = info.guest_size,
        .extent = info.size,
        .format = info.pixel_format,
        .type = info.type,
        .exact_fmt = exact_fmt,
        .binding = desc.type,
        .levels = info.resources.levels,
        .layers = info.resources.layers,
        .layout_key = info.LayoutKey(),
        .generation = registry_generation.load(std::memory_order_relaxed),
        .image_id = image_id,
        .view_mip = view_mip,
        .view_slice = view_slice,
    };
    return image_id;
}

ImageId TextureCache::FindImageLayer(VAddr address, size_t size, u32& layer) {
    ImageId found{};
    ForEachImageInRegion(address, size, [&](ImageId id, Image& image) {
        const auto& info = image.info;
        const u32 layers = info.resources.layers;
        if (found || info.skip_levels != 0 || info.resources.levels != 1 || layers < 2 ||
            info.guest_size % layers != 0 || address < info.guest_address) {
            return;
        }
        const u64 layer_size = info.guest_size / layers;
        const u64 offset = address - info.guest_address;
        if (size == layer_size && offset % layer_size == 0 && offset / layer_size < layers) {
            layer = u32(offset / layer_size);
            found = id;
        }
    });
    return found;
}

bool TextureCache::IsExactMatch(ImageId image_id, const ImageInfo& info) const {
    if (!image_id || !slot_images.is_allocated(image_id)) {
        return false;
    }
    const Image& image = slot_images[image_id];
    // The guest's description: `info` may lack the levels texture quality left out.
    const ImageInfo& guest = image.guest_info;
    const auto layout_key = [](const ImageInfo& i) {
        return std::array<u32, 6>{
            i.pitch, i.num_bits, i.num_samples, u32(i.tile_mode), u32(i.array_mode),
            u32(i.props.is_volume) | u32(i.props.is_tiled) << 1 | u32(i.props.is_pow2) << 2 |
                u32(i.props.is_block) << 3 | u32(i.props.is_depth) << 4 |
                u32(i.props.has_stencil) << 5 | u32(i.bank_swizzle) << 8 |
                u32(i.alt_tile) << 16};
    };
    return True(image.flags & ImageFlagBits::Registered) &&
           guest.guest_address == info.guest_address && guest.guest_size == info.guest_size &&
           guest.size == info.size && guest.pixel_format == info.pixel_format &&
           guest.type == info.type && guest.resources == info.resources &&
           layout_key(guest) == layout_key(info);
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    ImageIds image_ids;
    ForEachImageInRegion(address, size, [&](ImageId image_id, Image& image) {
        if (image.info.guest_address != address) {
            return;
        }
        if (image.info.skip_levels != 0) {
            return; // a texture without its largest levels (the game's memory holds them all)
        }
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc, ViewMemo* memo,
                                     bool refresh) {
    Image& image = slot_images[image_id];
    WatchImage(image, refresh ? "texture (refresh)" : "texture (no refresh)");
    if (desc.type == BindingType::Storage) {
        if (homes_count.load(std::memory_order_relaxed) != 0) {
            TexHomeRehydrateImage(image_id, BbTexHome::ByGpuWrite);
        }
        image.flags |= ImageFlagBits::GpuModified;
        image.gpu_write_tick = scheduler.CurrentTick();
        image.NoteGpuWritten();
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
            downloads_queued.store(true, std::memory_order_release);
        }
    }
    if (refresh) {
        UpdateImage(image_id);
    }
    if (memo && !BbToggle::Disabled(BbToggle::TextureViewMemo)) {
        if (memo->image_id == image_id && memo->backing == image.backing && memo->view_id) {
            return slot_image_views[memo->view_id];
        }
        ImageView& view = image.FindView(desc.view_info);
        const auto& ids = image.backing->image_view_ids;
        const u32 last = image.backing->last_view;
        memo->image_id = image_id;
        memo->backing = image.backing;
        memo->view_id = last < ids.size() && &slot_image_views[ids[last]] == &view ? ids[last]
                                                                                    : ids.back();
        return view;
    }
    return image.FindView(desc.view_info);
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    WatchImage(image, "render target");
    if (homes_count.load(std::memory_order_relaxed) != 0) {
        TexHomeRehydrateImage(image_id, BbTexHome::ByGpuWrite);
    }
    image.flags |= ImageFlagBits::GpuModified;
    image.gpu_write_tick = scheduler.CurrentTick();
    image.NoteGpuWritten();
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
        downloads_queued.store(true, std::memory_order_release);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this color buffer
    if (desc.info.meta_info.cmask_addr) {
        surface_metas.emplace(desc.info.meta_info.cmask_addr,
                              MetaDataInfo{.type = MetaType::CMask});
        image.info.meta_info.cmask_addr = desc.info.meta_info.cmask_addr;
    }

    if (desc.info.meta_info.fmask_addr) {
        surface_metas.emplace(desc.info.meta_info.fmask_addr,
                              MetaDataInfo{.type = MetaType::FMask});
        image.info.meta_info.fmask_addr = desc.info.meta_info.fmask_addr;
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    WatchImage(image, "depth target");
    if (homes_count.load(std::memory_order_relaxed) != 0) {
        TexHomeRehydrateImage(image_id, BbTexHome::ByGpuWrite);
    }
    image.flags |= ImageFlagBits::GpuModified;
    image.gpu_write_tick = scheduler.CurrentTick();
    image.NoteGpuWritten();
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    if (desc.info.meta_info.htile_addr) {
        surface_metas.emplace(desc.info.meta_info.htile_addr,
                              MetaDataInfo{.type = MetaType::HTile,
                                           .clear_mask = image.info.meta_info.htile_clear_mask});
        image.info.meta_info.htile_addr = desc.info.meta_info.htile_addr;
    }

    // If there is a stencil attachment, link depth and stencil.
    if (desc.info.stencil_addr != 0) {
        ImageId stencil_id{};
        ForEachImageInRegion(desc.info.stencil_addr, desc.info.stencil_size,
                             [&](ImageId image_id, Image& image) {
                                 if (image.info.guest_address == desc.info.stencil_addr) {
                                     stencil_id = image_id;
                                 }
                             });
        if (!stencil_id) {
            ImageInfo info{};
            info.guest_address = desc.info.stencil_addr;
            info.guest_size = desc.info.stencil_size;
            info.size = desc.info.size;
            stencil_id = slot_images.insert(instance, runtime, slot_image_views, info);
            RegisterImage(stencil_id);
        }
        Image& stencil_image = slot_images[stencil_id];
        TouchImage(stencil_image);
        stencil_image.AssociateDepth(image_id, image.image_uid);
    }

    return image.FindView(desc.view_info, false);
}

void TextureCache::RefreshImage(Image& image) {
    WatchImage(image, "refresh entered");
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }
    // bbport BB_TEX_HOME: when the game's bytes were last taken (homing waits BB_TEX_HOME_IDLE_S).
    image.tex_home_stamp = u32(std::chrono::duration_cast<std::chrono::seconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count()) | 1u;
    BbStats::Timer timer{BbStats::t_refresh};

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // The image size should be less than page size to be considered MaybeCpuDirty
        // So this calculation should be very uncommon and reasonably fast.
        // Lantern Engine: the same range as MarkAsMaybeDirty hashed (the whole image).
        const u64 hash = MaybeDirtyHash(image);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    const u32 entry_flags = u32(image.flags);
    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);
    // Lantern Engine: a GPU-dirty refresh uploads the buffer cache's data, and the guest memory
    // the mip hashes record is unchanged unless something wrote it since they were taken (which
    // clears mip_hashes_current): they are kept instead of hashing it again. The game's compute
    // copy of the depth buffer into a 1080p R32F image made that ~1 ms of every frame on the draw
    // recording thread.
    constexpr u32 CpuDirtyBits = u32(ImageFlagBits::MaybeCpuDirty) | u32(ImageFlagBits::CpuDirty);
    const bool keep_hashes = is_gpu_dirty && image.mip_hashes_current &&
                             (entry_flags & CpuDirtyBits) == 0 && KeepMipHashes();
    static const bool sync_log = std::getenv("BB_IMAGE_SYNC_LOG") != nullptr;
    if (sync_log && is_gpu_dirty) {
        static std::atomic<u32> printed{0};
        if (printed.fetch_add(1) < 100) {
            std::printf("Image sync: refresh of %#llx (%ux%u) from memory the GPU wrote, flags %#x\n",
                        (unsigned long long)image.info.guest_address, image.info.size.width,
                        image.info.size.height, u32(image.flags));
        }
    }

    if (sync_log) {
        // BB_IMAGE_SYNC_LOG: the images refreshed most per 5 s (any reason), with their flags.
        struct Refreshes {
            u64 count = 0, bytes = 0;
            u32 width = 0, height = 0, format = 0, tiling = 0, flags = 0;
        };
        static std::mutex refresh_mutex;
        static std::unordered_map<VAddr, Refreshes> refreshes;
        static auto window_start = std::chrono::steady_clock::now();
        std::scoped_lock lk{refresh_mutex};
        auto& r = refreshes[image.info.guest_address];
        r = {r.count + 1,
             r.bytes + image.info.guest_size,
             image.info.size.width,
             image.info.size.height,
             u32(image.info.pixel_format),
             u32(image.info.tile_mode),
             r.flags | u32(image.flags)};
        if (const auto now = std::chrono::steady_clock::now();
            now - window_start >= std::chrono::seconds(5)) {
            std::vector<std::pair<VAddr, Refreshes>> top(refreshes.begin(), refreshes.end());
            std::ranges::sort(top, std::greater{}, [](const auto& e) { return e.second.bytes; });
            std::string text;
            for (size_t i = 0; i < std::min<size_t>(top.size(), 5); ++i) {
                const auto& [address, e] = top[i];
                text += fmt::format(" {:#x} {}x{} fmt {} tile {}: {}x {:.0f} MB flags {:#x};",
                                    address, e.width, e.height, e.format, e.tiling, e.count,
                                    e.bytes / 1e6, e.flags);
            }
            std::printf("Image refreshes (5 s, %zu images):%s\n", refreshes.size(), text.c_str());
            refreshes.clear();
            window_start = now;
        }
    }
    BbStats::image_upload_bytes.fetch_add(image.info.guest_size, std::memory_order_relaxed);
    boost::container::small_vector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];

        // Protect GPU modified resources from accidental CPU reuploads.
        // bbport: every upload of such an image keeps the hashes, the first one too (a new image
        // is GpuDirty): else the first refresh after the GPU wrote it (a CPU write elsewhere in
        // its page) found no hash and uploaded unchanged memory over the GPU's data. The character
        // creator's exposure (1x1, written by a compute shader) went to 0: no character (upstream
        // bloodborne_pc #178). Lantern Engine: every upload records the guest memory it saw, not
        // only uploads of images the GPU had already written: a plain texture the GPU writes
        // later had no reference either.
        const u8* mip_addr = std::bit_cast<u8*>(image.info.guest_address) + mip_offset;
        u64 mip_hash = image.mip_hashes[m];
        if (!keep_hashes) {
            mip_hash = GuestMemoryHash(mip_addr, mip_size);
        }
        if (is_gpu_modified && !is_gpu_dirty && image.mip_hashes[m] == mip_hash) {
            continue;
        }
        image.mip_hashes[m] = mip_hash;

        const u32 extent_width = mip_pitch ? std::min(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    // Only a tracked image hears of the writes that would outdate them.
    image.mip_hashes_current =
        image.track_addr == image.guest_begin && image.track_addr_end == image.guest_end;

    WatchImage(image, image_copies.empty() ? "refresh: nothing to copy" : "refresh: uploading");
    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    scheduler.EndRendering();

    // bbport (Lantern Engine key_prompts): the game's button icons as Xbox buttons (BB_PAD_ICONS=xbox,
    // bbport_pad_icons.h): their bytes, redrawn, are uploaded from the stream buffer instead.
    std::vector<u8> pad_icons;
    const auto [in_buffer, in_offset] = [&]() -> std::pair<const Buffer*, u64> {
        const ImageInfo& g = image.guest_info;
        if (g.resources.levels == 1 && g.resources.layers == 1 &&
            (g.pixel_format == vk::Format::eBc7UnormBlock ||
             g.pixel_format == vk::Format::eBc7SrgbBlock) &&
            (g.guest_size == 0x400 || g.guest_size == 0x80000)) {
            BbTexHome::BeforeAccess(g.guest_address, g.guest_size);
            if (BbPadIcons::Replace(std::bit_cast<const u8*>(g.guest_address), g.guest_size,
                                    g.size.width, g.size.height, pad_icons)) {
                auto& stream = buffer_cache.GetStreamBuffer();
                return {&stream, stream.Copy(pad_icons.data(), pad_icons.size(), 256)};
            }
        }
        return buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    }();
    // The guest's whole description (texture quality: `info` may leave its largest levels out):
    // those levels are not detiled, nor read over the bus (BB_DETILE_SKIPPED=1: they are). The
    // staging copy then starts at the first level detiled.
    static const bool detile_skipped = [] {
        const char* env = std::getenv("BB_DETILE_SKIPPED");
        return env && env[0] == '1';
    }();
    const u32 guest_first = detile_skipped ? 0u : u32(image.info.skip_levels);
    const auto [buffer, offset] =
        tile_manager.DetileImage(in_buffer, in_offset, image.guest_info, guest_first);
    const u64 skipped = image.guest_info.props.is_tiled && guest_first != 0
                            ? image.guest_info.mips_layout[guest_first].offset
                            : 0;
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
        copy.bufferOffset -= skipped;
    }

    runtime.UploadImage(&image, buffer, image_copies);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sampler,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth, float extra_lod_bias,
                                     size_t* lru_id) {
    // Compare and plain uses of one S# need separate samplers; so do extra LOD biases.
    const u64 hash = HashCombine(HashCombine(XXH3_64bits(&sampler, sizeof(sampler)), is_depth),
                                 u64(std::bit_cast<u32>(extra_lod_bias)));

    std::scoped_lock lock{samplers_mutex};
    const auto [it, new_sampler] = samplers.try_emplace(hash, instance, sampler, border_color_base,
                                                        is_depth, extra_lod_bias);
    if (new_sampler) {
        samplers.at(hash).lru_id = sampler_lru_cache.Insert(hash, gc_tick);
    } else {
        sampler_lru_cache.Touch(it->second.lru_id, gc_tick);
    }
    if (lru_id) {
        *lru_id = it->second.lru_id;
    }

    return it->second.Handle();
}

void TextureCache::RegisterImage(ImageId image_id) {
    BbStats::images_registered.fetch_add(1, std::memory_order_relaxed);
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    ++registry_generation;
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    BbStats::live_image_bytes.fetch_add(Common::AlignUp(image.info.guest_size, 1024),
                                        std::memory_order_relaxed);
    BbStats::live_images.fetch_add(1, std::memory_order_relaxed);
    image.lru_id = lru_cache.Insert(image_id, gc_tick);
    image.lru_touched_tick = gc_tick;
    ForEachPage(image.info.guest_address, image.info.guest_size,
                [this, image_id](u64 page) { page_table[page].push_back(image_id); });
    // bbport BB_TEX_HOME: a new image over homed pages will read them (and homes have no other image
    // over them): back first, on the GPU threads (elsewhere the reads themselves bring them back).
    if (homes_count.load(std::memory_order_relaxed) != 0) {
        TexHomeOnRegister(image.info.guest_address, image.info.guest_size);
    }
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    ++registry_generation;
    lru_cache.Free(image.lru_id);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    BbStats::live_image_bytes.fetch_sub(Common::AlignUp(image.info.guest_size, 1024),
                                        std::memory_order_relaxed);
    BbStats::live_images.fetch_sub(1, std::memory_order_relaxed);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        if (page_it == nullptr) {
            UNREACHABLE_MSG("Unregistering unregistered page=0x{:x}", page << PageShift);
            return;
        }
        auto& image_ids = *page_it;
        const auto vector_it = std::ranges::find(image_ids, image_id);
        if (vector_it == image_ids.end()) {
            ASSERT_MSG(false, "Unregistering unregistered image in page=0x{:x}", page << PageShift);
            return;
        }
        image_ids.erase(vector_it);
    });
}

void TextureCache::WatchPages(VAddr addr, u64 size) {
    watched_pages.Add(addr, size, 1);
    tracker.UpdatePageWatchers<1>(addr, size);
}

void TextureCache::UnwatchPages(VAddr addr, u64 size) {
    tracker.UpdatePageWatchers<false>(addr, size);
    watched_pages.Add(addr, size, -1);
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    if (!image.IsTracked()) {
        // Re-track the whole image
        image.track_addr = image_begin;
        image.track_addr_end = image_end;
        WatchPages(image_begin, image.info.guest_size);
    } else {
        if (image_begin < image.track_addr) {
            TrackImageHead(image_id);
        }
        if (image.track_addr_end < image_end) {
            TrackImageTail(image_id);
        }
    }
}

void TextureCache::TrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    if (image_begin == image.track_addr) {
        return;
    }
    ASSERT(image.track_addr != 0 && image_begin < image.track_addr);
    const auto size = image.track_addr - image_begin;
    image.track_addr = image_begin;
    WatchPages(image_begin, size);
}

void TextureCache::TrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (!(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_end == image.track_addr_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0 && image.track_addr_end < image_end);
    const auto addr = image.track_addr_end;
    const auto size = image_end - image.track_addr_end;
    image.track_addr_end = image_end;
    WatchPages(addr, size);
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    image.mip_hashes_current = false; // writes go unseen until it is tracked again
    if (!image.IsTracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    image.track_addr = 0;
    image.track_addr_end = 0;
    if (size != 0) {
        UnwatchPages(addr, size);
    }
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    image.mip_hashes_current = false;
    const auto image_begin = image.info.guest_address;
    if (!image.IsTracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    UnwatchPages(image_begin, size);
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    image.mip_hashes_current = false;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (!image.IsTracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    UnwatchPages(addr, size);
}

void TextureCache::GarbageCollectImages() {
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
        // bbport: memory shared with the CPU (BB_UMA granules; v1's chunks) is the game's data, not
        // the textures' or buffers' VRAM: it would keep the usage over the trigger for good.
        const u64 shared = BbGuestMemory::UmaSharedBytes() +
                           (BbGuestMemory::Unified() ? BbGuestMemory::ChunkBytes() : 0);
        total_used_memory = total_used_memory > shared ? total_used_memory - shared : 0;
        // bbport: on integrated GPUs (Steam Deck) the usage covers system-memory heaps holding
        // much more than images (buffers backing guest memory), and the startup budget left
        // ~1 GB after its 8 GB system reserve: usage stayed above the critical mark, so the
        // collector evicted images used two or three frames ago on every submission and wrote
        // GPU-written ones back. Compare with the driver's current budget instead.
        // BB_GC_BUDGET_MB=N: this rule with a fixed budget on any GPU (tests on a desktop), the
        // phone's start value (run-bionic.sh). It follows the system's free memory while the game
        // runs (BbGcBudget, bbport_gc_budget.cpp), read here on each call.
        const u64 forced_budget = BbGcBudget::Bytes();
        if (instance.IsIntegrated() || forced_budget) {
            const u64 budget = forced_budget ? forced_budget : instance.GetDeviceMemoryBudgetNow();
            if (budget != 0) {
                trigger_gc_memory = budget / 10 * 7;
                pressure_gc_memory = budget / 100 * 85;
                critical_gc_memory = budget / 100 * 95;
                gc_hysteresis = GcHysteresis();
            }
        }
    }
    BbStats::gc_used_bytes.store(total_used_memory, std::memory_order_relaxed);
    BbStats::gc_trigger_bytes.store(trigger_gc_memory, std::memory_order_relaxed);
    BbStats::gc_critical_bytes.store(critical_gc_memory, std::memory_order_relaxed);
    // bbport: gc_tick (one per guest submission, hundreds a second) at each of the last 64
    // seconds, for ages in seconds. The usage compared is all of our VRAM, not only images: on a
    // discrete GPU it stays over the trigger, where an age of 16 ticks (~3 frames) evicted every
    // texture briefly off screen and uploaded it again. Below the pressure mark an image goes
    // once unused for BB_GC_IDLE_SECONDS (20): the textures of an area left behind.
    const u64 second = u64(std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count());
    if (second != gc_second) {
        gc_second = second;
        // bbport: the driver's budget for our process, once a second: near it the collector evicts
        // by submissions (as before 0.5) rather than keeping textures for seconds (NoteVramShort).
        if (instance.CanReportMemoryUsage() && !instance.IsIntegrated()) {
            const u64 budget = instance.GetDeviceMemoryBudgetNow();
            if (budget != 0 && total_used_memory >= budget / 100 * 92 &&
                vram_short_until.load(std::memory_order_relaxed) < second + 2) {
                vram_short_until.store(second + 2, std::memory_order_relaxed);
            }
        }
        BbStats::coarse_second.store(u32(second), std::memory_order_relaxed);
        gc_tick_at_second[second % gc_tick_at_second.size()] = gc_tick;
    }
    if (BbToggle::Disabled(BbToggle::TextureCollector)) {
        return;
    }
    if (total_used_memory < trigger_gc_memory) {
        gc_pressure_latched = false;
        return;
    }
    // Lantern Engine (S3-24): pressured from the pressure mark on; latched, until under 95 % of it.
    const auto over_pressure = [&](bool latched) {
        return total_used_memory >=
               (gc_hysteresis && latched ? GcExitMark(pressure_gc_memory) : pressure_gc_memory);
    };
    static const u64 base_idle_seconds = [] {
        const char* env = std::getenv("BB_GC_IDLE_SECONDS");
        return std::clamp<u64>(env ? std::strtoull(env, nullptr, 10) : 20, 1, 63);
    }();
    // bbport: the system is short of memory (BbGcBudget): textures idle for 5 s go, not 20.
    const u64 idle_seconds = BbGcBudget::Short() ? std::min<u64>(base_idle_seconds, 5)
                                                 : base_idle_seconds;
    // Under pressure an image goes once unused for BB_GC_PRESSURE_IDLE_SECONDS (5), over the
    // critical mark for 1 s first, and only then by submissions as before (80/160 ticks, a
    // fraction of a second). On cards up to 8 GB the pressure mark is 40 % of the budget: the
    // usage stayed over it, so textures off screen for a moment were evicted and uploaded again
    // when the camera turned back (9000 a minute with a 4.5 GB budget), read over the bus each
    // time: NVIDIA testers saw the frame rate fall the longer they played.
    static const u64 pressure_idle_seconds = [] {
        const char* env = std::getenv("BB_GC_PRESSURE_IDLE_SECONDS");
        return std::clamp<u64>(env ? std::strtoull(env, nullptr, 10) : 5, 0, 63);
    }();
    // The tick at the start of that second (an older one where no submission came then).
    const auto tick_seconds_ago = [&](u64 seconds) {
        return gc_tick_at_second[(second - seconds) % gc_tick_at_second.size()];
    };
    const u64 idle_tick = tick_seconds_ago(idle_seconds);
    std::scoped_lock lock{mutex};
    bool pressured = false;
    bool aggresive = false;
    bool last_resort = false;
    u64 below_tick = 0;
    size_t num_deletions = 0;
    u32 visited = 0;
    // Lantern Engine: GPU-written tiled images are stored into guest memory (StoreTiledImage)
    // and freed under pressure (StoreTiledImages()). An image that could not be stored waits 60
    // ticks before the next try, twice as long after each further failure (up to 1920): one that
    // failed by chance comes back soon, one that never fits stops costing GPU waits.
    const bool store_tiled = StoreTiledImages();
    size_t stores = 0;
    // Lantern Engine (GPU hang guard): the submission tick GcRecentFrames() passes ago; images
    // accessed at or after it are in use. 0: the guard is off. Until that many passes have
    // happened, every image counts as recent.
    const u64 recent_frames = GcRecentFrames();
    const u64 recent_tick =
        recent_frames == 0
            ? 0
            : (gc_tick >= recent_frames
                   ? std::max<u64>(sched_tick_at_gc[(gc_tick - recent_frames) %
                                                    sched_tick_at_gc.size()],
                                   1)
                   : ~0ull);

    // emergency: over the critical mark after evicting what was unused for a second.
    const auto configure = [&](bool allow_aggressive, bool emergency = false) {
        last_resort = emergency;
        pressured = over_pressure(gc_pressure_latched);
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        const u64 ticks_to_destroy = std::min<u64>(aggresive ? 160 : pressured ? 80 : 16, gc_tick);
        below_tick = gc_tick - ticks_to_destroy;
        if (!pressured && !aggresive) {
            below_tick = std::min(below_tick, idle_tick);
        } else if (!emergency && second >= vram_short_until.load(std::memory_order_relaxed)) {
            const u64 seconds = aggresive ? 1 : pressure_idle_seconds;
            below_tick = std::min(below_tick, tick_seconds_ago(seconds));
        }
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
        visited = 0;
    };
    const auto clean_up = [&](ImageId image_id) {
        if (num_deletions == 0 || ++visited > 256) {
            return true;
        }
        auto& image = slot_images[image_id];
        // bbport BB_TEX_HOME: a homed image holds the only copy of its bytes: kept unless over the
        // critical mark, where FreeImage re-tiles it into the game's memory first.
        if (homes_count.load(std::memory_order_relaxed) != 0 && !aggresive &&
            TexHomeTicketOf(image_id) != 0) {
            lru_cache.Touch(image.lru_id, gc_tick);
            BbStats::gc_kept_images.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Lantern Engine (GPU hang guard): in use in the last passes (GcRecentFrames), or by GPU
        // work not finished yet: kept, whatever its LRU age says.
        const bool in_flight = !scheduler.IsFree(image.tick_accessed_last);
        if (in_flight || (!last_resort && recent_tick != 0 &&
                          image.tick_accessed_last >= recent_tick)) {
            lru_cache.Touch(image.lru_id, gc_tick);
            BbStats::gc_kept_images.fetch_add(1, std::memory_order_relaxed);
            ++gc_recent_kept;
            return false;
        }
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        // bbport: images that cannot go now (GPU-written: their contents exist only here, and
        // tiled ones only through a store that succeeded) neither use up the deletions nor stay
        // first in line. The oldest ten being such render targets stopped the collector for good,
        // and VRAM grew with every area visited up to the pressure mark (~10 GB on 16 GB).
        const auto keep = [&] {
            lru_cache.Touch(image.lru_id, gc_tick);
            BbStats::gc_kept_images.fetch_add(1, std::memory_order_relaxed);
            return false;
        };
        if (download && !pressured) {
            return keep();
        }
        bool written_back = false;
        if (tiled && download) {
            // Lantern Engine: freed only once its contents are in guest memory, tiled.
            if (!store_tiled || gc_tick < image.store_retry_tick) {
                return keep();
            }
            const u64 guest_size = image.info.guest_size;
            const u64 watched_size =
                WatchedPart(image, image.info.guest_address, guest_size, nullptr).second;
            const bool partial = watched_size != 0 && watched_size != guest_size;
            const bool critical = total_used_memory >= critical_gc_memory;
            if (partial && !critical) {
                return keep();
            }
            if (stores >= MaxStoresPerPass()) {
                return false; // each waits for the GPU: the next pass, still first in line
            }
            ++stores;
            if (!StoreTiledImage(image_id, partial && critical)) {
                image.store_retry_tick = gc_tick + (u64{60} << std::min<u8>(image.store_failures, 5));
                image.store_failures = static_cast<u8>(std::min(image.store_failures + 1, 255));
                return keep();
            }
            if (partial) {
                WatchedPart(image, image.info.guest_address, guest_size,
                            "stored back without them at critical memory pressure");
            }
            image.store_failures = 0;
            written_back = true;
            ++gc_tiled_written;
        }
        --num_deletions;
        if (download && !written_back) {
            // bbport: synchronously, while the image still protects its pages. A deferred
            // write-back landed after FreeImage had unprotected them, over whatever the game
            // had meanwhile stored there (e.g. its heap after unloading an area).
            DownloadImageMemory(image_id, true);
            ++gc_downloads;
        }
        ++gc_evictions;
        BbStats::gc_freed_images.fetch_add(1, std::memory_order_relaxed);
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && !over_pressure(true)) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    lru_cache.ForEachItemBelow(below_tick, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        lru_cache.ForEachItemBelow(below_tick, clean_up);
    }
    if (total_used_memory >= critical_gc_memory) {
        // Still over it: what was used a moment ago goes too (out of memory otherwise).
        configure(true, true);
        lru_cache.ForEachItemBelow(below_tick, clean_up);
    }
    gc_pressure_latched = gc_hysteresis && over_pressure(gc_pressure_latched);
    // bbport: evictions under memory pressure, at most every 5 s (BB_FRAME_STATS or not).
    if (pressured || gc_downloads != 0 || gc_tiled_written != 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now - gc_report_time >= std::chrono::seconds(5)) {
            std::printf("Texture cache: memory pressure, %llu of %llu MiB (critical %llu): "
                        "%llu images evicted, %llu written back, %llu tiled stored, %llu kept as "
                        "in use since the last report\n",
                        (unsigned long long)(total_used_memory >> 20),
                        (unsigned long long)(pressure_gc_memory >> 20),
                        (unsigned long long)(critical_gc_memory >> 20),
                        (unsigned long long)gc_evictions, (unsigned long long)gc_downloads,
                        (unsigned long long)gc_tiled_written, (unsigned long long)gc_recent_kept);
            gc_report_time = now;
            gc_evictions = gc_downloads = gc_tiled_written = gc_recent_kept = 0;
        }
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    std::scoped_lock lock{samplers_mutex};
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](u64 hash) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        const size_t lru_id = samplers.at(hash).lru_id;
        samplers.erase(hash);
        sampler_lru_cache.Free(lru_id);
        ++sampler_generation; // remembered handles may be gone (SamplerGeneration)
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::NoteVramShort() {
    const u64 now = u64(std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    vram_short_until.store(now + 30, std::memory_order_relaxed);
}

void TextureCache::RunGarbageCollector() {
    SCOPE_EXIT {
        ++gc_tick;
    };
    // Lantern Engine (GPU hang guard): this pass's submission tick (GcRecentFrames), and the
    // images deleted long enough ago (ImageFreeDelayFrames).
    sched_tick_at_gc[gc_tick % sched_tick_at_gc.size()] = scheduler.CurrentTick();
    FlushImageGraveyard();

    GarbageCollectImages();
    GarbageCollectSamplers();
    TexHomePass(); // bbport BB_TEX_HOME
}

void TextureCache::TouchImage(const Image& image) {
    if (image.lru_touched_tick == gc_tick) {
        return;
    }
    image.lru_touched_tick = gc_tick;
    lru_cache.Touch(image.lru_id, gc_tick);
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(!image.IsTracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Remove any registered meta areas.
    const auto& meta_info = image.info.meta_info;
    if (meta_info.cmask_addr) {
        surface_metas.erase(meta_info.cmask_addr);
    }
    if (meta_info.fmask_addr) {
        surface_metas.erase(meta_info.fmask_addr);
    }
    if (meta_info.htile_addr) {
        surface_metas.erase(meta_info.htile_addr);
    }

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }
    // Lantern Engine: its scene proxies are released at the next SceneTargets::Get.
    if (image.scene_proxy && runtime.scene_targets) {
        runtime.scene_targets->Forget(image.image_uid);
    }

    // Lantern Engine (GPU hang guard): kept for ImageFreeDelayFrames() passes first
    // (FlushImageGraveyard).
    if (ImageFreeDelayFrames() != 0) {
        std::scoped_lock lk{graveyard_mutex};
        image_graveyard.push_back({gc_tick, image_id});
        return;
    }
    ReclaimImage(image_id);
}

void TextureCache::FlushImageGraveyard() {
    const u64 delay = ImageFreeDelayFrames();
    std::scoped_lock lk{graveyard_mutex};
    while (!image_graveyard.empty() && image_graveyard.front().gc_tick + delay <= gc_tick) {
        // Deferred again: freed once the GPU has finished everything recorded until now.
        ReclaimImage(image_graveyard.front().image_id);
        image_graveyard.pop_front();
    }
}

void TextureCache::ReclaimImage(ImageId image_id) {
    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.erase(image_view_id);
            }
        }
        slot_images.erase(image_id);
    });
}

} // namespace VideoCore
