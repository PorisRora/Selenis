// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.BitmapShader;
import android.content.res.Resources;
import android.graphics.LightingColorFilter;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.view.View;
import android.view.animation.PathInterpolator;

/** Full-bleed painting, streaming light and controls have independent display lists. */
final class StageBackdrop {
    private StageBackdrop() {}

    static Bitmap libraryPreview(Bitmap source) {
        Bitmap preview = Bitmap.createBitmap(384, 216, Bitmap.Config.ARGB_8888);
        drawCenterCrop(new Canvas(preview), source, 384, 216, new Paint(Paint.FILTER_BITMAP_FLAG),
                new Rect(), new RectF(), 255);
        return preview;
    }

    private static int skyId(int tone) {
        switch (tone) {
            case SelenisTheme.TONE_MOON_IVORY: return R.drawable.scene_sky_opal;
            case SelenisTheme.TONE_INDIGO_MIST: return R.drawable.scene_sky_violet;
            case SelenisTheme.TONE_OBSIDIAN: return R.drawable.scene_sky_gold;
            default: return R.drawable.scene_sky_blue;
        }
    }

    private static Bitmap decode(Resources res, int id, int sample) {
        BitmapFactory.Options options = new BitmapFactory.Options();
        options.inScaled = false;
        options.inSampleSize = sample;
        try {
            Bitmap image = BitmapFactory.decodeResource(res, id, options);
            if (image != null && sample == 1) image.prepareToDraw();
            return image;
        } catch (RuntimeException | OutOfMemoryError error) {
            android.util.Log.w("Selenis", "THEME_IMAGE_UNAVAILABLE");
            return null;
        }
    }

    // One serial worker per Activity. Only the far plane depends on the palette.
    // Switching themes cannot recycle a foreground already in a display list.
    static final class Studio {
        private Bitmap arc, veil;

        Composition load(Resources res, int tone, int sample) {
            if (arc == null) arc = decode(res, R.drawable.selenis_lunar_arc, sample);
            if (veil == null) veil = decode(res, R.drawable.selenis_veil, sample);
            Bitmap sky = decode(res, skyId(tone), sample);
            return sky != null ? new Composition(sky, arc, veil, tone) : null;
        }
    }

    static final class Composition {
        final Bitmap sky;
        private final Bitmap moon, veil;
        private final Paint arcInk = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private final Paint silk = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private final RectF moonBox = new RectF(), veilBox = new RectF();

        Composition(Bitmap sky, Bitmap moon, Bitmap veil, int tone) {
            this.sky = sky;
            this.moon = moon;
            this.veil = veil;
            boolean light = tone == SelenisTheme.TONE_MOON_IVORY;
            boolean gold = tone == SelenisTheme.TONE_OBSIDIAN;
            boolean teal = tone == SelenisTheme.TONE_PINE_NIGHT;
            silk.setAlpha(light ? 173 : gold ? 59 : 68);
            int wash = light ? 0xFFFFFCFF : gold ? 0xFFFFBD73 : teal ? 0xFF70DFF1 : 0xFFCEA4FF;
            silk.setColorFilter(new LightingColorFilter(wash, 0));
            if (gold) arcInk.setColorFilter(new LightingColorFilter(0xFFFFDAAA, 0x120700));
            if (teal) arcInk.setColorFilter(new LightingColorFilter(0xFFCFF7FF, 0x001211));
        }

        void place(float x, float y, float radius, float w, float h, boolean wide, float drift) {
            // Optical centre of the faceted arc, with room for transparent dust.
            float half = radius * 1.175f;
            moonBox.set(x-half,y-half,x+half,y+half);
            float span = Math.max(w*1.17f, Math.min(h*1.28f,radius*5.6f));
            float height = span * .4263f;
            float left = wide ? (w-span)*.44f + drift : x-span*.58f;
            float top = y + radius*.98f - height*.72f;
            veilBox.set(left,top,left+span,top+height);
        }

        void paintForeground(Canvas c) {
            if (veil != null) c.drawBitmap(veil, null, veilBox, silk);
            if (moon != null) c.drawBitmap(moon, null, moonBox, arcInk);
        }
    }

    // Settings samples use the same artwork without opening a full-size scene.
    static Bitmap preview(Resources res, Studio studio, int tone, boolean wide, int sample) {
        Composition c = studio.load(res,tone,sample);
        if (c == null) return null;
        try {
            int h = Math.max(96,c.sky.getHeight());
            int w = wide ? h*2 : Math.round(h*1.22f);
            Bitmap tile = Bitmap.createBitmap(w,h,Bitmap.Config.ARGB_8888);
            Canvas canvas = new Canvas(tile);
            drawCenterCrop(canvas,c.sky,w,h,new Paint(Paint.FILTER_BITMAP_FLAG),
                    new Rect(),new RectF(),255);
            c.place(w*.5f,h*.49f,h*.36f,w,h,wide,0f);
            c.paintForeground(canvas);
            return tile;
        } catch (RuntimeException | OutOfMemoryError error) {
            LauncherWarning.COVER_FILE.report(error);
            return null;
        } finally {
            c.sky.recycle();
        }
    }

    // All planes share one framing transform. A real cover stays inside its own safe rectangle.
    static final class HeroStageArtworkView extends View {
        private SelenisTheme theme;
        private final Paint previous = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private ValueAnimator dissolve;
        private final boolean wide;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private final Rect room = new Rect();
        private final RectF far = new RectF();
        private final StageLayout.Framing framing = new StageLayout.Framing();
        private int cardTop;
        private final RectF photo = new RectF();
        private final Rect safe = new Rect();
        private Bitmap cover;
        private Composition scene;
        private Bitmap departing;
        private CelestialStage lights;
        private final float dp;

        private View landingPane;
        private Bitmap frost;
        private BitmapShader frostShader;
        private int[] samples, scratch;
        private boolean sampleDirty = true;
        private boolean useSimpleGlass;
        private final int[] position = new int[2];
        private final Matrix align = new Matrix();
        private final Paint frostPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);

        void attachLandingPane(View pane) {
            landingPane = pane;
        }

        // Blur a small copy of the entire sky once. The glass follows its crop via
        // a shader transform, even while the card and the camera are moving.
        private void prepareFrost() {
            Bitmap sky = scene.sky;
            float scale = Math.min(1f, 320f / Math.max(sky.getWidth(), sky.getHeight()));
            int w = Math.max(1, Math.round(sky.getWidth() * scale));
            int h = Math.max(1, Math.round(sky.getHeight() * scale));
            if (frost == null || frost.getWidth() != w || frost.getHeight() != h) {
                frost = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                samples = new int[w * h];
                scratch = new int[w * h];
                frostShader = new BitmapShader(frost, Shader.TileMode.CLAMP, Shader.TileMode.CLAMP);
                frostPaint.setShader(frostShader);
            }
            Canvas plate = new Canvas(frost);
            plate.drawBitmap(sky, null, new Rect(0, 0, w, h), paint);
            frost.getPixels(samples, 0, w, 0, 0, w, h);
            int radius = Math.max(1, Math.min(5, Math.round(dp * 14 * w / Math.max(1f, far.width()))));
            for (int i = 0; i < 2; ++i) {
                blurAndTranspose(samples, scratch, w, h, radius);
                blurAndTranspose(scratch, samples, h, w, radius);
            }
            frost.setPixels(samples, 0, w, 0, 0, w, h);
            sampleDirty = false;
        }

        // One running sum per channel, repeated in the other direction. Clamp the four edges.
        private static void blurAndTranspose(int[] src, int[] dst, int w, int h, int radius) {
            int window = 2 * radius + 1;
            for (int y = 0; y < h; y++) {
                int row = y * w;
                int r = 0, g = 0, b = 0;
                for (int x = -radius; x < w + radius; x++) {
                    int entering = src[row + Math.max(0, Math.min(x, w - 1))];
                    r += (entering >>> 16) & 255;
                    g += (entering >>> 8) & 255;
                    b += entering & 255;
                    if (x < radius) continue;
                    dst[(x - radius) * h + y] = 0xff000000 | (((r + radius) / window) << 16)
                            | (((g + radius) / window) << 8) | ((b + radius) / window);
                    int leaving = src[row + Math.max(0, x - 2 * radius)];
                    r -= (leaving >>> 16) & 255;
                    g -= (leaving >>> 8) & 255;
                    b -= leaving & 255;
                }
            }
        }

        void drawFrost(Canvas canvas, View pane, RectF rect, float radius, int alpha) {
            if (scene == null || far.isEmpty() || !theme.isFullEffects() || useSimpleGlass || room.isEmpty()
                    || getWidth() <= 0 || getHeight() <= 0 || !isAttachedToWindow()) return;
            if (sampleDirty) {
                try {
                    prepareFrost();
                } catch (OutOfMemoryError | RuntimeException error) {
                    useSimpleGlass = true;
                    frostPaint.setShader(null);
                    frostShader = null;
                    frost = null;
                    samples = scratch = null;
                    android.util.Log.w("Selenis", "THEME_FROST_UNAVAILABLE", error);
                    return;
                }
            }
            // A dialog and the launcher have different window origins.
            pane.getLocationOnScreen(position);
            int left = position[0], top = position[1];
            getLocationOnScreen(position);
            align.setScale(far.width() / frost.getWidth(), far.height() / frost.getHeight());
            align.postTranslate(position[0] - left + far.left, position[1] - top + far.top);
            frostShader.setLocalMatrix(align);
            frostPaint.setAlpha(alpha);
            canvas.drawRoundRect(rect, radius, radius, frostPaint);
        }

        HeroStageArtworkView(Context context, SelenisTheme theme, boolean wide) {
            super(context);
            this.theme = theme;
            this.wide = wide;
            dp = getResources().getDisplayMetrics().density;
            setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        }

        void attachLights(CelestialStage view) {
            lights = view;
        }

        boolean hasScene() {
            return scene != null;
        }

        void applyEffects(SelenisTheme next) {
            theme = next;
            if (next.isMinimalEffects()) finishTransition();
            lights.applyTheme(next);
        }

        void setScene(SelenisTheme next, Composition art, boolean animate) {
            boolean blend = animate && next.allowMicroAnimations() && scene != null
                    && art != null && !room.isEmpty() && isShown()
                    && getWindowVisibility() == VISIBLE && ValueAnimator.areAnimatorsEnabled();
            finishTransition();
            if (blend) departing = scene.sky;
            theme = next;
            scene = art;
            compose(getWidth(), getHeight());
            lights.applyTheme(next);
            if (!blend) return;
            previous.setAlpha(255);
            dissolve = ValueAnimator.ofFloat(0,1);
            dissolve.setDuration(next.isFullEffects() ? 595L : 265L);
            dissolve.setInterpolator(new PathInterpolator(.36f, 0f, .27f, 1f));
            dissolve.addUpdateListener(a -> {
                previous.setAlpha(Math.round(255*(1-a.getAnimatedFraction())));
                invalidate();
            });
            dissolve.addListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator a) {
                    departing = null;
                    dissolve = null;
                    invalidate();
                }
            });
            dissolve.start();
        }

        void finishTransition() {
            if (dissolve != null) dissolve.cancel();
        }

        @Override protected void onDetachedFromWindow() {
            finishTransition();
            super.onDetachedFromWindow();
        }

        void setCoverBitmap(Bitmap image) {
            if (cover == image) return;
            finishTransition();
            cover = image;
            compose(getWidth(), getHeight());
        }

        void reserve(int left, int headerEnd, int footerStart, int insetRight, int insetTop, int insetBottom) {
            int bottom = wide ? getHeight() : footerStart;
            if (safe.right == insetRight && safe.top == insetTop && safe.bottom == insetBottom
                    && room.left == left && room.top == headerEnd && room.right == getWidth()
                    && room.bottom == bottom && cardTop == footerStart) return;
            safe.set(0, insetTop, insetRight, insetBottom);
            room.set(left, headerEnd, getWidth(), bottom);
            cardTop = footerStart;
            frame(getWidth(), getHeight());
        }

        @Override protected void onSizeChanged(int w, int h, int oldW, int oldH) {
            finishTransition();
            compose(w, h);
        }

        private void compose(int w, int h) {
            sampleDirty = true;
            frame(w, h);
        }

        private void frame(int w, int h) {
            invalidate();
            if (landingPane != null) landingPane.invalidate();
            if (w <= 0 || h <= 0 || scene == null) {
                far.setEmpty();
                if (lights != null) lights.clear();
                return;
            }

            int y0 = Math.max(safe.top, room.top);
            int y1 = Math.min(h - safe.bottom, room.bottom);
            int rw = room.width() - safe.right;
            int rh = y1 - y0;
            framing.fit(w, h, room.left, y0, y1, safe.right, cardTop, dp, wide);
            framing.frameSky(w, h, scene.sky.getWidth(), scene.sky.getHeight());
            far.set(framing.skyLeft, framing.skyTop, framing.skyRight, framing.skyBottom);

            if (rw <= 1 || rh <= 1) {
                photo.setEmpty();
                lights.clear();
                return;
            }
            if (cover != null) {
                float margin = Math.min(20 * dp, Math.min(rw, rh) * .06f);
                float fit = Math.min((rw - 2 * margin) / cover.getWidth(), (rh - 2 * margin) / cover.getHeight());
                float x = cover.getWidth() * fit * .5f, y = cover.getHeight() * fit * .5f;
                float cx = room.left + rw * .5f, cy = y0 + rh * .5f;
                photo.set(cx - x, cy - y, cx + x, cy + y);
                lights.clear();
                return;
            }
            scene.place(framing.x, framing.y, framing.radius, w, h, wide, framing.veilDrift);
            lights.frame(framing, room.left, y1);
        }

        private void paintSky(Canvas canvas, boolean blend) {
            if (scene == null || far.isEmpty()) {
                canvas.drawColor(theme.canvasBottom);
            } else {
                canvas.drawBitmap(scene.sky,null,far,paint);
                if (blend && departing != null) canvas.drawBitmap(departing,null,far,previous);
            }
        }

        @Override protected void onDraw(Canvas canvas) {
            paintSky(canvas, dissolve != null);
            if (room.isEmpty() || room.right - safe.right <= room.left + 1
                    || Math.min(getHeight() - safe.bottom, room.bottom) <= Math.max(room.top, safe.top) + 1) return;
            if (cover != null && !cover.isRecycled()) {
                if (!photo.isEmpty()) canvas.drawBitmap(cover,null,photo,paint);
            } else if (scene != null) {
                scene.paintForeground(canvas);
            }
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
