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

    /** Cap on grid combinations (refuse a combinatorial explosion; the caller confirms). */
    static final int GRID_MAX = 256;

    /** Grid search (Stage B): full cartesian product over the user-selected settings (and their user-selected values), each combination one run
     *  that is the baseline (+edits) with exactly those keys changed. Ordered by catalog order then value order; no reordering. A baseline run is
     *  included first when includeBaseline. NOT dropping a value equal to the baseline (the grid is exactly what was ticked); {@link BenchStats#pickBest}
     *  still only ranks status=ok results. Throws IllegalArgumentException if the product exceeds GRID_MAX. selections: setting key -> ticked values. */
    static Plan gridPlan(List<Option> catalog, Map<String, String> base, Map<String, String> edits, Map<String, List<String>> selections,
                         boolean includeBaseline, String existingBaselineId) {
        Plan plan = new Plan();
        if (includeBaseline) {
            Item b = new Item(); b.label = "baseline"; b.baseline = true; b.changes.putAll(edits); plan.items.add(b);
        } else plan.baselineRunId = existingBaselineId;

        List<Option> chosen = new ArrayList<>();
        List<List<String>> sets = new ArrayList<>();
        for (Option o : catalog) {
            List<String> want = selections.get(o.key);
            if (want == null || want.isEmpty()) continue;
            List<String> vals = new ArrayList<>();
            for (String v : o.values) for (String c : want) if (same(c, v)) { vals.add(v); break; } // only offered values, in offered order
            for (String c : want) { // a chosen value not in the offered list still counts
                boolean known = false; for (String v : o.values) if (same(c, v)) known = true;
                if (!known) vals.add(c);
            }
            if (vals.isEmpty()) continue;
            // dedupe preserving order
            List<String> dedup = new ArrayList<>();
            for (String v : vals) { boolean s = false; for (String d : dedup) if (same(d, v)) s = true; if (!s) dedup.add(v); }
            chosen.add(o); sets.add(dedup);
        }

        if (chosen.isEmpty()) return plan; // nothing ticked: no spurious empty-product run on top of the baseline
        long combos = 1;
        for (List<String> s : sets) { combos *= Math.max(1, s.size()); if (combos > GRID_MAX || combos <= 0) throw new IllegalArgumentException("grid has more than " + GRID_MAX + " combinations"); }

        List<Map.Entry<Option, String>> acc = new ArrayList<>();
        buildGrid(plan, edits, chosen, sets, 0, acc);
        return plan;
    }
    private static void buildGrid(Plan plan, Map<String, String> edits, List<Option> chosen, List<List<String>> sets, int idx, List<Map.Entry<Option, String>> acc) {
        if (idx == chosen.size()) {
            Item it = new Item();
            it.changes.putAll(edits);
            it.baseline = false;
            StringBuilder label = new StringBuilder();
            for (Map.Entry<Option, String> e : acc) {
                it.changes.put(e.getKey().key, e.getValue());
                if (label.length() > 0) label.append(" + ");
                label.append(e.getKey().title).append(" = ").append(e.getKey().nameOf(e.getValue()));
            }
            if (acc.size() == 1) { it.key = acc.get(0).getKey().key; it.value = acc.get(0).getValue(); }
            it.label = acc.isEmpty() ? "baseline" : label.toString();
            plan.items.add(it);
            return;
        }
        Option o = chosen.get(idx);
        for (String v : sets.get(idx)) {
            acc.add(new java.util.AbstractMap.SimpleEntry<>(o, v));
            buildGrid(plan, edits, chosen, sets, idx + 1, acc);
            acc.remove(acc.size() - 1);
        }
    }

    /** Greedy sequential (Stage C): one step. `base` = current best-so-far (+player baseline); `edits` = swept keys chosen so far; `o` = the
     *  setting now; `values` = values to try. OFAT for `o` on top of `base`, no baseline run, drop value==base. The caller runs these, then
     *  picks the best (BenchStats.pickBest/carryForward) and calls again for the next setting. */
    static List<Item> greedyGroup(List<Option> catalog, Map<String, String> base, Map<String, String> edits, Option o, List<String> values, String existingBaselineId) {
        Map<String, List<String>> variations = new LinkedHashMap<>();
        variations.put(o.key, values == null ? new ArrayList<String>() : values);
        Map<String, String> eff = edits == null ? new LinkedHashMap<String, String>() : new LinkedHashMap<>(edits);
        return plan(catalog, base, eff, variations, false, existingBaselineId).items;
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
