package com.ducvd89.bloodborne;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Dialog;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.style.ForegroundColorSpan;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/** The benchmark's results, full screen: a table with one row per run (what changed, the average FPS and 1 % low and their change against the
 *  baseline), the results grouped by the value of one setting with bars, filters (sweep, driver, app version), the breakdown of a run, the
 *  comparison of two runs, and the exports to Download. The numbers come from BenchStats. */
final class BenchAnalysis {
    interface Host {
        File base();
        /** Download, or null without storage access. */
        File downloads();
        List<BenchSweep.Option> catalog();
        void toast(String message);
        void closed();
        /** Apply a run's recorded bbport.ini settings to base/bbport.ini (BenchStore.applyIni; infinite health not applied). */
        void applyIni(Map<String, Object> run) throws Exception;
        /** Restart the game so applied settings take effect. */
        void restartGame();
    }
    private static final int TEXT = 0xffe8dfc9, DIM = 0xff8e9097, GOLD = 0xffd9822b, GREEN = 0xff5cb85c, RED = 0xffe5534b, BACK = 0xff121318, PANEL = 0xff1d1f26;

    private final Activity activity;
    private final Host host;
    private Dialog dialog;
    private LinearLayout body;
    private TextView filterInfo;
    private boolean bySetting;
    private boolean impact;
    private double w = BenchStats.DEFAULT_W; // effective-FPS weight
    private final BenchStats.Filter filter = new BenchStats.Filter();
    private String settingKey;
    private List<Map<String, Object>> all = new ArrayList<>();
    private final List<CheckBox> checks = new ArrayList<>();

    BenchAnalysis(Activity activity, Host host) { this.activity = activity; this.host = host; }

    private int dp(float n) { return Math.round(n * activity.getResources().getDisplayMetrics().density); }
    private TextView text(String s, int size, int color) {
        TextView t = new TextView(activity); t.setText(s); t.setTextSize(size); t.setTextColor(color); return t;
    }
    private Button button(String label, View.OnClickListener click) {
        Button b = new Button(activity); b.setText(label); b.setAllCaps(false); b.setOnClickListener(click); b.setTextSize(13);
        b.setPadding(dp(8), 0, dp(8), 0); return b;
    }
    private static String pctText(Double v) { return v == null ? "" : String.format(Locale.ROOT, "%+.1f%%", v); }
    private static int pctColor(Double v) { return v == null ? DIM : v > 0.05 ? GREEN : v < -0.05 ? RED : DIM; }

    /** Opens the view; a run id shows that run's breakdown first. */
    void show(String openRun) {
        if (dialog != null && dialog.isShowing()) dialog.dismiss();
        dialog = new Dialog(activity, android.R.style.Theme_Material_NoActionBar);
        dialog.getWindow().setBackgroundDrawable(new ColorDrawable(BACK));
        LinearLayout root = new LinearLayout(activity); root.setOrientation(LinearLayout.VERTICAL); root.setBackgroundColor(BACK);
        root.setPadding(dp(14), dp(10), dp(14), dp(8));

        LinearLayout top = new LinearLayout(activity); top.setOrientation(LinearLayout.HORIZONTAL); top.setGravity(Gravity.CENTER_VERTICAL);
        TextView title = text("Benchmark results", 18, GOLD); title.setTypeface(Typeface.DEFAULT_BOLD);
        top.addView(title, new LinearLayout.LayoutParams(0, -2, 1));
        top.addView(button("Close", v -> dialog.dismiss()));
        root.addView(top);

        LinearLayout tabs = new LinearLayout(activity); tabs.setOrientation(LinearLayout.HORIZONTAL);
        tabs.addView(button("By run", v -> { bySetting = false; impact = false; render(); }), new LinearLayout.LayoutParams(0, -2, 1));
        tabs.addView(button("By setting", v -> { bySetting = true; impact = false; render(); }), new LinearLayout.LayoutParams(0, -2, 1));
        tabs.addView(button("Impact", v -> { impact = true; render(); }), new LinearLayout.LayoutParams(0, -2, 1));
        root.addView(tabs);

        LinearLayout filters = new LinearLayout(activity); filters.setOrientation(LinearLayout.HORIZONTAL);
        filters.addView(button("Sweep", v -> pick("Sweep", "sweep")), new LinearLayout.LayoutParams(0, -2, 1));
        filters.addView(button("Driver", v -> pick("GPU driver", "driver")), new LinearLayout.LayoutParams(0, -2, 1));
        filters.addView(button("App version", v -> pick("App version", "app")), new LinearLayout.LayoutParams(0, -2, 1));
        root.addView(filters);
        filterInfo = text("", 12, DIM);
        // effective-FPS weight w: 0 = raw speed, 1 = frame stability, 0.5 = even (BenchStats.DEFAULT_W)
        android.widget.SeekBar weight = new android.widget.SeekBar(activity);
        weight.setMax(100); weight.setProgress((int) Math.round(w * 100));
        weight.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(android.widget.SeekBar b, int progress, boolean fromUser) { w = progress / 100.0; render(); }
            @Override public void onStartTrackingTouch(android.widget.SeekBar b) {}
            @Override public void onStopTrackingTouch(android.widget.SeekBar b) {}
        });
        LinearLayout weightRow = new LinearLayout(activity); weightRow.setOrientation(LinearLayout.HORIZONTAL);
        weightRow.addView(text("w: speed", 11, DIM), new LinearLayout.LayoutParams(-2, -2));
        weightRow.addView(weight, new LinearLayout.LayoutParams(0, -2, 1));
        weightRow.addView(text("stability w=" + String.format(Locale.ROOT, "%.2f", w), 11, DIM), new LinearLayout.LayoutParams(-2, -2));
        root.addView(weightRow);
        root.addView(filterInfo);

        ScrollView scroll = new ScrollView(activity);
        body = new LinearLayout(activity); body.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(body);
        root.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));

        LinearLayout bottom = new LinearLayout(activity); bottom.setOrientation(LinearLayout.HORIZONTAL);
        bottom.addView(button("Compare 2", v -> compareTicked()), new LinearLayout.LayoutParams(0, -2, 1));
        bottom.addView(button("Delete", v -> deleteTicked()), new LinearLayout.LayoutParams(0, -2, 1));
        bottom.addView(button("Export sweep", v -> exportSweep()), new LinearLayout.LayoutParams(0, -2, 1));
        bottom.addView(button("Export all", v -> exportAll()), new LinearLayout.LayoutParams(0, -2, 1));
        root.addView(bottom);

        dialog.setContentView(root);
        dialog.setOnDismissListener(d -> host.closed());
        dialog.show();
        render();
        if (openRun != null) { Map<String, Object> r = BenchStats.byId(all, openRun); if (r != null) detail(r); }
    }

    private void pick(String title, String what) {
        final List<String> values = BenchStats.distinct(all, what);
        values.add(0, "(all)");
        String current = what.equals("sweep") ? filter.sweep : what.equals("driver") ? filter.driver : filter.app;
        int checked = current == null ? 0 : Math.max(0, values.indexOf(current));
        new AlertDialog.Builder(activity).setTitle(title).setSingleChoiceItems(values.toArray(new String[0]), checked, (d, which) -> {
            String v = which == 0 ? null : values.get(which);
            if (what.equals("sweep")) filter.sweep = v; else if (what.equals("driver")) filter.driver = v; else filter.app = v;
            d.dismiss();
            render();
        }).setNegativeButton("Cancel", null).show();
    }

    private void render() {
        all = BenchStore.loadRuns(host.base());
        body.removeAllViews();
        checks.clear();
        filterInfo.setText("Showing " + BenchStats.filter(all, filter).size() + " of " + all.size() + " runs"
            + (filter.sweep != null ? "  | sweep " + filter.sweep : "") + (filter.driver != null ? "  | " + filter.driver : "") + (filter.app != null ? "  | app " + filter.app : ""));
        if (all.isEmpty()) { body.addView(text("No runs yet. Run the benchmark or a sweep from Menu > Benchmark.", 14, TEXT)); return; }
        if (impact) renderImpacts(); else if (bySetting) renderBySetting(); else renderByRun();
    }

    // ---- by run ----
    private LinearLayout cells(int pad) {
        LinearLayout row = new LinearLayout(activity); row.setOrientation(LinearLayout.HORIZONTAL); row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(0, dp(pad), 0, dp(pad)); return row;
    }
    private void renderByRun() {
        LinearLayout head = cells(4);
        head.addView(new View(activity), new LinearLayout.LayoutParams(dp(40), 1));
        addCell(head, "Run", 4, DIM, Gravity.LEFT);
        addCell(head, "FPS", 1.3f, DIM, Gravity.RIGHT);
        addCell(head, "vs base", 1.5f, DIM, Gravity.RIGHT);
        addCell(head, "1 % low", 1.3f, DIM, Gravity.RIGHT);
        addCell(head, "vs base", 1.5f, DIM, Gravity.RIGHT);
        body.addView(head);
        List<BenchStats.Row> rows = BenchStats.byRun(all, filter);
        if (rows.isEmpty()) body.addView(text("No run matches the filters.", 14, TEXT));
        for (final BenchStats.Row r : rows) {
            LinearLayout line = cells(6);
            line.setBackgroundColor(r.baseline ? 0x22d9822b : 0);
            CheckBox check = new CheckBox(activity); check.setTag(r.run); checks.add(check);
            line.addView(check, new LinearLayout.LayoutParams(dp(40), -2));
            String status = "ok".equals(BenchStore.str(r.run, "status")) ? "" : "  [" + BenchStore.str(r.run, "status") + "]";
            TextView label = text(r.label + "\n" + BenchStore.date(r.run) + "  " + BenchStore.driverShort(r.run) + ("crashed".equals(BenchStore.str(r.run, "status")) ? "" : status), 12, r.baseline ? GOLD : TEXT);
            LinearLayout labelBox = new LinearLayout(activity); labelBox.setOrientation(LinearLayout.VERTICAL);
            labelBox.addView(label);
            if ("crashed".equals(BenchStore.str(r.run, "status"))) {
                TextView badge = text(" " + BenchStore.str(r.run, "note").toUpperCase(Locale.ROOT) + " ", 11, Color.WHITE); badge.setBackgroundColor(RED);
                labelBox.addView(badge);
            }
            labelBox.setClickable(true);
            labelBox.setOnClickListener(v -> detail(r.run));
            line.addView(labelBox, new LinearLayout.LayoutParams(0, -2, 4));
            addCell(line, BenchStore.f1(r.fps), 1.3f, TEXT, Gravity.RIGHT);
            addCell(line, pctText(r.dFps), 1.5f, pctColor(r.dFps), Gravity.RIGHT);
            addCell(line, BenchStore.f1(r.low1), 1.3f, TEXT, Gravity.RIGHT);
            addCell(line, pctText(r.dLow), 1.5f, pctColor(r.dLow), Gravity.RIGHT);
            body.addView(line);
        }
        body.addView(text("FPS and 1 % low: the mean over the stops of the measured laps (lap 1 is the warm-up when there are two or more). Tap a run for the full breakdown; tick runs to compare, delete or export.", 11, DIM));
    }
    private void addCell(LinearLayout row, String s, float weight, int color, int gravity) {
        TextView t = text(s, 13, color); t.setGravity(gravity);
        row.addView(t, new LinearLayout.LayoutParams(0, -2, weight));
    }

    // ---- by setting ----
    /** A pair of bars (frame rate, 1 % low), both scaled to the largest value on the page. */
    private final class Bars extends View {
        final Double fps, low, max;
        final int fpsColor;
        final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        Bars(Context c, Double fps, Double low, Double max, int fpsColor) { super(c); this.fps = fps; this.low = low; this.max = max; this.fpsColor = fpsColor; }
        @Override protected void onMeasure(int w, int h) { setMeasuredDimension(View.MeasureSpec.getSize(w), dp(34)); }
        @Override protected void onDraw(Canvas c) {
            float width = getWidth() - dp(70), unit = max == null || max <= 0 ? 0 : (float) (width / max);
            paint.setTextSize(dp(11));
            bar(c, 0, fps, unit, fpsColor, "FPS");
            bar(c, dp(17), low, unit, GOLD, "1 %");
        }
        private void bar(Canvas c, float y, Double v, float unit, int color, String name) {
            paint.setColor(PANEL); c.drawRect(0, y, getWidth() - dp(70), y + dp(14), paint);
            if (v != null) { paint.setColor(color); c.drawRect(0, y, (float) (v * unit), y + dp(14), paint); }
            paint.setColor(TEXT);
            c.drawText((v == null ? "-" : String.format(Locale.ROOT, "%.1f", v)) + " " + name, getWidth() - dp(66), y + dp(12), paint);
        }
    }
    private void renderBySetting() {
        List<BenchSweep.Option> catalog = host.catalog();
        if (settingKey == null) {
            // the setting most often swept in the stored runs, else the model detail
            Map<String, Integer> count = new LinkedHashMap<>();
            for (Map<String, Object> r : all) { String k = BenchStore.str(r, "sweep_key"); if (k != null) count.put(k, count.containsKey(k) ? count.get(k) + 1 : 1); }
            int best = 0;
            settingKey = "model_lod";
            for (Map.Entry<String, Integer> e : count.entrySet()) if (e.getValue() > best && BenchSweep.find(catalog, e.getKey()) != null) { best = e.getValue(); settingKey = e.getKey(); }
        }
        final BenchSweep.Option option = BenchSweep.find(catalog, settingKey);
        if (option == null) return;
        Button choose = button("Setting: " + option.title + "  (tap to change)", v -> {
            String[] names = new String[catalog.size()];
            for (int i = 0; i < names.length; ++i) names[i] = catalog.get(i).title;
            new AlertDialog.Builder(activity).setTitle("Group the results by").setItems(names, (d, which) -> { settingKey = catalog.get(which).key; render(); }).show();
        });
        body.addView(choose);
        List<Map<String, Object>> shown = BenchStats.filter(all, filter);
        Map<String, Object> ref = BenchStats.reference(shown);
        body.addView(text(ref == null ? "No results." : "Reference for \"comparable\": " + BenchStore.date(ref) + " (" + BenchStats.label(ref) + "). "
            + "A result is comparable when every other swept setting, the app and the native code equal the reference's.", 11, DIM));
        List<BenchStats.Group> groups = BenchStats.bySetting(all, filter, option, catalog, ref);
        Double max = null;
        for (BenchStats.Group g : groups) { if (g.fps != null && (max == null || g.fps > max)) max = g.fps; if (g.low1 != null && (max == null || g.low1 > max)) max = g.low1; }
        if (groups.isEmpty()) body.addView(text("No stored result has a frame rate.", 14, TEXT));
        Double firstFps = groups.isEmpty() ? null : groups.get(0).fps;
        for (BenchStats.Group g : groups) {
            TextView head = text(option.title + ": " + g.name, 14, TEXT); head.setTypeface(Typeface.DEFAULT_BOLD); head.setPadding(0, dp(10), 0, 0);
            body.addView(head);
            String info = g.n + (g.n == 1 ? " result" : " results") + ", " + g.comparable + " comparable";
            TextView sub = text(g.mixed ? info + " - MIXED: other settings differ (up to " + g.maxDiffs + "), the bars are for runs that also changed other things" : info
                + (g.comparable < g.n ? " (the bars use the comparable ones)" : ""), 11, g.mixed ? GOLD : DIM);
            body.addView(sub);
            body.addView(new Bars(activity, g.fps, g.low1, max, g.mixed ? GOLD : GREEN), new LinearLayout.LayoutParams(-1, dp(34)));
        }
        if (groups.size() > 1 && firstFps != null) body.addView(text("Values are in the order the settings dialog lists them.", 11, DIM));
    }

    // ---- impact report (Stage D): what each setting does to effective FPS ----
    private void renderImpacts() {
        List<BenchSweep.Option> catalog = host.catalog();
        List<Map<String, Object>> shown = BenchStats.filter(all, filter);
        body.addView(text("Impact on effective FPS = (avg_fps ^ (1-w)) * (1%_low ^ w), w=" + String.format(Locale.ROOT, "%.2f", w)
            + ". Per setting/value, status=ok runs; mean vs baseline/reference, % change; MIXED = other settings also differ.", 11, DIM));
        List<BenchStats.Effect> effects = BenchStats.impacts(shown, catalog, w);
        if (effects.isEmpty()) body.addView(text("No varying setting with stored results.", 14, TEXT));
        for (BenchStats.Effect ef : effects) {
            BenchSweep.Option o = BenchSweep.find(catalog, ef.key);
            String title = o == null ? ef.key : o.title;
            String valName = o == null ? ef.value : o.nameOf(ef.value);
            StringBuilder sb = new StringBuilder(title + ": " + valName);
            sb.append("\n").append(ef.n).append(" result").append(ef.n == 1 ? "" : "s").append(", ").append(ef.comparable).append(" comparable");
            sb.append("  effFPS ").append(BenchStore.f1(ef.mean));
            sb.append("  vs base ").append(pctText(ef.deltaPct));
            if (ef.mixed) sb.append("  MIXED");
            TextView t = text(sb.toString(), 12, ef.mixed ? GOLD : TEXT); t.setPadding(0, dp(6), 0, dp(6)); body.addView(t);
        }
    }

    // ---- one run, two runs ----
    private View monospace(List<String> lines) {
        SpannableStringBuilder sb = new SpannableStringBuilder();
        for (String line : lines) {
            int from = sb.length();
            sb.append(line).append('\n');
            if (line.startsWith("!")) sb.setSpan(new ForegroundColorSpan(GOLD), from, sb.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        }
        TextView t = new TextView(activity); t.setTypeface(Typeface.MONOSPACE); t.setTextSize(11); t.setText(sb); t.setTextIsSelectable(true);
        HorizontalScrollView h = new HorizontalScrollView(activity); h.addView(t);
        h.setPadding(dp(16), dp(4), dp(16), dp(4));
        ScrollView s = new ScrollView(activity); s.addView(h);
        return s;
    }
    private void detail(final Map<String, Object> run) {
        final AlertDialog dlg = new AlertDialog.Builder(activity).setTitle(BenchStats.label(run) + "  " + BenchStore.date(run)).setView(monospace(BenchStore.reportLines(run)))
            .setNeutralButton("Save report", null).setNegativeButton("Close", null).setPositiveButton("Apply settings", null).create();
        dlg.setOnShowListener(x -> {
            dlg.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener(v -> { saveRun(run); saveIni(run); }); // stays open after saving
            dlg.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> applyIni(run));
        });
        dlg.show();
    }
    private List<Map<String, Object>> ticked() {
        List<Map<String, Object>> out = new ArrayList<>();
        for (CheckBox c : checks) if (c.isChecked()) {
            @SuppressWarnings("unchecked") Map<String, Object> m = (Map<String, Object>) c.getTag();
            out.add(m);
        }
        return out;
    }
    private void compareTicked() {
        final List<Map<String, Object>> picked = ticked();
        if (picked.size() != 2) { host.toast("Tick exactly two runs (By run)"); return; }
        final Map<String, Object> a = picked.get(1), b = picked.get(0); // the list is newest first: A is the older
        final AlertDialog dlg = new AlertDialog.Builder(activity).setTitle("Compare (A = older, B = newer; a line starting with ! differs)")
            .setView(monospace(BenchStore.compareLines(a, b))).setNeutralButton("Save report", null).setNegativeButton("Close", null).create();
        dlg.setOnShowListener(x -> dlg.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener(v -> saveText("Lanternborne-bench-compare-" + a.get("id") + "-" + b.get("id") + ".txt", BenchStore.compareText(a, b))));
        dlg.show();
    }
    private void deleteTicked() {
        final List<Map<String, Object>> picked = ticked();
        if (picked.isEmpty()) { host.toast("Tick the runs to delete (By run)"); return; }
        new AlertDialog.Builder(activity).setMessage("Delete " + picked.size() + " stored run(s)? This cannot be undone. Export first if you may need them.")
            .setNegativeButton("Cancel", null).setPositiveButton("Delete", (d, w) -> {
                for (Map<String, Object> r : picked) BenchStore.deleteRun(host.base(), String.valueOf(r.get("id")));
                render();
            }).show();
    }

    // ---- files in Download ----
    private File downloads() {
        File d = host.downloads();
        if (d == null) host.toast("Allow storage access first (it is asked when the game starts).");
        return d;
    }
    private void saveText(String name, String text) {
        File dir = downloads();
        if (dir == null) return;
        try { Files.write(new File(dir, name).toPath(), text.getBytes(StandardCharsets.UTF_8)); host.toast("Saved " + name + " in Download"); }
        catch (Exception e) { host.toast("Could not save the report: " + e.getMessage()); }
    }
    private void saveRun(Map<String, Object> run) {
        File dir = downloads();
        if (dir == null) return;
        try {
            File json = new File(dir, "Lanternborne-bench-" + run.get("id") + ".json"), text = new File(dir, "Lanternborne-bench-" + run.get("id") + ".txt");
            Files.write(json.toPath(), BenchStore.Json.write(run).getBytes(StandardCharsets.UTF_8));
            Files.write(text.toPath(), BenchStore.reportText(run).getBytes(StandardCharsets.UTF_8));
            host.toast("Saved " + json.getName() + " and " + text.getName() + " in Download");
        } catch (Exception e) { host.toast("Could not save the report: " + e.getMessage()); }
    }
    /** Export just this run's effective settings as a bbport.ini-style file to Download. */
    private void saveIni(Map<String, Object> run) {
        File dir = downloads();
        if (dir == null) return;
        try {
            String name = "Lanternborne-bench-" + run.get("id") + ".bbport.ini";
            Files.write(new File(dir, name).toPath(), BenchStore.ini(run).getBytes(StandardCharsets.UTF_8));
            host.toast("Saved " + name + " in Download (review; not applied)");
        } catch (Exception e) { host.toast("Could not save settings: " + e.getMessage()); }
    }
    /** Apply this run's recorded settings to the game's bbport.ini (after confirmation); infinite health is NOT applied; game restarts. */
    private void applyIni(Map<String, Object> run) {
        new AlertDialog.Builder(activity).setTitle("Apply this run's settings to the game?")
            .setMessage("Copies this run's recorded bbport.ini settings onto your current ones (only keys in the run; nothing is removed). "
                + "The benchmark's infinite-health (cheat_health=1) is NOT applied. fps_limit / frame generation / GPU driver are included if recorded. "
                + "You can undo individual settings in Graphics settings. The game restarts.")
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Apply", (d, w) -> { try { host.applyIni(run); host.restartGame(); } catch (Exception e) { host.toast("Could not apply settings: " + e.getMessage()); } }).show();
    }
    private void export(List<Map<String, Object>> runs, String name, String scope) {
        File dir = downloads();
        if (dir == null) return;
        if (runs.isEmpty()) { host.toast("Nothing to export"); return; }
        try {
            File zip = BenchExport.write(dir, name, runs, all, scope);
            new AlertDialog.Builder(activity).setTitle("Exported").setMessage(runs.size() + " runs saved to\n" + zip.getPath()
                + "\n\nIt holds the JSON records, results.csv (one row per run, stop and lap, every setting a column), runs.csv (one row per run) and a README.txt that "
                + "describes the columns: hand the zip to someone (or Claude) for analysis.").setPositiveButton("OK", null).show();
        } catch (Exception e) { host.toast("Could not export: " + e.getMessage()); }
    }
    private String stamp() { return new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date()); }
    private void exportAll() { export(all, "Lanternborne-benchmark-export-" + stamp() + ".zip", "all stored results"); }
    private void exportSweep() {
        String sweep = filter.sweep;
        if (sweep == null) {
            for (Map<String, Object> r : ticked()) { String s = BenchStore.str(r, "sweep_id"); if (s != null) { sweep = s; break; } }
        }
        if (sweep == null) { host.toast("Choose a sweep in the filter (or tick a run of it) first"); return; }
        final String id = sweep;
        List<Map<String, Object>> runs = new ArrayList<>();
        for (Map<String, Object> r : all) if (id.equals(BenchStore.str(r, "sweep_id"))) runs.add(r);
        export(runs, "Lanternborne-benchmark-export-" + id + "-" + stamp() + ".zip", "sweep " + id);
    }
}
