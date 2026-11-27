// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>

#include "common/types.h"

namespace Shader {

/// bbport: BB_FS_CONTRACT=0 keeps every float add, multiply and fma of a pixel shader unfused
/// (Profile::fragment_exact_fp); unset or 1: the driver may fuse them (the default, as in Lantern
/// Engine).
inline bool FragmentExactFpDefault() {
    static const bool exact = [] {
        const char* v = std::getenv("BB_FS_CONTRACT");
        return v != nullptr && v[0] == '0';
    }();
    return exact;
}

/// bbport (shadercg): BB_MOTION_VS_LITE=1 emits the object-motion vertex epilogue with one aligned
/// vec4 store instead of four atomic exchanges and with 32-bit index arithmetic (identical bits
/// written and read; the draws of one vertex all store the same position). Default off until
/// measured; read from the environment so the profile the shader cache is checked against sees it.
inline bool MotionVsLiteDefault() {
    static const bool lite = [] {
        const char* v = std::getenv("BB_MOTION_VS_LITE");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    return lite;
}

struct Profile {
    u32 max_viewport_width{};
    u32 max_viewport_height{};
    u32 max_shared_memory_size{};
    u32 supported_spirv{0x00010000};
    u32 subgroup_size{};
    u32 sparse_page_shift{};
    bool support_int8{};
    bool support_int16{};
    bool support_int64{};
    bool support_float16{};
    bool support_float64{};
    bool supports_denorm_behavior_independence{};
    bool supports_rounding_mode_independence{};
    bool support_fp16_denorm_preserve{};
    bool support_fp16_denorm_flush{};
    bool support_fp16_round_to_zero{};
    bool support_fp32_denorm_preserve{};
    bool support_fp32_denorm_flush{};
    bool support_fp32_round_to_zero{};
    bool support_fp64_denorm_preserve{};
    bool support_fp64_denorm_flush{};
    bool support_fp64_round_to_zero{};
    bool support_fp16_signed_zero_inf_nan_preserve{};
    bool support_fp32_signed_zero_inf_nan_preserve{};
    bool support_fp64_signed_zero_inf_nan_preserve{};
    bool supports_image_load_store_lod{};
    bool supports_native_cube_calc{};
    bool supports_trinary_minmax{};
    bool supports_buffer_fp32_atomic_min_max{};
    bool supports_image_fp32_atomic_min_max{};
    bool supports_buffer_int64_atomics{};
    bool supports_shared_int64_atomics{};
    bool supports_workgroup_explicit_memory_layout{};
    bool supports_amd_shader_explicit_vertex_parameter{};
    bool supports_fragment_shader_barycentric{};
    bool supports_shader_subgroup_clock{};
    bool has_broken_spirv_clamp{};
    bool lower_left_origin_mode{};
    bool needs_manual_interpolation{};
    /// bbport: NVIDIA without fragment shader barycentrics (Pascal and older).
    bool needs_integer_interpolation_fix{};
    bool needs_lds_barriers{};
    bool needs_buffer_offsets{};
    bool needs_unorm_fixup{};
    bool needs_clip_distance_emulation{};
    bool supports_shader_stencil_export{};
    /// bbport BB_LAYER_MEMORY: guest buffers of IsPagedBuffer size go through the page table.
    bool paged_buffers{};
    /// bbport: the game's buffer copy compute shader (its GCN program hash, from the game's profile;
    /// 0 = none): its paged stores go through to the game's memory as well.
    u64 buffer_copy_shader_hash{};
    /// bbport: the output's aspect ratio is not 16:9 (BbDisplay): vertex shaders snap the UI's
    /// full-screen fills to the output's corners (EmitUiEdgeStretch, push constant motion_param).
    bool ui_edge_stretch{};
    /// bbport: every float add, multiply and fma of a pixel shader keeps NoContraction, as GCN's
    /// unfused v_mad_f32 computes it (BB_FS_CONTRACT=0). By default a pixel shader's are left to
    /// the driver to fuse (ir3: mad.f32 instead of mul.f + add.f; Lantern Engine measured 10% less
    /// pixel-shader code on NVIDIA); results differ in the last bit at most, and a shader that
    /// writes depth keeps them (from Lantern Engine). Its default comes from the environment so
    /// the pipeline cache's profile check sees the switch (a change rebuilds the cache); false,
    /// the default, keeps the byte (padding before this field, normally zero) of older caches.
    bool fragment_exact_fp = FragmentExactFpDefault();
    // bbport (Lantern S2-F8, native shaders): the fields below fill the padding after the bytes
    // above (sizeof(Profile) unchanged; zero, their defaults, keeps older caches' profile). They
    // are part of the profile the shader cache is checked against: a change rebuilds it.
    /// Guest constant buffers the shader only reads with scalar constant loads (s_buffer_load)
    /// are uniform buffers instead of storage buffers (BB_NATIVE_SHADERS=1). Adreno's ir3 reads
    /// them through its constant path (ldc, or the const file when the offsets are constant).
    bool uniform_constant_buffers{};
    /// Those uniform buffers are arrays of dwords (std430, uniformBufferStandardLayout) instead
    /// of uvec4s: a constant is one load at its own address (BB_UBO_DWORDS=0 keeps uvec4s).
    bool uniform_dword_layout{};
    /// And they are bound at the V#'s exact address (the rasterizer copies those it cannot bind
    /// there), so a constant index stays constant. Off unless BB_UBO_EXACT=1, and never on a
    /// tiler (Adreno): the GPU copies of GPU-written constants end render passes.
    bool uniform_exact_base{};
    /// Logical stages (a bit per SwStage) whose constant buffers stay storage buffers
    /// (BB_UBO_STAGES lists the stages that take uniform buffers; unset: all).
    u8 uniform_stage_skip{};
    /// The flattened user data stays a storage buffer (BB_UBO_FLATBUF=0).
    bool flatbuf_storage{};
    /// bbport (Lantern S2-F10): a pixel shader drawn with DB_SHADER_CONTROL.DEPTH_BEFORE_SHADER
    /// runs after the depth and stencil tests, as on the console (EarlyFragmentTests). Off unless
    /// BB_EARLY_Z=1 (Lantern measured it slower on NVIDIA; unmeasured on Adreno).
    bool early_fragment_tests{};
    /// bbport (shadercg): BB_MOTION_VS_LITE, see MotionVsLiteDefault.
    bool motion_vs_lite = MotionVsLiteDefault();

    bool operator==(const Profile&) const = default;
};

} // namespace Shader
