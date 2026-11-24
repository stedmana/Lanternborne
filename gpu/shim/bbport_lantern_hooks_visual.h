// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: graphics, camera and gameplay options ported from Lantern Engine (gpu/shim/engine/graphics.cpp, camera.cpp,
// cheats.cpp, input/input.cpp; GPL-3.0-or-later) as native hook slots and data writes (bbport_lantern_hooks_visual.cpp).
#pragma once

#include <cstdint>

namespace BbLanternVisual {
/// At load, before the game runs (bbgpu_patch_image, after BbLanternHooks): reads the options (bbport.ini, BB_* overrides)
/// and sets the slots and data they need. With every option at the game's own value nothing is installed.
void PatchImage(unsigned char* image, std::uint64_t size);
} // namespace BbLanternVisual
