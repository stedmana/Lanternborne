package com.ducvd89.bloodborne;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** The export of the stored benchmark runs: one zip with the JSON records (one array file and one file per run), a flat CSV (one row per run,
 *  stop and lap, every setting a column), a CSV with one row per run (averages and the change against the baseline) and a README that
 *  describes the columns, so that the file can be handed to someone (or Claude) for analysis. No Android classes (tested on a desktop JDK). */
final class BenchExport {
    private BenchExport() {}

    static final String[] FIXED = {"run_id", "time", "sweep_id", "sweep_role", "sweep_label", "sweep_key", "sweep_value", "baseline_run_id", "status", "crashes",
        "app_version", "native_code", "gpu_driver", "gpu_device", "gpu_clock_cap", "frame_generation", "route", "laps", "stop_s",
        "battery_start_pct", "battery_start_charging", "battery_start_temp_c", "battery_end_pct", "battery_end_charging", "battery_end_temp_c",
        "stop", "lap", "measured_lap", "frames", "dur_s", "fps", "low1_fps", "p99_ms", "max_ms", "sd_ms", "gpu_busy_pct", "gpu_kgsl_pct", "gpuclk_mhz"};

    static String cell(Object v) {
        if (v == null) return "";
        String s;
        if (v instanceof Double || v instanceof Float) s = String.format(Locale.ROOT, "%.4f", ((Number) v).doubleValue()).replaceAll("0+$", "").replaceAll("\\.$", "");
        else s = String.valueOf(v);
        if (s.indexOf(',') >= 0 || s.indexOf('"') >= 0 || s.indexOf('\n') >= 0 || s.indexOf('\r') >= 0) s = "\"" + s.replace("\"", "\"\"") + "\"";
        return s;
    }
    private static void row(StringBuilder sb, List<Object> cells) {
        for (int i = 0; i < cells.size(); ++i) { if (i > 0) sb.append(','); sb.append(cell(cells.get(i))); }
        sb.append('\n');
    }
    static List<String> settingKeys(List<Map<String, Object>> runs) {
        Set<String> keys = new LinkedHashSet<>();
        for (Map<String, Object> r : runs) keys.addAll(BenchStore.settings(r).keySet());
        List<String> out = new ArrayList<>(keys);
        Collections.sort(out);
        return out;
    }
    private static Object bat(Map<String, Object> run, String which, String key) {
        Map<String, Object> b = BenchStore.map(run, which);
        return b.get(key);
    }

    /** One row per run, stop and lap. */
    static String csv(List<Map<String, Object>> runs, List<Map<String, Object>> all) {
        List<String> keys = settingKeys(runs);
        StringBuilder sb = new StringBuilder();
        List<Object> head = new ArrayList<>();
        for (String h : FIXED) head.add(h);
        for (String k : keys) head.add("setting." + k);
        row(sb, head);
        for (Map<String, Object> run : runs) {
            Map<String, String> settings = BenchStore.settings(run);
            Map<String, Object> base = BenchStats.baselineOf(run, all);
            String baseId = base == null ? "" : String.valueOf(base.get("id"));
            List<Map<String, Object>> ws = BenchStore.windows(run);
            if (ws.isEmpty()) ws = Collections.singletonList(new LinkedHashMap<String, Object>());
            for (Map<String, Object> w : ws) {
                List<Object> c = new ArrayList<>();
                c.add(run.get("id"));
                c.add(BenchStore.lng(run, "time_ms") == 0 ? "" : new java.text.SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ssZ", Locale.ROOT).format(new java.util.Date(BenchStore.lng(run, "time_ms"))));
                c.add(run.get("sweep_id")); c.add(run.get("sweep_role")); c.add(run.get("sweep_label")); c.add(run.get("sweep_key")); c.add(run.get("sweep_value"));
                c.add(baseId); c.add(run.get("status")); c.add(run.get("crashes"));
                c.add(run.get("app_version")); c.add(run.get("native_code")); c.add(run.get("gpu_driver")); c.add(run.get("gpu_device"));
                c.add(run.get("gpu_clock_cap")); c.add(run.get("frame_generation")); c.add(run.get("route")); c.add(run.get("laps")); c.add(run.get("stop_s"));
                c.add(bat(run, "battery_start", "percent")); c.add(bat(run, "battery_start", "charging")); c.add(bat(run, "battery_start", "temp_c"));
                c.add(bat(run, "battery_end", "percent")); c.add(bat(run, "battery_end", "charging")); c.add(bat(run, "battery_end", "temp_c"));
                c.add(w.get("stop")); c.add(w.get("lap"));
                c.add(w.isEmpty() ? "" : (BenchStore.lng(w, "lap") >= BenchStore.measuredFrom(run) ? "1" : "0"));
                for (String k : new String[]{"frames", "dur_s", "fps", "low1_fps", "p99_ms", "max_ms", "sd_ms", "gpu_busy_pct", "gpu_kgsl_pct", "gpuclk_mhz"}) c.add(w.get(k));
                for (String k : keys) c.add(settings.get(k));
                row(sb, c);
            }
        }
        return sb.toString();
    }

    /** One row per run: what changed, the averages over the measured laps and the change against the baseline. */
    static String summaryCsv(List<Map<String, Object>> runs, List<Map<String, Object>> all) {
        StringBuilder sb = new StringBuilder();
        row(sb, new ArrayList<Object>(java.util.Arrays.asList("run_id", "time", "sweep_id", "label", "baseline_run_id", "avg_fps", "avg_low1_fps", "fps_vs_baseline_pct",
            "low1_vs_baseline_pct", "status", "crashes", "gpu_driver", "app_version", "native_code")));
        for (BenchStats.Row r : BenchStats.byRun(all, null)) {
            boolean in = false;
            for (Map<String, Object> x : runs) if (x == r.run) in = true;
            if (!in) continue;
            row(sb, new ArrayList<Object>(java.util.Arrays.asList(r.id, BenchStore.date(r.run), r.run.get("sweep_id"), r.label, r.baselineId, r.fps, r.low1, r.dFps, r.dLow,
                r.run.get("status"), r.run.get("crashes"), BenchStore.driverShort(r.run), r.run.get("app_version"), r.run.get("native_code"))));
        }
        return sb.toString();
    }

    static String readme(int runCount, List<String> settingKeys, String scope, String made) {
        StringBuilder sb = new StringBuilder();
        sb.append("Lanternborne benchmark export (").append(scope).append(")\nmade ").append(made).append(", ").append(runCount).append(" runs\n\n");
        sb.append("What it is: the stored results of the in-app benchmark (Menu > Benchmark). A run plays the same six places of the map twice (2 laps),\n"
            + "30 seconds each after 5 seconds of settling, with the camera turning slowly around the hunter; infinite health is on. Lap 1 is the warm-up\n"
            + "(shaders, streaming); the averages use the laps after it. A sweep is a set of runs where each run is the baseline with ONE setting changed.\n\n");
        sb.append("Files\n"
            + "  results.csv        one row per run, stop and lap (the measurements), with the run's settings as setting.<key> columns\n"
            + "  runs.csv           one row per run: the changed setting, average FPS and 1 % low over the measured laps, the change against the baseline\n"
            + "  results.json       all runs as one JSON array (the full records)\n"
            + "  runs/<id>.json     the same records, one file each\n"
            + "  README.txt         this file\n\n");
        sb.append("results.csv columns\n"
            + "  run_id             the run's id (time it started, yyyyMMdd-HHmmss)\n"
            + "  time               start time (ISO 8601)\n"
            + "  sweep_id           the sweep the run belongs to (empty: a single run)\n"
            + "  sweep_role         baseline, or variation\n"
            + "  sweep_label        what changed, e.g. \"Shadow distance = Shorter (faster)\"; \"baseline\" for the baseline\n"
            + "  sweep_key          the bbport.ini key that was changed for this run (empty for a baseline)\n"
            + "  sweep_value        its value in this run\n"
            + "  baseline_run_id    the run to compare with (a baseline compares with itself; may be an earlier sweep's run when the baseline was skipped)\n"
            + "  status             ok, incomplete, cancelled or crashed (a run that crashed the game: no measurements; \"crashing\" in note when twice)\n"
            + "  crashes            how often this run crashed the game (empty when it never did)\n"
            + "  app_version        the app's version name\n"
            + "  native_code        the native code (libbbaot) id: the start of its sha-256, build time, tool and catalog\n"
            + "  gpu_driver         the GPU driver line of the game log (the driver in use)\n"
            + "  gpu_device         the GPU and driver version as the game reports it\n"
            + "  gpu_clock_cap      the kernel's top GPU clock (max_gpuclk) or unknown\n"
            + "  frame_generation   the frame generation state at the start\n"
            + "  route, laps, stop_s  the route used, laps played, seconds measured per stop\n"
            + "  battery_start_*, battery_end_*  battery percent, charging (true/false) and temperature (Celsius) before and after the run\n"
            + "  stop, lap          the measured window: stop number in the route and lap\n"
            + "  measured_lap       1 when the lap counts for the averages (every lap but the warm-up when there are two or more), else 0\n"
            + "  frames, dur_s      frames shown and seconds measured in the window\n"
            + "  fps                frames per second over the window\n"
            + "  low1_fps           the frame rate of the slowest 1 % of the frames\n"
            + "  p99_ms             the 99th percentile frame time (ms)\n"
            + "  max_ms, sd_ms      the longest frame time and the standard deviation of the frame times (ms)\n"
            + "  gpu_busy_pct       the game's timestamp meter (usually empty: it gives no data under load)\n"
            + "  gpu_kgsl_pct       the kernel driver's GPU busy share, averaged over the window (empty when not readable)\n"
            + "  gpuclk_mhz         the GPU clock, averaged over the window (empty when not readable)\n"
            + "  setting.<key>      the run's bbport.ini value for each key (empty: the key was not set, the default applies): ").append(settingKeys.size()).append(" columns\n\n");
        sb.append("runs.csv columns: run_id, time, sweep_id, label (what changed), baseline_run_id, avg_fps and avg_low1_fps (means over the measured laps' stops),\n"
            + "  fps_vs_baseline_pct and low1_vs_baseline_pct (percent change against the baseline run; empty for the baseline), status, gpu_driver, app_version, native_code.\n\n");
        sb.append("Reading it: compare a variation with its baseline (same sweep_id, or baseline_run_id). Runs with different app_version, native_code or\n"
            + "gpu_driver are not comparable without saying so. Temperature and charging are recorded because a hot phone throttles.\n");
        return sb.toString();
    }

    /** The zip's bytes: runs are the ones exported, all the stored ones (baselines of a sweep may be outside runs). */
    static byte[] zip(List<Map<String, Object>> runs, List<Map<String, Object>> all, String scope, String made) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (ZipOutputStream z = new ZipOutputStream(bytes)) {
            put(z, "README.txt", readme(runs.size(), settingKeys(runs), scope, made));
            put(z, "results.csv", csv(runs, all));
            put(z, "runs.csv", summaryCsv(runs, all));
            put(z, "results.json", BenchStore.Json.write(new ArrayList<Object>(runs)));
            for (Map<String, Object> r : runs) put(z, "runs/" + r.get("id") + ".json", BenchStore.Json.write(r));
        }
        return bytes.toByteArray();
    }
    private static void put(ZipOutputStream z, String name, String text) throws IOException {
        z.putNextEntry(new ZipEntry(name));
        z.write(text.getBytes(StandardCharsets.UTF_8));
        z.closeEntry();
    }
    /** Writes the zip to folder/name; returns the file. */
    static File write(File folder, String name, List<Map<String, Object>> runs, List<Map<String, Object>> all, String scope) throws IOException {
        String made = new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.ROOT).format(new java.util.Date());
        byte[] data = zip(runs, all, scope, made);
        File out = new File(folder, name);
        Files.write(out.toPath(), data);
        return out;
    }
}
