// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

/** GameExit: the last line of android-game.log says how the game ended (a crash, a kill from outside, a restart). */
public final class GameExitTest {
    private static int failed;
    private static void has(String what, String text, String... parts) {
        for (String p : parts)
            if (!text.contains(p)) { failed++; System.out.println("FAIL " + what + ": [" + text + "] lacks [" + p + "]"); }
    }
    private static void lacks(String what, String text, String part) {
        if (text.contains(part)) { failed++; System.out.println("FAIL " + what + ": [" + text + "] has [" + part + "]"); }
    }
    public static void main(String[] args) {
        has("normal", GameExit.describe(0, false), "Game ended: exit status 0", "quit normally");
        has("kill", GameExit.describe(137, false), "exit status 137", "SIGKILL", "low memory killer", "Last app exits");
        has("segv", GameExit.describe(139, false), "crashed", "signal 11", "SIGSEGV", "backtrace");
        has("abort", GameExit.describe(134, false), "crashed", "SIGABRT");
        has("bus", GameExit.describe(135, false), "crashed", "SIGBUS");
        has("term", GameExit.describe(143, false), "SIGTERM");
        has("other signal", GameExit.describe(128 + 10, false), "signal 10");
        has("own stop", GameExit.describe(1, false), "exit status 1", "stopped itself", "STOP:");
        has("by app", GameExit.describe(137, true), "stopped by the app");
        lacks("by app is no crash", GameExit.describe(139, true), "crashed");
        lacks("big code is no signal", GameExit.describe(255, false), "signal");
        for (String line : new String[] {GameExit.describe(0, false), GameExit.describe(137, false), GameExit.describe(139, true)})
            if (!line.startsWith("Game ended: ")) { failed++; System.out.println("FAIL prefix: " + line); }
        if (!"SIGSEGV".equals(GameExit.signalName(11)) || GameExit.signalName(40) != null) { failed++; System.out.println("FAIL signalName"); }
        System.out.println(failed == 0 ? "GameExitTest: all passed" : "GameExitTest: " + failed + " failed");
        System.exit(failed == 0 ? 0 : 1);
    }
}
