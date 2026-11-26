// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_view.h"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <set>
#include <magic_enum/magic_enum.hpp>

namespace VideoCore {

vk::ImageViewType ConvertImageViewType(AmdGpu::ImageType type) {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
        return vk::ImageViewType::e1D;
    case AmdGpu::ImageType::Color1DArray:
        return vk::ImageViewType::e1DArray;
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
        return vk::ImageViewType::e2D;
    case AmdGpu::ImageType::Color2DArray:
        return vk::ImageViewType::e2DArray;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageViewType::e3D;
    default:
        UNREACHABLE();
    }
}

bool IsViewTypeCompatible(AmdGpu::ImageType view_type, AmdGpu::ImageType image_type) {
    switch (view_type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
        return image_type == AmdGpu::ImageType::Color1D;
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DMsaaArray:
        return image_type == AmdGpu::ImageType::Color2D || image_type == AmdGpu::ImageType::Color3D;
    case AmdGpu::ImageType::Color3D:
        return image_type == AmdGpu::ImageType::Color3D;
    default:
        UNREACHABLE();
    }
}

ImageViewInfo::ImageViewInfo(const AmdGpu::Image& image, const Shader::ImageResource& desc) noexcept
    : is_storage{desc.is_written} {
    const auto dfmt = image.GetDataFmt();
    auto nfmt = image.GetNumberFmt();
    if (is_storage && nfmt == AmdGpu::NumberFormat::Srgb) {
        nfmt = AmdGpu::NumberFormat::Unorm;
    }
    format = Vulkan::LiverpoolToVK::SurfaceFormat(dfmt, nfmt);
    if (desc.is_depth) {
        format = Vulkan::LiverpoolToVK::PromoteFormatToDepth(format);
    }

    range.base.level = image.base_level;
    range.base.layer = std::min<u32>(image.base_array, image.NumLayers() - 1);
    range.extent.levels = image.NumViewLevels(desc.is_array);
    range.extent.layers = image.NumViewLayers(desc.is_array);
    type = image.GetViewType(desc.is_array);
    min_lod = static_cast<u32>(image.min_lod);

    if (!is_storage) {
        mapping = Vulkan::LiverpoolToVK::ComponentMapping(image.DstSelect());
    }
}

ImageViewInfo::ImageViewInfo(const AmdGpu::ColorBuffer& col_buffer) noexcept {
    range.base.layer = col_buffer.BaseSlice();
    range.extent.layers = col_buffer.NumSlices() - range.base.layer;
    type = range.extent.layers > 1 ? AmdGpu::ImageType::Color2DArray : AmdGpu::ImageType::Color2D;
    format =
        Vulkan::LiverpoolToVK::SurfaceFormat(col_buffer.GetDataFmt(), col_buffer.GetNumberFmt());
}

ImageViewInfo::ImageViewInfo(const AmdGpu::DepthBuffer& depth_buffer, AmdGpu::DepthView view,
                             AmdGpu::DepthControl ctl) {
    format = Vulkan::LiverpoolToVK::DepthFormat(depth_buffer.z_info.format,
                                                depth_buffer.stencil_info.format);
    is_storage = ctl.depth_write_enable;
    range.base.layer = view.slice_start;
    range.extent.layers = view.NumSlices() - range.base.layer;
    type = range.extent.layers > 1 ? AmdGpu::ImageType::Color2DArray : AmdGpu::ImageType::Color2D;
}

ImageView::ImageView(const Vulkan::Instance& instance, const ImageViewInfo& info_,
                     const Image& image)
    : info{info_} {
    vk::ImageViewUsageCreateInfo usage_ci{.usage = image.usage_flags};
    if (!info.is_storage) {
        usage_ci.usage &= ~vk::ImageUsageFlagBits::eStorage;
    }
    vk::ImageViewMinLodCreateInfoEXT min_lod_ci{};
    if (info.min_lod != 0 && instance.IsImageViewMinLodSupported()) {
        const float last_level =
            static_cast<float>(info.range.base.level + info.range.extent.levels - 1);
        min_lod_ci.minLod = std::min(static_cast<float>(info.min_lod) / 256.f, last_level);
        usage_ci.pNext = &min_lod_ci;
    }
    // When sampling D32/D16 texture from shader, the T# specifies R32/R16 format so adjust it.
    vk::Format format = info.format;
    vk::ImageAspectFlags aspect = image.aspect_mask;
    if (image.aspect_mask & vk::ImageAspectFlagBits::eDepth &&
        Vulkan::LiverpoolToVK::IsFormatDepthCompatible(format)) {
        format = image.info.pixel_format;
        aspect = vk::ImageAspectFlagBits::eDepth;
    }
    if (image.aspect_mask & vk::ImageAspectFlagBits::eStencil &&
        Vulkan::LiverpoolToVK::IsFormatStencilCompatible(format)) {
        format = image.info.pixel_format;
        aspect = vk::ImageAspectFlagBits::eStencil;
    }

    // bbport BB_IMAGE_FORMAT_LIST: a view format outside the image's list would read UBWC data
    // as the wrong format; say so once per pair.
    // bbport BB_IMAGE_FORMAT_LIST: a B8G8R8A8 view of an image whose list has the R8G8B8A8 format of
    // the same type (the compatible lists of the scene targets) is made as that view with red and
    // blue swapped in the component mapping: the same texels, and the view stays in the list.
    vk::ComponentMapping mapping = info.mapping;
    if (!info.is_storage && image.backing->image.view_format_count != 0) {
        const auto& bi = image.backing->image;
        const auto end = bi.view_formats.begin() + bi.view_format_count;
        const auto wanted = instance.GetSupportedFormat(format, image.format_features);
        if ((wanted == vk::Format::eB8G8R8A8Srgb || wanted == vk::Format::eB8G8R8A8Unorm) &&
            std::find(bi.view_formats.begin(), end, wanted) == end) {
            const auto alias = wanted == vk::Format::eB8G8R8A8Srgb ? vk::Format::eR8G8B8A8Srgb
                                                                    : vk::Format::eR8G8B8A8Unorm;
            if (std::find(bi.view_formats.begin(), end, alias) != end) {
                const auto swap = [](vk::ComponentSwizzle c, vk::ComponentSwizzle self) {
                    if (c == vk::ComponentSwizzle::eIdentity) {
                        c = self;
                    }
                    return c == vk::ComponentSwizzle::eR   ? vk::ComponentSwizzle::eB
                           : c == vk::ComponentSwizzle::eB ? vk::ComponentSwizzle::eR
                                                           : c;
                };
                mapping = {swap(info.mapping.r, vk::ComponentSwizzle::eR),
                           swap(info.mapping.g, vk::ComponentSwizzle::eG),
                           swap(info.mapping.b, vk::ComponentSwizzle::eB),
                           swap(info.mapping.a, vk::ComponentSwizzle::eA)};
                format = alias;
            }
        }
    }
    {
        static const bool audit = [] {
            const char* v = std::getenv("BB_IMAGE_AUDIT");
            return v && v[0] == '1';
        }();
        if (audit) {
            AuditNoteView(image.backing->image.image_ci.format,
                          instance.GetSupportedFormat(format, image.format_features),
                          image.info.size.width, image.info.size.height, info.is_storage);
        }
    }
    if (const auto& bi = image.backing->image; bi.view_format_count != 0) {
        const auto vf = instance.GetSupportedFormat(format, image.format_features);
        const auto end = bi.view_formats.begin() + bi.view_format_count;
        if (std::find(bi.view_formats.begin(), end, vf) == end) {
            static std::mutex m;
            static std::set<std::array<u32, 4>> seen;
            std::scoped_lock lock{m};
            // Once per kind (image format, view format, size): the hard guard of the format
            // lists. A view outside the list of a UBWC image is invalid usage and can read or
            // write the image wrongly; a scene that does it shows up here.
            if (seen.insert({u32(bi.image_ci.format), u32(vf), image.info.size.width,
                             image.info.size.height}).second) {
                LOG_ERROR(Render_Vulkan,
                          "BB_IMAGE_FORMAT_LIST: view {} of image {} {}x{} is not in its format list "
                          "({} formats)",
                          vk::to_string(vf), vk::to_string(bi.image_ci.format),
                          image.info.size.width, image.info.size.height, bi.view_format_count);
                std::printf("GPU: ERROR format list violation: view %s of image %s %ux%u (list of "
                            "%u)\n",
                            vk::to_string(vf).c_str(), vk::to_string(bi.image_ci.format).c_str(),
                            image.info.size.width, image.info.size.height, bi.view_format_count);
            }
        }
    }

    const vk::ImageViewCreateInfo image_view_ci = {
        .pNext = &usage_ci,
        .image = image.GetImage(),
        .viewType = ConvertImageViewType(info.type),
        .format = instance.GetSupportedFormat(format, image.format_features),
        .components = mapping,
        .subresourceRange{
            .aspectMask = aspect,
            .baseMipLevel = info.range.base.level,
            .levelCount = info.range.extent.levels,
            .baseArrayLayer = info.range.base.layer,
            .layerCount = info.range.extent.layers,
        },
    };
    if (!IsViewTypeCompatible(info.type, image.info.type)) {
        LOG_ERROR(Render_Vulkan, "image view type {} is incompatible with image type {}",
                  magic_enum::enum_name(info.type), magic_enum::enum_name(image.info.type));
    }

    auto [view_result, view] = instance.GetDevice().createImageViewUnique(image_view_ci);
    ASSERT_MSG(view_result == vk::Result::eSuccess, "Failed to create image view: {}",
               vk::to_string(view_result));
    image_view = std::move(view);

    const auto view_aspect = aspect & vk::ImageAspectFlagBits::eDepth     ? "Depth"
                             : aspect & vk::ImageAspectFlagBits::eStencil ? "Stencil"
                                                                          : "Color";
    Vulkan::SetObjectName(
        instance.GetDevice(), *image_view, "ImageView {}x{}x{} {:#x}:{:#x} {}:{} {}:{} ({})",
        image.info.size.width, image.info.size.height, image.info.size.depth,
        image.info.guest_address, image.info.guest_size, info.range.base.level,
        info.range.base.level + info.range.extent.levels - 1, info.range.base.layer,
        info.range.base.layer + info.range.extent.layers - 1, view_aspect);
}

ImageView::~ImageView() = default;

} // namespace VideoCore
