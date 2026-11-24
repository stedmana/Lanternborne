// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the freeze watchdog (bbport_freeze.h), Lantern Engine's bbport_freeze adapted to Linux /
// Android: the threads come from /proc/self/task and each one reports its own stack from a signal
// handler (no SuspendThread / GetThreadContext here).
#include "bbport_freeze.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "bbport_backtrace.h"
#include "bbport_toggles.h"
#include "lantern_meter.h"
#include "video_core/renderer_vulkan/vk_breadcrumbs.h"
#include "../../src/guest_cpu.h"

/// The runtime (bb-probe): one line per guest thread blocked on a mutex, semaphore or condition
/// variable. Weak: absent in the tests.
extern "C" __attribute__((weak)) size_t runtime_blocked_report(int fd);

namespace BbFreeze {
namespace {

constexpr int kSignal = SIGURG; // ignored by default, unused by the port
constexpr int kMaxFrames = 32;

std::atomic<long long> last_flip_ms{0};
std::once_flag watch_started, handler_installed;

/// The answer of the thread being asked (one at a time).
struct Answer {
    std::atomic<int> state{0}; ///< 0 asked, 1 answered
    int tid = 0;
    std::uintptr_t pc = 0;
    int in_guest = 0;
    std::uint64_t guest_rip = 0;
    int count = 0;
    void* frames[kMaxFrames] = {};
};
Answer answer;

long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void OnSignal(int, siginfo_t*, void* context) {
    if (answer.tid != int(gettid())) {
        return; // a late or stray signal
    }
    answer.pc = guest_cpu_host_pc(context);
    GuestRegs regs{};
    answer.in_guest = guest_cpu_signal_regs(context, &regs);
    answer.guest_rip = answer.in_guest ? regs.rip : 0;
    answer.count = bb_backtrace(answer.frames, kMaxFrames);
    answer.state.store(1, std::memory_order_release);
}

void InstallHandler() {
    struct sigaction action{};
    action.sa_sigaction = OnSignal;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(kSignal, &action, nullptr);
}

std::string Where(std::uintptr_t address) {
    Dl_info info{};
    char text[160];
    if (dladdr(reinterpret_cast<void*>(address), &info) && info.dli_fname) {
        const char* base = std::strrchr(info.dli_fname, '/');
        std::snprintf(text, sizeof(text), "%s+%#lx", base ? base + 1 : info.dli_fname,
                      static_cast<unsigned long>(address - reinterpret_cast<std::uintptr_t>(info.dli_fbase)));
    } else {
        std::snprintf(text, sizeof(text), "%#lx", static_cast<unsigned long>(address));
    }
    return text;
}

std::string ThreadName(int tid) {
    char path[64], name[32] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    if (const int fd = open(path, O_RDONLY | O_CLOEXEC); fd >= 0) {
        const ssize_t n = read(fd, name, sizeof(name) - 1);
        close(fd);
        if (n > 0) {
            name[n] = 0;
            if (name[n - 1] == '\n') {
                name[n - 1] = 0;
            }
        }
    }
    return name;
}

/// The thread's stack, asked with a signal; empty when it does not answer in 200 ms.
std::string StackOf(int tid) {
    answer.state.store(0, std::memory_order_relaxed);
    answer.tid = tid;
    answer.count = 0;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (syscall(SYS_tgkill, getpid(), tid, kSignal) != 0) {
        return {};
    }
    const long long until = NowMs() + 200;
    while (answer.state.load(std::memory_order_acquire) == 0) {
        if (NowMs() > until) {
            answer.tid = 0;
            return "(no answer: the signal is blocked or the thread is stopped)";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    answer.tid = 0;
    std::string stack;
    if (answer.in_guest == GUEST_CPU_IN_GUEST || answer.in_guest == GUEST_CPU_IN_HOST_CALL) {
        char text[64];
        std::snprintf(text, sizeof(text), "[guest rip %#llx%s] ",
                      static_cast<unsigned long long>(answer.guest_rip),
                      answer.in_guest == GUEST_CPU_IN_HOST_CALL ? ", in a host call" : "");
        stack += text;
    }
    stack += Where(answer.pc);
    // The unwinder starts in the handler: its frames up to the interrupted pc are left out.
    int first = 0;
    for (int i = 0; i < answer.count; ++i) {
        if (reinterpret_cast<std::uintptr_t>(answer.frames[i]) == answer.pc) {
            first = i + 1;
            break;
        }
    }
    if (first == 0) {
        first = answer.count > 2 ? 2 : answer.count; // OnSignal, the sigreturn trampoline
    }
    for (int i = first; i < answer.count; ++i) {
        stack += " < ";
        stack += Where(reinterpret_cast<std::uintptr_t>(answer.frames[i]));
    }
    return stack;
}

void Report(const char* why) {
    std::call_once(handler_installed, InstallHandler);
    std::printf("== Freeze: %s; the GPU side's state, the blocked threads and every thread's stack "
                "follow (BB_FREEZE_REPORT_S=0 turns this off)\n",
                why);
    std::printf("Freeze: %u frames shown, %llu draws, %llu submissions; frame limit %u FPS; "
                "bottleneck meter: %s\n",
                BbStats::frame_number.load(), static_cast<unsigned long long>(BbStats::draws.load()),
                static_cast<unsigned long long>(BbStats::submissions.load()),
                Lantern::Meter::FlipCap(), Lantern::Meter::Name(Lantern::Meter::Verdict()));
    Vulkan::Breadcrumbs::PrintProgress();
    std::fflush(stdout);
    if (runtime_blocked_report) {
        runtime_blocked_report(STDOUT_FILENO);
    }
    std::vector<int> tids;
    if (DIR* dir = opendir("/proc/self/task")) {
        while (const dirent* entry = readdir(dir)) {
            const int tid = std::atoi(entry->d_name);
            if (tid > 0 && tid != int(gettid())) {
                tids.push_back(tid);
            }
        }
        closedir(dir);
    }
    std::map<std::string, std::vector<std::string>> stacks;
    for (const int tid : tids) {
        std::string stack = StackOf(tid);
        if (stack.empty()) {
            continue; // the thread is gone
        }
        const std::string name = ThreadName(tid);
        stacks[stack].push_back((name.empty() ? "" : name + " ") + "#" + std::to_string(tid));
    }
    for (const auto& [stack, names] : stacks) {
        std::string list;
        for (std::size_t i = 0; i < names.size(); ++i) {
            list += (i ? ", " : "") + names[i];
        }
        std::printf("Freeze: %s: %s\n", list.c_str(), stack.c_str());
    }
    std::printf("== Freeze: end of report\n");
    std::fflush(stdout);
}

/// Milliseconds the process ran in the watch loop's last step (about 1 s): a longer gap means the
/// whole process was stopped (the app SIGSTOPs the game while it is paused or in the background)
/// or the phone slept; that time is not the game's, so the step counts as 0 and the waits start
/// again at the resume (the freeze report fired right after a resume from the background).
constexpr long long kStoppedGapMs = 3000;

long long RanMs(long long& previous) {
    const long long now = NowMs();
    const long long gap = now - previous;
    previous = now;
    return gap > kStoppedGapMs || gap < 0 ? -1 : gap;
}

void Watch() {
    const char* env = std::getenv("BB_FREEZE_REPORT_S");
    const long long limit_ms = (env ? std::atoll(env) : 10) * 1000;
    if (limit_ms <= 0) {
        return;
    }
    std::thread([limit_ms] {
        pthread_setname_np(pthread_self(), "bb:FreezeWatch");
        bool reported = false;
        long long previous = NowMs();
        long long seen_flip = last_flip_ms.load(std::memory_order_relaxed);
        long long frozen = 0; ///< ms without a flip, stopped time left out
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const long long ran = RanMs(previous);
            const long long flip = last_flip_ms.load(std::memory_order_relaxed);
            if (ran < 0) {
                frozen = 0; // stopped or asleep: count again from the resume
            } else if (flip != seen_flip) {
                frozen = std::min(ran, std::max(0LL, previous - flip));
            } else {
                frozen += ran;
            }
            seen_flip = flip;
            if (frozen < limit_ms) {
                reported = false;
            } else if (!reported) {
                char why[64];
                std::snprintf(why, sizeof(why), "no frame for %.1f s", frozen / 1000.0);
                Report(why);
                reported = true;
            }
        }
    }).detach();
}

} // namespace

void Start() {
    static std::once_flag first_frame_watch;
    std::call_once(first_frame_watch, [] {
        const char* env = std::getenv("BB_FIRST_FRAME_REPORT_S");
        const long long limit_s = env ? std::atoll(env) : 45;
        if (limit_s <= 0) {
            return;
        }
        std::thread([limit_s] {
            pthread_setname_np(pthread_self(), "bb:FirstFrame");
            // limit_s of the process's own running time (a stop while paused or in the
            // background during the start does not count; see RanMs).
            long long previous = NowMs(), ran_ms = 0;
            while (ran_ms < limit_s * 1000) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                ran_ms += std::max(0LL, RanMs(previous));
            }
            const auto drawn = BbStats::draws.load(std::memory_order_relaxed);
            if (last_flip_ms.load(std::memory_order_relaxed) == 0 || drawn < 200) {
                char why[128];
                std::snprintf(why, sizeof(why), "%lld s after the start the game has drawn %llu things (%s)",
                              limit_s, static_cast<unsigned long long>(drawn),
                              last_flip_ms.load() ? "it flips frames" : "no frame yet");
                Report(why);
            }
        }).detach();
    });
}

void NoteFlip() {
    last_flip_ms.store(NowMs(), std::memory_order_relaxed);
    std::call_once(watch_started, Watch);
}

} // namespace BbFreeze
