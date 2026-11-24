// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the graphics queue's busy time for the bottleneck meter (lantern_meter.h; Lantern
// Engine's vk_gpu_busy, adapted). Each submission of the watched scheduler is wrapped in two small
// pre-recorded command buffers: a top-of-pipe timestamp before its segments, a bottom-of-pipe one
// after them. Done submissions are read in order (no waits) and the union of their spans is the
// GPU busy time. Only while the meter is on (BB_FRAME_STATS=1, not BB_METER=0).
#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
class Scheduler;
} // namespace Vulkan

namespace Vulkan::GpuBusy {
void Init(const Instance& instance, Scheduler& watched);
/// At a submission of `owner` (its timeline value `tick`): `cmdbufs` holds `count` command
/// buffers and has room for two more. Returns the new count (count + 2 when stamped).
u32 Wrap(const Scheduler* owner, vk::CommandBuffer* cmdbufs, u32 count, u64 tick);
} // namespace Vulkan::GpuBusy
