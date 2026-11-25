// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's bottleneck meter, adapted for Android (lantern_meter.h).
#include "lantern_meter.h"

#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "bbport_cpu.h"
#include "bbport_toggles.h"
#include "lantern_ab_flip.h"

namespace Lantern::Meter {
namespace {

// Lantern's rule thresholds (engine/bottleneck_meter.h), shares of the window.
constexpr double kStallShare = 0.25;
constexpr u64 kStallFrameNs = 100'000'000;
constexpr double kCapWaitShare = 0.05;
constexpr double kAtCapRatio = 0.97;
constexpr double kPresentShare = 0.10;
constexpr double kGpuShare = 0.95;
constexpr double kStageBShare = 0.95;
constexpr double kStageAWaitedShare = 0.10;
constexpr double kNearZeroShare = 0.02;
constexpr double kStageBLowShare = 0.90;
constexpr double kMainShare = 0.85;
constexpr double kStageBMainShare = 0.85;

std::atomic<u64> gpu_busy_ns{0};
std::atomic<bool> gpu_seen{false};
std::atomic<void (*)()> gpu_collect{nullptr};
std::atomic<u64> cap_wait_ns{0};
std::atomic<u32> flip_cap{0};
std::atomic<int> main_tid{-1};
std::atomic<const std::atomic<u64>*> stage_b_busy{nullptr};
std::atomic<Stage> verdict{Stage::Unknown};
u64 stall_ns = 0; ///< flip thread only
u64 last_flip_ns = 0;

u64 SteadyNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

/// The thread's running + run-queue time (ns), false when it cannot be read.
bool ThreadWantedNs(int tid, u64& out) {
    if (tid <= 0) {
        return false;
    }
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    char buf[96];
    const ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = 0;
    char* end = nullptr;
    const u64 run = std::strtoull(buf, &end, 10);
    const u64 wait = end ? std::strtoull(end, nullptr, 10) : 0;
    out = run + wait;
    return true;
}

struct Window {
    double window_ns = 0;
    u64 frames = 0;
    double fps = 0;
    u32 cap = 0;
    u64 stall_ns = 0, cap_wait_ns = 0, present_wait_ns = 0;
    bool gpu_known = false;
    u64 gpu_busy_ns = 0;
    bool pipe = false;
    u64 stage_b_busy_ns = 0;
    bool stage_a_known = false;
    u64 stage_a_cpu_ns = 0, stage_a_idle_ns = 0, stage_a_waited_ns = 0, tick_wait_ns = 0;
    bool main_known = false;
    u64 main_ns = 0;
};

Stage Decide(const Window& w) {
    if (w.frames == 0 || w.window_ns <= 0) {
        return Stage::NoFrames;
    }
    const auto share = [&](u64 ns) { return double(ns) / w.window_ns; };
    if (share(w.stall_ns) >= kStallShare) {
        return Stage::Stall;
    }
    const bool at_cap = w.cap && w.fps >= kAtCapRatio * w.cap;
    if (share(w.cap_wait_ns) > kCapWaitShare && at_cap) {
        return Stage::Capped;
    }
    if (share(w.present_wait_ns) > kPresentShare) {
        return Stage::Present;
    }
    if (w.gpu_known && share(w.gpu_busy_ns) >= kGpuShare) {
        return Stage::Gpu;
    }
    const bool b_full = share(w.stage_b_busy_ns) >= kStageBShare;
    const bool a_waits = share(w.stage_a_waited_ns) >= kStageAWaitedShare;
    if (w.pipe && (b_full || a_waits)) {
        return Stage::StageB;
    }
    const bool a_never_waits = share(w.stage_a_waited_ns + w.tick_wait_ns) <= kNearZeroShare;
    const bool b_low = !w.pipe || share(w.stage_b_busy_ns) < kStageBLowShare;
    if (w.stage_a_known && share(w.stage_a_idle_ns) <= kNearZeroShare && a_never_waits && b_low) {
        return Stage::StageA;
    }
    const bool b_below_main = !w.pipe || share(w.stage_b_busy_ns) < kStageBMainShare;
    if (w.main_known && share(w.main_ns) >= kMainShare && b_below_main) {
        return Stage::Main;
    }
    return Stage::Mixed;
}

/// The A/B flip's sides (lantern_ab_flip.h): window averages.
struct Side {
    u32 windows = 0;
    double fps = 0, gpu = 0, main = 0, stage_a = 0, stage_b = 0;
    void Add(const Window& w) {
        const auto share = [&](u64 ns) { return 100.0 * double(ns) / w.window_ns; };
        ++windows;
        fps += w.fps;
        gpu += w.gpu_known ? share(w.gpu_busy_ns) : 0;
        main += w.main_known ? share(w.main_ns) : 0;
        stage_a += w.stage_a_known ? share(w.stage_a_cpu_ns) : 0;
        stage_b += w.pipe ? share(w.stage_b_busy_ns) : 0;
    }
    void Print(const char* name) const {
        const double n = windows ? double(windows) : 1.0;
        std::printf(" %s: %.1f FPS, GPU %.0f%%, main %.0f%%, stage A %.0f%%, stage B %.0f%% (%u windows);",
                    name, fps / n, gpu / n, main / n, stage_a / n, stage_b / n, windows);
    }
};
Side sides[2];

} // namespace

const char* Name(Stage stage) noexcept {
    switch (stage) {
    case Stage::Unknown:
        return "unknown";
    case Stage::NoFrames:
        return "no frames";
    case Stage::Stall:
        return "stalls";
    case Stage::Capped:
        return "the frame limit (cap)";
    case Stage::Present:
        return "present (waits for an earlier frame on the GPU)";
    case Stage::Gpu:
        return "GPU";
    case Stage::StageB:
        return "stage B (draw recording)";
    case Stage::StageA:
        return "stage A (GPU command thread)";
    case Stage::Main:
        return "CPU main (the game's main thread)";
    case Stage::Mixed:
        return "mixed";
    }
    return "?";
}

bool On() noexcept {
    static const bool on = [] {
        const char* stats = std::getenv("BB_FRAME_STATS");
        const char* meter = std::getenv("BB_METER");
        return stats && stats[0] == '1' && !(meter && meter[0] == '0');
    }();
    return on;
}

Stage Verdict() noexcept {
    return verdict.load(std::memory_order_relaxed);
}

void PublishGpuBusy(u64 total_ns) noexcept {
    gpu_busy_ns.store(total_ns, std::memory_order_relaxed);
    gpu_seen.store(true, std::memory_order_release);
}

void SetGpuCollect(void (*collect)()) noexcept {
    gpu_collect.store(collect, std::memory_order_release);
}

void NoteCapWait(u64 ns) noexcept {
    if (ns && On()) {
        cap_wait_ns.fetch_add(ns, std::memory_order_relaxed);
    }
}

void SetFlipCap(u32 fps) noexcept {
    flip_cap.store(fps, std::memory_order_relaxed);
}

u32 FlipCap() noexcept {
    return flip_cap.load(std::memory_order_relaxed);
}

void SetMainTid(int tid) noexcept {
    main_tid.store(tid, std::memory_order_relaxed);
}

void WatchPipe(const std::atomic<u64>* stage_b_busy_cycles) noexcept {
    stage_b_busy.store(stage_b_busy_cycles, std::memory_order_release);
}

void OnFlip() noexcept {
    if (!On()) {
        return;
    }
    const u64 now = SteadyNs();
    if (last_flip_ns && now - last_flip_ns >= kStallFrameNs) {
        stall_ns += now - last_flip_ns;
    }
    last_flip_ns = now;
}

void Report(double window_s, u64 frames) noexcept {
    if (!On()) {
        return;
    }
    // The cumulative inputs' values at the last report.
    static u64 last_gpu = 0, last_present = 0, last_stage_a_cpu = 0, last_b = 0, last_main = 0;
    static bool have_gpu = false, have_stage_a = false, have_b = false, have_main = false;
    static int last_main_tid = -1;
    static const double cycles_per_ns = double(BbCpu::MicrosToCycles(1000000)) / 1e9;

    if (auto* collect = gpu_collect.load(std::memory_order_acquire)) {
        collect();
    }
    const AbFlip::Half side = AbFlip::Current(); // flips happen only at a window's end
    Window w;
    w.window_ns = window_s * 1e9;
    w.frames = frames;
    w.fps = window_s > 0 ? double(frames) / window_s : 0;
    w.cap = flip_cap.load(std::memory_order_relaxed);
    w.stall_ns = stall_ns;
    stall_ns = 0;
    w.cap_wait_ns = cap_wait_ns.exchange(0, std::memory_order_relaxed);
    {
        const u64 present = BbStats::present_wait_ns.load(std::memory_order_relaxed);
        w.present_wait_ns = present >= last_present ? present - last_present : 0;
        last_present = present;
    }
    if (gpu_seen.load(std::memory_order_acquire)) {
        const u64 gpu = gpu_busy_ns.load(std::memory_order_relaxed);
        w.gpu_known = have_gpu && gpu >= last_gpu;
        w.gpu_busy_ns = w.gpu_known ? gpu - last_gpu : 0;
        last_gpu = gpu;
        have_gpu = true;
    }
    if (const auto* busy = stage_b_busy.load(std::memory_order_acquire)) {
        const u64 b = busy->load(std::memory_order_relaxed);
        w.pipe = have_b && b >= last_b;
        w.stage_b_busy_ns = w.pipe ? u64(double(b - last_b) / cycles_per_ns) : 0;
        last_b = b;
        have_b = true;
    }
    // Stage A: these counters are reset by the frame-stats line printed right after this.
    w.stage_a_idle_ns = BbStats::gpu_idle_ns.load(std::memory_order_relaxed);
    w.tick_wait_ns = BbStats::tick_wait_ns.load(std::memory_order_relaxed);
    w.stage_a_waited_ns = BbStats::sync_recording_ns.load(std::memory_order_relaxed);
    if (const int clock = BbStats::gpu_thread_clock.load(); clock != -1) {
        timespec ts{};
        if (clock_gettime(static_cast<clockid_t>(clock), &ts) == 0) {
            const u64 cpu = u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec);
            w.stage_a_known = have_stage_a && cpu >= last_stage_a_cpu;
            w.stage_a_cpu_ns = w.stage_a_known ? cpu - last_stage_a_cpu : 0;
            last_stage_a_cpu = cpu;
            have_stage_a = true;
        }
    }
    {
        const int tid = main_tid.load(std::memory_order_relaxed);
        u64 main = 0;
        if (ThreadWantedNs(tid, main)) {
            w.main_known = have_main && tid == last_main_tid && main >= last_main;
            w.main_ns = w.main_known ? main - last_main : 0;
            last_main = main;
            have_main = true;
            last_main_tid = tid;
        }
    }
    const Stage stage = Decide(w);
    verdict.store(stage, std::memory_order_relaxed);

    const auto pct = [&](u64 ns) { return 100.0 * double(ns) / w.window_ns; };
    char gpu[24], a[64], b[24], main[24];
    std::snprintf(gpu, sizeof(gpu), w.gpu_known ? "%.0f%%" : "?", pct(w.gpu_busy_ns));
    std::snprintf(a, sizeof(a), w.stage_a_known ? "CPU %.0f%%, idle %.0f%%, waited %.0f%%" : "?",
                  pct(w.stage_a_cpu_ns), pct(w.stage_a_idle_ns),
                  pct(w.stage_a_waited_ns + w.tick_wait_ns));
    std::snprintf(b, sizeof(b), w.pipe ? "%.0f%%" : "?", pct(w.stage_b_busy_ns));
    std::snprintf(main, sizeof(main), w.main_known ? "%.0f%%" : "?", pct(w.main_ns));
    std::printf("Limit: %s (%.1f FPS, cap %u; GPU busy %s; stage B busy %s; stage A %s; main %s; "
                "cap wait %.0f%%, present wait %.0f%%, stalls %.0f%%)\n",
                Name(stage), w.fps, w.cap, gpu, b, a, main, pct(w.cap_wait_ns),
                pct(w.present_wait_ns), pct(w.stall_ns));
    if (side != AbFlip::Half::None) {
        sides[side == AbFlip::Half::Before ? 0 : 1].Add(w);
        if (sides[0].windows && sides[1].windows) {
            std::printf("Limit A/B (%s):", AbFlip::Switches());
            sides[0].Print("A");
            sides[1].Print("B");
            std::printf("\n");
        }
        AbFlip::Advance(SteadyNs());
    }
}


bool GpuBusyTotal(u64& ns) noexcept {
    if (!On()) {
        return false;
    }
    if (auto* collect = gpu_collect.load(std::memory_order_acquire)) {
        collect();
    }
    if (!gpu_seen.load(std::memory_order_acquire)) {
        return false;
    }
    ns = gpu_busy_ns.load(std::memory_order_relaxed);
    return true;
}

} // namespace Lantern::Meter
