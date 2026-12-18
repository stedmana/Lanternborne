package com.ducvd89.bloodborne;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RadialGradient;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.view.Gravity;
import android.view.View;
import android.widget.TextView;

/** The full-screen splash shown from the app's start (and each restart) until the game's first frame: an opaque dark
 *  screen with a softly pulsing lantern glow, the name, a sweeping line and, below, the step text (setText). It is the
 *  status text of MainActivity: setVisibility(VISIBLE) fades it in, setVisibility(GONE) fades it out over the game, so
 *  the frozen last frame or the empty surface never shows. Error messages use the same text under the name. */
final class SplashView extends TextView {
    private static final int GOLD=0xffc6ad76, BACKGROUND=0xff09090c;
    private static final long FADE_IN=180, FADE_OUT=450;
    private final Paint paint=new Paint(Paint.ANTI_ALIAS_FLAG);
    private final long born=System.nanoTime();
    private boolean hiding;

    SplashView(Context context) {
        super(context);
        setBackgroundColor(BACKGROUND);
        setTextColor(GOLD); setTextSize(16);
        setGravity(Gravity.CENTER_HORIZONTAL|Gravity.TOP);
        setClickable(false);
    }

    @Override protected void onSizeChanged(int w,int h,int ow,int oh) {
        super.onSizeChanged(w,h,ow,oh);
        int side=Math.max(24,Math.round(w*0.08f));
        setPadding(side,Math.round(h*0.34f+Math.min(w,h)*0.37f),side,0); // the step text sits under the name and the line (onDraw)
    }

    @Override public void setVisibility(int visibility) {
        if (visibility==VISIBLE) {
            boolean wasShown=getVisibility()==VISIBLE && !hiding;
            hiding=false; animate().cancel();
            if (!wasShown) { setAlpha(0f); super.setVisibility(VISIBLE); animate().alpha(1f).setDuration(FADE_IN).start(); }
            else setAlpha(1f);
            invalidate();
        } else if (getVisibility()==VISIBLE && isAttachedToWindow()) {
            if (hiding) return;
            hiding=true;
            animate().alpha(0f).setDuration(FADE_OUT).withEndAction(() -> {
                if (hiding) { hiding=false; super.setVisibility(visibility); }
            }).start();
        } else super.setVisibility(visibility);
    }

    @Override protected void onDraw(Canvas canvas) {
        int w=getWidth(), h=getHeight();
        float t=(System.nanoTime()-born)/1e9f;
        float cx=w/2f, cy=h*0.34f, unit=Math.min(w,h);

        // The lantern's glow: a warm light that breathes.
        float breath=0.5f+0.5f*(float)Math.sin(t*1.6);
        float radius=unit*(0.30f+0.04f*breath);
        paint.setShader(new RadialGradient(cx,cy,radius,new int[]{argb(70+Math.round(40*breath),0xff,0xc8,0x70),argb(24,0xc6,0x8a,0x40),0x00000000},
            new float[]{0f,0.45f,1f},Shader.TileMode.CLAMP));
        canvas.drawCircle(cx,cy,radius,paint);
        paint.setShader(null);

        // A small lantern: cap, glass, flame, base.
        float s=unit*0.045f;
        paint.setStyle(Paint.Style.FILL); paint.setColor(0xff2a2620);
        canvas.drawRect(cx-s*0.9f,cy-s*2.2f,cx+s*0.9f,cy-s*1.7f,paint);       // cap
        canvas.drawRect(cx-s*0.9f,cy+s*1.7f,cx+s*0.9f,cy+s*2.2f,paint);       // base
        paint.setColor(argb(150+Math.round(60*breath),0xff,0xd2,0x8a));
        canvas.drawRoundRect(cx-s*0.75f,cy-s*1.7f,cx+s*0.75f,cy+s*1.7f,s*0.3f,s*0.3f,paint); // glass
        paint.setColor(0xfffff4d0);
        float flick=1f+0.08f*(float)Math.sin(t*9.0)+0.05f*(float)Math.sin(t*14.3);
        canvas.drawOval(cx-s*0.28f,cy-s*0.75f*flick,cx+s*0.28f,cy+s*0.7f,paint); // flame
        paint.setStyle(Paint.Style.STROKE); paint.setStrokeWidth(Math.max(1f,s*0.12f)); paint.setColor(0xff3b352b);
        canvas.drawLine(cx,cy-s*2.2f,cx,cy-s*2.9f,paint);                       // the hook

        // The name.
        paint.setStyle(Paint.Style.FILL); paint.setColor(GOLD);
        paint.setTypeface(Typeface.create(Typeface.SERIF,Typeface.BOLD)); paint.setTextAlign(Paint.Align.CENTER);
        paint.setTextSize(unit*0.085f); paint.setLetterSpacing(0.18f);
        float ty=h*0.34f+unit*0.20f;
        canvas.drawText("LANTERNBORNE",cx,ty,paint);
        paint.setTypeface(Typeface.DEFAULT); paint.setTextSize(unit*0.03f); paint.setLetterSpacing(0.3f); paint.setColor(0xff8e8467);
        canvas.drawText("BLOODBORNE ON ANDROID",cx,ty+unit*0.06f,paint);
        paint.setLetterSpacing(0f);

        // The sweeping line: a light running back and forth under the name.
        float lineW=Math.min(w*0.5f,unit*0.9f), lineY=h*0.34f+unit*0.20f+unit*0.12f, x0=cx-lineW/2f;
        paint.setStyle(Paint.Style.FILL); paint.setColor(0x33c6ad76);
        canvas.drawRect(x0,lineY,x0+lineW,lineY+Math.max(2f,unit*0.004f),paint);
        float phase=(float)((Math.sin(t*1.9)+1)/2), head=x0+lineW*phase, span=lineW*0.28f;
        paint.setShader(new LinearGradient(head-span,0,head+span,0,new int[]{0x00c6ad76,0xffe8d49a,0x00c6ad76},null,Shader.TileMode.CLAMP));
        canvas.drawRect(Math.max(x0,head-span),lineY,Math.min(x0+lineW,head+span),lineY+Math.max(2f,unit*0.004f),paint);
        paint.setShader(null);

        super.onDraw(canvas); // the step text
        if (getVisibility()==View.VISIBLE) postInvalidateOnAnimation();
    }

    private static int argb(int a,int r,int g,int b) { return Color.argb(Math.min(255,a),r,g,b); }
}
