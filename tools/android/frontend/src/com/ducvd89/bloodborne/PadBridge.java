package com.ducvd89.bloodborne;

import android.os.Handler;
import android.os.Looper;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.Map;
import java.util.Set;

/** Android gamepad events -> bbport's atomic pad-state file, without /dev/input permissions. */
final class PadBridge {
    private final File state;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Set<String> keys = new LinkedHashSet<>();
    private final Set<String> virtualKeys = new LinkedHashSet<>();
    private int lx=128, ly=128, rx=128, ry=128, l2, r2, hatX, hatY;
    private int virtualLx=128, virtualLy=128, virtualRx=128, virtualRy=128, virtualL2, virtualR2;
    private boolean virtualLeftActive, virtualRightActive;
    private boolean queued;
    /** Direct camera (CameraInput): running totals of the degrees turned right and down, written as cam_right= cam_down=
     *  once anything turned (runtime_pad.c passes the change since its last read to the game's camera hook). Totals, so a
     *  skipped or repeated read loses or doubles nothing; never reset (reset() keeps them). */
    private double cameraRight, cameraDown;
    private boolean cameraUsed;
    /** The 16 button names, in the order the remap menu lists them. */
    static final String[] BUTTONS={"cross","circle","square","triangle","l1","r1","l2","r2","l3","r3","options","touchpad","up","down","left","right"};
    private static final int TRIGGER_PRESS=64;
    /** Physical name -> target name (a BUTTONS name or "none"); a missing name is itself. Physical pad only. */
    private Map<String,String> remap=new HashMap<>();

    PadBridge(File state) { this.state=state; reset(); }

    /** The bug-report hotkey: Touchpad (Select) + L3 held BUG_HOLD_MS on the physical pad (before the button mapping).
     *  L3 + R3 is the in-game menu's and the benchmark's. While both are held, neither reaches the game. */
    interface BugCombo { void fired(); }
    static final long BUG_HOLD_MS=1000;
    private BugCombo bugCombo;
    private long bugSince;          // uptime when both went down, 0: not both held
    private boolean bugFired;       // fired during this hold
    private String bugToken="";     // "bugarea=<hex> bugmark=<n> " until the app has its report (bugMarkDone)
    private final Runnable bugCheck=() -> {
        if (bugCombo!=null && bugHeld() && !bugFired
                && android.os.SystemClock.uptimeMillis()-bugSince>=BUG_HOLD_MS) {
            bugFired=true; bugCombo.fired();
        }
    };
    /** Off: null (the setting bug_hotkey=0); the buttons then reach the game as always. */
    void bugCombo(BugCombo listener) { bugCombo=listener; bugSince=0; bugFired=false; write(); }
    private boolean bugHeld() { return bugCombo!=null && keys.contains("touchpad") && keys.contains("l3"); }
    private void bugTrack() {
        if (bugHeld()) {
            if (bugSince==0) { bugSince=android.os.SystemClock.uptimeMillis(); handler.postDelayed(bugCheck,BUG_HOLD_MS); }
        } else { bugSince=0; bugFired=false; handler.removeCallbacks(bugCheck); }
    }
    /** Tells the game (runtime_pad.c -> bbgpu_bug_mark) to mark its log, keep its frame times and a screenshot. */
    void bugMark(long mark,int block) {
        bugToken=String.format(java.util.Locale.ROOT,"bugarea=%08x bugmark=%d ",block,mark); write();
    }
    /** The in-app benchmark (BenchRunner): button names or pad-file tokens the app presses for the game ("cross", "bench_go"; "" lets go),
     *  written first in every pad-state line. The game reads them like the keys of a real pad (runtime_pad.c read_inject). Main thread. */
    void script(String tokens) { scriptTokens=tokens==null || tokens.isEmpty() ? "" : tokens+" "; write(); }
    private String scriptTokens="";
    /** The game answered (or will not): the token leaves the file, so a later game start does not see it. */
    void bugMarkDone() { if (!bugToken.isEmpty()) { bugToken=""; write(); } }

    /** "cross=circle,circle=none" -> map; unknown names are dropped, identity entries too. */
    static Map<String,String> parse(String text) {
        Map<String,String> map=new LinkedHashMap<>();
        if (text==null) return map;
        for (String part:text.split(",")) {
            String[] kv=part.split("=");
            if (kv.length==2 && valid(kv[0],false) && valid(kv[1],true) && !kv[0].equals(kv[1])) map.put(kv[0],kv[1]);
        }
        return map;
    }
    static String format(Map<String,String> map) {
        StringBuilder text=new StringBuilder();
        for (String b:BUTTONS) {
            String t=map.get(b);
            if (t!=null && !t.equals(b)) text.append(text.length()>0 ? "," : "").append(b).append('=').append(t);
        }
        return text.toString();
    }
    private static boolean valid(String name,boolean none) {
        if (none && name.equals("none")) return true;
        for (String b:BUTTONS) if (b.equals(name)) return true;
        return false;
    }

    /** Applies at once: the physical state is kept as it is and mapped on every write, so nothing stays pressed. */
    void remap(Map<String,String> map) { remap=new HashMap<>(map); write(); }

    private String name(KeyEvent e) {
        // Thor's Linux scancodes were verified against its printed Nintendo positions.
        switch (e.getScanCode()) {
            case 304: return "cross"; case 305: return "circle";
            case 307: return "square"; case 308: return "triangle";
            case 310: return "l1"; case 311: return "r1";
            case 312: return "l2"; case 313: return "r2";
            case 314: return "touchpad"; case 315: return "options";
            case 317: return "l3"; case 318: return "r3";
        }
        switch (e.getKeyCode()) {
            case KeyEvent.KEYCODE_BUTTON_A: return "cross";
            case KeyEvent.KEYCODE_BUTTON_B: return "circle";
            case KeyEvent.KEYCODE_BUTTON_X: return "square";
            case KeyEvent.KEYCODE_BUTTON_Y: return "triangle";
            case KeyEvent.KEYCODE_BUTTON_L1: return "l1";
            case KeyEvent.KEYCODE_BUTTON_R1: return "r1";
            case KeyEvent.KEYCODE_BUTTON_L2: return "l2";
            case KeyEvent.KEYCODE_BUTTON_R2: return "r2";
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return "l3";
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return "r3";
            case KeyEvent.KEYCODE_BUTTON_START: return "options";
            case KeyEvent.KEYCODE_BUTTON_SELECT: return "touchpad";
            case KeyEvent.KEYCODE_DPAD_UP: return "up";
            case KeyEvent.KEYCODE_DPAD_DOWN: return "down";
            case KeyEvent.KEYCODE_DPAD_LEFT: return "left";
            case KeyEvent.KEYCODE_DPAD_RIGHT: return "right";
            default: return null;
        }
    }

    boolean key(KeyEvent e) {
        String name=name(e);
        if (name==null) return false;
        if (e.getAction()==KeyEvent.ACTION_DOWN) keys.add(name);
        else if (e.getAction()==KeyEvent.ACTION_UP) keys.remove(name);
        bugTrack();
        // Publish button transitions immediately; the runtime samples at 20 ms intervals.
        write();
        return true;
    }

    boolean motion(MotionEvent e) {
        if (!e.isFromSource(InputDevice.SOURCE_JOYSTICK)) return false;
        lx=stick(e.getAxisValue(MotionEvent.AXIS_X));
        ly=stick(e.getAxisValue(MotionEvent.AXIS_Y));
        rx=stick(e.getAxisValue(MotionEvent.AXIS_Z));
        ry=stick(e.getAxisValue(MotionEvent.AXIS_RZ));
        l2=trigger(Math.max(e.getAxisValue(MotionEvent.AXIS_LTRIGGER),e.getAxisValue(MotionEvent.AXIS_BRAKE)));
        r2=trigger(Math.max(e.getAxisValue(MotionEvent.AXIS_RTRIGGER),e.getAxisValue(MotionEvent.AXIS_GAS)));
        hatX=Math.round(e.getAxisValue(MotionEvent.AXIS_HAT_X));
        hatY=Math.round(e.getAxisValue(MotionEvent.AXIS_HAT_Y));
        if (!queued) { queued=true; handler.postDelayed(() -> { queued=false; write(); },8); }
        return true;
    }

    /** Direct camera: degrees to turn right and down (main thread). Published within 8 ms, as stick motion is. */
    void camera(float right, float down) {
        if ((right==0 && down==0) || !Float.isFinite(right) || !Float.isFinite(down)) return;
        cameraRight+=right; cameraDown+=down; cameraUsed=true;
        if (!queued) { queued=true; handler.postDelayed(() -> { queued=false; write(); },8); }
    }

    private static int stick(float v) { return Math.abs(v)<0.06f ? 128 : Math.max(0,Math.min(255,Math.round((v+1)*127.5f))); }
    private static int trigger(float v) { return Math.max(0,Math.min(255,Math.round(v*255))); }

    void virtual(Set<String> buttons, int leftX, int leftY, int rightX, int rightY,
                 boolean leftActive, boolean rightActive, int leftTrigger, int rightTrigger) {
        virtualKeys.clear(); virtualKeys.addAll(buttons);
        virtualLx=leftX; virtualLy=leftY; virtualRx=rightX; virtualRy=rightY;
        virtualLeftActive=leftActive; virtualRightActive=rightActive;
        virtualL2=leftTrigger; virtualR2=rightTrigger;
        write();
    }

    /** Keyboard and mouse (KeyboardMouse; DeX, ChromeOS, Bluetooth keyboards): off by default. The keys and mouse buttons
     *  held, as the pad inputs of docs/KEYBOARD_MOUSE.md's default profile (the desktop build's): WASD the left stick,
     *  IJKL the right stick, the rest buttons. The arrow keys are the d-pad already (name() above), with or without this. */
    private boolean keyboardOn;
    private final Set<String> keyboardHeld=new LinkedHashSet<>();
    private int mouseHeld;
    void keyboardMouse(boolean on) {
        if (on==keyboardOn) return;
        keyboardOn=on; keyboardHeld.clear(); mouseHeld=0; write();
    }
    private static String keyboardName(int code) {
        switch (code) {
            case KeyEvent.KEYCODE_W: return "move_up"; case KeyEvent.KEYCODE_S: return "move_down";
            case KeyEvent.KEYCODE_A: return "move_left"; case KeyEvent.KEYCODE_D: return "move_right";
            case KeyEvent.KEYCODE_I: return "look_up"; case KeyEvent.KEYCODE_K: return "look_down";
            case KeyEvent.KEYCODE_J: return "look_left"; case KeyEvent.KEYCODE_L: return "look_right";
            case KeyEvent.KEYCODE_3: return "r1"; case KeyEvent.KEYCODE_4: return "r2";
            case KeyEvent.KEYCODE_CTRL_LEFT: return "l2"; case KeyEvent.KEYCODE_F: return "l1";
            case KeyEvent.KEYCODE_C: return "r3"; case KeyEvent.KEYCODE_V: return "l3";
            case KeyEvent.KEYCODE_SHIFT_LEFT: return "circle";
            case KeyEvent.KEYCODE_E: case KeyEvent.KEYCODE_SPACE: return "cross";
            case KeyEvent.KEYCODE_R: return "square"; case KeyEvent.KEYCODE_Q: return "triangle";
            case KeyEvent.KEYCODE_ENTER: case KeyEvent.KEYCODE_NUMPAD_ENTER: return "options";
            case KeyEvent.KEYCODE_1: return "up"; case KeyEvent.KEYCODE_2: return "down";
            case KeyEvent.KEYCODE_Z: return "left"; case KeyEvent.KEYCODE_X: return "right";
            case KeyEvent.KEYCODE_TAB: return "touchpad"; case KeyEvent.KEYCODE_DEL: return "touchpad_right";
            default: return null;
        }
    }
    /** A key of a keyboard (not a gamepad's) while keyboard and mouse is on: true when it is one of the profile's. */
    boolean keyboard(KeyEvent e) {
        if (!keyboardOn || e.isFromSource(InputDevice.SOURCE_GAMEPAD) || e.isFromSource(InputDevice.SOURCE_JOYSTICK)) return false;
        String name=keyboardName(e.getKeyCode());
        if (name==null) return false;
        boolean changed;
        if (e.getAction()==KeyEvent.ACTION_DOWN) changed=keyboardHeld.add(name);
        else if (e.getAction()==KeyEvent.ACTION_UP) changed=keyboardHeld.remove(name);
        else return true;
        if (changed) write(); // key repeats change nothing
        return true;
    }
    /** The captured mouse's buttons (MotionEvent.getButtonState()). */
    void mouseButtons(int state) {
        if (!keyboardOn || state==mouseHeld) return;
        mouseHeld=state; write();
    }
    private static int keyAxis(boolean negative,boolean positive) { return negative==positive ? 128 : negative ? 0 : 255; }

    void reset() {
        keyboardHeld.clear(); mouseHeld=0;
        keys.clear(); lx=ly=rx=ry=128; l2=r2=hatX=hatY=0;
        bugTrack(); // a bug-report hold in progress ends (a pending mark token stays: bugMarkDone)
        virtualKeys.clear(); virtualLx=virtualLy=virtualRx=virtualRy=128;
        virtualL2=virtualR2=0; virtualLeftActive=virtualRightActive=false;
        write();
    }

    private String target(String from) { String to=remap.get(from); return to==null ? from : to; }
    /** A held physical button: its target is pressed; a trigger target (not the button's own) is held at 255. */
    private void button(Set<String> out,int[] trigger,String from) {
        String to=target(from);
        if (to.equals("none")) return;
        if ((to.equals("l2") || to.equals("r2")) && !to.equals(from)) fire(trigger,to,255);
        else out.add(to);
    }
    /** A physical trigger's analog value: kept on a trigger target, else the target button is pressed from TRIGGER_PRESS. */
    private void analog(Set<String> out,int[] trigger,String from,int value) {
        String to=target(from);
        if (value<=0 || to.equals("none")) return;
        if (to.equals("l2") || to.equals("r2")) fire(trigger,to,value);
        else if (value>=TRIGGER_PRESS) out.add(to);
    }
    private static void fire(int[] trigger,String to,int value) { int i=to.equals("l2") ? 0 : 1; trigger[i]=Math.max(trigger[i],value); }

    private void write() {
        StringBuilder text=new StringBuilder();
        Set<String> all=new LinkedHashSet<>();
        int[] trigger={0,0}; // left and right trigger values from the physical pad, after mapping
        boolean bugHeld=bugHeld(); // the bug-report hotkey's buttons stay out of the game while both are held
        for (String key:keys) if (!bugHeld || !(key.equals("touchpad") || key.equals("l3"))) button(all,trigger,key);
        text.append(bugToken).append(scriptTokens);
        if (hatX<0) button(all,trigger,"left"); if (hatX>0) button(all,trigger,"right");
        if (hatY<0) button(all,trigger,"up"); if (hatY>0) button(all,trigger,"down");
        analog(all,trigger,"l2",l2); analog(all,trigger,"r2",r2);
        // Keyboard and mouse: buttons as held; WASD / IJKL tilt the sticks fully (over the physical pad, under the touch one).
        int keyLx=128, keyLy=128, keyRx=128, keyRy=128;
        if (keyboardOn) {
            for (String k:keyboardHeld) if (!k.startsWith("move_") && !k.startsWith("look_")) all.add(k);
            if ((mouseHeld & MotionEvent.BUTTON_PRIMARY)!=0) all.add("r1");
            if ((mouseHeld & MotionEvent.BUTTON_SECONDARY)!=0) all.add("r2");
            if ((mouseHeld & MotionEvent.BUTTON_TERTIARY)!=0) all.add("r3");
            if ((mouseHeld & MotionEvent.BUTTON_BACK)!=0) all.add("l2");
            if ((mouseHeld & MotionEvent.BUTTON_FORWARD)!=0) all.add("circle");
            keyLx=keyAxis(keyboardHeld.contains("move_left"),keyboardHeld.contains("move_right"));
            keyLy=keyAxis(keyboardHeld.contains("move_up"),keyboardHeld.contains("move_down"));
            keyRx=keyAxis(keyboardHeld.contains("look_left"),keyboardHeld.contains("look_right"));
            keyRy=keyAxis(keyboardHeld.contains("look_up"),keyboardHeld.contains("look_down"));
        }
        boolean keyLeft=keyLx!=128 || keyLy!=128, keyRight=keyRx!=128 || keyRy!=128;
        all.addAll(virtualKeys);
        int leftTrigger=Math.max(trigger[0],virtualL2), rightTrigger=Math.max(trigger[1],virtualR2);
        for (String key:all) {
            if ((key.equals("l2") && leftTrigger>0) || (key.equals("r2") && rightTrigger>0)) continue;
            text.append(key).append(' ');
        }
        text.append("lx=").append(virtualLeftActive ? virtualLx : keyLeft ? keyLx : lx)
            .append(" ly=").append(virtualLeftActive ? virtualLy : keyLeft ? keyLy : ly)
            .append(" rx=").append(virtualRightActive ? virtualRx : keyRight ? keyRx : rx)
            .append(" ry=").append(virtualRightActive ? virtualRy : keyRight ? keyRy : ry)
            .append(" l2=").append(leftTrigger).append(" r2=").append(rightTrigger);
        if (cameraUsed) text.append(String.format(java.util.Locale.ROOT," cam_right=%.4f cam_down=%.4f",cameraRight,cameraDown));
        text.append('\n');
        File temp=new File(state.getPath()+".tmp");
        try {
            state.getParentFile().mkdirs();
            try (FileOutputStream out=new FileOutputStream(temp)) {
                out.write(text.toString().getBytes(StandardCharsets.US_ASCII));
            }
            if (!temp.renameTo(state)) throw new java.io.IOException("Cannot publish controller state");
        } catch (java.io.IOException ex) { android.util.Log.e("Bloodborne", "Controller bridge",ex); }
    }
}
