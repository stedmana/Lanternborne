// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

/** How the game process ended, in words, for the last line of android-game.log (MainActivity's log thread) so a report
 *  says why a log stops. The game runs under /system/bin/sh (run-bionic.sh), whose exit status is 128+N when the game
 *  died of signal N. Plain Java, no Android classes: tested on the host (tests/android-report). */
final class GameExit {
    private GameExit() {}

    /** The log line ("Game ended: ..."). code: the launch script's exit status; byApp: the app stopped the game itself
     *  (a restart for a setting, quitting, a new start), so a kill is expected. */
    static String describe(int code, boolean byApp) {
        String head = "Game ended: exit status " + code;
        if (byApp) return head + " (stopped by the app: a restart, a new start or quitting)";
        if (code == 0) return head + " (the game quit normally)";
        if (code > 128 && code < 128 + 65) {
            int sig = code - 128;
            String name = signalName(sig);
            switch (sig) {
                case 9:
                    return head + " (killed by signal 9, SIGKILL, from outside the game: usually Android freeing memory"
                        + " (the low memory killer), overheating protection, or the app being force-stopped. The report's"
                        + " \"Last app exits\" lines say which, when Android recorded it)";
                case 4: case 5: case 6: case 7: case 8: case 11: case 31:
                    return head + " (crashed: signal " + sig + ", " + name + "; the game's own crash lines and backtrace, when"
                        + " it could write them, are just above)";
                case 15:
                    return head + " (terminated: signal 15, SIGTERM, asked to stop from outside the game)";
                default:
                    return head + " (signal " + sig + (name != null ? ", " + name : "") + ")";
            }
        }
        return head + " (the game stopped itself; the lines above say why, look for STOP: or an error)";
    }

    static String signalName(int sig) {
        switch (sig) {
            case 1: return "SIGHUP"; case 2: return "SIGINT"; case 3: return "SIGQUIT"; case 4: return "SIGILL";
            case 5: return "SIGTRAP"; case 6: return "SIGABRT"; case 7: return "SIGBUS"; case 8: return "SIGFPE";
            case 9: return "SIGKILL"; case 11: return "SIGSEGV"; case 13: return "SIGPIPE"; case 15: return "SIGTERM";
            case 31: return "SIGSYS";
            default: return null;
        }
    }
}
