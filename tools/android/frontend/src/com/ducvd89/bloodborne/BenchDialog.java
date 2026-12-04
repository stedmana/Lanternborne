package com.ducvd89.bloodborne;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Typeface;
import android.view.View;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/** Menu -> Benchmark: runs the benchmark once or as a sweep (several runs, each with one setting changed), shows how a run is going, and opens the
 *  results (BenchAnalysis). Programmatic views, as the other dialogs. */
final class BenchDialog {
    interface Host {
        File base();
        /** Where a benchmark pack may be: inside the game folder, or in Download. */
        List<File> packFolders();
        /** Download, or null without storage access. */
        File downloads();
        BenchRunner.Battery battery();
        boolean gameRunning();
        Map<String, String> facts();
        List<DriverManager.Driver> drivers();
        void toast(String message);
        void closed();
    }

    private final Activity activity;
    private final Host host;
    private final BenchRunner runner;
    private final BenchAnalysis analysis;
    private AlertDialog main;
    // the sweep page's state (kept while the page is closed and opened again)
    private final Map<String, String> sweepEdits = new LinkedHashMap<>();
    private final Map<String, List<String>> sweepVariations = new LinkedHashMap<>();
    private boolean skipBaseline, skipTouched, cooldownOn;
    private double cooldownC = 35;

    BenchDialog(Activity activity, Host host, BenchRunner runner, BenchAnalysis analysis) {
        this.activity = activity; this.host = host; this.runner = runner; this.analysis = analysis;
    }

    private int dp(float n) { return Math.round(n * activity.getResources().getDisplayMetrics().density); }
    private TextView note(LinearLayout box, String text) {
        TextView t = new TextView(activity); t.setTextSize(13); t.setAlpha(0.8f); t.setText(text); t.setPadding(0, 0, 0, dp(6)); box.addView(t); return t;
    }
    private TextView heading(LinearLayout box, String title) {
        TextView t = new TextView(activity); t.setText(title); t.setTextSize(15); t.setTypeface(Typeface.DEFAULT, Typeface.BOLD);
        t.setPadding(0, dp(12), 0, dp(2)); box.addView(t); return t;
    }
    private Button button(LinearLayout box, String label, View.OnClickListener click) {
        Button b = new Button(activity); b.setText(label); b.setAllCaps(false); b.setOnClickListener(click);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2); lp.topMargin = dp(8);
        box.addView(b, lp); return b;
    }
    private LinearLayout column() {
        LinearLayout box = new LinearLayout(activity); box.setOrientation(LinearLayout.VERTICAL); box.setPadding(dp(24), dp(4), dp(24), dp(8)); return box;
    }
    private AlertDialog.Builder dialog(String title, LinearLayout box) {
        ScrollView scroll = new ScrollView(activity); scroll.addView(box);
        return new AlertDialog.Builder(activity).setTitle(title).setView(scroll);
    }
    private static int stopsOf(BenchStore.Pack pack) {
        if (pack == null || pack.route == null) return BenchStore.countStops(BenchStore.BUNDLED_ROUTE);
        try { return Math.max(1, BenchStore.countStops(new String(Files.readAllBytes(pack.route.toPath()), StandardCharsets.UTF_8))); }
        catch (Exception e) { return 6; }
    }

    /** One line for the menu row. */
    String summary() {
        if (runner.running()) return runner.progress().isEmpty() ? "Running..." : runner.progress();
        BenchResume.State s = resumable();
        if (s != null) return "Sweep interrupted: " + s.doneCount() + " of " + s.items.size() + " done - tap to resume";
        int n = BenchStore.loadRuns(host.base()).size();
        return n == 0 ? "Measure the frame rate at fixed places" : n + (n == 1 ? " run saved" : " runs saved");
    }

    // ---- an interrupted sweep ----
    /** The saved sweep that can be continued (it has runs left), or null. */
    private BenchResume.State resumable() {
        if (runner.running()) return null;
        BenchResume.State s = BenchResume.load(host.base());
        return s != null && s.pendingCount() > 0 ? s : null;
    }
    /** At the app's start (after the save and settings were put back): offers to continue a sweep that was cut short. */
    void offerResume() { BenchResume.State s = resumable(); if (s != null) resumeDialog(s); }
    private void resumeDialog(final BenchResume.State s) {
        BenchResume.Item c = s.crashed();
        int n = c == null ? 0 : s.indexOf(c) + 1;
        StringBuilder msg = new StringBuilder("Sweep interrupted: " + s.doneCount() + " of " + s.items.size() + " done. " + s.pendingCount() + " left.");
        AlertDialog.Builder b = new AlertDialog.Builder(activity).setTitle("Resume the sweep?").setOnDismissListener(d -> host.closed());
        b.setNegativeButton("Discard", (d, w) -> new AlertDialog.Builder(activity).setMessage("Discard the sweep? The " + s.doneCount() + " finished runs stay in Results; the rest is forgotten.")
            .setNegativeButton("Back", (d2, w2) -> resumeDialog(s)).setPositiveButton("Discard", (d2, w2) -> BenchResume.clear(host.base())).show());
        if (c != null && c.crashes >= BenchResume.CRASH_LIMIT) {
            msg.append("\n\nRun ").append(n).append(" (").append(c.label).append(") crashed ").append(c.crashes).append(" times and will be skipped.");
            b.setPositiveButton("Resume (skip it)", (d, w) -> resume(s, c, true)).setNeutralButton("Retry anyway", (d, w) -> resume(s, c, false));
        } else if (c != null) {
            msg.append("\n\nRun ").append(n).append(" (").append(c.label).append(") crashed. Retry it or skip it?");
            b.setPositiveButton("Retry it", (d, w) -> resume(s, c, false)).setNeutralButton("Skip it", (d, w) -> resume(s, c, true));
        } else {
            b.setPositiveButton("Resume", (d, w) -> resume(s, null, false));
        }
        b.setMessage(msg.toString()).show();
    }
    private void resume(BenchResume.State s, BenchResume.Item crashed, boolean skipIt) {
        BenchStore.Pack pack = BenchStore.findPack(host.packFolders());
        if (pack == null || pack.problem != null) { host.toast("The benchmark pack is not usable: " + (pack == null ? "not found" : pack.problem)); return; }
        try {
            if (crashed != null) { crashed.skip = skipIt; BenchResume.save(host.base(), s); }
        } catch (java.io.IOException e) { host.toast("Could not save the sweep state: " + e.getMessage()); return; }
        BenchRunner.SweepInfo info = new BenchRunner.SweepInfo();
        info.sweepId = s.sweepId; info.baselineRunId = s.baselineRunId; info.cooldownC = s.cooldownC;
        runner.start(pack, s.laps, BenchResume.toPlan(s), info, s);
    }

    // ---- the front page ----
    void show() {
        if (main != null) main.dismiss();
        LinearLayout box = column();
        if (runner.running()) {
            heading(box, "A run is under way");
            note(box, runner.progress().isEmpty() ? "Working..." : runner.progress());
            note(box, "Your save and settings are put back when it ends or is cancelled.");
            button(box, "Stop after this run", v -> { runner.stopAfterThisRun(); host.toast("The sweep stops after the run that is under way; your save is put back then."); main.dismiss(); });
            button(box, "Cancel now", v -> { runner.cancel(); host.toast("Cancelling: your save is put back..."); main.dismiss(); });
        } else {
            final BenchStore.Pack pack = BenchStore.findPack(host.packFolders());
            final BenchResume.State interrupted = resumable();
            if (interrupted != null) {
                heading(box, "Sweep interrupted");
                note(box, interrupted.doneCount() + " of " + interrupted.items.size() + " runs are done.");
                button(box, "Resume sweep", v -> { main.dismiss(); resumeDialog(interrupted); });
            }
            note(box, "Plays the same six places of the map twice, 30 seconds each, with the camera turning slowly, and records the frame rate, "
                + "the lowest 1 %, the frame-time spread and the GPU. Run it again after changing a setting or the GPU driver, or let a sweep change the "
                + "settings for you, one at a time, and compare.");
            note(box, "One run takes about " + BenchStore.estimateMinutes(stopsOf(pack)) + " minutes. Keep the phone plugged in: a hot or low battery changes the numbers.");
            heading(box, "Benchmark pack");
            if (pack == null) note(box, "Not found. " + BenchStore.PACK_HELP);
            else if (pack.problem != null) note(box, "Found but not usable: " + pack.problem + "\n\n" + BenchStore.PACK_HELP);
            else note(box, pack.describe());
            boolean ready = pack != null && pack.problem == null;
            button(box, "Run benchmark (one run)", v -> { main.dismiss(); confirmSingle(pack); }).setEnabled(ready);
            button(box, "Sweep: several runs with other settings", v -> { main.dismiss(); sweepPage(pack); }).setEnabled(ready);
            int n = BenchStore.loadRuns(host.base()).size();
            button(box, "Results and analysis (" + n + ")", v -> { main.dismiss(); analysis.show(null); });
            heading(box, "The pack");
            note(box, BenchStore.PACK_HELP);
        }
        main = dialog("Benchmark", box).setNegativeButton("Close", null).setOnDismissListener(d -> host.closed()).show();
    }

    private String batteryText() {
        BenchRunner.Battery b = host.battery();
        StringBuilder text = new StringBuilder();
        if (b.percent >= 0) {
            text.append("Battery ").append(b.percent).append(" %, ").append(b.charging ? "charging." : "NOT charging: plug the phone in.");
            if (!Double.isNaN(b.tempC) && b.tempC >= 40) text.append(" The battery is warm (").append(String.format(Locale.ROOT, "%.0f", b.tempC)).append(" C): let the phone cool first for a fair number.");
        }
        return text.toString();
    }
    private static final String SAFETY = "Your own save and settings are backed up first and put back when it ends, also if the app crashes (they are restored at its next start). "
        + "Infinite health is on during the run.";

    private void confirmSingle(final BenchStore.Pack pack) {
        String text = "The game is stopped (unsaved progress is lost) and started with the benchmark save. It takes about " + BenchStore.estimateMinutes(stopsOf(pack))
            + " minutes; do not touch the controller.\n\n" + SAFETY + "\n\n" + batteryText();
        new AlertDialog.Builder(activity).setTitle("Run the benchmark?").setMessage(text)
            .setNegativeButton("Cancel", (d, w) -> show())
            .setPositiveButton("Start", (d, w) -> {
                BenchSweep.Item item = new BenchSweep.Item();
                item.label = "single run";
                item.baseline = true;
                List<BenchSweep.Item> items = new ArrayList<>();
                items.add(item);
                runner.start(pack, BenchStore.LAPS, items, null);
            }).setOnDismissListener(d -> host.closed()).show();
    }

    // ---- the sweep page ----
    private List<BenchSweep.Option> catalog;
    private void sweepPage(final BenchStore.Pack pack) {
        catalog = BenchCatalog.build(host.drivers());
        final Map<String, String> current = BenchStore.readIni(new File(host.base(), "bbport.ini"));
        final int stops = stopsOf(pack);
        final Map<String, String> facts = host.facts();
        final List<Map<String, Object>> stored = BenchStore.loadRuns(host.base());
        LinearLayout box = column();
        note(box, "One factor at a time: the baseline is your current settings (change them here if you like), and each variation is the baseline with exactly "
            + "ONE setting changed. For any setting tick the values to try. Each run restarts the game; your own settings and save come back at the end.");
        final TextView planText = new TextView(activity); planText.setTextSize(14); planText.setTypeface(Typeface.DEFAULT, Typeface.BOLD);
        planText.setPadding(0, dp(6), 0, dp(6)); box.addView(planText);
        final CheckBox skip = new CheckBox(activity); skip.setText("Skip the baseline run"); skip.setTextSize(14); box.addView(skip);
        final TextView skipNote = note(box, "");
        final CheckBox cool = new CheckBox(activity); cool.setText("Wait between runs until the battery is below 35 C (at most 20 minutes)"); cool.setTextSize(14);
        cool.setChecked(cooldownOn); box.addView(cool);
        note(box, "The battery temperature is recorded for every run either way.");

        heading(box, "Baseline");
        final TextView baselineText = note(box, "");
        button(box, "Baseline = my current settings", v -> { sweepEdits.clear(); refreshAll(); });
        button(box, "Baseline = the settings of a stored run...", v -> {
            if (stored.isEmpty()) { host.toast("No stored run yet"); return; }
            String[] names = new String[stored.size()];
            for (int i = 0; i < names.length; ++i) names[i] = BenchStats.label(stored.get(i)) + "  " + BenchStore.date(stored.get(i)) + "  " + BenchStore.f1(BenchStore.avgFps(stored.get(i))) + " FPS";
            new AlertDialog.Builder(activity).setTitle("Baseline from a stored run").setItems(names, (d, which) -> {
                Map<String, String> s = BenchStore.settings(stored.get(which));
                sweepEdits.clear();
                for (BenchSweep.Option o : catalog) {
                    String want = BenchSweep.effective(s, o);
                    if (!BenchSweep.same(want, BenchSweep.effective(current, o))) sweepEdits.put(o.key, want);
                }
                refreshAll();
            }).show();
        });
        final List<Runnable> updaters = new ArrayList<>();
        String group = null;
        for (final BenchSweep.Option o : catalog) {
            if (!o.group.equals(group)) { group = o.group; heading(box, group); }
            TextView title = new TextView(activity); title.setText(o.title); title.setTextSize(14); title.setPadding(0, dp(8), 0, 0); box.addView(title);
            LinearLayout line = new LinearLayout(activity); line.setOrientation(LinearLayout.HORIZONTAL);
            final Button baseBtn = new Button(activity), tryBtn = new Button(activity);
            baseBtn.setAllCaps(false); tryBtn.setAllCaps(false); baseBtn.setTextSize(12); tryBtn.setTextSize(12);
            line.addView(baseBtn, new LinearLayout.LayoutParams(0, -2, 1));
            line.addView(tryBtn, new LinearLayout.LayoutParams(0, -2, 1));
            box.addView(line);
            baseBtn.setOnClickListener(v -> {
                int checked = Math.max(0, o.values.indexOf(matching(o, BenchSweep.effective(withEdits(current), o))));
                new AlertDialog.Builder(activity).setTitle(o.title + ": baseline").setSingleChoiceItems(o.names.toArray(new String[0]), checked, (d, which) -> {
                    String value = o.values.get(which);
                    if (BenchSweep.same(value, BenchSweep.effective(current, o))) sweepEdits.remove(o.key); else sweepEdits.put(o.key, value);
                    d.dismiss();
                    refreshAll();
                }).show();
            });
            tryBtn.setOnClickListener(v -> {
                final List<String> chosen = sweepVariations.containsKey(o.key) ? new ArrayList<>(sweepVariations.get(o.key)) : new ArrayList<String>();
                final boolean[] on = new boolean[o.values.size()];
                String[] names = new String[on.length];
                String baseValue = BenchSweep.effective(withEdits(current), o);
                for (int i = 0; i < on.length; ++i) {
                    for (String c : chosen) if (BenchSweep.same(c, o.values.get(i))) on[i] = true;
                    names[i] = o.names.get(i) + (BenchSweep.same(o.values.get(i), baseValue) ? "  (the baseline's value)" : "");
                }
                new AlertDialog.Builder(activity).setTitle(o.title + ": values to try").setMultiChoiceItems(names, on, (d, which, isChecked) -> on[which] = isChecked)
                    .setNegativeButton("Cancel", null).setPositiveButton("OK", (d, w) -> {
                        List<String> picked = new ArrayList<>();
                        for (int i = 0; i < on.length; ++i) if (on[i]) picked.add(o.values.get(i));
                        if (picked.isEmpty()) sweepVariations.remove(o.key); else sweepVariations.put(o.key, picked);
                        refreshAll();
                    }).show();
            });
            updaters.add(() -> {
                Map<String, String> base = withEdits(current);
                baseBtn.setText("Baseline: " + o.nameOf(matching(o, BenchSweep.effective(base, o))) + (sweepEdits.containsKey(o.key) ? " *" : ""));
                List<String> v = sweepVariations.get(o.key);
                StringBuilder sb = new StringBuilder();
                if (v != null) for (String x : v) { if (sb.length() > 0) sb.append(", "); sb.append(o.nameOf(x)); }
                tryBtn.setText(sb.length() == 0 ? "Try: nothing" : "Try: " + sb);
            });
        }
        final Runnable[] refresh = new Runnable[1];
        refresh[0] = () -> {
            for (Runnable u : updaters) u.run();
            Map<String, String> base = withEdits(current);
            baselineText.setText(sweepEdits.isEmpty() ? "Your current settings." : "Your current settings with " + sweepEdits.size() + " edit(s) (marked *): "
                + editsText());
            String existing = BenchSweep.identicalBaseline(stored, catalog, base, facts.get("app_version"), facts.get("native_code"));
            if (existing == null) {
                skip.setEnabled(false); skip.setChecked(false); skipBaseline = false;
                skipNote.setText("No stored run has this baseline (same settings, driver, app version and native code): it is run first.");
            } else {
                skip.setEnabled(true);
                if (!skipTouched) { skip.setChecked(true); skipBaseline = true; }
                skipNote.setText("Stored run " + existing + " has the same baseline" + (skip.isChecked() ? ": it is used, so the baseline is not run again (suggested)." : "."));
            }
            BenchSweep.Plan plan = BenchSweep.plan(catalog, base, sweepEdits, sweepVariations, !skip.isChecked() || existing == null, existing);
            planText.setText(plan.items.isEmpty() ? "Nothing to run yet: tick values to try." : BenchSweep.summary(plan, stops, cooldownOn ? 60 : 0));
        };
        refreshHook = refresh[0];
        skip.setOnCheckedChangeListener((b, c) -> { if (b.isPressed()) { skipTouched = true; skipBaseline = c; } refresh[0].run(); });
        cool.setOnCheckedChangeListener((b, c) -> { cooldownOn = c; refresh[0].run(); });
        refresh[0].run();

        final AlertDialog dlg = dialog("Sweep", box).setNegativeButton("Back", (d, w) -> show()).setPositiveButton("Start sweep", null)
            .setOnDismissListener(d -> host.closed()).create();
        // Stage B grid search: full cartesian product over the ticked values of the ticked settings (cap BenchSweep.GRID_MAX). OFAT "Start sweep" unchanged.
        button(box, "Grid search (combinations)", v -> {
            Map<String, String> base = withEdits(current);
            String existing = BenchSweep.identicalBaseline(stored, catalog, base, facts.get("app_version"), facts.get("native_code"));
            boolean withBaseline = !(skip.isChecked() && existing != null);
            BenchSweep.Plan plan;
            try { plan = BenchSweep.gridPlan(catalog, base, sweepEdits, sweepVariations, withBaseline, existing); }
            catch (IllegalArgumentException ex) { host.toast(ex.getMessage()); return; }
            if (plan.items.isEmpty()) { host.toast("Tick at least one value to try"); return; }
            dlg.dismiss();
            confirmSweep(pack, plan, stops);
        });
        dlg.setOnShowListener(x -> dlg.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            Map<String, String> base = withEdits(current);
            String existing = BenchSweep.identicalBaseline(stored, catalog, base, facts.get("app_version"), facts.get("native_code"));
            boolean withBaseline = !(skip.isChecked() && existing != null);
            BenchSweep.Plan plan = BenchSweep.plan(catalog, base, sweepEdits, sweepVariations, withBaseline, existing);
            if (plan.items.isEmpty()) { host.toast("Tick at least one value to try"); return; }
            dlg.dismiss();
            confirmSweep(pack, plan, stops);
        }));
        dlg.show();
    }
    private Runnable refreshHook;
    private void refreshAll() { if (refreshHook != null) refreshHook.run(); }
    private Map<String, String> withEdits(Map<String, String> current) {
        Map<String, String> m = new LinkedHashMap<>(current);
        m.putAll(sweepEdits);
        return m;
    }
    /** The offered value that equals v (numbers as numbers), else v. */
    private static String matching(BenchSweep.Option o, String v) {
        for (String x : o.values) if (BenchSweep.same(x, v)) return x;
        return v;
    }
    private String editsText() {
        StringBuilder sb = new StringBuilder();
        for (Map.Entry<String, String> e : sweepEdits.entrySet()) {
            BenchSweep.Option o = BenchSweep.find(catalog, e.getKey());
            if (sb.length() > 0) sb.append("; ");
            sb.append(o == null ? e.getKey() : o.title).append(" = ").append(o == null ? e.getValue() : o.nameOf(e.getValue()));
        }
        return sb.toString();
    }

    private void confirmSweep(final BenchStore.Pack pack, final BenchSweep.Plan plan, int stops) {
        StringBuilder text = new StringBuilder();
        text.append(BenchSweep.summary(plan, stops, cooldownOn ? 60 : 0)).append(".\n\n");
        for (int i = 0; i < plan.items.size(); ++i) text.append(i + 1).append(". ").append(plan.items.get(i).label).append('\n');
        text.append("\nThe game is stopped (unsaved progress is lost) and restarted for every run; do not touch the controller. ").append(SAFETY)
            .append(" \"Stop after this run\" in Menu > Benchmark ends the sweep early.\n\n").append(batteryText());
        new AlertDialog.Builder(activity).setTitle("Start the sweep?").setMessage(text.toString())
            .setNegativeButton("Back", (d, w) -> sweepPage(pack))
            .setPositiveButton("Start", (d, w) -> {
                BenchRunner.SweepInfo info = new BenchRunner.SweepInfo();
                info.sweepId = "sweep-" + BenchStore.newId(new java.util.Date());
                info.baselineRunId = plan.baselineRunId;
                info.cooldownC = cooldownOn ? cooldownC : 0;
                runner.start(pack, BenchStore.LAPS, plan.items, info);
            }).setOnDismissListener(d -> host.closed()).show();
    }

    /** After a run (the app calls it when the runner is done). */
    void finished(BenchRunner.Result r) {
        StringBuilder text = new StringBuilder(r.message == null ? "" : r.message);
        // runs saved this session; on a finished (possibly resumed) sweep the message already says the total
        if (r.runIds.size() > 0 && !r.ok) text.append("\n\n").append(r.runIds.size()).append(" saved this session of ").append(r.planned).append(" total.");
        if (r.restoreProblem != null) text.append("\n\nYOUR SAVE: ").append(r.restoreProblem);
        else text.append("\n\nYour save and settings are back as they were.");
        AlertDialog.Builder b = new AlertDialog.Builder(activity).setTitle(r.ok ? "Benchmark done" : "Benchmark").setMessage(text.toString())
            .setNegativeButton("Close", null).setOnDismissListener(d -> host.closed());
        if (r.runId != null) b.setPositiveButton("Show results", (d, w) -> analysis.show(r.runIds.size() == 1 ? r.runId : null));
        b.show();
    }
}
