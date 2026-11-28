// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the bug-report hotkey's native half (the app's Touchpad + L3 hold; BugReport.java builds the zip).
//
// Always on unless BB_BUG_HOTKEY=0: a ring of the last 4096 shown frames (time, frame time, write-tracker
// faults, draws and submissions of the frame; a few relaxed loads and one 32-byte store per frame).
// bbgpu_bug_mark (the pad file's "bugmark=N" token, gpu/bbgpu.h) then, on a thread of its own:
//   1. writes "BUG MARK #N <local time> frame <F> area <mAA_BB|unknown>" to the game log and flushes it;
//   2. asks the presenter for the next shown frame (raw pixels, logs/bug-N-screen_<w>x<h>_<rgba|bgra>.raw);
//   3. writes the last 60 s of the ring to logs/bug-N-frames.csv;
//   4. writes logs/bug-N.ready (key=value lines: what was written) once the frame is there, or after 3 s.
// With BB_BUG_HOTKEY=0 there is no ring and a mark only writes logs/bug-N.off.

#pragma once

#include <string>

namespace BugReport {

/// Not switched off (BB_BUG_HOTKEY=0).
[[nodiscard]] bool On();

/// A mark from the game itself (the overlay's "Save a bug report" button): the next mark number (at least the
/// current Unix time, as the app's marks are), without an area.
void MarkNow();

/// The presenter: a game frame is being shown.
void NoteFrame();

/// The presenter: a screenshot of the frame being shown is wanted. Returns the file path without its
/// "_<w>x<h>_<format>.raw" tail and clears the request.
[[nodiscard]] bool TakeScreenshot(std::string& path_prefix);

/// The screenshot's writer: the file is complete (`ok`) or could not be made.
void ScreenshotDone(bool ok, const std::string& file);

} // namespace BugReport
