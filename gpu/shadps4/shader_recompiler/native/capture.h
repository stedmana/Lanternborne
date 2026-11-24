// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S2-F14, first part): shader states. Each shader permutation compiled into
// the cache can keep its compile inputs beside it in the cache folder ("<pgm_hash>_<perm>.bbs", as
// its SPIR-V), in Lantern's capture format, so that a later tool can recompile the cache or build
// a per-vendor catalog without the game. Lantern's BB_SHADER_CAPTURE and its shader lab are not
// ported. Off unless BB_SHADER_STATES=1.
#pragma once

#include <span>
#include "common/types.h"

namespace Shader {
struct Info;
struct RuntimeInfo;
} // namespace Shader

namespace Shader::Native {

/// The state file's layout (little endian), followed by RuntimeInfo (runtime_info_size bytes),
/// the user data (user_data_count dwords), the code (code_dwords), the fetch shader's code
/// (fetch_dwords; its address is user data dwords fetch_sgpr and fetch_sgpr + 1) and the flattened
/// user data the resource table walker read from the game's memory (flat_dwords). Then the
/// vertex attributes' V#s the compile reads through table pointers in the user data: a u32 count,
/// then CaptureSharps. Then the tessellation constants hull and domain shaders read while they
/// compile (CaptureTess, then its bytes; size 0 for other shaders). A geometry shader's state
/// ends with the copy shader its compile reads (RuntimeInfo's hw.gs.vs_copy): its dwords, then
/// their count and CopyTrailerMagic, read from the end of the file. Same as Lantern's version 5.
struct CaptureHeader {
    char magic[4];
    u32 version;
    u32 hw_stage;
    u32 sw_stage;
    u64 hash;
    u32 runtime_info_size;
    u32 user_data_count;
    u32 code_dwords;
    u32 fetch_dwords;
    u32 fetch_sgpr;
    u32 flat_dwords;
};
inline constexpr char CaptureMagic[4] = {'B', 'B', 'S', '1'};
inline constexpr u32 CaptureVersion = 5;
inline constexpr u32 CopyTrailerMagic = 0x50435356; // "VSCP"

struct CaptureSharp {
    u32 sgpr_base;
    u32 dword_offset;
    u32 words[4];
};

/// The tessellation constants' V# (its table pointer's SGPR) and the size of the constants that
/// follow.
struct CaptureTess {
    u32 size;
    u32 sgpr_base;
    u32 dword_offset;
    u32 words[4];
};

inline constexpr const char* StateExtension = ".bbs";
/// Whether BB_SHADER_STATES=1 (read once). Off by default on Android: nothing reads the files yet.
bool StatesEnabled();

/// Keeps the compile inputs of this program's permutation `perm_idx` if the cache folder has none
/// yet (once per session per permutation). Call it where the shader compiles: it reads the same
/// guest memory as the compile (fetch shader, tessellation constants). The file is written on a
/// thread of its own. Thread safe.
void StoreState(const Info& info, const RuntimeInfo& runtime_info, std::span<const u32> code,
                size_t perm_idx);

} // namespace Shader::Native
