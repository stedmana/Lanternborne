// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: direct camera input ported from Lantern Engine (gpu/shim/input/mouse_camera.cpp, mouse_turn.h; GPL-3.0-or-later)
// as native hook slots of the recompiled units (bbport_hook_sites.h; catalog tools/recomp/variants/hooks-input.txt).
// Lantern writes jumps into the game's code; here nothing is written: each hook is a slot callback.
//
// Lantern turns the follow camera by the mouse; on Android the app turns it by a touch drag, the gyroscope or a
// captured mouse (PadBridge/TouchControllerOverlay: the app converts those to degrees, with its own sensitivity and
// inversion, and sends running totals in the pad file; runtime_pad.c passes the change to bbgpu_camera_turn).
// - The follow camera's update (0x143ac60, entry): takes the degrees gathered since the last update.
// - Its free-camera store (0x143ce54: vmovss [r13+0x140], xmm0 = pitch; vextractps [r13+0x144], xmm1, 1 = yaw): the slot
//   does both stores, then, when the stick does not turn the camera this update (xmm10's lanes 0 and 1 are zero), adds
//   the degrees to pitch and yaw (pitch kept within the camera's own limits at +0x1f0 .. +0x1ec, yaw wrapped to
//   -pi .. pi), marks the update as one with input ([rbp-0x3c4] = 1, as a stick turn does: the game then waits before
//   recentring) and continues after the two stores (0x143ce67) with xmm0 = the new pitch. With no degrees pending the
//   slot does exactly what the two instructions do.
// - Lock-on: the locked camera never reaches that store, so a drag does not turn it. As Lantern's mouse does, a fast
//   flick while locked on switches the target: bbgpu_camera_flick gives runtime_pad.c a short right-stick push (80 ms)
//   in the flick's direction. The two fast-turn exits (0x143f9bc, 0x143fabf: the free camera's quick turn, which jumps
//   past the store) are observed only, so a quick turn is not taken for lock-on.
// - The game's auto-rotation (the camera swinging behind a running hunter: stores at 0x143c6e8, 0x143c984, 0x143dde6) is
//   held for 1.5 s after a direct turn of the free camera (Lantern holds it while the mouse is in use), so it does not
//   fight the finger or the gyroscope; BB_CAMERA_HOLD_AUTO=0 keeps the game's.
// Nothing changes until the app sends degrees: its direct camera settings are off by default. BB_DIRECT_CAMERA=0 does
// not install the hooks at all.
#include "bbport_lantern_hooks_input.h"
#include "bbport_hook_sites.h"
#include "../bbgpu.h"
#include "../../src/guest_cpu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace BbInputHooks {
namespace {
using u64 = std::uint64_t;
using u8 = std::uint8_t;
using Clock = std::chrono::steady_clock;

u64 image_base = 0;
u64 image_size = 0;

/// A pointer the game could hold: non-null, 4-byte aligned, below 1 TiB (the guest's pointers fit in 40 bits).
bool Plausible(u64 p) {
    return p >= 0x10000 && p < (u64(1) << 40) && (p & 3) == 0;
}
template <typename T> T Load(u64 at) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof(v));
    return v;
}
template <typename T> void Store(u64 at, T v) {
    std::memcpy(reinterpret_cast<void*>(at), &v, sizeof(v));
}
template <std::size_t N> bool Matches(u64 offset, const std::array<u8, N>& code) {
    return offset + N <= image_size && std::memcmp(reinterpret_cast<const void*>(image_base + offset), code.data(), N) == 0;
}
bool Off(const char* env) {
    const char* v = std::getenv(env);
    return v && v[0] == '0';
}
float Lane(const GuestRegsEx* r, int reg, int lane) {
    float v;
    std::memcpy(&v, &r->ymm[reg][lane * 4], 4);
    return v;
}
void SetLane(GuestRegsEx* r, int reg, int lane, float v) {
    std::memcpy(&r->ymm[reg][lane * 4], &v, 4);
}

namespace Camera {
/// The follow camera's update: push rbp; mov rbp, rsp; push r15 .. rbx; sub rsp, 0x3d8 (Lantern hook_entries.h).
constexpr u64 Update = 0x143ac60;
constexpr std::array<u8, 20> UpdateEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                            0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xd8, 0x03, 0x00, 0x00};
/// vmovss [r13+0x140], xmm0; vextractps [r13+0x144], xmm1, 1; then mov eax, [rbp-0x3c4]; test al, al (had input).
constexpr u64 FreeStore = 0x143ce54, AfterStore = 0x143ce67;
constexpr std::array<u8, 27> FreeStoreCode = {0xc4, 0xc1, 0x7a, 0x11, 0x85, 0x40, 0x01, 0x00, 0x00, 0xc4, 0xc3, 0x79, 0x17, 0x8d,
                                              0x44, 0x01, 0x00, 0x00, 0x01, 0x8b, 0x85, 0x3c, 0xfc, 0xff, 0xff, 0x84, 0xc0};
constexpr std::size_t FreeStoreLength = 19;
constexpr u64 HadInput = 0x3c4; ///< below rbp
/// The fast turn's exits: vmovss [r13+0x140], xmm0; jmp 0x143ce67.
constexpr u64 FastTurnA = 0x143f9bc, FastTurnB = 0x143fabf;
constexpr std::array<u8, 14> FastTurnACode = {0xc4, 0xc1, 0x7a, 0x11, 0x85, 0x40, 0x01, 0x00, 0x00, 0xe9, 0x9d, 0xd4, 0xff, 0xff};
constexpr std::array<u8, 14> FastTurnBCode = {0xc4, 0xc1, 0x7a, 0x11, 0x85, 0x40, 0x01, 0x00, 0x00, 0xe9, 0x9a, 0xd3, 0xff, 0xff};
constexpr std::size_t StoreLength = 9;
/// The camera's pitch and yaw (radians) and the pitch limits.
constexpr u64 Pitch = 0x140, Yaw = 0x144, Highest = 0x1ec, Lowest = 0x1f0;
/// Auto-rotation stores (Lantern's kAutoRotation entries that the mouse holds): each is a 9-byte vmovss to the camera.
struct AutoStore {
    u64 at;
    std::array<u8, 9> code;
};
constexpr AutoStore AutoStores[] = {
    {0x143c6e8, {0xc4, 0xc1, 0x7a, 0x11, 0x85, 0x44, 0x01, 0x00, 0x00}}, // yaw
    {0x143c984, {0xc4, 0xc1, 0x7a, 0x11, 0x8d, 0x30, 0x01, 0x00, 0x00}}, // +0x130
    {0x143dde6, {0xc4, 0xc1, 0x7a, 0x11, 0x85, 0x94, 0x02, 0x00, 0x00}}, // +0x294
};
constexpr auto HoldFor = std::chrono::milliseconds(1500);

/// Lantern's flick: degrees a second (its 3000 and 1500 counts a second at its default 0.25 degrees a count).
constexpr float FlickRate = 750.0f, FlickRearmRate = 375.0f, FlickCooldown = 0.5f;
constexpr auto FlickShown = std::chrono::milliseconds(80);
/// A change larger than this in one read is not a turn (the app restarted its totals, or a glitch).
constexpr float MaxStep = 180.0f;

bool installed = false;
bool hold_auto = true;

std::mutex counts_mutex;
float count_right = 0, count_down = 0; ///< degrees since the last camera update (bbgpu_camera_turn)

// The game's main thread (the camera update and its stores):
float update_right = 0, update_down = 0; ///< taken at the update, used by the store of the same update
bool free_last_update = true;
std::atomic<bool> free_ran{false};
std::atomic<bool> last_update_free{false};
std::atomic<Clock::rep> last_turn{0}; ///< when the free camera last turned (Clock ticks; 0: never)

std::mutex flick_mutex;
float flick_right = 0, flick_down = 0;
unsigned flick_updates = 0;
// bbgpu_camera_flick (the pad's reader):
Clock::time_point last_read{};
float cooldown = 0;
float shown_x = 0, shown_y = 0;
Clock::time_point shown_until{};

std::atomic<unsigned> turns{0}, flicks{0}, free_changes{0};

/// At the camera's update: the degrees gathered since the last one are this update's.
std::uint32_t OnUpdate(void*, GuestRegsEx*) {
    {
        std::lock_guard<std::mutex> lock(counts_mutex);
        update_right = count_right;
        update_down = count_down;
        count_right = count_down = 0;
    }
    const bool free = free_ran.exchange(false, std::memory_order_relaxed);
    last_update_free.store(free, std::memory_order_relaxed);
    if (!free) {
        std::lock_guard<std::mutex> lock(flick_mutex);
        flick_right += update_right;
        flick_down += update_down;
        ++flick_updates;
    }
    static unsigned updates = 0;
    if (++updates > 2 && free != free_last_update && free_changes.fetch_add(1, std::memory_order_relaxed) < 8) {
        std::printf("Direct camera: the free camera %s\n", free ? "is back" : "stopped (locked on, or the game turns it)");
    }
    free_last_update = free;
    return GUEST_HOOK_CONTINUE;
}

/// Lantern's MouseTurn::Turn with degrees: pitch kept within [lowest, highest], yaw wrapped to -pi .. pi.
bool Turn(float right, float down, float& pitch, float& yaw, float lowest, float highest) {
    if (right == 0.0f && down == 0.0f) return false;
    constexpr float RadiansPerDegree = 0.0174532924f;
    constexpr float Pi = 3.14159274f;
    pitch += down * RadiansPerDegree;
    pitch = pitch < lowest ? lowest : std::min(highest, pitch);
    yaw += right * RadiansPerDegree;
    for (int i = 0; i < 64 && yaw > Pi; ++i) yaw -= 2 * Pi;
    for (int i = 0; i < 64 && yaw < -Pi; ++i) yaw += 2 * Pi;
    return true;
}

/// At the free camera's two stores (r13: the camera; xmm0 lane 0: pitch; xmm1 lane 1: yaw; xmm10: the stick's turn).
std::uint32_t OnFreeStore(void*, GuestRegsEx* r) {
    const u64 camera = r->gpr[GUEST_R13];
    if (!Plausible(camera)) return GUEST_HOOK_CONTINUE; // the game's own instructions
    float pitch = Lane(r, 0, 0), yaw = Lane(r, 1, 1);
    Store<float>(camera + Pitch, pitch);
    Store<float>(camera + Yaw, yaw);
    free_ran.store(true, std::memory_order_relaxed);
    r->rip = image_base + AfterStore;
    if (update_right == 0.0f && update_down == 0.0f) return GUEST_HOOK_JUMP;
    if (Lane(r, 10, 0) != 0.0f || Lane(r, 10, 1) != 0.0f) return GUEST_HOOK_JUMP; // the stick turns it: as Lantern, the stick wins
    const float highest = Load<float>(camera + Highest), lowest = Load<float>(camera + Lowest);
    if (!(lowest <= highest) || !std::isfinite(pitch) || !std::isfinite(yaw)) return GUEST_HOOK_JUMP;
    const float was_pitch = pitch, was_yaw = yaw;
    if (!Turn(update_right, update_down, pitch, yaw, lowest, highest)) return GUEST_HOOK_JUMP;
    Store<float>(camera + Pitch, pitch);
    Store<float>(camera + Yaw, yaw);
    Store<u8>(r->gpr[GUEST_RBP] - HadInput, 1);
    SetLane(r, 0, 0, pitch); // xmm0 holds the pitch after the stores (its other lanes are zero there)
    last_turn.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    if (turns.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::printf("Direct camera: first turn, %+.2f,%+.2f degrees: pitch %.4f -> %.4f, yaw %.4f -> %.4f\n", update_right,
                    update_down, was_pitch, pitch, was_yaw, yaw);
    }
    return GUEST_HOOK_JUMP;
}

/// At a fast-turn exit: the free camera ran this update (it jumps past the store).
std::uint32_t OnFastTurn(void*, GuestRegsEx*) {
    free_ran.store(true, std::memory_order_relaxed);
    return GUEST_HOOK_CONTINUE;
}

/// At an auto-rotation store: skipped (continue after it) within 1.5 s of a direct turn of the free camera.
std::uint32_t OnAutoStore(void* context, GuestRegsEx* r) {
    const auto* site = static_cast<const AutoStore*>(context);
    const Clock::rep at = last_turn.load(std::memory_order_relaxed);
    if (at == 0 || !last_update_free.load(std::memory_order_relaxed)) return GUEST_HOOK_CONTINUE;
    if (Clock::now() - Clock::time_point(Clock::duration(at)) > HoldFor) return GUEST_HOOK_CONTINUE;
    r->rip = image_base + site->at + StoreLength;
    return GUEST_HOOK_JUMP;
}

const char* Install(int& no_slot) {
    if (Off("BB_DIRECT_CAMERA")) return "off (BB_DIRECT_CAMERA=0)";
    if (!Matches(Update, UpdateEntry) || !Matches(FreeStore, FreeStoreCode) || !Matches(FastTurnA, FastTurnACode) ||
        !Matches(FastTurnB, FastTurnBCode)) {
        return "off (the game's code there is not 1.09's)";
    }
    const u64 sites[] = {Update, FreeStore, FastTurnA, FastTurnB};
    for (const u64 s : sites) {
        if (!BbHookSites::Available(image_base + s)) {
            ++no_slot;
            return "inactive (no hook slot)";
        }
    }
    // The fast-turn exits first: the free store then never runs without them (a quick turn would count as lock-on).
    if (!BbHookSites::Slot(image_base + FastTurnA, image_base, StoreLength, OnFastTurn, nullptr) ||
        !BbHookSites::Slot(image_base + FastTurnB, image_base, StoreLength, OnFastTurn, nullptr) ||
        !BbHookSites::Slot(image_base + Update, image_base, 6, OnUpdate, nullptr) ||
        !BbHookSites::Slot(image_base + FreeStore, image_base, FreeStoreLength, OnFreeStore, nullptr, {image_base + AfterStore})) {
        return "not installed";
    }
    installed = true;
    hold_auto = !Off("BB_CAMERA_HOLD_AUTO");
    int held = 0;
    if (hold_auto) {
        for (const AutoStore& s : AutoStores) {
            if (!Matches(s.at, s.code) || !BbHookSites::Available(image_base + s.at)) continue;
            if (BbHookSites::Slot(image_base + s.at, image_base, StoreLength, OnAutoStore, const_cast<AutoStore*>(&s),
                                  {image_base + s.at + StoreLength})) {
                ++held;
            }
        }
    }
    static char text[96];
    std::snprintf(text, sizeof(text), "on (auto-rotation held after a turn at %d of 3 stores%s)", held,
                  hold_auto ? "" : ", BB_CAMERA_HOLD_AUTO=0");
    return text;
}

void Add(float right, float down) {
    if (!installed || !std::isfinite(right) || !std::isfinite(down)) return;
    right = std::clamp(right, -MaxStep, MaxStep);
    down = std::clamp(down, -MaxStep, MaxStep);
    std::lock_guard<std::mutex> lock(counts_mutex);
    count_right += right;
    count_down += down;
}

bool Ready() { return installed; }
unsigned Turns() { return turns.load(std::memory_order_relaxed); }

/// Lantern's MouseCamera::Flick, in degrees.
bool Flick(float& x, float& y) {
    if (!installed) return false;
    const Clock::time_point now = Clock::now();
    float dt = last_read == Clock::time_point{} ? 0.0f : std::chrono::duration<float>(now - last_read).count();
    dt = std::min(dt, 0.25f);
    last_read = now;
    float dx, dy;
    unsigned updates;
    {
        std::lock_guard<std::mutex> lock(flick_mutex);
        dx = flick_right;
        dy = flick_down;
        updates = flick_updates;
        flick_right = flick_down = 0;
        flick_updates = 0;
    }
    if (updates && dt > 0) {
        const float distance = std::hypot(dx, dy);
        const float rate = distance / dt;
        cooldown = rate < FlickRearmRate ? 0.0f : std::max(0.0f, cooldown - dt);
        if (cooldown <= 0 && rate > FlickRate && distance > 0) {
            shown_x = dx / distance;
            shown_y = dy / distance;
            shown_until = now + FlickShown;
            cooldown = FlickCooldown;
            if (flicks.fetch_add(1, std::memory_order_relaxed) < 4) {
                std::printf("Direct camera: a flick of %.0f degrees (%.0f a second) switches the lock-on target toward %+.2f,%+.2f\n",
                            distance, rate, shown_x, shown_y);
            }
        }
    }
    if (now >= shown_until) return false;
    x = shown_x;
    y = shown_y;
    return true;
}
} // namespace Camera
} // namespace

void PatchImage(unsigned char* image, std::uint64_t size) {
    image_base = reinterpret_cast<u64>(image);
    image_size = size;
    int no_slot = 0;
    const char* camera = Camera::Install(no_slot);
    std::printf("Lantern input: direct camera %s\n", camera);
    if (no_slot) {
        std::printf("Lantern input: the native code (libbbaot.so) has no hook slot for this; rebuild it with a newer Rebuild Tool "
                    "to turn it on\n");
    }
}
} // namespace BbInputHooks

extern "C" void bbgpu_camera_turn(float right_degrees, float down_degrees) {
    BbInputHooks::Camera::Add(right_degrees, down_degrees);
}

extern "C" int bbgpu_camera_direct_ready(void) {
    return BbInputHooks::Camera::Ready() ? 1 : 0;
}

extern "C" unsigned bbgpu_camera_turns(void) {
    return BbInputHooks::Camera::Turns();
}

extern "C" int bbgpu_camera_flick(float* x, float* y) {
    float fx = 0, fy = 0;
    if (!x || !y || !BbInputHooks::Camera::Flick(fx, fy)) return 0;
    *x = fx;
    *y = fy;
    return 1;
}
