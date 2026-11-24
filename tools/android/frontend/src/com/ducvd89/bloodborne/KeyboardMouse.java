package com.ducvd89.bloodborne;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import java.util.function.BooleanSupplier;

/** Keyboard and mouse for DeX, ChromeOS and Bluetooth keyboards (Lantern Engine's PC controls, S4-41d, as far as Android
 *  lacks them): off by default ("keyboard_mouse"). The keys are docs/KEYBOARD_MOUSE.md's default profile (PadBridge.keyboard);
 *  the mouse is captured while the game takes input (Android's pointer capture: the cursor hides) and turns the camera
 *  directly (CameraInput: needs the camera hook slots of a newer Rebuild Tool; IJKL turn it as a stick in any case), its
 *  buttons are R1, R2, R3, L2 (back side button) and Circle (forward side button). F10 lets the mouse go and takes it again;
 *  the menu (Back) lets it go too. No rebinding (the desktop build's bbport.ini bindings are not read here). */
final class KeyboardMouse {
    static final String KEY="keyboard_mouse";
    private final Activity activity;
    private final PadBridge pad;
    private final View target;
    private final BooleanSupplier playing;
    private boolean releasedByUser;

    /** target: the view that takes the capture (the game's surface); playing: the game takes input now. Main thread. */
    KeyboardMouse(Activity activity,PadBridge pad,View target,BooleanSupplier playing) {
        this.activity=activity; this.pad=pad; this.target=target; this.playing=playing;
        target.setOnCapturedPointerListener((v,e) -> captured(e));
        pad.keyboardMouse(enabled());
    }
    private SharedPreferences prefs() { return activity.getSharedPreferences("bloodborne",Context.MODE_PRIVATE); }
    boolean enabled() { return prefs().getBoolean(KEY,false); }
    static String summary(Context c) {
        return c.getSharedPreferences("bloodborne",Context.MODE_PRIVATE).getBoolean(KEY,false) ? "On" : "Off";
    }
    void setEnabled(boolean on) {
        prefs().edit().putBoolean(KEY,on).apply();
        pad.keyboardMouse(on);
        releasedByUser=false;
        update();
    }

    /** Takes or lets go of the mouse as things stand (menu, pause, text dialog, focus). Main thread. */
    void update() {
        boolean want=enabled() && !releasedByUser && playing.getAsBoolean() && activity.hasWindowFocus();
        if (want && !target.hasPointerCapture()) {
            // Captured events go to the focused view: the surface takes focus only while this is on.
            target.setFocusable(true); target.setFocusableInTouchMode(true);
            target.requestFocus();
            target.requestPointerCapture();
        } else if (!want && target.hasPointerCapture()) {
            target.releasePointerCapture();
            pad.mouseButtons(0);
        }
    }

    /** A key not taken by the gamepad: F10 lets the mouse go or takes it again; the profile's keys go to the pad. */
    boolean key(KeyEvent e) {
        if (!enabled() || e.isFromSource(InputDevice.SOURCE_GAMEPAD)) return false;
        if (e.getKeyCode()==KeyEvent.KEYCODE_F10) {
            if (e.getAction()==KeyEvent.ACTION_UP) { releasedByUser=target.hasPointerCapture(); update(); }
            return true;
        }
        return pad.keyboard(e);
    }

    private boolean captured(MotionEvent e) {
        // A captured touchpad reports absolute finger positions, not motion: only a mouse turns the camera.
        if (!e.isFromSource(InputDevice.SOURCE_MOUSE_RELATIVE)) return false;
        if (!playing.getAsBoolean()) { pad.mouseButtons(0); return true; }
        pad.mouseButtons(e.getButtonState());
        if (e.getActionMasked()==MotionEvent.ACTION_MOVE) {
            // Relative motion: x and y are the counts since the last event (with any batched ones before them).
            float dx=0, dy=0;
            for (int h=0;h<e.getHistorySize();++h) { dx+=e.getHistoricalX(h); dy+=e.getHistoricalY(h); }
            dx+=e.getX(); dy+=e.getY();
            float[] turn=CameraInput.mouseDegrees(prefs(),dx,dy);
            pad.camera(turn[0],turn[1]);
        }
        return true;
    }
}
