// SPDX-License-Identifier: GPL-2.0-or-later
// bbport BB_FLIP_CHECK=1: for BB_FLIP_EARLY. Counts guest memory pages the decoder uploads that the
// guest wrote after it submitted the flip of a frame the decoder had not yet passed, i.e. data
// the frame's still undecoded commands read, changed by a game that was told the frame was done.
// Epochs: `guest_flips` counts sceVideoOutSubmitFlip calls, `decoded_flips` the flips the GPU
// command thread has processed. A CPU-modified mark made at epoch g belongs to a frame the decoder
// reads while decoded_flips < g. Command buffers are copied at submit (BB_COPY_GPU_BUFFERS), so
// only the data they point at is exposed. Pages in the "hot" set (the game rewrites them every
// frame, so the port does not trap them) carry no write time: counted apart, "uncertain".
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <cstdlib>

namespace BbFlipCheck {
inline bool Enabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_FLIP_CHECK");
        return env && env[0] == '1';
    }();
    return on;
}
struct State {
    std::atomic<std::uint32_t> guest_flips{0};
    std::atomic<std::uint32_t> decoded_flips{0};
    std::atomic<std::uint64_t> uploaded_pages{0};
    std::atomic<std::uint64_t> hazard_pages{0};   ///< written after the flip of a still-undecoded frame
    std::atomic<std::uint64_t> hot_pages{0};      ///< uploaded hot pages while a flip is undecoded (uncertain)
    std::atomic<std::uint64_t> exposed_uploads{0}; ///< uploads while some flip is undecoded
};
inline State& Get() {
    static State state;
    return state;
}
/// A flip leaves the guest / is processed by the decoder.
inline void GuestFlip() {
    if (Enabled()) Get().guest_flips.fetch_add(1, std::memory_order_acq_rel);
}
inline void DecodedFlip() {
    if (Enabled()) Get().decoded_flips.fetch_add(1, std::memory_order_acq_rel);
}
inline std::uint32_t Stamp() {
    return Get().guest_flips.load(std::memory_order_acquire);
}
/// One uploaded page: `stamp` its CPU-write epoch (0: unknown), `hot` it is a hot page.
inline void OnUploadPage(std::uint32_t stamp, bool hot) {
    auto& s = Get();
    const std::uint32_t decoded = s.decoded_flips.load(std::memory_order_acquire);
    s.uploaded_pages.fetch_add(1, std::memory_order_relaxed);
    if (s.guest_flips.load(std::memory_order_acquire) > decoded) {
        s.exposed_uploads.fetch_add(1, std::memory_order_relaxed);
        if (hot) s.hot_pages.fetch_add(1, std::memory_order_relaxed);
    }
    if (!hot && stamp > decoded) s.hazard_pages.fetch_add(1, std::memory_order_relaxed);
}
/// Every few seconds, from the flip path.
inline void Report() {
    if (!Enabled()) return;
    static std::atomic<std::uint64_t> next{0};
    static auto start = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const std::uint64_t sec = std::uint64_t(std::chrono::duration<double>(now - start).count());
    std::uint64_t n = next.load();
    if (sec < n || !next.compare_exchange_strong(n, sec + 5)) return;
    auto& s = Get();
    std::printf("Flip check: %llu pages uploaded, %llu while a flip was undecoded, %llu of them hot "
                "(uncertain), %llu written by the guest after the flip of an undecoded frame (hazard)\n",
                (unsigned long long)s.uploaded_pages.exchange(0), (unsigned long long)s.exposed_uploads.exchange(0),
                (unsigned long long)s.hot_pages.exchange(0), (unsigned long long)s.hazard_pages.exchange(0));
}
} // namespace BbFlipCheck
