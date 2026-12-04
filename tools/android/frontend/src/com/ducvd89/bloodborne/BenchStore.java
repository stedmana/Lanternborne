package com.ducvd89.bloodborne;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Date;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.regex.Pattern;

/** The in-app benchmark's files and data (docs/BENCH_NOCLIP_PLAN.md, section 6): the backup of the player's save and settings and its
 *  restore, the benchmark pack, the game log's "bench: summary" lines, the saved runs (one JSON file each), the readable report and the
 *  comparison of two runs. No Android classes, so it is tested on a desktop JDK. The save is the one thing that must never be lost:
 *  {@link #backup} copies it and checks the copy byte for byte before anything is changed, a marker file says a run is under way, and
 *  {@link #restore} (run when the app starts, too) puts everything back and checks that. */
final class BenchStore {
    private BenchStore() {}

    /** The game's save folder under a savedata root (SaveBackup.saves(base) or the player's own save location). */
    static final String SAVE_REL = "1/CUSA00207/SPRJ0005";
    static final String MARKER = "bench-run.json", BACKUP = "bench-backup", RUNS = "bench-runs", ROUTE_FILE = "route.bbstops";
    /** The benchmark's route in the game's bench folder (BB_BENCH_STOPS=play:route.bbstops, relative to files/bbport/bench/). */
    static final String ROUTE_NAME = "route.bbstops";
    static final int LAPS = 2, STOP_S = 30, SETTLE_S = 5;
    /** The route the app carries: six stops in the canal street area (coordinates only; the save that fits it is the player's, see the pack). */
    static final String BUNDLED_ROUTE = "bbstops 1\n"
        + "# stop x y z yaw: bundled route1 (tools/dev/bench/routes/route1.bbstops)\n"
        + "stop -33.1230 -116.5429 -4.9589 2.26893\n"
        + "stop 37.9155 -115.4820 -11.5536 2.55123\n"
        + "stop 95.2349 -66.9101 22.0497 0.54654\n"
        + "stop 36.8084 -87.1712 -47.2143 0.54654\n"
        + "stop 11.4213 -46.7569 -65.1251 0.54654\n"
        + "stop 67.1316 -80.3736 -51.0540 0.54654\n";
    static final String PACK_HELP = "The benchmark pack is a folder named \"benchmark\" with\n"
        + "  route.bbstops   (optional: the app's own route is used without it)\n"
        + "  save/           the files of savedata/1/CUSA00207/SPRJ0005 (userdata0000 ... userdata0010, backup0000, backup0010)\n"
        + "Put it next to the game's files (inside the game folder) or in Download/Lanternborne-benchmark. Your own save is backed up first "
        + "and put back when the run ends; the pack's save is only used for the run. The app does not carry any save.";

    // ---- the pack ----
    static final class Pack {
        File dir, save, route;     // route: null = the bundled one
        String problem;            // null when usable
        int saveFiles;
        String describe() { return dir.getPath() + " (" + saveFiles + " save files, " + (route == null ? "the app's route" : "route.bbstops") + ")"; }
    }
    /** The first folder of the candidates that holds a usable pack (its problem is set when it looks like one but is not); null: none. */
    static Pack findPack(List<File> candidates) {
        Pack broken = null;
        for (File dir : candidates) {
            if (dir == null || !dir.isDirectory()) continue;
            Pack p = new Pack();
            p.dir = dir;
            p.save = new File(dir, "save");
            File[] files = p.save.listFiles();
            int n = 0;
            if (files != null) for (File f : files) if (f.isFile()) ++n;
            p.saveFiles = n;
            File route = new File(dir, ROUTE_FILE);
            if (route.isFile()) p.route = route;
            if (n == 0) p.problem = dir.getPath() + " has no save/ folder with files in it";
            else if (!new File(p.save, "userdata0000").isFile()) p.problem = dir.getPath() + "/save has no userdata0000 (the files of savedata/1/CUSA00207/SPRJ0005)";
            else if (p.route != null) {
                try { if (countStops(new String(Files.readAllBytes(p.route.toPath()), StandardCharsets.UTF_8)) == 0) p.problem = "route.bbstops has no stops"; }
                catch (IOException e) { p.problem = "cannot read route.bbstops: " + e.getMessage(); }
            }
            if (p.problem == null) return p;
            if (broken == null) broken = p;
        }
        return broken;
    }
    static int countStops(String route) {
        int n = 0;
        for (String line : route.split("\r?\n")) if (line.startsWith("stop ")) ++n;
        return n;
    }
    /** About how long a run takes, in minutes: boot and title, loading, the stops, putting things back. */
    static int estimateMinutes(int stops) {
        int seconds = 55 + 45 + LAPS * stops * (STOP_S + SETTLE_S) + 30;
        return (seconds + 59) / 60;
    }

    // ---- bbport.ini ----
    /** The settings in file order; the last value of a key wins; comments and blank lines are not in it. */
    static Map<String, String> readIni(File ini) {
        Map<String, String> map = new LinkedHashMap<>();
        try {
            for (String line : SafeWrite.readLines(ini)) {
                int eq = line.indexOf('=');
                if (eq <= 0 || line.startsWith("#") || line.startsWith(";")) continue;
                map.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
            }
        } catch (IOException ignored) {}
        return map;
    }
    /** Sets key=value in the file, keeping every other line; written atomically. */
    static void setIni(File ini, String key, String value) throws IOException {
        if (key == null) return;
        key = key.trim();
        if (key.isEmpty()) return;
        value = value == null ? "" : value;
        if (value.indexOf('\n') >= 0 || value.indexOf('\r') >= 0) value = value.replace("\n", " ").replace("\r", " "); // no injecting lines
        List<String> lines = SafeWrite.readLines(ini);
        boolean done = false;
        final String want = key + "=";
        for (int i = 0; i < lines.size(); ++i) {
            String t = lines.get(i).trim();
            if (t.startsWith("#") || t.startsWith(";")) continue; // never rewrite a commented line
            if (t.startsWith(want)) { lines.set(i, key + "=" + value); done = true; }
        }
        if (!done) lines.add(key + "=" + value);
        SafeWrite.writeLines(ini, lines);
    }
    private static final Pattern SECRET = Pattern.compile("(?i).*(pass|token|secret|key|auth|account|cookie).*");
    /** The settings that go into a record: everything but what looks like a credential. */
    static Map<String, String> publicSettings(Map<String, String> ini) {
        Map<String, String> out = new LinkedHashMap<>();
        for (Map.Entry<String, String> e : ini.entrySet()) if (!SECRET.matcher(e.getKey()).matches()) out.put(e.getKey(), e.getValue());
        return out;
    }

    // ---- the backup and its restore ----
    /** SHA-256 of the file's bytes. */
    static String sha(File f) throws IOException {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] data = Files.readAllBytes(f.toPath());
            StringBuilder sb = new StringBuilder();
            for (byte b : md.digest(data)) sb.append(String.format(Locale.ROOT, "%02x", b));
            return sb.toString();
        } catch (java.security.NoSuchAlgorithmException e) { throw new IOException(e); }
    }
    /** One line per file under dir (relative name, size, hash), sorted: equal for two folders with the same files. */
    static List<String> digest(File dir) throws IOException {
        List<String> out = new ArrayList<>();
        digest(dir, "", out);
        Collections.sort(out);
        return out;
    }
    private static void digest(File dir, String prefix, List<String> out) throws IOException {
        File[] children = dir.listFiles();
        if (children == null) return;
        for (File c : children) {
            if (c.isDirectory()) digest(c, prefix + c.getName() + "/", out);
            else if (c.isFile()) out.add(prefix + c.getName() + " " + c.length() + " " + sha(c));
        }
    }
    static File backupDir(File base) { return new File(base, BACKUP); }
    static File marker(File base) { return new File(base, MARKER); }
    static boolean runUnderWay(File base) { return marker(base).exists(); }

    /** Copies the player's save (saveDir), bbport.ini and bionic-local.sh into base/bench-backup, checks the copies and writes the marker.
     *  Nothing of the player's is changed here; on any problem the backup is removed again and the exception says why. */
    static void backup(File base, File saveDir, String id) throws IOException {
        if (runUnderWay(base)) throw new IOException("An earlier benchmark run did not finish; it is restored when the app starts again.");
        File bk = backupDir(base);
        SaveBackup.deleteTree(bk); // an unfinished backup of an earlier try: the player's files were never touched then (no marker)
        File ini = new File(base, "bbport.ini"), local = new File(base, "bionic-local.sh");
        boolean hadSave = saveDir.isDirectory(), hadIni = ini.isFile(), hadLocal = local.isFile();
        try {
            if (!bk.mkdirs() && !bk.isDirectory()) throw new IOException("Cannot create " + bk);
            if (hadSave) {
                SaveBackup.copyTree(saveDir, new File(bk, "save"));
                if (!digest(saveDir).equals(digest(new File(bk, "save")))) throw new IOException("The backup of your save does not match it; nothing was changed.");
            }
            if (hadIni) Files.copy(ini.toPath(), new File(bk, "bbport.ini").toPath());
            if (hadLocal) Files.copy(local.toPath(), new File(bk, "bionic-local.sh").toPath());
            if (hadIni && !sha(ini).equals(sha(new File(bk, "bbport.ini")))) throw new IOException("The backup of bbport.ini does not match it.");
            if (hadLocal && !sha(local).equals(sha(new File(bk, "bionic-local.sh")))) throw new IOException("The backup of bionic-local.sh does not match it.");
        } catch (IOException | RuntimeException e) {
            SaveBackup.deleteTree(bk);
            throw e instanceof IOException ? (IOException) e : new IOException(e);
        }
        Map<String, Object> m = new LinkedHashMap<>();
        m.put("id", id);
        m.put("started_ms", System.currentTimeMillis());
        m.put("save_dir", saveDir.getPath());
        m.put("had_save", hadSave);
        m.put("had_ini", hadIni);
        m.put("had_local", hadLocal);
        SafeWrite.write(marker(base), Json.write(m));
    }

    /** Puts the player's save, bbport.ini and bionic-local.sh back from the backup and checks them. Null when everything is back (the marker
     *  and the backup are then removed), else what went wrong (both stay, so that the next start tries again). Without a marker: null, nothing done. */
    static String restore(File base) {
        File mk = marker(base);
        if (!mk.exists()) return null;
        Map<?, ?> m;
        try {
            String text = SafeWrite.readText(mk);
            Object o = text == null ? null : MiniJson.parse(text);
            if (!(o instanceof Map)) throw new IOException("the marker is not readable");
            m = (Map<?, ?>) o;
        } catch (Exception e) { return "The benchmark's marker file cannot be read (" + e.getMessage() + "); your backup is in " + backupDir(base).getPath(); }
        File bk = backupDir(base);
        if (!bk.isDirectory()) return "The benchmark backup is missing (" + bk.getPath() + "), so your save was not put back.";
        try {
            Object dir = m.get("save_dir");
            if (!(dir instanceof String)) throw new IOException("the marker has no save folder");
            File saveDir = new File((String) dir);
            File ini = new File(base, "bbport.ini"), local = new File(base, "bionic-local.sh");
            if (Boolean.TRUE.equals(m.get("had_ini"))) restoreFile(new File(bk, "bbport.ini"), ini);
            else if (ini.exists() && !ini.delete()) throw new IOException("Cannot remove the benchmark's bbport.ini");
            if (Boolean.TRUE.equals(m.get("had_local"))) restoreFile(new File(bk, "bionic-local.sh"), local);
            else if (local.exists() && !local.delete()) throw new IOException("Cannot remove the benchmark's bionic-local.sh");
            File route = new File(new File(base, "bench"), ROUTE_NAME);
            if (route.exists() && !route.delete()) throw new IOException("Cannot remove the benchmark route");
            if (Boolean.TRUE.equals(m.get("had_save"))) {
                File saved = new File(bk, "save");
                if (!digest(saveDir).equals(digest(saved))) {
                    SaveBackup.restore(saveDir, saved);
                    if (!digest(saveDir).equals(digest(saved))) throw new IOException("Your save does not match its backup after the restore");
                }
            } else if (saveDir.exists()) {
                SaveBackup.deleteTree(saveDir); // there was no save before: the pack's one goes
                if (saveDir.exists()) throw new IOException("Cannot remove the benchmark's save folder");
            }
        } catch (IOException | RuntimeException e) {
            return "Putting your save and settings back failed (" + e.getMessage() + "). The backup stays in " + bk.getPath() + " and is tried again at the next start.";
        }
        if (!mk.delete() && mk.exists()) return "Your save and settings are back, but the benchmark marker could not be removed (" + mk.getPath() + ").";
        SaveBackup.deleteTree(bk);
        return null;
    }
    private static void restoreFile(File from, File to) throws IOException {
        if (!from.isFile()) throw new IOException(from.getName() + " is missing in the backup");
        byte[] data = Files.readAllBytes(from.toPath());
        SafeWrite.write(to, data);
        if (!Arrays.equals(Files.readAllBytes(to.toPath()), data)) throw new IOException(to.getName() + " does not match its backup after the restore");
    }

    /** The lines of the player's bionic-local.sh (empty when there is none), as backed up; the benchmark's lines come after them. */
    static String localScript(String original, Map<String, String> env) {
        StringBuilder sb = new StringBuilder();
        if (original != null && !original.isEmpty()) {
            sb.append(original);
            if (!original.endsWith("\n")) sb.append('\n');
        }
        sb.append("# --- the in-app benchmark (BenchRunner): removed when the run ends, your lines above are put back ---\n");
        for (Map.Entry<String, String> e : env.entrySet()) sb.append("export ").append(e.getKey()).append('=').append(e.getValue()).append('\n');
        sb.append("true\n");
        return sb.toString();
    }
    /** The environment of a run. */
    static Map<String, String> benchEnv(int laps) {
        Map<String, String> env = new LinkedHashMap<>();
        env.put("BB_BENCH_STOPS", "play:" + ROUTE_NAME);
        env.put("BB_BENCH_LAPS", String.valueOf(laps));
        env.put("BB_BENCH_STOP_S", String.valueOf(STOP_S));
        env.put("BB_BENCH_SETTLE_S", String.valueOf(SETTLE_S));
        env.put("BB_BENCH_AUTOSTART", "1");
        env.put("BB_BENCH_ORBIT", "auto");
        return env;
    }

    // ---- the game log ----
    /** A window of the log: "stopN" or "stopN_lapL". Numbers the game printed as na are null. */
    static Map<String, Object> parseSummary(String line) {
        if (!line.startsWith("bench: summary ")) return null;
        Map<String, String> kv = new LinkedHashMap<>();
        for (String word : line.substring("bench: summary ".length()).trim().split("\\s+")) {
            int eq = word.indexOf('=');
            if (eq > 0) kv.put(word.substring(0, eq), word.substring(eq + 1));
        }
        String label = kv.get("window");
        if (label == null || !label.startsWith("stop")) return null;
        int stop, lap = 1;
        try {
            int us = label.indexOf("_lap");
            stop = Integer.parseInt(us < 0 ? label.substring(4) : label.substring(4, us));
            if (us >= 0) lap = Integer.parseInt(label.substring(us + 4));
        } catch (NumberFormatException e) { return null; }
        Map<String, Object> w = new LinkedHashMap<>();
        w.put("stop", (long) stop);
        w.put("lap", (long) lap);
        w.put("frames", num(kv.get("frames")));
        w.put("dur_s", num(kv.get("dur_s")));
        w.put("fps", num(kv.get("fps")));
        w.put("low1_fps", num(kv.get("low1_fps")));
        w.put("p99_ms", num(kv.get("p99_ms")));
        w.put("sd_ms", num(kv.get("sd_ms")));
        w.put("max_ms", num(kv.get("max_ms")));
        w.put("gpu_busy_pct", num(kv.get("gpu_busy_pct")));
        w.put("gpu_kgsl_pct", num(kv.get("gpu_kgsl_pct")));
        w.put("gpuclk_mhz", num(kv.get("gpuclk_mhz")));
        return w;
    }
    private static Double num(String s) {
        if (s == null || s.equals("na")) return null;
        try { double d = Double.parseDouble(s); return Double.isNaN(d) || Double.isInfinite(d) ? null : d; }
        catch (NumberFormatException e) { return null; }
    }
    /** What a run takes from the game log: its windows, the GPU driver line, the GPU line, the kgsl clock cap line, the bench lines. */
    static final class LogFacts {
        final List<Map<String, Object>> windows = new ArrayList<>();
        String driver, device, kgsl;
        final List<String> bench = new ArrayList<>();
        boolean done;
    }
    static LogFacts parseLog(List<String> lines) {
        LogFacts f = new LogFacts();
        for (String line : lines) {
            if (line.startsWith("GPU driver:")) f.driver = line; // the last one is the driver in use (the automatic choice names it first)
            else if (line.startsWith("GPU: ") && f.device == null) f.device = line.substring(5);
            else if (line.startsWith("bench: ")) {
                if (f.bench.size() < 300) f.bench.add(line);
                Map<String, Object> w = parseSummary(line);
                if (w != null) f.windows.add(w);
                else if (line.startsWith("bench: kgsl ")) f.kgsl = line.substring("bench: kgsl ".length());
                else if (line.equals("bench: done")) f.done = true;
            }
        }
        return f;
    }

    // ---- records ----
    static String newId(Date when) { return new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(when); }
    static File runsDir(File base) { return new File(base, RUNS); }

    static void saveRun(File base, Map<String, Object> run) throws IOException {
        File dir = runsDir(base);
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("Cannot create " + dir);
        SafeWrite.write(new File(dir, run.get("id") + ".json"), Json.write(run));
    }
    /** The saved runs, newest first. */
    static List<Map<String, Object>> loadRuns(File base) {
        List<Map<String, Object>> runs = new ArrayList<>();
        File[] files = runsDir(base).listFiles();
        if (files == null) return runs;
        Arrays.sort(files, (a, b) -> b.getName().compareTo(a.getName()));
        for (File f : files) {
            if (!f.getName().endsWith(".json")) continue;
            try {
                String text = SafeWrite.readText(f);
                Object o = text == null ? null : MiniJson.parse(text);
                if (o instanceof Map) {
                    @SuppressWarnings("unchecked") Map<String, Object> m = (Map<String, Object>) o;
                    if (m.get("id") instanceof String) runs.add(m);
                }
            } catch (Exception ignored) {}
        }
        return runs;
    }
    static boolean deleteRun(File base, String id) { return id != null && id.matches("[0-9-]+") && new File(runsDir(base), id + ".json").delete(); }

    // ---- reading a record ----
    static String str(Map<String, Object> m, String key) { Object v = m == null ? null : m.get(key); return v instanceof String ? (String) v : null; }
    static Double dbl(Map<?, ?> m, String key) { Object v = m == null ? null : m.get(key); return v instanceof Number ? ((Number) v).doubleValue() : null; }
    static long lng(Map<?, ?> m, String key) { Object v = m == null ? null : m.get(key); return v instanceof Number ? ((Number) v).longValue() : 0; }
    @SuppressWarnings("unchecked")
    static Map<String, Object> map(Map<String, Object> m, String key) { Object v = m == null ? null : m.get(key); return v instanceof Map ? (Map<String, Object>) v : new LinkedHashMap<String, Object>(); }
    @SuppressWarnings("unchecked")
    static List<Map<String, Object>> windows(Map<String, Object> run) {
        List<Map<String, Object>> out = new ArrayList<>();
        Object v = run.get("windows");
        if (v instanceof List) for (Object o : (List<?>) v) if (o instanceof Map) out.add((Map<String, Object>) o);
        return out;
    }
    static Map<String, String> settings(Map<String, Object> run) {
        Map<String, String> out = new LinkedHashMap<>();
        for (Map.Entry<String, Object> e : map(run, "settings").entrySet()) {
            if (e.getKey() == null || e.getValue() == null) continue; // no null key; a null value is not applied as literal "null"
            out.put(e.getKey(), String.valueOf(e.getValue()));
        }
        return out;
    }
    static List<String> strings(Map<String, Object> run, String key) {
        List<String> out = new ArrayList<>();
        Object v = run.get(key);
        if (v instanceof List) for (Object o : (List<?>) v) out.add(String.valueOf(o));
        return out;
    }
    /** The first lap that counts: 2 when there are two or more laps (the first is the warm-up: shaders, streaming), else 1. */
    static long measuredFrom(Map<String, Object> run) {
        long max = 1;
        for (Map<String, Object> w : windows(run)) if (lng(w, "frames") > 0) max = Math.max(max, lng(w, "lap")); // a lap with no frames isn't measured
        return max >= 2 ? 2 : 1;
    }
    /** The mean of a window metric over the stops of the measured laps (every lap but the warm-up); null without data. */
    static Double meanOf(Map<String, Object> run, String key) {
        long from = measuredFrom(run);
        double sum = 0;
        int n = 0;
        for (Map<String, Object> w : windows(run)) {
            Double v = dbl(w, key);
            if (lng(w, "lap") >= from && v != null && lng(w, "frames") > 0) { sum += v; ++n; }
        }
        return n == 0 ? null : sum / n;
    }
    static Double avgFps(Map<String, Object> run) { return meanOf(run, "fps"); }
    static Double avgLow1(Map<String, Object> run) { return meanOf(run, "low1_fps"); }
    /** "Turnip Gen8 V39 ..." from "GPU driver: automatic -> turnip-gen8-v39 (...)". */
    static String driverShort(Map<String, Object> run) {
        String d = str(run, "gpu_driver");
        if (d == null) return "unknown driver";
        d = d.replaceFirst("^GPU driver:\\s*", "").replaceFirst("^automatic -> ", "");
        int paren = d.indexOf(" (");
        return paren > 0 ? d.substring(0, paren) : d;
    }
    static String date(Map<String, Object> run) {
        long t = lng(run, "time_ms");
        return t == 0 ? String.valueOf(run.get("id")) : new SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.getDefault()).format(new Date(t));
    }
    static String f1(Double v) { return v == null ? "-" : String.format(Locale.ROOT, "%.1f", v); }
    static String f0(Double v) { return v == null ? "-" : String.format(Locale.ROOT, "%.0f", v); }

    // ---- the readable report ----
    /** The text lines of one run; a line that starts with "! " is one the compare view highlights. */
    static List<String> reportLines(Map<String, Object> run) {
        List<String> out = new ArrayList<>();
        out.add("Lanternborne benchmark " + run.get("id") + "  (" + date(run) + ")");
        out.add("Status: " + (str(run, "status") == null ? "?" : str(run, "status")) + (str(run, "note") == null || str(run, "note").isEmpty() ? "" : " - " + str(run, "note")));
        Double avg = avgFps(run);
        if (str(run, "sweep_id") != null) out.add("Sweep " + str(run, "sweep_id") + ": " + str(run, "sweep_label") + " (" + str(run, "sweep_role") + "), run " + lng(run, "sweep_index") + " of " + lng(run, "sweep_total") + ", baseline run " + str(run, "sweep_baseline_id"));
        out.add("Average FPS (" + (measuredFrom(run) > 1 ? "laps " + measuredFrom(run) + " on, after the warm-up lap" : "lap 1") + "): " + f1(avg) + ", 1 % low " + f1(avgLow1(run)));
        out.add("");
        out.add("Stop lap    FPS  1%low   p99ms  maxms   sd   GPU%  clk");
        for (Map<String, Object> w : windows(run)) out.add(windowLine(w));
        out.add("");
        out.add("App " + str(run, "app_version") + ", native code " + str(run, "native_code"));
        out.add("GPU driver: " + str(run, "gpu_driver"));
        out.add("GPU: " + str(run, "gpu_device"));
        out.add("GPU clock cap: " + str(run, "gpu_clock_cap"));
        out.add("Frame generation: " + str(run, "frame_generation"));
        out.add("Battery start: " + battery(map(run, "battery_start")) + ";  end: " + battery(map(run, "battery_end")));
        out.add("Route: " + str(run, "route") + ", " + lng(run, "laps") + " laps, " + lng(run, "stop_s") + " s per stop");
        out.add("");
        out.add("Settings (bbport.ini):");
        for (Map.Entry<String, String> e : settings(run).entrySet()) out.add("  " + e.getKey() + "=" + e.getValue());
        List<String> env = strings(run, "env_extra");
        if (!env.isEmpty()) {
            out.add("Your own bionic-local.sh lines:");
            for (String l : env) out.add("  " + l);
        }
        return out;
    }
    static String windowLine(Map<String, Object> w) {
        Double clk = dbl(w, "gpuclk_mhz");
        Double gpu = dbl(w, "gpu_kgsl_pct") != null ? dbl(w, "gpu_kgsl_pct") : dbl(w, "gpu_busy_pct");
        return String.format(Locale.ROOT, "%3d  %3d  %6s %6s %7s %6s %5s %5s %5s", lng(w, "stop"), lng(w, "lap"), f1(dbl(w, "fps")), f1(dbl(w, "low1_fps")),
            f1(dbl(w, "p99_ms")), f1(dbl(w, "max_ms")), f1(dbl(w, "sd_ms")), f0(gpu), f0(clk));
    }
    static String battery(Map<String, Object> b) {
        if (b.isEmpty()) return "?";
        return lng(b, "percent") + " %, " + (Boolean.TRUE.equals(b.get("charging")) ? "charging" : "not charging") + ", " + f1(dbl(b, "temp_c")) + " C";
    }
    static String reportText(Map<String, Object> run) {
        StringBuilder sb = new StringBuilder();
        for (String l : reportLines(run)) sb.append(l.startsWith("! ") ? l.substring(2) : l).append('\n');
        return sb.toString();
    }

    // ---- compare ----
    static String pct(Double a, Double b) {
        if (a == null || b == null || a == 0) return "-";
        return String.format(Locale.ROOT, "%+.1f%%", (b - a) * 100.0 / a);
    }
    /** B against A: per-stop frame rates and their change, then what differs between the two runs (a line starting "! " differs). */
    static List<String> compareLines(Map<String, Object> a, Map<String, Object> b) {
        List<String> out = new ArrayList<>();
        out.add("A: " + a.get("id") + " (" + date(a) + ", " + driverShort(a) + ")");
        out.add("B: " + b.get("id") + " (" + date(b) + ", " + driverShort(b) + ")");
        Double fa = avgFps(a), fb = avgFps(b);
        out.add("Average FPS: A " + f1(fa) + "   B " + f1(fb) + "   change " + pct(fa, fb));
        out.add("");
        out.add("Stop lap   A fps   B fps  change | 1%low A    B | max ms A    B");
        Map<String, Map<String, Object>> byKey = new LinkedHashMap<>();
        for (Map<String, Object> w : windows(a)) byKey.put(lng(w, "stop") + "/" + lng(w, "lap"), w);
        Set<String> keys = new LinkedHashSet<>(byKey.keySet());
        Map<String, Map<String, Object>> byKeyB = new LinkedHashMap<>();
        for (Map<String, Object> w : windows(b)) { byKeyB.put(lng(w, "stop") + "/" + lng(w, "lap"), w); keys.add(lng(w, "stop") + "/" + lng(w, "lap")); }
        for (String k : keys) {
            Map<String, Object> wa = byKey.get(k), wb = byKeyB.get(k);
            String[] sl = k.split("/");
            Double xa = wa == null ? null : dbl(wa, "fps"), xb = wb == null ? null : dbl(wb, "fps");
            out.add(String.format(Locale.ROOT, "%3s  %3s  %7s %7s %7s | %7s %7s | %7s %7s", sl[0], sl[1], f1(xa), f1(xb), pct(xa, xb),
                f1(wa == null ? null : dbl(wa, "low1_fps")), f1(wb == null ? null : dbl(wb, "low1_fps")),
                f1(wa == null ? null : dbl(wa, "max_ms")), f1(wb == null ? null : dbl(wb, "max_ms"))));
        }
        out.add("");
        out.add("What differs between the runs:");
        int before = out.size();
        diff(out, "GPU driver", str(a, "gpu_driver"), str(b, "gpu_driver"));
        diff(out, "GPU", str(a, "gpu_device"), str(b, "gpu_device"));
        diff(out, "GPU clock cap", str(a, "gpu_clock_cap"), str(b, "gpu_clock_cap"));
        diff(out, "Native code", str(a, "native_code"), str(b, "native_code"));
        diff(out, "App", str(a, "app_version"), str(b, "app_version"));
        diff(out, "Frame generation", str(a, "frame_generation"), str(b, "frame_generation"));
        diff(out, "Route", str(a, "route"), str(b, "route"));
        Map<String, String> sa = settings(a), sb = settings(b);
        Set<String> names = new LinkedHashSet<>(sa.keySet());
        names.addAll(sb.keySet());
        for (String k : names) diff(out, "setting " + k, sa.get(k), sb.get(k));
        List<String> ea = strings(a, "env_extra"), eb = strings(b, "env_extra");
        if (!ea.equals(eb)) {
            out.add("! your bionic-local.sh lines differ:");
            out.add("!   A: " + (ea.isEmpty() ? "(none)" : String.join(" ; ", ea)));
            out.add("!   B: " + (eb.isEmpty() ? "(none)" : String.join(" ; ", eb)));
        }
        if (out.size() == before) out.add("nothing: the driver and all settings are the same.");
        out.add("");
        out.add("Battery A: " + battery(map(a, "battery_start")) + " -> " + battery(map(a, "battery_end")));
        out.add("Battery B: " + battery(map(b, "battery_start")) + " -> " + battery(map(b, "battery_end")));
        return out;
    }
    private static void diff(List<String> out, String what, String a, String b) {
        if ((a == null ? "" : a).equals(b == null ? "" : b)) return;
        out.add("! " + what + ": A " + (a == null ? "(not set)" : a) + "  |  B " + (b == null ? "(not set)" : b));
    }
    static String compareText(Map<String, Object> a, Map<String, Object> b) {
        StringBuilder sb = new StringBuilder();
        for (String l : compareLines(a, b)) sb.append(l).append('\n');
        return sb.toString();
    }

    // ---- export / import settings as bbport.ini ----
    /** A `bbport.ini`-style file of a run's effective settings: `key=value`, catalog keys + any recorded keys, credential-looking keys dropped
     *  (BenchStore.publicSettings), order preserved; keys/values with newlines or `=` in the key skipped. The benchmark's `cheat_health=1`
     *  (infinite health) is marked in a comment, not silently applied. */
    static List<String> iniLines(Map<String, Object> run) {
        List<String> out = new ArrayList<>();
        Map<String, String> s = publicSettings(settings(run));
        for (Map.Entry<String, String> e : s.entrySet()) {
            String k = e.getKey() == null ? "" : e.getKey().trim(), v = e.getValue() == null ? "" : e.getValue();
            if (k.isEmpty() || k.indexOf('=') >= 0 || k.indexOf('\n') >= 0 || k.indexOf('\r') >= 0) continue;
            if (k.startsWith("#") || k.startsWith(";")) continue; // a commented line is not a setting
            if (SECRET.matcher(k).matches()) continue; // re-check after trim
            if (v.indexOf('\n') >= 0 || v.indexOf('\r') >= 0) v = v.replace("\n", " ").replace("\r", " ");
            out.add(k + "=" + v);
        }
        return out;
    }
    static String ini(Map<String, Object> run) {
        StringBuilder sb = new StringBuilder();
        sb.append("# Lanternborne benchmark run ").append(run.get("id")).append(": effective bbport.ini settings used\n");
        sb.append("# status=").append(str(run, "status")).append("; app=").append(str(run, "app_version")).append("; native=").append(str(run, "native_code")).append('\n');
        sb.append("# gpu_driver=").append(str(run, "gpu_driver")).append("; gpu_device=").append(str(run, "gpu_device")).append("; fps_limit=").append(settings(run).getOrDefault("fps_limit", "(not set)")).append('\n');
        sb.append("# the benchmark ran with cheat_health=1 (infinite health); review before applying; NOT applied automatically\n");
        for (String l : iniLines(run)) sb.append(l).append('\n');
        return sb.toString();
    }
    /** Apply a run's recorded settings onto a bbport.ini (setIni, atomic); every recorded non-secret key; does NOT touch keys not in the run. */
    static void applyIni(File ini, Map<String, Object> run) throws IOException {
        // collect every applicable key first; apply all in memory; write ONCE atomically (no partial application on error)
        List<String[]> applied = new ArrayList<>();
        for (String line : iniLines(run)) {
            int eq = line.indexOf('=');
            if (eq <= 0) continue;
            String k = line.substring(0, eq).trim(), v = line.substring(eq + 1);
            if (k.isEmpty() || SECRET.matcher(k).matches()) continue; // re-check
            if (k.equalsIgnoreCase("cheat_health")) continue; // do not silently enable infinite health
            applied.add(new String[]{k, v});
        }
        if (applied.isEmpty()) return;
        List<String> lines = SafeWrite.readLines(ini);
        for (String[] kv : applied) applyLine(lines, kv[0], kv[1]);
        SafeWrite.writeLines(ini, lines);
    }
    private static void applyLine(List<String> lines, String key, String value) {
        final String want = key + "=";
        boolean done = false;
        for (int i = 0; i < lines.size(); ++i) {
            String t = lines.get(i).trim();
            if (t.startsWith("#") || t.startsWith(";")) continue;
            if (t.startsWith(want)) { lines.set(i, key + "=" + value); done = true; }
        }
        if (!done) lines.add(key + "=" + value);
    }

    // ---- JSON out (MiniJson reads it back) ----
    static final class Json {
        private Json() {}
        static String write(Object value) { StringBuilder sb = new StringBuilder(); put(sb, value, 0); return sb.append('\n').toString(); }
        private static void put(StringBuilder sb, Object v, int depth) {
            if (v == null) sb.append("null");
            else if (v instanceof String) quote(sb, (String) v);
            else if (v instanceof Boolean) sb.append(v);
            else if (v instanceof Double || v instanceof Float) {
                double d = ((Number) v).doubleValue();
                sb.append(Double.isNaN(d) || Double.isInfinite(d) ? "null" : String.format(Locale.ROOT, "%.4f", d).replaceAll("0+$", "").replaceAll("\\.$", ".0"));
            } else if (v instanceof Number) sb.append(((Number) v).longValue());
            else if (v instanceof Map) {
                Map<?, ?> m = (Map<?, ?>) v;
                if (m.isEmpty()) { sb.append("{}"); return; }
                sb.append("{\n");
                int i = 0;
                for (Map.Entry<?, ?> e : m.entrySet()) {
                    indent(sb, depth + 1);
                    quote(sb, String.valueOf(e.getKey()));
                    sb.append(": ");
                    put(sb, e.getValue(), depth + 1);
                    sb.append(++i < m.size() ? ",\n" : "\n");
                }
                indent(sb, depth);
                sb.append('}');
            } else if (v instanceof List) {
                List<?> l = (List<?>) v;
                if (l.isEmpty()) { sb.append("[]"); return; }
                boolean flat = true;
                for (Object o : l) if (o instanceof Map || o instanceof List) flat = false;
                sb.append(flat ? "[" : "[\n");
                for (int i = 0; i < l.size(); ++i) {
                    if (!flat) indent(sb, depth + 1);
                    put(sb, l.get(i), depth + 1);
                    if (i + 1 < l.size()) sb.append(flat ? ", " : ",\n"); else if (!flat) sb.append('\n');
                }
                if (!flat) indent(sb, depth);
                sb.append(']');
            } else quote(sb, String.valueOf(v));
        }
        private static void indent(StringBuilder sb, int depth) { for (int i = 0; i < depth; ++i) sb.append("  "); }
        private static void quote(StringBuilder sb, String s) {
            sb.append('"');
            for (int i = 0; i < s.length(); ++i) {
                char c = s.charAt(i);
                switch (c) {
                    case '"': sb.append("\\\""); break;
                    case '\\': sb.append("\\\\"); break;
                    case '\n': sb.append("\\n"); break;
                    case '\r': sb.append("\\r"); break;
                    case '\t': sb.append("\\t"); break;
                    default:
                        if (c < 0x20) sb.append(String.format(Locale.ROOT, "\\u%04x", (int) c)); else sb.append(c);
                }
            }
            sb.append('"');
        }
    }
}

