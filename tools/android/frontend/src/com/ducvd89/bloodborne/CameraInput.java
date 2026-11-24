package com.ducvd89.bloodborne;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Handler;
import android.os.Looper;
import android.view.Surface;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import java.util.function.BooleanSupplier;

/** Direct camera (Lantern Engine's mouse camera, S4-41a): the camera turns by the degrees a touch drag, the gyroscope or a
 *  captured mouse give, written into the follow camera by native hook slots (bbport_lantern_hooks_input.cpp) instead of
 *  tilting the right stick. The app turns each input into degrees (right and down) and PadBridge.camera sends them.
 *  Needs a libbbaot.so made by a Rebuild Tool with those hook slots: with an older one the drag and the gyroscope turn
 *  nothing (the log says "direct camera inactive"), so everything here is off by default and the touch camera stays a stick.
 *  While locked on, the camera does not turn: a fast flick switches the target instead.
 *
 *  Settings (SharedPreferences "bloodborne", live): camera_direct (touch drag), camera_touch_speed (degrees a layout pixel
 *  of the on-screen controller's 1280x720 layout), camera_gyro, camera_gyro_speed (game degrees a degree the phone turns),
 *  camera_invert_x, camera_invert_y (all inputs), mouse_speed (degrees a mouse count, KeyboardMouse). */
final class CameraInput implements SensorEventListener {
    static final String DIRECT="camera_direct", TOUCH_SPEED="camera_touch_speed", GYRO="camera_gyro", GYRO_SPEED="camera_gyro_speed",
        INVERT_X="camera_invert_x", INVERT_Y="camera_invert_y", MOUSE_SPEED="mouse_speed";
    private static final float[] TOUCH_SPEEDS={0.10f,0.15f,0.25f,0.40f,0.60f};
    private static final String[] TOUCH_NAMES={"Slowest","Slow","Default","Fast","Fastest"};
    private static final float TOUCH_DEFAULT=0.25f;
    private static final float[] GYRO_SPEEDS={0.5f,1f,1.5f,2f,3f};
    private static final String[] GYRO_NAMES={"0.5x","1x (as the phone turns)","1.5x","2x","3x"};
    private static final float GYRO_DEFAULT=1f;
    /** Lantern's degrees a count at its sensitivities 0, 5 (its default), 10, 15, 20: 0.2 x (0.5 + 0.15 s). */
    private static final float[] MOUSE_SPEEDS={0.10f,0.175f,0.25f,0.40f,0.70f};
    private static final String[] MOUSE_NAMES={"Slowest","Slow","Default","Fast","Fastest"};
    private static final float MOUSE_DEFAULT=0.25f;
    /** Below this (radians a second) a gyroscope axis is still: the hand's tremor and the sensor's drift turn nothing. */
    private static final float GYRO_STILL=0.02f;
    private static final float DEGREES=(float)(180/Math.PI);

    private static SharedPreferences prefs(Context c) { return c.getSharedPreferences("bloodborne",Context.MODE_PRIVATE); }
    static boolean touchDirect(SharedPreferences p) { return p.getBoolean(DIRECT,false); }
    private static float sign(boolean invert) { return invert ? -1f : 1f; }
    /** A drag of (dx, dy) layout pixels: degrees {right, down}. */
    static float[] touchDegrees(SharedPreferences p,float dx,float dy) {
        float k=p.getFloat(TOUCH_SPEED,TOUCH_DEFAULT);
        return new float[]{dx*k*sign(p.getBoolean(INVERT_X,false)),dy*k*sign(p.getBoolean(INVERT_Y,false))};
    }
    /** A mouse move of (dx, dy) counts (captured pointer): degrees {right, down}. */
    static float[] mouseDegrees(SharedPreferences p,float dx,float dy) {
        float k=p.getFloat(MOUSE_SPEED,MOUSE_DEFAULT);
        return new float[]{dx*k*sign(p.getBoolean(INVERT_X,false)),dy*k*sign(p.getBoolean(INVERT_Y,false))};
    }
    /** The drawer row's second line. */
    static String summary(Context c) {
        SharedPreferences p=prefs(c);
        boolean touch=p.getBoolean(DIRECT,false), gyro=p.getBoolean(GYRO,false);
        return touch && gyro ? "Direct: touch and gyroscope" : touch ? "Direct: touch" : gyro ? "Gyroscope" : "As a stick (default)";
    }

    private final Activity activity;
    private final PadBridge pad;
    private final BooleanSupplier playing;
    private final SensorManager sensors;
    private final Sensor gyroscope;
    private boolean listening;
    private long lastNanos;

    /** playing: the game takes input now (no menu, pause or text dialog over it). Main thread. */
    CameraInput(Activity activity,PadBridge pad,BooleanSupplier playing) {
        this.activity=activity; this.pad=pad; this.playing=playing;
        sensors=(SensorManager)activity.getSystemService(Context.SENSOR_SERVICE);
        gyroscope=sensors==null ? null : sensors.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
    }
    boolean hasGyroscope() { return gyroscope!=null; }

    /** The gyroscope listens while the activity is resumed and the setting is on (onResume, and after the dialog). */
    void resume() {
        boolean want=gyroscope!=null && prefs(activity).getBoolean(GYRO,false);
        if (want==listening) return;
        if (want) {
            lastNanos=0;
            listening=sensors.registerListener(this,gyroscope,SensorManager.SENSOR_DELAY_GAME,new Handler(Looper.getMainLooper()));
        } else pause();
    }
    void pause() {
        if (listening) sensors.unregisterListener(this);
        listening=false; lastNanos=0;
    }

    @Override public void onAccuracyChanged(Sensor sensor,int accuracy) {}
    @Override public void onSensorChanged(SensorEvent e) {
        if (e.sensor.getType()!=Sensor.TYPE_GYROSCOPE) return;
        long now=e.timestamp, last=lastNanos; lastNanos=now;
        if (last==0 || now<=last || !playing.getAsBoolean()) return;
        float dt=Math.min(0.1f,(now-last)/1e9f);
        // The device's axes (x right, y up, z out of the screen, as held upright) to the screen's as it is shown.
        float x=e.values[0], y=e.values[1], sx, sy;
        switch (activity.getWindowManager().getDefaultDisplay().getRotation()) {
            case Surface.ROTATION_90: sx=-y; sy=x; break;
            case Surface.ROTATION_180: sx=-x; sy=-y; break;
            case Surface.ROTATION_270: sx=y; sy=-x; break;
            default: sx=x; sy=y; break;
        }
        if (Math.abs(sx)<GYRO_STILL) sx=0;
        if (Math.abs(sy)<GYRO_STILL) sy=0;
        if (sx==0 && sy==0) return;
        // Turning the phone to the left about the screen's vertical axis (sy > 0) turns the camera left; tilting its top
        // edge away (sx > 0) looks up.
        SharedPreferences p=prefs(activity);
        float k=p.getFloat(GYRO_SPEED,GYRO_DEFAULT)*dt*DEGREES;
        pad.camera(-sy*k*sign(p.getBoolean(INVERT_X,false)),-sx*k*sign(p.getBoolean(INVERT_Y,false)));
    }

    private static int nearest(float[] values,float value) {
        int best=0;
        for (int i=1;i<values.length;++i) if (Math.abs(values[i]-value)<Math.abs(values[best]-value)) best=i;
        return best;
    }
    private int dp(float n) { return Math.round(n*activity.getResources().getDisplayMetrics().density); }
    private TextView note(LinearLayout box,String text) {
        TextView t=new TextView(activity); t.setText(text); t.setTextSize(13); t.setAlpha(0.7f); t.setPadding(0,0,0,dp(6));
        box.addView(t); return t;
    }
    private void heading(LinearLayout box,String title) {
        TextView t=new TextView(activity); t.setText(title); t.setTextSize(15);
        t.setTypeface(android.graphics.Typeface.DEFAULT,android.graphics.Typeface.BOLD); t.setPadding(0,dp(14),0,dp(4));
        box.addView(t);
    }
    private Switch toggle(LinearLayout box,String title,boolean on) {
        Switch s=new Switch(activity); s.setText(title); s.setChecked(on); s.setTextSize(15);
        s.setPadding(0,dp(6),0,dp(6)); box.addView(s); return s;
    }
    private RadioGroup choices(LinearLayout box,String[] names,int selected) {
        RadioGroup g=new RadioGroup(activity);
        for (int i=0;i<names.length;++i) {
            RadioButton b=new RadioButton(activity); b.setId(android.view.View.generateViewId()); b.setText(names[i]); b.setTextSize(15);
            g.addView(b); if (i==selected) g.check(b.getId());
        }
        box.addView(g); return g;
    }
    private static int checked(RadioGroup g,int fallback) {
        for (int i=0;i<g.getChildCount();++i) if (((RadioButton)g.getChildAt(i)).isChecked()) return i;
        return fallback;
    }

    /** Camera controls: saved at once on OK, applied live (no restart). done: after saving (the drawer's detail line). */
    void show(Runnable done) {
        final SharedPreferences p=prefs(activity);
        LinearLayout box=new LinearLayout(activity); box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(24),dp(4),dp(24),dp(8));
        note(box,"Direct camera turns the camera by exactly how far you drag or turn, instead of tilting the right stick. "
            +"It needs native code rebuilt with a Rebuild Tool that has the camera hook slots (Menu → Native CPU): "
            +"with older native code the camera does not turn this way. While locked on, a fast swipe switches the target.");
        final Switch direct=toggle(box,"Direct camera from touch",p.getBoolean(DIRECT,false));
        note(box,"A drag outside the on-screen buttons turns the camera. Off: the drag tilts the right stick (the default).");
        heading(box,"Touch speed");
        final RadioGroup touch=choices(box,TOUCH_NAMES,nearest(TOUCH_SPEEDS,p.getFloat(TOUCH_SPEED,TOUCH_DEFAULT)));
        final Switch gyro=toggle(box,"Gyroscope aiming",p.getBoolean(GYRO,false));
        gyro.setEnabled(gyroscope!=null);
        note(box,gyroscope!=null ? "Turn or tilt the phone to aim. Uses the gyroscope while the game is shown."
            : "This device has no gyroscope.");
        heading(box,"Gyroscope speed");
        final RadioGroup gyroSpeed=choices(box,GYRO_NAMES,nearest(GYRO_SPEEDS,p.getFloat(GYRO_SPEED,GYRO_DEFAULT)));
        heading(box,"Mouse speed (keyboard and mouse)");
        final RadioGroup mouse=choices(box,MOUSE_NAMES,nearest(MOUSE_SPEEDS,p.getFloat(MOUSE_SPEED,MOUSE_DEFAULT)));
        heading(box,"Invert");
        final Switch invertX=toggle(box,"Invert left and right",p.getBoolean(INVERT_X,false));
        final Switch invertY=toggle(box,"Invert up and down",p.getBoolean(INVERT_Y,false));
        ScrollView scroll=new ScrollView(activity); scroll.addView(box);
        new AlertDialog.Builder(activity).setTitle("Camera controls").setView(scroll)
            .setNegativeButton("Cancel",null)
            .setPositiveButton("OK",(d,w) -> {
                p.edit().putBoolean(DIRECT,direct.isChecked())
                    .putFloat(TOUCH_SPEED,TOUCH_SPEEDS[checked(touch,nearest(TOUCH_SPEEDS,TOUCH_DEFAULT))])
                    .putBoolean(GYRO,gyro.isChecked() && gyroscope!=null)
                    .putFloat(GYRO_SPEED,GYRO_SPEEDS[checked(gyroSpeed,nearest(GYRO_SPEEDS,GYRO_DEFAULT))])
                    .putFloat(MOUSE_SPEED,MOUSE_SPEEDS[checked(mouse,nearest(MOUSE_SPEEDS,MOUSE_DEFAULT))])
                    .putBoolean(INVERT_X,invertX.isChecked()).putBoolean(INVERT_Y,invertY.isChecked()).apply();
                if (done!=null) done.run();
            }).show();
    }
}
