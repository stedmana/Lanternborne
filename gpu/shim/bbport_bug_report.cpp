// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the bug-report hotkey's native half (see bbport_bug_report.h).

#include "bbport_bug_report.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <thread>
#include <vector>

#include "bbport_toggles.h"
#include "../bbgpu.h"

namespace BugReport {
namespace {

struct Entry {
    std::uint64_t t_ns;        ///< steady clock
    std::uint32_t frame;       ///< BbStats::frame_number
    float ms;                  ///< since the previous shown frame
    std::uint32_t faults;      ///< write-tracker faults during the frame
    std::uint32_t draws;       ///< draws recorded during the frame
    std::uint32_t submissions; ///< submissions during the frame
    std::uint32_t pad;
};
static_assert(sizeof(Entry) == 32);

constexpr std::uint32_t kRing = 4096; ///< about 100 s at 40 FPS
std::array<Entry, kRing> ring{};
std::atomic<std::uint32_t> head{0};
// The presenter thread's own (NoteFrame runs there only).
std::uint64_t last_ns = 0, last_faults = 0, last_draws = 0, last_submissions = 0;

std::mutex mutex; ///< the fields below
std::string shot_prefix, shot_file;
std::atomic<bool> shot_wanted{false};
std::atomic<int> shot_state{0}; ///< 0 none, 1 waiting, 2 written, 3 failed
unsigned last_mark = 0;

std::uint64_t NowNs() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count());
}

/// bbport/logs, beside bbport.ini (BB_CONFIG, set by run-bionic.sh); else ./logs.
std::string LogsDir() {
    const char* config = std::getenv("BB_CONFIG");
    std::string dir = config && config[0] ? config : "";
    const auto slash = dir.rfind('/');
    return (slash == std::string::npos ? std::string{"."} : dir.substr(0, slash)) + "/logs";
}

/// Written beside, then renamed: the app never reads half a file.
bool WriteFile(const std::string& path, const std::string& text) {
    const std::string temp = path + ".tmp";
    FILE* f = std::fopen(temp.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    if (std::fclose(f) != 0 || !ok) {
        std::remove(temp.c_str());
        return false;
    }
    return std::rename(temp.c_str(), path.c_str()) == 0;
}

/// The game's map name of an Atlas block (runtime_atlas.c: area 21..36 in the top byte), else "unknown".
std::string AreaName(unsigned block) {
    const unsigned area = block >> 24, sub = (block >> 16) & 0xff;
    if (block == 0 || block == 0xffffffffu || area < 21 || area > 36) return "unknown";
    char text[48];
    std::snprintf(text, sizeof(text), "m%02u_%02u (block 0x%08x)", area, sub, block);
    return text;
}

std::string FramesCsv(std::uint32_t& count, double& mean_fps, float& worst_ms) {
    // A copy first: the presenter goes on writing (an entry torn by it is a diagnostic's risk, not a crash's).
    std::vector<Entry> copy(ring.begin(), ring.end());
    const std::uint32_t end = head.load(std::memory_order_acquire);
    std::uint64_t newest = 0;
    for (const auto& e : copy) newest = std::max(newest, e.t_ns);
    std::vector<Entry> kept;
    for (const auto& e : copy) {
        if (e.t_ns && newest - e.t_ns <= 60'000'000'000ull) kept.push_back(e);
    }
    std::sort(kept.begin(), kept.end(), [](const Entry& a, const Entry& b) { return a.t_ns < b.t_ns; });
    std::string out = "t_s,frame,frame_ms,tracker_faults,draws,submissions\n";
    double sum_ms = 0.0;
    worst_ms = 0.0f;
    for (const auto& e : kept) {
        char line[128];
        std::snprintf(line, sizeof(line), "%.3f,%u,%.2f,%u,%u,%u\n",
                      double(std::int64_t(e.t_ns - newest)) / 1e9, e.frame, double(e.ms), e.faults,
                      e.draws, e.submissions);
        out += line;
        sum_ms += e.ms;
        worst_ms = std::max(worst_ms, e.ms);
    }
    count = std::uint32_t(kept.size());
    mean_fps = sum_ms > 0.0 ? 1000.0 * double(kept.size()) / sum_ms : 0.0;
    (void)end;
    return out;
}

void Work(unsigned n, unsigned block, const std::string& dir) {
    const std::time_t wall = std::time(nullptr);
    std::tm local{};
    localtime_r(&wall, &local);
    char when[32];
    std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &local);
    const unsigned frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const std::string area = AreaName(block);
    std::printf("BUG MARK #%u %s frame %u area %s\n", n, when, frame, area.c_str());
    std::fflush(stdout);
    std::fflush(stderr);

    const std::string base = dir + "/bug-" + std::to_string(n);
    {
        std::scoped_lock lock{mutex};
        shot_prefix = base + "-screen";
        shot_file.clear();
    }
    shot_state.store(1, std::memory_order_release);
    shot_wanted.store(true, std::memory_order_release);

    std::uint32_t count = 0;
    double mean_fps = 0.0;
    float worst_ms = 0.0f;
    const bool frames_ok = WriteFile(base + "-frames.csv", FramesCsv(count, mean_fps, worst_ms));

    // The next shown frame, at most 3 s (a paused or hung game shows none).
    for (int i = 0; i < 150 && shot_state.load(std::memory_order_acquire) == 1; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    shot_wanted.store(false, std::memory_order_release);
    std::string screen;
    {
        std::scoped_lock lock{mutex};
        if (shot_state.load(std::memory_order_acquire) == 2) screen = shot_file;
    }
    char text[1024];
    std::snprintf(text, sizeof(text),
                  "mark=%u\ntime=%s\nframe=%u\narea=%s\nframes=%s\nframes_count=%u\nmean_fps=%.1f\n"
                  "worst_ms=%.1f\nscreen=%s\n",
                  n, when, frame, area.c_str(), frames_ok ? (base + "-frames.csv").c_str() : "none",
                  count, mean_fps, double(worst_ms), screen.empty() ? "none" : screen.c_str());
    WriteFile(base + ".ready", text);
    std::printf("BUG MARK #%u: %u frames (%.1f FPS mean, worst %.1f ms), screenshot %s\n", n, count,
                mean_fps, double(worst_ms), screen.empty() ? "none" : "taken");
    std::fflush(stdout);
}

} // namespace

bool On() {
    static const bool on = [] {
        const char* v = std::getenv("BB_BUG_HOTKEY");
        return !v || v[0] != '0';
    }();
    return on;
}

void NoteFrame() {
    if (!On()) return;
    const std::uint64_t now = NowNs();
    const std::uint64_t faults = BbStats::tracker_faults.load(std::memory_order_relaxed);
    const std::uint64_t draws = BbStats::draws.load(std::memory_order_relaxed);
    const std::uint64_t submissions = BbStats::submissions.load(std::memory_order_relaxed);
    const std::uint32_t i = head.load(std::memory_order_relaxed);
    ring[i % kRing] = Entry{
        .t_ns = now,
        .frame = BbStats::frame_number.load(std::memory_order_relaxed),
        .ms = last_ns ? float(double(now - last_ns) / 1e6) : 0.0f,
        .faults = std::uint32_t(faults - last_faults),
        .draws = std::uint32_t(draws - last_draws),
        .submissions = std::uint32_t(submissions - last_submissions),
        .pad = 0,
    };
    head.store(i + 1, std::memory_order_release);
    last_ns = now;
    last_faults = faults;
    last_draws = draws;
    last_submissions = submissions;
}

void MarkNow() {
    unsigned n;
    {
        std::scoped_lock lock{mutex};
        n = std::max(last_mark + 1, unsigned(std::time(nullptr)));
    }
    bbgpu_bug_mark(n, 0);
}

bool TakeScreenshot(std::string& path_prefix) {
    if (!shot_wanted.load(std::memory_order_relaxed) || !shot_wanted.exchange(false)) return false;
    std::scoped_lock lock{mutex};
    path_prefix = shot_prefix;
    return !path_prefix.empty();
}

void ScreenshotDone(bool ok, const std::string& file) {
    {
        std::scoped_lock lock{mutex};
        shot_file = ok ? file : std::string{};
    }
    shot_state.store(ok ? 2 : 3, std::memory_order_release);
}

} // namespace BugReport

extern "C" void bbgpu_bug_mark(unsigned n, unsigned block) {
    {
        std::scoped_lock lock{BugReport::mutex};
        if (n <= BugReport::last_mark) return; // the pad file is read again with every change: once per mark
        BugReport::last_mark = n;
    }
    const std::string dir = BugReport::LogsDir();
    if (!BugReport::On()) {
        BugReport::WriteFile(dir + "/bug-" + std::to_string(n) + ".off", "BB_BUG_HOTKEY=0\n");
        return;
    }
    std::thread([n, block, dir] { BugReport::Work(n, block, dir); }).detach();
}
