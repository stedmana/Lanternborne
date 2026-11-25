// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the hooks of Lantern Engine's GX stage 5 that the GX native path's own file (bbport_lantern_hooks_gx_native.cpp:
// the draw methods and Gnm writers the records ride on) does not hold: today GX's bind (S3-32, gx_draws.cpp / gx_records.cpp),
// as a native hook slot (bbport_hook_sites.h). Their catalog is tools/recomp/variants/hooks-gx5.txt. Off by default.
#pragma once

#include <cstdint>

namespace BbLanternGx5 {
/// Installs the stage 5 hooks asked for (BB_GX_NATIVE, BB_GX_DRAWS; at load, from bbgpu_patch_image, after
/// BbLanternGx::PatchImage has started the records). Each site is checked byte for byte against the 1.09 eboot first;
/// without a slot (an older libbbaot.so) the part stays off with a log line.
void PatchImage(unsigned char* image, std::uint64_t size);
} // namespace BbLanternGx5
