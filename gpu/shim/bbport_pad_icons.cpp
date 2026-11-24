// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Xbox-layout button icons, the pad part of Lantern Engine gpu/shim/engine/key_prompts.cpp (GPL-3.0-or-later):
// the same icon hashes, HUD sheet blocks and glyphs, with the PlayStation -> Xbox buttons fixed to the Android app's
// default mapping (PadBridge: A cross, B circle, X square, Y triangle, Start options, Select the touchpad's left side).
// Lantern's keyboard keycaps (and its HUD sheet cleaning) are left out.
#include "bbport_pad_icons.h"
#include "lantern_keycap_art.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>

namespace BbPadIcons {
namespace {

constexpr std::size_t IconBytes = 0x400, HudBytes = 0x80000;
constexpr std::uint32_t HudWidth = 1024, HudHeight = 512;
static_assert(IconBytes == Keycap::kBytes);

enum Icon : int {
    kCross, kL1, kL2, kL3, kLeftStick, kDpadDown, kDpadLeftRight, kDpadUp, kDpadUpDown, kDpad,
    kCircle, kR1, kR2, kR3, kRightStick, kSquare, kTriangle, kOptions, kTouchLeft, kTouchRight,
    kIconCount,
};
/// FNV-1a of each 32x32 icon's 0x400 bytes as the game loads them (Lantern key_prompts.cpp).
constexpr std::uint64_t Hashes[kIconCount] = {
    0x2310f7c71b939e0bull, 0xdf0f0104031e5f67ull, 0xfadfdba7de6c76b0ull, 0xd210779fe3f51673ull, 0xcc75c8c3bfbf5b35ull,
    0xce0de7ced6567e92ull, 0x294394b7ad99f129ull, 0xaa338448add2c9f0ull, 0xad221c010b1f4101ull, 0x57d112cbe3da49b1ull,
    0xed95e3b0221d51d1ull, 0x665da1b194608b8aull, 0x73f2b5572f49f886ull, 0xe0848ecdcdd5582dull, 0x03b41e07b779abf7ull,
    0x51f55dd737e72648ull, 0xeb8fef4557aea451ull, 0xadd716f21d77cfdfull, 0xce3869fe20faa939ull, 0x9376eea6c514d1fbull,
};

std::uint64_t Fnv(const void* data, std::size_t size) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (std::size_t i = 0; i < size; ++i) h = (h ^ static_cast<const std::uint8_t*>(data)[i]) * 0x100000001b3ull;
    return h;
}

/// The Xbox glyph for a PlayStation icon; none for the d-pad and sticks (the same on both) and the touchpad's right side
/// (no pad button sends it in the app).
std::optional<int> PadGlyph(int icon) {
    switch (icon) {
    case kCross: return Keycap::PadA;
    case kCircle: return Keycap::PadB;
    case kSquare: return Keycap::PadX;
    case kTriangle: return Keycap::PadY;
    case kL1: return Keycap::PadLB;
    case kR1: return Keycap::PadRB;
    case kL2: return Keycap::PadLT;
    case kR2: return Keycap::PadRT;
    case kL3: return Keycap::PadLS;
    case kR3: return Keycap::PadRS;
    case kOptions: return Keycap::PadMenu;
    case kTouchLeft: return Keycap::PadView;
    default: return std::nullopt;
    }
}

// The HUD sheet: three prompts (Circle, Cross, L3) of 7 x 8 BC7 blocks at block row 30, in the game's tiling (Lantern).
constexpr int Hud = kIconCount;
constexpr std::uint64_t HudHash = 0x08d886c6323fa447ull;
constexpr int HudBlockY = 30, HudBlocksX = 7, HudBlocksY = 8;
constexpr struct {
    Icon icon;
    int block_x;
    int left;
} HudButtons[] = {{kCircle, 165, 1}, {kCross, 173, 2}, {kL3, 181, 2}};
constexpr int HudTop = 3;

std::size_t HudBlock(int bx, int by) {
    const int tile = (by >> 3) * int(HudWidth / 32) + (bx >> 3);
    int morton = 0;
    for (int k = 0; k < 3; ++k) morton |= ((bx >> k) & 1) << (2 * k) | ((by >> k) & 1) << (2 * k + 1);
    return std::size_t(tile * 64 + morton) * 16;
}

std::uint64_t HudPromptsHash(const std::uint8_t* data) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (const auto& button : HudButtons) {
        for (int by = HudBlockY; by < HudBlockY + HudBlocksY; ++by) {
            for (int bx = button.block_x; bx < button.block_x + HudBlocksX; ++bx) {
                const std::uint8_t* b = data + HudBlock(bx, by);
                for (int i = 0; i < 16; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
            }
        }
    }
    return h;
}

std::mutex drawn_mutex;
std::map<int, std::vector<std::uint8_t>> drawn; ///< glyph (+ 100 x (HUD left + 1) for the HUD's) -> BC7 blocks
std::atomic<bool> logged{false};

/// The glyph's BC7 blocks: a whole icon (hud_left < 0), or the HUD prompt's 7 x 8 blocks with a 26-pixel glyph at hud_left.
const std::vector<std::uint8_t>& Drawn(int glyph, int hud_left) {
    const int key = glyph + 100 * (hud_left + 1);
    auto it = drawn.find(key);
    if (it != drawn.end()) return it->second;
    const Keycap::Spec spec{Keycap::Spec::Pad, {}, glyph};
    std::vector<std::uint8_t> out;
    if (hud_left < 0) {
        std::uint8_t rgba[Keycap::kSize * Keycap::kSize * 4];
        Keycap::Draw(spec, rgba);
        out.resize(IconBytes);
        Keycap::Encode(rgba, out.data());
    } else {
        constexpr int size = 26, w = HudBlocksX * 4, h = HudBlocksY * 4;
        std::uint8_t cap[size * size * 4];
        Keycap::Draw(spec, cap, size);
        std::vector<std::uint8_t> region(std::size_t(w) * h * 4, 0);
        for (int y = 0; y < size; ++y) std::memcpy(&region[(std::size_t(y + HudTop) * w + hud_left) * 4], &cap[y * size * 4], size * 4);
        out.resize(std::size_t(HudBlocksX) * HudBlocksY * 16);
        Keycap::EncodeBlocks(region.data(), w, h, out.data());
    }
    return drawn.emplace(key, std::move(out)).first->second;
}

bool On() {
    static const bool on = [] {
        const char* v = std::getenv("BB_PAD_ICONS");
        const bool xbox = v && std::strcmp(v, "xbox") == 0;
        std::printf("Button icons: %s\n", xbox ? "Xbox (BB_PAD_ICONS=xbox)" : "the game's (PlayStation)");
        return xbox;
    }();
    return on;
}

int Identify(const std::uint8_t* data, std::size_t size, std::uint32_t width, std::uint32_t height) {
    if (size == IconBytes && width == 32 && height == 32) {
        const std::uint64_t hash = Fnv(data, size);
        for (int icon = 0; icon < kIconCount; ++icon) if (Hashes[icon] == hash) return icon;
    } else if (size == HudBytes && width == HudWidth && height == HudHeight && HudPromptsHash(data) == HudHash) {
        return Hud;
    }
    return -1;
}
} // namespace

bool Replace(const std::uint8_t* guest, std::size_t size, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out) {
    if (!guest || !((size == IconBytes && width == 32) || (size == HudBytes && width == HudWidth)) || !On()) return false;
    const int texture = Identify(guest, size, width, height);
    if (texture < 0 || (texture != Hud && !PadGlyph(texture))) return false;
    if (!logged.exchange(true)) std::printf("Button icons: the game's button icons found: drawn as Xbox buttons\n");
    std::lock_guard<std::mutex> lock(drawn_mutex);
    out.assign(guest, guest + size);
    if (texture != Hud) {
        std::memcpy(out.data(), Drawn(*PadGlyph(texture), -1).data(), IconBytes);
        return true;
    }
    for (const auto& button : HudButtons) {
        const std::optional<int> glyph = PadGlyph(button.icon);
        if (!glyph) continue;
        const std::uint8_t* blocks = Drawn(*glyph, button.left).data();
        for (int by = 0; by < HudBlocksY; ++by) {
            for (int bx = 0; bx < HudBlocksX; ++bx) {
                std::memcpy(out.data() + HudBlock(button.block_x + bx, HudBlockY + by), blocks, 16);
                blocks += 16;
            }
        }
    }
    return true;
}
} // namespace BbPadIcons
