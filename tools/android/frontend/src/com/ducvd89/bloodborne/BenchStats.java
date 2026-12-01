package com.ducvd89.bloodborne;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/** The analysis of the stored benchmark runs: one row per run with its change against the baseline, and the results grouped by the value of
 *  one setting. No Android classes (tested on a desktop JDK). */
final class BenchStats {
    private BenchStats() {}

    /** The pseudo setting that groups by the GPU driver that was in use (the game log's line), not by the setting's value ("auto"). */
    static final String DRIVER = "gpu_driver";

    static final class Filter {
        String sweep, driver, app;       // null: any
        boolean accepts(Map<String, Object> run) {
            if (sweep != null && !sweep.equals(BenchStore.str(run, "sweep_id"))) return false;
            if (driver != null && !driver.equals(BenchStore.driverShort(run))) return false;
            if (app != null && !app.equals(BenchStore.str(run, "app_version"))) return false;
            return true;
        }
    }
    static List<Map<String, Object>> filter(List<Map<String, Object>> runs, Filter f) {
        List<Map<String, Object>> out = new ArrayList<>();
        for (Map<String, Object> r : runs) if (f == null || f.accepts(r)) out.add(r);
        return out;
    }
    static List<String> distinct(List<Map<String, Object>> runs, String what) {
        Set<String> out = new LinkedHashSet<>();
        for (Map<String, Object> r : runs) {
            String v = what.equals("driver") ? BenchStore.driverShort(r) : BenchStore.str(r, what.equals("app") ? "app_version" : "sweep_id");
            if (v != null && !v.isEmpty()) out.add(v);
        }
        return new ArrayList<>(out);
    }

    // ---- by run ----
    static final class Row {
        Map<String, Object> run;
        String id, label;
        boolean baseline;
        Double fps, low1, dFps, dLow;   // dFps, dLow: percent against the baseline; null for the baseline itself or without one
        String baselineId;
    }
    static Map<String, Object> byId(List<Map<String, Object>> runs, String id) {
        if (id == null) return null;
        for (Map<String, Object> r : runs) if (id.equals(String.valueOf(r.get("id")))) return r;
        return null;
    }
    /** The run this one is compared with: the baseline named in its record, else the baseline of its sweep (the newest one); null for a single run. */
    static Map<String, Object> baselineOf(Map<String, Object> run, List<Map<String, Object>> all) {
        String role = BenchStore.str(run, "sweep_role");
        if ("baseline".equals(role)) return run;
        Map<String, Object> named = byId(all, BenchStore.str(run, "sweep_baseline_id"));
        if (named != null) return named;
        String sweep = BenchStore.str(run, "sweep_id");
        if (sweep != null) for (Map<String, Object> r : all) if (sweep.equals(BenchStore.str(r, "sweep_id")) && "baseline".equals(BenchStore.str(r, "sweep_role"))) return r;
        return null;
    }
    static String label(Map<String, Object> run) {
        String role = BenchStore.str(run, "sweep_role");
        if ("baseline".equals(role)) return "baseline";
        String l = BenchStore.str(run, "sweep_label");
        if (l != null && !l.isEmpty()) return l;
        return "single run";
    }
    static Double pct(Double base, Double x) { return base == null || x == null || base == 0 ? null : (x - base) * 100.0 / base; }

    /** Rows for the filtered runs (newest first); the baselines are looked for among all runs, so a filter does not hide them. */
    static List<Row> byRun(List<Map<String, Object>> all, Filter f) {
        List<Row> rows = new ArrayList<>();
        for (Map<String, Object> run : filter(all, f)) {
            Row r = new Row();
            r.run = run;
            r.id = String.valueOf(run.get("id"));
            r.label = label(run);
            r.baseline = "baseline".equals(BenchStore.str(run, "sweep_role"));
            r.fps = BenchStore.avgFps(run);
            r.low1 = BenchStore.avgLow1(run);
            Map<String, Object> base = baselineOf(run, all);
            if (base != null && base != run) {
                r.baselineId = String.valueOf(base.get("id"));
                r.dFps = pct(BenchStore.avgFps(base), r.fps);
                r.dLow = pct(BenchStore.avgLow1(base), r.low1);
            }
            rows.add(r);
        }
        return rows;
    }

    // ---- by setting ----
    /** The value of the setting in a run, as text: the effective bbport.ini value, or the driver in use for DRIVER. */
    static String valueOf(Map<String, Object> run, BenchSweep.Option o) {
        if (o.key.equals(DRIVER)) return BenchStore.driverShort(run);
        return BenchSweep.effective(BenchStore.settings(run), o);
    }
    /** How many things differ between two runs, apart from the setting `except`: the swept settings, the app and the native code. */
    static int differences(Map<String, Object> a, Map<String, Object> b, List<BenchSweep.Option> catalog, String except) {
        int n = 0;
        Map<String, String> sa = BenchStore.settings(a), sb = BenchStore.settings(b);
        for (BenchSweep.Option o : catalog) {
            if (o.key.equals(except)) continue;
            if (o.key.equals(DRIVER)) { if (!BenchStore.driverShort(a).equals(BenchStore.driverShort(b))) ++n; continue; }
            if (!BenchSweep.same(BenchSweep.effective(sa, o), BenchSweep.effective(sb, o))) ++n;
        }
        if (!String.valueOf(BenchStore.str(a, "app_version")).equals(String.valueOf(BenchStore.str(b, "app_version")))) ++n;
        if (!String.valueOf(BenchStore.str(a, "native_code")).equals(String.valueOf(BenchStore.str(b, "native_code")))) ++n;
        return n;
    }
    /** The run the others are measured against: the newest baseline run, else the newest run; null without runs. */
    static Map<String, Object> reference(List<Map<String, Object>> runs) {
        for (Map<String, Object> r : runs) if ("baseline".equals(BenchStore.str(r, "sweep_role"))) return r;
        return runs.isEmpty() ? null : runs.get(0);
    }
    static final class Group {
        String value, name;
        int n, comparable, maxDiffs;
        Double fps, low1;
        boolean mixed;          // no result of the group has the reference's other settings: the numbers mix other changes in
    }
    /** The filtered results grouped by the value of setting o (offered values first, others after). Each group's numbers are the means of the
     *  results whose other settings equal the reference's; with none, of all of them, and the group is flagged mixed. */
    static List<Group> bySetting(List<Map<String, Object>> all, Filter f, BenchSweep.Option o, List<BenchSweep.Option> catalog, Map<String, Object> reference) {
        List<Map<String, Object>> runs = filter(all, f);
        Map<String, List<Map<String, Object>>> groups = new LinkedHashMap<>();
        if (!o.key.equals(DRIVER)) for (String v : o.values) groups.put(v, new ArrayList<Map<String, Object>>());
        for (Map<String, Object> r : runs) {
            if (BenchStore.avgFps(r) == null) continue;
            String v = valueOf(r, o), key = null;
            for (String g : groups.keySet()) if (BenchSweep.same(g, v)) key = g;
            if (key == null) { key = v; groups.put(key, new ArrayList<Map<String, Object>>()); }
            groups.get(key).add(r);
        }
        List<Group> out = new ArrayList<>();
        for (Map.Entry<String, List<Map<String, Object>>> e : groups.entrySet()) {
            if (e.getValue().isEmpty()) continue;
            Group g = new Group();
            g.value = e.getKey();
            g.name = o.key.equals(DRIVER) ? e.getKey() : o.nameOf(e.getKey());
            g.n = e.getValue().size();
            List<Map<String, Object>> use = new ArrayList<>();
            for (Map<String, Object> r : e.getValue()) {
                int d = reference == null ? 0 : differences(r, reference, catalog, o.key);
                g.maxDiffs = Math.max(g.maxDiffs, d);
                if (d == 0) { ++g.comparable; use.add(r); }
            }
            g.mixed = use.isEmpty();
            if (use.isEmpty()) use = e.getValue();
            g.fps = mean(use, false);
            g.low1 = mean(use, true);
            out.add(g);
        }
        return out;
    }
    private static Double mean(List<Map<String, Object>> runs, boolean low) {
        double sum = 0;
        int n = 0;
        for (Map<String, Object> r : runs) {
            Double v = low ? BenchStore.avgLow1(r) : BenchStore.avgFps(r);
            if (v != null) { sum += v; ++n; }
        }
        return n == 0 ? null : sum / n;
    }
}
