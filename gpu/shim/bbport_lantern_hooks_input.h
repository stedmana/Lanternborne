// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: input hooks in the game's own code ported from Lantern Engine (gpu/shim/input/mouse_camera.cpp,
// GPL-3.0-or-later), as native hook slots of the recompiled units (bbport_hook_sites.h; the catalog lines are
// tools/recomp/variants/hooks-input.txt). Without a slot at a site (a libbbaot.so made by an older Rebuild Tool) a hook
// is not installed and the game runs as before (one log line says so).
#pragma once

#include <cstdint>

namespace BbInputHooks {
/// Installs the hooks (at load, before the game runs: bbgpu_patch_image). Each site is checked byte for byte against the
/// 1.09 eboot first.
void PatchImage(unsigned char* image, std::uint64_t size);
} // namespace BbInputHooks
