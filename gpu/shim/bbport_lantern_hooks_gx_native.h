// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's GX native path (gpu/shim/engine/gx_*, S3-32 / S1-F76), the hooks into the game's GX library
// (FromSoftware's Direct3D 11-shaped layer over Gnm), as native hook slots of the recompiled units (bbport_hook_sites.h).
// Their catalog is tools/recomp/variants/hooks-gx-native.txt. Every part has its own switch and is off by default on
// Android (Lantern measured no FPS gain yet); see bbport_lantern_hooks_gx_native.cpp.
#pragma once

#include <cstdint>

namespace BbLanternGx {
/// Installs the GX hooks asked for (at load, from bbgpu_patch_image, before the game runs). Each site is checked byte
/// for byte against the 1.09 eboot first; without a slot (an older libbbaot.so) the part stays off with a log line.
void PatchImage(unsigned char* image, std::uint64_t size);
} // namespace BbLanternGx
