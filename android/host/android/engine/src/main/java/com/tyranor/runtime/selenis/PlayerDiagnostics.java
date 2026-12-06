// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import android.app.Activity;
import android.graphics.Canvas;
import android.graphics.ColorFilter;
import android.graphics.LinearGradient;
import android.graphics.Outline;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Debug;
import android.text.TextUtils;
import android.util.DisplayMetrics;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.WindowInsets;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.Locale;

/**
 * Counters are sampled on the render owner. Only the lightweight HUD is updated on the UI thread.
 * Adapts scale, default state, and game-viewport alignment to phone vs tablet screens so the HUD
 * stays cleanly inside the active game frame instead of overhanging into letterbox/pillarbox bars.
 */
final class PlayerDiagnostics {
    static final float PHONE_COMPACT_SHORT_SIDE_DP = 480f;

    private final Activity activity;
    private final FrameLayout parent;
    private final LinearLayout panel;
    private final boolean compactPhone;
    private final float density;
    private final int edgeMargin;
    private final TextView toggle;
    private final TextView info;
    private final double[] work = new double[512];
    private int count, samples, presented;
    private long start;
    private double longest;
    private volatile boolean expanded;
    private volatile boolean canvasSizeResolved;
    private volatile String lastBadge = "调试 · 等候首帧";
    private int gameCanvasW = 1280;
    private int gameCanvasH = 720;
    private int cutoutLeft, cutoutTop, cutoutRight, cutoutBottom;
    private boolean userDragged;

    PlayerDiagnostics(Activity activity, FrameLayout parent) {
        this.activity = activity;
        this.parent = parent;
        DisplayMetrics dm = activity.getResources().getDisplayMetrics();
        this.density = Math.max(0.5f, dm.density);
        this.compactPhone = isCompactPhone(dm.widthPixels, dm.heightPixels, density);
        this.expanded = !compactPhone;

        this.edgeMargin = Math.round((compactPhone ? 6f : 10f) * density);
        int padH = Math.round((compactPhone ? 8f : 11f) * density);
        int padV = Math.round((compactPhone ? 4.5f : 6.5f) * density);
        int bodyBottom = Math.round((compactPhone ? 6f : 9f) * density);
        float cornerRadius = (compactPhone ? 10f : 13f) * density;
        int dotSize = Math.round((compactPhone ? 5f : 6f) * density);

        panel = new LinearLayout(activity);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setElevation(Math.round((compactPhone ? 2.5f : 3.5f) * density));
        panel.setBackground(new HudGlassDrawable(cornerRadius, Math.max(1f, density)));

        LinearLayout header = new LinearLayout(activity);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        header.setPadding(padH, padV, padH, padV);

        View dot = new View(activity);
        GradientDrawable dotBg = new GradientDrawable();
        dotBg.setShape(GradientDrawable.OVAL);
        dotBg.setColor(0xFF7FD1AC);
        dot.setBackground(dotBg);
        LinearLayout.LayoutParams dotLp = new LinearLayout.LayoutParams(dotSize, dotSize);
        dotLp.setMarginEnd(Math.round((compactPhone ? 5f : 6f) * density));
        header.addView(dot, dotLp);

        toggle = new TextView(activity);
        toggle.setTextColor(0xFFD5E6DC);
        toggle.setTextSize(compactPhone ? 9.5f : 10.5f);
        toggle.setLetterSpacing(compactPhone ? 0.02f : 0.03f);
        toggle.setTypeface(Typeface.create(compactPhone ? "monospace" : "sans-serif-medium", Typeface.NORMAL));
        toggle.setSingleLine(true);
        toggle.setEllipsize(TextUtils.TruncateAt.END);
        header.addView(toggle);

        info = new TextView(activity);
        info.setTextColor(0xFFF3EDE0);
        info.setTextSize(compactPhone ? 8.5f : 10f);
        info.setTypeface(Typeface.MONOSPACE);
        info.setLineSpacing(0f, compactPhone ? 1.14f : 1.22f);
        info.setPadding(padH, Math.round(1f * density), padH, bodyBottom);
        info.setText("正在等候第一帧");
        info.setMaxLines(compactPhone ? 8 : 10);
        info.setEllipsize(TextUtils.TruncateAt.END);
        info.setVisibility(expanded ? View.VISIBLE : View.GONE);

        updateHeaderText();
        attachDragOrToggleTouch(panel, ViewConfiguration.get(activity).getScaledTouchSlop());

        panel.addView(header, new LinearLayout.LayoutParams(-2, -2));
        panel.addView(info, new LinearLayout.LayoutParams(-2, -2));

        FrameLayout.LayoutParams p = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.END);
        p.topMargin = edgeMargin;
        p.rightMargin = edgeMargin;
        panel.setOnApplyWindowInsetsListener((v, insets) -> {
            if (Build.VERSION.SDK_INT >= 30) {
                android.graphics.Insets cut = insets.getInsets(WindowInsets.Type.displayCutout());
                cutoutLeft = cut.left;
                cutoutTop = cut.top;
                cutoutRight = cut.right;
                cutoutBottom = cut.bottom;
            } else if (insets.getDisplayCutout() != null) {
                cutoutLeft = insets.getDisplayCutout().getSafeInsetLeft();
                cutoutTop = insets.getDisplayCutout().getSafeInsetTop();
                cutoutRight = insets.getDisplayCutout().getSafeInsetRight();
                cutoutBottom = insets.getDisplayCutout().getSafeInsetBottom();
            }
            applyViewportPlacement();
            return insets;
        });
        parent.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            if ((r - l) != (or - ol) || (b - t) != (ob - ot)) {
                applyViewportPlacement();
            }
        });
        parent.addView(panel, p);
        applyViewportPlacement();
    }

    private void attachDragOrToggleTouch(View target, int touchSlop) {
        final float[] downRaw = new float[2];
        final float[] startTrans = new float[2];
        final boolean[] dragging = new boolean[1];
        target.setOnTouchListener((v, event) -> {
            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    downRaw[0] = event.getRawX();
                    downRaw[1] = event.getRawY();
                    startTrans[0] = panel.getTranslationX();
                    startTrans[1] = panel.getTranslationY();
                    dragging[0] = false;
                    return true;
                case MotionEvent.ACTION_MOVE: {
                    float dx = event.getRawX() - downRaw[0];
                    float dy = event.getRawY() - downRaw[1];
                    if (!dragging[0] && (dx * dx + dy * dy) >= (float) touchSlop * touchSlop) {
                        dragging[0] = true;
                        userDragged = true;
                    }
                    if (dragging[0]) {
                        panel.setTranslationX(startTrans[0] + dx);
                        panel.setTranslationY(startTrans[1] + dy);
                        clampDraggedPosition();
                    }
                    return true;
                }
                case MotionEvent.ACTION_UP:
                    if (!dragging[0]) {
                        toggleExpanded();
                    } else {
                        clampDraggedPosition();
                    }
                    return true;
                case MotionEvent.ACTION_CANCEL:
                    return true;
                default:
                    return false;
            }
        });
    }

    private void toggleExpanded() {
        expanded = !expanded;
        info.setVisibility(expanded ? View.VISIBLE : View.GONE);
        updateHeaderText();
        panel.post(this::clampDraggedPosition);
    }

    private void applyViewportPlacement() {
        DisplayMetrics dm = activity.getResources().getDisplayMetrics();
        int sw = parent.getWidth() > 0 ? parent.getWidth() : dm.widthPixels;
        int sh = parent.getHeight() > 0 ? parent.getHeight() : dm.heightPixels;
        if (sw <= 0 || sh <= 0) return;

        int[] vp = computeViewportInsets(sw, sh, gameCanvasW, gameCanvasH);
        int vpInsetLeft = vp[0];
        int vpInsetTop = vp[1];
        int vpInsetRight = vp[2];
        int renderedW = Math.max(1, sw - vpInsetLeft - vpInsetRight);

        // Keep HUD inside the rendered game canvas whenever the canvas is wide enough to hold it cleanly.
        int minCanvasForClamp = Math.round(180f * density);
        int safeRight = renderedW >= minCanvasForClamp
                ? Math.max(edgeMargin + cutoutRight, vpInsetRight + edgeMargin)
                : (edgeMargin + cutoutRight);
        int safeTop = Math.max(edgeMargin + cutoutTop, vpInsetTop + edgeMargin);
        int availableW = Math.max(Math.round(140f * density), renderedW >= minCanvasForClamp ? renderedW : sw);
        int maxTextWidth = Math.max(
                Math.round(140f * density),
                Math.round(Math.min(availableW * (compactPhone ? 0.44f : 0.42f), (compactPhone ? 236f : 336f) * density)));
        toggle.setMaxWidth(maxTextWidth);
        info.setMaxWidth(maxTextWidth);

        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) panel.getLayoutParams();
        if (lp != null && (lp.topMargin != safeTop || lp.rightMargin != safeRight)) {
            lp.topMargin = safeTop;
            lp.rightMargin = safeRight;
            panel.setLayoutParams(lp);
        }
        if (userDragged) {
            clampDraggedPosition();
        }
    }

    private void clampDraggedPosition() {
        int sw = parent.getWidth();
        int sh = parent.getHeight();
        int pw = panel.getWidth();
        int ph = panel.getHeight();
        if (sw <= 0 || sh <= 0 || pw <= 0 || ph <= 0) return;

        int[] vp = computeViewportInsets(sw, sh, gameCanvasW, gameCanvasH);
        int renderedW = Math.max(1, sw - vp[0] - vp[2]);
        boolean clampToGame = renderedW >= Math.round(180f * density);
        int minLeft = clampToGame ? Math.max(edgeMargin + cutoutLeft, vp[0] + edgeMargin) : (edgeMargin + cutoutLeft);
        int maxRight = sw - (clampToGame ? Math.max(edgeMargin + cutoutRight, vp[2] + edgeMargin) : (edgeMargin + cutoutRight));
        int minTop = Math.max(edgeMargin + cutoutTop, vp[1] + edgeMargin);
        int maxBottom = sh - Math.max(edgeMargin + cutoutBottom, vp[3] + edgeMargin);

        float left = panel.getLeft() + panel.getTranslationX();
        float top = panel.getTop() + panel.getTranslationY();
        float clampedLeft = Math.max(minLeft, Math.min(left, Math.max(minLeft, maxRight - pw)));
        float clampedTop = Math.max(minTop, Math.min(top, Math.max(minTop, maxBottom - ph)));
        panel.setTranslationX(clampedLeft - panel.getLeft());
        panel.setTranslationY(clampedTop - panel.getTop());
    }

    static boolean isCompactPhone(int widthPx, int heightPx, float density) {
        float safeDensity = density > 0f ? density : 1f;
        float shortSideDp = Math.min(Math.max(0, widthPx), Math.max(0, heightPx)) / safeDensity;
        return shortSideDp > 0f && shortSideDp < PHONE_COMPACT_SHORT_SIDE_DP;
    }

    /**
     * Compute centered aspect-fit viewport insets [left, top, right, bottom] matching the GLES renderer's
     * letterbox/pillarbox placement of a game canvas inside the full-screen SurfaceView.
     */
    static int[] computeViewportInsets(int surfaceW, int surfaceH, int gameW, int gameH) {
        if (surfaceW <= 0 || surfaceH <= 0 || gameW <= 0 || gameH <= 0) {
            return new int[]{0, 0, 0, 0};
        }
        double scale = Math.min(surfaceW / (double) gameW, surfaceH / (double) gameH);
        int renderedW = Math.min(surfaceW, Math.max(1, (int) Math.round(gameW * scale)));
        int renderedH = Math.min(surfaceH, Math.max(1, (int) Math.round(gameH * scale)));
        int padH = Math.max(0, (surfaceW - renderedW) / 2);
        int padV = Math.max(0, (surfaceH - renderedH) / 2);
        return new int[]{padH, padV, Math.max(0, surfaceW - renderedW - padH), Math.max(0, surfaceH - renderedH - padV)};
    }

    /** Parse the active game canvas dimensions (e.g. "1280×720" or "1280x720") from nativeDebugInfo UTF-8 text. */
    static int[] parseCanvasSize(String detailText) {
        if (detailText == null || detailText.isEmpty()) return null;
        int n = detailText.length();
        for (int i = 0; i < n; i++) {
            char c = detailText.charAt(i);
            if (c != '×' && c != 'x' && c != 'X') continue;
            int wEnd = i;
            int wStart = wEnd;
            while (wStart > 0 && Character.isDigit(detailText.charAt(wStart - 1))) wStart--;
            int hStart = i + 1;
            int hEnd = hStart;
            while (hEnd < n && Character.isDigit(detailText.charAt(hEnd))) hEnd++;
            if (wStart == wEnd || hStart == hEnd) continue;
            if (wStart > 0 && Character.isLetterOrDigit(detailText.charAt(wStart - 1))) continue;
            if (hEnd < n && Character.isLetterOrDigit(detailText.charAt(hEnd))) continue;
            try {
                int w = Integer.parseInt(detailText.substring(wStart, wEnd));
                int h = Integer.parseInt(detailText.substring(hStart, hEnd));
                if (w >= 160 && h >= 120 && w <= 8192 && h <= 8192) {
                    return new int[]{w, h};
                }
            } catch (NumberFormatException ignored) {
            }
        }
        return null;
    }

    static String formatCollapsedBadge(double fps, double p95Ms) {
        return String.format(Locale.ROOT, "%.1f FPS · %.1f ms", fps, p95Ms);
    }

    static String condenseNativeDetails(String detailText) {
        if (detailText == null || detailText.isEmpty()) return "";
        String[] lines = detailText.replace("\r\n", "\n").split("\n");
        StringBuilder out = new StringBuilder(detailText.length());
        for (String raw : lines) {
            String line = raw.trim();
            if (line.isEmpty()) continue;
            StringBuilder compactLine = new StringBuilder(line.length());
            int spaces = 0;
            for (int i = 0; i < line.length(); i++) {
                char c = line.charAt(i);
                if (c == ' ') {
                    spaces++;
                } else {
                    if (spaces >= 2) {
                        compactLine.append(" · ");
                    } else if (spaces == 1) {
                        compactLine.append(' ');
                    }
                    spaces = 0;
                    compactLine.append(c);
                }
            }
            if (out.length() > 0) out.append('\n');
            out.append(compactLine);
        }
        return out.toString();
    }

    static String formatExpandedMetrics(boolean compact, double fps, double p95Ms, double longestMs,
                                        double nativeHeapMiB, String detailText) {
        if (compact) {
            String head = String.format(Locale.ROOT, "%.1f FPS · P95 %.1fms · max %.1fms · %.0fM",
                    fps, p95Ms, longestMs, nativeHeapMiB);
            String condensed = condenseNativeDetails(detailText);
            return condensed.isEmpty() ? head : head + "\n" + condensed;
        }
        String head = String.format(Locale.ROOT, "%.1f FPS（提交）  P95 %.1f ms%n最长 %.1f ms  原生堆 %.1f MiB",
                fps, p95Ms, longestMs, nativeHeapMiB);
        String trimmed = detailText != null ? detailText.trim() : "";
        return trimmed.isEmpty() ? head : head + "\n" + trimmed;
    }

    private void updateHeaderText() {
        if (expanded) {
            toggle.setText(compactPhone ? "调试 ▴" : "调试信息 ▴");
        } else {
            toggle.setText(lastBadge + " ▾");
        }
    }

    boolean needsNativeDetails() {
        return expanded || !canvasSizeResolved;
    }

    void reset() { start = 0; samples = count = presented = 0; longest = 0; }

    boolean frame(long begin, long end, boolean swapped) {
        // Count presentations strictly after the first timestamp. Counting the
        // anchor itself biases a one-second window by about one FPS.
        if (start == 0) { start = end; return false; }
        double ms = (end - begin) * 1e-6;
        work[count % work.length] = ms;
        count++;
        samples = Math.min(samples + 1, work.length);
        longest = Math.max(longest, ms);
        if (swapped) presented++;
        return end - start >= 1_000_000_000L;
    }

    void publish(long end, byte[] details) {
        if (samples <= 0 || end <= start) {
            reset();
            start = end;
            return;
        }
        double[] sorted = Arrays.copyOf(work, samples);
        Arrays.sort(sorted);
        int idx = Math.max(0, Math.min(samples - 1, (int) Math.ceil(samples * .95) - 1));
        double p95 = sorted[idx];
        double fps = presented * 1e9 / (end - start);
        double maxMs = longest;
        String badge = formatCollapsedBadge(fps, p95);
        String detailText = details != null ? new String(details, StandardCharsets.UTF_8) : "";
        int[] parsedSize = parseCanvasSize(detailText);
        if (parsedSize != null) {
            canvasSizeResolved = true;
        }
        boolean showExpanded = expanded;
        String expandedValue = showExpanded
                ? formatExpandedMetrics(compactPhone, fps, p95, maxMs,
                        Debug.getNativeHeapAllocatedSize() / 1048576.0, detailText)
                : null;
        reset();
        start = end;
        lastBadge = badge;
        final String bodyText = expandedValue;
        final int[] nextCanvas = parsedSize;
        activity.runOnUiThread(() -> {
            if (activity.isFinishing() || activity.isDestroyed()) return;
            if (nextCanvas != null && (nextCanvas[0] != gameCanvasW || nextCanvas[1] != gameCanvasH)) {
                gameCanvasW = nextCanvas[0];
                gameCanvasH = nextCanvas[1];
                applyViewportPlacement();
            }
            updateHeaderText();
            if (expanded && bodyText != null) {
                info.setText(bodyText);
                if (userDragged) {
                    panel.post(this::clampDraggedPosition);
                }
            }
        });
    }

    private static final class HudGlassDrawable extends Drawable {
        private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint rimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private final Rect lastBounds = new Rect();
        private final float radius, stroke;

        HudGlassDrawable(float radius, float stroke) {
            this.radius = radius;
            this.stroke = stroke;
            rimPaint.setStyle(Paint.Style.STROKE);
            rimPaint.setStrokeWidth(stroke);
        }

        @Override
        public void draw(Canvas canvas) {
            Rect b = getBounds();
            int w = b.width(), h = b.height();
            if (w <= 0 || h <= 0) return;
            if (!b.equals(lastBounds)) {
                lastBounds.set(b);
                fillPaint.setShader(new LinearGradient(
                        b.left, b.top, b.left, b.bottom, 0xD6142924, 0xDF0B1815, Shader.TileMode.CLAMP));
                rimPaint.setShader(new LinearGradient(
                        b.left, b.top, b.right, b.bottom, 0x52DCE8E0, 0x189FB7A5, Shader.TileMode.CLAMP));
            }
            float r = Math.min(radius, Math.min(w, h) * 0.5f);
            float half = stroke * 0.5f;
            rect.set(b.left + half, b.top + half, b.right - half, b.bottom - half);
            canvas.drawRoundRect(rect, r, r, fillPaint);
            canvas.drawRoundRect(rect, r, r, rimPaint);
        }

        @Override
        public void getOutline(Outline outline) {
            Rect b = getBounds();
            if (b.isEmpty()) return;
            float r = Math.min(radius, Math.min(b.width(), b.height()) * 0.5f);
            outline.setRoundRect(b, r);
            outline.setAlpha(0.84f);
        }

        @Override public void setAlpha(int alpha) { fillPaint.setAlpha(alpha); rimPaint.setAlpha(alpha); }
        @Override public void setColorFilter(ColorFilter colorFilter) {
            fillPaint.setColorFilter(colorFilter);
            rimPaint.setColorFilter(colorFilter);
        }
        @SuppressWarnings("deprecation")
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }
}
