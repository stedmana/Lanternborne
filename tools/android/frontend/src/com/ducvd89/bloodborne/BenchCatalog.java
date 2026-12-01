package com.ducvd89.bloodborne;

import java.util.ArrayList;
import java.util.List;

/** The settings a sweep can change: made from the tables of the graphics settings dialog (SettingsDialog, FrameGenDialog), so that the keys,
 *  the values and their names are the ones the player sees there; plus the GPU driver choice. */
final class BenchCatalog {
    private BenchCatalog() {}

    private static String first(String name) { int nl = name.indexOf('\n'); return nl < 0 ? name : name.substring(0, nl); }
    private static BenchSweep.Option table(String key, String title, String group, String def, String[] values, String[] names) {
        BenchSweep.Option o = new BenchSweep.Option(key, title, group, def);
        for (int i = 0; i < values.length; ++i) o.add(values[i], first(names[i]));
        return o;
    }

    /** drivers: the installed GPU drivers (DriverManager.list()), may be empty. */
    static List<BenchSweep.Option> build(List<DriverManager.Driver> drivers) {
        List<BenchSweep.Option> out = new ArrayList<>();
        String main = "Picture and speed";
        String[] presetValues = new String[SettingsDialog.PRESET_NAMES.length];
        for (int i = 0; i < presetValues.length; ++i) presetValues[i] = String.valueOf(i);
        out.add(table("preset", "Upscaling level", main, "3", presetValues, SettingsDialog.PRESET_NAMES));
        out.add(table("upscaler", "Upscaler", main, "gsr2", SettingsDialog.UPSCALER_VALUES, SettingsDialog.UPSCALER_NAMES));
        out.add(new BenchSweep.Option("output_res", "Output size", main, "native").add("native", "Native").add("h720", "720 lines").add("h1080", "1080 lines")
            .add("h1440", "1440 lines"));
        out.add(table("fps_limit", "FPS limit", main, "30", SettingsDialog.FPS_VALUES, SettingsDialog.FPS_NAMES));
        out.add(table("model_lod", "Model detail", main, "0", SettingsDialog.LOD_VALUES, SettingsDialog.LOD_NAMES));
        out.add(table("model_lod_range", "Model detail distance", main, "100", SettingsDialog.RANGE_VALUES, SettingsDialog.RANGE_NAMES));
        out.add(table("shadow_distance", "Shadow distance", main, "1.00", SettingsDialog.SHADOW_VALUES, SettingsDialog.SHADOW_NAMES));
        out.add(table("texture_quality", "Texture quality", main, "auto", SettingsDialog.TEXTURE_VALUES, SettingsDialog.TEXTURE_NAMES));
        out.add(table("anisotropy", "Anisotropic filtering", main, "0", SettingsDialog.ANISO_VALUES, SettingsDialog.ANISO_NAMES));

        BenchSweep.Option driver = new BenchSweep.Option(BenchStats.DRIVER, "GPU driver", "System", "auto").add("auto", "Automatic").add("system", "Phone's own driver");
        if (drivers != null) for (DriverManager.Driver d : drivers) driver.add(d.id, d.title());
        out.add(driver);
        for (String[] row : SettingsDialog.ADV_CHOICES) if (row[0].equals("compile_threads")) out.add(choices(row, 4, "System"));
        out.add(new BenchSweep.Option("lsfg_multiplier", "Frame generation (Lossless Scaling / MAKO-FG)", "System", "0").add("0", "Off").add("2", "2x").add("3", "3x").add("4", "4x"));

        for (String[] e : SettingsDialog.EFFECTS) out.add(new BenchSweep.Option(e[0], e[1], "Effects", e[2]).add("1", "On").add("0", "Off"));
        for (String[] row : SettingsDialog.LANTERN_CHOICES) out.add(choices(row, 3, "Lantern picture and camera"));
        for (String[] row : SettingsDialog.ADV_CHOICES) if (!row[0].equals("compile_threads")) out.add(choices(row, 4, "Upscaler details"));
        for (String[] row : SettingsDialog.ADV_TOGGLES) {
            if (row[0].equals("bug_hotkey")) continue; // not a picture or speed setting
            out.add(new BenchSweep.Option(row[0], row[1], "Upscaler details", row[2]).add("1", "On").add("0", "Off"));
        }
        return out;
    }
    /** A "value=name" row of LANTERN_CHOICES (from index 3) or ADV_CHOICES (from index 4): {key, title, ...}. The title of a LANTERN row is its heading. */
    private static BenchSweep.Option choices(String[] row, int from, String group) {
        String title = from == 3 ? row[1] : row[1];
        BenchSweep.Option o = new BenchSweep.Option(row[0], title, group, row[2]);
        for (int i = from; i < row.length; ++i) {
            int eq = row[i].indexOf('=');
            o.add(row[i].substring(0, eq), row[i].substring(eq + 1));
        }
        return o;
    }
}
