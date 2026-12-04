// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** Host-JDK test of BenchStore: the player's save is backed up, replaced by the pack's, and put back exactly. Run: tests/android-bench/run.sh */
public final class BenchStoreTest {
    static int checks, failed;
    static void check(boolean ok, String what) { ++checks; if (!ok) { ++failed; System.out.println("FAIL: " + what); } }
    static File temp() throws IOException { File d = Files.createTempDirectory("bbbench").toFile(); d.deleteOnExit(); return d; }
    static void put(File f, String text) throws IOException { f.getParentFile().mkdirs(); Files.write(f.toPath(), text.getBytes(StandardCharsets.UTF_8)); }
    static String get(File f) throws IOException { return new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8); }

    public static void main(String[] args) throws Exception {
        // ---- the backup and the restore ----
        File base = temp(), saves = new File(base, "user/savedata");
        File saveDir = new File(saves, BenchStore.SAVE_REL);
        put(new File(saveDir, "userdata0000"), "player one");
        put(new File(saveDir, "userdata0010"), "player ten");
        put(new File(base, "bbport.ini"), "upscaler=gsr2\ncheat_health=0\nfps_limit=60\n");
        put(new File(base, "bionic-local.sh"), "export BB_X=1\ntrue\n");
        File pack = temp();
        put(new File(pack, "save/userdata0000"), "bench one");
        put(new File(pack, "save/userdata0001"), "bench two");
        BenchStore.backup(base, saveDir, "20261130-120000");
        check(BenchStore.runUnderWay(base), "marker written");
        try { BenchStore.backup(base, saveDir, "x"); check(false, "a second backup while a run is under way"); } catch (IOException e) { check(true, "second backup refused"); }
        SaveBackup.restore(saveDir, new File(pack, "save"));
        check(get(new File(saveDir, "userdata0000")).equals("bench one") && new File(saveDir, "userdata0001").isFile() && !new File(saveDir, "userdata0010").exists(), "pack save in");
        BenchStore.setIni(new File(base, "bbport.ini"), "cheat_health", "1");
        check(get(new File(base, "bbport.ini")).equals("upscaler=gsr2\ncheat_health=1\nfps_limit=60\n"), "ini edited in place: " + get(new File(base, "bbport.ini")));
        put(new File(base, "bionic-local.sh"), BenchStore.localScript("export BB_X=1\ntrue\n", BenchStore.benchEnv(2)));
        check(get(new File(base, "bionic-local.sh")).startsWith("export BB_X=1\ntrue\n# --- the in-app benchmark"), "the player's lines come first");
        put(new File(base, "bench/route.bbstops"), BenchStore.BUNDLED_ROUTE);
        check(BenchStore.restore(base) == null, "restore ok");
        check(!BenchStore.runUnderWay(base) && !BenchStore.backupDir(base).exists(), "marker and backup gone");
        check(get(new File(saveDir, "userdata0000")).equals("player one") && get(new File(saveDir, "userdata0010")).equals("player ten") && !new File(saveDir, "userdata0001").exists(), "save back");
        check(get(new File(base, "bbport.ini")).equals("upscaler=gsr2\ncheat_health=0\nfps_limit=60\n"), "ini back");
        check(get(new File(base, "bionic-local.sh")).equals("export BB_X=1\ntrue\n"), "local script back");
        check(!new File(base, "bench/route.bbstops").exists(), "route removed");
        check(BenchStore.restore(base) == null, "restore without a marker does nothing");

        // no bionic-local.sh and no save before the run: both are gone again afterwards
        File base2 = temp();
        File save2 = new File(new File(base2, "user/savedata"), BenchStore.SAVE_REL);
        put(new File(base2, "bbport.ini"), "a=b\n");
        BenchStore.backup(base2, save2, "20261130-130000");
        SaveBackup.restore(save2, new File(pack, "save"));
        put(new File(base2, "bionic-local.sh"), BenchStore.localScript("", BenchStore.benchEnv(2)));
        check(BenchStore.restore(base2) == null, "restore 2");
        check(!save2.exists() && !new File(base2, "bionic-local.sh").exists(), "no save and no script before: none after");

        // a missing backup is reported, the marker stays (the next start tries again)
        File base3 = temp();
        File save3 = new File(new File(base3, "user/savedata"), BenchStore.SAVE_REL);
        put(new File(save3, "userdata0000"), "keep me");
        put(new File(base3, "bbport.ini"), "a=b\n");
        BenchStore.backup(base3, save3, "20261130-140000");
        SaveBackup.restore(save3, new File(pack, "save"));
        SaveBackup.deleteTree(BenchStore.backupDir(base3));
        String problem = BenchStore.restore(base3);
        check(problem != null && BenchStore.runUnderWay(base3), "a missing backup is reported and the marker stays: " + problem);

        // ---- the pack ----
        File packs = temp();
        check(BenchStore.findPack(Arrays.asList(new File(packs, "none"))) == null, "no folder: no pack");
        put(new File(packs, "benchmark/save/readme.txt"), "x");
        BenchStore.Pack p = BenchStore.findPack(Arrays.asList(new File(packs, "benchmark")));
        check(p != null && p.problem != null, "a folder without userdata0000 has a problem");
        put(new File(packs, "benchmark/save/userdata0000"), "x");
        p = BenchStore.findPack(Arrays.asList(new File(packs, "none"), new File(packs, "benchmark")));
        check(p != null && p.problem == null && p.route == null, "usable pack, bundled route");
        put(new File(packs, "benchmark/route.bbstops"), "bbstops 1\nstop 1 2 3 0.5\nstop 4 5 6 1.5\n");
        p = BenchStore.findPack(Arrays.asList(new File(packs, "benchmark")));
        check(p.route != null && BenchStore.countStops(get(p.route)) == 2, "own route");
        check(BenchStore.countStops(BenchStore.BUNDLED_ROUTE) == 6, "bundled route: 6 stops");

        // ---- the log ----
        List<String> log = new ArrayList<>(Arrays.asList(
            "GPU: Turnip Adreno (TM) 740 (integrated), 11441 MiB VRAM; turnip Mesa driver 26.99.99",
            "GPU driver: automatic -> turnip-gen8-v39 (GPU driver auto: x)",
            "GPU driver: turnip-gen8-v39 (installed from a zip)",
            "bench: kgsl max_gpuclk=719000000 max_pwrlevel=0 min_pwrlevel=5 thermal_pwrlevel=0 (na: not readable by this process)",
            "bench: summary window=stop1 frames=1138 dur_s=29.99 fps=37.95 low1_fps=18.98 p99_ms=30.28 sd_ms=3.92 max_ms=103.90 gpu_busy_pct=na gpu_kgsl_pct=61.5 gpuclk_mhz=680",
            "bench: summary window=stop1_lap2 frames=1087 dur_s=29.99 fps=36.24 low1_fps=11.23 p99_ms=53.60 sd_ms=7.59 max_ms=140.25 gpu_busy_pct=0.0 gpu_kgsl_pct=na gpuclk_mhz=na",
            "bench: done"));
        BenchStore.LogFacts f = BenchStore.parseLog(log);
        check(f.windows.size() == 2 && f.done && f.driver.contains("installed from a zip") && f.device.startsWith("Turnip Adreno"), "log facts");
        check(BenchStore.lng(f.windows.get(1), "lap") == 2 && BenchStore.lng(f.windows.get(1), "stop") == 1, "lap parsed");
        check(f.windows.get(0).get("gpu_busy_pct") == null && BenchStore.dbl(f.windows.get(0), "gpu_kgsl_pct") == 61.5, "na is null");

        // ---- records, the report and the comparison ----
        Map<String, Object> a = run("20261130-150000", "turnip-gen8-v39", 37.0, "1");
        Map<String, Object> b = run("20261130-160000", "stock", 30.5, "0");
        File store = temp();
        BenchStore.saveRun(store, a);
        BenchStore.saveRun(store, b);
        List<Map<String, Object>> runs = BenchStore.loadRuns(store);
        check(runs.size() == 2 && runs.get(0).get("id").equals("20261130-160000"), "runs load, newest first");
        check(Math.abs(BenchStore.avgFps(runs.get(1)) - 37.0) < 0.01, "average of the measured lap");
        List<String> cmp = BenchStore.compareLines(runs.get(1), runs.get(0));
        String joined = String.join("\n", cmp);
        check(joined.contains("! GPU driver") && joined.contains("! setting upscaler: A 1  |  B 0") && joined.contains("-17.6%"), "compare shows the driver, the setting and the change:\n" + joined);
        check(!joined.contains("! setting fps_limit"), "same settings are not flagged");
        check(BenchStore.reportText(runs.get(1)).contains("Average FPS") && BenchStore.reportLines(runs.get(1)).size() > 10, "report text");
        check(BenchStore.deleteRun(store, "20261130-150000") && BenchStore.loadRuns(store).size() == 1, "delete a run");
        // ---- export / import settings as bbport.ini ----
        Map<String, Object> ex = new LinkedHashMap<>(); ex.put("id", "20261201-000000"); ex.put("status", "ok"); ex.put("app_version", "3.0.2-test");
        Map<String, Object> es = new LinkedHashMap<>(); es.put("model_lod", "1"); es.put("fps_limit", "0"); es.put("shadow_distance", "0.50"); es.put("cheat_health", "1"); es.put("api_key", "SECRET123"); es.put("gpu_driver", "turnip-gen8-v39"); ex.put("settings", es); ex.put("native_code", "abc");
        java.util.List<String> ini = BenchStore.iniLines(ex);
        check(ini.contains("model_lod=1") && ini.contains("fps_limit=0") && ini.contains("shadow_distance=0.50") && ini.contains("gpu_driver=turnip-gen8-v39"), "iniLines key=value");
        boolean leaked = false; for (String l : ini) if (l.contains("SECRET123") || l.toLowerCase().contains("api_key")) leaked = true;
        check(!leaked, "iniLines drops credential-looking keys");
        check(ini.contains("cheat_health=1"), "iniLines includes recorded cheat_health (not silently hidden) but applyIni skips it");
        String iniText = BenchStore.ini(ex);
        check(iniText.contains("model_lod=1") && iniText.contains("cheat_health=1") && iniText.contains("applied automatically") && iniText.contains("status=ok"), "ini file text + comments");
        File tmpIni = Files.createTempFile("bbport", ".ini").toFile();
        java.nio.file.Files.write(tmpIni.toPath(), "model_lod=0\nkeep_me=42\n".getBytes(java.nio.charset.StandardCharsets.UTF_8));
        BenchStore.applyIni(tmpIni, ex);
        java.util.Map<String, String> applied = BenchStore.readIni(tmpIni);
        check(applied.get("model_lod").equals("1") && applied.get("fps_limit").equals("0") && applied.get("gpu_driver").equals("turnip-gen8-v39"), "applyIni sets recorded keys");
        check(applied.get("keep_me").equals("42"), "applyIni keeps unrelated keys");
        check(applied.get("cheat_health") == null, "applyIni does NOT apply infinite health");
        check(!applied.containsKey("api_key"), "applyIni does not add credential keys");

        System.out.println(checks + " checks, " + failed + " failed");
        if (failed != 0) System.exit(1);
    }

    static Map<String, Object> run(String id, String driver, double fps, String upscaler) {
        Map<String, Object> r = new LinkedHashMap<>();
        r.put("id", id);
        r.put("time_ms", 1_700_000_000_000L);
        r.put("status", "ok");
        r.put("gpu_driver", "GPU driver: " + driver + " (installed from a zip)");
        Map<String, Object> s = new LinkedHashMap<>();
        s.put("upscaler", upscaler);
        s.put("fps_limit", "60");
        r.put("settings", s);
        List<Object> w = new ArrayList<>();
        for (int lap = 1; lap <= 2; ++lap) {
            Map<String, Object> x = new LinkedHashMap<>();
            x.put("stop", 1L); x.put("lap", (long) lap); x.put("frames", 1000L); x.put("fps", lap == 1 ? fps - 5 : fps);
            x.put("low1_fps", 10.0); x.put("p99_ms", 50.0); x.put("sd_ms", 5.0); x.put("max_ms", 100.0);
            x.put("gpu_busy_pct", null); x.put("gpu_kgsl_pct", 60.0); x.put("gpuclk_mhz", 680.0);
            w.add(x);
        }
        r.put("windows", w);
        return r;
    }
}



