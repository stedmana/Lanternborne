package com.ducvd89.bloodborne;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.Context;
import android.content.pm.PackageInfo;
import android.os.Build;
import android.util.DisplayMetrics;
import android.view.Display;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.TreeSet;
import java.util.concurrent.TimeUnit;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** The "Report a problem" zip: what a maintainer needs to read a GitHub issue (device, settings, the game's last two
 *  logs, this app's logcat, the shaders the driver rejected, battery/heat and Android's record of the app's last exits).
 *  Never saves, game files, Lossless.dll or Steam data.
 *  Blocks: runs off the UI thread. The zip is built in the app's own reports folder (shared through
 *  {@link ReportProvider}) and copied to Download when that can be written. */
final class LogReport {
    /** What MainActivity knows and this class does not. */
    static final class Facts {
        String gameFolder;      // last component of the game folder, null when none is chosen
        boolean ebootFound;
        String modsLine;        // "off" / "2 of 3 enabled"
        String driverLine;      // "system" or the driver's name and version
        boolean losslessDll;
    }
    static final class Result {
        File zip;               // in the app's reports folder (always); shared from here
        File saved;             // the copy in Download, or null
        String saveProblem;     // why there is no copy in Download
        String summary;         // report.txt's device lines, for the issue text
    }

    static final long LOG_CAP=8L<<20, LOGCAT_CAP=4L<<20, SHADER_CAP=5L<<20;
    /** A line carrying a secret: never copied to the report. */
    private static final Pattern SECRET_LINE=Pattern.compile("(?i)(token|passw(or)?d|cookie|secret|steam_?guard|refresh_?key)\\s*[=:]");
    private static final Pattern SECRET_KEY=Pattern.compile("(?i)token|password|key|cookie|steam");
    static final String PREFIX="Bloodborne-logs-";
    private LogReport() {}

    /** The folder of the shared zip (files/reports). */
    static File reportsDir(Context c) { return new File(c.getFilesDir(),"reports"); }

    static Result build(Activity activity,File base,Facts facts,File downloads) throws IOException {
        return build(activity,base,facts,downloads,PREFIX,null,null);
    }
    /** An extra file of a report (the bug-report hotkey's screenshot, frame times and mark): put as it is, under `name`. */
    static final class Extra {
        final String name; final byte[] data;
        Extra(String name,byte[] data) { this.name=name; this.data=data; }
    }
    /** The report with another file name prefix ("Bloodborne-bug-"), `extras` added and `note` at the top of report.txt.
     *  The same logs, filters (no saves, game files or secrets) and Download copy as the problem report. */
    static Result build(Activity activity,File base,Facts facts,File downloads,String prefix,List<Extra> extras,String note)
            throws IOException {
        Date now=new Date();
        String stamp=new SimpleDateFormat("yyyyMMdd-HHmmss",Locale.ROOT).format(now);
        File dir=reportsDir(activity);
        FsUtil.deleteTree(dir); // only the latest report is kept
        if (!dir.mkdirs() && !dir.isDirectory()) throw new IOException("Cannot create "+dir);
        Result result=new Result();
        result.zip=new File(dir,prefix+stamp+".zip");
        int[] removed={0};
        GpuFamily chip=GpuFamily.detect(base.getPath());
        StringBuilder summary=new StringBuilder();
        try (ZipOutputStream zip=new ZipOutputStream(new java.io.BufferedOutputStream(Files.newOutputStream(result.zip.toPath())))) {
            zip.setLevel(6);
            // The logs first (they are the part that can fail), the report last (it counts what was left out).
            String logcatNote=logcat(zip,removed);
            tail(zip,new File(base,"logs/android-game.log"),"android-game.log",LOG_CAP,removed);
            tail(zip,new File(base,"logs/android-game.prev.log"),"android-game.prev.log",LOG_CAP,removed);
            tail(zip,new File(base,"logs/aot-build.log"),"aot-build.log",LOG_CAP,removed); // building the native code on the phone (AotBuildService)
            tail(zip,new File(base,"logs/aot-compile.txt"),"aot-compile.txt",LOG_CAP,removed); // the tool's compile.txt of the last run
            tail(zip,AtlasDoorLog.file(base),"atlas-doors.log",LOG_CAP,removed); // the map's door-flag calibration log (Atlas, Debug), when it was on
            String settings=settings(zip,new File(base,"bbport.ini"));
            String shaders=shaders(zip,new File(base,"logs/failed-shaders"));
            if (extras!=null) for (Extra e:extras) put(zip,e.name,e.data);
            summary.append(deviceLines(activity,facts,chip,base));
            StringBuilder text=new StringBuilder();
            if (note!=null) text.append(note).append('\n');
            text.append(summary);
            text.append(healthLines(activity));
            text.append("Settings: ").append(settings).append('\n');
            text.append("Logcat: ").append(logcatNote).append('\n');
            text.append("Failed shaders: ").append(shaders).append('\n');
            if (removed[0]>0) text.append("Log lines left out as possible secrets: ").append(removed[0]).append('\n');
            text.append("Report time: ").append(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss Z",Locale.ROOT).format(now)).append('\n');
            put(zip,"report.txt",text.toString().getBytes(StandardCharsets.UTF_8));
        } catch (IOException | RuntimeException e) {
            result.zip.delete(); throw e;
        }
        result.summary=summary.toString();
        // Download copy, when storage can be written (the share button works without it).
        try {
            if (downloads==null) throw new IOException("no Download folder");
            if (!downloads.isDirectory() && !downloads.mkdirs()) throw new IOException("Cannot create "+downloads);
            File dest=new File(downloads,result.zip.getName());
            for (int n=2; dest.exists(); n++) dest=new File(downloads,prefix+stamp+"-"+n+".zip");
            Files.copy(result.zip.toPath(),dest.toPath());
            result.saved=dest;
        } catch (IOException | RuntimeException e) {
            android.util.Log.w("Bloodborne","report: Download copy: "+e);
            result.saveProblem=e.getMessage()==null ? e.toString() : e.getMessage();
        }
        return result;
    }

    // ---- report.txt ----
    private static String deviceLines(Activity a,Facts f,GpuFamily chip,File base) {
        StringBuilder s=new StringBuilder();
        try {
            PackageInfo p=a.getPackageManager().getPackageInfo(a.getPackageName(),0);
            line(s,"App",p.versionName+" ("+p.getLongVersionCode()+")");
        } catch (Exception e) { line(s,"App","unknown ("+e+")"); }
        line(s,"Device",Build.MANUFACTURER+" "+Build.MODEL+(Build.VERSION.SDK_INT>=31 && !Build.SOC_MODEL.isEmpty() && !"unknown".equals(Build.SOC_MODEL)
            ? ", SoC "+Build.SOC_MANUFACTURER+" "+Build.SOC_MODEL : ""));
        line(s,"Android","Android "+Build.VERSION.RELEASE+" (API "+Build.VERSION.SDK_INT+"), build "+Build.DISPLAY);
        line(s,"ABI",String.join(", ",Build.SUPPORTED_ABIS));
        try {
            ActivityManager.MemoryInfo m=new ActivityManager.MemoryInfo();
            ((ActivityManager)a.getSystemService(Context.ACTIVITY_SERVICE)).getMemoryInfo(m);
            line(s,"RAM",String.format(Locale.ROOT,"%.1f GB total",m.totalMem/1073741824.0));
        } catch (Exception e) { line(s,"RAM","unknown"); }
        try {
            Display d=a.getWindowManager().getDefaultDisplay();
            DisplayMetrics metrics=new DisplayMetrics(); d.getRealMetrics(metrics);
            TreeSet<String> rates=new TreeSet<>();
            for (Display.Mode m:d.getSupportedModes()) rates.add(String.format(Locale.ROOT,"%.0f",m.getRefreshRate()));
            List<String> sorted=new ArrayList<>(rates);
            java.util.Collections.sort(sorted,(x,y) -> Integer.compare(Integer.parseInt(x),Integer.parseInt(y)));
            line(s,"Display",metrics.widthPixels+"x"+metrics.heightPixels+" at "+String.format(Locale.ROOT,"%.1f",d.getRefreshRate())
                +" Hz, supported "+String.join("/",sorted)+" Hz");
        } catch (Exception e) { line(s,"Display","unknown"); }
        line(s,"GPU",chip.describe());
        line(s,"GPU driver",f.driverLine);
        line(s,"Game folder",f.gameFolder==null ? "not chosen" : f.gameFolder+(f.ebootFound ? " (eboot.bin found)" : " (no eboot.bin)"));
        try { // the installed native code: the app's ABI and the library's tool, ABI and time (the file names no folder)
            NativeCpu.State st=NativeCpu.state(base,NativeCpu.deviceImageHash(base,false),null,null);
            String bundled=RecompAssets.catalogHash(a);
            line(s,"Native code","app ABI "+NativeCpu.ABI_VERSION+"; "+(st.info!=null ? st.info.tool+", ABI "+st.info.abiVersion+", made "+st.info.created
                +", "+catalogNote(st.info.catalogHash,bundled)
                : st.installed ? "installed but unusable ("+st.problem+")" : "not installed"));
        } catch (Exception e) { line(s,"Native code","unknown"); }
        line(s,"Mods",f.modsLine);
        line(s,"Lossless.dll",f.losslessDll ? "present" : "not present");
        try { line(s,"Online",new OnlineSettings(a).summary()); } // the pool only: never the account, password or token
        catch (Exception e) { line(s,"Online","unknown"); }
        // The online session's last state (net-status.txt of the last online game), without the account name.
        try {
            OnlineSettings online=new OnlineSettings(a);
            File status=OnlineStatus.file(base);
            line(s,"Online status",OnlineStatus.forReport(status.isFile() ? OnlineStatus.read(status) : null,online.npid(),online.thdOnlineId()));
        } catch (Exception e) { line(s,"Online status","unknown"); }
        return s.toString();
    }
    private static void line(StringBuilder s,String key,String value) { s.append(key).append(": ").append(value).append('\n'); }

    /** "catalog 6302e7d65402dd96 (this app's)": whether the library has the hook sites this app's fixes need. */
    static String catalogNote(String library,String bundled) {
        if (library==null || library.isEmpty()) return "no catalog hash (an older Rebuild Tool: the Lantern fixes that need hook slots are off)";
        if (bundled==null || bundled.isEmpty()) return "catalog "+library;
        return "catalog "+library+(library.equalsIgnoreCase(bundled) ? " (this app's)"
            : " (this app's is "+bundled+": a rebuild adds the hook slots the app's fixes need)");
    }

    /** report.txt only (not the issue text): battery, heat, power saving, and Android's record of how this app's
     *  recent processes ended (the low memory killer, crashes, force stops), which a log that just stops cannot say. */
    private static String healthLines(Activity a) {
        StringBuilder s=new StringBuilder();
        try {
            android.content.Intent b=a.registerReceiver(null,new android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED));
            if (b!=null) {
                int level=b.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL,-1), scale=b.getIntExtra(android.os.BatteryManager.EXTRA_SCALE,100);
                int plugged=b.getIntExtra(android.os.BatteryManager.EXTRA_PLUGGED,0), temp=b.getIntExtra(android.os.BatteryManager.EXTRA_TEMPERATURE,Integer.MIN_VALUE);
                line(s,"Battery",(level>=0 && scale>0 ? (level*100/scale)+" %" : "unknown")
                    +(plugged!=0 ? ", charger connected" : ", on battery")
                    +(temp!=Integer.MIN_VALUE ? String.format(Locale.ROOT,", %.1f °C",temp/10.0) : ""));
            }
        } catch (Exception e) { line(s,"Battery","unknown"); }
        try {
            android.os.PowerManager pm=(android.os.PowerManager)a.getSystemService(Context.POWER_SERVICE);
            StringBuilder p=new StringBuilder(pm.isPowerSaveMode() ? "battery saver ON" : "battery saver off");
            if (Build.VERSION.SDK_INT>=29) p.append(", thermal status ").append(thermalName(pm.getCurrentThermalStatus()));
            if (Build.VERSION.SDK_INT>=30) {
                float head=pm.getThermalHeadroom(0);
                if (!Float.isNaN(head)) p.append(String.format(Locale.ROOT,", thermal headroom %.2f (1.0 = throttling starts)",head));
            }
            line(s,"Power",p.toString());
        } catch (Exception e) { line(s,"Power","unknown"); }
        if (Build.VERSION.SDK_INT>=30) {
            try {
                ActivityManager am=(ActivityManager)a.getSystemService(Context.ACTIVITY_SERVICE);
                List<android.app.ApplicationExitInfo> exits=am.getHistoricalProcessExitReasons(a.getPackageName(),0,5);
                SimpleDateFormat f=new SimpleDateFormat("yyyy-MM-dd HH:mm:ss",Locale.ROOT);
                s.append("Last app exits (Android's record, newest first):").append(exits.isEmpty() ? " none\n" : "\n");
                for (android.app.ApplicationExitInfo e:exits) {
                    s.append("  ").append(f.format(new Date(e.getTimestamp()))).append(' ').append(exitReason(e.getReason()))
                        .append(", status ").append(e.getStatus())
                        .append(String.format(Locale.ROOT,", memory %d MB (pss) / %d MB (rss)",e.getPss()>>10,e.getRss()>>10))
                        .append(", ").append(importanceName(e.getImportance()));
                    if (e.getDescription()!=null) s.append(" — ").append(e.getDescription());
                    s.append('\n');
                }
            } catch (Exception e) { line(s,"Last app exits","unknown ("+e+")"); }
        } else line(s,"Last app exits","not recorded before Android 11");
        return s.toString();
    }
    static String exitReason(int r) {
        switch (r) {
            case 1: return "EXIT_SELF"; case 2: return "SIGNALED"; case 3: return "LOW_MEMORY (Android's low memory killer)";
            case 4: return "CRASH (Java)"; case 5: return "CRASH_NATIVE"; case 6: return "ANR (not responding)";
            case 7: return "INITIALIZATION_FAILURE"; case 8: return "PERMISSION_CHANGE"; case 9: return "EXCESSIVE_RESOURCE_USAGE";
            case 10: return "USER_REQUESTED (force stop or update)"; case 11: return "USER_STOPPED"; case 12: return "DEPENDENCY_DIED";
            case 13: return "OTHER"; case 14: return "FREEZER"; case 15: return "PACKAGE_STATE_CHANGE"; case 16: return "PACKAGE_UPDATED";
            default: return "UNKNOWN ("+r+")";
        }
    }
    static String thermalName(int t) {
        switch (t) {
            case 0: return "none"; case 1: return "light"; case 2: return "moderate"; case 3: return "severe";
            case 4: return "critical"; case 5: return "emergency"; case 6: return "shutdown";
            default: return "unknown ("+t+")";
        }
    }
    private static String importanceName(int i) {
        if (i<=100) return "in the foreground";
        if (i<=200) return "visible";
        if (i<=230) return "perceptible";
        if (i<=300) return "a service";
        return "in the background (importance "+i+")";
    }

    /** kgsl-chip-id's first line (e.g. "0x44050001 ..."), or null when the GPU cannot be read. Blocks up to 5 s. */
    static String chipId(String base) {
        try {
            ProcessBuilder b=new ProcessBuilder(base+"/bionic/bin/kgsl-chip-id").redirectErrorStream(true);
            b.environment().remove("LD_LIBRARY_PATH"); b.environment().remove("LD_PRELOAD");
            Process p=b.start();
            try {
                if (!p.waitFor(5,TimeUnit.SECONDS)) return null;
                String line=new BufferedReader(new InputStreamReader(p.getInputStream())).readLine();
                if (line==null || !line.trim().startsWith("0x")) return null;
                return line.trim();
            } finally { p.destroyForcibly(); }
        } catch (Exception ex) {
            android.util.Log.w("Bloodborne","GPU detection: "+ex);
            return null;
        }
    }

    // ---- bbport.ini ----
    /** Copies the settings without secret-looking keys. Returns the line for report.txt. */
    private static String settings(ZipOutputStream zip,File ini) throws IOException {
        if (!ini.isFile()) return "no bbport.ini";
        StringBuilder out=new StringBuilder(); int skipped=0;
        try (BufferedReader r=new BufferedReader(new InputStreamReader(new FileInputStream(ini),StandardCharsets.UTF_8))) {
            for (String line; (line=r.readLine())!=null;) {
                int eq=line.indexOf('=');
                if (eq>=0 && SECRET_KEY.matcher(line.substring(0,eq)).find()) { ++skipped; continue; }
                out.append(line).append('\n');
            }
        }
        put(zip,"bbport.ini",out.toString().getBytes(StandardCharsets.UTF_8));
        return "bbport.ini"+(skipped>0 ? " ("+skipped+" lines with secret-looking keys left out)" : "");
    }

    // ---- the game logs ----
    /** Adds the last `cap` bytes of a log (whole lines), a note first when the start was cut. A missing log is skipped. */
    private static void tail(ZipOutputStream zip,File file,String name,long cap,int[] removed) throws IOException {
        if (!file.isFile()) return;
        long size=file.length();
        zip.putNextEntry(new ZipEntry(name));
        Writer w=new OutputStreamWriter(zip,StandardCharsets.UTF_8);
        try (FileInputStream in=new FileInputStream(file)) {
            if (size>cap) {
                long skip=size-cap;
                while (skip>0) { long n=in.skip(skip); if (n<=0) break; skip-=n; }
                for (int c; (c=in.read())>=0 && c!='\n';) {} // the cut line
                w.write("[Cut: only the last "+(cap>>20)+" MB of this "+(size>>20)+" MB log is kept]\n");
            }
            copyLines(new BufferedReader(new InputStreamReader(in,StandardCharsets.UTF_8)),w,removed);
        }
        w.flush(); zip.closeEntry();
    }
    private static void copyLines(BufferedReader r,Writer w,int[] removed) throws IOException {
        for (String line; (line=r.readLine())!=null;) {
            if (SECRET_LINE.matcher(line).find()) { ++removed[0]; w.write("[line left out: looks like a secret]\n"); }
            else { w.write(LogScrub.line(OnlineSettings.scrub(line))); w.write('\n'); } // the online account's password and token, if one got in
        }
    }

    // ---- logcat ----
    /** This app's logcat (the game process runs under the same uid, so it is in it). Returns the line for report.txt. */
    private static String logcat(ZipOutputStream zip,int[] removed) throws IOException {
        String note; ArrayDeque<String> lines=new ArrayDeque<>(); long bytes=0; boolean cut=false;
        Process p=null;
        try {
            // Without READ_LOGS Android shows an app only its own uid's lines: this app and the game process.
            p=new ProcessBuilder("logcat","-d","-v","threadtime").redirectErrorStream(true).start();
            try (BufferedReader r=new BufferedReader(new InputStreamReader(p.getInputStream(),StandardCharsets.UTF_8))) {
                for (String line; (line=r.readLine())!=null;) {
                    if (SECRET_LINE.matcher(line).find()) { ++removed[0]; continue; }
                    line=LogScrub.line(OnlineSettings.scrub(line)); // paths, addresses, URLs, save ids
                    lines.addLast(line); bytes+=line.length()+1;
                    while (bytes>LOGCAT_CAP && lines.size()>1) { bytes-=lines.pollFirst().length()+1; cut=true; }
                }
            }
            if (!p.waitFor(5,TimeUnit.SECONDS)) throw new IOException("logcat did not finish");
            if (p.exitValue()!=0 && lines.isEmpty()) throw new IOException("logcat exited with "+p.exitValue());
            note="logcat.txt, "+lines.size()+" lines"+(cut ? " (cut to the last 4 MB)" : "");
        } catch (Exception e) {
            android.util.Log.w("Bloodborne","report: logcat: "+e);
            note="could not be read ("+e+")";
            lines.clear(); lines.add("logcat could not be read: "+e); cut=false;
        } finally { if (p!=null) p.destroyForcibly(); }
        zip.putNextEntry(new ZipEntry("logcat.txt"));
        Writer w=new OutputStreamWriter(zip,StandardCharsets.UTF_8);
        if (cut) w.write("[Cut: only the last 4 MB of logcat is kept]\n");
        for (String line:lines) { w.write(line); w.write('\n'); }
        w.flush(); zip.closeEntry();
        return note;
    }

    // ---- the shaders the driver rejected ----
    private static String shaders(ZipOutputStream zip,File dir) throws IOException {
        if (!dir.isDirectory()) return "none";
        List<File> files=new ArrayList<>(); long[] total={0};
        walk(dir,files,total);
        if (files.isEmpty()) return "none";
        if (total[0]<=SHADER_CAP) {
            for (File f:files) {
                zip.putNextEntry(new ZipEntry("failed-shaders/"+rel(dir,f)));
                try (InputStream in=new FileInputStream(f)) { copy(in,zip); } catch (IOException e) { /* a file vanished: keep the entry */ }
                zip.closeEntry();
            }
            return files.size()+" files, "+(total[0]/1024)+" KB (included)";
        }
        StringBuilder list=new StringBuilder("Too large to include ("+(total[0]>>20)+" MB); names and sizes:\n");
        int n=0;
        for (File f:files) { if (++n>2000) { list.append("...\n"); break; } list.append(rel(dir,f)).append(' ').append(f.length()).append('\n'); }
        put(zip,"failed-shaders/listing.txt",list.toString().getBytes(StandardCharsets.UTF_8));
        return files.size()+" files, "+(total[0]>>20)+" MB (listing only)";
    }
    private static void walk(File dir,List<File> out,long[] total) {
        File[] children=dir.listFiles();
        if (children==null) return;
        java.util.Arrays.sort(children);
        for (File c:children) {
            if (Files.isSymbolicLink(c.toPath())) continue;
            if (c.isDirectory()) walk(c,out,total); else if (c.isFile()) { out.add(c); total[0]+=c.length(); }
        }
    }
    private static String rel(File root,File f) { return f.getPath().substring(root.getPath().length()+1); }

    private static void put(ZipOutputStream zip,String name,byte[] data) throws IOException {
        zip.putNextEntry(new ZipEntry(name)); zip.write(data); zip.closeEntry();
    }
    private static void copy(InputStream in,OutputStream out) throws IOException {
        byte[] buf=new byte[64*1024];
        for (int n; (n=in.read(buf))>=0;) out.write(buf,0,n);
    }
}
