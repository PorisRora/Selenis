// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.drawable.Drawable;
import android.provider.Settings;
import android.view.Choreographer;
import android.view.View;

/**
 * Atmospheric full-bleed backdrop with performance-tiered ambient moonlight particles
 * (完整 / 淡化 / 极简), plus nocturnal & daylight ivory fallback stage artwork
 * and crisp bilinear cover presentation.
 */
final class StageBackdrop {
    private StageBackdrop() {}

    /** Fast 2-pass separable box blur on a small bitmap (144px wide) for silky ambient halo glow. */
    static Bitmap createAmbientBlur(Bitmap source) {
        if (source == null || source.isRecycled()) return null;
        int targetW = 144;
        int targetH = Math.max(48, Math.round(source.getHeight() * (targetW / (float) Math.max(1, source.getWidth()))));
        targetH = Math.min(targetH, 160);
        Bitmap small = Bitmap.createScaledBitmap(source, targetW, targetH, true);
        Bitmap out = small.copy(Bitmap.Config.ARGB_8888, true);
        if (small != source) small.recycle();
        if (out == null) return null;
        int w = out.getWidth();
        int h = out.getHeight();
        int[] pix = new int[w * h];
        int[] tmp = new int[w * h];
        out.getPixels(pix, 0, w, 0, 0, w, h);
        boxBlur(pix, tmp, w, h, 8);
        boxBlur(pix, tmp, w, h, 6);
        out.setPixels(pix, 0, w, 0, 0, w, h);
        return out;
    }

    private static void boxBlur(int[] src, int[] tmp, int w, int h, int radius) {
        int div = radius * 2 + 1;
        for (int y = 0; y < h; y++) {
            int row = y * w;
            int rSum = 0, gSum = 0, bSum = 0;
            for (int i = -radius; i <= radius; i++) {
                int c = src[row + clamp(i, 0, w - 1)];
                rSum += (c >> 16) & 0xFF;
                gSum += (c >> 8) & 0xFF;
                bSum += c & 0xFF;
            }
            for (int x = 0; x < w; x++) {
                tmp[row + x] = 0xFF000000 | ((rSum / div) << 16) | ((gSum / div) << 8) | (bSum / div);
                int outC = src[row + clamp(x - radius, 0, w - 1)];
                int inC = src[row + clamp(x + radius + 1, 0, w - 1)];
                rSum += ((inC >> 16) & 0xFF) - ((outC >> 16) & 0xFF);
                gSum += ((inC >> 8) & 0xFF) - ((outC >> 8) & 0xFF);
                bSum += (inC & 0xFF) - (outC & 0xFF);
            }
        }
        for (int x = 0; x < w; x++) {
            int rSum = 0, gSum = 0, bSum = 0;
            for (int i = -radius; i <= radius; i++) {
                int c = tmp[clamp(i, 0, h - 1) * w + x];
                rSum += (c >> 16) & 0xFF;
                gSum += (c >> 8) & 0xFF;
                bSum += c & 0xFF;
            }
            for (int y = 0; y < h; y++) {
                src[y * w + x] = 0xFF000000 | ((rSum / div) << 16) | ((gSum / div) << 8) | (bSum / div);
                int outC = tmp[clamp(y - radius, 0, h - 1) * w + x];
                int inC = tmp[clamp(y + radius + 1, 0, h - 1) * w + x];
                rSum += ((inC >> 16) & 0xFF) - ((outC >> 16) & 0xFF);
                gSum += ((inC >> 8) & 0xFF) - ((outC >> 8) & 0xFF);
                bSum += (inC & 0xFF) - (outC & 0xFF);
            }
        }
    }

    private static int clamp(int v, int min, int max) {
        return v < min ? min : (v > max ? max : v);
    }

    /**
     * Full-window atmospheric backdrop with zero-GC floating moonlight particle system.
     * - EFFECT_FULL: 32 layered motes + luminous bokeh orbs + 4-point star glints + blurred cover halo (60 Hz VSync).
     * - EFFECT_REDUCED: 12 gently faded flat motes at ~16–18 FPS via delayed Choreographer callback (low UI wakeups,
     *   zero per-frame Settings IPC, no cover blur or glow overdraw).
     * - EFFECT_MINIMAL: 0 particles, zero Choreographer callbacks, pure crisp 2-stop gradient.
     */
    static final class AmbientBackdropView extends View {
        private static final int FULL_PARTICLE_COUNT = 32;
        private static final int REDUCED_PARTICLE_COUNT = 12;
        private static final long REDUCED_FRAME_DELAY_MS = 55L; // ~16-18 FPS, sleeps UI thread between frames

        private final SelenisTheme theme;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private final Paint glowPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint scrimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint vignettePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint particlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint glintPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Rect srcRect = new Rect();
        private final RectF dstRect = new RectF();
        private final float density;

        // Pre-allocated flat particle pool (zero allocations during onDraw).
        // Indices [0..REDUCED_PARTICLE_COUNT-1] are balanced gentle motes (used by both Reduced & Full modes);
        // indices [REDUCED_PARTICLE_COUNT..FULL_PARTICLE_COUNT-1] add bokeh orbs & fine twinkling motes for Full mode.
        private final float[] px = new float[FULL_PARTICLE_COUNT];
        private final float[] py = new float[FULL_PARTICLE_COUNT];
        private final float[] vx = new float[FULL_PARTICLE_COUNT];
        private final float[] vy = new float[FULL_PARTICLE_COUNT];
        private final float[] radiusDp = new float[FULL_PARTICLE_COUNT];
        private final float[] baseAlpha = new float[FULL_PARTICLE_COUNT];
        private final float[] phase = new float[FULL_PARTICLE_COUNT];
        private final float[] twinkleRate = new float[FULL_PARTICLE_COUNT];
        private final float[] swayAmp = new float[FULL_PARTICLE_COUNT];
        private final float[] swayRate = new float[FULL_PARTICLE_COUNT];
        private final int[] colorIdx = new int[FULL_PARTICLE_COUNT];
        private final boolean[] bokeh = new boolean[FULL_PARTICLE_COUNT];
        private final boolean[] glint = new boolean[FULL_PARTICLE_COUNT];

        private Bitmap ambient;
        private int lastW = -1, lastH = -1;
        private Shader baseGrad, glow1, glow2, coverScrim, vignette;

        private boolean animationActive;
        private boolean systemAnimationsEnabled = true;
        private boolean viewVisible = true;
        private boolean frameScheduled;
        private long lastFrameNs;
        private float elapsedSec;

        private final Choreographer.FrameCallback frameCallback = new Choreographer.FrameCallback() {
            @Override
            public void doFrame(long frameTimeNanos) {
                frameScheduled = false;
                if (!shouldAnimate()) return;
                if (lastFrameNs == 0L) {
                    lastFrameNs = frameTimeNanos;
                }
                long dtNs = frameTimeNanos - lastFrameNs;
                lastFrameNs = frameTimeNanos;
                float dtSec = Math.min(0.12f, Math.max(0.001f, dtNs * 1e-9f));
                stepParticles(dtSec);
                invalidate();
                scheduleNextFrame();
            }
        };

        AmbientBackdropView(Context context, SelenisTheme theme) {
            super(context);
            this.theme = theme;
            this.density = context.getResources().getDisplayMetrics().density;
            glintPaint.setStyle(Paint.Style.STROKE);
            glintPaint.setStrokeCap(Paint.Cap.ROUND);
            initParticlePool();
        }

        private void initParticlePool() {
            long seed = 0x5E1E215L ^ (theme.tone * 0x9E3779B9L);
            for (int i = 0; i < FULL_PARTICLE_COUNT; i++) {
                boolean isReducedTier = i < REDUCED_PARTICLE_COUNT;
                boolean isBokehOrb = !isReducedTier && i >= (FULL_PARTICLE_COUNT - 8);
                bokeh[i] = isBokehOrb;
                glint[i] = !isReducedTier && !isBokehOrb && (i == 13 || i == 17 || i == 20 || i == 23);

                // Distribute particles organically across the viewport while ensuring generous framing
                // around the perimeter margins (top bar, left/right borders, bottom colophon).
                seed = nextRand(seed);
                float rx = randFloat(seed);
                seed = nextRand(seed);
                float ry = randFloat(seed);
                if (i % 3 != 2) {
                    // Perimeter-favored placement (left/right sidebands or top/bottom bands)
                    int edge = i % 4;
                    if (edge == 0) {
                        rx = 0.02f + rx * 0.14f;
                    } else if (edge == 1) {
                        rx = 0.84f + rx * 0.14f;
                    } else if (edge == 2) {
                        ry = 0.02f + ry * 0.16f;
                    } else {
                        ry = 0.86f + ry * 0.12f;
                    }
                }
                px[i] = rx;
                py[i] = ry;

                seed = nextRand(seed);
                vx[i] = (randFloat(seed) - 0.36f) * (isBokehOrb ? 0.0042f : 0.0078f);
                seed = nextRand(seed);
                vy[i] = -(0.0052f + randFloat(seed) * (isBokehOrb ? 0.0075f : 0.0135f));
                seed = nextRand(seed);
                if (isBokehOrb) {
                    radiusDp[i] = 5.0f + randFloat(seed) * 6.5f;
                    seed = nextRand(seed);
                    baseAlpha[i] = 0.11f + randFloat(seed) * 0.10f;
                } else if (isReducedTier) {
                    radiusDp[i] = 1.65f + randFloat(seed) * 1.45f;
                    seed = nextRand(seed);
                    baseAlpha[i] = 0.34f + randFloat(seed) * 0.24f;
                } else {
                    radiusDp[i] = 1.25f + randFloat(seed) * 2.05f;
                    seed = nextRand(seed);
                    baseAlpha[i] = 0.28f + randFloat(seed) * 0.34f;
                }
                seed = nextRand(seed);
                phase[i] = randFloat(seed) * 6.283185f;
                seed = nextRand(seed);
                twinkleRate[i] = 0.45f + randFloat(seed) * 0.90f;
                seed = nextRand(seed);
                swayAmp[i] = 0.004f + randFloat(seed) * 0.009f;
                seed = nextRand(seed);
                swayRate[i] = 0.25f + randFloat(seed) * 0.50f;
                colorIdx[i] = i % theme.particleColors.length;
            }
        }

        private static long nextRand(long s) {
            return (s * 6364136223846793005L + 1442695040888963407L);
        }

        private static float randFloat(long s) {
            return ((s >>> 40) & 0xFFFFFFL) / (float) 0x1000000L;
        }

        void setAmbientBitmap(Bitmap bmp) {
            ambient = bmp;
            invalidate();
        }

        void setAnimationActive(boolean active) {
            this.animationActive = active;
            if (active) refreshSystemAnimationScale();
            updateAnimationLoop();
        }

        private void refreshSystemAnimationScale() {
            try {
                float scale = Settings.Global.getFloat(
                        getContext().getContentResolver(), Settings.Global.ANIMATOR_DURATION_SCALE, 1f);
                systemAnimationsEnabled = scale > 0f;
            } catch (RuntimeException error) {
                LauncherWarning.ANIMATION_SCALE.report(error);
                systemAnimationsEnabled = true;
            }
        }

        private boolean shouldAnimate() {
            return animationActive && viewVisible && systemAnimationsEnabled
                    && isAttachedToWindow() && !theme.isMinimalEffects();
        }

        private void updateAnimationLoop() {
            if (shouldAnimate()) {
                lastFrameNs = 0L;
                scheduleNextFrame();
            } else {
                cancelFrame();
            }
        }

        private void scheduleNextFrame() {
            if (frameScheduled) return;
            frameScheduled = true;
            if (theme.isReducedEffects()) {
                Choreographer.getInstance().postFrameCallbackDelayed(frameCallback, REDUCED_FRAME_DELAY_MS);
            } else {
                Choreographer.getInstance().postFrameCallback(frameCallback);
            }
        }

        private void cancelFrame() {
            if (frameScheduled) {
                Choreographer.getInstance().removeFrameCallback(frameCallback);
                frameScheduled = false;
            }
            lastFrameNs = 0L;
        }

        @Override
        protected void onAttachedToWindow() {
            super.onAttachedToWindow();
            viewVisible = getVisibility() == VISIBLE && getWindowVisibility() == VISIBLE;
            refreshSystemAnimationScale();
            updateAnimationLoop();
        }

        @Override
        protected void onVisibilityChanged(View changedView, int visibility) {
            super.onVisibilityChanged(changedView, visibility);
            viewVisible = (visibility == VISIBLE) && (getWindowVisibility() == VISIBLE);
            updateAnimationLoop();
        }

        @Override
        protected void onWindowVisibilityChanged(int visibility) {
            super.onWindowVisibilityChanged(visibility);
            viewVisible = (visibility == VISIBLE) && (getVisibility() == VISIBLE);
            updateAnimationLoop();
        }

        @Override
        protected void onDetachedFromWindow() {
            cancelFrame();
            super.onDetachedFromWindow();
        }

        private void stepParticles(float dtSec) {
            elapsedSec += dtSec;
            int count = theme.isReducedEffects() ? REDUCED_PARTICLE_COUNT : FULL_PARTICLE_COUNT;
            float speedScale = theme.isReducedEffects() ? 0.55f : 1.0f;
            for (int i = 0; i < count; i++) {
                px[i] += vx[i] * dtSec * speedScale;
                py[i] += vy[i] * dtSec * speedScale;
                if (py[i] < -0.04f) {
                    py[i] = 1.04f;
                } else if (py[i] > 1.06f) {
                    py[i] = -0.02f;
                }
                if (px[i] < -0.04f) {
                    px[i] = 1.04f;
                } else if (px[i] > 1.04f) {
                    px[i] = -0.04f;
                }
            }
        }

        private void rebuildShaders(int w, int h) {
            lastW = w;
            lastH = h;
            baseGrad = new LinearGradient(0, 0, 0, h, theme.canvasTop, theme.canvasBottom, Shader.TileMode.CLAMP);
            float r1 = Math.max(w, h) * 0.68f;
            glow1 = new RadialGradient(
                    w * 0.80f, h * 0.14f, r1,
                    theme.glowPrimary, Color.TRANSPARENT, Shader.TileMode.CLAMP);
            float r2 = Math.max(w, h) * 0.60f;
            glow2 = new RadialGradient(
                    w * 0.16f, h * 0.88f, r2,
                    theme.glowSecondary, Color.TRANSPARENT, Shader.TileMode.CLAMP);
            if (theme.dark) {
                coverScrim = new LinearGradient(
                        0, 0, 0, h,
                        new int[]{
                            SelenisTheme.withAlpha(theme.canvasTop, 0x9A),
                            SelenisTheme.withAlpha(theme.canvasBottom, 0xB8),
                            SelenisTheme.withAlpha(theme.canvasBottom, 0xE6)
                        },
                        new float[]{0f, 0.52f, 1f},
                        Shader.TileMode.CLAMP);
                vignette = new RadialGradient(
                        w * 0.5f, h * 0.48f, Math.max(w, h) * 0.78f,
                        new int[]{Color.TRANSPARENT, SelenisTheme.withAlpha(theme.canvasBottom, 0x52)},
                        new float[]{0.48f, 1f},
                        Shader.TileMode.CLAMP);
            } else {
                // Soft translucent ivory wash over blurred cover art for daylight elegance
                coverScrim = new LinearGradient(
                        0, 0, 0, h,
                        new int[]{
                            SelenisTheme.withAlpha(theme.canvasTop, 0xC8),
                            SelenisTheme.withAlpha(theme.canvasTop, 0xD6),
                            SelenisTheme.withAlpha(theme.canvasBottom, 0xE8)
                        },
                        new float[]{0f, 0.52f, 1f},
                        Shader.TileMode.CLAMP);
                vignette = new RadialGradient(
                        w * 0.5f, h * 0.45f, Math.max(w, h) * 0.82f,
                        new int[]{Color.TRANSPARENT, SelenisTheme.withAlpha(0xFFCBC1AC, 0x36)},
                        new float[]{0.55f, 1f},
                        Shader.TileMode.CLAMP);
            }
        }

        @Override
        protected void onDraw(Canvas canvas) {
            int w = getWidth();
            int h = getHeight();
            if (w <= 0 || h <= 0) return;
            if (w != lastW || h != lastH) rebuildShaders(w, h);

            paint.setShader(baseGrad);
            canvas.drawRect(0, 0, w, h, paint);
            paint.setShader(null);

            if (theme.allowAmbientCoverBlur() && ambient != null && !ambient.isRecycled()) {
                drawCenterCrop(canvas, ambient, w, h, paint, srcRect, dstRect, theme.dark ? 152 : 118);
                scrimPaint.setShader(coverScrim);
                canvas.drawRect(0, 0, w, h, scrimPaint);
            } else if (!theme.isMinimalEffects()) {
                glowPaint.setShader(glow1);
                canvas.drawRect(0, 0, w, h, glowPaint);
                if (theme.isFullEffects()) {
                    glowPaint.setShader(glow2);
                    canvas.drawRect(0, 0, w, h, glowPaint);
                }
            }

            if (!theme.isMinimalEffects()) {
                drawAmbientParticles(canvas, w, h);
                vignettePaint.setShader(vignette);
                canvas.drawRect(0, 0, w, h, vignettePaint);
            }
        }

        private void drawAmbientParticles(Canvas canvas, int w, int h) {
            boolean reduced = theme.isReducedEffects();
            int count = reduced ? REDUCED_PARTICLE_COUNT : FULL_PARTICLE_COUNT;
            float fadeFactor = reduced ? 0.58f : 1.0f;
            float themeAlphaScale = theme.dark ? 1.0f : 1.06f;
            int[] palette = theme.particleColors;

            for (int i = 0; i < count; i++) {
                float sway = (float) Math.sin(elapsedSec * swayRate[i] + phase[i]) * swayAmp[i];
                float cx = (px[i] + sway) * w;
                float cy = py[i] * h;
                float pulse = 0.62f + 0.38f * (float) Math.sin(elapsedSec * twinkleRate[i] + phase[i] * 1.7f);
                float alphaF = baseAlpha[i] * pulse * fadeFactor * themeAlphaScale;
                int alpha = Math.max(0, Math.min(255, Math.round(alphaF * 255f)));
                if (alpha <= 2) continue;

                int baseColor = palette[colorIdx[i]];
                float rPx = radiusDp[i] * density;

                if (!reduced && bokeh[i]) {
                    // Soft double-layer bokeh orb (outer mist halo + crisp core)
                    particlePaint.setColor(SelenisTheme.withAlpha(baseColor, Math.max(3, alpha * 2 / 5)));
                    canvas.drawCircle(cx, cy, rPx * 1.9f, particlePaint);
                    particlePaint.setColor(SelenisTheme.withAlpha(baseColor, alpha));
                    canvas.drawCircle(cx, cy, rPx, particlePaint);
                } else {
                    // Crisp dust mote (single draw pass in reduced mode)
                    float drawR = reduced ? Math.min(rPx, 2.5f * density) : rPx;
                    particlePaint.setColor(SelenisTheme.withAlpha(baseColor, alpha));
                    canvas.drawCircle(cx, cy, drawR, particlePaint);
                    // Subtle 4-point star glint on select hero motes in Full mode only
                    if (!reduced && glint[i]) {
                        float arm = drawR * 2.6f;
                        glintPaint.setStrokeWidth(Math.max(1f, 0.72f * density));
                        glintPaint.setColor(SelenisTheme.withAlpha(baseColor, Math.max(6, alpha * 3 / 4)));
                        canvas.drawLine(cx - arm, cy, cx + arm, cy, glintPaint);
                        canvas.drawLine(cx, cy - arm, cx, cy + arm, glintPaint);
                    }
                }
            }
        }
    }

    /** Crisp 16:9 hero stage artwork: real game cover OR generative nocturnal / daylight moon-silk atelier. */
    static final class HeroStageArtworkView extends View {
        private static final float[][] STARS = {
            {0.13f, 0.24f, 1.05f, 0.46f}, {0.25f, 0.36f, 0.85f, 0.30f}, {0.38f, 0.18f, 1.15f, 0.42f},
            {0.51f, 0.29f, 0.80f, 0.26f}, {0.60f, 0.14f, 1.10f, 0.44f}, {0.88f, 0.21f, 0.95f, 0.38f},
            {0.18f, 0.49f, 0.75f, 0.24f}, {0.45f, 0.43f, 0.85f, 0.24f}, {0.90f, 0.47f, 1.00f, 0.34f},
            {0.31f, 0.12f, 0.75f, 0.28f}, {0.67f, 0.58f, 0.85f, 0.25f}
        };

        private final SelenisTheme theme;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private final Paint decoPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint ringPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint silkRimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint scrimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Rect srcRect = new Rect();
        private final RectF dstRect = new RectF();
        private final Path wavePath1 = new Path();
        private final Path crestPath1 = new Path();
        private final Path wavePath2 = new Path();
        private final Path crestPath2 = new Path();
        private final boolean overlayBottomScrim;
        private Bitmap cover;
        private final Drawable crescentMark;
        private int lastW = -1, lastH = -1;
        private Shader topScrimShader, coverBottomScrimShader, lightFallbackBottomScrimShader;
        private Shader bgShader, outerHaloShader, innerHaloShader;
        private Shader ring1Shader, ring2Shader, horizonArcShader;
        private Shader silk1FillShader, silk1RimShader, silk2FillShader, silk2RimShader;

        HeroStageArtworkView(Context context, SelenisTheme theme, boolean overlayBottomScrim) {
            super(context);
            this.theme = theme;
            this.overlayBottomScrim = overlayBottomScrim;
            this.crescentMark = context.getDrawable(
                    theme.dark ? R.drawable.selenis_foreground : R.drawable.selenis_crescent_light);
            ringPaint.setStyle(Paint.Style.STROKE);
            silkRimPaint.setStyle(Paint.Style.STROKE);
        }

        void setCoverBitmap(Bitmap bmp) {
            cover = bmp;
            invalidate();
        }

        boolean hasCover() {
            return cover != null && !cover.isRecycled();
        }

        private void rebuildGeometry(int w, int h) {
            lastW = w;
            lastH = h;
            int darkScrimBase = theme.dark ? theme.canvasBottom : 0xFF0E1D18;
            topScrimShader = new LinearGradient(
                    0, 0, 0, h * 0.28f,
                    SelenisTheme.withAlpha(darkScrimBase, 0x6A), Color.TRANSPARENT, Shader.TileMode.CLAMP);
            coverBottomScrimShader = new LinearGradient(
                    0, h * 0.42f, 0, h,
                    new int[]{
                        Color.TRANSPARENT,
                        SelenisTheme.withAlpha(darkScrimBase, 0x22),
                        SelenisTheme.withAlpha(darkScrimBase, 0x7A),
                        SelenisTheme.withAlpha(darkScrimBase, 0xD4),
                        SelenisTheme.withAlpha(darkScrimBase, 0xF4)
                    },
                    new float[]{0f, 0.26f, 0.54f, 0.78f, 1f},
                    Shader.TileMode.CLAMP);
            lightFallbackBottomScrimShader = new LinearGradient(
                    0, h * 0.50f, 0, h,
                    new int[]{
                        Color.TRANSPARENT,
                        0x28FAF7EF,
                        0x92F7F3EA,
                        0xDCF2ECE0
                    },
                    new float[]{0f, 0.34f, 0.72f, 1f},
                    Shader.TileMode.CLAMP);

            float moonX = w * 0.74f;
            float moonY = h * 0.37f;
            float minDim = Math.min(w, h);

            if (!theme.dark) {
                // Daylight Ivory Porcelain & Celadon Silk Atelier
                bgShader = new LinearGradient(
                        0, 0, w * 0.55f, h,
                        new int[]{0xFFFCF9F2, 0xFFF2F4EE, 0xFFE6EEE7},
                        new float[]{0f, 0.54f, 1f},
                        Shader.TileMode.CLAMP);
                outerHaloShader = new RadialGradient(
                        moonX, moonY, minDim * 0.85f,
                        new int[]{0x70FFFFFF, 0x32C4DDD0, Color.TRANSPARENT},
                        new float[]{0f, 0.42f, 1f},
                        Shader.TileMode.CLAMP);
                innerHaloShader = new RadialGradient(
                        moonX, moonY, minDim * 0.34f,
                        new int[]{0x64FFFFFF, Color.TRANSPARENT},
                        new float[]{0f, 1f},
                        Shader.TileMode.CLAMP);
                ring1Shader = new LinearGradient(
                        moonX - minDim * 0.42f, moonY - minDim * 0.42f,
                        moonX + minDim * 0.42f, moonY + minDim * 0.42f,
                        new int[]{0x64315246, 0x36698675, 0x24B89855},
                        new float[]{0f, 0.52f, 1f},
                        Shader.TileMode.CLAMP);
                ring2Shader = new LinearGradient(
                        moonX - minDim * 0.55f, moonY - minDim * 0.35f,
                        moonX + minDim * 0.55f, moonY + minDim * 0.55f,
                        new int[]{0x42698675, 0x24315246, 0x36B89855},
                        new float[]{0f, 0.5f, 1f},
                        Shader.TileMode.CLAMP);
                horizonArcShader = new LinearGradient(
                        0, h * 0.25f, w, h * 0.80f,
                        new int[]{Color.TRANSPARENT, 0x42698675, Color.TRANSPARENT},
                        new float[]{0f, 0.55f, 1f},
                        Shader.TileMode.CLAMP);
                silk1FillShader = new LinearGradient(
                        0, h * 0.46f, w, h * 0.86f,
                        new int[]{0x2289B3A2, 0x469EC4B4, 0x26EAE2CE},
                        new float[]{0f, 0.52f, 1f},
                        Shader.TileMode.CLAMP);
                silk1RimShader = new LinearGradient(
                        0, h * 0.5f, w, h * 0.5f,
                        new int[]{Color.TRANSPARENT, 0xB8FFFFFF, 0x6EB89855, Color.TRANSPARENT},
                        new float[]{0f, 0.34f, 0.72f, 1f},
                        Shader.TileMode.CLAMP);
                silk2FillShader = new LinearGradient(
                        0, h * 0.58f, w, h * 0.96f,
                        new int[]{0x42B5CCC0, 0x2884A8B8, 0x38F6F0E0},
                        new float[]{0f, 0.5f, 1f},
                        Shader.TileMode.CLAMP);
                silk2RimShader = new LinearGradient(
                        0, h * 0.65f, w, h * 0.65f,
                        new int[]{Color.TRANSPARENT, 0x98FFFFFF, 0x56698675, Color.TRANSPARENT},
                        new float[]{0f, 0.45f, 0.78f, 1f},
                        Shader.TileMode.CLAMP);
            } else {
                int topC, midC, botC, silkA, silkB;
                if (theme.tone == SelenisTheme.TONE_INDIGO_MIST) {
                    topC = 0xFF15273D;
                    midC = 0xFF0C1829;
                    botC = 0xFF070E18;
                    silkA = 0x2C96BDD8;
                    silkB = 0x1CC9DCE8;
                } else if (theme.tone == SelenisTheme.TONE_OBSIDIAN) {
                    topC = 0xFF1A1E24;
                    midC = 0xFF101318;
                    botC = 0xFF080A0D;
                    silkA = 0x24A8B8B0;
                    silkB = 0x1CF2E8D0;
                } else {
                    topC = 0xFF14332C;
                    midC = 0xFF0C201C;
                    botC = 0xFF06110F;
                    silkA = 0x2C8DB7C8;
                    silkB = 0x1EA2C4B0;
                }
                bgShader = new LinearGradient(
                        0, 0, w * 0.45f, h,
                        new int[]{topC, midC, botC},
                        new float[]{0f, 0.52f, 1f},
                        Shader.TileMode.CLAMP);
                outerHaloShader = new RadialGradient(
                        moonX, moonY, minDim * 0.85f,
                        new int[]{0x38F4ECDA, 0x169FB7A5, Color.TRANSPARENT},
                        new float[]{0f, 0.40f, 1f},
                        Shader.TileMode.CLAMP);
                innerHaloShader = new RadialGradient(
                        moonX, moonY, minDim * 0.34f,
                        new int[]{0x34FFF9E8, Color.TRANSPARENT},
                        new float[]{0f, 1f},
                        Shader.TileMode.CLAMP);
                ring1Shader = new LinearGradient(
                        moonX - minDim * 0.42f, moonY - minDim * 0.42f,
                        moonX + minDim * 0.42f, moonY + minDim * 0.42f,
                        new int[]{0x34F5EFE0, 0x129FB7A5, 0x05F5EFE0},
                        new float[]{0f, 0.52f, 1f},
                        Shader.TileMode.CLAMP);
                ring2Shader = new LinearGradient(
                        moonX - minDim * 0.55f, moonY - minDim * 0.35f,
                        moonX + minDim * 0.55f, moonY + minDim * 0.55f,
                        new int[]{0x20DCE8E0, 0x0A9FB7A5, 0x18F5EFE0},
                        new float[]{0f, 0.5f, 1f},
                        Shader.TileMode.CLAMP);
                horizonArcShader = new LinearGradient(
                        0, h * 0.25f, w, h * 0.80f,
                        new int[]{Color.TRANSPARENT, 0x1CF2E9D1, Color.TRANSPARENT},
                        new float[]{0f, 0.55f, 1f},
                        Shader.TileMode.CLAMP);
                silk1FillShader = new LinearGradient(
                        0, h * 0.46f, w, h * 0.86f,
                        new int[]{0x0693B6CA, silkA, 0x089FB7A5},
                        new float[]{0f, 0.52f, 1f},
                        Shader.TileMode.CLAMP);
                silk1RimShader = new LinearGradient(
                        0, h * 0.5f, w, h * 0.5f,
                        new int[]{Color.TRANSPARENT, 0x42D8EAE6, 0x2AF2E9D1, Color.TRANSPARENT},
                        new float[]{0f, 0.34f, 0.72f, 1f},
                        Shader.TileMode.CLAMP);
                silk2FillShader = new LinearGradient(
                        0, h * 0.58f, w, h * 0.96f,
                        new int[]{silkB, 0x0C648497, 0x1AF2E9D1},
                        new float[]{0f, 0.5f, 1f},
                        Shader.TileMode.CLAMP);
                silk2RimShader = new LinearGradient(
                        0, h * 0.65f, w, h * 0.65f,
                        new int[]{Color.TRANSPARENT, 0x30F2E9D1, 0x24A8C7D8, Color.TRANSPARENT},
                        new float[]{0f, 0.45f, 0.78f, 1f},
                        Shader.TileMode.CLAMP);
            }

            wavePath1.reset();
            wavePath1.moveTo(0, h * 0.67f);
            wavePath1.cubicTo(w * 0.26f, h * 0.47f, w * 0.58f, h * 0.79f, w, h * 0.51f);
            wavePath1.lineTo(w, h);
            wavePath1.lineTo(0, h);
            wavePath1.close();

            crestPath1.reset();
            crestPath1.moveTo(0, h * 0.67f);
            crestPath1.cubicTo(w * 0.26f, h * 0.47f, w * 0.58f, h * 0.79f, w, h * 0.51f);

            wavePath2.reset();
            wavePath2.moveTo(0, h * 0.77f);
            wavePath2.cubicTo(w * 0.34f, h * 0.62f, w * 0.68f, h * 0.90f, w, h * 0.64f);
            wavePath2.lineTo(w, h);
            wavePath2.lineTo(0, h);
            wavePath2.close();

            crestPath2.reset();
            crestPath2.moveTo(0, h * 0.77f);
            crestPath2.cubicTo(w * 0.34f, h * 0.62f, w * 0.68f, h * 0.90f, w, h * 0.64f);

            if (crescentMark != null) {
                int markSize = Math.round(minDim * 0.38f);
                int left = Math.round(moonX - markSize * 0.5f);
                int top = Math.round(moonY - markSize * 0.5f);
                crescentMark.setBounds(left, top, left + markSize, top + markSize);
            }
        }

        @Override
        protected void onDraw(Canvas canvas) {
            int w = getWidth();
            int h = getHeight();
            if (w <= 0 || h <= 0) return;
            if (w != lastW || h != lastH) rebuildGeometry(w, h);

            boolean showingCover = hasCover();
            if (showingCover) {
                drawCenterCrop(canvas, cover, w, h, paint, srcRect, dstRect, 255);
                scrimPaint.setShader(topScrimShader);
                canvas.drawRect(0, 0, w, h * 0.28f, scrimPaint);
            } else {
                drawAtelierArt(canvas, w, h);
            }

            if (overlayBottomScrim) {
                if (!showingCover && !theme.dark) {
                    scrimPaint.setShader(lightFallbackBottomScrimShader);
                    canvas.drawRect(0, h * 0.48f, w, h, scrimPaint);
                } else {
                    scrimPaint.setShader(coverBottomScrimShader);
                    canvas.drawRect(0, h * 0.42f, w, h, scrimPaint);
                }
            }
        }

        private void drawAtelierArt(Canvas canvas, int w, int h) {
            float d = getResources().getDisplayMetrics().density;
            float moonX = w * 0.74f;
            float moonY = h * 0.37f;
            float minDim = Math.min(w, h);

            decoPaint.setShader(bgShader);
            canvas.drawRect(0, 0, w, h, decoPaint);

            if (!theme.isMinimalEffects()) {
                decoPaint.setShader(outerHaloShader);
                canvas.drawCircle(moonX, moonY, minDim * 0.85f, decoPaint);

                if (theme.isFullEffects()) {
                    decoPaint.setShader(innerHaloShader);
                    canvas.drawCircle(moonX, moonY, minDim * 0.34f, decoPaint);
                }
            }
            decoPaint.setShader(null);

            ringPaint.setStrokeWidth(Math.max(1f, 0.85f * d));
            ringPaint.setShader(ring1Shader);
            canvas.drawCircle(moonX, moonY, minDim * 0.31f, ringPaint);

            if (!theme.isMinimalEffects()) {
                ringPaint.setStrokeWidth(Math.max(1f, 0.7f * d));
                ringPaint.setShader(ring2Shader);
                canvas.drawCircle(moonX, moonY, minDim * 0.46f, ringPaint);
            }
            if (theme.isFullEffects()) {
                ringPaint.setShader(horizonArcShader);
                canvas.drawCircle(w * 0.52f, h * 1.88f, minDim * 1.42f, ringPaint);
            }
            ringPaint.setShader(null);

            decoPaint.setShader(silk1FillShader);
            canvas.drawPath(wavePath1, decoPaint);
            silkRimPaint.setStrokeWidth(Math.max(1f, 0.9f * d));
            silkRimPaint.setShader(silk1RimShader);
            canvas.drawPath(crestPath1, silkRimPaint);

            if (!theme.isMinimalEffects()) {
                decoPaint.setShader(silk2FillShader);
                canvas.drawPath(wavePath2, decoPaint);
                silkRimPaint.setShader(silk2RimShader);
                canvas.drawPath(crestPath2, silkRimPaint);
            }
            decoPaint.setShader(null);
            silkRimPaint.setShader(null);

            if (crescentMark != null) {
                crescentMark.setAlpha(242);
                crescentMark.draw(canvas);
                crescentMark.setAlpha(255);
            }

            if (!theme.isMinimalEffects()) {
                int starLimit = theme.isReducedEffects() ? 5 : STARS.length;
                int starRgb = theme.dark ? 0x00F5EFE0 : 0x009B7A3B;
                for (int i = 0; i < starLimit; i++) {
                    float[] s = STARS[i];
                    int a = Math.round(255 * s[3] * (theme.isReducedEffects() ? 0.65f : 1.0f));
                    decoPaint.setColor((a << 24) | starRgb);
                    canvas.drawCircle(w * s[0], h * s[1], s[2] * d, decoPaint);
                }
                if (theme.isFullEffects()) {
                    drawStarGlint(canvas, w * 0.38f, h * 0.18f, 4.2f * d,
                            theme.dark ? 0x55F5EFE0 : 0x62B58F48, d);
                    drawStarGlint(canvas, w * 0.88f, h * 0.21f, 3.4f * d,
                            theme.dark ? 0x45DCECE6 : 0x54598573, d);
                }
            }
        }

        private void drawStarGlint(Canvas canvas, float cx, float cy, float arm, int color, float density) {
            silkRimPaint.setShader(null);
            silkRimPaint.setColor(color);
            silkRimPaint.setStrokeWidth(Math.max(1f, 0.75f * density));
            canvas.drawLine(cx - arm, cy, cx + arm, cy, silkRimPaint);
            canvas.drawLine(cx, cy - arm, cx, cy + arm, silkRimPaint);
        }
    }

    private static void drawCenterCrop(Canvas canvas, Bitmap bmp, int viewW, int viewH,
                                       Paint paint, Rect src, RectF dst, int alpha) {
        int bw = bmp.getWidth();
        int bh = bmp.getHeight();
        if (bw <= 0 || bh <= 0) return;
        float viewRatio = viewW / (float) viewH;
        float bmpRatio = bw / (float) bh;
        if (bmpRatio > viewRatio) {
            int cropW = Math.round(bh * viewRatio);
            int left = (bw - cropW) / 2;
            src.set(left, 0, left + cropW, bh);
        } else {
            int cropH = Math.round(bw / viewRatio);
            int top = (bh - cropH) / 2;
            src.set(0, top, bw, top + cropH);
        }
        dst.set(0, 0, viewW, viewH);
        paint.setAlpha(alpha);
        canvas.drawBitmap(bmp, src, dst, paint);
        paint.setAlpha(255);
    }
}
