// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bbport_toggles.h"
#include <atomic>
#include <cstdio>
#include <algorithm>
#include <chrono>
#include <map>
#include <string>
#include <vector>
#include <mutex>
#include <span>
#include <ranges>
#include <tuple>
#include <unordered_map>
#include "common/assert.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

using namespace Vulkan;

Common::IncrementalIdProvider<u64> Image::global_image_uid{};

/// Lantern Engine: the driver's answer for a format, type, usage and flags never changes, and an
/// area load creates hundreds of images of a few kinds: asked once per kind instead of once per
/// image.
static vk::ResultValue<vk::ImageFormatProperties2> ImageFormatProperties(
    const Vulkan::Instance& instance, const vk::PhysicalDeviceImageFormatInfo2& format_info) {
    using Key = std::tuple<VkFormat, VkImageType, VkImageUsageFlags, VkImageCreateFlags>;
    struct KeyHash {
        std::size_t operator()(const Key& k) const {
            return std::hash<u64>{}((u64(std::get<0>(k)) << 40) ^ (u64(std::get<1>(k)) << 36) ^
                                    (u64(std::get<2>(k)) << 18) ^ u64(std::get<3>(k)));
        }
    };
    static std::mutex mutex;
    static std::unordered_map<Key, vk::ResultValue<vk::ImageFormatProperties2>, KeyHash> cache;
    const Key key{VkFormat(format_info.format), VkImageType(format_info.type),
                  VkImageUsageFlags(format_info.usage), VkImageCreateFlags(format_info.flags)};
    std::scoped_lock lock{mutex};
    if (const auto it = cache.find(key); it != cache.end()) {
        return it->second;
    }
    const auto result = instance.GetPhysicalDevice().getImageFormatProperties2(format_info);
    cache.emplace(key, result);
    return result;
}

static vk::ImageUsageFlags ImageUsageFlags(const Vulkan::Instance& instance,
                                           const ImageInfo& info) {
    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc |
                                vk::ImageUsageFlagBits::eTransferDst |
                                vk::ImageUsageFlagBits::eSampled;
    if (!info.props.is_block) {
        if (info.props.is_depth) {
            usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
        } else {
            usage |= vk::ImageUsageFlagBits::eColorAttachment;
            if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
                usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
            }
            // Always create images with storage flag to avoid needing re-creation in case of e.g
            // compute clears This sacrifices a bit of performance but is less work. ExtendedUsage
            // flag is also used.
            usage |= vk::ImageUsageFlagBits::eStorage;
        }
    } else {
        // Similarly to above, we specify storage usage. This is typically not supported by
        // compressed formats, but may be used for uncompressed views. In order to satisfy this,
        // we will also specify the extended usage bit.
        usage |= vk::ImageUsageFlagBits::eStorage;
    }

    return usage;
}

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
        return vk::ImageType::e1D;
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE();
    }
}

static vk::FormatFeatureFlags2 FormatFeatureFlags(const vk::ImageUsageFlags usage_flags) {
    vk::FormatFeatureFlags2 feature_flags{};
    if (usage_flags & vk::ImageUsageFlagBits::eTransferSrc) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferSrc;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eTransferDst) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferDst;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eSampled) {
        feature_flags |= vk::FormatFeatureFlagBits2::eSampledImage;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eColorAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eColorAttachment;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eDepthStencilAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eDepthStencilAttachment;
    }
    // Note: StorageImage is intentionally ignored for now since it is always set, and can mess up
    // compatibility checks.
    return feature_flags;
}

UniqueImage::~UniqueImage() {
    if (image) {
        BbStats::vk_image_bytes.fetch_sub(size_bytes, std::memory_order_relaxed);
        vmaDestroyImage(allocator, image, allocation);
    }
}

void UniqueImage::Destroy() {
    if (image) {
        BbStats::vk_image_bytes.fetch_sub(size_bytes, std::memory_order_relaxed);
        vmaDestroyImage(allocator, image, allocation);
        image = vk::Image{};
        allocation = {};
    }
}

/// bbport BB_IMAGE_AUDIT=1: every 20 s, the images created since the start grouped by format,
/// size, usage, flags and samples: count, bytes (the driver's allocation size) and whether Turnip
/// can be expected to give them UBWC (the rules of its tu_image.cc: a mutable-format image needs a
/// format list, linear tiling, compressed block formats, multisampled and 3D-with-mips images do
/// not get it; depth formats and storage usage are listed for the log run to settle).
static std::mutex audit_view_mutex;
static std::map<std::string, u64> audit_views;

void AuditNoteView(vk::Format image_format, vk::Format view_format, u32 width, u32 height,
                   bool storage) {
    std::scoped_lock lock{audit_view_mutex};
    ++audit_views[std::to_string(width) + "x" + std::to_string(height) + " " +
                  vk::to_string(image_format) + " viewed as " + vk::to_string(view_format) +
                  (storage ? " (storage)" : "")];
}

static void AuditImage(const vk::ImageCreateInfo& ci, u32 list_count, u64 bytes) {
    static const bool on = [] {
        const char* v = std::getenv("BB_IMAGE_AUDIT");
        return v && v[0] == '1';
    }();
    if (!on) {
        return;
    }
    struct Group {
        u64 count = 0, bytes = 0;
        std::string text;
    };
    static std::mutex mutex;
    static std::map<std::string, Group> groups;
    static auto last = std::chrono::steady_clock::now();
    const auto format = vk::to_string(ci.format);
    const bool mutable_format = bool(ci.flags & vk::ImageCreateFlagBits::eMutableFormat);
    const bool storage = bool(ci.usage & vk::ImageUsageFlagBits::eStorage);
    const bool depth = format.find("D16") != std::string::npos ||
                       format.find("D32") != std::string::npos ||
                       format.find("D24") != std::string::npos ||
                       format.find("S8") != std::string::npos;
    const bool compressed = format.find("Bc") != std::string::npos ||
                            format.find("Astc") != std::string::npos ||
                            format.find("Etc2") != std::string::npos;
    const char* ubwc = ci.tiling != vk::ImageTiling::eOptimal ? "NO linear"
                       : compressed                           ? "NO compressed"
                       : ci.samples != vk::SampleCountFlagBits::e1 ? "NO msaa"
                       : (ci.imageType == vk::ImageType::e3D && ci.mipLevels > 1) ? "NO 3D mips"
                       : (mutable_format && list_count == 0) ? "NO mutable, no list"
                       : depth                               ? "depth (unknown)"
                                                             : "likely";
    char key[512];
    std::snprintf(key, sizeof(key), "%ux%ux%u m%u l%u s%u %s usage %s flags %s list %u : %s",
                  ci.extent.width, ci.extent.height, ci.extent.depth, ci.mipLevels,
                  ci.arrayLayers, u32(ci.samples), format.c_str(),
                  vk::to_string(ci.usage).c_str(), vk::to_string(ci.flags).c_str(), list_count,
                  ubwc);
    std::scoped_lock lock{mutex};
    auto& group = groups[key];
    ++group.count;
    group.bytes += bytes;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(20)) {
        return;
    }
    last = now;
    std::vector<std::pair<u64, std::string>> sorted;
    u64 total = 0;
    for (const auto& [k, g] : groups) {
        sorted.emplace_back(g.bytes, k + " x" + std::to_string(g.count));
        total += g.bytes;
    }
    std::ranges::sort(sorted, std::greater{});
    std::printf("ImageAudit: %zu kinds, %.1f MiB created in total\n", sorted.size(),
                double(total) / (1024.0 * 1024.0));
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 60); ++i) {
        std::printf("ImageAudit: %8.2f MiB  %s\n", double(sorted[i].first) / (1024.0 * 1024.0),
                    sorted[i].second.c_str());
    }
    {
        std::scoped_lock views_lock{audit_view_mutex};
        for (const auto& [text, count] : audit_views) {
            std::printf("ImageAudit: views %s x%llu\n", text.c_str(),
                        static_cast<unsigned long long>(count));
        }
    }
}

void UniqueImage::Create(const vk::ImageCreateInfo& image_ci_in) {
    this->image_ci = image_ci_in;
    this->image_ci.pNext = nullptr; // a chained list below is local; the stored copy is reused
    vk::ImageFormatListCreateInfo format_list{
        .viewFormatCount = view_format_count,
        .pViewFormats = view_formats.data(),
    };
    vk::ImageCreateInfo image_ci = image_ci_in;
    if (view_format_count != 0) {
        format_list.pNext = image_ci.pNext;
        image_ci.pNext = &format_list;
    }
    ASSERT(!image);
    // bbport: images of BB_VMA_DEDICATED_MB (4) or more get memory of their own, given back to
    // the driver when they are freed. In shared VMA blocks the texture collector's evictions left
    // holes (~0.9 GB on an RX 7800 XT) that a block only returns once wholly empty.
    static const vk::DeviceSize dedicated_from = [] {
        const char* env = std::getenv("BB_VMA_DEDICATED_MB");
        return vk::DeviceSize(env ? std::strtoull(env, nullptr, 10) : 4) << 20;
    }();
    VmaAllocationCreateFlags dedicated = 0;
    if (device && dedicated_from != 0) {
        const vk::DeviceImageMemoryRequirements query{.pCreateInfo = &image_ci};
        if (device.getImageMemoryRequirements(query).memoryRequirements.size >= dedicated_from) {
            dedicated = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        }
    }
    const VmaAllocationCreateInfo alloc_ci = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | dedicated,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    const VkImageCreateInfo image_ci_unsafe = static_cast<VkImageCreateInfo>(image_ci);
    VkImage unsafe_image{};
    VmaAllocationInfo alloc_info{};
    VkResult result = vmaCreateImage(allocator, &image_ci_unsafe, &alloc_ci, &unsafe_image,
                                     &allocation, &alloc_info);
    ASSERT_MSG(result == VK_SUCCESS, "Failed allocating image with error {}",
               vk::to_string(vk::Result{result}));
    image = vk::Image{unsafe_image};
    size_bytes = alloc_info.size;
    AuditImage(image_ci, view_format_count, size_bytes);
    BbStats::vk_image_bytes.fetch_add(size_bytes, std::memory_order_relaxed);
}

/// bbport BB_IMAGE_FORMAT_LIST: Mesa Turnip turns UBWC (the lossless framebuffer compression of
/// Adreno) off on every mutable-format image created without a VkImageFormatListCreateInfo,
/// and on the A740 even with the colour-format-compatible lists only when the list is given.
/// Turnip keeps UBWC only when every listed format is UBWC-compatible (UNORM with SRGB, a
/// format alone); UINT/SINT/SNORM views of a UNORM image are not.
/// 5 (the default): RGBA8/BGRA8 images of render-target size (a side not a power of two, 100k
/// pixels and more) get the UNORM/SRGB pair, so the scene targets keep UBWC; the other RGBA8/BGRA8
/// images (textures, which the game views as UINT) the broad list of mode 1 (no UBWC); every other
/// colour format a list of itself (the log run saw them viewed only as themselves). A view outside
/// a list is logged as an ERROR (image_view.cpp).
/// 1: the broad per-class list for every image. 2: the UNORM/SRGB pairs for all RGBA8 images (the
/// textures' UINT views leave their lists: not for use). 3, 4, 6: experiments, not for use. 0: no list.
static u32 FormatListMode() {
    static const u32 mode = [] {
        const char* v = std::getenv("BB_IMAGE_FORMAT_LIST");
        return v ? u32(std::strtoul(v, nullptr, 10)) : 5u;
    }();
    return mode;
}

void FillViewFormats(UniqueImage& image, vk::Format base, bool is_depth, bool group_only,
                     bool render_target, u32 pixels, u32 width, u32 height) {
    using F = vk::Format;
    const u32 mode = FormatListMode();
    if (mode == 0) {
        return;
    }
    std::span<const F> group;
    const auto set = [&](std::span<const F> g) {
        if (std::ranges::find(g, base) != g.end()) {
            group = g;
        }
    };
    static constexpr F rgba8[] = {F::eR8G8B8A8Unorm, F::eR8G8B8A8Srgb, F::eR8G8B8A8Uint,
                                  F::eR8G8B8A8Sint, F::eR8G8B8A8Snorm, F::eB8G8R8A8Unorm,
                                  F::eB8G8R8A8Srgb};
    static constexpr F bgra8[] = {F::eB8G8R8A8Unorm, F::eB8G8R8A8Srgb, F::eR8G8B8A8Unorm,
                                  F::eR8G8B8A8Srgb, F::eR8G8B8A8Uint, F::eR8G8B8A8Sint,
                                  F::eR8G8B8A8Snorm};
    static constexpr F r8[] = {F::eR8Unorm, F::eR8Uint, F::eR8Sint, F::eR8Snorm, F::eR8Srgb};
    static constexpr F rg8[] = {F::eR8G8Unorm, F::eR8G8Uint, F::eR8G8Sint, F::eR8G8Snorm};
    static constexpr F r16[] = {F::eR16Unorm, F::eR16Uint, F::eR16Sint, F::eR16Snorm,
                                F::eR16Sfloat};
    static constexpr F rg16[] = {F::eR16G16Unorm, F::eR16G16Uint, F::eR16G16Sint, F::eR16G16Snorm,
                                 F::eR16G16Sfloat};
    static constexpr F rgba16[] = {F::eR16G16B16A16Unorm, F::eR16G16B16A16Uint,
                                   F::eR16G16B16A16Sint, F::eR16G16B16A16Snorm,
                                   F::eR16G16B16A16Sfloat};
    static constexpr F r32[] = {F::eR32Uint, F::eR32Sint, F::eR32Sfloat};
    static constexpr F rg32[] = {F::eR32G32Uint, F::eR32G32Sint, F::eR32G32Sfloat};
    static constexpr F rgba32[] = {F::eR32G32B32A32Uint, F::eR32G32B32A32Sint,
                                   F::eR32G32B32A32Sfloat};
    static constexpr F a2b10[] = {F::eA2B10G10R10UnormPack32, F::eA2B10G10R10UintPack32,
                                  F::eA2B10G10R10SnormPack32, F::eA2B10G10R10SintPack32};
    static constexpr F a2r10[] = {F::eA2R10G10B10UnormPack32, F::eA2R10G10B10UintPack32,
                                  F::eA2R10G10B10SnormPack32, F::eA2R10G10B10SintPack32};
    static constexpr F rgba8_narrow[] = {F::eR8G8B8A8Unorm, F::eR8G8B8A8Srgb};
    static constexpr F bgra8_narrow[] = {F::eB8G8R8A8Unorm, F::eB8G8R8A8Srgb};
    static constexpr F rgba8_bgra_quad[] = {F::eR8G8B8A8Unorm, F::eR8G8B8A8Srgb, F::eB8G8R8A8Unorm,
                                            F::eB8G8R8A8Srgb};
    if (!is_depth) {
        // Modes 3 and 4: images made for a render target get the compatible lists (3: the
        // UNORM/SRGB pairs; 4: also the RGBA8 <-> BGRA8 views of one image); every other image the
        // broad list of mode 1 (the game views its textures as UINT and the like).
        // Modes 5 and 6 (by what the log run saw): the RGBA8 and BGRA8 images the size of a render
        // target (480x270 and up) get the compatible lists (5: the UNORM/SRGB pairs; 6: one group
        // of the four), the smaller ones (textures, viewed as UINT) the broad list; every other
        // format gets a list of itself (the log run saw them viewed only as themselves).
        if (mode >= 5) {
            const bool family = std::ranges::contains(rgba8, base) || std::ranges::contains(bgra8, base);
            // Render-target sizes only: at least one side not a power of two (960x540, 480x270,
            // 240x135, 1920x1080). The textures (256x256, 512x512 ...) are viewed as UINT.
            const bool pow2 = (width & (width - 1)) == 0 && (height & (height - 1)) == 0;
            if (family && !pow2 && pixels >= 100000u) {
                if (mode == 5) {
                    set(rgba8_narrow);
                    set(bgra8_narrow);
                } else {
                    set(rgba8_bgra_quad);
                }
            } else if (family) {
                set(rgba8);
                set(bgra8);
            }
        } else if (mode >= 3 && render_target) {
            if (mode == 3) {
                set(rgba8_narrow);
                set(bgra8_narrow);
            } else {
                set(rgba8_bgra_quad);
            }
        } else if (mode == 1 || mode >= 3) {
            for (const auto g : {std::span<const F>(rgba8), std::span<const F>(bgra8),
                                 std::span<const F>(r8), std::span<const F>(rg8),
                                 std::span<const F>(r16), std::span<const F>(rg16),
                                 std::span<const F>(rgba16), std::span<const F>(r32),
                                 std::span<const F>(rg32), std::span<const F>(rgba32),
                                 std::span<const F>(a2b10), std::span<const F>(a2r10)}) {
                set(g);
            }
        } else {
            set(rgba8_narrow);
            set(bgra8_narrow);
        }
    }
    if (group.empty()) {
        if (group_only) {
            return;
        }
        image.view_formats[0] = base;
        image.view_format_count = 1;
        return;
    }
    image.view_format_count = u32(std::min(group.size(), image.view_formats.size()));
    std::copy_n(group.begin(), image.view_format_count, image.view_formats.begin());
}

Image::Image(const Vulkan::Instance& instance, Vulkan::Runtime& runtime_,
             Common::SlotVector<ImageView>& slot_image_views_, const ImageInfo& info_)
    : guest_begin{info_.guest_address}, guest_end{info_.guest_address + info_.guest_size},
      info{info_}, guest_info{info_}, runtime{&runtime_}, slot_image_views{&slot_image_views_} {
    BbStats::Timer timer{BbStats::t_image_create};
    if (info.pixel_format == vk::Format::eUndefined) {
        return;
    }

    image_uid = global_image_uid.Next();
    mip_hashes.resize(info.resources.levels);
    vk::ImageCreateFlags flags{vk::ImageCreateFlagBits::eMutableFormat |
                               vk::ImageCreateFlagBits::eExtendedUsage};
    if (info.props.is_volume) {
        flags |= vk::ImageCreateFlagBits::e2DArrayCompatible;
        if (instance.Is2dViewOf3dSupported()) {
            flags |= vk::ImageCreateFlagBits::e2DViewCompatibleEXT;
        }
    }
    if (info.props.is_block && instance.IsBlockTexelViewSupported()) {
        flags |= vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
    }

    usage_flags = ImageUsageFlags(instance, info);
    format_features = FormatFeatureFlags(usage_flags);
    if (info.props.is_depth) {
        aspect_mask = vk::ImageAspectFlagBits::eDepth;
        if (info.props.has_stencil) {
            aspect_mask |= vk::ImageAspectFlagBits::eStencil;
        }
    }

    constexpr auto tiling = vk::ImageTiling::eOptimal;
    const auto supported_format = instance.GetSupportedFormat(info.pixel_format, format_features);
    const vk::PhysicalDeviceImageFormatInfo2 format_info{
        .format = supported_format,
        .type = ConvertImageType(info.type),
        .tiling = tiling,
        .usage = usage_flags,
        .flags = flags,
    };
    auto image_format_properties = ImageFormatProperties(instance, format_info);
    // Lantern Engine: a BC image with storage usage the driver rejects (Turnip exposes BC formats
    // without storage support) falls back to a sampled-only image.
    if (image_format_properties.result == vk::Result::eErrorFormatNotSupported &&
        info.props.is_block && (usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        vk::PhysicalDeviceImageFormatInfo2 sampled_info = format_info;
        sampled_info.usage &= ~vk::ImageUsageFlagBits::eStorage;
        auto sampled = ImageFormatProperties(instance, sampled_info);
        if (sampled.result == vk::Result::eSuccess) {
            usage_flags = sampled_info.usage;
            image_format_properties = sampled;
        }
    }
    if (image_format_properties.result == vk::Result::eErrorFormatNotSupported) {
        LOG_ERROR(Render_Vulkan, "image format {} type {} is not supported (flags {}, usage {})",
                  vk::to_string(supported_format), vk::to_string(format_info.type),
                  vk::to_string(format_info.flags), vk::to_string(format_info.usage));
    }
    supported_samples = image_format_properties.result == vk::Result::eSuccess
                            ? image_format_properties.value.imageFormatProperties.sampleCounts
                            : vk::SampleCountFlagBits::e1;

    const vk::ImageCreateInfo image_ci = {
        .flags = flags,
        .imageType = ConvertImageType(info.type),
        .format = supported_format,
        .extent{
            .width = info.size.width,
            .height = info.size.height,
            .depth = info.size.depth,
        },
        .mipLevels = static_cast<u32>(info.resources.levels),
        .arrayLayers = static_cast<u32>(info.resources.layers),
        .samples = LiverpoolToVK::NumSamples(info.num_samples, supported_samples),
        .tiling = tiling,
        .usage = usage_flags,
        .initialLayout = vk::ImageLayout::eUndefined,
    };

    backing = &backing_images.emplace_back();
    backing->num_samples = info.num_samples;
    backing->image = UniqueImage{instance.GetDevice(), instance.GetAllocator()};
    FillViewFormats(backing->image, supported_format, info.props.is_depth, false,
                    info.from_color_buffer, info.size.width * info.size.height,
                    info.size.width, info.size.height);
    backing->image.Create(image_ci);

    // Lantern Engine: the name is formatted only when debug utils is loaded.
    if (VULKAN_HPP_DEFAULT_DISPATCHER.vkSetDebugUtilsObjectNameEXT) {
        Vulkan::SetObjectName(instance.GetDevice(), GetImage(),
                              "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{}", info.size.width,
                              info.size.height, info.size.depth, AmdGpu::NameOf(info.tile_mode),
                              vk::to_string(info.pixel_format), info.guest_address,
                              info.guest_size, info.resources.layers, info.resources.levels,
                              info.num_samples);
    }
}

Image::~Image() = default;

ImageView& Image::FindView(const ImageViewInfo& view_info, bool ensure_guest_samples) {
    if (ensure_guest_samples && backing->num_samples > 1 != info.num_samples > 1) {
        runtime->SetBackingSamples(this, info.num_samples);
    }
    const auto& view_infos = backing->image_view_infos;
    if (backing->last_view < view_infos.size() && view_infos[backing->last_view] == view_info) {
        return (*slot_image_views)[backing->image_view_ids[backing->last_view]];
    }
    const auto it = std::ranges::find(view_infos, view_info);
    if (it != view_infos.end()) {
        backing->last_view = static_cast<u32>(std::distance(view_infos.begin(), it));
        const auto view_id = backing->image_view_ids[backing->last_view];
        return (*slot_image_views)[view_id];
    }
    const auto view_id = slot_image_views->insert(runtime->GetInstance(), view_info, *this);
    backing->image_view_infos.emplace_back(view_info);
    backing->image_view_ids.emplace_back(view_id);
    return (*slot_image_views)[view_id];
}

void Image::GetBarriers(Barriers& barriers, vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
                        vk::PipelineStageFlags2 dst_stage,
                        std::optional<SubresourceRange> subres_range) {
    auto& last_state = backing->state;
    auto& subresource_states = backing->subresource_states;

    const bool needs_partial_transition =
        subres_range &&
        (subres_range->base != SubresourceBase{} || subres_range->extent != info.resources);
    const bool partially_transited = !subresource_states.empty();

    if (needs_partial_transition || partially_transited) {
        if (!partially_transited) {
            subresource_states.resize(info.resources.levels * info.resources.layers);
            std::fill(subresource_states.begin(), subresource_states.end(), last_state);
        }

        // In case of partial transition, we need to change the specified subresources only.
        // Otherwise all subresources need to be set to the same state so we can use a full
        // resource transition for the next time.
        const auto mips =
            needs_partial_transition
                ? std::ranges::views::iota(subres_range->base.level,
                                           subres_range->base.level + subres_range->extent.levels)
                : std::views::iota(0u, info.resources.levels);
        const auto layers =
            needs_partial_transition
                ? std::ranges::views::iota(subres_range->base.layer,
                                           subres_range->base.layer + subres_range->extent.layers)
                : std::views::iota(0u, info.resources.layers);

        for (u32 mip : mips) {
            for (u32 layer : layers) {
                // NOTE: these loops may produce a lot of small barriers.
                // If this becomes a problem, we can optimize it by merging adjacent barriers.
                const auto subres_idx = mip * info.resources.layers + layer;
                // Lantern Engine: a range past the image's own mips or layers (a view of more than
                // the cached image has; a Chalice Dungeon crash) stopped the engine here. Those
                // subresources do not exist: nothing to transition.
                if (mip >= info.resources.levels || layer >= info.resources.layers ||
                    subres_idx >= subresource_states.size()) {
                    static std::atomic<u32> said{0};
                    if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
                        std::printf("Texture cache: a transition of mip %u layer %u of an image "
                                    "with %u mips and %u layers was left out\n",
                                    mip, layer, info.resources.levels, info.resources.layers);
                    }
                    continue;
                }
                auto& state = subresource_states[subres_idx];

                constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                             vk::AccessFlagBits2::eShaderWrite |
                                             vk::AccessFlagBits2::eMemoryWrite;
                const bool is_write = static_cast<bool>(state.access_mask & write_flags);
                if (state.layout != dst_layout || state.access_mask != dst_mask || is_write) {
                    barriers.emplace_back(vk::ImageMemoryBarrier2{
                        .srcStageMask = state.pl_stage,
                        .srcAccessMask = state.access_mask,
                        .dstStageMask = dst_stage,
                        .dstAccessMask = dst_mask,
                        .oldLayout = state.layout,
                        .newLayout = dst_layout,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = GetImage(),
                        .subresourceRange{
                            .aspectMask = aspect_mask,
                            .baseMipLevel = mip,
                            .levelCount = 1,
                            .baseArrayLayer = layer,
                            .layerCount = 1,
                        },
                    });
                    state.layout = dst_layout;
                    state.access_mask = dst_mask;
                    state.pl_stage = dst_stage;
                }
            }
        }

        if (!needs_partial_transition) {
            subresource_states.clear();
        }
    } else { // Full resource transition
        constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                     vk::AccessFlagBits2::eShaderWrite |
                                     vk::AccessFlagBits2::eMemoryWrite;
        const bool is_write = static_cast<bool>(last_state.access_mask & write_flags);
        if (last_state.layout == dst_layout && last_state.access_mask == dst_mask && !is_write) {
            return;
        }

        barriers.emplace_back(vk::ImageMemoryBarrier2{
            .srcStageMask = last_state.pl_stage,
            .srcAccessMask = last_state.access_mask,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_mask,
            .oldLayout = last_state.layout,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = GetImage(),
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        });
    }

    last_state.layout = dst_layout;
    last_state.access_mask = dst_mask;
    last_state.pl_stage = dst_stage;
}

} // namespace VideoCore
