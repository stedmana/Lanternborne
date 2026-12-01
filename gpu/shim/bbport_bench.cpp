// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the in-game benchmark (bbport_bench.h; analysis/progress/bench.md). Two scripted parts and one measurement:
//
//  * BB_BENCH_CAM=record:<file> / play:<file>. The game's camera director (update at image +0x15715f0, the site BBSC's
//    cinematic camera hooks too; its render camera is at director +0x10, its debug free camera at +0xD0, +0xC4 != 0 makes
//    the update copy the debug camera over the render camera, bloodborne_re.cpp "Cinematic camera") is hooked as a native
//    hook slot. Recording samples the render camera (world matrix at +0x10, field of view at +0x50) with a time; playback
//    writes the debug camera from the path by TIME (so the flythrough is the same at any frame rate), BB_BENCH_LAPS times.
//  * BB_BENCH_INPUT=record:<file> / play:<file>: the pad layer (src/runtime_pad.c, bbgpu_bench_pad) records the state the
//    game is handed, and replays it by time after the camera laps (the boss segment).
//  * Each lap, and the input segment, is a measuring window: the flip thread (OnFlip) collects the frame times and prints
//    one "bench: summary" line (frame rate, 1 % low, frame time spread, GPU busy share of the bottleneck meter).
//
//  * BB_BENCH_STOPS=record:<file> / play:<file> (docs/BENCH_NOCLIP_PLAN.md): places in the map, the same every run. Recording: fly
//    the game's free camera, hold L3 + Triangle for 0.5 s and the hunter is warped to the camera (the game's own teleport,
//    the PlayerIns vtable +0x5F8 BBSC uses for its join teleport), the free camera is switched off again and the hunter's
//    landing spot is written down as a stop; L3 + R3 saves the stops. Playback, per stop: warp, BB_BENCH_SETTLE_S of neutral
//    controller (not measured), then a BB_BENCH_STOP_S measuring window "stopN" with only the right stick held sideways
//    (BB_BENCH_ORBIT: the camera is turned directly at BB_BENCH_ORBIT_DPS through the direct camera hooks, else by the stick at BB_BENCH_ORBIT_RX), so the game camera orbits the standing hunter; BB_BENCH_LAPS repeats the list. BB_BENCH_AUTOSTART=1 starts a playback by itself once the world is loaded.
//  Each window also averages the kernel GPU driver's busy share and clock (KgslSampler).
//
// Log lines for automation: "bench: lap N start", "bench: lap N end", "bench: summary window=lapN ...", "bench: input
// start", "bench: input end", "bench: summary window=input ...", "bench: stop N/M lap L warp ...", "bench: summary
// window=stopN ...", "bench: done".
// Nothing is installed and nothing costs anything unless BB_BENCH_CAM, BB_BENCH_INPUT or BB_BENCH_STOPS is set.
#include "bbport_bench.h"
#include "bbport_bench_path.h"
#include "bbport_guest_call.h"
#include "bbport_hook_sites.h"
#include "bbport_timeline.h"
#include "lantern_meter.h"
#include "../bbgpu.h"
#include "../../src/guest_cpu.h"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace BbBench {
namespace {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using s64 = std::int64_t;
using Clock = std::chrono::steady_clock;

// ---- the game (CUSA03173 1.09) ----
constexpr u64 DirectorUpdate = 0x15715f0;
/// push rbp; mov rbp, rsp; push r15 (the director's update, bloodborne_re.cpp CameraDirectorUpdateOffset).
constexpr std::array<u8, 6> DirectorEntry = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57};
constexpr u64 DirectorRender = 0x10, DirectorDebug = 0xD0, DirectorUseDebug = 0xC4;
constexpr u64 CameraMatrix = 0x10, CameraFov = 0x50;
constexpr u64 CameraProjection[] = {0x54, 0x58, 0x5C};
// PS4 pad buttons (src/runtime_pad.c)
constexpr u32 ButtonL3 = 0x2, ButtonR3 = 0x4, ButtonTriangle = 0x1000, ButtonCross = 0x4000;
// the hunter (bloodborne_re.cpp GetLocalPlayerCharacter, ReadCharacterTransform and BBSC's join teleport)
constexpr u64 LocalStatePointer = 0x0553E878; ///< image: [[image+this]+0x60] is the local PlayerIns
constexpr u64 PlayerWarpSlot = 0x5F8;          ///< PlayerIns vtable: warp(chr, float pos[4], float rot[4], u32 1)
constexpr u64 PlayerWarpFlags = 0x1E1;         ///< chr+0x1E1 |= 2 after a warp (what BBSC does)
constexpr u64 TransformRotation = 0x1D0, TransformPosition = 0x1E0;
#if defined(__x86_64__)
#define BB_BENCH_ABI __attribute__((sysv_abi))
#else
#define BB_BENCH_ABI // the guest CPU calls it with the host ABI (bbport_guest_call.h)
#endif

u64 image_base = 0;
u64 image_size = 0;

bool Plausible(u64 p) { return p >= 0x10000 && p < (u64(1) << 40) && (p & 3) == 0; }
template <typename T> T Load(u64 at) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof(v));
    return v;
}
template <typename T> void Store(u64 at, T v) { std::memcpy(reinterpret_cast<void*>(at), &v, sizeof(v)); }

double NowMs() { return std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count(); }
s64 NowUs() { return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count(); }

void Say(const char* format, ...) __attribute__((format(printf, 1, 2)));
void Say(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::fflush(stdout);
}

// ---- configuration ----
enum class Kind { Off, Record, Play };
struct Spec {
    Kind kind = Kind::Off;
    std::string path;
};
struct Config {
    Spec cam, input, stops;
    int laps = 1;
    double stop_s = 30;        ///< the measuring window at a stop (BB_BENCH_STOP_S)
    double settle_s = 5;       ///< after the warp, before the window: the area loads, nothing is measured (BB_BENCH_SETTLE_S)
    int orbit_rx = 230;        ///< right stick X during a measured stop, 128 = centre (BB_BENCH_ORBIT_RX; 170 was inside the game's dead zone)
    /// How the camera turns around the standing hunter (BB_BENCH_ORBIT): "auto" turns it directly (bbgpu_camera_turn, the app's touch
    /// camera path: a fixed rate that does not depend on the stick's dead zone) when those hooks are installed and falls back to the
    /// stick when the direct turn does not move the camera; "direct" and "stick" force one of them.
    enum class Orbit { Auto, Direct, Stick } orbit = Orbit::Auto;
    double orbit_dps = 18;     ///< degrees a second of the direct turn (BB_BENCH_ORBIT_DPS): one turn in 20 s
    bool autostart = false;    ///< BB_BENCH_AUTOSTART=1: a playback starts by itself once the world is loaded (the hunter is readable)
    double autostart_s = 8;    ///< ... and has been for this long (BB_BENCH_AUTOSTART_S)
    bool camoff_flag = false;  ///< BB_BENCH_STOP_CAMOFF=flag: leave the free camera by clearing director +0xC4, not by Cross + L3
    std::vector<double> shots; ///< seconds into the path (first lap)
    double hold_ms = 2500;     ///< how long the camera stands still at a shot
    double delay_s = 0;        ///< > 0: start by itself this long after the camera director has run 120 times
    double record_max_s = 180; ///< a recording stops by itself after this
} cfg;

constexpr double ComboHoldMs = 1200; ///< L3 + R3 held this long: start or stop a recording, or start a playback

std::string BenchDir() {
    std::string dir = ".";
    if (const char* pad = std::getenv("BB_PAD_FILE")) {
        dir = pad;
        const std::size_t slash = dir.rfind('/');
        dir = slash == std::string::npos ? "." : dir.substr(0, slash);
    }
    return dir + "/bench";
}

/// "record:<file>" / "play:<file>" ("record" and "play" alone: the default file name). A relative file is in the
/// bench directory next to the pad file (files/bbport/bench/ on Android).
Spec ParseSpec(const char* env, const char* name, const char* default_file) {
    Spec spec;
    const char* value = std::getenv(env);
    if (!value || !*value) return spec;
    std::string text = value;
    std::string mode = text, file;
    const std::size_t colon = text.find(':');
    if (colon != std::string::npos) {
        mode = text.substr(0, colon);
        file = text.substr(colon + 1);
    }
    if (mode == "record") spec.kind = Kind::Record;
    else if (mode == "play") spec.kind = Kind::Play;
    else {
        Say("bench: %s=%s is not record:<file> or play:<file>; %s off\n", env, value, name);
        return spec;
    }
    if (file.empty()) file = default_file;
    if (file[0] != '/') {
        mkdir(BenchDir().c_str(), 0755);
        file = BenchDir() + "/" + file;
    }
    spec.path = file;
    return spec;
}

double EnvNumber(const char* name, double fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    char* end = nullptr;
    const double d = std::strtod(v, &end);
    return end != v && std::isfinite(d) ? d : fallback;
}

bool ReadFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

/// Written whole to a temporary file and renamed, so a run never reads half a recording.
bool WriteFile(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << text;
        if (!out) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

// ---- the controller sequence ----
struct PadSample {
    u32 ms = 0;
    u32 buttons = 0;
    u8 axes[4] = {128, 128, 128, 128};
    u8 l2 = 0, r2 = 0;
};
struct PadScript {
    std::vector<PadSample> samples;
    u32 end_ms = 0;
};
constexpr const char* InputMagic = "bbbench-input";

bool ParsePad(const std::string& text, PadScript& out, std::string& error) {
    out = PadScript{};
    std::istringstream in(text);
    std::string line;
    bool header = false;
    u32 declared_end = 0;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#' || line[0] == '\r') continue;
        if (!header) {
            char word[32] = {};
            int version = 0;
            if (std::sscanf(line.c_str(), "%31s %d", word, &version) != 2 || std::strcmp(word, InputMagic) != 0 || version != 1) {
                error = "first line must be 'bbbench-input 1'";
                return false;
            }
            header = true;
            continue;
        }
        if (line.compare(0, 4, "end ") == 0) {
            declared_end = static_cast<u32>(std::strtoul(line.c_str() + 4, nullptr, 10));
            continue;
        }
        unsigned v[8];
        if (std::sscanf(line.c_str(), "%u %u %u %u %u %u %u %u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) != 8) continue;
        if (!out.samples.empty() && v[0] < out.samples.back().ms) continue;
        PadSample s;
        s.ms = v[0];
        s.buttons = v[1];
        for (int i = 0; i < 4; ++i) s.axes[i] = static_cast<u8>(std::min(255u, v[2 + i]));
        s.l2 = static_cast<u8>(std::min(255u, v[6]));
        s.r2 = static_cast<u8>(std::min(255u, v[7]));
        out.samples.push_back(s);
    }
    if (!header) {
        error = "empty file";
        return false;
    }
    if (out.samples.empty()) {
        error = "no samples";
        return false;
    }
    out.end_ms = std::max(declared_end, out.samples.back().ms);
    return true;
}

// ---- the measuring window (the flip thread reads the clock, the game thread opens and closes it) ----
struct Window {
    std::mutex mu;
    bool open = false, paused = false, seg = false, end_req = false;
    std::string label;
    double last_flip_ms = 0;
    std::vector<double> ms; ///< flip intervals inside the window
    double seg_start_ms = 0, busy_wall_ms = 0;
    u64 seg_gpu_ns = 0, busy_ns = 0;
    bool seg_gpu_ok = false, gpu_valid = true;
    u32 end_ticket = 0, done_ticket = 0;
    int id = 0;
    double kgsl_busy_sum = 0, kgsl_clk_sum = 0; ///< kgsl samples inside the window (KgslSampler)
    int kgsl_busy_n = 0, kgsl_clk_n = 0;
} win;
std::atomic<int> g_win_id{0}; ///< the window the last flip counted in (BbBench::WindowId)
std::atomic<bool> g_on{false}; ///< any part of the benchmark is on: the flip thread measures

// ---- the on-screen indicator (BbBench::HudLine) ----
// Drawn by the overlay's ImGui layer (bbport_overlay.cpp BenchHud, the layer the FPS counter uses), which runs on the
// presenter at every present and is the main game display on Android too. These atomics are all it reads; the pad and
// game threads only store to them, so the indicator costs nothing when the benchmark is off (g_on stays false).
std::atomic<int> g_hud_play{0}; ///< 0 none, 1 camera lap (g_hud_lap of g_hud_laps), 2 input playback, 3 stop g_hud_stop of g_hud_stops
std::atomic<int> g_hud_lap{0}, g_hud_laps{0};
std::atomic<int> g_hud_stop{0}, g_hud_stops{0}; ///< playback: the stop and how many; recording: g_hud_stops = stops saved so far
std::atomic<bool> g_hud_measuring{false};      ///< playback: the stop's measuring window is open (else: settling)
std::atomic<bool> g_hud_done{false};
std::atomic<s64> g_hud_play_t0_us{0};
std::mutex hud_mu;
std::string hud_toast; ///< the "saved ..." line, shown for HudToastMs
s64 hud_toast_until_us = 0;
constexpr s64 HudToastMs = 3000;

void Toast(const char* format, ...) __attribute__((format(printf, 1, 2)));
void Toast(const char* format, ...) {
    char buf[200];
    va_list ap;
    va_start(ap, format);
    std::vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lock(hud_mu);
    hud_toast = buf;
    hud_toast_until_us = NowUs() + HudToastMs * 1000;
}

std::string BaseName(const std::string& path) {
    const std::size_t at = path.find_last_of("/\\");
    return at == std::string::npos ? path : path.substr(at + 1);
}

std::string MinSec(double seconds) {
    const int t = std::max(0, static_cast<int>(seconds));
    char b[24];
    std::snprintf(b, sizeof(b), "%d:%02d", t / 60, t % 60);
    return b;
}

// ---- the kernel GPU driver's own numbers (KGSL, Adreno): busy share and clock ----
// The meter's timestamp spans give no GPU time in a heavy window on the Thor (busy reads 0), so the window also averages what the
// driver says: /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage ("23 %") and gpuclk (Hz), read twice a second by a thread that starts at the
// first window. Both are na when the app's process may not read them (SELinux).
bool ReadKgsl(const char* name, double& out) {
    char path[96], text[64] = {};
    std::snprintf(path, sizeof(path), "/sys/class/kgsl/kgsl-3d0/%s", name);
    std::FILE* f = std::fopen(path, "r");
    if (!f) return false;
    const std::size_t got = std::fread(text, 1, sizeof(text) - 1, f);
    std::fclose(f);
    if (got == 0) return false;
    char* end = nullptr;
    const double v = std::strtod(text, &end);
    if (end == text || !std::isfinite(v)) return false;
    out = v;
    return true;
}
std::string ReadKgslText(const char* name) {
    char path[96], text[64] = {};
    std::snprintf(path, sizeof(path), "/sys/class/kgsl/kgsl-3d0/%s", name);
    std::FILE* f = std::fopen(path, "r");
    if (!f) return "na";
    const std::size_t got = std::fread(text, 1, sizeof(text) - 1, f);
    std::fclose(f);
    std::string s(text, got);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\r')) s.pop_back();
    return s.empty() ? "na" : s;
}
void KgslLoop() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        double busy = 0, clk = 0;
        const bool have_busy = ReadKgsl("gpu_busy_percentage", busy), have_clk = ReadKgsl("gpuclk", clk);
        std::lock_guard<std::mutex> lock(win.mu);
        if (!win.open || win.paused) continue;
        if (have_busy) {
            win.kgsl_busy_sum += busy;
            ++win.kgsl_busy_n;
        }
        if (have_clk) {
            win.kgsl_clk_sum += clk / 1e6;
            ++win.kgsl_clk_n;
        }
    }
}
void StartKgslSampler() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    Say("bench: kgsl max_gpuclk=%s max_pwrlevel=%s min_pwrlevel=%s thermal_pwrlevel=%s (na: not readable by this process)\n",
        ReadKgslText("max_gpuclk").c_str(), ReadKgslText("max_pwrlevel").c_str(), ReadKgslText("min_pwrlevel").c_str(),
        ReadKgslText("thermal_pwrlevel").c_str());
    std::thread(KgslLoop).detach();
}

void OpenSegment(double now) {
    win.seg = true;
    win.seg_start_ms = now;
    u64 g = 0;
    win.seg_gpu_ok = Lantern::Meter::GpuBusyTotal(g);
    win.seg_gpu_ns = g;
    if (!win.seg_gpu_ok) win.gpu_valid = false;
}

void CloseSegment(double now, bool read_gpu) {
    if (!win.seg) return;
    win.seg = false;
    win.busy_wall_ms += now - win.seg_start_ms;
    u64 g = 0;
    if (read_gpu && win.seg_gpu_ok && Lantern::Meter::GpuBusyTotal(g) && g >= win.seg_gpu_ns) {
        win.busy_ns += g - win.seg_gpu_ns;
    } else {
        win.gpu_valid = false;
    }
}

/// The window's summary line: the frame intervals as the "Frame pacing" line counts them (flip to flip), 1 % low as the
/// frame rate of the slowest 1 % of the frames, p99 as that line's index.
void Finalize() {
    const std::size_t n = win.ms.size();
    if (n == 0) {
        Say("bench: summary window=%s frames=0 dur_s=0 fps=0 low1_fps=0 p99_ms=0 sd_ms=0 max_ms=0 gpu_busy_pct=na gpu_kgsl_pct=na gpuclk_mhz=na\n", win.label.c_str());
        return;
    }
    double sum = 0, sq = 0;
    for (const double v : win.ms) {
        sum += v;
        sq += v * v;
    }
    const double mean = sum / double(n);
    const double sd = std::sqrt(std::max(0.0, sq / double(n) - mean * mean));
    std::vector<double> sorted = win.ms;
    std::sort(sorted.begin(), sorted.end());
    const std::size_t worst = std::max<std::size_t>(1, n / 100);
    double worst_sum = 0;
    for (std::size_t i = n - worst; i < n; ++i) worst_sum += sorted[i];
    const double low1 = worst_sum > 0 ? 1000.0 * double(worst) / worst_sum : 0.0;
    const double p99 = sorted[std::min(n - 1, n * 99 / 100)];
    const double fps = sum > 0 ? 1000.0 * double(n) / sum : 0.0;
    // gpu_busy_pct: the meter's timestamps. A window that adds up to exactly 0 means the meter got no spans (on the Thor it reads 0 in
    // every heavy window, also in the periodic "Limit:" line), not an idle GPU: reported as na. gpu_kgsl_pct and gpuclk_mhz: the
    // averages of the kernel driver's gpu_busy_percentage and gpuclk, sampled twice a second during the window (KgslSampler).
    char gpu[24] = "na", kbusy[24] = "na", kclk[24] = "na";
    if (win.gpu_valid && win.busy_wall_ms > 0 && win.busy_ns > 0) {
        std::snprintf(gpu, sizeof(gpu), "%.1f", 100.0 * (double(win.busy_ns) / 1e6) / win.busy_wall_ms);
    }
    if (win.kgsl_busy_n > 0) std::snprintf(kbusy, sizeof(kbusy), "%.1f", win.kgsl_busy_sum / win.kgsl_busy_n);
    if (win.kgsl_clk_n > 0) std::snprintf(kclk, sizeof(kclk), "%.0f", win.kgsl_clk_sum / win.kgsl_clk_n);
    Say("bench: summary window=%s frames=%zu dur_s=%.2f fps=%.2f low1_fps=%.2f p99_ms=%.2f sd_ms=%.2f max_ms=%.2f gpu_busy_pct=%s gpu_kgsl_pct=%s gpuclk_mhz=%s\n",
        win.label.c_str(), n, sum / 1000.0, fps, low1, p99, sd, sorted.back(), gpu, kbusy, kclk);
}

/// `id`: the frame log's bench_win value; -1: from the label ("lapN" is N, "input" is 9).
void WindowBegin(const std::string& label, int id = -1) {
    std::lock_guard<std::mutex> lock(win.mu);
    win.open = true;
    win.paused = false;
    win.seg = false;
    win.label = label;
    win.id = id >= 0 ? id : label == "input" ? 9 : std::atoi(label.c_str() + (label.size() > 3 ? 3 : 0));
    win.ms.clear();
    win.busy_wall_ms = 0;
    win.busy_ns = 0;
    win.gpu_valid = true;
    win.kgsl_busy_sum = win.kgsl_clk_sum = 0;
    win.kgsl_busy_n = win.kgsl_clk_n = 0;
    BbTimeline::WindowOpen(label.c_str(), true);
    StartKgslSampler();
}

void WindowPause(bool paused) {
    std::lock_guard<std::mutex> lock(win.mu);
    win.paused = paused;
}

/// Closes the window and waits (up to 1.5 s) for the flip thread to print its summary, so "bench: done" comes after it.
void WindowEnd() {
    u32 ticket;
    std::string label;
    {
        std::lock_guard<std::mutex> lock(win.mu);
        if (!win.open) return;
        win.end_req = true;
        ticket = ++win.end_ticket;
        label = win.label;
    }
    BbTimeline::WindowOpen(label.c_str(), false);
    for (int i = 0; i < 750; ++i) {
        {
            std::lock_guard<std::mutex> lock(win.mu);
            if (win.done_ticket >= ticket) return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::lock_guard<std::mutex> lock(win.mu); // no flip came: close it here, without the GPU time
    if (win.done_ticket < ticket) {
        CloseSegment(NowMs(), false);
        Finalize();
        win.end_req = false;
        win.open = false;
        win.done_ticket = ticket;
    }
}

// ---- state shared by the hook (the game's main thread) and the pad reader ----
std::atomic<bool> g_go{false};             ///< start the playback (the pad file token, the L3 + R3 hold)
std::atomic<bool> g_rec_active{false};     ///< a recording runs (the pad reader toggles it)
std::atomic<s64> g_rec_t0_us{0}, g_rec_end_us{0};
std::atomic<bool> g_input_playing{false};
std::atomic<s64> g_input_start_us{0};
// the stops route: the pad reader and the game thread talk through these
std::atomic<bool> g_tp_req{false};        ///< L3 + Triangle was held 0.5 s: the game thread warps the hunter to the camera
std::atomic<bool> g_stops_end{false};     ///< L3 + R3: the game thread writes the stops file
std::atomic<s64> g_toggle_t0_us{0};       ///< != 0: the pad reader presses Cross + L3 (leave the free camera), started at this time
std::atomic<int> g_stop_pad{0};           ///< playback: 0 the real controller, 1 neutral (settle), 2 neutral but right stick X = orbit_rx

struct Stop {
    float x = 0, y = 0, z = 0, yaw = 0;
};
constexpr const char* StopsMagic = "bbstops";
std::vector<Stop> stops_list; ///< played back

BbBenchPath::Path cam_path;
PadScript input_script;

// ---- the camera director's hook (game thread) ----
enum class Phase { Wait, Cam, Input, Stops, Done };
struct Run {
    Phase phase = Phase::Wait;
    u64 calls = 0;
    double first_ms = 0;
    // camera control
    u64 director = 0;
    bool fake_installed = false;
    int lap = 0;
    double lap_start = 0, held_ms = 0, hold_start = 0, hold_t = 0;
    bool in_hold = false;
    std::size_t next_shot = 0;
    // camera recording
    bool rec_on = false;
    double rec_t0_ms = 0, rec_last_t = -1e9;
    std::vector<BbBenchPath::Sample> rec;
    double input_end_ms = 0;
    // stops recording
    std::vector<Stop> stops;
    bool stop_pending = false;      ///< warped; the landing spot is read at stop_land_ms
    float stop_yaw = 0;             ///< the heading the hunter was warped with: where the free camera looked (the block's own rotation is stale)
    double stop_land_ms = 0;
    bool stops_over = false;        ///< the recording ended (L3 + R3)
    // stops playback
    int stop_idx = 0, stop_sub = 0; ///< stop_sub: 0 warp (retried until it works), 1 settle, 2 measuring
    double stop_sub_ms = 0, warp_first_ms = 0;
    bool orbit_direct = false;      ///< this stop turns the camera directly (else by the right stick)
    double orbit_last_ms = 0;
    unsigned orbit_turns0 = 0;      ///< bbgpu_camera_turns() at the start of the stop: the direct turn must raise it
    // autostart (BB_BENCH_AUTOSTART)
    double world_since_ms = 0;
} run;
alignas(16) std::array<u8, 0x200> fake_camera{}; ///< the debug camera when the director has none (as BBSC's)

u64 FakeAddress() { return reinterpret_cast<u64>(fake_camera.data()); }

/// Makes sure the director has a debug camera object to copy from.
bool TakeCamera(u64 director) {
    const u64 render = Load<u64>(director + DirectorRender);
    if (!Plausible(render)) return false;
    u64 debug = Load<u64>(director + DirectorDebug);
    if (debug != FakeAddress() && !Plausible(debug)) {
        std::memcpy(fake_camera.data(), reinterpret_cast<const void*>(render), 0x60);
        debug = FakeAddress();
        Store<u64>(director + DirectorDebug, debug);
        run.fake_installed = true;
    }
    run.director = director;
    return true;
}

void ReleaseCamera(u64 director) {
    if (run.director == director && Plausible(director)) {
        Store<s32>(director + DirectorUseDebug, 0);
        if (run.fake_installed && Load<u64>(director + DirectorDebug) == FakeAddress()) {
            Store<u64>(director + DirectorDebug, 0);
        }
    }
    run.director = 0;
    run.fake_installed = false;
}

void DriveCamera(u64 director, const BbBenchPath::Sample& s) {
    const u64 render = Load<u64>(director + DirectorRender);
    const u64 debug = Load<u64>(director + DirectorDebug);
    if (!Plausible(render) || (debug != FakeAddress() && !Plausible(debug))) return;
    std::memcpy(reinterpret_cast<void*>(debug + CameraMatrix), s.m, sizeof(s.m));
    Store<float>(debug + CameraFov, s.fov);
    for (const u64 off : CameraProjection) Store<u32>(debug + off, Load<u32>(render + off)); // aspect, near, far: the game's
    Store<s32>(director + DirectorUseDebug, 1);
}

void FinishRun(u64 director) {
    ReleaseCamera(director);
    run.phase = Phase::Done;
    g_stop_pad.store(0, std::memory_order_release);
    g_hud_play.store(0, std::memory_order_relaxed);
    g_hud_done.store(true, std::memory_order_relaxed);
    BbTimeline::WindowsFinish(); // BB_TIMELINE_WINDOWS: the file is written once the last window is over
    Say("bench: done\n");
}

void StartInput(u64 director) {
    ReleaseCamera(director);
    run.phase = Phase::Input;
    run.input_end_ms = double(input_script.end_ms) + 1000.0; // a second after the last recorded moment
    WindowBegin("input");
    g_hud_play.store(2, std::memory_order_relaxed);
    g_hud_play_t0_us.store(NowUs(), std::memory_order_relaxed);
    g_input_start_us.store(NowUs(), std::memory_order_relaxed);
    g_input_playing.store(true, std::memory_order_release);
    Say("bench: input start (%.1f s)\n", run.input_end_ms / 1000.0);
}

void EndCameraOrInput(u64 director) {
    if (cfg.input.kind == Kind::Play) StartInput(director);
    else FinishRun(director);
}

void StartLap(u64 director, double now) {
    run.phase = Phase::Cam;
    g_hud_lap.store(run.lap, std::memory_order_relaxed);
    g_hud_laps.store(cfg.laps, std::memory_order_relaxed);
    g_hud_play.store(1, std::memory_order_relaxed);
    run.lap_start = now;
    run.held_ms = 0;
    run.in_hold = false;
    run.next_shot = 0;
    TakeCamera(director);
    Say("bench: lap %d start (%.1f s path)\n", run.lap, cam_path.end_ms / 1000.0);
    WindowBegin("lap" + std::to_string(run.lap));
}

void BeginStopsLap();

void StartPlayback(u64 director, double now, const char* why) {
    Say("bench: start (%s)\n", why);
    if (cfg.stops.kind == Kind::Play) {
        run.lap = 1;
        BeginStopsLap();
    } else if (cfg.cam.kind == Kind::Play) {
        run.lap = 1;
        StartLap(director, now);
    } else if (cfg.input.kind == Kind::Play) {
        StartInput(director);
    } else {
        run.phase = Phase::Done;
    }
}

void CameraStep(u64 director, double now) {
    if (!TakeCamera(director)) return;
    double t;
    if (run.in_hold) {
        if (now - run.hold_start >= cfg.hold_ms) {
            run.held_ms += now - run.hold_start;
            run.in_hold = false;
            WindowPause(false);
            t = now - run.lap_start - run.held_ms;
        } else {
            t = run.hold_t;
        }
    } else {
        t = now - run.lap_start - run.held_ms;
        if (run.lap == 1 && run.next_shot < cfg.shots.size() && t >= cfg.shots[run.next_shot] * 1000.0 && t < cam_path.end_ms) {
            run.in_hold = true;
            run.hold_start = now;
            run.hold_t = t;
            WindowPause(true);
            Say("bench: shot %zu lap %d t=%.2f hold_ms=%.0f\n", run.next_shot + 1, run.lap, t / 1000.0, cfg.hold_ms);
            ++run.next_shot;
        }
    }
    if (t >= cam_path.end_ms) {
        Say("bench: lap %d end\n", run.lap);
        WindowEnd();
        if (run.lap < cfg.laps) {
            ++run.lap;
            StartLap(director, now);
            return;
        }
        EndCameraOrInput(director);
        return;
    }
    DriveCamera(director, BbBenchPath::Evaluate(cam_path, t));
}

void RecordStep(u64 director, double now) {
    const bool active = g_rec_active.load(std::memory_order_acquire);
    if (active && !run.rec_on) {
        run.rec_on = true;
        run.rec.clear();
        run.rec_last_t = -1e9;
        run.rec_t0_ms = double(g_rec_t0_us.load(std::memory_order_relaxed)) / 1000.0;
        Say("bench: record cam start -> %s\n", cfg.cam.path.c_str());
    }
    if (!run.rec_on) return;
    if (!active) {
        const double end_ms = double(g_rec_end_us.load(std::memory_order_relaxed)) / 1000.0 - run.rec_t0_ms;
        while (!run.rec.empty() && run.rec.back().t > end_ms) run.rec.pop_back();
        run.rec_on = false;
        if (run.rec.size() < 2) {
            Say("bench: record cam stop: %zu samples, nothing written\n", run.rec.size());
            Toast("not saved (%zu samples, too short)", run.rec.size());
            return;
        }
        std::string text = std::string(BbBenchPath::Magic) + " 1\n# t_ms fov m0..m15 (the render camera's world matrix)\n";
        for (const auto& s : run.rec) text += BbBenchPath::Line(s);
        char tail[48];
        std::snprintf(tail, sizeof(tail), "end %.1f\n", std::max(end_ms, run.rec.back().t));
        text += tail;
        const bool ok = WriteFile(cfg.cam.path, text);
        Say("bench: record cam stop: %zu samples, %.1f s, %s %s\n", run.rec.size(), run.rec.back().t / 1000.0, ok ? "wrote" : "FAILED to write",
            cfg.cam.path.c_str());
        if (ok) Toast("saved %s (%zu samples, %s)", BaseName(cfg.cam.path).c_str(), run.rec.size(), MinSec(run.rec.back().t / 1000.0).c_str());
        else Toast("FAILED to write %s", BaseName(cfg.cam.path).c_str());
        return;
    }
    const double t = now - run.rec_t0_ms;
    if (t > cfg.record_max_s * 1000.0) {
        g_rec_end_us.store(NowUs(), std::memory_order_relaxed);
        g_rec_active.store(false, std::memory_order_release);
        Say("bench: record stops by itself after %.0f s\n", cfg.record_max_s);
        return;
    }
    if (t - run.rec_last_t < 8.0) return; // at most 125 samples a second
    const u64 render = Load<u64>(director + DirectorRender);
    if (!Plausible(render)) return;
    BbBenchPath::Sample s;
    s.t = t;
    s.fov = Load<float>(render + CameraFov);
    std::memcpy(s.m, reinterpret_cast<const void*>(render + CameraMatrix), sizeof(s.m));
    bool finite = std::isfinite(s.fov);
    for (const float v : s.m) finite = finite && std::isfinite(v);
    if (!finite || t < 0) return;
    run.rec_last_t = t;
    if (run.rec.size() < 200000) run.rec.push_back(s);
}

// ---- the stops route: the hunter (game thread only) ----
u64 LocalPlayer() {
    if (!image_base) return 0;
    const u64 world = Load<u64>(image_base + LocalStatePointer);
    if (!Plausible(world)) return 0;
    const u64 player = Load<u64>(world + 0x60);
    return Plausible(player) ? player : 0;
}

/// The block that holds the hunter's position and rotation: [[[[chr+0x58]+0x08]+0x3B0]+0x68].
u64 TransformBlock(u64 chr) {
    u64 p = Load<u64>(chr + 0x58);
    for (const u64 off : {u64(0x08), u64(0x3B0), u64(0x68)}) {
        if (!Plausible(p)) return 0;
        p = Load<u64>(p + off);
    }
    return Plausible(p) ? p : 0;
}

/// Where the hunter stands now and which way (rotation[1], the heading BBSC uses). False when it is not a world position.
bool ReadHunter(Stop& out) {
    const u64 player = LocalPlayer();
    if (!player) return false;
    const u64 block = TransformBlock(player);
    if (!block) return false;
    float pos[3];
    bool zero = true;
    for (int i = 0; i < 3; ++i) {
        pos[i] = Load<float>(block + TransformPosition + 4 * i);
        if (!std::isfinite(pos[i]) || std::fabs(pos[i]) > 20000.0f) return false; // not a world position: never warp there
        zero = zero && pos[i] == 0.0f;
    }
    const float yaw = Load<float>(block + TransformRotation + 4);
    if (zero || !std::isfinite(yaw)) return false;
    out.x = pos[0];
    out.y = pos[1];
    out.z = pos[2];
    out.yaw = yaw;
    return true;
}

/// The game's own warp of a character (BBSC's join teleport): PlayerIns vtable +0x5F8, then chr+0x1E1 |= 2. Called through the
/// guest CPU (bbport_guest_call.h), from the director hook, which is the game's own thread. False: nothing happened.
bool WarpHunter(const Stop& to) {
    const u64 player = LocalPlayer();
    if (!player) return false;
    const u64 vtable = Load<u64>(player);
    if (!Plausible(vtable)) return false;
    const u64 warp = Load<u64>(vtable + PlayerWarpSlot);
    if (!(warp > image_base && warp - image_base < image_size)) return false; // IsEbootCodeAddress
    alignas(16) float position[4] = {to.x, to.y, to.z, 1.0f};
    alignas(16) float rotation[4] = {0.0f, to.yaw, 0.0f, 0.0f};
    using Warp = void BB_BENCH_ABI (*)(u64 chr, float* position, float* rotation, u32 flag);
    GuestCall(reinterpret_cast<Warp>(warp), player, position, rotation, u32(1));
    Store<u8>(player + PlayerWarpFlags, static_cast<u8>(Load<u8>(player + PlayerWarpFlags) | 0x02));
    return true;
}

/// The render camera's position: the last row of its world matrix (rows right, up, forward, position: m[12..14]).
bool CameraPosition(u64 director, float out[3]) {
    const u64 render = Load<u64>(director + DirectorRender);
    if (!Plausible(render)) return false;
    for (int i = 0; i < 3; ++i) {
        out[i] = Load<float>(render + CameraMatrix + 4 * (12 + i));
        if (!std::isfinite(out[i]) || std::fabs(out[i]) > 20000.0f) return false;
    }
    return true;
}

/// Where the render camera looks, as a heading: forward is the third row of its world matrix (m[8..10]), heading = atan2(x, z) as BBSC's
/// camera basis (BbscCineBasis: forward = sin(yaw), ., cos(yaw)). False when the camera looks straight up or down.
bool CameraYaw(u64 director, float& yaw) {
    const u64 render = Load<u64>(director + DirectorRender);
    if (!Plausible(render)) return false;
    const float fx = Load<float>(render + CameraMatrix + 4 * 8), fz = Load<float>(render + CameraMatrix + 4 * 10);
    if (!std::isfinite(fx) || !std::isfinite(fz) || std::hypot(fx, fz) < 0.2f) return false;
    yaw = std::atan2(fx, fz);
    return true;
}

bool ParseStops(const std::string& text, std::vector<Stop>& out, std::string& error) {
    out.clear();
    std::istringstream in(text);
    std::string line;
    bool header = false;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#' || line[0] == '\r') continue;
        if (!header) {
            char word[32] = {};
            int version = 0;
            if (std::sscanf(line.c_str(), "%31s %d", word, &version) != 2 || std::strcmp(word, StopsMagic) != 0 || version != 1) {
                error = "first line must be 'bbstops 1'";
                return false;
            }
            header = true;
            continue;
        }
        Stop s;
        if (std::sscanf(line.c_str(), "stop %f %f %f %f", &s.x, &s.y, &s.z, &s.yaw) != 4) continue;
        if (!std::isfinite(s.x) || !std::isfinite(s.y) || !std::isfinite(s.z) || !std::isfinite(s.yaw)) continue;
        out.push_back(s);
    }
    if (!header) {
        error = "empty file";
        return false;
    }
    if (out.empty()) {
        error = "no stops";
        return false;
    }
    return true;
}

// recording: the landing spot is read a second after the warp, once the hunter has stopped falling
constexpr double StopLandMs = 1000;

void NoteStop() {
    run.stop_pending = false;
    Stop s;
    if (!ReadHunter(s)) {
        Say("bench: stop not saved: the hunter's position is not readable\n");
        Toast("stop NOT saved (hunter not found)");
        return;
    }
    // The yaw the block holds is the one before the warp (the hunter's heading is not updated there until it moves: three stops of the
    // first route were saved with the same value), so the stop gets the heading it was warped with.
    Say("bench: stop %zu: the hunter's block says yaw %.3f after landing, the warp was given %.3f\n", run.stops.size() + 1, s.yaw, run.stop_yaw);
    s.yaw = run.stop_yaw;
    run.stops.push_back(s);
    g_hud_stops.store(static_cast<int>(run.stops.size()), std::memory_order_relaxed);
    Say("bench: stop %zu saved: %.2f %.2f %.2f yaw %.3f\n", run.stops.size(), s.x, s.y, s.z, s.yaw);
    Toast("stop %zu saved", run.stops.size());
}

void FinishStopsRecord() {
    run.stops_over = true;
    g_hud_done.store(true, std::memory_order_relaxed);
    if (run.stops.empty()) {
        Say("bench: record stops stop: no stops, nothing written\n");
        Toast("not saved (no stops)");
        return;
    }
    std::string text = std::string(StopsMagic) + " 1\n# stop x y z yaw (the hunter's position and heading, read back about 1 s after the warp)\n";
    char buf[128];
    for (const Stop& s : run.stops) {
        std::snprintf(buf, sizeof(buf), "stop %.4f %.4f %.4f %.5f\n", s.x, s.y, s.z, s.yaw);
        text += buf;
    }
    const bool ok = WriteFile(cfg.stops.path, text);
    Say("bench: record stops stop: %zu stops, %s %s\n", run.stops.size(), ok ? "wrote" : "FAILED to write", cfg.stops.path.c_str());
    if (ok) Toast("saved %s (%zu stops)", BaseName(cfg.stops.path).c_str(), run.stops.size());
    else Toast("FAILED to write %s", BaseName(cfg.stops.path).c_str());
}

void StopsRecordStep(u64 director, double now) {
    if (run.stops_over) return;
    if (run.stop_pending && now >= run.stop_land_ms) NoteStop();
    if (g_stops_end.exchange(false)) {
        if (run.stop_pending) NoteStop();
        FinishStopsRecord();
        return;
    }
    if (!g_tp_req.exchange(false)) return;
    if (run.stop_pending) NoteStop(); // flew on before the last one landed: it is where the hunter is now
    float cam[3];
    if (!CameraPosition(director, cam)) {
        Say("bench: teleport: the render camera's matrix is not readable\n");
        Toast("teleport failed (no camera)");
        return;
    }
    Stop at, own;
    at.x = cam[0];
    at.y = cam[1];
    at.z = cam[2];
    if (ReadHunter(own)) at.yaw = own.yaw; // fallback: keeps facing the way it did
    float look = 0;
    const bool looked = CameraYaw(director, look);
    if (looked) at.yaw = look; // faces where the free camera looked
    run.stop_yaw = at.yaw;
    if (!WarpHunter(at)) {
        Say("bench: teleport: no hunter to warp, or the warp function is not where 1.09 has it\n");
        Toast("teleport failed (no hunter)");
        return;
    }
    Say("bench: teleport to the camera %.2f %.2f %.2f yaw %.3f (%s) (hunter was at %.2f %.2f %.2f), free camera flag +0xC4=%d, leaving it by %s\n", at.x, at.y,
        at.z, at.yaw, looked ? "the camera's heading" : "the hunter's old heading", own.x, own.y, own.z, static_cast<int>(Load<s32>(director + DirectorUseDebug)), cfg.camoff_flag ? "the flag" : "Cross + L3");
    if (cfg.camoff_flag) Store<s32>(director + DirectorUseDebug, 0);
    else g_toggle_t0_us.store(NowUs(), std::memory_order_release);
    run.stop_pending = true;
    run.stop_land_ms = now + StopLandMs;
    Toast("teleported, saving stop %zu ...", run.stops.size() + 1);
}

// ---- the stops route: playback ----
void BeginStopsLap() {
    run.phase = Phase::Stops;
    run.stop_idx = 0;
    run.stop_sub = 0;
    run.warp_first_ms = 0;
    g_hud_lap.store(run.lap, std::memory_order_relaxed);
    g_hud_laps.store(cfg.laps, std::memory_order_relaxed);
    g_hud_stops.store(static_cast<int>(stops_list.size()), std::memory_order_relaxed);
    g_hud_stop.store(1, std::memory_order_relaxed);
    g_hud_measuring.store(false, std::memory_order_relaxed);
    g_hud_play.store(3, std::memory_order_relaxed);
    Say("bench: lap %d start (%zu stops, %.0f s settle + %.0f s each)\n", run.lap, stops_list.size(), cfg.settle_s, cfg.stop_s);
}

void NextStop(u64 director) {
    run.stop_sub = 0;
    run.warp_first_ms = 0;
    if (++run.stop_idx < static_cast<int>(stops_list.size())) {
        g_hud_stop.store(run.stop_idx + 1, std::memory_order_relaxed);
        return;
    }
    Say("bench: lap %d end\n", run.lap);
    if (run.lap < cfg.laps) {
        ++run.lap;
        BeginStopsLap();
        return;
    }
    FinishRun(director);
}

void StopsStep(u64 director, double now) {
    const Stop& s = stops_list[static_cast<std::size_t>(run.stop_idx)];
    const int n = run.stop_idx + 1;
    switch (run.stop_sub) {
    case 0: {
        if (run.warp_first_ms == 0) run.warp_first_ms = now;
        g_stop_pad.store(1, std::memory_order_release); // nobody steers during the warp and the settle
        if (!WarpHunter(s)) {
            if (now - run.warp_first_ms > 15000) { // the hunter or the warp function is not there: this stop is lost
                Say("bench: stop %d/%zu lap %d SKIPPED: cannot warp (no hunter after 15 s)\n", n, stops_list.size(), run.lap);
                NextStop(director);
            }
            return;
        }
        Say("bench: stop %d/%zu lap %d warp %.2f %.2f %.2f yaw %.3f, settle %.1f s\n", n, stops_list.size(), run.lap, s.x, s.y, s.z, s.yaw,
            cfg.settle_s);
        run.stop_sub = 1;
        run.stop_sub_ms = now;
        break;
    }
    case 1:
        if (now - run.stop_sub_ms < cfg.settle_s * 1000.0) break;
        WindowBegin(run.lap == 1 ? "stop" + std::to_string(n) : "stop" + std::to_string(n) + "_lap" + std::to_string(run.lap), 10 + n);
        // The camera turns around the standing hunter: directly (a fixed rate through the direct camera hooks, whatever the game's stick
        // dead zone) when they are installed, else by the right stick held well past the dead zone.
        run.orbit_direct = cfg.orbit != Config::Orbit::Stick && bbgpu_camera_direct_ready() != 0;
        run.orbit_last_ms = now;
        run.orbit_turns0 = bbgpu_camera_turns();
        g_stop_pad.store(run.orbit_direct ? 1 : 2, std::memory_order_release);
        g_hud_measuring.store(true, std::memory_order_relaxed);
        if (run.orbit_direct) Say("bench: stop %d start (%.0f s, camera turned directly %.1f degrees a second)\n", n, cfg.stop_s, cfg.orbit_dps);
        else Say("bench: stop %d start (%.0f s, right stick x=%d%s)\n", n, cfg.stop_s, cfg.orbit_rx,
                 cfg.orbit == Config::Orbit::Direct ? ", direct turn asked for but its hooks are not installed" : "");
        run.stop_sub = 2;
        run.stop_sub_ms = now;
        break;
    case 2:
        if (run.orbit_direct) {
            const double dt = std::min(0.1, std::max(0.0, (now - run.orbit_last_ms) / 1000.0));
            run.orbit_last_ms = now;
            bbgpu_camera_turn(static_cast<float>(cfg.orbit_dps * dt), 0.0f);
            if (cfg.orbit == Config::Orbit::Auto && now - run.stop_sub_ms > 2500 && bbgpu_camera_turns() == run.orbit_turns0) {
                // 2.5 s of turning and the camera hook never applied one (a locked-on camera, a hook that does not run): the stick instead
                run.orbit_direct = false;
                g_stop_pad.store(2, std::memory_order_release);
                Say("bench: stop %d: the direct turn did not move the camera in 2.5 s, turning it with the right stick x=%d instead\n", n, cfg.orbit_rx);
            }
        }
        if (now - run.stop_sub_ms < cfg.stop_s * 1000.0) break;
        g_stop_pad.store(1, std::memory_order_release);
        g_hud_measuring.store(false, std::memory_order_relaxed);
        Say("bench: stop %d end\n", n);
        WindowEnd();
        NextStop(director);
        break;
    }
}

std::uint32_t OnDirector(void*, GuestRegsEx* regs) {
    const u64 director = regs->gpr[GUEST_RDI];
    if (!Plausible(director)) return GUEST_HOOK_CONTINUE;
    const double now = NowMs();
    if (cfg.cam.kind == Kind::Record) RecordStep(director, now);
    if (cfg.stops.kind == Kind::Record) StopsRecordStep(director, now);
    switch (run.phase) {
    case Phase::Wait: {
        if (cfg.cam.kind != Kind::Play && cfg.input.kind != Kind::Play && cfg.stops.kind != Kind::Play) break;
        if (++run.calls == 1) run.first_ms = now;
        if (g_go.exchange(false)) StartPlayback(director, now, "trigger");
        else if (cfg.autostart && cfg.stops.kind == Kind::Play && run.calls >= 300 && run.calls % 10 == 0) {
            // BB_BENCH_AUTOSTART: the hunter is readable (a world is loaded and the game plays) for autostart_s in a row
            Stop here;
            if (!ReadHunter(here)) run.world_since_ms = 0;
            else if (run.world_since_ms == 0) {
                run.world_since_ms = now;
                Say("bench: world ready (the hunter is at %.1f %.1f %.1f), starting in %.0f s\n", here.x, here.y, here.z, cfg.autostart_s);
            } else if (now - run.world_since_ms >= cfg.autostart_s * 1000.0) StartPlayback(director, now, "autostart");
        } else if (cfg.delay_s > 0 && run.calls >= 120 && now - run.first_ms >= cfg.delay_s * 1000.0) StartPlayback(director, now, "delay");
        break;
    }
    case Phase::Cam:
        CameraStep(director, now);
        break;
    case Phase::Input:
        if (now - double(g_input_start_us.load(std::memory_order_relaxed)) / 1000.0 >= run.input_end_ms) {
            g_input_playing.store(false, std::memory_order_release);
            Say("bench: input end\n");
            WindowEnd();
            FinishRun(director);
        }
        break;
    case Phase::Stops:
        StopsStep(director, now);
        break;
    case Phase::Done:
        break;
    }
    return GUEST_HOOK_CONTINUE;
}

// ---- the pad reader ----
std::mutex pad_mu;
struct PadState {
    s64 combo_since_us = 0;  ///< L3 + R3 held since (0: not held)
    bool combo_fired = false; ///< held long enough: acts when released
    bool rec_on = false;
    s64 rec_t0_us = 0;
    std::vector<PadSample> rec;
    PadSample last{};
    bool have_last = false;
} pad;

void FinishInputRecord() {
    const double end_ms = double(g_rec_end_us.load(std::memory_order_relaxed) - pad.rec_t0_us) / 1000.0;
    pad.rec_on = false;
    while (!pad.rec.empty() && double(pad.rec.back().ms) > end_ms) pad.rec.pop_back();
    if (pad.rec.empty()) {
        Say("bench: record input stop: no samples, nothing written\n");
        Toast("not saved (no input)");
        return;
    }
    std::string text = std::string(InputMagic) + " 1\n# ms buttons lx ly rx ry l2 r2 (written when the state changes)\n";
    char buf[96];
    for (const PadSample& s : pad.rec) {
        std::snprintf(buf, sizeof(buf), "%u %u %u %u %u %u %u %u\n", s.ms, s.buttons, s.axes[0], s.axes[1], s.axes[2], s.axes[3], s.l2, s.r2);
        text += buf;
    }
    std::snprintf(buf, sizeof(buf), "end %u\n", static_cast<u32>(std::max(0.0, end_ms)));
    text += buf;
    const bool ok = WriteFile(cfg.input.path, text);
    Say("bench: record input stop: %zu changes, %.1f s, %s %s\n", pad.rec.size(), std::max(0.0, end_ms) / 1000.0, ok ? "wrote" : "FAILED to write",
        cfg.input.path.c_str());
    if (ok) Toast("saved %s (%zu samples, %s)", BaseName(cfg.input.path).c_str(), pad.rec.size(), MinSec(std::max(0.0, end_ms) / 1000.0).c_str());
    else Toast("FAILED to write %s", BaseName(cfg.input.path).c_str());
}

// Recording stops: L3 + Triangle held TeleportHoldMs asks the game thread to warp the hunter to the free camera (the combo is
// hidden from the game from then on, until both are let go). The game thread then asks for a Cross + L3 press, the game's own way
// out of the free camera: L3, Cross and Triangle are released for ToggleReleaseMs first so the game sees a fresh press.
constexpr double TeleportHoldMs = 500, ToggleReleaseMs = 120, ToggleMs = 450;
struct StopsPadState {
    s64 since_us = 0;
    bool fired = false;
} sp;

void StopsPad(s64 now, std::uint32_t* buttons) {
    const std::uint32_t raw = *buttons;
    const bool held = (raw & (ButtonL3 | ButtonTriangle)) == (ButtonL3 | ButtonTriangle) && !(raw & ButtonR3);
    if (held) {
        if (!sp.since_us) sp.since_us = now;
        else if (!sp.fired && double(now - sp.since_us) / 1000.0 >= TeleportHoldMs) {
            sp.fired = true;
            g_tp_req.store(true, std::memory_order_release);
        }
    } else if (!sp.fired || !(raw & (ButtonL3 | ButtonTriangle))) {
        sp.fired = false; // not fired: the hold was too short; fired: both let go, the combo is over
        sp.since_us = 0;
    }
    if (sp.fired) *buttons &= ~(ButtonL3 | ButtonTriangle); // a button still down keeps the combo hidden from the game
    const s64 t0 = g_toggle_t0_us.load(std::memory_order_acquire);
    if (t0) {
        const double el = double(now - t0) / 1000.0;
        if (el >= ToggleMs) g_toggle_t0_us.store(0, std::memory_order_release);
        else if (el < ToggleReleaseMs) *buttons &= ~(ButtonL3 | ButtonCross | ButtonTriangle);
        else *buttons |= ButtonL3 | ButtonCross;
    }
}

int PadHook(std::uint32_t* buttons, std::uint8_t* axes, std::uint8_t* l2, std::uint8_t* r2) {
    if (!g_on.load(std::memory_order_relaxed)) return 0;
    std::lock_guard<std::mutex> lock(pad_mu);
    const s64 now = NowUs();
    if (g_input_playing.load(std::memory_order_acquire)) {
        // The recorded controller replaces the real one (the combo is ignored too).
        const double el = double(now - g_input_start_us.load(std::memory_order_relaxed)) / 1000.0;
        const auto& v = input_script.samples;
        auto it = std::upper_bound(v.begin(), v.end(), el, [](double t, const PadSample& s) { return t < double(s.ms); });
        PadSample s;
        if (it != v.begin()) s = *(it - 1);
        *buttons = s.buttons;
        std::memcpy(axes, s.axes, 4);
        *l2 = s.l2;
        *r2 = s.r2;
        return 1;
    }
    if (const int mode = g_stop_pad.load(std::memory_order_acquire)) {
        // A stops playback: neutral controller (the hunter stands still), the right stick turned sideways while a stop is measured.
        *buttons = 0;
        std::memset(axes, 128, 4);
        if (mode == 2) axes[2] = static_cast<std::uint8_t>(cfg.orbit_rx);
        *l2 = 0;
        *r2 = 0;
        return 1;
    }
    // L3 + R3 held for ComboHoldMs, acting when let go: a recording starts or stops, a playback starts.
    const bool combo = (*buttons & (ButtonL3 | ButtonR3)) == (ButtonL3 | ButtonR3);
    if (combo) {
        if (!pad.combo_since_us) pad.combo_since_us = now;
        else if (!pad.combo_fired && double(now - pad.combo_since_us) / 1000.0 >= ComboHoldMs) pad.combo_fired = true;
    } else if (pad.combo_since_us) {
        const s64 since = pad.combo_since_us;
        const bool fired = pad.combo_fired;
        pad.combo_since_us = 0;
        pad.combo_fired = false;
        if (fired) {
            const bool recording = cfg.cam.kind == Kind::Record || cfg.input.kind == Kind::Record;
            if (recording) {
                if (!g_rec_active.load()) {
                    g_rec_t0_us.store(now);
                    g_rec_end_us.store(0);
                    g_rec_active.store(true, std::memory_order_release);
                    Say("bench: recording (hold L3 + R3 again to stop)\n");
                } else {
                    g_rec_end_us.store(std::max(since - 250000, g_rec_t0_us.load())); // before the hold's first press
                    g_rec_active.store(false, std::memory_order_release);
                }
            }
            if (cfg.stops.kind == Kind::Record) g_stops_end.store(true);
            if (cfg.cam.kind == Kind::Play || cfg.input.kind == Kind::Play || cfg.stops.kind == Kind::Play) g_go.store(true);
        }
    }
    if (cfg.input.kind == Kind::Record) {
        const bool active = g_rec_active.load(std::memory_order_acquire);
        if (active && !pad.rec_on) {
            pad.rec_on = true;
            pad.rec_t0_us = g_rec_t0_us.load();
            pad.rec.clear();
            pad.have_last = false;
            Say("bench: record input start -> %s\n", cfg.input.path.c_str());
        } else if (!active && pad.rec_on) {
            FinishInputRecord();
        }
        if (pad.rec_on && !(*buttons & (ButtonL3 | ButtonR3))) { // the hold's own presses are not recorded
            PadSample s;
            s.ms = static_cast<u32>(std::max<s64>(0, now - pad.rec_t0_us) / 1000);
            s.buttons = *buttons;
            std::memcpy(s.axes, axes, 4);
            s.l2 = *l2;
            s.r2 = *r2;
            const bool same = pad.have_last && s.buttons == pad.last.buttons && !std::memcmp(s.axes, pad.last.axes, 4) && s.l2 == pad.last.l2 &&
                              s.r2 == pad.last.r2;
            if (!same && pad.rec.size() < 500000) {
                pad.rec.push_back(s);
                pad.last = s;
                pad.have_last = true;
            }
        }
    }
    if (cfg.stops.kind == Kind::Record) StopsPad(now, buttons);
    return 0;
}

std::vector<double> ParseShots(const char* text) {
    std::vector<double> shots;
    if (!text) return shots;
    std::string s = text;
    std::size_t at = 0;
    while (at < s.size()) {
        std::size_t comma = s.find(',', at);
        if (comma == std::string::npos) comma = s.size();
        const std::string part = s.substr(at, comma - at);
        char* end = nullptr;
        const double d = std::strtod(part.c_str(), &end);
        if (end != part.c_str() && std::isfinite(d) && d >= 0) shots.push_back(d);
        at = comma + 1;
    }
    std::sort(shots.begin(), shots.end());
    return shots;
}
} // namespace

bool HudLine(char* out, std::size_t size, int* style) {
    if (!g_on.load(std::memory_order_relaxed)) return false;
    const s64 now = NowUs();
    {
        std::lock_guard<std::mutex> lock(hud_mu);
        if (now < hud_toast_until_us) {
            std::snprintf(out, size, "%s", hud_toast.c_str());
            *style = HudToast;
            return true;
        }
    }
    const int play = g_hud_play.load(std::memory_order_relaxed);
    if (play == 1) {
        std::snprintf(out, size, "BENCH lap %d/%d", g_hud_lap.load(std::memory_order_relaxed), g_hud_laps.load(std::memory_order_relaxed));
        *style = HudPlay;
        return true;
    }
    if (play == 2) {
        const double el = double(now - g_hud_play_t0_us.load(std::memory_order_relaxed)) / 1e6;
        std::snprintf(out, size, "BENCH input %s", MinSec(el).c_str());
        *style = HudPlay;
        return true;
    }
    if (play == 3) {
        std::snprintf(out, size, "BENCH stop %d/%d %s", g_hud_stop.load(std::memory_order_relaxed), g_hud_stops.load(std::memory_order_relaxed),
                      g_hud_measuring.load(std::memory_order_relaxed) ? "measuring" : "settling");
        *style = HudPlay;
        return true;
    }
    if (cfg.stops.kind == Kind::Record && !g_hud_done.load(std::memory_order_relaxed)) {
        std::snprintf(out, size, "REC stops %d (L3+Tri teleport, L3+R3 save)", g_hud_stops.load(std::memory_order_relaxed));
        *style = HudRec;
        return true;
    }
    if (g_rec_active.load(std::memory_order_acquire)) {
        const double el = double(now - g_rec_t0_us.load(std::memory_order_relaxed)) / 1e6;
        std::snprintf(out, size, "REC %s %s", cfg.cam.kind == Kind::Record ? "route" : "input", MinSec(el).c_str());
        *style = HudRec;
        return true;
    }
    if (g_hud_done.load(std::memory_order_relaxed)) return false;
    const bool rec = cfg.cam.kind == Kind::Record || cfg.input.kind == Kind::Record;
    std::snprintf(out, size, "%s", rec ? "bench: hold L3+R3 to record" : "bench: hold L3+R3 to play");
    *style = HudArmed;
    return true;
}

void OnFlip() {
    if (!g_on.load(std::memory_order_relaxed)) return;
    const double now = NowMs();
    std::lock_guard<std::mutex> lock(win.mu);
    const double interval = win.last_flip_ms > 0 ? now - win.last_flip_ms : 0;
    win.last_flip_ms = now;
    const bool want = win.open && !win.paused;
    if (win.seg && want && interval > 0) win.ms.push_back(interval);
    if (win.end_req) {
        CloseSegment(now, true);
        Finalize();
        win.end_req = false;
        win.open = false;
        win.done_ticket = win.end_ticket;
        g_win_id.store(0, std::memory_order_relaxed);
        return;
    }
    if (want && !win.seg) OpenSegment(now);
    else if (!want && win.seg) CloseSegment(now, true);
    g_win_id.store(win.seg && want ? win.id : 0, std::memory_order_relaxed);
}

int WindowId() { return g_win_id.load(std::memory_order_relaxed); }

void PatchImage(unsigned char* image, std::uint64_t size) {
    image_base = reinterpret_cast<u64>(image);
    image_size = size;
    cfg.cam = ParseSpec("BB_BENCH_CAM", "the camera path", "route.bbcam");
    cfg.input = ParseSpec("BB_BENCH_INPUT", "the input sequence", "boss.bbinput");
    cfg.stops = ParseSpec("BB_BENCH_STOPS", "the stops route", "stops.bbstops");
    if (cfg.stops.kind != Kind::Off && (cfg.cam.kind != Kind::Off || cfg.input.kind != Kind::Off)) {
        Say("bench: BB_BENCH_STOPS replaces BB_BENCH_CAM and BB_BENCH_INPUT (they are off)\n");
        cfg.cam.kind = cfg.input.kind = Kind::Off;
    }
    if (cfg.cam.kind == Kind::Off && cfg.input.kind == Kind::Off && cfg.stops.kind == Kind::Off) return;
    cfg.laps = std::max(1, static_cast<int>(EnvNumber("BB_BENCH_LAPS", 1)));
    cfg.shots = ParseShots(std::getenv("BB_BENCH_SHOTS"));
    cfg.hold_ms = std::max(200.0, EnvNumber("BB_BENCH_SHOT_HOLD_MS", 2500));
    cfg.delay_s = std::max(0.0, EnvNumber("BB_BENCH_DELAY_S", 0));
    cfg.record_max_s = std::max(5.0, EnvNumber("BB_BENCH_RECORD_MAX_S", 180));
    cfg.stop_s = std::max(1.0, EnvNumber("BB_BENCH_STOP_S", 30));
    cfg.settle_s = std::max(0.0, EnvNumber("BB_BENCH_SETTLE_S", 5));
    cfg.orbit_rx = std::clamp(static_cast<int>(EnvNumber("BB_BENCH_ORBIT_RX", 230)), 0, 255);
    cfg.orbit_dps = std::clamp(EnvNumber("BB_BENCH_ORBIT_DPS", 18), 1.0, 180.0);
    if (const char* orbit = std::getenv("BB_BENCH_ORBIT")) {
        if (!std::strcmp(orbit, "stick")) cfg.orbit = Config::Orbit::Stick;
        else if (!std::strcmp(orbit, "direct")) cfg.orbit = Config::Orbit::Direct;
    }
    cfg.autostart = EnvNumber("BB_BENCH_AUTOSTART", 0) != 0;
    cfg.autostart_s = std::max(0.0, EnvNumber("BB_BENCH_AUTOSTART_S", 8));
    if (const char* camoff = std::getenv("BB_BENCH_STOP_CAMOFF")) cfg.camoff_flag = !std::strcmp(camoff, "flag");

    std::string text, error;
    if (cfg.cam.kind == Kind::Play) {
        if (!ReadFile(cfg.cam.path, text) || !BbBenchPath::Parse(text, cam_path, error)) {
            Say("bench: cannot play the camera path %s: %s\n", cfg.cam.path.c_str(), error.empty() ? "cannot read it" : error.c_str());
            cfg.cam.kind = Kind::Off;
        }
    }
    if (cfg.input.kind == Kind::Play) {
        error.clear();
        if (!ReadFile(cfg.input.path, text) || !ParsePad(text, input_script, error)) {
            Say("bench: cannot play the input sequence %s: %s\n", cfg.input.path.c_str(), error.empty() ? "cannot read it" : error.c_str());
            cfg.input.kind = Kind::Off;
        }
    }
    if (cfg.stops.kind == Kind::Play) {
        error.clear();
        if (!ReadFile(cfg.stops.path, text) || !ParseStops(text, stops_list, error)) {
            Say("bench: cannot play the stops route %s: %s\n", cfg.stops.path.c_str(), error.empty() ? "cannot read it" : error.c_str());
            cfg.stops.kind = Kind::Off;
        }
    }
    if (cfg.cam.kind == Kind::Off && cfg.input.kind == Kind::Off && cfg.stops.kind == Kind::Off) return;

    // The hook is the clock of both parts (the director runs once per frame while a stage is loaded).
    const u64 site = image_base + DirectorUpdate;
    if (DirectorUpdate + DirectorEntry.size() > image_size ||
        std::memcmp(reinterpret_cast<const void*>(site), DirectorEntry.data(), DirectorEntry.size()) != 0) {
        Say("bench: off (the game's code at +0x%llx is not 1.09's)\n", static_cast<unsigned long long>(DirectorUpdate));
        return;
    }
    if (!BbHookSites::Available(site)) {
        Say("bench: off (no hook slot at +0x%llx: the native code libbbaot.so needs the BBSC hook catalog, tools/recomp variants/hooks-bbsc.txt)\n",
            static_cast<unsigned long long>(DirectorUpdate));
        return;
    }
    if (!BbHookSites::Slot(site, image_base, DirectorEntry.size(), OnDirector, nullptr)) {
        Say("bench: off (the hook slot at +0x%llx was refused)\n", static_cast<unsigned long long>(DirectorUpdate));
        return;
    }
    g_on.store(true, std::memory_order_release);
    const auto describe = [](const Spec& spec) {
        return std::string(spec.kind == Kind::Record ? "record " : spec.kind == Kind::Play ? "play " : "off") +
               (spec.kind == Kind::Off ? "" : spec.path);
    };
    if (cfg.stops.kind != Kind::Off) {
        Say("bench: stops %s%s (%zu stops), %.0f s per stop after %.0f s settle, orbit %s (%.1f degrees a second, or right stick x=%d), laps %d, leaves the free camera by %s; "
            "%s\n",
            cfg.stops.kind == Kind::Record ? "record " : "play ", cfg.stops.path.c_str(), stops_list.size(), cfg.stop_s, cfg.settle_s,
            cfg.orbit == Config::Orbit::Auto ? "auto" : cfg.orbit == Config::Orbit::Direct ? "direct" : "stick", cfg.orbit_dps, cfg.orbit_rx,
            cfg.laps, cfg.camoff_flag ? "clearing director +0xC4" : "Cross + L3",
            cfg.stops.kind == Kind::Record ? "hold L3+Triangle 0.5 s to teleport to the camera, L3+R3 to save"
            : cfg.autostart ? "starts by itself once the world is loaded (BB_BENCH_AUTOSTART), or by the pad file token bench_go"
                            : "start by the pad file token bench_go or by holding L3+R3");
    }
    Say("bench: on, camera %s (%zu samples, %.1f s), laps %d, input %s (%u ms), shots %zu (hold %.0f ms), start by the pad file token "
        "bench_go or by holding L3+R3 for %.1f s%s\n",
        describe(cfg.cam).c_str(), cam_path.samples.size(), cam_path.end_ms / 1000.0, cfg.laps, describe(cfg.input).c_str(), input_script.end_ms,
        cfg.shots.size(), cfg.hold_ms, ComboHoldMs / 1000.0, cfg.delay_s > 0 ? " or by itself after the delay (BB_BENCH_DELAY_S)" : "");
}

} // namespace BbBench

extern "C" int bbgpu_bench_pad(uint32_t* buttons, uint8_t* axes, uint8_t* l2, uint8_t* r2) {
    return BbBench::PadHook(buttons, axes, l2, r2);
}

extern "C" void bbgpu_bench_go(void) {
    if (BbBench::g_on.load(std::memory_order_relaxed)) BbBench::g_go.store(true);
}
