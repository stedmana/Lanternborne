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
// Log lines for automation: "bench: lap N start", "bench: lap N end", "bench: summary window=lapN ...", "bench: input
// start", "bench: input end", "bench: summary window=input ...", "bench: done".
// Nothing is installed and nothing costs anything unless BB_BENCH_CAM or BB_BENCH_INPUT is set.
#include "bbport_bench.h"
#include "bbport_bench_path.h"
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
constexpr u32 ButtonL3 = 0x2, ButtonR3 = 0x4;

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
    Spec cam, input;
    int laps = 1;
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
} win;
std::atomic<int> g_win_id{0}; ///< the window the last flip counted in (BbBench::WindowId)
std::atomic<bool> g_on{false}; ///< any part of the benchmark is on: the flip thread measures

// ---- the on-screen indicator (BbBench::HudLine) ----
// Drawn by the overlay's ImGui layer (bbport_overlay.cpp BenchHud, the layer the FPS counter uses), which runs on the
// presenter at every present and is the main game display on Android too. These atomics are all it reads; the pad and
// game threads only store to them, so the indicator costs nothing when the benchmark is off (g_on stays false).
std::atomic<int> g_hud_play{0}; ///< 0 none, 1 camera lap (g_hud_lap of g_hud_laps), 2 input playback
std::atomic<int> g_hud_lap{0}, g_hud_laps{0};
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
        Say("bench: summary window=%s frames=0 dur_s=0 fps=0 low1_fps=0 p99_ms=0 sd_ms=0 max_ms=0 gpu_busy_pct=na\n", win.label.c_str());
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
    char gpu[24] = "na";
    if (win.gpu_valid && win.busy_wall_ms > 0) {
        std::snprintf(gpu, sizeof(gpu), "%.1f", 100.0 * (double(win.busy_ns) / 1e6) / win.busy_wall_ms);
    }
    Say("bench: summary window=%s frames=%zu dur_s=%.2f fps=%.2f low1_fps=%.2f p99_ms=%.2f sd_ms=%.2f max_ms=%.2f gpu_busy_pct=%s\n",
        win.label.c_str(), n, sum / 1000.0, fps, low1, p99, sd, sorted.back(), gpu);
}

void WindowBegin(const std::string& label) {
    std::lock_guard<std::mutex> lock(win.mu);
    win.open = true;
    win.paused = false;
    win.seg = false;
    win.label = label;
    win.id = label == "input" ? 9 : std::atoi(label.c_str() + (label.size() > 3 ? 3 : 0));
    win.ms.clear();
    win.busy_wall_ms = 0;
    win.busy_ns = 0;
    win.gpu_valid = true;
    BbTimeline::WindowOpen(label.c_str(), true);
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

BbBenchPath::Path cam_path;
PadScript input_script;

// ---- the camera director's hook (game thread) ----
enum class Phase { Wait, Cam, Input, Done };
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

void StartPlayback(u64 director, double now, const char* why) {
    Say("bench: start (%s)\n", why);
    if (cfg.cam.kind == Kind::Play) {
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

std::uint32_t OnDirector(void*, GuestRegsEx* regs) {
    const u64 director = regs->gpr[GUEST_RDI];
    if (!Plausible(director)) return GUEST_HOOK_CONTINUE;
    const double now = NowMs();
    if (cfg.cam.kind == Kind::Record) RecordStep(director, now);
    switch (run.phase) {
    case Phase::Wait: {
        if (cfg.cam.kind != Kind::Play && cfg.input.kind != Kind::Play) break;
        if (++run.calls == 1) run.first_ms = now;
        if (g_go.exchange(false)) StartPlayback(director, now, "trigger");
        else if (cfg.delay_s > 0 && run.calls >= 120 && now - run.first_ms >= cfg.delay_s * 1000.0) StartPlayback(director, now, "delay");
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
            if (cfg.cam.kind == Kind::Play || cfg.input.kind == Kind::Play) g_go.store(true);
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
    if (cfg.cam.kind == Kind::Off && cfg.input.kind == Kind::Off) return;
    cfg.laps = std::max(1, static_cast<int>(EnvNumber("BB_BENCH_LAPS", 1)));
    cfg.shots = ParseShots(std::getenv("BB_BENCH_SHOTS"));
    cfg.hold_ms = std::max(200.0, EnvNumber("BB_BENCH_SHOT_HOLD_MS", 2500));
    cfg.delay_s = std::max(0.0, EnvNumber("BB_BENCH_DELAY_S", 0));
    cfg.record_max_s = std::max(5.0, EnvNumber("BB_BENCH_RECORD_MAX_S", 180));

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
    if (cfg.cam.kind == Kind::Off && cfg.input.kind == Kind::Off) return;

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
