package com.ducvd89.bloodborne;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Typeface;
import android.view.View;
import android.widget.CompoundButton;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.io.BufferedReader;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/** Graphics settings for the Thor, kept in bbport.ini (run-bionic.sh reads them at start: scene
 *  size, upscaler, the game's effect patches). Other lines and comments of the file are kept. */
final class SettingsDialog {
    /** The output sizes depend on the aspect ratio (aspect_ratio) and the display; see outputs(). Legacy
     *  output_res values (1920x1080, 1280x720, 854x480) load as they are. 1080p (1080 lines at the chosen aspect ratio) is the default. */
    private static final String[] ASPECT_VALUES={"auto","4:3","16:10","16:9","21:9","32:9"};
    private static final double[] ASPECT_RATIOS={0,4/3.0,16/10.0,16/9.0,21/9.0,32/9.0};
    private static final int ASPECT_DEFAULT=0, OUTPUT_DEFAULT_HEIGHT=1080;
    private static final int[] OUTPUT_HEIGHTS={360,480,540,720,1080,1440};
    static final String[] PRESET_NAMES={"Native","Quality","Balanced","Performance","Ultra performance","Potato"};
    private static final double[] PRESET_SCALES={1.0,1.5,1.7,2.0,3.0,4.0};
    private static int scene(int v,int preset) { return Math.max(2,(int)Math.rint(v/PRESET_SCALES[preset]/2)*2); }
    private static String presetName(int[] output,int preset) {
        return PRESET_NAMES[preset]+" ("+scene(output[0],preset)+"×"+scene(output[1],preset)+")";
    }
    /** The device's physical display in landscape, long side first (the game surface covers all of it,
     *  cutout included: MainActivity lays the window out in the short-edge cutout area, immersive). */
    static int[] displaySize(Activity activity) {
        int w, h;
        android.view.WindowManager wm=activity.getWindowManager();
        if (android.os.Build.VERSION.SDK_INT>=30) {
            android.graphics.Rect r=wm.getMaximumWindowMetrics().getBounds(); w=r.width(); h=r.height();
        } else {
            android.graphics.Point p=new android.graphics.Point(); wm.getDefaultDisplay().getRealSize(p); w=p.x; h=p.y;
        }
        return new int[]{Math.max(w,h),Math.min(w,h)};
    }
    /** The display reports HDR10 (Display.getHdrCapabilities) and the app can tag the game's frames so (Android 10+:
     *  ASurfaceTransaction_setBufferDataSpace, bbpresent.c): the HDR output setting is offered (Lantern Engine S1-F92).
     *  MainActivity.addHdrPeak tells run-bionic.sh the same (BB_DISPLAY_HDR10). */
    static boolean hdr10Display(Activity activity) {
        if (android.os.Build.VERSION.SDK_INT<29) return false;
        try {
            android.view.Display display=android.os.Build.VERSION.SDK_INT>=30 ? activity.getDisplay() : activity.getWindowManager().getDefaultDisplay();
            android.view.Display.HdrCapabilities hdr=display==null ? null : display.getHdrCapabilities();
            if (hdr==null) return false;
            for (int type:hdr.getSupportedHdrTypes()) if (type==android.view.Display.HdrCapabilities.HDR_TYPE_HDR10) return true;
        } catch (RuntimeException e) { android.util.Log.w("Bloodborne","display HDR: "+e); }
        return false;
    }
    /** The aspect (width/height) of an aspect_ratio value on a display; missing: auto; unknown values: 16:9. */
    static double aspectOf(String value,int[] display) {
        if (value==null || value.isEmpty()) value="auto";
        for (int i=0;i<ASPECT_VALUES.length;++i) if (ASPECT_VALUES[i].equals(value))
            return i==0 ? display[0]/(double)display[1] : ASPECT_RATIOS[i];
        return 16/9.0;
    }
    /** "20:9" for a display's own ratio: the nearest simple ratio, else "2.13:1". */
    private static String ratioName(int[] d) {
        double r=d[0]/(double)d[1];
        String[] names={"4:3","16:10","16:9","19.5:9","20:9","21:9","32:9"};
        double[] values={4/3.0,1.6,16/9.0,19.5/9,20/9.0,21/9.0,32/9.0};
        for (int i=0;i<names.length;++i) if (Math.abs(r/values[i]-1)<0.012) return names[i];
        return String.format(Locale.ROOT,"%.2f:1",r);
    }
    /** The output sizes {w,h} for an aspect: index 0 is the display native one; then the heights no larger than
     *  the display in either dimension (and the legacy 1080p at 16:9), widths = height x aspect, even. */
    static List<int[]> outputs(double aspect,int[] display) {
        List<int[]> list=new ArrayList<>();
        list.add(new int[]{display[0]&~1,display[1]&~1});
        List<Integer> heights=new ArrayList<>();
        for (int h:OUTPUT_HEIGHTS) heights.add(h);
        if (!heights.contains(display[1]&~1)) heights.add(display[1]&~1);
        java.util.Collections.sort(heights);
        for (int h:heights) {
            int w=(int)Math.round(h*aspect/2)*2;
            boolean legacy=h==1080 && w==1920;
            if (!legacy && (w>display[0] || h>display[1])) continue;
            boolean dup=false;
            for (int[] o:list) if (o[0]==w && o[1]==h) dup=true;
            if (!dup) list.add(new int[]{w,h});
        }
        return list;
    }
    static final String[][] EFFECTS={
        {"effect_chromatic_aberration","Chromatic aberration","1"},
        {"effect_dof","Depth of field","1"},
        {"effect_motion_blur","Motion blur","1"},
        {"effect_ssao","Ambient occlusion (SSAO)","1"},
        {"effect_game_aa","Game's own anti-aliasing","1"},
        {"effect_dynamic_shadows","Shadows from dynamic lights","1"},
        {"effect_ssr","Screen-space reflections (not in the original)","0"},
    };
    // FSR 4 (INT8) is not offered: ~470 ms a frame and a black scene on the Adreno 740 (run-bionic.sh).
    /** Game settings: the game patches run-bionic.sh applies at start (patch-parts), as upstream's
     *  System menu pages and launcher offer them: {key, title, note, default}. */
    private static final String[][] GAME_PATCHES={
        {"skip_network_choice","Skip the online/offline screen","Start straight at the main menu, offline. Leave off to choose online play at the title screen.","0"},
        {"skip_intro","Skip startup intros","The logos and intro movie at start","0"},
        {"debug_camera","Free camera","Toggle it with Cross + L3","0"},
        {"debug_menu","Debug menu","The game's own debug menu; needs its font files","0"},
        // Content made from your game files at start (ContentFixes; ported from Lantern Engine).
        {"effect_fix_ebrietas","Ebrietas effect fix","Fixes the trail of rocks that piles up in Ebrietas's attack (an effect file of "
            +"another area swapped in). Only with the 1.09 files: a mod that changes them takes their place.","1"},
        {"jump_button","Jump on its own button","L3 jumps and the dodge button always dodges (the game's action script). "
            +"Handy on the touch controls. A mod that changes the action script takes its place.","0"},
        // Lantern Engine's input.cpp (bbport_lantern_hooks_visual.cpp): the 0.4 s hold before a sprint, a data write at start.
        {"sprint_at_once","Sprint at once","Holding the dodge button sprints straight away instead of after the game's short wait "
            +"(from Lantern Engine).","0"},
        // Lantern Engine's small unlocks (S5-42): patch parts made from its verified byte sets (build_patch_parts.py).
        {"messenger_skins","Extra messenger skins","The hidden pre-order messenger skins are offered in the Hunter's Dream "
            +"(they are in the game's own files; from Lantern Engine).","0"},
        {"all_languages","All languages","Every text and voice language can be chosen, online too (from Lantern Engine).","0"},
        {"old_hunters_edition","The Old Hunters edition","The game reads its edition as The Old Hunters edition. Only with "
            +"The Old Hunters installed (from Lantern Engine).","0"},
    };
    /** Lamp2Lamp by Disschorde (ContentFixes): lamp2lamp=0 off, 1 warps between lamps, 2 also warps to bosses. */
    private static final String[] LAMP2LAMP_VALUES={"0","1","2"};
    private static final String[] LAMP2LAMP_NAMES={"Off","Warp between lamps","Warp between lamps and to bosses"};
    /** Cheats: code hooks of the game applied at start (build_patch_parts.py, run-bionic.sh). */
    private static final String[][] CHEATS={
        {"cheat_health","Infinite health","Your HP refills to full every frame","0"},
        {"cheat_items","Infinite blood vials and items","Using a blood vial, bullet or other item leaves its count as it was "
            +"(items moved to storage or given away stay too)","0"},
        // Lantern Engine's KeepEchoes (bbport_lantern_hooks_visual.cpp): a native hook slot, so it needs a libbbaot.so from a
        // Rebuild Tool with that slot; with an older one the switch does nothing.
        {"cheat_keep_echoes","Keep Blood Echoes on death","Dying leaves your Blood Echoes with you instead of in a bloodstain "
            +"(needs native code rebuilt with a Rebuild Tool that has this slot)","0"},
    };
    static final String[] UPSCALER_VALUES={"off","fsr3","gsr2"};
    static final String[] UPSCALER_NAMES={"Off","FSR 3.1",
        "Snapdragon GSR 2\nQualcomm's upscaler made for Adreno; lighter than FSR 3.1"};
    private static final int FSR3=1;
    static final String[] FPS_VALUES={"30","40","45","60","0"};
    static final String[] FPS_NAMES={"30","40","45","60","Unlimited"};
    /** Snapdragon 8 Gen 2: three Cortex-A510, four Cortex-A715, one Cortex-X3. */
    private static final String[] CORE_NAMES={"Core 0 · efficiency A510 2.0 GHz","Core 1 · efficiency A510 2.0 GHz",
        "Core 2 · efficiency A510 2.0 GHz","Core 3 · performance A715 2.8 GHz","Core 4 · performance A715 2.8 GHz",
        "Core 5 · performance A715 2.8 GHz","Core 6 · performance A715 2.8 GHz","Core 7 · prime X3 3.2 GHz"};
    /** The game's language (language, PS4 system language ids; run-bionic.sh exports BB_LANGUAGE): English (US), 1, is the default. */
    private static final String[] LANG_VALUES={"1","18","2","4","5","3","20","7","17","6","8","16","19","13","14","15","12","0","9","10","11"};
    private static final String[] LANG_NAMES={"English (US)","English (UK)","Fran\u00e7ais (French)","Deutsch (German)","Italiano (Italian)",
        "Espa\u00f1ol, Espa\u00f1a (Spanish, Spain)","Espa\u00f1ol, Latinoam\u00e9rica (Spanish, Latin America)",
        "Portugu\u00eas, Portugal (Portuguese, Portugal)","Portugu\u00eas, Brasil (Portuguese, Brazil)","Nederlands (Dutch)",
        "\u0420\u0443\u0441\u0441\u043a\u0438\u0439 (Russian)","Polski (Polish)","T\u00fcrk\u00e7e (Turkish)","Svenska (Swedish)","Dansk (Danish)",
        "Norsk (Norwegian)","Suomi (Finnish)","\u65e5\u672c\u8a9e (Japanese)","\ud55c\uad6d\uc5b4 (Korean)",
        "\u7e41\u9ad4\u4e2d\u6587 (Chinese, Traditional)","\u7b80\u4f53\u4e2d\u6587 (Chinese, Simplified)"};
    /** The English name of a language id ("German"; English (US) for an unknown one), for the drawer. */
    static String languageName(String id) {
        String n=LANG_NAMES[indexOf(LANG_VALUES,id,0)];
        return n.startsWith("English") ? n : n.substring(n.lastIndexOf('(')+1,n.length()-1);
    }
    /** shadow_distance: the sun shadows' cascade distances x this (bbport_lantern_hooks.cpp, a native hook slot of Lantern
     *  Engine's; needs a libbbaot.so from a Rebuild Tool with that slot, else the game's). */
    static final String[] SHADOW_VALUES={"0.50","0.75","1.00","1.50"};
    static final String[] SHADOW_NAMES={"Short (faster)","Shorter","Game default","Longer"};
    static final String[] LOD_VALUES={"-2","0","1","2"};
    static final String[] LOD_NAMES={"Highest","Game default","Lower","Lowest"};
    /** model_lod_range: every model switches to its lower detail meshes at this percentage of the game's distances
     *  (bbport_lantern_hooks.cpp, a data write at start; near models keep full detail, nothing vanishes). */
    static final String[] RANGE_VALUES={"100","75","50","25"};
    static final String[] RANGE_NAMES={"Game default","75 %","50 %","25 % (fastest)"};
    /** texture_quality: big mipmapped textures leave out their top levels (half: one, quarter: two); auto (the default) is half on a
     *  phone with 12 GB of RAM or less. run-bionic.sh turns it into BB_TEXTURE_QUALITY; it applies at the next start. */
    static final String[] TEXTURE_VALUES={"auto","full","half","quarter"};
    static final String[] TEXTURE_NAMES={"Auto (half up to 12 GB of RAM)","Full","Half","Quarter"};
    /** anisotropy: run-bionic.sh turns it into BB_ANISO (vk_rasterizer ForceAnisotropy); 0, the default, is the game's own. */
    static final String[] ANISO_VALUES={"0","2","4","8","16"};
    static final String[] ANISO_NAMES={"Game's own","2x","4x","8x","16x"};

    /** Look presets (Lantern Engine's looks, S4-35, for phones): {name, key=value ...}. output_res "h720" is the largest
     *  offered output up to 720 lines. Original is the game's own picture and leaves size and frame rate alone. */
    private static final String[][] LOOKS={
        // Potato: Performance, plus the Potatoborne mod (very low detail) that the player installs: the look's button
        // takes them to its download page and the archive picker (potatoStep), and switches the mod on. Every other look
        // switches that mod off.
        {"Potato","output_res=h1080","upscaler=gsr2","preset=3","fps_limit=60","effect_chromatic_aberration=0","effect_dof=0",
         "effect_motion_blur=0","effect_ssao=0","effect_game_aa=0","effect_dynamic_shadows=0","effect_ssr=0","model_lod=0","model_lod_range=50","anisotropy=0",
         "gpu_driver=auto"},
        // Battery performance: Performance with the frame rate capped at 30.
        {"Battery performance","output_res=h1080","upscaler=gsr2","preset=3","fps_limit=30","effect_chromatic_aberration=0","effect_dof=0",
         "effect_motion_blur=0","effect_ssao=0","effect_game_aa=0","effect_dynamic_shadows=0","effect_ssr=0","model_lod=0","model_lod_range=50","anisotropy=0",
         "gpu_driver=auto"},
        // Performance: the best of 37 benchmark runs on the AYN Thor (Snapdragon 8 Gen 2, Adreno 740; 2026-11-30): 1080p from
        // FSR 3.1 Performance, every heavy effect off, model detail distance 50 %, the bundled Turnip Gen8 V39 patched driver
        // ("auto" installs it). Frame generation is not touched by any look.
        {"Performance","output_res=h1080","upscaler=gsr2","preset=3","fps_limit=60","effect_chromatic_aberration=0","effect_dof=0",
         "effect_motion_blur=0","effect_ssao=0","effect_game_aa=0","effect_dynamic_shadows=0","effect_ssr=0","model_lod=0","model_lod_range=50","anisotropy=0",
         "gpu_driver=auto"},
        {"Balanced","output_res=h1080","upscaler=gsr2","preset=3","fps_limit=60","effect_chromatic_aberration=0","effect_dof=0",
         "effect_motion_blur=0","effect_ssao=1","effect_game_aa=0","effect_dynamic_shadows=1","effect_ssr=0","model_lod=0","model_lod_range=75","anisotropy=2"},
        {"Quality","output_res=h1440","upscaler=gsr2","preset=1","fps_limit=30","effect_chromatic_aberration=0","effect_dof=1",
         "effect_motion_blur=0","effect_ssao=1","effect_game_aa=0","effect_dynamic_shadows=1","effect_ssr=0","model_lod=0","model_lod_range=100","anisotropy=4"},
        {"Original","effect_chromatic_aberration=1","effect_dof=1","effect_motion_blur=1","effect_ssao=1","effect_game_aa=1",
         "effect_dynamic_shadows=1","effect_ssr=0","model_lod=0","model_lod_range=100","anisotropy=0"},
    };
    /** The settings a look changes: kept in looks-previous.ini before the first look is applied ("Back to my settings"). */
    private static final String[] LOOK_KEYS={"output_res","upscaler","preset","fps_limit","effect_chromatic_aberration","effect_dof",
        "effect_motion_blur","effect_ssao","effect_game_aa","effect_dynamic_shadows","effect_ssr","model_lod","model_lod_range","anisotropy",
        "gpu_driver"};
    private File previousLooks() { return new File(file.getParentFile(),"looks-previous.ini"); }

    /** What a key missing from an older bbport.ini counts as (as the app and run-bionic.sh read it). */
    /** Lantern Engine's picture, shadow and camera options (bbport_lantern_hooks_visual.cpp, read at start): {key, heading, the
     *  game's own value, "value=name" ...}. They are native hook slots: they need a libbbaot.so from a Rebuild Tool that has
     *  them, else the game stays as it is. Every default is the game's own. */
    static final String[][] LANTERN_CHOICES={
        {"sun_shadow_resolution","Sun shadow map","0","-1=Low (1024, lighter on the GPU)","0=Game default (2048)"},
        {"local_shadow_resolution","Lamp and spotlight shadow maps","0","-1=Low (half size)","0=Game default",
            "1=High (more GPU memory)","2=Very high (much more GPU memory)"},
        {"post_bloom","Bloom and glare","1","0=Off","0.5=Half","1=Game default","1.5=Stronger"},
        {"post_saturation","Colour saturation","1","0.8=Muted","1=Game default","1.2=Vivid"},
        {"post_contrast","Contrast","1","0.9=Softer","1=Game default","1.1=Stronger"},
        {"post_vignette","Vignette (darker screen edges)","1","0=Off","1=Game default (on)"},
        {"ao_strength","Ambient occlusion strength","1","0.5=Lighter","1=Game default","1.5=Stronger"},
        {"fog_density","Fog density","1","0.5=Thin","0.75=Lighter","1=Game default","1.5=Thicker"},
        {"camera_distance","Camera distance","1","0.85=Closer","1=Game default","1.25=Farther","1.5=Far"},
        {"camera_height","Camera height","1","1=Game default","1.25=Higher"},
        {"camera_fov","Camera field of view","1","0.9=Narrower","1=Game default","1.1=Wider","1.2=Widest"},
    };
    /** "Advanced" (collapsed): {key, title, default, description}. On/off settings, "1" or "0". The default is what
     *  the game does without the key (bbport_settings.cpp, or run-bionic.sh's BB_* export of it); a key is written only when
     *  it differs from the default or is in the file already, so a missing key keeps following the game's default. */
    static final String[][] ADV_TOGGLES={
        {"object_motion","Character motion vectors","1","Tells the upscaler how characters and objects move. Without them, "
            +"moving characters look see-through. About 2-3 ms of GPU time a frame. Read only at start."},
        {"jitter","Sub-pixel jitter","1","Shifts the scene a fraction of a pixel each frame so the upscaler can rebuild fine "
            +"detail. Off: softer, more jagged edges. Also in the in-game menu."},
        {"reactive","Reactive mask (FSR 3.1)","0","Marks particles, fog and fire so FSR 3.1 does not smear them; can add "
            +"shimmer on thin mist. FSR 3.1 only. Also in the in-game menu."},
        {"gsr2_dilate","GSR 2: motion from the nearest surface","0","Each pixel takes the motion of the closest surface around "
            +"it, so outlines move with the character. Experimental."},
        {"gsr2_nine_tap","GSR 2: 9-sample filter always","1","Sharper while the camera moves. Off: Qualcomm's original "
            +"(fewer samples while moving), slightly cheaper."},
        {"fsr_depth_copy","FSR 3.1: depth copy","1","Gives FSR 3.1 the depth in a format it reads correctly. Off: black "
            +"speckle and blocks on Adreno (for comparisons only)."},
        {"fsr_fp32","FSR 3.1: full precision","1","FSR 3.1 in full precision. Off: half precision, slightly lighter but it "
            +"leaves speckle on Adreno."},
        {"fsr_rcas","FSR 3.1: its own sharpening","1","FSR 3.1's built-in sharpening (strength: Sharpness above). Off: the "
            +"port's sharpening pass does the same job after it."},
        {"bug_hotkey","Bug report hotkey (Touchpad + L3)","1","In game, hold Touchpad + L3 for 1 second (or the in-game menu's "
            +"button): Bloodborne-bug-<time>.zip with a screenshot, the last minute of frame times and the logs goes to "
            +"Download. No saves. Off: the two buttons reach the game as always."},
    };
    /** "Advanced" choices: {key, title, default, description, "value=name" ...}. */
    static final String[][] ADV_CHOICES={
        // compile_threads: run-bionic.sh turns it into BB_ASYNC_PIPELINE_THREADS (1 when missing).
        {"compile_threads","Shader compile threads","1","Threads that build new shaders in the background while you play. "
            +"More: new areas settle sooner, with less pop-in and fewer hitches, but compiling takes CPU time from the game. "
            +"Applies at the next start.","1=1 (default)","2=2","3=3","4=4"},
        {"gsr2_box","GSR 2: history clamp","20","How far an old frame may differ from the new one before it is pulled back. "
            +"Tighter: less ghosting, more flicker.","20=Original (loose)","10=Medium","6=Tight","4=Very tight"},
        {"gsr2_min_lerp","GSR 2: history kept where it no longer matches","0.25","Lower: less ghosting behind still "
            +"objects, more flicker.","0.25=Original","0.1=Less","0=None"},
        {"gsr2_history","GSR 2: history filter","catmull","How the previous frame is read back. Sharp keeps detail; the "
            +"original softens a little more every frame.","catmull=Sharp (Catmull-Rom)","bilinear=Original (bilinear)"},
        {"mip_bias","Texture sharpness","0","Added to the upscaler's texture detail level. Sharper shows more detail and "
            +"more shimmer; softer is calmer.","-1=Sharper","-0.5=A little sharper","0=Default","0.5=Softer"},
        {"reactive_scale","Reactive mask: strength","1","How strongly changed pixels count (FSR 3.1 with the mask on).",
            "0.5=Weaker","1=Default","2=Stronger"},
        {"reactive_threshold","Reactive mask: threshold","0.2","Smaller changes than this are ignored.",
            "0.1=Lower","0.2=Default","0.4=Higher"},
        {"reactive_max","Reactive mask: maximum","0.9","The most a pixel can be marked (1: the old frame is dropped there).",
            "0.5=Half","0.9=Default","1=Full"},
    };
    /** The option of an ADV_CHOICES row holding `value` (as a number when both are numbers, else as text), else the default. */
    private static int advIndex(String[] row,String value) {
        int def=0;
        for (int i=4;i<row.length;++i) {
            String v=row[i].substring(0,row[i].indexOf('='));
            if (v.equals(row[2])) def=i-4;
            float a=floatOr(v,Float.NaN), b=floatOr(value,Float.NaN);
            if (Float.isNaN(a) || Float.isNaN(b) ? v.equals(value) : Math.abs(a-b)<0.001f) return i-4;
        }
        return def;
    }
    private static final Map<String,String> MISSING=new LinkedHashMap<>();
    static {
        MISSING.put("effect_fix_ebrietas","1"); MISSING.put("anisotropy","0"); MISSING.put("jump_button","0"); MISSING.put("lamp2lamp","0");
        MISSING.put("sprint_at_once","0"); MISSING.put("messenger_skins","0"); MISSING.put("all_languages","0");
        MISSING.put("old_hunters_edition","0"); MISSING.put("hdr_output","0"); MISSING.put("model_lod_range","100");
        for (String[] c:LANTERN_CHOICES) MISSING.put(c[0],c[2]);
    }
    /** The choice of a LANTERN_CHOICES row that holds `value` (compared as numbers: "1.00" is "1"), else the game's own. */
    private static int lanternIndex(String[] row,String value) {
        int game=0;
        for (int i=3;i<row.length;++i) {
            String v=row[i].substring(0,row[i].indexOf('='));
            if (v.equals(row[2])) game=i-3;
            if (Math.abs(floatOr(v,Float.NaN)-floatOr(value,Float.NaN))<0.001f) return i-3;
        }
        return game;
    }

    private final Activity activity;
    private final File file;
    private final Runnable restart;
    private final Map<String,String> values=new LinkedHashMap<>();
    private final List<String> lines=new ArrayList<>();

    SettingsDialog(Activity activity,File file,Runnable restart) {
        this.activity=activity; this.file=file; this.restart=restart;
    }

    // ---- Mods inside Graphics settings (set by MainActivity) ----
    /** The mods folder and mods.json, as the game reads them. */
    static java.util.function.Supplier<ModManager> modManagerSource;
    /** The Mods menu with the archive picker open (installs a .zip as it is), and the Mods menu. */
    static Runnable openModsInstall, openMods;
    /** The Potatoborne mod's page (Nexus Mods; downloading there needs a free login, so the app cannot fetch it itself). */
    static final String POTATO_URL="https://www.nexusmods.com/bloodborne/mods/387";

    /** The Potato look needs Potatoborne: when a mod of that name is installed its switch is turned on; when not, says where to
     *  get it and offers the archive picker. */
    private void potatoStep(Map<String,Switch> switches,boolean loaded) {
        for (Map.Entry<String,Switch> e:switches.entrySet())
            if (e.getKey().toLowerCase(Locale.ROOT).contains("potato")) { e.getValue().setChecked(true); return; }
        AlertDialog.Builder b=new AlertDialog.Builder(activity).setTitle("Potato needs the Potatoborne mod")
            .setMessage("Potato is the Performance look plus the Potatoborne mod's very low detail. Get Potatoborne from its page "
                +"(downloading needs a free Nexus Mods login), then pick the downloaded .zip: it is installed as it is, no need to "
                +"unpack it. The Potatoborne switch appears under Mods below; turn it off there any time."
                +(loaded ? "" : "\n\n(The mods list could not be read yet.)"))
            .setNegativeButton("Later",null);
        b.setPositiveButton("Get Potatoborne",(d,w) -> {
            try { activity.startActivity(new android.content.Intent(android.content.Intent.ACTION_VIEW,android.net.Uri.parse(POTATO_URL))); }
            catch (Exception ex) { android.widget.Toast.makeText(activity,"No browser: "+POTATO_URL,android.widget.Toast.LENGTH_LONG).show(); }
        });
        if (openModsInstall!=null) b.setNeutralButton("I have the zip…",(d,w) -> openModsInstall.run());
        b.show();
    }

    /** Writes mods.json when a switch of the Mods section was changed (same format as the Mods menu); turning a mod on also turns
     *  "Use mods" on. */
    private boolean saveModSwitches(List<String> order,java.util.Set<String> usable,Map<String,Switch> switches,Map<String,Boolean> was,
                                    Map<String,String> changed) {
        boolean differs=false, turnedOn=false;
        for (Map.Entry<String,Switch> e:switches.entrySet()) {
            boolean now=e.getValue().isChecked();
            if (now!=was.get(e.getKey())) { differs=true; if (now) turnedOn=true; }
        }
        if (!differs) return false;
        try {
            org.json.JSONArray o=new org.json.JSONArray(), d=new org.json.JSONArray();
            for (String n:order) { o.put(n); Switch s=switches.get(n); if (usable.contains(n) && s!=null && !s.isChecked()) d.put(n); }
            org.json.JSONObject j=new org.json.JSONObject(); j.put("order",o); j.put("disabled",d);
            SafeWrite.write(new File(file.getParentFile(),"mods.json"),j.toString());
            if (turnedOn && "0".equals(values.get("mods_enabled"))) changed.put("mods_enabled","1");
            return true;
        } catch (Exception ex) { android.util.Log.e("Bloodborne","mod switches: "+ex); return false; }
    }

    private int dp(float n) { return Math.round(n*activity.getResources().getDisplayMetrics().density); }
    private String get(String key,String fallback) { String v=values.get(key); return v==null || v.isEmpty() ? fallback : v; }

    private void load() {
        values.clear(); lines.clear();
        if (!file.isFile()) return;
        try { // a file of NUL bytes (a hard reset before it was synced) reads as an empty one
            for (String line:SafeWrite.readLines(file)) {
                lines.add(line);
                int eq=line.indexOf('=');
                if (eq>0 && !line.startsWith("#")) values.put(line.substring(0,eq).trim(),line.substring(eq+1).trim());
            }
        } catch (Exception ex) { android.util.Log.e("Bloodborne","settings: "+ex); }
    }
    /** Changed keys replace their lines; new keys are appended. Written whole and synced, then renamed. */
    private boolean save(Map<String,String> changed) {
        List<String> out=new ArrayList<>();
        Map<String,String> pending=new LinkedHashMap<>(changed);
        for (String line:lines) {
            int eq=line.indexOf('=');
            String key=eq>0 && !line.startsWith("#") ? line.substring(0,eq).trim() : null;
            if (key!=null && pending.containsKey(key)) out.add(key+"="+pending.remove(key));
            else out.add(line);
        }
        for (Map.Entry<String,String> e:pending.entrySet()) out.add(e.getKey()+"="+e.getValue());
        try { SafeWrite.writeLines(file,out); }
        catch (Exception ex) { android.util.Log.e("Bloodborne","settings: "+ex); return false; }
        return true;
    }
    /** One setting, written at once (the GPU driver menu). Before the first start the file is
     *  the defaults (bbport.default.ini, as run-bionic.sh would copy it) plus this line. */
    boolean set(String key,String value) {
        Map<String,String> changed=new LinkedHashMap<>(); changed.put(key,value); return setAll(changed);
    }
    /** Several settings, written together (the Frame generation menu). */
    boolean setAll(Map<String,String> changed) {
        File defaults=new File(file.getParentFile(),"bbport.default.ini");
        SafeWrite.repair(file); // all NUL bytes: missing, so the defaults below
        if (!file.isFile() && defaults.isFile())
            try { SafeWrite.write(file,java.nio.file.Files.readAllBytes(defaults.toPath())); }
            catch (Exception ex) { android.util.Log.e("Bloodborne","settings: "+ex); }
        load(); return save(changed);
    }
    /** The settings as they are in the file now. */
    Map<String,String> read() { load(); return new LinkedHashMap<>(values); }

    private TextView heading(LinearLayout box,String title) {
        TextView t=new TextView(activity); t.setText(title); t.setTextSize(15);
        t.setTypeface(Typeface.DEFAULT,Typeface.BOLD); t.setPadding(0,dp(14),0,dp(4));
        box.addView(t); return t;
    }
    private Switch toggle(LinearLayout box,String title,boolean on) {
        Switch s=new Switch(activity); s.setText(title); s.setChecked(on); s.setTextSize(15);
        s.setPadding(0,dp(6),0,dp(6)); box.addView(s); return s;
    }
    private RadioGroup choices(LinearLayout box,String[] names,int selected) {
        RadioGroup g=new RadioGroup(activity);
        for (int i=0;i<names.length;++i) {
            RadioButton b=new RadioButton(activity); b.setId(View.generateViewId()); b.setText(names[i]); b.setTextSize(15);
            g.addView(b); if (i==selected) g.check(b.getId());
        }
        box.addView(g); return g;
    }
    private static int indexOf(String[] values,String value,int fallback) {
        for (int i=0;i<values.length;++i) if (values[i].equals(value)) return i;
        return fallback;
    }
    /** A taskset list ("0-2,5", "3-7"); empty: every core. */
    private static boolean[] parseCpus(String list,int count) {
        boolean[] on=new boolean[count];
        if (list.trim().isEmpty()) { java.util.Arrays.fill(on,true); return on; }
        for (String part:list.split(",")) {
            try {
                String[] range=part.trim().split("-");
                int from=Integer.parseInt(range[0].trim()), to=range.length>1 ? Integer.parseInt(range[1].trim()) : from;
                for (int i=Math.max(0,from);i<=Math.min(count-1,to);++i) on[i]=true;
            } catch (NumberFormatException ignored) {}
        }
        boolean any=false; for (boolean b:on) any|=b;
        if (!any) java.util.Arrays.fill(on,true);
        return on;
    }
    private static String cpuList(Switch[] cores) {
        StringBuilder list=new StringBuilder(); boolean all=true;
        for (int i=0;i<cores.length;++i) {
            if (!cores[i].isChecked()) { all=false; continue; }
            if (list.length()>0) list.append(',');
            list.append(i);
        }
        return all ? "" : list.toString();
    }
    private static int[] parseSize(String v) {
        java.util.regex.Matcher m=java.util.regex.Pattern.compile("(\\d+)x(\\d+)").matcher(v==null ? "" : v.trim());
        return m.matches() ? new int[]{Integer.parseInt(m.group(1)),Integer.parseInt(m.group(2))} : null;
    }
    private long totalMemory() {
        try {
            android.app.ActivityManager.MemoryInfo info=new android.app.ActivityManager.MemoryInfo();
            ((android.app.ActivityManager)activity.getSystemService(Activity.ACTIVITY_SERVICE)).getMemoryInfo(info);
            return info.totalMem;
        } catch (Exception ex) { return 0; }
    }
    private static int checkedIndex(RadioGroup g) {
        for (int i=0;i<g.getChildCount();++i) if (((RadioButton)g.getChildAt(i)).isChecked()) return i;
        return -1;
    }

    void show() {
        load();
        LinearLayout box=new LinearLayout(activity); box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(24),dp(4),dp(24),dp(8));

        final int[] display=displaySize(activity);
        // Look presets first: the buttons set the choices below (wired at the end, once they exist); Apply saves them.
        heading(box,"Look preset");
        LinearLayout looks=new LinearLayout(activity); looks.setOrientation(LinearLayout.HORIZONTAL);
        HorizontalScrollView lookScroll=new HorizontalScrollView(activity); lookScroll.addView(looks); box.addView(lookScroll);
        final TextView lookNote=new TextView(activity); lookNote.setTextSize(13); lookNote.setAlpha(0.7f);
        lookNote.setText("Performance: 1080p, 60 FPS, effects off, the Turnip V39 GPU driver; the best of our tests on the Snapdragon 8 Gen 2 "
            +"(AYN Thor). Battery performance: the same, capped at 30 FPS. Potato: Performance plus the Potatoborne mod's very low detail (it takes you to the mod's page, then to the zip picker). Balanced: 1080p, 60 FPS, shadows and ambient occlusion "
            +"(not tested on hardware yet). Quality: up to 1440p, 30 FPS, sharper (not tested on hardware yet). Frame generation is left as it is. Original: the game's own effects and model detail. A preset fills in the choices below; "
            +"Apply saves them, and your own settings are kept for Back to my settings.");
        box.addView(lookNote);
        final boolean[] lookChosen={false}, backChosen={false};
        final String[] lookDriver={null}; // a look's gpu_driver ("auto"), saved by Apply (the driver has no choice on this page)

        // Mods: one switch per installed mod (the Mods menu's switches), the Potato look's mod among them. Saved by Apply.
        heading(box,"Mods");
        final LinearLayout modRows=new LinearLayout(activity); modRows.setOrientation(LinearLayout.VERTICAL);
        final TextView modNote=new TextView(activity); modNote.setTextSize(13); modNote.setAlpha(0.7f);
        box.addView(modNote); box.addView(modRows);
        final Map<String,Switch> modSwitches=new LinkedHashMap<>();
        final Map<String,Boolean> modWas=new LinkedHashMap<>();
        final List<String> modOrder=new ArrayList<>();
        final java.util.Set<String> modUsable=new java.util.HashSet<>();
        final boolean[] modsLoaded={false};
        LinearLayout modButtons=new LinearLayout(activity); modButtons.setOrientation(LinearLayout.HORIZONTAL);
        android.widget.Button modInstall=new android.widget.Button(activity); modInstall.setAllCaps(false); modInstall.setText("Install mod (.zip)…");
        modInstall.setOnClickListener(v -> { if (openModsInstall!=null) openModsInstall.run(); });
        android.widget.Button modManage=new android.widget.Button(activity); modManage.setAllCaps(false); modManage.setText("Manage mods…");
        modManage.setOnClickListener(v -> { if (openMods!=null) openMods.run(); });
        modButtons.addView(modInstall); modButtons.addView(modManage); box.addView(modButtons);
        if (modManagerSource==null) modNote.setText("Mods are in the Mods menu.");
        else {
            modNote.setText("Loading the mods…");
            Thread loader=new Thread(() -> {
                ModManager.Listing l=null; String problem=null;
                try { l=modManagerSource.get().list(); } catch (Exception ex) { problem=String.valueOf(ex.getMessage()); }
                final ModManager.Listing listing=l; final String failed=problem;
                activity.runOnUiThread(() -> {
                    if (activity.isFinishing()) return;
                    if (listing==null || listing.error!=null) { modNote.setText("The mods could not be read ("+(listing==null ? failed : listing.error)+")."); return; }
                    for (ModManager.Mod m:listing.mods) {
                        modOrder.add(m.name);
                        if (m.valid) modUsable.add(m.name);
                        Switch s=new Switch(activity); s.setText(m.name+(m.valid ? "" : " (not usable)")); s.setTextSize(15);
                        s.setChecked(m.enabled && m.valid); s.setEnabled(m.valid); s.setPadding(0,dp(4),0,dp(4));
                        modSwitches.put(m.name,s); modWas.put(m.name,s.isChecked()); modRows.addView(s);
                    }
                    modsLoaded[0]=true;
                    boolean masterOff="0".equals(values.get("mods_enabled"));
                    modNote.setText((listing.mods.isEmpty() ? "No mods installed. " : "")
                        +(masterOff ? "Mods are off (Manage mods → Use mods); turning a mod on here turns them on. " : "")
                        +"Switches apply at Apply & restart.");
                });
            },"Settings-mods");
            loader.setDaemon(true); loader.start();
        }
        heading(box,"Aspect ratio");
        String[] aspectNames={"Auto (display, "+ratioName(display)+")","4:3","16:10","16:9","21:9","32:9"};
        final RadioGroup aspects=choices(box,aspectNames,indexOf(ASPECT_VALUES,get("aspect_ratio",""),ASPECT_DEFAULT));
        TextView aspectNote=new TextView(activity); aspectNote.setTextSize(13); aspectNote.setAlpha(0.7f);
        aspectNote.setText("16:9 is the game's own. Wider ratios show more of the scene at the sides; Auto fills the whole screen "
            +"(the ratio of your display). Applies at the next start.");
        box.addView(aspectNote);
        heading(box,"Output resolution");
        final RadioGroup outputs=new RadioGroup(activity);
        box.addView(outputs);
        final List<int[]> sizes=new ArrayList<>();
        final String[] wanted={get("output_res","1920x1080")}; // the saved value, then whatever is picked
        final TextView outputNote=new TextView(activity); outputNote.setTextSize(13); outputNote.setAlpha(0.7f);
        final long totalMem=totalMemory();
        final boolean lowMemory=totalMem>0 && totalMem<10L*1024*1024*1024; // a "12 GB" phone reports about 10.5-11 GiB
        final Runnable fillOutputs=() -> {
            int[] prev=sizes.isEmpty() || checkedIndex(outputs)<0 ? null : sizes.get(checkedIndex(outputs));
            boolean wasNative=prev!=null && checkedIndex(outputs)==0;
            int keepHeight=prev!=null ? prev[1] : -1;
            if (prev!=null) wanted[0]=wasNative ? "native" : prev[0]+"x"+prev[1];
            List<int[]> list=outputs(aspectOf(ASPECT_VALUES[Math.max(0,checkedIndex(aspects))],display),display);
            sizes.clear(); sizes.addAll(list);
            outputs.removeAllViews();
            int pick=-1;
            if ("native".equals(wanted[0]) && prev==null) pick=0;
            else if (prev==null || !wasNative) {
                // Saved value (or last pick) still offered: keep it; else the same height, nearest.
                int[] w=parseSize(wanted[0]);
                if (w!=null) { keepHeight=w[1]; for (int i=1;i<list.size();++i) if (list.get(i)[0]==w[0] && list.get(i)[1]==w[1]) pick=i; }
                if (pick<0 && keepHeight>0) { int best=Integer.MAX_VALUE; for (int i=1;i<list.size();++i) { int dd=Math.abs(list.get(i)[1]-keepHeight); if (dd<best) { best=dd; pick=i; } } }
            } else pick=0;
            if (pick<0) { for (int i=1;i<list.size();++i) if (list.get(i)[1]==OUTPUT_DEFAULT_HEIGHT) pick=i; }
            if (pick<0) pick=0;
            for (int i=0;i<list.size();++i) {
                int[] o=list.get(i);
                RadioButton b=new RadioButton(activity); b.setId(View.generateViewId()); b.setTextSize(15);
                b.setText(i==0 ? "Display native ("+o[0]+"×"+o[1]+")" : o[1]+"p ("+o[0]+"×"+o[1]+")");
                outputs.addView(b); if (i==pick) outputs.check(b.getId());
            }
        };
        aspects.setOnCheckedChangeListener((g,id) -> fillOutputs.run());
        fillOutputs.run();
        final Runnable outputHint=() -> {
            int[] o=sizes.get(Math.max(0,checkedIndex(outputs)));
            String text="Higher output looks sharper but costs more GPU time; the upscaler renders the scene smaller and fills it. "
                +"Outputs above 1080p use more memory. Applies at the next start.";
            if ((o[1]>1080 || o[0]>1920) && lowMemory)
                text+="\n\nThis device has under 12 GB of RAM: this output may run out of memory.";
            outputNote.setText(text);
        };
        box.addView(outputNote);
        heading(box,"Upscaling");
        final RadioGroup upscalers=choices(box,UPSCALER_NAMES,indexOf(UPSCALER_VALUES,get("upscaler","gsr2"),1));
        heading(box,"Render resolution");
        int preset=0;
        try { preset=Math.max(0,Math.min(PRESET_NAMES.length-1,Integer.parseInt(get("preset","3")))); } catch (NumberFormatException ignored) { preset=3; }
        final RadioGroup presets=choices(box,PRESET_NAMES,preset);
        // FSR 3.1 and Lossless Scaling frame generation: one at a time. Lossless Scaling is set in the
        // Frame generation menu and applies at once; while it is on this switch is off and locked.
        final boolean lossless=get("lsfg_multiplier","0").matches("[234]");
        final Switch frameGen=toggle(box,"FSR 3.1 frame generation",!lossless && "1".equals(get("frame_generation","0")));
        TextView frameGenNote=new TextView(activity); frameGenNote.setTextSize(13); frameGenNote.setAlpha(0.7f);
        frameGenNote.setText("Shows a generated frame between each two (about twice the frames on screen); "
            +"adds about half a frame of input delay. Best with a steady frame rate."
            +(lossless ? "\n\nLossless Scaling frame generation is on (Frame generation in the menu): turn it off there to use this."
                : ""));
        box.addView(frameGenNote);
        final TextView presetNote=new TextView(activity); presetNote.setTextSize(13); presetNote.setAlpha(0.7f);
        box.addView(presetNote);
        RadioGroup.OnCheckedChangeListener upscaling=(g,id) -> {
            int upscaler=checkedIndex(upscalers);
            int[] output=sizes.get(Math.max(0,checkedIndex(outputs)));
            boolean on=upscaler!=0;
            outputHint.run();
            ((RadioButton)upscalers.getChildAt(0)).setText("Off (render at "+output[0]+"×"+output[1]+")");
            for (int i=0;i<presets.getChildCount();++i) ((RadioButton)presets.getChildAt(i)).setText(presetName(output,i));
            for (int i=0;i<presets.getChildCount();++i) presets.getChildAt(i).setEnabled(on);
            frameGen.setEnabled(upscaler==FSR3 && !lossless);
            presetNote.setText(on ? "Lower is faster; the upscaler fills the screen." : "Without upscaling the game renders at the output resolution.");
        };
        upscalers.setOnCheckedChangeListener(upscaling); outputs.setOnCheckedChangeListener(upscaling);
        aspects.setOnCheckedChangeListener((g,id) -> { fillOutputs.run(); upscaling.onCheckedChanged(upscalers,0); });
        upscaling.onCheckedChanged(upscalers,0);

        heading(box,"Image");
        final Switch sharpen=toggle(box,"Sharpening","1".equals(get("sharpen","0")));
        final TextView sharpLabel=new TextView(activity); sharpLabel.setTextSize(14); box.addView(sharpLabel);
        final SeekBar sharpness=new SeekBar(activity); sharpness.setMax(100);
        float initial=0.5f;
        try { initial=Float.parseFloat(get("sharpness","0.5")); } catch (NumberFormatException ignored) {}
        sharpness.setProgress(Math.round(Math.max(0,Math.min(1,initial))*100));
        SeekBar.OnSeekBarChangeListener sharpText=new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar s,int p,boolean user) { sharpLabel.setText("Sharpness: "+p+"%"); }
            @Override public void onStartTrackingTouch(SeekBar s) {}
            @Override public void onStopTrackingTouch(SeekBar s) {}
        };
        sharpness.setOnSeekBarChangeListener(sharpText); sharpText.onProgressChanged(sharpness,sharpness.getProgress(),false);
        box.addView(sharpness);
        sharpen.setOnCheckedChangeListener((b,on) -> sharpness.setEnabled(on)); sharpness.setEnabled(sharpen.isChecked());
        final Switch fps=toggle(box,"Show FPS","1".equals(get("show_fps","0")));
        // HDR output (Lantern Engine S1-F92; run-bionic.sh: hdr_output=1 is BB_HDR=1 while the display reports HDR10).
        // Offered only on such a display; elsewhere it shows off, locked, and Apply leaves the saved value alone.
        final boolean hdrDisplay=hdr10Display(activity);
        final Switch hdr=toggle(box,"HDR output (HDR10, experimental)",hdrDisplay && "1".equals(get("hdr_output","0")));
        hdr.setEnabled(hdrDisplay);
        TextView hdrNote=new TextView(activity); hdrNote.setTextSize(13); hdrNote.setAlpha(0.7f);
        hdrNote.setText(hdrDisplay
            ? "Highlights (lamps, fire, the moon) brighter than white on this HDR screen; the rest looks as in SDR. "
              +"Not with Lossless Scaling frame generation (the game then stays SDR)."
            : "This screen does not report HDR10, or Android is older than 10.");
        box.addView(hdrNote);

        heading(box,"FPS limit");
        final RadioGroup fpsLimit=choices(box,FPS_NAMES,indexOf(FPS_VALUES,get("fps_limit","30"),0));
        TextView fpsNote=new TextView(activity); fpsNote.setTextSize(13); fpsNote.setAlpha(0.7f);
        fpsNote.setText("Hooks in the game's code give it each frame's real time, so it keeps its speed at any limit.");
        box.addView(fpsNote);
        final Switch speedFloor=toggle(box,"Keep game speed when FPS drops (down to 20 FPS)",!"30".equals(get("speed_floor","20")));
        TextView speedNote=new TextView(activity); speedNote.setTextSize(13); speedNote.setAlpha(0.7f);
        speedNote.setText("Below 30 FPS the game normally runs in slow motion; with this on, it keeps real time down to 20 FPS. "
            +"Turn off if physics or animations misbehave.");
        box.addView(speedNote);
        heading(box,"VSync");
        final Switch vsync=toggle(box,"VSync","1".equals(get("vsync","0")));
        TextView vsyncNote=new TextView(activity); vsyncNote.setTextSize(13); vsyncNote.setAlpha(0.7f);
        vsyncNote.setText("Every frame is shown for at least one screen refresh: smoother pacing, a little more latency. "
            +"Off: the newest frame is shown, frames finished within the same refresh are skipped.");
        box.addView(vsyncNote);
        // From Lantern Engine (run-bionic.sh: low_latency, fast_loading, vblank_pacing).
        heading(box,"Pacing");
        final Switch lowLatency=toggle(box,"Low latency","1".equals(get("low_latency","0")));
        TextView lowLatencyNote=new TextView(activity); lowLatencyNote.setTextSize(13); lowLatencyNote.setAlpha(0.7f);
        lowLatencyNote.setText("At most one frame waits to be shown: less input lag, a little less frame rate.");
        box.addView(lowLatencyNote);
        final Switch fastLoading=toggle(box,"Fast loading screens","1".equals(get("fast_loading","1")));
        TextView fastLoadingNote=new TextView(activity); fastLoadingNote.setTextSize(13); fastLoadingNote.setAlpha(0.7f);
        fastLoadingNote.setText("Loading screens run at 30 FPS: less heat, more CPU time for loading.");
        box.addView(fastLoadingNote);
        final Switch vblankPacing=toggle(box,"Lock frames to the screen's refresh (experimental)","1".equals(get("vblank_pacing","0")));
        TextView vblankNote=new TextView(activity); vblankNote.setTextSize(13); vblankNote.setAlpha(0.7f);
        vblankNote.setText("With an FPS limit that divides the screen's refresh rate, frames are timed to the screen's refreshes "
            +"(Android 10 or newer). Off if it makes pacing worse.");
        box.addView(vblankNote);

        heading(box,"CPU cores the game may use");
        final Switch[] cores=new Switch[CORE_NAMES.length];
        boolean[] allowed=parseCpus(get("thor_cpus",""),CORE_NAMES.length);
        for (int i=0;i<cores.length;++i) cores[i]=toggle(box,CORE_NAMES[i],allowed[i]);
        CompoundButton.OnCheckedChangeListener keepOne=(b,on) -> {
            if (on) return;
            for (Switch c:cores) if (c.isChecked()) return;
            b.setChecked(true); // at least one core
        };
        for (Switch c:cores) c.setOnCheckedChangeListener(keepOne);

        heading(box,"Game effects");
        final Switch[] effects=new Switch[EFFECTS.length];
        for (int i=0;i<EFFECTS.length;++i) effects[i]=toggle(box,EFFECTS[i][1],"1".equals(get(EFFECTS[i][0],EFFECTS[i][2])));

        heading(box,"Model detail");
        int lod=1;
        for (int i=0;i<LOD_VALUES.length;++i) if (LOD_VALUES[i].equals(get("model_lod","0"))) lod=i;
        final RadioGroup lods=choices(box,LOD_NAMES,lod);

        heading(box,"Model detail distance");
        final RadioGroup ranges=choices(box,RANGE_NAMES,indexOf(RANGE_VALUES,get("model_lod_range","100"),0));
        TextView rangeNote=new TextView(activity); rangeNote.setTextSize(13); rangeNote.setAlpha(0.7f);
        rangeNote.setText("Models switch to their simpler versions nearer the camera: faster, and unlike Lower/Lowest model detail "
            +"nothing near you changes (the ground stays under your feet, no part disappears).");
        box.addView(rangeNote);

        heading(box,"Shadow distance");
        int shadow=2;
        for (int i=0;i<SHADOW_VALUES.length;++i) if (Math.abs(floatOr(get("shadow_distance","1"),1f)-Float.parseFloat(SHADOW_VALUES[i]))<0.01f) shadow=i;
        final RadioGroup shadows=choices(box,SHADOW_NAMES,shadow);

        heading(box,"Texture quality");
        final RadioGroup textures=choices(box,TEXTURE_NAMES,indexOf(TEXTURE_VALUES,get("texture_quality","auto"),0));
        TextView textureNote=new TextView(activity); textureNote.setTextSize(13); textureNote.setAlpha(0.7f);
        textureNote.setText("Large textures leave out their biggest detail level: less memory and bandwidth, a little less sharpness up close. "
            +"Auto picks Half on phones with 12 GB of RAM or less.");
        box.addView(textureNote);

        heading(box,"Anisotropic filtering");
        final RadioGroup aniso=choices(box,ANISO_NAMES,indexOf(ANISO_VALUES,get("anisotropy","0"),0));
        TextView anisoNote=new TextView(activity); anisoNote.setTextSize(13); anisoNote.setAlpha(0.7f);
        anisoNote.setText("Sharper floors, stairs and walls seen at a slant. Higher costs more GPU time (texture bandwidth); "
            +"2x or 4x is a good trade on a phone. Applies at the next start.");
        box.addView(anisoNote);

        heading(box,"Picture, shadows and camera (Lantern Engine)");
        TextView lanternNote=new TextView(activity); lanternNote.setTextSize(13); lanternNote.setAlpha(0.7f);
        lanternNote.setText("These need the native code rebuilt with a Rebuild Tool that has their hook slots (Menu \u2192 Native CPU); "
            +"with older native code the game stays as it is. They apply at the next start.");
        box.addView(lanternNote);
        final RadioGroup[] lantern=new RadioGroup[LANTERN_CHOICES.length];
        for (int i=0;i<LANTERN_CHOICES.length;++i) {
            String[] row=LANTERN_CHOICES[i];
            TextView t=new TextView(activity); t.setText(row[1]); t.setTextSize(14); t.setPadding(0,dp(8),0,0); box.addView(t);
            String[] names=new String[row.length-3];
            for (int k=3;k<row.length;++k) names[k-3]=row[k].substring(row[k].indexOf('=')+1);
            lantern[i]=choices(box,names,lanternIndex(row,get(row[0],row[2])));
        }

        // ---- Advanced (collapsed): object motion, GSR 2 and FSR 3.1 options, the bug-report hotkey (ADV_TOGGLES, ADV_CHOICES) ----
        final TextView advHeader=heading(box,"Advanced  ▸");
        final LinearLayout adv=new LinearLayout(activity); adv.setOrientation(LinearLayout.VERTICAL);
        adv.setVisibility(View.GONE); box.addView(adv);
        advHeader.setOnClickListener(v -> {
            boolean open=adv.getVisibility()!=View.VISIBLE;
            adv.setVisibility(open ? View.VISIBLE : View.GONE);
            advHeader.setText("Advanced  "+(open ? "▾" : "▸"));
        });
        TextView advNote=new TextView(activity); advNote.setTextSize(13); advNote.setAlpha(0.7f);
        advNote.setText("For testing and fine-tuning; the defaults are the tested ones. Everything here applies at the "
            +"next start (Apply & restart). Options for one upscaler do nothing with the other.");
        adv.addView(advNote);
        final Switch[] advToggles=new Switch[ADV_TOGGLES.length];
        for (int i=0;i<ADV_TOGGLES.length;++i) {
            String[] row=ADV_TOGGLES[i];
            advToggles[i]=toggle(adv,row[1],"1".equals(get(row[0],row[2])));
            TextView d=new TextView(activity); d.setText(row[3]); d.setTextSize(13); d.setAlpha(0.7f); adv.addView(d);
        }
        final RadioGroup[] advChoices=new RadioGroup[ADV_CHOICES.length];
        for (int i=0;i<ADV_CHOICES.length;++i) {
            String[] row=ADV_CHOICES[i];
            TextView t=new TextView(activity); t.setText(row[1]); t.setTextSize(14); t.setPadding(0,dp(8),0,0); adv.addView(t);
            TextView d=new TextView(activity); d.setText(row[3]); d.setTextSize(13); d.setAlpha(0.7f); adv.addView(d);
            String[] names=new String[row.length-4];
            for (int k=4;k<row.length;++k) names[k-4]=row[k].substring(row[k].indexOf('=')+1);
            advChoices[i]=choices(adv,names,advIndex(row,get(row[0],row[2])));
        }
        android.widget.Button advReset=new android.widget.Button(activity); advReset.setAllCaps(false);
        advReset.setText("Advanced: back to the defaults");
        advReset.setOnClickListener(v -> {
            for (int i=0;i<ADV_TOGGLES.length;++i) advToggles[i].setChecked("1".equals(ADV_TOGGLES[i][2]));
            for (int i=0;i<ADV_CHOICES.length;++i) {
                int def=advIndex(ADV_CHOICES[i],ADV_CHOICES[i][2]);
                advChoices[i].check(advChoices[i].getChildAt(def).getId());
            }
        });
        adv.addView(advReset);

        // ---- the look presets' buttons (the choices above exist now) ----
        final java.util.function.Consumer<Map<String,String>> setLook=look -> {
            for (Map.Entry<String,String> e:look.entrySet()) {
                String key=e.getKey(), v=e.getValue();
                if (key.equals("output_res")) {
                    int pick=-1;
                    if (v.equals("native")) pick=0;
                    else {
                        int[] exact=parseSize(v);
                        int limit=OUTPUT_DEFAULT_HEIGHT;
                        if (exact!=null) limit=exact[1];
                        else if (v.matches("h\\d+")) limit=Integer.parseInt(v.substring(1));
                        for (int i=1;i<sizes.size();++i) if (exact!=null && sizes.get(i)[0]==exact[0] && sizes.get(i)[1]==exact[1]) pick=i;
                        if (pick<0) { // the largest output up to the limit, else the smallest
                            for (int i=1;i<sizes.size();++i) if (sizes.get(i)[1]<=limit && (pick<0 || sizes.get(i)[1]>sizes.get(pick)[1])) pick=i;
                            // outputs() drops the size equal to the display's own (entry 0), so a display whose
                            // height is within the limit (1080p screen, h1080) finds it only there.
                            if (!sizes.isEmpty() && sizes.get(0)[1]<=limit && (pick<0 || sizes.get(0)[1]>sizes.get(pick)[1])) pick=0;
                            for (int i=1;i<sizes.size();++i) if (pick<0 || (sizes.get(pick)[1]>limit && sizes.get(i)[1]<sizes.get(pick)[1])) pick=i;
                        }
                    }
                    if (pick>=0 && pick<outputs.getChildCount()) outputs.check(outputs.getChildAt(pick).getId());
                } else if (key.equals("upscaler")) upscalers.check(upscalers.getChildAt(indexOf(UPSCALER_VALUES,v,2)).getId());
                else if (key.equals("preset")) {
                    int i=3;
                    try { i=Math.max(0,Math.min(PRESET_NAMES.length-1,Integer.parseInt(v))); } catch (NumberFormatException ignored) {}
                    presets.check(presets.getChildAt(i).getId());
                } else if (key.equals("fps_limit")) fpsLimit.check(fpsLimit.getChildAt(indexOf(FPS_VALUES,v,0)).getId());
                else if (key.equals("model_lod")) lods.check(lods.getChildAt(indexOf(LOD_VALUES,v,1)).getId());
                else if (key.equals("model_lod_range")) ranges.check(ranges.getChildAt(indexOf(RANGE_VALUES,v,0)).getId());
                else if (key.equals("anisotropy")) aniso.check(aniso.getChildAt(indexOf(ANISO_VALUES,v,0)).getId());
                else if (key.equals("gpu_driver")) lookDriver[0]=v;
                else for (int i=0;i<EFFECTS.length;++i) if (EFFECTS[i][0].equals(key)) effects[i].setChecked("1".equals(v));
            }
        };
        for (final String[] look:LOOKS) {
            android.widget.Button b=new android.widget.Button(activity); b.setAllCaps(false); b.setText(look[0]);
            b.setOnClickListener(v -> {
                Map<String,String> m=new LinkedHashMap<>();
                for (int i=1;i<look.length;++i) { int eq=look[i].indexOf('='); m.put(look[i].substring(0,eq),look[i].substring(eq+1)); }
                lookDriver[0]=null; // Balanced, Quality and Original leave the driver as it is
                setLook.accept(m);
                lookChosen[0]=true; backChosen[0]=false;
                lookNote.setText(look[0]+" is filled in below: Apply & restart saves it.");
                if (look[0].equals("Potato")) potatoStep(modSwitches,modsLoaded[0]);
                else for (Map.Entry<String,Switch> e:modSwitches.entrySet()) // the other looks are without the Potatoborne mod
                    if (e.getKey().toLowerCase(Locale.ROOT).contains("potato")) e.getValue().setChecked(false);
            });
            looks.addView(b);
        }
        if (previousLooks().isFile()) {
            android.widget.Button back=new android.widget.Button(activity); back.setAllCaps(false); back.setText("Back to my settings");
            back.setOnClickListener(v -> {
                Map<String,String> m=new LinkedHashMap<>();
                try {
                    for (String line:SafeWrite.readLines(previousLooks())) {
                        int eq=line.indexOf('=');
                        if (eq>0 && !line.startsWith("#")) m.put(line.substring(0,eq).trim(),line.substring(eq+1).trim());
                    }
                } catch (Exception ex) { android.util.Log.e("Bloodborne","looks: "+ex); }
                lookDriver[0]=null;
                setLook.accept(m);
                lookChosen[0]=false; backChosen[0]=true;
                lookNote.setText("Your settings from before the first preset are filled in below: Apply & restart saves them.");
            });
            looks.addView(back);
        }

        ScrollView scroll=new ScrollView(activity); scroll.addView(box);
        new AlertDialog.Builder(activity).setTitle("Graphics settings").setView(scroll)
            .setNegativeButton("Cancel",null)
            .setPositiveButton("Apply & restart",(d,w) -> {
                Map<String,String> changed=new LinkedHashMap<>();
                int outIndex=Math.max(0,checkedIndex(outputs)); int[] out=sizes.get(outIndex);
                changed.put("aspect_ratio",ASPECT_VALUES[Math.max(0,checkedIndex(aspects))]);
                changed.put("output_res",outIndex==0 ? "native" : out[0]+"x"+out[1]);
                changed.put("upscaler",UPSCALER_VALUES[Math.max(0,checkedIndex(upscalers))]);
                changed.put("fps_limit",FPS_VALUES[Math.max(0,checkedIndex(fpsLimit))]);
                changed.put("frame_generation",frameGen.isChecked() && checkedIndex(upscalers)==FSR3 && !lossless ? "1" : "0");
                changed.put("speed_floor",speedFloor.isChecked() ? "20" : "30");
                changed.put("vsync",vsync.isChecked() ? "1" : "0");
                changed.put("low_latency",lowLatency.isChecked() ? "1" : "0");
                changed.put("fast_loading",fastLoading.isChecked() ? "1" : "0");
                changed.put("vblank_pacing",vblankPacing.isChecked() ? "1" : "0");
                changed.put("thor_cpus",cpuList(cores));
                changed.put("preset",String.valueOf(Math.max(0,checkedIndex(presets))));
                changed.put("sharpen",sharpen.isChecked() ? "1" : "0");
                changed.put("sharpness",String.format(Locale.ROOT,"%.2f",sharpness.getProgress()/100f));
                changed.put("show_fps",fps.isChecked() ? "1" : "0");
                if (hdrDisplay) changed.put("hdr_output",hdr.isChecked() ? "1" : "0");
                for (int i=0;i<EFFECTS.length;++i) changed.put(EFFECTS[i][0],effects[i].isChecked() ? "1" : "0");
                changed.put("model_lod",LOD_VALUES[Math.max(0,checkedIndex(lods))]);
                changed.put("model_lod_range",RANGE_VALUES[Math.max(0,checkedIndex(ranges))]);
                changed.put("shadow_distance",SHADOW_VALUES[Math.max(0,checkedIndex(shadows))]);
                changed.put("texture_quality",TEXTURE_VALUES[Math.max(0,checkedIndex(textures))]);
                changed.put("anisotropy",ANISO_VALUES[Math.max(0,checkedIndex(aniso))]);
                for (int i=0;i<LANTERN_CHOICES.length;++i) {
                    String[] row=LANTERN_CHOICES[i];
                    int pick=checkedIndex(lantern[i]);
                    changed.put(row[0],pick<0 ? row[2] : row[pick+3].substring(0,row[pick+3].indexOf('=')));
                }
                // Advanced: only keys that differ from the default or are in the file already.
                for (int i=0;i<ADV_TOGGLES.length;++i) {
                    String[] row=ADV_TOGGLES[i]; String v=advToggles[i].isChecked() ? "1" : "0";
                    if (values.containsKey(row[0]) || !v.equals(row[2])) changed.put(row[0],v);
                }
                for (int i=0;i<ADV_CHOICES.length;++i) {
                    String[] row=ADV_CHOICES[i]; int pick=checkedIndex(advChoices[i]);
                    String v=pick<0 ? row[2] : row[pick+4].substring(0,row[pick+4].indexOf('='));
                    if (values.containsKey(row[0]) || !v.equals(row[2])) changed.put(row[0],v);
                }
                if (lookDriver[0]!=null && (lookChosen[0] || backChosen[0])) changed.put("gpu_driver",lookDriver[0]);
                keepLooks(lookChosen[0],backChosen[0]);
                boolean modsChanged=modsLoaded[0] && saveModSwitches(modOrder,modUsable,modSwitches,modWas,changed);
                apply(changed,modsChanged);
            }).show();
    }

    /** Before a look is saved: the settings it changes, as they are now, go to looks-previous.ini unless it holds some
     *  already (the player's own, from before the first look). Going back removes it. */
    private void keepLooks(boolean look,boolean back) {
        File previous=previousLooks();
        if (back) { previous.delete(); return; }
        if (!look || previous.isFile()) return;
        List<String> out=new ArrayList<>();
        out.add("# The settings before a look preset was applied (Graphics settings: Back to my settings).");
        for (String key:LOOK_KEYS) {
            String fallback=key.equals("output_res") ? "1920x1080" : key.equals("upscaler") ? "gsr2" : key.equals("preset") ? "3"
                : key.equals("fps_limit") ? "30" : key.equals("model_lod") ? "0" : key.equals("model_lod_range") ? "100" : key.equals("anisotropy") ? "0"
                : key.equals("effect_ssr") ? "0" : key.equals("gpu_driver") ? "auto" : "1";
            out.add(key+"="+get(key,fallback));
        }
        try { SafeWrite.writeLines(previous,out); }
        catch (Exception ex) { android.util.Log.e("Bloodborne","looks: "+ex); }
    }

    private static float floatOr(String text,float fallback) {
        try { return Float.parseFloat(text); } catch (NumberFormatException e) { return fallback; }
    }

    /** Saves the changed keys and restarts the game when any differs from the file. */
    private void apply(Map<String,String> changed) { apply(changed,false); }
    /** forceRestart: something outside bbport.ini changed (the mod switches), so the game restarts although no key differs. */
    private void apply(Map<String,String> changed,boolean forceRestart) {
        boolean same=!forceRestart;
        // A key an older bbport.ini lacks counts as its default (speed_floor: 20, as run-bionic.sh reads it).
        // (language: 1, English US).
        for (Map.Entry<String,String> e:changed.entrySet()) {
            String old=values.get(e.getKey());
            if (old==null) old=e.getKey().equals("speed_floor") ? "20" : e.getKey().equals("language") ? "1"
                : e.getKey().equals("shadow_distance") ? "1.00" : MISSING.get(e.getKey());
            if (!e.getValue().equals(old)) same=false;
        }
        if (same) return;
        if (save(changed)) restart.run();
        else new AlertDialog.Builder(activity).setMessage("The settings could not be saved.").setPositiveButton("OK",null).show();
    }

    /** Game settings: the game's patches (applied when the game starts: Apply restarts it). */
    void showGame(boolean online) {
        load();
        LinearLayout box=new LinearLayout(activity); box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(24),dp(4),dp(24),dp(8));
        final Switch[] toggles=new Switch[GAME_PATCHES.length];
        for (int i=0;i<GAME_PATCHES.length;++i) {
            if (online && "skip_network_choice".equals(GAME_PATCHES[i][0])) {
                // Online play needs the title screen's online choice: the patch never applies (run-bionic.sh); the saved
                // choice stays in bbport.ini and applies again once online play is off.
                TextView title=new TextView(activity); title.setTextSize(16); title.setText(GAME_PATCHES[i][1]);
                box.addView(title);
                TextView off=new TextView(activity); off.setTextSize(16); off.setText("Off while playing online");
                off.setTextColor(0xffc6ad76); off.setPadding(0,dp(2),0,dp(6)); box.addView(off);
                continue;
            }
            toggles[i]=toggle(box,GAME_PATCHES[i][1],"1".equals(get(GAME_PATCHES[i][0],GAME_PATCHES[i][3])));
            TextView note=new TextView(activity); note.setTextSize(12); note.setAlpha(0.65f);
            note.setText(GAME_PATCHES[i][2]); note.setPadding(0,0,0,dp(6));
            box.addView(note);
        }
        heading(box,"Lamp2Lamp");
        final RadioGroup lamps=choices(box,LAMP2LAMP_NAMES,indexOf(LAMP2LAMP_VALUES,get("lamp2lamp","0"),0));
        TextView lampNote=new TextView(activity); lampNote.setTextSize(12); lampNote.setAlpha(0.65f);
        lampNote.setText("Lamp2Lamp by Disschorde (nexusmods.com/bloodborne/mods/455): lit lamps offer the other lamps of the same "
            +"headstone and the Hunter's Dream. With bosses, most boss lamps move to the front of their arena. Made from your "
            +"1.09 files with lamp2lamp.bin (and lamp2lamp-bosses.bin) from a Lantern Engine release, put in the mods folder. "
            +"The new lamp text is English only. Online, The Hunter's Dream matches you with players who use it too.");
        lampNote.setPadding(0,0,0,dp(6));
        box.addView(lampNote);
        heading(box,"Language");
        final RadioGroup langs=choices(box,LANG_NAMES,indexOf(LANG_VALUES,get("language","1"),0));
        TextView restartNote=new TextView(activity); restartNote.setTextSize(13); restartNote.setAlpha(0.7f);
        restartNote.setText("These are patches to the game, and its language: Apply restarts it (unsaved progress is lost).");
        restartNote.setPadding(0,dp(8),0,0);
        box.addView(restartNote);
        ScrollView scroll=new ScrollView(activity); scroll.addView(box);
        new AlertDialog.Builder(activity).setTitle("Game settings").setView(scroll)
            .setNegativeButton("Cancel",null)
            .setPositiveButton("Apply",(d,w) -> {
                Map<String,String> changed=new LinkedHashMap<>();
                for (int i=0;i<GAME_PATCHES.length;++i)
                    if (toggles[i]!=null) changed.put(GAME_PATCHES[i][0],toggles[i].isChecked() ? "1" : "0");
                changed.put("lamp2lamp",LAMP2LAMP_VALUES[Math.max(0,checkedIndex(lamps))]);
                changed.put("language",LANG_VALUES[Math.max(0,checkedIndex(langs))]);
                apply(changed);
            }).show();
    }

    /** Cheats (applied when the game starts: Apply restarts it). */
    void showCheats(boolean online) {
        load();
        LinearLayout box=new LinearLayout(activity); box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(24),dp(4),dp(24),dp(8));
        if (online) {
            // Online play: the game starts with the cheats off (run-bionic.sh) and they cannot be turned on; the saved choice
            // stays in bbport.ini and applies again once online play is off.
            TextView off=new TextView(activity); off.setTextSize(16); off.setText("Off while playing online");
            off.setTextColor(0xffc6ad76); off.setPadding(0,dp(8),0,dp(8)); box.addView(off);
            TextView why=new TextView(activity); why.setTextSize(13); why.setAlpha(0.75f);
            why.setText("Cheats would change the game for the other hunters too, so they are switched off while Online is on. "
                +"Your choice is kept and comes back when you turn Online off (Menu \u2192 Online).");
            box.addView(why);
            new AlertDialog.Builder(activity).setTitle("Cheats").setView(box).setPositiveButton("Close",null).show();
            return;
        }
        final Switch[] toggles=new Switch[CHEATS.length];
        for (int i=0;i<CHEATS.length;++i) {
            toggles[i]=toggle(box,CHEATS[i][1],"1".equals(get(CHEATS[i][0],CHEATS[i][3])));
            TextView note=new TextView(activity); note.setTextSize(12); note.setAlpha(0.65f);
            note.setText(CHEATS[i][2]); note.setPadding(0,0,0,dp(6));
            box.addView(note);
        }
        TextView restartNote=new TextView(activity); restartNote.setTextSize(13); restartNote.setAlpha(0.7f);
        restartNote.setText("For Bloodborne 1.09 offline play. They switch at once, while you play.");
        restartNote.setPadding(0,dp(8),0,0);
        box.addView(restartNote);
        ScrollView scroll=new ScrollView(activity); scroll.addView(box);
        new AlertDialog.Builder(activity).setTitle("Cheats").setView(scroll)
            .setNegativeButton("Cancel",null)
            .setPositiveButton("Apply",(d,w) -> {
                Map<String,String> changed=new LinkedHashMap<>();
                for (int i=0;i<CHEATS.length;++i) changed.put(CHEATS[i][0],toggles[i].isChecked() ? "1" : "0");
                // The running game follows cheats.state (probe.c reads it): no restart.
                boolean ok=save(changed) && writeCheatState(new File(file.getParentFile(),"cheats.state"),
                    toggles[0].isChecked(),toggles[1].isChecked(),toggles[2].isChecked());
                android.widget.Toast.makeText(activity,ok ? "Cheats applied" : "The cheats could not be saved",
                    android.widget.Toast.LENGTH_SHORT).show();
            }).show();
    }

    /** "100": infinite health on, items off, keep echoes off (run-bionic.sh's BB_CHEATS_FILE), written whole and synced,
     *  then renamed. */
    private static boolean writeCheatState(File state,boolean health,boolean items,boolean echoes) {
        try { SafeWrite.write(state,(health ? "1" : "0")+(items ? "1" : "0")+(echoes ? "1" : "0")+"\n"); }
        catch (Exception ex) { android.util.Log.e("Bloodborne","cheats: "+ex); return false; }
        return true;
    }
}
