package com.ducvd89.bloodborne;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Date;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** The in-app benchmark run (docs/BENCH_NOCLIP_PLAN.md, sections 6 and 8), on its own thread. It does what tools/dev/bench/benchrun.sh does, inside
 *  the app's own storage: back up the player's save and settings once (BenchStore.backup, with a marker so that a crash is repaired at the next
 *  start), then for every run of the plan: put the benchmark pack's save and the run's settings in (the player's bbport.ini, the sweep's baseline
 *  edits and the one changed setting, infinite health), start the game, press Cross at the title through the pad file until the world is loaded,
 *  let the game start the route by itself (BB_BENCH_AUTOSTART; the pad-file token bench_go is a fallback), read the "bench:" lines of the game
 *  log, stop the game and store the record. After the last run (or a cancel) the save and settings are put back, once. */
final class BenchRunner {
    interface Host {
        File base();
        /** The folder of the player's save (savedata root + SAVE_REL), whether it exists or not. */
        File saveDir();
        /** Download, or null without storage access. */
        File downloads();
        boolean onlinePlay();
        boolean gameRunning();
        boolean framesStarted();
        /** Starts the game as the app does (blocking until the process is launched); the game is running afterwards if it could start. */
        void startGame();
        /** Stops it (blocking: the process is gone afterwards). */
        void stopGame();
        /** Button names or tokens for the pad file ("cross", "bench_go"; "" lets go). Any thread. */
        void pad(String tokens);
        /** The state the run is in, for the chip on the screen and the menu (any thread). */
        void status(String text);
        BenchRunner.Battery battery();
        /** app_version, native_code, frame_generation: what only the app knows. */
        Map<String, String> facts();
        /** The run is over (any thread); the game is stopped and the save and settings are back, or restoreProblem says why not. */
        void finished(Result result);
    }
    static final class Battery {
        long percent = -1;
        boolean charging;
        double tempC = Double.NaN;
        Map<String, Object> toMap() {
            Map<String, Object> m = new LinkedHashMap<>();
            m.put("percent", percent);
            m.put("charging", charging);
            m.put("temp_c", Double.isNaN(tempC) ? null : (Object) tempC);
            return m;
        }
    }
    /** What a sweep adds to its runs' records. */
    static final class SweepInfo {
        String sweepId;
        String baselineRunId;        // set when the baseline run is skipped: the stored run the variations compare with
        double cooldownC;            // > 0: wait between runs until the battery is below this (Celsius)
    }
    static final class Result {
        boolean ok;              // every planned run was measured to its end
        boolean cancelled;
        String message;          // what to tell the player
        String runId;            // the last saved record, null when nothing was saved
        final List<String> runIds = new ArrayList<>();
        int planned;
        String restoreProblem;   // null: the save and settings are back
    }

    /** From the game's start: the first Cross at the title is pressed after this, then again every CROSS_EVERY_MS until the world is loaded. */
    private static final long FIRST_CROSS_MS = 30_000, CROSS_EVERY_MS = 10_000, CROSS_HOLD_MS = 300, GO_FALLBACK_MS = 120_000, POLL_MS = 1_000;
    private static final int MAX_CROSSES = 24;
    private static final Pattern STOP_LINE = Pattern.compile("^bench: stop (\\d+)/(\\d+) lap (\\d+) warp");

    /** A run is under way in this process: the start-up repair (recoverAtStart) leaves its marker alone. */
    private static volatile boolean active;
    private final Host host;
    private final File base;
    private volatile boolean cancel, stopAfter;
    private volatile String progress = "";
    private volatile boolean running;

    BenchRunner(Host host) { this.host = host; this.base = host.base(); }

    /** A run is under way in this process (the start-up repair and the resume offer leave it alone). */
    static boolean activeRun() { return active; }
    boolean running() { return running; }
    String progress() { return progress; }
    /** Ends the run at once (the game is stopped, what was measured so far is kept when complete) and puts everything back. */
    void cancel() { cancel = true; }
    /** Ends a sweep after the run that is under way. */
    void stopAfterThisRun() { stopAfter = true; }
    boolean stopRequested() { return stopAfter; }

    private void say(String text) { progress = text; host.status(text); }

    /** Starts the plan on a new thread. sweep: null for a single run (items then holds one item). */
    void start(BenchStore.Pack pack, int laps, List<BenchSweep.Item> items, SweepInfo sweep) { start(pack, laps, items, sweep, null); }
    /** state: the saved sweep to continue (its done runs are skipped), or null (a new sweep makes its own). */
    void start(BenchStore.Pack pack, int laps, List<BenchSweep.Item> items, SweepInfo sweep, BenchResume.State state) {
        if (running) return;
        running = true;
        active = true;
        cancel = false;
        stopAfter = false;
        Thread thread = new Thread(() -> {
            Result r;
            try { r = run(pack, laps, items, sweep, state); }
            catch (Throwable t) {
                android.util.Log.e("Bloodborne", "benchmark: " + t, t);
                r = new Result();
                r.message = "The benchmark failed: " + t;
                r.restoreProblem = BenchStore.restore(base);
            }
            running = false;
            active = false;
            progress = "";
            host.finished(r);
        }, "Bloodborne-bench");
        thread.setDaemon(true);
        thread.start();
    }

    /** At the app's start, before the game: a run that did not end (a crash, the phone restarting) is undone. A message for the player, or null. */
    static String recoverAtStart(File base) {
        if (active || !BenchStore.runUnderWay(base)) return null;
        killStrayGame();
        String problem = BenchStore.restore(base);
        return problem == null ? "Your save and settings were put back after an unfinished benchmark run." : problem;
    }
    /** A game process the app lost track of (the app was killed during a run) would write into the save while it is restored. */
    private static void killStrayGame() {
        File[] procs = new File("/proc").listFiles();
        if (procs == null) return;
        for (File p : procs) {
            String name = p.getName();
            if (!name.matches("[0-9]+")) continue;
            try {
                String cmd = new String(Files.readAllBytes(new File(p, "cmdline").toPath()), StandardCharsets.ISO_8859_1);
                if (cmd.contains("/bbport/bionic/bin/bb-probe") || cmd.contains("bbport/run-bionic.sh")) android.os.Process.killProcess(Integer.parseInt(name));
            } catch (Exception ignored) {}
        }
        sleep(500);
    }

    private Result run(BenchStore.Pack pack, int laps, List<BenchSweep.Item> items, SweepInfo sweep, BenchResume.State st) throws Exception {
        Result r = new Result();
        r.planned = items.size();
        if (host.onlinePlay()) { r.message = "Turn Online play off first: the benchmark plays offline."; return r; }
        String route = pack.route != null ? new String(Files.readAllBytes(pack.route.toPath()), StandardCharsets.UTF_8) : BenchStore.BUNDLED_ROUTE;
        int stops = BenchStore.countStops(route);
        if (stops == 0) { r.message = "The route has no stops."; return r; }

        say("Benchmark: backing up your save and settings...");
        host.stopGame();
        File saveDir = host.saveDir();
        boolean installed = false, allComplete = true;
        String why = null;
        try {
            BenchStore.backup(base, saveDir, BenchStore.newId(new Date()));
            installed = true;
            File bk = BenchStore.backupDir(base);
            File original = new File(bk, "bionic-local.sh");
            String localOriginal = original.isFile() ? new String(Files.readAllBytes(original.toPath()), StandardCharsets.UTF_8) : "";
            File bench = new File(base, "bench");
            if (!bench.isDirectory() && !bench.mkdirs()) throw new IOException("Cannot create " + bench);
            SafeWrite.write(new File(bench, BenchStore.ROUTE_NAME), route);
            SafeWrite.write(new File(base, "bionic-local.sh"), BenchStore.localScript(localOriginal, BenchStore.benchEnv(laps)));
            List<String> userEnv = new ArrayList<>();
            for (String line : localOriginal.split("\r?\n")) {
                String t = line.trim();
                if (!t.isEmpty() && !t.startsWith("#") && !t.equals("true") && !t.toLowerCase().matches(".*(pass|token|secret|key|auth).*")) userEnv.add(t);
            }

            if (sweep != null && st == null) { st = BenchResume.create(sweep.sweepId, sweep.baselineRunId, sweep.cooldownC, laps, items); BenchResume.save(base, st); }
            for (int i = 0; i < items.size(); ++i) {
                if (st != null && !st.items.get(i).pending()) continue; // done in an earlier part of the sweep, or skipped
                BenchSweep.Item item = items.get(i);
                String prefix = items.size() > 1 ? "Run " + (i + 1) + " of " + items.size() + " (" + item.label + "): " : "";
                // this run's settings: the player's own file, the sweep's edits and its one change, infinite health
                File ini = new File(base, "bbport.ini");
                if (new File(bk, "bbport.ini").isFile()) SafeWrite.write(ini, Files.readAllBytes(new File(bk, "bbport.ini").toPath()));
                for (Map.Entry<String, String> e : item.changes.entrySet()) BenchStore.setIni(ini, e.getKey(), e.getValue());
                BenchStore.setIni(ini, "cheat_health", "1");
                say(prefix + "putting the benchmark save in...");
                SaveBackup.restore(saveDir, pack.save);

                Map<String, Object> run = new LinkedHashMap<>();
                String id = BenchStore.newId(new Date());
                run.put("format", 2L);
                run.put("id", id);
                run.put("time_ms", System.currentTimeMillis());
                Map<String, String> facts = host.facts();
                run.put("app_version", facts.get("app_version"));
                run.put("native_code", facts.get("native_code"));
                run.put("frame_generation", facts.get("frame_generation"));
                if (sweep != null) {
                    run.put("sweep_id", sweep.sweepId);
                    run.put("sweep_role", item.baseline ? "baseline" : "variation");
                    run.put("sweep_label", item.label);
                    run.put("sweep_key", item.key);
                    run.put("sweep_value", item.value);
                    run.put("sweep_baseline_id", item.baseline ? id : st.baselineRunId);
                    run.put("sweep_index", (long) (i + 1));
                    run.put("sweep_total", (long) items.size());
                }
                run.put("settings", new LinkedHashMap<String, Object>(BenchStore.publicSettings(BenchStore.readIni(ini))));
                run.put("env_extra", userEnv);
                Battery start = host.battery();
                run.put("battery_start", start.toMap());
                run.put("gpu_clock_cap", gpuClockCap());
                run.put("route", pack.route != null ? "pack route.bbstops (" + stops + " stops)" : "bundled route1 (" + stops + " stops)");
                run.put("laps", (long) laps);
                run.put("stop_s", (long) BenchStore.STOP_S);
                run.put("settle_s", (long) BenchStore.SETTLE_S);
                run.put("pack", pack.dir.getName() + " (" + pack.saveFiles + " save files)");

                List<String> events = new ArrayList<>();
                long t0 = System.currentTimeMillis();
                say(prefix + "starting the game...");
                events.add("0 s: starting the game");
                if (st != null) BenchResume.start(base, st, i);
                host.startGame();
                if (!host.gameRunning()) throw new IOException("The game could not start (open the menu for the reason).");
                File log = new File(base, "logs/android-game.log");
                Outcome out = monitor(log, stops, laps, prefix, t0, events);
                why = out.why;
                say(prefix + "stopping the game...");
                host.pad("");
                host.stopGame();

                BenchStore.LogFacts lf = BenchStore.parseLog(out.lines);
                run.put("battery_end", host.battery().toMap());
                run.put("gpu_clock_cap_end", gpuClockCap());
                run.put("gpu_driver", lf.driver);
                run.put("gpu_device", lf.device);
                run.put("kgsl", lf.kgsl);
                run.put("windows", new ArrayList<Object>(lf.windows));
                run.put("bench_log", new ArrayList<Object>(lf.bench));
                run.put("app_events", events);
                boolean complete = out.done && hasAllWindows(lf.windows, stops, laps);
                boolean crashedRun = !complete && !cancel && "the game stopped".equals(why);
                run.put("status", complete ? "ok" : cancel ? "cancelled" : "incomplete");
                run.put("note", complete ? "" : (why == null ? "the game ended early" : why));
                boolean saved = false; // the result file was actually written (not just the sweep state)
                if (crashedRun && st != null) {
                    BenchResume.crashed(base, st, i, facts.get("app_version")); // the crashed run is stored as such; it is retried or skipped on resume
                } else if (!lf.windows.isEmpty() && !cancel) {
                    try { BenchStore.saveRun(base, run); r.runId = id; r.runIds.add(id); saved = true; }
                    catch (IOException e) { r.message = "A run could not be saved: " + e.getMessage(); }
                }
                if (complete && st != null && saved) BenchResume.done(base, st, i, id); // mark done only if the result was saved
                else if (st != null && !crashedRun) BenchResume.interrupted(base, st);   // a save failure is retried, not forgotten
                if (!complete) { allComplete = false; break; }
                if (complete && !saved) allComplete = false; // a measured run whose result could not be stored is not a finished sweep
                if (cancel || stopAfter) break;
                if (i + 1 < items.size() && sweep != null && sweep.cooldownC > 0) coolDown(sweep.cooldownC, prefix);
                if (cancel || stopAfter) break;
            }
            if (st != null && st.pendingCount() == 0) BenchResume.clear(base); // every run is done or skipped
            r.cancelled = cancel;
            // ok counts every planned run measured AND saved; a resumed sweep includes runs saved in an earlier session.
            r.ok = allComplete && !cancel
                && (st == null ? r.runIds.size() == items.size() : st.doneCount() == items.size()); // ok = every run measured AND saved; a skipped crashed run is not "done"
            if (r.message == null) {
                if (r.ok) r.message = items.size() > 1 ? "The sweep finished: " + items.size() + " runs." : "The benchmark finished.";
                else if (cancel) r.message = "The benchmark was cancelled.";
                else if (stopAfter && st != null && r.runIds.size() < items.size() && why == null) r.message = "The sweep was stopped after " + st.doneCount() + " of " + items.size() + " runs.";
                else if (stopAfter && st == null && r.runIds.size() < items.size() && why == null) r.message = "The sweep was stopped after " + r.runIds.size() + " of " + items.size() + " runs.";
                else r.message = "The benchmark did not finish (" + (why == null ? "the game ended early" : why) + "); "
                    + (st == null ? r.runIds.size() : st.doneCount()) + " of " + items.size() + " runs were saved.";
            }
        } catch (Throwable t) {
            android.util.Log.e("Bloodborne", "benchmark: " + t, t);
            r.message = "The benchmark failed: " + t.getMessage();
            try { host.pad(""); host.stopGame(); } catch (Throwable ignored) {}
        } finally {
            if (installed || BenchStore.runUnderWay(base)) {
                say("Benchmark: putting your save and settings back...");
                try { host.stopGame(); } catch (Throwable ignored) {}
                r.restoreProblem = BenchStore.restore(base);
            }
        }
        return r;
    }

    private static final class Outcome {
        final List<String> lines = new ArrayList<>();
        boolean done;
        String why;
    }

    /** Watches one game start: presses Cross at the title, reads the log, ends at "bench: done", a timeout, a stopped game or a cancel. */
    private Outcome monitor(File log, int stops, int laps, String prefix, long t0, List<String> events) {
        Outcome o = new Outcome();
        long timeout = FIRST_CROSS_MS + 200_000 + (long) laps * stops * (BenchStore.STOP_S + BenchStore.SETTLE_S + 3) * 1000L + 120_000;
        long offset = 0, nextCross = t0 + FIRST_CROSS_MS, goAt = t0 + GO_FALLBACK_MS;
        int presses = 0;
        boolean worldReady = false, started = false, framesNoted = false, stopsLine = false;
        String lastState = "";
        while (true) {
            long now = System.currentTimeMillis();
            long el = (now - t0) / 1000;
            if (cancel) { o.why = "cancelled"; break; }
            if (!host.gameRunning()) { o.why = "the game stopped"; break; }
            if (now - t0 > timeout) { o.why = "timeout after " + (timeout / 1000) + " s"; break; }
            offset = readNew(log, offset, o.lines);
            for (int i = o.lines.size() - 1; i >= 0 && !(worldReady && started && stopsLine); --i) {
                String l = o.lines.get(i);
                if (l.startsWith("bench: world ready")) worldReady = true;
                if (l.startsWith("bench: start")) started = true;
                if (l.startsWith("bench: stops play")) stopsLine = true;
            }
            if (!framesNoted && host.framesStarted()) { framesNoted = true; events.add(el + " s: the game shows its first frame"); }
            if (hasLine(o.lines, "bench: done")) { o.done = true; break; }
            if (!stopsLine && now - t0 > 90_000) { o.why = "the game did not report the benchmark (the native code needs the BBSC hook catalog; see the log)"; break; }

            String state;
            if (started) {
                state = "measuring";
                for (int i = o.lines.size() - 1; i >= 0; --i) {
                    Matcher m = STOP_LINE.matcher(o.lines.get(i));
                    if (m.find()) { state = "running stop " + m.group(1) + "/" + m.group(2) + ", lap " + m.group(3) + " of " + laps; break; }
                }
            } else if (worldReady) state = "the world is loaded, starting";
            else if (presses > 0) state = "loading the save (Cross pressed " + presses + (presses == 1 ? " time)" : " times)");
            else state = "waiting for the title screen (" + el + " s)";
            if (!state.equals(lastState)) {
                boolean waiting = state.startsWith("waiting");
                if (!waiting || !lastState.startsWith("waiting") || el % 5 == 0) say(prefix + state);
                if (!waiting || !lastState.startsWith("waiting")) events.add(el + " s: " + state);
                lastState = state;
            }
            if (!worldReady && !started && now >= nextCross && presses < MAX_CROSSES) {
                // The title may come at any time after the first frames (a first start builds shaders for a minute): one Cross every 10 s until the
                // shim says the world is loaded. Before the world exists nothing is on screen that a Cross can hurt.
                ++presses;
                host.pad("cross");
                sleep(120);
                String pad = readPad();
                events.add(el + " s: Cross #" + presses + ", pad file now: " + pad);
                android.util.Log.i("Bloodborne", "benchmark: Cross #" + presses + " at " + el + " s, pad file: " + pad);
                sleep(CROSS_HOLD_MS - 120);
                host.pad("");
                nextCross = System.currentTimeMillis() + CROSS_EVERY_MS;
                continue;
            }
            if (!started && now >= goAt) {
                host.pad("bench_go"); sleep(1500); host.pad("");
                events.add(el + " s: bench_go sent (the world was not reported ready)");
                goAt = now + 60_000;
            }
            sleep(POLL_MS);
        }
        readNew(log, offset, o.lines);
        if (hasLine(o.lines, "bench: done")) o.done = true;
        return o;
    }

    private String readPad() {
        try { return new String(Files.readAllBytes(new File(base, "android-pad.state").toPath()), StandardCharsets.US_ASCII).trim(); }
        catch (IOException e) { return "(cannot read: " + e.getMessage() + ")"; }
    }

    /** Between two runs: waits (at most 20 minutes) until the battery is cooler than the limit. */
    private void coolDown(double limit, String prefix) {
        long end = System.currentTimeMillis() + 20 * 60_000L;
        while (!cancel && !stopAfter && System.currentTimeMillis() < end) {
            double t = host.battery().tempC;
            if (Double.isNaN(t) || t < limit) return;
            say(prefix + "cooling down: the battery is " + String.format(java.util.Locale.ROOT, "%.1f", t) + " C, waiting for " + String.format(java.util.Locale.ROOT, "%.0f", limit) + " C");
            sleep(10_000);
        }
    }

    /** Complete only if every stop of every lap has a measured window with frames>0 (a frames=0 summary does not count). */
    private static boolean hasAllWindows(List<Map<String, Object>> ws, int stops, int laps) {
        if (ws.size() < stops * laps) return false;
        boolean[][] seen = new boolean[stops + 1][laps + 1];
        for (Map<String, Object> w : ws) {
            long stop = BenchStore.lng(w, "stop"), lap = BenchStore.lng(w, "lap"), frames = BenchStore.lng(w, "frames");
            if (frames <= 0) return false; // a window with no frames is not measured
            if (stop < 1 || stop > stops || lap < 1 || lap > laps) return false;
            seen[(int) stop][(int) lap] = true;
        }
        for (int s = 1; s <= stops; ++s) for (int l = 1; l <= laps; ++l) if (!seen[s][l]) return false;
        return true;
    }

    private static boolean hasLine(List<String> lines, String prefix) {
        for (int i = lines.size() - 1; i >= 0; --i) if (lines.get(i).startsWith(prefix)) return true;
        return false;
    }
    private static void sleep(long ms) { try { Thread.sleep(ms); } catch (InterruptedException e) { Thread.currentThread().interrupt(); } }

    /** The log's new complete lines since offset (kept: only the ones the run needs); returns the new offset. */
    private static long readNew(File log, long offset, List<String> lines) {
        try (RandomAccessFile f = new RandomAccessFile(log, "r")) {
            long length = f.length();
            if (length < offset) offset = 0;
            if (length == offset) return offset;
            byte[] data = new byte[(int) Math.min(length - offset, 4_000_000)];
            f.seek(offset);
            f.readFully(data);
            int end = data.length;
            while (end > 0 && data[end - 1] != '\n') --end; // a half line waits for the next read
            if (end == 0) return offset;
            for (String line : new String(data, 0, end, StandardCharsets.UTF_8).split("\n")) {
                if (line.startsWith("bench: ") || line.startsWith("GPU driver:") || line.startsWith("GPU: ")) lines.add(line.endsWith("\r") ? line.substring(0, line.length() - 1) : line);
            }
            return offset + end;
        } catch (IOException e) { return offset; }
    }

    /** The GPU's top clock as the kernel reports it (kgsl max_gpuclk, Hz), or "unknown" when this app may not read it. */
    static String gpuClockCap() {
        try {
            String s = new String(Files.readAllBytes(new File("/sys/class/kgsl/kgsl-3d0/max_gpuclk").toPath()), StandardCharsets.UTF_8).trim();
            long hz = Long.parseLong(s);
            return (hz / 1_000_000) + " MHz (max_gpuclk)";
        } catch (Exception e) { return "unknown"; }
    }
}
