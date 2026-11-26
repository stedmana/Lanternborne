// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <deque>
#include <functional>

#include "common/debug.h"
#include "common/polyfill_thread.h"
#include "core/libraries/videoout/video_out.h"

#include <condition_variable>
#include <mutex>
#include <queue>

namespace Vulkan {
struct Frame;
}

namespace Libraries::VideoOut {

struct VideoOutPort {
    SceVideoOutResolutionStatus resolution;
    std::array<VideoOutBuffer, MaxDisplayBuffers> buffer_slots;
    std::array<u64, MaxDisplayBuffers> buffer_labels; // should be contiguous in memory
    static_assert(sizeof(buffer_labels[0]) == 8u);
    std::array<BufferAttributeGroup, MaxDisplayBufferGroups> groups;
    FlipStatus flip_status;
    SceVideoOutVblankStatus vblank_status;
    std::vector<Kernel::OrbisKernelEqueue> flip_events;
    std::vector<Kernel::OrbisKernelEqueue> vblank_events;
    std::mutex vo_mutex;
    std::mutex port_mutex;
    std::condition_variable vo_cv;
    std::condition_variable vblank_cv;
    int flip_rate = 0;
    int prev_index = -1;
    // bbport: flips submitted but not yet processed by the present thread, per buffer. The flip
    // label of a buffer may only be reset while no newer flip of that buffer is in flight,
    // otherwise (A,B,A) resets the label the GPU already wrote for the second A flip.
    std::array<std::atomic<u32>, MaxDisplayBuffers> flips_in_flight{};
    /// bbport BB_FLIP_EARLY: flips whose count and event were reported when the guest submitted
    /// them; FlipDone skips that part once for each.
    std::atomic<s32> early_reports{0};
    /// bbport BB_FLIP_EARLY=2: flips queued for the present thread / flips reported to the guest.
    std::atomic<u64> flips_queued{0}, flips_reported{0}, flips_presented{0};
    std::mutex report_mutex;
    std::deque<std::pair<s64, bool>> unreported; ///< (flip arg, eop) of the queued flips not reported yet
    bool is_open = false;
    bool is_hdr = false;

    s32 FindFreeGroup() const {
        s32 index = 0;
        while (index < groups.size() && groups[index].is_occupied) {
            index++;
        }
        return index;
    }

    bool IsVoLabel(const u64* address) const {
        const u64* start = &buffer_labels[0];
        const u64* end = &buffer_labels[MaxDisplayBuffers - 1];
        return address >= start && address <= end;
    }

    void WaitVoLabel(auto&& pred) {
        std::unique_lock lk{vo_mutex};
        vo_cv.wait(lk, pred);
    }

    void SignalVoLabel() {
        std::scoped_lock lk{vo_mutex};
        vo_cv.notify_one();
    }

    [[nodiscard]] int NumRegisteredBuffers() const {
        return std::count_if(buffer_slots.cbegin(), buffer_slots.cend(),
                             [](auto& buffer) { return buffer.group_index != -1; });
    }
};

struct ServiceThreadParams {
    u32 unknown;
    bool set_priority;
    u32 priority;
    bool set_affinity;
    u64 affinity;
};

class VideoOutDriver {
public:
    VideoOutDriver(u32 width, u32 height);
    ~VideoOutDriver();

    int Open(const ServiceThreadParams* params);
    void Close(s32 handle);

    VideoOutPort* GetPort(s32 handle);

    int RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses, s32 bufferNum,
                        const BufferAttribute* attribute);
    int UnregisterBuffers(VideoOutPort* port, s32 attributeIndex);
    int ChangeBufferAttribute(VideoOutPort* port, s32 bufferIndex,
                              const BufferAttribute* attribute);

    bool SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop = false);

private:
    struct Request {
        Vulkan::Frame* frame;
        Vulkan::Frame* generated = nullptr; ///< bbport: frame generation, shown half a frame first
        VideoOutPort* port;
        s64 flip_arg;
        s32 index;
        bool eop;
        bool early = false; ///< bbport BB_FLIP_EARLY=2: count and event already reported
        u64 seq = 0;        ///< bbport BB_FLIP_EARLY=2: the flip's place in the queue

        operator bool() const noexcept {
            return frame != nullptr;
        }
    };

    void Flip(const Request& req);
    /// The flip's status and events for the guest (after its present with low latency).
    void FlipDone(const Request& req);
    /// The count, pending number and event of a flip (the part BB_FLIP_EARLY moves forward).
    void ReportFlip(VideoOutPort* port, s64 flip_arg, bool eop);
    /// BB_FLIP_EARLY=2: reports the queued flips up to `seq` in order (those not reported yet).
    void ReportFlipsUpTo(VideoOutPort* port, u64 seq);
    void DrawBlankFrame(); // Video port out not open
    void DrawLastFrame();  // Used when there is no flip request
    void SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop = false);
    void PresentThread(std::stop_token token);
    /// bbport: runs presenter work (acquire, blit, vkQueuePresent) off the vblank thread, in
    /// order. Acquire and present block while the GPU is the bottleneck (much longer on NVIDIA);
    /// on the vblank thread that delayed the guest's vblank events and its frame timing jumped.
    /// The presenter's frame pool still bounds how far the GPU command thread runs ahead.
    void SwapThread(std::stop_token token);
    void RunPresenter(std::function<void()> work, bool if_idle = false);

    std::mutex swap_mutex;
    std::condition_variable_any swap_cv;
    std::deque<std::function<void()>> swap_queue;
    bool swap_busy = false;
    bool separate_swap = true;
    std::jthread swap_thread; ///< before present_thread: destroyed after it

    std::mutex mutex;
    std::condition_variable request_cv; ///< bbport: a flip was queued (immediate flips)
    std::condition_variable request_taken; ///< bbport: a flip left the queue (low latency)
    VideoOutPort main_port{};
    std::jthread present_thread;
    std::queue<Request> requests;
};

} // namespace Libraries::VideoOut
