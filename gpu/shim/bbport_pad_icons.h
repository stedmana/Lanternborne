// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Xbox-layout button icons (Lantern Engine gpu/shim/engine/key_prompts.cpp, the pad part; S3-16). The game's
// button icons (32x32 BC7 textures, 0x400 bytes) and the three prompts of its HUD sheet (1024x512 BC7) are found by hash
// when the texture cache uploads them, and redrawn as Xbox pad glyphs (lantern_keycap_art.cpp) before the upload: A B X Y,
// LB RB LT RT, LS RS, Menu (Options) and View (the touchpad's left side, the Select button). The d-pad and stick icons are
// the same on both layouts and stay. Off by default: BB_PAD_ICONS=xbox turns it on (the app's Controls -> "Button
// icons", applied at the next start). The icons follow the pad's default buttons, not Remap buttons.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace BbPadIcons {
/// The game's bytes of a texture being uploaded (in its tiling, `size` bytes, one level of `width` x `height`, BC7):
/// true and `out` = the bytes with Xbox glyphs drawn in when it is one of the button textures and the icons are on.
bool Replace(const std::uint8_t* guest, std::size_t size, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out);
} // namespace BbPadIcons
