// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the bug-report hotkey's screenshot (gpu/shim/bbport_bug_report.h). The presenter asks for it when
// BugReport::TakeScreenshot says so.

#pragma once

#include <string>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

/// Records a copy of `image` (colour, in `layout`, which it keeps) into a host buffer on `scheduler`.
/// Once the GPU is past it, the pixels are copied out (scheduler's priority thread) and a thread of its own
/// writes <prefix>_<w>x<h>_<rgba|bgra>.raw, then calls BugReport::ScreenshotDone. Nothing waits.
void RecordBugScreenshot(const Instance& instance, Scheduler& scheduler, vk::Image image,
                         vk::ImageLayout layout, u32 width, u32 height, vk::Format format,
                         std::string prefix);

} // namespace Vulkan
