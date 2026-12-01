package com.ducvd89.bloodborne;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/** The benchmark's settings sweep: one factor at a time. A plan is the baseline (the player's settings, with the edits made in the sweep
 *  page) plus, for every setting and every alternative value chosen for it, a run that is the baseline with exactly that one setting changed.
 *  No Android classes, so it is tested on a desktop JDK; the catalog of settings (BenchCatalog) is made from the tables of the graphics
 *  settings dialog. */
final class BenchSweep {
    private BenchSweep() {}

    /** A setting that can be swept: its bbport.ini key, the values the settings dialog offers (and their names), the value a missing key counts as. */
    static final class Option {
        final String key, title, group, def;
        final List<String> values = new ArrayList<>(), names = new ArrayList<>();
        Option(String key, String title, String group, String def) { this.key = key; this.title = title; this.group = group; this.def = def; }
        Option add(String value, String name) { values.add(value); names.add(name); return this; }
        /** The name of a value ("Game default" for "0"); the value itself when it is not one of the offered ones. */
        String nameOf(String value) {
            for (int i = 0; i < values.size(); ++i) if (same(values.get(i), value)) return names.get(i);
            return value == null ? "(not set)" : value;
        }
    }
    /** One run of a sweep. */
    static final class Item {
        String label;                 // "baseline" or "Shadow distance = Shorter"
        String key, value;            // null for the baseline
        boolean baseline;
        final Map<String, String> changes = new LinkedHashMap<>(); // the bbport.ini keys this run sets over the player's own file
    }
    static final class Plan {
        final List<Item> items = new ArrayList<>();
        String baselineRunId;         // an earlier run used as the baseline (the baseline run is skipped), else null
        int dropped;                  // alternative values equal to the baseline's own: not run
    }

    /** Numbers compare as numbers ("1.00" is "1"), everything else as text. */
    static boolean same(String a, String b) {
        if (a == null || b == null) return a == b;
        if (a.equals(b)) return true;
        try { return Math.abs(Double.parseDouble(a) - Double.parseDouble(b)) < 0.0005; } catch (NumberFormatException e) { return false; }
    }
    /** The value of the setting in a bbport.ini snapshot; the option's default when the key is missing or empty. */
    static String effective(Map<String, String> settings, Option o) {
        String v = settings == null ? null : settings.get(o.key);
        return v == null || v.isEmpty() ? o.def : v;
    }
    static Option find(List<Option> catalog, String key) {
        for (Option o : catalog) if (o.key.equals(key)) return o;
        return null;
    }

    /** The plan. base: the settings the baseline runs with (the player's file with the sweep page's edits on top); edits: just those edits;
     *  variations: setting key -> the alternative values to try; includeBaseline false: no baseline run, the variations compare with
     *  existingBaselineId (a stored run with the same baseline, or null). */
    static Plan plan(List<Option> catalog, Map<String, String> base, Map<String, String> edits, Map<String, List<String>> variations,
                     boolean includeBaseline, String existingBaselineId) {
        Plan plan = new Plan();
        if (includeBaseline) {
            Item b = new Item();
            b.label = "baseline";
            b.baseline = true;
            b.changes.putAll(edits);
            plan.items.add(b);
        } else plan.baselineRunId = existingBaselineId;
        for (Option o : catalog) {
            List<String> chosen = variations.get(o.key);
            if (chosen == null) continue;
            List<String> seen = new ArrayList<>();
            for (String v : o.values) {
                boolean wanted = false;
                for (String c : chosen) if (same(c, v)) wanted = true;
                if (!wanted) continue;
                if (same(v, effective(base, o))) { ++plan.dropped; continue; }
                boolean dup = false;
                for (String s : seen) if (same(s, v)) dup = true;
                if (dup) continue;
                seen.add(v);
                Item it = new Item();
                it.key = o.key;
                it.value = v;
                it.label = o.title + " = " + o.nameOf(v);
                it.changes.putAll(edits);
                it.changes.put(o.key, v);
                plan.items.add(it);
            }
        }
        return plan;
    }

    /** About how long the plan takes, in minutes: every run restarts the game (boot, title, loading, the route), plus the end. */
    static int estimateMinutes(int runs, int stops, int betweenRunsSeconds) {
        int perRun = 55 + 45 + BenchStore.LAPS * stops * (BenchStore.STOP_S + BenchStore.SETTLE_S) + 15 + betweenRunsSeconds;
        return (runs * perRun + 30 + 59) / 60;
    }

    /** The newest stored run (status ok) made with this baseline: the same app and native code, and every swept setting equal (a missing key
     *  counts as the default, so the GPU driver "auto" is "auto"). Its id, or null. runs: newest first. */
    static String identicalBaseline(List<Map<String, Object>> runs, List<Option> catalog, Map<String, String> base, String appVersion, String nativeCode) {
        for (Map<String, Object> run : runs) {
            if (!"ok".equals(BenchStore.str(run, "status"))) continue;
            if (!eq(BenchStore.str(run, "app_version"), appVersion) || !eq(BenchStore.str(run, "native_code"), nativeCode)) continue;
            Map<String, String> s = BenchStore.settings(run);
            boolean all = true;
            for (Option o : catalog) if (!same(effective(s, o), effective(base, o))) { all = false; break; }
            if (all) return String.valueOf(run.get("id"));
        }
        return null;
    }
    private static boolean eq(String a, String b) { return (a == null ? "" : a).equals(b == null ? "" : b); }

    /** One line for the plan page. */
    static String summary(Plan plan, int stops, int betweenRunsSeconds) {
        int n = plan.items.size();
        StringBuilder sb = new StringBuilder();
        sb.append(n).append(n == 1 ? " run" : " runs").append(", about ").append(estimateMinutes(n, stops, betweenRunsSeconds)).append(" minutes");
        if (plan.baselineRunId != null) sb.append("; the baseline is the stored run ").append(plan.baselineRunId);
        if (plan.dropped > 0) sb.append("; ").append(plan.dropped).append(plan.dropped == 1 ? " value" : " values").append(" equal to the baseline left out");
        return sb.toString();
    }
    static String describe(Item it) { return it.label; }
    static String percent(double v) { return String.format(Locale.ROOT, "%+.1f%%", v); }
}
