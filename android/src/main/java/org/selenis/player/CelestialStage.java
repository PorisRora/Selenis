// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.Shader;
import android.view.Choreographer;
import android.view.View;

/** Moving layers of the launcher. Only the light moves; neither art nor controls are animated here. */
final class CelestialStage extends View {
    private static final float TAU = (float)(2*Math.PI);
    private SelenisTheme theme;
    private final boolean wide;
    private int light, mist, white;
    private final Paint pen = new Paint(Paint.ANTI_ALIAS_FLAG);
    private Shader falloff;
    private final Paint halo = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path crystal = new Path();
    private final Matrix edgeMatrix = new Matrix();
    // Reuse a single set of vertices. Canvas records the batch before the next strand.
    private final float[] lines = new float[Ribbon.N * 4];
    private final Ribbon[] streams = {new Ribbon(),new Ribbon(),new Ribbon(),new Ribbon()};
    private float cx, cy, unit, safeLeft, safeBottom, panX, panY;
    private boolean resumed, covered, ticking;
    private final Choreographer display = Choreographer.getInstance();
    private final Choreographer.FrameCallback tick = this::onDisplayFrame;
    private long elapsedNanos, lastFrameNanos;

    CelestialStage(Context context,SelenisTheme theme,boolean wide) {
        super(context);
        this.wide = wide;
        setPalette(theme);
        setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        setFocusable(false);
        // Authored in moon-local coordinates. Its silhouette is constant.
        float a = 300, b = 300;
        crystal.moveTo(.08f*a,-.98f*b);
        crystal.cubicTo(-.48f*a,-.87f*b,-1.03f*a,-.58f*b,-1.01f*a,.02f*b);
        crystal.cubicTo(-.98f*a,.62f*b,-.55f*a,1.01f*b,.04f*a,1.01f*b);
        crystal.cubicTo(.44f*a,b,.80f*a,.73f*b,.97f*a,.36f*b);
        crystal.cubicTo(.70f*a,.70f*b,.32f*a,.81f*b,.03f*a,.68f*b);
        crystal.cubicTo(-.39f*a,.61f*b,-.68f*a,.32f*b,-.71f*a,-.11f*b);
        crystal.cubicTo(-.74f*a,-.52f*b,-.35f*a,-.84f*b,.08f*a,-.98f*b);
        crystal.close();
        pen.setStrokeCap(Paint.Cap.BUTT);
        pen.setStrokeJoin(Paint.Join.ROUND);
    }

    private void setPalette(SelenisTheme theme) {
        this.theme = theme;
        light = theme.pineAccent;
        falloff = null;
        switch (theme.tone) {
            case SelenisTheme.TONE_OBSIDIAN: mist = 0xFFFFB86F; break;
            case SelenisTheme.TONE_INDIGO_MIST: mist = 0xFFAD70FF; break;
            case SelenisTheme.TONE_MOON_IVORY:
                light = 0xFF869CD1;
                mist = 0xFFBEA5DD;
                break;
            default: mist = 0xFF8DBECD;
        }
        white = theme.dark ? 0xFFFFF4E5 : 0xFFFAFCFF;
        halo.setShader(new RadialGradient(0,0,1,
                new int[]{white,tint(light,163),tint(mist,65),tint(mist,24),tint(mist,4),tint(mist,0)},
                new float[]{0,.038f,.14f,.28f,.70f,1},Shader.TileMode.CLAMP));
    }

    void applyTheme(SelenisTheme next) {
        if (theme.tone != next.tone) {
            setPalette(next);
            if (unit > 0) updateFalloff();
        } else {
            theme = next;
        }
        reconcile();
        invalidate();
    }

    private static int tint(int rgb, int a) {
        return (rgb & 0xffffff) | (Math.min(255,Math.max(0,a)) << 24);
    }

    void clear() {
        unit = 0;
        reconcile();
        invalidate();
    }

    void frame(StageLayout.Framing frame, int left, int bottom) {
        if (frame.radius <= 1) {
            clear();
            return;
        }
        cx = frame.x;
        cy = frame.y;
        unit = frame.radius / 300f;
        panX = frame.panX;
        panY = frame.panY;
        safeLeft = (left - cx) / unit;
        safeBottom = (bottom - cy) / unit;
        updateFalloff();
        float l=-cx/unit, r=(getWidth()-cx)/unit, t=-cy/unit, d=(getHeight()-cy)/unit;
        // Ingress, turn and exit of each flow. Tangents match on both sides of the turn.
        streams[0].set(l-64, .86f*d, l*.62f, .72f*d, -216, 240, 162,-58, .77f*r, 234, r+76,-84);
        streams[1].set(.95f*r, t-64, r*.91f, t*.64f, -90,-253, -99,46, -352,-84, -264,71);
        streams[2].set(l-60, wide ? .71f*d : 436, l*.45f, 292, 21,363, 161,-31, r*.84f,123, r+80, .71f*t);
        streams[3].set(r+80, .88f*t, .79f*r, t*.26f, 274,117, -122,177, l*.63f,317, l-64, .93f*d);
        reconcile();
        invalidate();
    }

    private void updateFalloff() {
        if (falloff == null) {
            int[] colors = {tint(light, 0), tint(light, 100), white, light};
            float[] strength = {0, .33f, .69f, 1};
            falloff = wide
                    ? new LinearGradient(-132, 0, 270, 0, colors, strength, Shader.TileMode.CLAMP)
                    : new LinearGradient(0, 40, 0, -288, colors, strength, Shader.TileMode.CLAMP);
        }
        edgeMatrix.setTranslate(wide ? safeLeft : 0, wide ? 0 : safeBottom);
        falloff.setLocalMatrix(edgeMatrix);
    }

    void setAnimationActive(boolean enabled) {
        resumed = enabled;
        reconcile();
        if (enabled) invalidate();
    }

    void setCover(boolean present) {
        if (covered == present) return;
        covered = present;
        reconcile();
        invalidate();
    }

    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        reconcile();
    }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused) reconcile();
        else stop();
    }

    @Override public void onVisibilityAggregated(boolean visible) {
        super.onVisibilityAggregated(visible);
        if (visible) reconcile();
        else stop();
    }

    @Override protected void onDetachedFromWindow() {
        stop();
        super.onDetachedFromWindow();
    }

    private boolean canMove() {
        return resumed && !covered && unit > 0 && isAttachedToWindow() && isShown()
                && getWindowVisibility() == VISIBLE && hasWindowFocus()
                && !theme.isMinimalEffects() && ValueAnimator.areAnimatorsEnabled();
    }

    private void stop() {
        if (!ticking) return;
        display.removeFrameCallback(tick);
        lastFrameNanos = 0;
        ticking = false;
    }

    private void reconcile() {
        if (!canMove()) {
            stop();
        } else if (!ticking) {
            ticking = true;
            display.postFrameCallback(tick);
        }
    }

    // A single VSYNC callback drives just this display list. Frame timestamps keep
    // motion independent of refresh rate and exclude time spent paused or covered.
    private void onDisplayFrame(long frameNanos) {
        if (!ticking) return;
        if (!canMove()) {
            stop();
            invalidate();
            return;
        }
        if (lastFrameNanos != 0) {
            elapsedNanos += Math.min(80_000_000L, Math.max(0L, frameNanos - lastFrameNanos));
        }
        lastFrameNanos = frameNanos;
        invalidate();
        display.postFrameCallback(tick);
    }

    private static float wave(float v) { return (float)Math.sin(v); }
    private static float fract(float v) { return v-(float)Math.floor(v); }

    private void glow(Canvas c,float x,float y,float w,float h,int intensity) {
        if (intensity <= 0) return;
        int save = c.save();
        c.translate(x,y);
        c.scale(w,h);
        halo.setAlpha(Math.min(255,intensity));
        c.drawCircle(0,0,1,halo);
        c.restoreToCount(save);
    }

    private void mote(Canvas canvas, float x, float y, float radius, float strength) {
        glow(canvas, x, y, radius * 8f, radius * 8f, (int) (116f * strength));
        pen.setStyle(Paint.Style.FILL);
        pen.setColor(tint(white, (int) (208f * strength)));
        canvas.drawCircle(x, y, radius, pen);
    }

    private float clarity(float x,float y) {
        // Distant strands can travel behind the header. Keep the bright motes
        // in the clear part of the field on both sides of the phone.
        float gap = wide ? x-safeLeft : safeBottom-y;
        return .09f+.91f*Math.max(0,Math.min(1,gap/132f));
    }

    private void dust(Canvas c,float t,boolean near) {
        int count = near ? 8 : 33;
        for (int n=0;n<count;n++) {
            float seed = (n+1+(near ? 11 : 0))*13.2744f;
            float speed = near ? .196f : .083f;
            float x = (getWidth()*fract(.618f*n+.17f) + panX * (near ? 1.15f : .9f) - cx)/unit
                    + (near ? 30 : 14) * wave(t*speed+seed);
            float y = (getHeight()*fract(.3671f*n+.09f) + panY * (near ? 1.15f : .9f) - cy)/unit
                    + (near ? 38 : 11) * wave(seed*.815f-t*speed);
            float power = (.5f+.5f*wave(t*(near ? .83f : .55f)+seed))*clarity(x,y);
            if (near && n%3==1) {
                mote(c, x, y, 1.7f + power, power);
            } else {
                pen.setStyle(Paint.Style.FILL);
                pen.setColor(tint(theme.particleColors[n%theme.particleColors.length], (int)(20+173*power)));
                c.drawCircle(x,y,(near ? 1.97f : 1.13f)*(.8f+.55f*power),pen);
            }
        }
    }

    // Precompute the cubic basis, the fixed curve and the two components of
    // its wave. Only the phase and the two moving handles change on a frame.
    private static final class Ribbon {
        static final int N = 52;
        static final float[] bend = new float[N+1], drift = new float[N+1];
        static final float[] sine = new float[N+1], cosine = new float[N+1];
        final float[] baseX = new float[N+1], baseY = new float[N+1];
        final float[] x = new float[N+1], y = new float[N+1];

        static {
            for (int i=0; i<=N; ++i) {
                float p=(float)i/N;
                float v=i<N/2 ? p*2 : p*2-1, u=1-v;
                bend[i]=i<N/2 ? v*v*(3*u+v) : u*u*(u+3*v);
                drift[i]=i<N/2 ? 3*u*u*v : -3*u*v*v;
                float arc=wave(p*TAU*.5f);
                sine[i]=arc*wave(p*9.4f);
                cosine[i]=arc*wave(p*9.4f+TAU*.25f);
            }
        }

        void set(float ax,float ay,float bx,float by,float cx,float cy,
                 float tx,float ty,float dx,float dy,float ex,float ey) {
            for (int q=0;q<=N;q++) {
                boolean early=q<N/2;
                float v=2f*q/N-(early ? 0 : 1);
                float u=1-v, a=u*u*u, b=3*u*u*v, c=3*u*v*v, d=v*v*v;
                baseX[q]=early ? ax*a+bx*b+(cx-tx)*c+cx*d : cx*a+(cx+tx)*b+dx*c+ex*d;
                baseY[q]=early ? ay*a+by*b+(cy-ty)*c+cy*d : cy*a+(cy+ty)*b+dy*c+ey*d;
            }
        }

        void sample(float phase) {
            float sx=21*wave(phase), sy=17*wave(phase*.8f+1.5f);
            for (int q=0;q<=N;q++) {
                x[q]=baseX[q]+sx*bend[q]-sy*drift[q];
                y[q]=baseY[q]+sy*bend[q]+sx*drift[q];
            }
        }

        void strand(float[] vertices, float phase, float width) {
            float ax=width*wave(phase+TAU*.25f), bx=width*wave(phase);
            float ay=width*wave(phase+.92f+TAU*.25f), by=width*wave(phase+.92f);
            float px=x[0], py=y[0];
            for (int i=1, j=0; i<=N; ++i) {
                vertices[j++]=px;
                vertices[j++]=py;
                px=x[i]+ax*sine[i]+bx*cosine[i];
                py=y[i]+ay*sine[i]+by*cosine[i];
                vertices[j++]=px;
                vertices[j++]=py;
            }
        }
    }

    private void flow(Canvas c,int id,float t) {
        Ribbon r=streams[id];
        float phase=id*1.92f+t*(.176f+.023f*id);
        r.sample(phase);
        // Lines are batched without building and rasterizing a new stroked
        // path for every moving filament. The same vertices guide the comets.
        int base=theme.dark ? 13 : 11;
        for (int j=0;j<4;j++) {
            r.strand(lines,j*.93f-phase*1.83f,8+j*4.9f);
            pen.setStyle(Paint.Style.STROKE);
            pen.setShader(falloff);
            if (j==0) {
                pen.setStrokeWidth(18);
                pen.setAlpha(6);
                c.drawLines(lines,pen);
            }
            pen.setStrokeWidth(1.04f+.31f*j);
            pen.setAlpha(base+j*4);
            c.drawLines(lines,pen);
            pen.setShader(null);
            pen.setStyle(Paint.Style.FILL);
            for (int p=j;p<20;p+=4) {
                float u=fract(t*(.058f+.004f*id)+p*.0513f+id*.37f);
                float pos=u*Ribbon.N;
                int q=Math.min(Ribbon.N-1,(int)pos), offset=q*4;
                float f=pos-q;
                float x=lines[offset]+(lines[offset+2]-lines[offset])*f;
                float y=lines[offset+1]+(lines[offset+3]-lines[offset+1])*f;
                float power=wave(u*TAU*.5f)*clarity(x,y);
                power *= power;
                if (power<.012f) continue;
                if (p%7==0) {
                    mote(c, x, y, 1.4f + power, power);
                    pen.setStrokeWidth(1.5f);
                    pen.setColor(tint(light,(int)(58*power)));
                    c.drawLine(x,y,lines[offset],lines[offset+1],pen);
                    for (int k=1;k<=3 && q>=k;++k) {
                        pen.setColor(tint(light,(int)((58-15*k)*power)));
                        c.drawLines(lines,offset-k*4,4,pen);
                    }
                } else {
                    pen.setColor(tint(white,(int)(196*power)));
                    c.drawCircle(x,y,1+(p%4)*.32f,pen);
                }
            }
        }
    }

    // A pair of grazing highlights travels along the painted rim. They move
    // more slowly than the individual sparks and fade before reaching the tips.
    private void rimLight(Canvas canvas,float t) {
        for (int i=0;i<2;i++) {
            float u=fract(.041f*t+i*.5f+.23f);
            float theta=-1.47f-4.42f*u;
            float power=wave(u*TAU*.5f);
            power*=power*(.64f+.17f*wave(1.13f*t+i*2.6f));
            float x=277*wave(theta+TAU*.25f), y=263*wave(theta);
            int mark=canvas.save();
            canvas.translate(x,y);
            canvas.rotate(theta*360/TAU+90);
            glow(canvas,0,0,140,36,(int)(174*power));
            glow(canvas,0,0,90,9,(int)(218*power));
            canvas.restoreToCount(mark);
        }
    }

    // Star dust runs along both sides of the fixed lunar arc. Each mote follows
    // its own track, slowing into the bright lower turn and fading at the tips.
    private void lunarDust(Canvas c,float t) {
        float a = 281, b = 260;
        pen.setStyle(Paint.Style.FILL);
        int count = theme.isFullEffects() ? 48 : 16;
        for (int i=0; i<count; ++i) {
            float seed=fract(i*.7548776f);
            float u=fract(i*.381966f+t*(.027f+seed*.025f));
            float life=wave(u*TAU*.5f);
            float theta=-1.47f-4.42f*u;
            float spread=(seed-.54f)*81*life;
            float x=(a+spread)*wave(theta+1.570796f);
            float y=(b+spread)*wave(theta);
            float flicker=.55f+.45f*wave(t*(.75f+1.13f*seed)+i*6.811f);
            float strength=life*(.38f+.62f*flicker);
            if (i%15==1) {
                mote(c, x, y, 1.3f + flicker, strength);
            } else {
                pen.setColor(tint(white,(int)(218*strength)));
                c.drawCircle(x,y,.75f+1.15f*seed,pen);
            }
        }
    }

    @Override protected void onDraw(Canvas c) {
        if (covered || unit<=0 || theme.isMinimalEffects() || !ValueAnimator.areAnimatorsEnabled()) {
            stop();
            return;
        }
        // Slow the paths, not vsync. No screen-wide pulse on a button press.
        float t = elapsedNanos * 1e-9f * .32f;
        int mark=c.save();
        c.translate(cx,cy);
        c.scale(unit,unit);
        int rear=c.save();
        c.clipOutPath(crystal);
        dust(c,t,false);
        if (theme.isFullEffects()) {
            flow(c,0,t);
            flow(c,1,t);
        }
        c.restoreToCount(rear);
        if (theme.isFullEffects()) {
            flow(c,2,t);
            flow(c,3,t);
            rimLight(c,t);
        }
        lunarDust(c,t);
        dust(c,t,true);
        c.restoreToCount(mark);
    }
}
