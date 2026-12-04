package com.ducvd89.bloodborne;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** The state of a benchmark sweep, kept in files/bbport/bench-sweep.json while it runs so that one cut short (the game or the app crashed, the
 *  phone restarted) can be resumed: the planned runs, which are done (with their result ids), which one is in progress, and how often each run
 *  crashed. A run counts as crashed when the app starts with it still marked in progress (or the game stops by itself during it). A run that
 *  crashed twice is skipped by default. Written atomically (SafeWrite) after every change. No Android classes (tested on a desktop JDK). */
final class BenchResume {
    private BenchResume() {}
    static final String FILE = "bench-sweep.json";
    /** A run that crashed this many times is skipped on resume unless the player asks to retry it. */
    static final int CRASH_LIMIT = 2;

    static final class Item {
        String label, key, value, runId, crashRunId;
        boolean baseline, skip, done;
        int crashes;
        final Map<String, String> changes = new LinkedHashMap<>();
        boolean pending() { return !done && !skip; }
    }
    static final class State {
        String sweepId, baselineRunId;
        double cooldownC;
        long created;
        int laps = BenchStore.LAPS;
        int current = -1;
        boolean inProgress;
        final List<Item> items = new ArrayList<>();
        int doneCount() { int n = 0; for (Item i : items) if (i.done) ++n; return n; }
        int pendingCount() { int n = 0; for (Item i : items) if (i.pending()) ++n; return n; }
        /** The first run that crashed and has not finished (null: none). */
        Item crashed() { for (Item i : items) if (i.crashes > 0 && !i.done) return i; return null; }
        int indexOf(Item it) { return items.indexOf(it); }
    }

    static File file(File base) { return new File(base, FILE); }

    static State create(String sweepId, String baselineRunId, double cooldownC, int laps, List<BenchSweep.Item> plan) {
        State s = new State();
        s.sweepId = sweepId; s.baselineRunId = baselineRunId; s.cooldownC = cooldownC; s.laps = laps; s.created = System.currentTimeMillis();
        for (BenchSweep.Item p : plan) {
            Item i = new Item();
            i.label = p.label; i.key = p.key; i.value = p.value; i.baseline = p.baseline;
            i.changes.putAll(p.changes);
            s.items.add(i);
        }
        return s;
    }
    static List<BenchSweep.Item> toPlan(State s) {
        List<BenchSweep.Item> out = new ArrayList<>();
        for (Item i : s.items) {
            BenchSweep.Item p = new BenchSweep.Item();
            p.label = i.label; p.key = i.key; p.value = i.value; p.baseline = i.baseline;
            p.changes.putAll(i.changes);
            out.add(p);
        }
        return out;
    }

    // ---- file ----
    static void save(File base, State s) throws IOException {
        Map<String, Object> m = new LinkedHashMap<>();
        m.put("sweep_id", s.sweepId); m.put("baseline_run_id", s.baselineRunId); m.put("cooldown_c", s.cooldownC);
        m.put("created_ms", s.created); m.put("laps", (long) s.laps); m.put("current", (long) s.current); m.put("in_progress", s.inProgress);
        List<Object> items = new ArrayList<>();
        for (Item i : s.items) {
            Map<String, Object> o = new LinkedHashMap<>();
            o.put("label", i.label); o.put("key", i.key); o.put("value", i.value); o.put("baseline", i.baseline);
            o.put("changes", new LinkedHashMap<String, Object>(i.changes));
            o.put("done", i.done); o.put("skip", i.skip); o.put("run_id", i.runId); o.put("crashes", (long) i.crashes); o.put("crash_run_id", i.crashRunId);
            items.add(o);
        }
        m.put("items", items);
        SafeWrite.write(file(base), BenchStore.Json.write(m));
    }
    static void clear(File base) { file(base).delete(); }
    @SuppressWarnings("unchecked")
    static State load(File base) {
        try {
            String text = SafeWrite.readText(file(base));
            Object o = text == null ? null : MiniJson.parse(text);
            if (!(o instanceof Map)) return null;
            Map<String, Object> m = (Map<String, Object>) o;
            State s = new State();
            s.sweepId = BenchStore.str(m, "sweep_id"); s.baselineRunId = BenchStore.str(m, "baseline_run_id");
            Double c = BenchStore.dbl(m, "cooldown_c"); s.cooldownC = c == null ? 0 : c;
            s.created = BenchStore.lng(m, "created_ms"); s.laps = (int) Math.max(1, BenchStore.lng(m, "laps")); s.current = (int) BenchStore.lng(m, "current");
            s.inProgress = Boolean.TRUE.equals(m.get("in_progress"));
            Object list = m.get("items");
            if (s.sweepId == null || !(list instanceof List)) return null;
            for (Object x : (List<?>) list) {
                if (!(x instanceof Map)) continue;
                Map<String, Object> it = (Map<String, Object>) x;
                Item i = new Item();
                i.label = BenchStore.str(it, "label"); i.key = BenchStore.str(it, "key"); i.value = BenchStore.str(it, "value"); i.runId = BenchStore.str(it, "run_id");
                i.crashRunId = BenchStore.str(it, "crash_run_id");
                i.baseline = Boolean.TRUE.equals(it.get("baseline")); i.done = Boolean.TRUE.equals(it.get("done")); i.skip = Boolean.TRUE.equals(it.get("skip"));
                i.crashes = (int) BenchStore.lng(it, "crashes");
                for (Map.Entry<String, Object> e : BenchStore.map(it, "changes").entrySet()) i.changes.put(e.getKey(), String.valueOf(e.getValue()));
                s.items.add(i);
            }
            return s.items.isEmpty() ? null : s;
        } catch (Exception e) { return null; }
    }

    // ---- progress ----
    static void start(File base, State s, int index) throws IOException { s.current = index; s.inProgress = true; save(base, s); }
    static void done(File base, State s, int index, String runId) throws IOException {
        Item i = s.items.get(index);
        i.done = true; i.runId = runId; i.skip = false;
        if (i.baseline) s.baselineRunId = runId;
        s.inProgress = false;
        save(base, s);
    }
    /** The run under way ended without a result and without a crash (cancelled, timeout): it stays pending. */
    static void interrupted(File base, State s) throws IOException { s.inProgress = false; save(base, s); }
    /** The run crashed: its count goes up, and from CRASH_LIMIT on it is skipped by default. Writes the "crashed" record (the same id again after another
     *  crash) so that Results and the export show it. Returns the count. */
    static int crashed(File base, State s, int index, String app) throws IOException {
        Item i = s.items.get(index);
        ++i.crashes;
        i.skip = i.crashes >= CRASH_LIMIT;
        s.inProgress = false;
        if (i.crashRunId == null) i.crashRunId = BenchStore.newId(new java.util.Date());
        save(base, s); // persist sweep progress first, so a crash-record write cannot lose it
        BenchStore.saveRun(base, crashRecord(s, i, index, app));
        return i.crashes;
    }
    static String note(Item i) {
        return i.crashes >= CRASH_LIMIT ? "crashing (crashed " + i.crashes + "x)" : "crashed " + i.crashes + "x";
    }
    static Map<String, Object> crashRecord(State s, Item i, int index, String app) {
        Map<String, Object> r = new LinkedHashMap<>();
        r.put("format", 2L);
        r.put("id", i.crashRunId);
        r.put("time_ms", System.currentTimeMillis());
        r.put("app_version", app);
        r.put("sweep_id", s.sweepId);
        r.put("sweep_role", i.baseline ? "baseline" : "variation");
        r.put("sweep_label", i.label); r.put("sweep_key", i.key); r.put("sweep_value", i.value);
        r.put("sweep_baseline_id", i.baseline ? i.crashRunId : s.baselineRunId);
        r.put("sweep_index", (long) (index + 1)); r.put("sweep_total", (long) s.items.size());
        r.put("settings", new LinkedHashMap<String, Object>(i.changes));
        r.put("status", "crashed");
        r.put("crashes", (long) i.crashes);
        r.put("note", note(i));
        r.put("windows", new ArrayList<Object>());
        return r;
    }

    /** Replace a pending item's changes (greedy sequential sweeps adjust not-yet-run items as bests are chosen); atomic. */
    static void setChanges(File base, State s, int index, Map<String, String> changes) throws IOException {
        if (index < 0 || index >= s.items.size()) throw new IndexOutOfBoundsException("item " + index);
        Item i = s.items.get(index);
        if (!i.pending()) return; // only a pending (not done, not skipped) run can have its changes adjusted
        i.changes.clear();
        if (changes != null) i.changes.putAll(changes);
        save(base, s);
    }
    /** At the app's start, after the save and settings were put back: a run still marked in progress crashed. Returns the state (null: no sweep to resume
     *  or nothing left to run). */
    static State recover(File base, String app) {
        State s = load(base);
        if (s == null) return null;
        try {
            if (s.inProgress && s.current >= 0 && s.current < s.items.size()) crashed(base, s, s.current, app);
            else if (s.inProgress) { s.inProgress = false; save(base, s); }
        } catch (IOException e) { /* the state stays as it was */ }
        if (s.pendingCount() == 0) { clear(base); return null; }
        return s;
    }
}
