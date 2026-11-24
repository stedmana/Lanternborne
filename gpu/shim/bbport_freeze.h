// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: Lantern Engine's freeze watchdog (S4-24), for Android. When no frame is flipped for
// BB_FREEZE_REPORT_S seconds (10; 0 turns it off) once frames have started, or the game has drawn
// fewer than 200 things BB_FIRST_FRAME_REPORT_S seconds (45; 0: off) after the start, it prints
// the GPU side's state, the runtime's blocked-thread report and every thread's stack, grouped by
// identical stack. Each thread is asked with tgkill(SIGURG): its handler takes the interrupted pc,
// the unwinder's frames (bbport_backtrace.h) and, in the game's native code, the guest rip.
#pragma once

namespace BbFreeze {
/// At start (bbgpu_init): arms the first-frame watch.
void Start();
/// Every flip.
void NoteFlip();
} // namespace BbFreeze
