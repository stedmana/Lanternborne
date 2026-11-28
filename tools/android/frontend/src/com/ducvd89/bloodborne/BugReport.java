package com.ducvd89.bloodborne;

import android.app.Activity;
import android.graphics.Bitmap;
import android.os.FileObserver;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executor;

/** The bug-report hotkey: Touchpad (Select) + L3 held for a second in game ({@link PadBridge}), or the in-game menu's
 *  "Save a bug report" button. The game (gpu/shim/bbport_bug_report.cpp, through the pad file's bugmark= token) marks
 *  its log ("BUG MARK #n ..."), writes the last minute of frame times and the next shown frame to bbport/logs and then
 *  logs/bug-N.ready; this class watches for that file and builds Bloodborne-bug-&lt;time&gt;.zip: the problem report's
 *  contents ({@link LogReport}: logs, settings, device; no saves, game files or secrets) plus screenshot.png,
 *  frames.csv and bug.txt, saved to Download with the report's fallbacks. Setting bug_hotkey=0 turns the hotkey off;
 *  BB_BUG_HOTKEY=0 for the game turns off its half (it then answers bug-N.off). Nothing runs on the UI thread but a
 *  few lines; the game's side never waits for storage. */
final class BugReport {
    interface Host {
        Executor worker();
        void post(Runnable r);
        File base();                 // bbport
        File downloads();            // null: no storage access
        LogReport.Facts facts();     // blocks
        PadBridge pad();
        void toast(String message);
        Activity activity();
    }
    /** The game answers within this, else the report is made without its part. */
    private static final long ANSWER_MS=8000;

    private final Host host;
    private final File logs;
    private FileObserver observer;
    private long lastMark;           // the last mark asked for (Unix seconds, growing)
    private long pending;            // the mark waiting for its answer, 0: none
    private final Map<Long,Boolean> handled=new LinkedHashMap<>();

    BugReport(Host host) { this.host=host; logs=new File(host.base(),"logs"); }

    /** The game's logs folder is watched while it may answer (call when the game starts; idempotent). */
    void watch() {
        if (observer!=null) return;
        if (!logs.isDirectory() && !logs.mkdirs()) return;
        observer=new FileObserver(logs.getPath(),FileObserver.MOVED_TO | FileObserver.CLOSE_WRITE) {
            @Override public void onEvent(int event,String path) {
                if (path==null || !path.startsWith("bug-")) return;
                final boolean ready=path.endsWith(".ready"), off=path.endsWith(".off");
                if (!ready && !off) return;
                final long mark=parseMark(path);
                if (mark>0) host.post(() -> answered(mark,ready));
            }
        };
        observer.startWatching();
    }
    void stop() { if (observer!=null) { observer.stopWatching(); observer=null; } }

    /** The hotkey was held (main thread). */
    void hotkey() {
        if (pending!=0) { host.toast("A bug report is already being saved"); return; }
        watch();
        long mark=Math.max(lastMark+1,System.currentTimeMillis()/1000);
        lastMark=mark; pending=mark;
        host.pad().bugMark(mark,atlasBlock(host.base()));
        host.toast("Saving a bug report…");
        final long asked=mark;
        new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(() -> {
            if (pending==asked) { // the game did not answer (stopped, hung, or an older libbbgpu): logs only
                pending=0; host.pad().bugMarkDone();
                build(asked,null,"The game did not answer the bug mark within "+(ANSWER_MS/1000)+" s: logs only.");
            }
        },ANSWER_MS);
    }

    /** bug-N.ready or bug-N.off (main thread). Marks from the in-game menu arrive here unasked. */
    private void answered(long mark,boolean ready) {
        if (handled.containsKey(mark)) return;
        handled.put(mark,true);
        if (handled.size()>32) handled.remove(handled.keySet().iterator().next());
        if (pending==mark) { pending=0; host.pad().bugMarkDone(); }
        lastMark=Math.max(lastMark,mark);
        if (!ready) { host.toast("Bug report hotkey is off for the game (BB_BUG_HOTKEY=0)"); return; }
        build(mark,new File(logs,"bug-"+mark+".ready"),null);
    }

    private void build(final long mark,final File ready,final String problem) {
        host.worker().execute(() -> {
            String message;
            try {
                List<LogReport.Extra> extras=new ArrayList<>();
                StringBuilder note=new StringBuilder("Bug report (hotkey or in-game menu), mark #").append(mark).append('\n');
                if (problem!=null) note.append(problem).append('\n');
                Map<String,String> info=ready!=null ? readInfo(ready) : new LinkedHashMap<>();
                for (Map.Entry<String,String> e:info.entrySet()) {
                    if (e.getKey().equals("frames") || e.getKey().equals("screen")) continue; // device paths
                    note.append("Mark ").append(e.getKey()).append(": ").append(e.getValue()).append('\n');
                }
                File frames=new File(logs,"bug-"+mark+"-frames.csv");
                if (frames.isFile()) extras.add(new LogReport.Extra("frames.csv",Files.readAllBytes(frames.toPath())));
                String screen=info.get("screen");
                if (screen!=null && !screen.equals("none")) {
                    byte[] png=toPng(new File(screen));
                    if (png!=null) extras.add(new LogReport.Extra("screenshot.png",png));
                    else note.append("Screenshot: could not be read\n");
                }
                extras.add(new LogReport.Extra("bug.txt",note.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8)));
                LogReport.Result r=LogReport.build(host.activity(),host.base(),host.facts(),host.downloads(),
                    "Bloodborne-bug-",extras,note.toString());
                // Without storage access the zip stays in the app's own folder (files/reports, the latest one only); a
                // debuggable build gives it to adb: adb exec-out run-as <package> cat files/reports/<name> > <name>
                message=r.saved!=null ? "Bug report saved: Download/"+r.saved.getName()
                    : "Bug report saved in the app only, not in Download (no storage access): files/reports/"+r.zip.getName()
                      +". Allow storage access for Download.";
            } catch (Exception ex) {
                android.util.Log.e("Bloodborne","bug report: "+ex);
                message="Bug report failed: "+ex.getMessage();
            }
            cleanup(mark);
            final String shown=message;
            host.post(() -> host.toast(shown));
        });
    }

    /** The game's files of a mark: in the zip by now (the raw screenshot alone is 8 MB at 1080p). */
    private void cleanup(long mark) {
        File[] files=logs.listFiles();
        if (files==null) return;
        String prefix="bug-"+mark;
        for (File f:files) {
            String n=f.getName();
            if (n.startsWith(prefix+".") || n.startsWith(prefix+"-")) //noinspection ResultOfMethodCallIgnored
                f.delete();
        }
    }

    /** "bug-1764270000.ready" -> 1764270000, else 0. */
    static long parseMark(String name) {
        int end=name.indexOf('.',4), dash=name.indexOf('-',4);
        if (dash>0 && (end<0 || dash<end)) end=dash;
        try { return end>4 ? Long.parseLong(name.substring(4,end)) : 0; } catch (NumberFormatException e) { return 0; }
    }

    private static Map<String,String> readInfo(File file) throws IOException {
        Map<String,String> out=new LinkedHashMap<>();
        for (String line:SafeWrite.readLines(file)) {
            int eq=line.indexOf('=');
            if (eq>0) out.put(line.substring(0,eq).trim(),line.substring(eq+1).trim());
        }
        return out;
    }

    /** The game's raw frame (bug-N-screen_<w>x<h>_<rgba|bgra>.raw, 4 bytes a pixel) as PNG; null when unreadable. */
    static byte[] toPng(File raw) {
        try {
            String n=raw.getName();
            java.util.regex.Matcher m=java.util.regex.Pattern.compile("_(\\d+)x(\\d+)_(rgba|bgra)\\.raw$").matcher(n);
            if (!m.find()) return null;
            int w=Integer.parseInt(m.group(1)), h=Integer.parseInt(m.group(2));
            boolean bgra=m.group(3).equals("bgra");
            byte[] px=Files.readAllBytes(raw.toPath());
            if (px.length<(long)w*h*4) return null;
            for (int i=0;i<w*h*4;i+=4) {
                if (bgra) { byte b=px[i]; px[i]=px[i+2]; px[i+2]=b; }
                px[i+3]=(byte)0xff; // the display buffer's alpha is not opacity
            }
            Bitmap bitmap=Bitmap.createBitmap(w,h,Bitmap.Config.ARGB_8888);
            bitmap.copyPixelsFromBuffer(ByteBuffer.wrap(px,0,w*h*4)); // ARGB_8888 is R,G,B,A bytes in memory
            ByteArrayOutputStream out=new ByteArrayOutputStream(1<<20);
            bitmap.compress(Bitmap.CompressFormat.PNG,100,out);
            bitmap.recycle();
            return out.toByteArray();
        } catch (Exception | OutOfMemoryError e) {
            android.util.Log.e("Bloodborne","bug report screenshot: "+e);
            return null;
        }
    }

    /** The Hunter's Atlas block (runtime_atlas.c: bbport/atlas.shm, valid at 12, block at 32), else 0. */
    static int atlasBlock(File base) {
        File shm=new File(base,"atlas.shm");
        if (!shm.isFile()) return 0;
        try (RandomAccessFile f=new RandomAccessFile(shm,"r")) {
            byte[] head=new byte[36];
            f.readFully(head);
            ByteBuffer b=ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
            return b.getInt(0)==0x54414242 && b.getInt(12)!=0 ? b.getInt(32) : 0;
        } catch (IOException e) { return 0; }
    }
}
