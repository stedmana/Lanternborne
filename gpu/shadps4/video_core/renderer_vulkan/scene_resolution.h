// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>

namespace Vulkan::SceneResolution {
struct Size {
    uint32_t width = 1920, height = 1080;
    bool operator==(const Size&) const = default;
};
/// Lantern Engine (S1-F53): the size of the game's own targets, which every scene proxy is
/// measured against. 1920x1080 as the game allocates them; with BB_EARLY_UPSCALE the game is
/// patched to the output's size and the upscaler sets it once at start (before any SceneTargets
/// use), so it does not change while the game runs.
inline Size& Native() {
    static Size native{};
    return native;
}
/// Lantern Engine: `scale` is output / render, any ratio from 1 to 4 (Potato is 4).
inline Size ForScale(double scale, Size output = {}) {
    // Multiples of 4: even for half-resolution effects, and the game pads its targets to 4 (an
    // undrawn column at the right edge otherwise).
    scale = std::clamp(scale, 1.0, 4.0);
    return {uint32_t(std::max(1l, std::lround(output.width / scale / 4)) * 4),
            uint32_t(std::max(1l, std::lround(output.height / scale / 4)) * 4)};
}
inline Size ForPreset(int preset, Size output = {}) {
    constexpr std::array<double, 6> scales{1.0, 1.5, 1.7, 2.0, 3.0, 4.0}; // the last: Potato
    return ForScale(scales[std::clamp(preset, 0, 5)], output);
}
constexpr uint32_t Pack(Size size) { return size.width | (size.height << 16); }
constexpr Size Unpack(uint32_t packed) {
    return packed ? Size{packed & 65535u, packed >> 16} : Size{};
}
// A proxy and the guest-size image hold the same logical surface. Native shader reads
// need a resolve after proxy writes; native writes invalidate the cached proxy.
struct Coherence {
    bool valid = false, dirty = false;
    void ProxyWrite() { valid = dirty = true; }
    void CopiedToProxy() { valid = true; dirty = false; }
    void Resolved() { dirty = false; }
    void NativeWrite() { valid = dirty = false; }
};
} // namespace Vulkan::SceneResolution
