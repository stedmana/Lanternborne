// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

import java.io.ByteArrayInputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Host-JDK test of the sweep planning (BenchSweep), the analysis (BenchStats) and the export (BenchExport). Run: tests/android-bench/run.sh */
public final class BenchSweepTest {
    static int checks, failed;
    static void check(boolean ok, String what) { ++checks; if (!ok) { ++failed; System.out.println("FAIL: " + what); } }

    static List<BenchSweep.Option> catalog() {
        List<BenchSweep.Option> c = new ArrayList<>();
        c.add(new BenchSweep.Option("preset", "Upscaling level", "main", "3").add("0", "Native").add("1", "Quality").add("2", "Balanced").add("3", "Performance").add("4", "Ultra").add("5", "Potato"));
        c.add(new BenchSweep.Option("model_lod", "Model detail", "main", "0").add("-2", "Highest").add("0", "Game default").add("1", "Lower").add("2", "Lowest"));
        c.add(new BenchSweep.Option("shadow_distance", "Shadow distance", "main", "1.00").add("0.50", "Short").add("0.75", "Shorter").add("1.00", "Game default").add("1.50", "Longer"));
        c.add(new BenchSweep.Option(BenchStats.DRIVER, "GPU driver", "system", "auto").add("auto", "Automatic").add("system", "Phone's own"));
        return c;
    }
    static Map<String, String> map(String... kv) {
        Map<String, String> m = new LinkedHashMap<>();
        for (int i = 0; i < kv.length; i += 2) m.put(kv[i], kv[i + 1]);
        return m;
    }
    static Map<String, Object> run(String id, String sweep, String role, String label, String key, String value, String baseId, double fps, double low,
                                   Map<String, String> settings, String app) {
        Map<String, Object> r = new LinkedHashMap<>();
        r.put("id", id);
        r.put("time_ms", 1_700_000_000_000L);
        r.put("status", "ok");
        r.put("app_version", app);
        r.put("native_code", "abc123 (built x)");
        r.put("gpu_driver", "GPU driver: turnip-gen8-v39 (installed from a zip)");
        if (sweep != null) { r.put("sweep_id", sweep); r.put("sweep_role", role); r.put("sweep_label", label); r.put("sweep_key", key); r.put("sweep_value", value); r.put("sweep_baseline_id", baseId); }
        r.put("settings", new LinkedHashMap<String, Object>(settings));
        Map<String, Object> bs = new LinkedHashMap<>();
        bs.put("percent", 80L); bs.put("charging", true); bs.put("temp_c", 31.5);
        r.put("battery_start", bs);
        List<Object> ws = new ArrayList<>();
        for (int lap = 1; lap <= 2; ++lap) for (long stop = 1; stop <= 2; ++stop) {
            Map<String, Object> w = new LinkedHashMap<>();
            w.put("stop", stop); w.put("lap", (long) lap); w.put("frames", 1000L);
            w.put("fps", lap == 1 ? fps - 10 : fps); w.put("low1_fps", lap == 1 ? low - 5 : low);
            w.put("p99_ms", 40.0); w.put("max_ms", 90.0); w.put("sd_ms", 4.0); w.put("gpu_busy_pct", null); w.put("gpu_kgsl_pct", 55.0); w.put("gpuclk_mhz", 680.0);
            ws.add(w);
        }
        r.put("windows", ws);
        return r;
    }

    public static void main(String[] args) throws Exception {
        List<BenchSweep.Option> cat = catalog();
        Map<String, String> current = map("preset", "3", "model_lod", "0", "cheat_health", "0");

        // ---- the plan: 2 model detail values + 2 upscaling levels = 4 variations + the baseline = 5 runs ----
        Map<String, List<String>> vars = new LinkedHashMap<>();
        vars.put("model_lod", Arrays.asList("1", "2"));
        vars.put("preset", Arrays.asList("2", "4"));
        BenchSweep.Plan p = BenchSweep.plan(cat, current, new LinkedHashMap<String, String>(), vars, true, null);
        check(p.items.size() == 5, "5 runs: " + p.items.size());
        check(p.items.get(0).baseline && p.items.get(0).changes.isEmpty(), "the baseline is first and changes nothing");
        for (int i = 1; i < 5; ++i) check(p.items.get(i).changes.size() == 1, "each variation changes exactly one setting: " + p.items.get(i).label);
        check(p.items.get(1).key.equals("preset") && p.items.get(1).value.equals("2") && p.items.get(3).key.equals("model_lod"), "catalog order, option value order");
        check(BenchSweep.estimateMinutes(5, 6, 0) > BenchSweep.estimateMinutes(1, 6, 0) * 4, "the estimate grows with the runs");
        // baseline edits are part of every run, the changed value equal to the baseline's own is left out
        Map<String, String> edits = map("shadow_distance", "0.5");
        Map<String, String> base = new LinkedHashMap<>(current);
        base.putAll(edits);
        Map<String, List<String>> vars2 = new LinkedHashMap<>();
        vars2.put("model_lod", Arrays.asList("0", "1"));
        vars2.put("shadow_distance", Arrays.asList("0.50", "1.50"));
        BenchSweep.Plan p2 = BenchSweep.plan(cat, base, edits, vars2, true, null);
        check(p2.items.size() == 3 && p2.dropped == 2, "equal values dropped: " + p2.items.size() + " runs, " + p2.dropped + " dropped");
        check(p2.items.get(2).changes.get("shadow_distance").equals("1.50") && p2.items.get(1).changes.get("shadow_distance").equals("0.5"), "edits kept, the variation wins");
        check(p2.items.get(0).changes.get("shadow_distance").equals("0.5"), "the baseline carries the edits");

        // ---- skip the baseline, and the identical baseline of a stored run ----
        Map<String, Object> stored = run("20261130-100000", "sweep-a", "baseline", "baseline", null, null, "20261130-100000", 40, 20, map("preset", "3", "model_lod", "0"), "3.0.2-test");
        List<Map<String, Object>> storedRuns = new ArrayList<>();
        storedRuns.add(stored);
        check("20261130-100000".equals(BenchSweep.identicalBaseline(storedRuns, cat, current, "3.0.2-test", "abc123 (built x)")), "identical baseline found (a missing key is the default)");
        check(BenchSweep.identicalBaseline(storedRuns, cat, current, "3.0.3", "abc123 (built x)") == null, "another app version: not identical");
        check(BenchSweep.identicalBaseline(storedRuns, cat, current, "3.0.2-test", "other") == null, "another native code: not identical");
        check(BenchSweep.identicalBaseline(storedRuns, cat, map("preset", "2"), "3.0.2-test", "abc123 (built x)") == null, "another setting: not identical");
        check(BenchSweep.identicalBaseline(storedRuns, cat, map("preset", "3", "model_lod", "0.0"), "3.0.2-test", "abc123 (built x)") != null, "numbers compare as numbers");
        BenchSweep.Plan p3 = BenchSweep.plan(cat, current, new LinkedHashMap<String, String>(), vars, false, "20261130-100000");
        check(p3.items.size() == 4 && !p3.items.get(0).baseline && "20261130-100000".equals(p3.baselineRunId), "skip baseline: 4 runs, compared with the stored one");

        // ---- the analysis ----
        List<Map<String, Object>> all = new ArrayList<>();
        all.add(run("20261130-120300", "sweep-b", "variation", "Model detail = Lower", "model_lod", "1", "20261130-100000", 44, 22, map("preset", "3", "model_lod", "1"), "3.0.2-test"));
        all.add(run("20261130-120200", "sweep-b", "variation", "Model detail = Lowest", "model_lod", "2", "20261130-100000", 36, 15, map("preset", "3", "model_lod", "2"), "3.0.2-test"));
        all.add(run("20261130-120100", "sweep-b", "variation", "Upscaling level = Balanced", "preset", "2", "20261130-100000", 30, 14, map("preset", "2", "model_lod", "0"), "3.0.2-test"));
        all.add(stored);
        List<BenchStats.Row> rows = BenchStats.byRun(all, null);
        check(rows.size() == 4 && rows.get(0).label.equals("Model detail = Lower"), "rows newest first, labelled");
        check(Math.abs(rows.get(0).dFps - 10.0) < 0.01 && Math.abs(rows.get(0).dLow - 10.0) < 0.01, "+10 % against the baseline from another sweep");
        check(Math.abs(rows.get(1).dFps + 10.0) < 0.01, "-10 %");
        check(rows.get(3).baseline && rows.get(3).dFps == null && rows.get(3).fps == 40.0, "the baseline has no delta; the means skip lap 1");
        BenchStats.Filter f = new BenchStats.Filter();
        f.sweep = "sweep-b";
        check(BenchStats.byRun(all, f).size() == 3 && BenchStats.byRun(all, f).get(0).dFps != null, "a filter hides runs, not their baselines");
        check(BenchStats.distinct(all, "sweep").size() == 2 && BenchStats.distinct(all, "app").size() == 1, "distinct filter values");
        Map<String, Object> ref = BenchStats.reference(all);
        check(ref == stored, "the reference is the newest baseline");
        BenchSweep.Option lod = BenchSweep.find(cat, "model_lod");
        List<BenchStats.Group> groups = BenchStats.bySetting(all, null, lod, cat, ref);
        Map<String, BenchStats.Group> byValue = new LinkedHashMap<>();
        for (BenchStats.Group g : groups) byValue.put(g.value, g);
        check(byValue.size() == 3 && byValue.containsKey("0") && byValue.containsKey("1") && byValue.containsKey("2"), "groups by value: " + byValue.keySet());
        check(byValue.get("0").comparable == 1 && byValue.get("0").n == 2 && !byValue.get("0").mixed, "two results with model detail 0, one comparable");
        check(byValue.get("1").comparable == 1 && byValue.get("1").fps == 44.0 && !byValue.get("1").mixed, "a comparable group");
        // the Balanced run differs from the reference in the preset: with model_lod grouping it is not comparable, so group 0 uses the baseline only
        check(byValue.get("0").fps == 40.0, "group 0 uses the comparable result only: " + byValue.get("0").fps);
        BenchSweep.Option preset = BenchSweep.find(cat, "preset");
        BenchStats.Group balanced = null;
        for (BenchStats.Group g : BenchStats.bySetting(all, null, preset, cat, ref)) if (g.value.equals("2")) balanced = g;
        check(balanced != null && balanced.n == 1 && balanced.comparable == 1, "grouping by preset ignores the preset itself");
        List<Map<String, Object>> mixedOnly = new ArrayList<>();
        mixedOnly.add(run("20261130-130000", null, null, null, null, null, null, 50, 25, map("preset", "5", "model_lod", "1"), "3.0.9"));
        List<BenchStats.Group> mixed = BenchStats.bySetting(mixedOnly, null, lod, cat, stored);
        check(mixed.size() == 1 && mixed.get(0).mixed && mixed.get(0).maxDiffs >= 2, "a result whose other settings and app differ is flagged mixed");

        // ---- the export ----
        Map<String, String> s = map("preset", "3", "note", "a,b \"q\"");
        Map<String, Object> odd = run("20261130-140000", "sweep-c", "baseline", "baseline, with \"quotes\"", null, null, "20261130-140000", 40, 20, s, "3.0.2");
        List<Map<String, Object>> export = new ArrayList<>(all);
        export.add(odd);
        String csv = BenchExport.csv(export, export);
        String[] lines = csv.split("\n");
        check(lines.length == 1 + export.size() * 4, "one row per run, stop and lap: " + lines.length);
        check(lines[0].startsWith("run_id,time,sweep_id,sweep_role") && lines[0].contains("setting.model_lod") && lines[0].contains("setting.preset") && lines[0].contains("battery_start_temp_c"), "header");
        check(csv.contains("\"baseline, with \"\"quotes\"\"\"") && csv.contains("\"a,b \"\"q\"\"\""), "quoting");
        check(csv.contains("20261130-120300,") && csv.contains(",sweep-b,variation,Model detail = Lower,model_lod,1,20261130-100000,"), "sweep columns and the baseline run id");
        int columns = lines[0].split(",").length;
        check(lines[1].split(",", -1).length == columns, "a row has as many cells as the header (" + columns + ")");
        String summary = BenchExport.summaryCsv(export, export);
        check(summary.split("\n").length == 1 + export.size() && summary.contains(",10,"), "the summary csv: one row per run");
        byte[] zip = BenchExport.zip(export, export, "all stored results", "now");
        Set<String> names = new LinkedHashSet<>();
        String readme = null;
        try (ZipInputStream z = new ZipInputStream(new ByteArrayInputStream(zip))) {
            for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                names.add(e.getName());
                if (e.getName().equals("README.txt")) readme = new String(z.readAllBytes(), StandardCharsets.UTF_8);
            }
        }
        check(names.contains("README.txt") && names.contains("results.csv") && names.contains("runs.csv") && names.contains("results.json") && names.contains("runs/20261130-120300.json")
            && names.size() == 4 + export.size(), "zip entries: " + names);
        check(readme != null && readme.contains("gpu_kgsl_pct") && readme.contains("sweep_role") && readme.contains("setting.<key>"), "the README describes the columns");

        // ---- effective FPS: weighted geometric mean of average FPS and 1% low ----
        double w = BenchStats.DEFAULT_W;
        check(w == 0.5, "default w=0.5 cares evenly about speed and stability");
        Double e = BenchStats.effectiveFps(60.0, 30.0, 0.5);
        check(e != null && Math.abs(e - Math.sqrt(60.0 * 30.0)) < 1e-9, "w=0.5: sqrt(avg*low1) = " + e);
        check(Math.abs(BenchStats.effectiveFps(60.0, 30.0, 0.0) - 60.0) < 1e-9, "w=0: average FPS");
        check(Math.abs(BenchStats.effectiveFps(60.0, 30.0, 1.0) - 30.0) < 1e-9, "w=1: 1% low");
        check(BenchStats.effectiveFps(60.0, 60.0, 0.5) > BenchStats.effectiveFps(60.0, 30.0, 0.5), "a lower 1% low lowers effective FPS");
        check(BenchStats.effectiveFps(60.0, 60.0, 0.5) <= 60.0 + 1e-9, "effective FPS never exceeds average FPS at w=0.5");
        check(BenchStats.effectiveFps(60.0, 0.0, 0.5) == 0.0, "a zero 1% low makes effective FPS zero");
        check(BenchStats.effectiveFps(0.0, 30.0, 0.5) == 0.0, "a zero average makes effective FPS zero");
        check(BenchStats.effectiveFps(null, 30.0, 0.5) == null && BenchStats.effectiveFps(60.0, null, 0.5) == null, "missing rates -> null");
        check(BenchStats.effectiveFps(Double.NaN, 30.0, 0.5) == null && BenchStats.effectiveFps(60.0, Double.POSITIVE_INFINITY, 0.5) == null, "non-finite -> null");
        check(Math.abs(BenchStats.effectiveFps(60.0, 30.0, 9.0) - 30.0) < 1e-9 && Math.abs(BenchStats.effectiveFps(60.0, 30.0, -1.0) - 60.0) < 1e-9, "w clamped to [0,1]");
        check(Math.abs(BenchStats.effectiveFps(60.0, 30.0, Double.NaN) - Math.sqrt(60.0 * 30.0)) < 1e-9, "NaN w -> default 0.5");
        Map<String, Object> bad = new LinkedHashMap<>(); bad.put("status", "incomplete");
        check(BenchStats.effectiveFps(bad, 0.5) == null, "not status=ok -> null");

        // ---- grid search (Stage B) ----
        BenchSweep.Option lodG = new BenchSweep.Option("model_lod", "Model detail", "main", "0").add("0", "Game default").add("1", "Lower").add("2", "Lowest");
        BenchSweep.Option shG = new BenchSweep.Option("shadow_distance", "Shadow distance", "main", "1.00").add("0.00", "Shorter").add("1.00", "Normal").add("2.00", "Longer");
        List<BenchSweep.Option> catG = new ArrayList<>(); catG.add(lodG); catG.add(shG);
        Map<String, String> baseG = new LinkedHashMap<>(); baseG.put("model_lod", "0"); baseG.put("shadow_distance", "1.00");
        Map<String, List<String>> sel = new LinkedHashMap<>();
        sel.put("model_lod", java.util.Arrays.asList("1", "2"));
        sel.put("shadow_distance", java.util.Arrays.asList("0.00", "1.00"));
        BenchSweep.Plan grid = BenchSweep.gridPlan(catG, baseG, new LinkedHashMap<String, String>(), sel, true, null);
        check(grid.items.size() == 1 + 4, "grid: baseline + 2x2 combinations = 5"); // 1 + 2*2
        int multi = 0; for (BenchSweep.Item it : grid.items) if (it.changes.size() == 2) ++multi;
        check(multi == 4, "every grid combo changes both selected settings"); // excluding baseline
        check(grid.items.get(0).baseline && !grid.items.get(1).baseline, "baseline first, then combos");
        check(grid.items.get(1).changes.get("model_lod").equals("1") && grid.items.get(1).changes.get("shadow_distance").equals("0.00"), "first combo = catalog+value order");
        // not dropping a value equal to the baseline in a grid
        Map<String, List<String>> sel2 = new LinkedHashMap<>(); sel2.put("model_lod", java.util.Arrays.asList("0", "1"));
        check(BenchSweep.gridPlan(catG, baseG, new LinkedHashMap<String, String>(), sel2, false, null).items.size() == 2, "grid keeps value==baseline (exactly what was ticked)");
        // 3x3=9 < GRID_MAX
        boolean gridThrew = false;
        try { java.util.Map<String, List<String>> big = new java.util.LinkedHashMap<>(); big.put("model_lod", java.util.Arrays.asList("0", "1", "2")); big.put("shadow_distance", java.util.Arrays.asList("0.00", "1.00", "2.00"));
            BenchSweep.Plan grid9 = BenchSweep.gridPlan(catG, baseG, new java.util.LinkedHashMap<String, String>(), big, false, null); check(grid9.items.size() == 9, "3x3=9 grid");
        } catch (IllegalArgumentException ex) { gridThrew = true; }
        check(!gridThrew, "3x3 under GRID_MAX ok");

        // ---- greedy sequential (Stage C) ----
        Map<String, List<String>> gvar = new LinkedHashMap<>(); // greedyGroup builds it
        List<BenchSweep.Item> gstep = BenchSweep.greedyGroup(catG, baseG, new LinkedHashMap<String, String>(), lodG, java.util.Arrays.asList("1", "2"), null);
        check(gstep.size() == 2, "greedy step: 2 values, no baseline, no drop==baseline value '0' passed");
        check(gstep.get(0).changes.get("model_lod").equals("1"), "greedy on top of current best-so-far");
        check(!gstep.get(0).changes.containsKey("shadow_distance") || gstep.get(0).changes.get("shadow_distance").equals("1.00"), "untouched settings inherited");
        // pickBest / carryForward on synthetic status=ok runs
        List<Map<String, Object>> cand = new ArrayList<>();
        cand.add(run("a", null, null, null, null, null, null, 50, 40, map("model_lod", "1"), "x"));
        cand.add(run("b", null, null, null, null, null, null, 45, 45, map("model_lod", "2"), "x"));
        cand.add(run("c", null, null, null, null, null, null, 90, 5, map("model_lod", "0"), "x"));
        Map<String, Object> notOk = run("d", null, null, null, null, null, null, 999, 999, map("model_lod", "1"), "x"); notOk.put("status", "incomplete"); cand.add(notOk);
        Map<String, Object> best = BenchStats.pickBest(cand, 0.5);
        check(best != null && BenchStore.str(best, "status").equals("ok"), "pickBest only status=ok");
        check(best != null && best.get("id").equals("b"), "pickBest: 1%-low-stable run beats high-fps unstable"); // sqrt(45*45)=45 vs sqrt(50*40)=44.7 vs sqrt(90*5)=21
        Map<String, String> carried = BenchStats.carryForward(baseG, lodG, cand, 0.5);
        check("2".equals(carried.get("model_lod")), "carryForward sets best value");
        check("1.00".equals(carried.get("shadow_distance")), "carryForward keeps other settings");
        // NOT_AUTO
        BenchSweep.Option fpsLim = new BenchSweep.Option("fps_limit", "FPS limit", "main", "30").add("30", "30").add("0", "None");
        check(BenchStats.NOT_AUTO.contains("fps_limit") && BenchStats.NOT_AUTO.contains("lsfg_multiplier"), "fps cap + frame-gen not auto-picked");
        check(BenchStats.bestValue(cand, fpsLim, 0.5) == null, "bestValue null for NOT_AUTO key");

        // ---- impact report (Stage D) ----
        List<Map<String, Object>> imp = new ArrayList<>();
        imp.add(run("i0", null, null, null, null, null, null, 50, 50, map("model_lod", "0"), "x"));
        imp.add(run("i1", null, null, null, null, null, null, 50, 50, map("model_lod", "0"), "x"));
        imp.add(run("i2", null, null, null, null, null, null, 60, 60, map("model_lod", "1"), "x"));
        imp.add(run("i3", null, null, null, null, null, null, 30, 30, map("model_lod", "2"), "x"));
        for (int i = 0; i < imp.size(); ++i) imp.get(i).put("sweep_role", i < 2 ? "baseline" : "variation");
        List<BenchStats.Effect> effects = BenchStats.impacts(imp, catG, 0.5);
        boolean any = false; for (BenchStats.Effect ef : effects) if (ef.key.equals("model_lod")) { any = true; check(ef.n >= 1 && ef.mean != null, "impact group has mean effectiveFps"); }
        check(any, "impacts reports a varying setting");
        System.out.println(checks + " checks, " + failed + " failed");
        if (failed != 0) System.exit(1);
    }
}
