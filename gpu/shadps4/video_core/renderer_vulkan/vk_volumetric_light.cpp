// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S1-F88, sun part). Differences from Lantern: no lamp fog (its point image
// is cleared and stays zero), 16 march steps (Lantern 32), the steady sun colour always on
// (Lantern's BB_VOLUMETRIC_STEADY default), switches from vk_visual_effects.h, and the composite
// only before the HDR post pass (Lantern can also composite before its upscaler's dispatch).

#include "video_core/renderer_vulkan/vk_volumetric_light.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

#include "video_core/host_shaders/volumetric_light_composite_comp.h"
#include "video_core/host_shaders/volumetric_light_filter_comp.h"
#include "video_core/host_shaders/volumetric_light_integrate_comp.h"
#include "video_core/host_shaders/volumetric_light_repair_comp.h"
#include "video_core/host_shaders/volumetric_light_tint_comp.h"
#include "video_core/renderer_vulkan/vk_effect_pass.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_visual_effects.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {
namespace {
constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;
constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
struct Params {
    u32 offsets, steps;
    float reach, density, strength, anisotropy, bias, tilt;
};
static_assert(sizeof(Params) == 32);
struct TintParams {
    u32 offset_bytes, record_count;
    float blend;
    u32 skip_fallback;
};
static_assert(sizeof(TintParams) == 16);
// The fog's colour moves 95% of the way to a new value in about 1.5 s (three time constants).
// After a longer gap than this (the first frame, a load) there is no earlier colour to fade from.
constexpr float TintFadeConstant = 0.5f, TintSnapAfter = 1.0f;

void Before(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 b{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = Compute,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
}

void After(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 b{
        .srcStageMask = Compute,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
}

/// An image of this effect, written by compute and sampled: `layout` undefined -> general.
vk::ImageMemoryBarrier2 Fresh(vk::Image image, vk::PipelineStageFlags2 stage,
                              vk::AccessFlags2 access) {
    return {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = stage,
        .dstAccessMask = access,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = ColorRange,
    };
}

struct OwnedImage {
    VideoCore::UniqueImage& image;
    vk::UniqueImageView& view;
};
} // namespace

VolumetricLight::VolumetricLight(const Instance& instance_, Scheduler& scheduler_,
                                 VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                                 SceneTargets& scene_targets_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, scene_targets{scene_targets_} {}

VolumetricLight::~VolumetricLight() = default;

bool VolumetricLight::Ready() {
    if (tried) {
        return !failed;
    }
    tried = true;
    using enum vk::DescriptorType;
    const bool made =
        EffectPass::StorageFormat(instance, vk::Format::eR16G16B16A16Sfloat) &&
        EffectPass::StorageFormat(instance, vk::Format::eR32Sfloat) &&
        EffectPass::CreateSampler(instance, sampler, vk::Filter::eNearest) &&
        CreatePass(integrate,
                   {eStorageBuffer, eStorageBuffer, eCombinedImageSampler, eCombinedImageSampler,
                    eStorageImage, eStorageImage},
                   VOLUMETRIC_LIGHT_INTEGRATE_COMP, sizeof(Params), "Volumetric integrate") &&
        CreatePass(repair,
                   {eStorageBuffer, eStorageBuffer, eCombinedImageSampler, eCombinedImageSampler,
                    eStorageImage, eStorageImage, eStorageImage},
                   VOLUMETRIC_LIGHT_REPAIR_COMP, sizeof(Params), "Volumetric repair") &&
        CreatePass(tint, {eStorageBuffer, eStorageBuffer}, VOLUMETRIC_LIGHT_TINT_COMP,
                   sizeof(TintParams), "Volumetric tint") &&
        CreatePass(filter, {eCombinedImageSampler, eStorageImage}, VOLUMETRIC_LIGHT_FILTER_COMP,
                   sizeof(u32), "Volumetric filter") &&
        CreatePass(composite,
                   {eCombinedImageSampler, eCombinedImageSampler, eStorageImage, eStorageBuffer,
                    eCombinedImageSampler, eCombinedImageSampler},
                   VOLUMETRIC_LIGHT_COMPOSITE_COMP, sizeof(u32), "Volumetric composite");
    if (!made) {
        failed = true;
        std::printf("Volumetric lighting: off - this GPU cannot run the passes\n");
        return false;
    }
    tint_state = std::make_unique<VideoCore::Buffer>(
        instance, 0, 16, VideoCore::MemoryType::DeviceLocal, "Volumetric sky colour");
    return true;
}

bool VolumetricLight::CreatePass(Pass& pass, std::initializer_list<vk::DescriptorType> types,
                                 std::span<const u32> code, u32 push_size, const char* name) {
    return EffectPass::Create(instance, pass.set, pass.layout, pass.pipeline, types, push_size,
                              code, name);
}

void VolumetricLight::EnsureImage(u32 w, u32 h) {
    if (fog && depth_width == w && depth_height == h) {
        return;
    }
    if (fog) {
        scheduler.DeferOperation(
            [a = std::move(fog), av = std::move(fog_view), b = std::move(filtered_fog),
             bv = std::move(filtered_view), c = std::move(repair_fog), cv = std::move(repair_view),
             d = std::move(point_fog), dv = std::move(point_view), z = std::move(depth_snapshot),
             zv = std::move(depth_view)]() mutable {
                av.reset();
                a.Destroy();
                bv.reset();
                b.Destroy();
                cv.reset();
                c.Destroy();
                dv.reset();
                d.Destroy();
                zv.reset();
                z.Destroy();
            });
    }
    depth_width = w;
    depth_height = h;
    width = (w + 1) / 2;
    height = (h + 1) / 2;
    const auto device = instance.GetDevice();
    const auto make = [&](OwnedImage out, u32 iw, u32 ih, vk::Format format,
                          vk::ImageUsageFlags extra, const char* name) {
        out.image = VideoCore::UniqueImage(device, instance.GetAllocator());
        out.image.Create({
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {iw, ih, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | extra,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        out.view = Check<"create volumetric image view">(device.createImageViewUnique({
            .image = vk::Image(out.image),
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = ColorRange,
        }));
        SetObjectName(device, vk::Image(out.image), "{}", name);
    };
    constexpr auto Rgba16f = vk::Format::eR16G16B16A16Sfloat;
    make({fog, fog_view}, width, height, Rgba16f, {}, "Directional volumetric scattering");
    make({filtered_fog, filtered_view}, width, height, Rgba16f, {},
         "Volumetric filtered scattering");
    make({repair_fog, repair_view}, w, h, Rgba16f, {}, "Volumetric thin-surface repair");
    make({point_fog, point_view}, w, h, Rgba16f, vk::ImageUsageFlagBits::eTransferDst,
         "Volumetric lamp fog (unused, zero)");
    make({depth_snapshot, depth_view}, w, h, vk::Format::eR32Sfloat, {},
         "Volumetric opaque depth snapshot");
    std::printf("Volumetric lighting: %ux%u, %u steps, range %.1f m, strength %.3f\n", width,
                height, steps, reach, strength);
}

void VolumetricLight::Integrate(VideoCore::ImageId shadow_target,
                                const vk::DescriptorImageInfo& depth,
                                const ContactShadow::Inputs& in) {
    Reset();
    if (failed || !Ready() || !shadow_target || !depth.imageView || !in.shadow_map ||
        !in.constants || !in.uniforms) {
        return;
    }
    if (in.constants_range < (in.constants_offset_word & 255u) + 336u ||
        in.uniforms_range < ((in.constants_offset_word >> 8) & 255u) + 296u) {
        failed = true;
        std::printf("Volumetric lighting: unexpected shadow constant ranges; off\n");
        return;
    }
    auto& target = texture_cache.GetImage(shadow_target);
    u32 w = target.info.size.width, h = target.info.size.height;
    if (scene_targets.Reduced() && scene_targets.EligibleScene(target)) {
        w = scene_targets.Size().width;
        h = scene_targets.Size().height;
    }
    if ((!fog || depth_width != w || depth_height != h) &&
        !EffectPass::HasRoom(instance, 2 * 8ull * ((w + 1) / 2) * ((h + 1) / 2) +
                                           2 * 8ull * w * h + 4ull * w * h)) {
        failed = true;
        std::printf("Volumetric lighting: off - not enough video memory\n");
        return;
    }
    scheduler.EndRendering();
    EnsureImage(w, h);
    const Params params{in.constants_offset_word, steps, reach, density,
                        strength * VisualEffects::Get().sun_shafts_intensity, anisotropy, 0.02f,
                        0.0f};
    const vk::DescriptorImageInfo di{*sampler, depth.imageView, depth.imageLayout};
    const vk::DescriptorImageInfo si{*sampler, in.shadow_map, in.shadow_layout};
    const vk::DescriptorImageInfo out{{}, *fog_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo repaired{{}, *repair_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo zout{{}, *depth_view, vk::ImageLayout::eGeneral};
    scheduler.Record([image = vk::Image(point_fog)](vk::CommandBuffer cmd) {
        const auto barrier = Fresh(image, vk::PipelineStageFlagBits2::eClear,
                                   vk::AccessFlagBits2::eTransferWrite);
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        cmd.clearColorImage(image, vk::ImageLayout::eGeneral,
                            vk::ClearColorValue{std::array<float, 4>{}}, ColorRange);
    });
    for (u32 pass_index = 0; pass_index < 2; ++pass_index) {
        const bool repairing = pass_index == 1;
        const auto& pass = repairing ? repair : integrate;
        EffectPass::Mark(7, "volumetric sunlight");
        scheduler.RecordCrumb(
            {.name = repairing ? "Volumetric thin-surface repair"
                               : "Directional volumetric integration"},
            [params, di, si, out, repaired, zout, in, repairing,
             image = repairing ? vk::Image(repair_fog) : vk::Image(fog),
             zimage = vk::Image(depth_snapshot), w = repairing ? depth_width : width,
             h = repairing ? depth_height : height, pipeline = *pass.pipeline,
             layout = *pass.layout](vk::CommandBuffer cmd) {
                Before(cmd);
                const auto barrier = Fresh(image, Compute, vk::AccessFlagBits2::eShaderWrite);
                cmd.pipelineBarrier2(
                    {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
                if (!repairing) {
                    const auto depth_barrier =
                        Fresh(zimage, Compute, vk::AccessFlagBits2::eShaderWrite);
                    cmd.pipelineBarrier2(
                        {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &depth_barrier});
                }
                const vk::DescriptorBufferInfo cb{in.constants, in.constants_offset,
                                                  in.constants_range};
                const vk::DescriptorBufferInfo ub{in.uniforms, in.uniforms_offset,
                                                  in.uniforms_range};
                const std::array<vk::WriteDescriptorSet, 7> writes{{
                    {.dstBinding = 0, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &cb},
                    {.dstBinding = 1, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &ub},
                    {.dstBinding = 2, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                     .pImageInfo = &di},
                    {.dstBinding = 3, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                     .pImageInfo = &si},
                    {.dstBinding = 4, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageImage,
                     .pImageInfo = repairing ? &repaired : &out},
                    {.dstBinding = 5, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &zout},
                    {.dstBinding = 6, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &out},
                }};
                cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
                cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0,
                                         std::span{writes.data(), repairing ? 7u : 6u});
                cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params),
                                  &params);
                cmd.dispatch((w + 7) / 8, (h + 7) / 8, 1);
                After(cmd);
            });
    }
    ready = true;
}

void VolumetricLight::Tint(const vk::DescriptorBufferInfo& lighting, u32 offset_bytes) {
    if (!ready || tinted || failed) {
        return;
    }
    constexpr u32 RecordBytes = 72 * sizeof(float);
    if (!lighting.buffer || lighting.range < offset_bytes + RecordBytes) {
        failed = true;
        std::printf("Volumetric lighting: unexpected directional lighting table; off\n");
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const float seconds = std::chrono::duration<float>(now - tint_time).count();
    tint_time = now;
    const TintParams params{
        offset_bytes,
        u32(std::min<vk::DeviceSize>((lighting.range - offset_bytes) / RecordBytes, 256)),
        seconds <= TintSnapAfter ? 1.0f - std::exp(-seconds / TintFadeConstant) : 1.0f, 1u};
    scheduler.EndRendering();
    const vk::DescriptorBufferInfo state{tint_state->Handle(), 0, 16};
    EffectPass::Mark(8, "volumetric tint");
    scheduler.RecordCrumb(
        {.name = "Resolved directional volumetric tint"},
        [params, lighting, state, pipeline = *tint.pipeline,
         layout = *tint.layout](vk::CommandBuffer cmd) {
            Before(cmd);
            const std::array<vk::WriteDescriptorSet, 2> writes{{
                {.dstBinding = 0, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &lighting},
                {.dstBinding = 1, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &state},
            }};
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params),
                              &params);
            cmd.dispatch(1, 1, 1);
            After(cmd);
        });
    tinted = true;
    if (!tint_reported) {
        tint_reported = true;
        std::printf("Volumetric lighting: resolved primary diffuse RGB, %u region records\n",
                    params.record_count);
    }
}

void VolumetricLight::Scene(VideoCore::ImageId color) {
    if (!ready || failed || !color) {
        return;
    }
    scene = color;
    scene_uid = texture_cache.GetImage(color).image_uid;
}

void VolumetricLight::Composite() {
    const bool has_result = ready;
    const auto color_id = scene;
    const auto uid = scene_uid;
    const bool has_tint = tinted;
    Reset();
    if (!has_result || failed || !color_id) {
        return;
    }
    const auto skip = [this](const char* why) {
        ++skipped_frames;
        if (skipped_frames == 1 || skipped_frames % 1000 == 0) {
            std::printf("Volumetric lighting: frame skipped, %s (%llu so far)\n", why,
                        static_cast<unsigned long long>(skipped_frames));
        }
    };
    if (!has_tint) {
        skip("directional tint draw missing");
        return;
    }
    auto* color_ptr = texture_cache.TryGetImage(color_id, uid);
    if (!color_ptr) {
        skip("HDR scene expired before composite");
        return;
    }
    auto& color = *color_ptr;
    if (color.info.pixel_format != vk::Format::eR16G16B16A16Sfloat) {
        failed = true;
        std::printf("Volumetric lighting: scene color is not RGBA16F; off\n");
        return;
    }
    u32 w = color.info.size.width, h = color.info.size.height;
    const bool reduced = scene_targets.Reduced() && scene_targets.EligibleScene(color);
    if (reduced) {
        w = scene_targets.Size().width;
        h = scene_targets.Size().height;
    }
    if (w != depth_width || h != depth_height) {
        if (skipped_frames == 0 || (skipped_frames + 1) % 1000 == 0) {
            std::printf("Volumetric lighting: scene %ux%u, shadow viewport %ux%u\n", w, h,
                        depth_width, depth_height);
        }
        skip("scene and shadow viewport sizes differ");
        return;
    }
    scheduler.EndRendering();
    vk::ImageView target_view{};
    if (reduced) {
        VideoCore::ImageViewInfo info;
        info.format = color.info.pixel_format;
        const auto proxy = scene_targets.Read(
            color_id, info, Compute,
            vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
        if (!(proxy.usage & vk::ImageUsageFlagBits::eStorage)) {
            failed = true;
            std::printf("Volumetric lighting: scene proxy lacks storage support; off\n");
            return;
        }
        target_view = proxy.view;
    } else {
        if (!(color.usage_flags & vk::ImageUsageFlagBits::eStorage)) {
            failed = true;
            std::printf("Volumetric lighting: scene lacks storage support; off\n");
            return;
        }
        const auto device = instance.GetDevice();
        target_view = Check<"create volumetric scene view">(device.createImageView({
            .image = color.GetImage(),
            .viewType = vk::ImageViewType::e2D,
            .format = color.info.pixel_format,
            .subresourceRange = ColorRange,
        }));
        scheduler.DeferOperation([device, target_view] { device.destroyImageView(target_view); });
        runtime.Transit(&color, vk::ImageLayout::eGeneral, Compute,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
        runtime.FlushBarriers();
    }
    const vk::DescriptorImageInfo raw{*sampler, *fog_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo filtered{{}, *filtered_view, vk::ImageLayout::eGeneral};
    EffectPass::Mark(10, "volumetric filter");
    scheduler.RecordCrumb(
        {.name = "Directional volumetric filter"},
        [raw, filtered, image = vk::Image(filtered_fog), half_w = width, half_h = height,
         pipeline = *filter.pipeline, layout = *filter.layout](vk::CommandBuffer cmd) {
            Before(cmd);
            const auto barrier = Fresh(image, Compute, vk::AccessFlagBits2::eShaderWrite);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
            const std::array<vk::WriteDescriptorSet, 2> writes{{
                {.dstBinding = 0, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &raw},
                {.dstBinding = 1, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &filtered},
            }};
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            cmd.dispatch((half_w + 7) / 8, (half_h + 7) / 8, 1);
            After(cmd);
        });
    const vk::DescriptorImageInfo fi{*sampler, *filtered_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo di{*sampler, *depth_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo out{{}, target_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo repaired{*sampler, *repair_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo points{*sampler, *point_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorBufferInfo state{tint_state->Handle(), 0, 16};
    if (!composite_reported) {
        composite_reported = true;
        std::printf("Volumetric lighting: composite into %ux%u HDR scene at HDR post\n", w, h);
        std::fflush(stdout);
    }
    EffectPass::Mark(11, "volumetric composite");
    scheduler.RecordCrumb(
        {.name = "Directional volumetric composite"},
        [fi, di, out, repaired, points, state, w, h, pipeline = *composite.pipeline,
         layout = *composite.layout](vk::CommandBuffer cmd) {
            Before(cmd);
            const std::array<vk::WriteDescriptorSet, 6> writes{{
                {.dstBinding = 0, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &fi},
                {.dstBinding = 1, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &di},
                {.dstBinding = 2, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &out},
                {.dstBinding = 3, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &state},
                {.dstBinding = 4, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                 .pImageInfo = &repaired},
                {.dstBinding = 5, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                 .pImageInfo = &points},
            }};
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            cmd.dispatch((w + 7) / 8, (h + 7) / 8, 1);
            After(cmd);
        });
}

} // namespace Vulkan
