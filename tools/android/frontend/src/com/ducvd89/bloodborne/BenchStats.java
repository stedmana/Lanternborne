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
        if (named != null && named != run && "ok".equals(BenchStore.str(named, "status"))) return named; // a crashed baseline is not a baseline
        String sweep = BenchStore.str(run, "sweep_id");
        if (sweep != null) for (Map<String, Object> r : all)
            if (sweep.equals(BenchStore.str(r, "sweep_id")) && "baseline".equals(BenchStore.str(r, "sweep_role")) && "ok".equals(BenchStore.str(r, "status"))) return r;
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

    /** Default weight w for {@link #effectiveFps}: 0.5 cares evenly about average FPS and 1% low. */
    static final double DEFAULT_W = 0.5;

    /** Effective FPS, a weighted geometric mean of average FPS and 1% low:
     *  {@code (avg_fps ^ (1 - w)) * (low1_fps ^ w)} with w in [0,1] (w=0 -> average FPS, w=1 -> 1% low, w=0.5 -> sqrt(avg*low1)).
     *  A lower 1% low drags it down, more as w rises; it never exceeds the average. Null when a rate is missing or not finite, or the run
     *  is not status=ok; 0 when either rate is 0 (0 &lt; w &lt; 1) or non-positive at the w=0/w=1 boundary. */
    static Double effectiveFps(Map<String, Object> run, double w) {
        if (run == null || !"ok".equals(BenchStore.str(run, "status"))) return null;
        return effectiveFps(BenchStore.avgFps(run), BenchStore.avgLow1(run), w);
    }
    static Double effectiveFps(Double avgFps, Double low1Fps, double w) {
        if (avgFps == null || low1Fps == null) return null;
        if (Double.isNaN(avgFps) || Double.isNaN(low1Fps) || Double.isInfinite(avgFps) || Double.isInfinite(low1Fps)) return null;
        final double a = avgFps, l = low1Fps;
        if (Double.isNaN(w)) w = DEFAULT_W;
        w = Math.max(0.0, Math.min(1.0, w));
        if (w <= 0.0) return a > 0.0 ? a : 0.0; // w=0: average FPS (low1^0 = 1); a non-positive average is not a rate
        if (w >= 1.0) return l > 0.0 ? l : 0.0; // w=1: 1% low (avg^0 = 1); a non-positive low is not a rate
        if (a <= 0.0 || l <= 0.0) return 0.0;   // 0<w<1: a zero on either side makes the geometric mean 0
        final double v = Math.pow(a, 1.0 - w) * Math.pow(l, w);
        return (Double.isNaN(v) || Double.isInfinite(v)) ? null : v;
    }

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
    /** The run the others are measured against: the newest baseline run (status ok), else the newest ok run; null without one.
     *  A crashed / incomplete run is never a reference. */
    static Map<String, Object> reference(List<Map<String, Object>> runs) {
        Map<String, Object> first = null;
        for (Map<String, Object> r : runs) {
            if (!"ok".equals(BenchStore.str(r, "status"))) continue; // only a measured run is a reference
            if (first == null) first = r;
            if ("baseline".equals(BenchStore.str(r, "sweep_role"))) return r;
        }
        return first;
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
            if (!"ok".equals(BenchStore.str(r, "status"))) continue; // only measured runs; a crashed/incomplete isn't comparable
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
    // ---- pick best / greedy (Stage C) ----
    /** Setting keys never auto-picked by effectiveFps because they confound raw speed vs efficiency (a hard FPS cap; output-fps frame
     *  generation; an upscaling-preset bundle). Still sweepable manually and recorded; score those separately. */
    static final java.util.Set<String> NOT_AUTO = new java.util.HashSet<>(java.util.Arrays.asList("fps_limit", "lsfg_multiplier"));

    /** The status=ok run with the highest effectiveFps(...,w); null without one. Ties keep the first (caller's order). */
    static Map<String, Object> pickBest(List<Map<String, Object>> runs, double w) {
        Map<String, Object> best = null; Double bestScore = null;
        for (Map<String, Object> r : runs) {
            Double s = effectiveFps(r, w);
            if (s == null) continue;
            if (bestScore == null || s > bestScore) { bestScore = s; best = r; }
        }
        return best;
    }
    /** The value of setting `o` in the best status=ok run of `runs` (effectiveFps highest); null without one, or if `o` is in NOT_AUTO. */
    static String bestValue(List<Map<String, Object>> runs, BenchSweep.Option o, double w) {
        if (o == null || NOT_AUTO.contains(o.key)) return null; // don't auto-pick a confounding key (fps cap / frame-gen)
        Map<String, Object> b = pickBest(runs, w);
        return b == null ? null : BenchSweep.effective(BenchStore.settings(b), o);
    }
    /** Greedy carry-forward: `base` (current best-so-far) with `key` set to the best value found in `runs`; unchanged if none. */
    static Map<String, String> carryForward(Map<String, String> base, BenchSweep.Option o, List<Map<String, Object>> runs, double w) {
        Map<String, String> out = new LinkedHashMap<>(base);
        String best = bestValue(runs, o, w);
        if (best != null) out.put(o.key, best);
        return out;
    }
    /** The best value for setting `key`... (kept for callers that only have a key). */
    static Map<String, String> carryForward(Map<String, String> base, String key, List<Map<String, Object>> runs, double w, List<BenchSweep.Option> catalog) {
        BenchSweep.Option o = BenchSweep.find(catalog, key);
        return o == null ? new LinkedHashMap<>(base) : carryForward(base, o, runs, w);
    }

    // ---- impact report (Stage D) ----
    static final class Effect {
        String key, value;
        int n, comparable;
        Double mean;      // mean effectiveFps in this group (status=ok)
        Double baseline;  // effectiveFps of the reference/baseline run (same setting... baseline for comparison)
        Double deltaPct;  // mean vs baseline, percent
        boolean mixed;
    }
    /** Per setting, per value, what it does to effectiveFps(...,w) across stored runs: group mean, delta vs the group's baseline/reference,
     *  counts, and MIXED when other swept settings differ (so it's not isolated). Baseline order kept. */
    static List<Effect> impacts(List<Map<String, Object>> runs, List<BenchSweep.Option> catalog, double w) {
        List<Map<String, Object>> ok = new ArrayList<>();
        for (Map<String, Object> r : runs) if (effectiveFps(r, w) != null) ok.add(r);
        Map<String, Object> reference = reference(ok);
        List<Effect> out = new ArrayList<>();
        for (BenchSweep.Option o : catalog) {
            if (o.key.equals(DRIVER)) continue;
            Map<String, List<Map<String, Object>>> groups = new LinkedHashMap<>();
            for (Map<String, Object> r : ok) { String v = BenchSweep.effective(BenchStore.settings(r), o); groups.computeIfAbsent(v, k -> new ArrayList<>()).add(r); }
            if (groups.size() < 2) continue; // a setting that never varies has no impact to report
            Double baseEff = reference == null ? null : effectiveFps(reference, w);
            for (Map.Entry<String, List<Map<String, Object>>> e : groups.entrySet()) {
                Effect ef = new Effect(); ef.key = o.key; ef.value = e.getKey(); ef.n = e.getValue().size();
                List<Map<String, Object>> cmp = new ArrayList<>();
                for (Map<String, Object> r : e.getValue()) if (reference == null || differences(r, reference, catalog, o.key) == 0) { ++ef.comparable; cmp.add(r); }
                List<Map<String, Object>> use = cmp.isEmpty() ? e.getValue() : cmp; ef.mixed = cmp.isEmpty();
                ef.mean = meanEffective(use, w);
                ef.baseline = baseEff;
                ef.deltaPct = (baseEff != null && baseEff != 0 && ef.mean != null) ? (ef.mean - baseEff) * 100.0 / baseEff : null;
                out.add(ef);
            }
        }
        return out;
    }
    private static Double meanEffective(List<Map<String, Object>> runs, double w) {
        double sum = 0; int n = 0;
        for (Map<String, Object> r : runs) { Double s = effectiveFps(r, w); if (s != null) { sum += s; ++n; } }
        return n == 0 ? null : sum / n;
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
