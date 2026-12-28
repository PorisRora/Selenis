// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import android.app.Activity;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Debug;
import android.text.TextUtils;
import android.util.DisplayMetrics;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.accessibility.AccessibilityNodeInfo;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.nio.charset.StandardCharsets;
import java.util.Locale;
import java.util.regex.Pattern;
import static android.view.ViewGroup.LayoutParams.MATCH_PARENT;
import static android.view.ViewGroup.LayoutParams.WRAP_CONTENT;

/**
 * Counters are sampled on the render owner. Only the lightweight HUD is updated on the UI thread.
 * Adapts scale, default state, and game-viewport alignment to phone vs tablet screens so the HUD
 * stays cleanly inside the active game frame instead of overhanging into letterbox/pillarbox bars.
 */
final class PlayerDiagnostics {
    static final float PHONE_COMPACT_SHORT_SIDE_DP = 480f;
    private static final Pattern FIELD_BREAK = Pattern.compile(" {2,}");

    // Snapshot the eight scalar roles at launch. Embedded hosts need neither
    // the Selenis launcher classes nor access to a particular preference file.
    static final class Palette {
        final int primary, secondary, accent, edge, divider, surface, base;
        final boolean dark;
        Palette(int[] color) {
            if (color == null || color.length != 8 || (color[7] != 0 && color[7] != 1)) {
                color = new int[]{0xff223c4d, 0xff051824, 0xfff5f9fb, 0xffcadae1,
                        0xffbbe7ef, 0x68bddae4, 0x42bddae4, 1};
            }
            dark = color[7] != 0;
            primary = color[2] | 0xff000000;
            secondary = color[3] | 0xff000000;
            accent = color[4] | 0xff000000;
            edge = color[5];
            divider = color[6];
            // The game may be almost pure white or black. A quiet translucent
            // fill keeps text legible without sampling the game's SurfaceView.
            surface = 0xf0000000 | (color[0] & 0x00ffffff);
            base = 0xed000000 | blend(color[0], color[1], dark ? 0.65f : 0.20f);
        }

        int actionText() { return dark ? 0xff101926 : 0xffffffff; }

        int tint(int alpha) { return alpha << 24 | accent & 0xffffff; }

        static int blend(int top, int bottom, float t) {
            int result = 0;
            for (int shift = 0; shift <= 16; shift += 8) {
                int a = top >> shift & 255, b = bottom >> shift & 255;
                result |= Math.round(a + (b - a) * t) << shift;
            }
            return result;
        }
    }

    private final Palette palette;
    private final Typeface medium = Typeface.create("sans-serif-medium", Typeface.NORMAL);

    final FrameStats stats = new FrameStats();
    private final Activity activity;
    private final FrameLayout parent;
    private final LinearLayout panel;
    private final boolean compactPhone;
    private final float density;
    private final float textScale;
    private final int edgeMargin;
    private final int target;
    private final int headerInset;
    private final TextView toggle;
    private final LinearLayout heap;
    private final View disclosure;
    private final DetailRow platform, services, frameInfo, script, images;
    private final LinearLayout body;
    private final TextView[] values = new TextView[7];
    private final int[] bounds = new int[4];
    private volatile boolean expanded;
    private boolean requestedCanvas;
    private String lastBadge = "等待首帧";
    private String lastPlatform, lastRenderer, lastServices;
    private int gameCanvasW = 1280;
    private int gameCanvasH = 720;
    private int safeLeft, safeTop, safeRight, safeBottom;
    private int dragRight, dragTop;

    PlayerDiagnostics(Activity activity, FrameLayout parent, int target, int[] colors) {
        palette = new Palette(colors);
        this.activity = activity;
        this.target = target;
        this.parent = parent;
        DisplayMetrics dm = activity.getResources().getDisplayMetrics();
        this.density = Math.max(0.5f, dm.density);
        this.compactPhone = isCompactPhone(dm.widthPixels, dm.heightPixels, density);
        this.expanded = !compactPhone;

        // Respect larger system text without turning the overlay into a full-screen panel.
        float fontScale = activity.getResources().getConfiguration().fontScale;
        this.textScale = Math.max(1f, Math.min(1.25f, fontScale));
        this.edgeMargin = dp(compactPhone ? 6 : 10);
        int padH = dp(compactPhone ? 10 : 12);
        int padV = dp(compactPhone ? 6 : 7);
        int dotSize = dp(10);
        int gap = dp(7);
        int arrowSize = dp(10);
        headerInset = padH * 2 + dotSize + gap * 2 + arrowSize;

        panel = new LinearLayout(activity);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setLayoutDirection(View.LAYOUT_DIRECTION_LTR);
        panel.setElevation(dp(3));
        panel.setClipToOutline(true);
        panel.setBackground(new SelenisPlayerActivity.SpecularCardDrawable(
                Palette.blend(palette.surface, palette.accent, .045f) | 0xe6000000,
                palette.base, palette.dark ? 0x70ffffff : 0xdcffffff, palette.edge,
                dp(compactPhone ? 15 : 17), Math.max(1f, density * .8f), .58f));

        LinearLayout header = new LinearLayout(activity);
        header.setGravity(Gravity.CENTER_VERTICAL);
        header.setBackground(new GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT,
                new int[]{palette.tint(26), palette.tint(6), palette.tint(0)}));
        header.setPadding(padH, padV, padH, padV);
        header.setMinimumHeight(dp(compactPhone ? 32 : 36));
        View dot = new View(activity);
        GradientDrawable dotBg = new GradientDrawable();
        dotBg.setShape(GradientDrawable.OVAL);
        dotBg.setColor(palette.accent);
        dotBg.setStroke(Math.max(1,dp(2)), palette.tint(60));
        dot.setBackground(dotBg);
        LinearLayout.LayoutParams dotLp = new LinearLayout.LayoutParams(dotSize, dotSize);
        dotLp.setMarginEnd(gap);
        header.addView(dot, dotLp);

        toggle = line(palette.primary, compactPhone ? 11 : 12);
        toggle.setTypeface(medium);
        toggle.setLetterSpacing(.025f);
        header.addView(toggle, new LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT));

        heap = new LinearLayout(activity);
        heap.setGravity(Gravity.CENTER_VERTICAL);
        TextView heapLabel = line(palette.secondary, compactPhone ? 9.5f : 10);
        heapLabel.setText("原生堆");
        heapLabel.setPadding(0, 0, dp(5), 0);
        heap.addView(heapLabel);
        values[6] = line(palette.primary, compactPhone ? 10 : 10.5f);
        values[6].setText("—");
        heap.addView(values[6]);
        header.addView(heap, new LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT));

        disclosure = new DisclosureIndicator(activity, density, palette.secondary);
        LinearLayout.LayoutParams arrowLp = new LinearLayout.LayoutParams(arrowSize, arrowSize);
        arrowLp.setMarginStart(gap);
        header.addView(disclosure, arrowLp);
        // Taps toggle only on the header. Dragging anywhere moves the HUD.
        header.setOnClickListener(v -> toggleExpanded());
        header.setFocusable(true);
        header.setAccessibilityDelegate(new View.AccessibilityDelegate() {
            @Override public void onInitializeAccessibilityNodeInfo(View view, AccessibilityNodeInfo info) {
                super.onInitializeAccessibilityNodeInfo(view, info);
                info.setClassName(android.widget.Button.class.getName());
                info.setContentDescription(expanded
                        ? "运行监测，原生堆 " + values[6].getText() + "，点击收起，可拖动"
                        : lastBadge + "，点击展开运行监测，可拖动");
            }
        });
        int touchSlop = ViewConfiguration.get(activity).getScaledTouchSlop();
        attachPanelTouch(header, touchSlop, true);
        // The readouts also own their footprint, even between individual rows.
        panel.setMotionEventSplittingEnabled(false);
        attachPanelTouch(panel, touchSlop, false);
        panel.addView(header, new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));

        body = new LinearLayout(activity);
        body.setOrientation(LinearLayout.VERTICAL);
        body.setPadding(padH, 0, padH, dp(8));
        addMetricsRow(2, "更新", "提交");
        addMetricsRow(0, "上限", "系统");
        addMetricsRow(4, "P95", "峰值");
        values[0].setText(formatTarget(target));
        addDivider();
        platform = new DetailRow(2, true);
        platform.show("正在采样…");
        services = new DetailRow(3, false);
        addDivider();
        script = new DetailRow(2, true);
        script.fields[1].setTextColor(palette.accent);
        frameInfo = new DetailRow(3, false);
        images = new DetailRow(3, false);
        body.setVisibility(expanded ? View.VISIBLE : View.GONE);
        panel.addView(body, new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        updateHeaderText();

        FrameLayout.LayoutParams p = new FrameLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT, Gravity.TOP | Gravity.RIGHT);
        panel.setOnApplyWindowInsetsListener((v, insets) -> {
            updateSafeInsets(insets);
            return insets;
        });
        parent.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            if ((r - l) != (or - ol) || (b - t) != (ob - ot)) {
                applyViewportPlacement();
            }
        });
        panel.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            if (r - l != or - ol || b - t != ob - ot) clampDraggedPosition();
        });
        parent.addView(panel, p);
        applyViewportPlacement();
    }

    private int dp(float value) {
        return Math.round(value * density);
    }

    private TextView line(int color, float size) {
        TextView text = new TextView(activity);
        text.setTextColor(color);
        text.setSingleLine(true);
        text.setHorizontallyScrolling(false);
        text.setEllipsize(TextUtils.TruncateAt.END);
        text.setIncludeFontPadding(false);
        text.setTextSize(TypedValue.COMPLEX_UNIT_DIP, size * textScale);
        text.setFontFeatureSettings("'tnum' 1");
        return text;
    }

    private void addDivider() {
        View separator = new View(activity);
        separator.setBackgroundColor(palette.divider);
        LinearLayout.LayoutParams rule = new LinearLayout.LayoutParams(MATCH_PARENT, Math.max(1, dp(.6f)));
        rule.setMargins(0, dp(4), 0, dp(4));
        body.addView(separator, rule);
    }

    // Place complete fields, not a single concatenated sentence. Each physical
    // line has at most three columns. Keep the middle one centered when possible.
    static int arrangeDetails(int width, int gap, int[] widths, int count, int[] x, int[] row) {
        int lines = 0;
        for (int start = 0; start < count; ) {
            int used = widths[start], end = start + 1;
            while (end < count && used + gap + widths[end] <= width) {
                used += gap + widths[end++];
            }
            x[start] = 0;
            if (end > start + 1) x[end - 1] = width - widths[end - 1];
            if (end == start + 3) {
                int center = (width - widths[start + 1]) / 2;
                x[start + 1] = Math.max(widths[start] + gap,
                        Math.min(center, x[end - 1] - gap - widths[start + 1]));
            }
            while (start < end) row[start++] = lines;
            lines++;
        }
        return lines;
    }

    private final class DetailRow extends ViewGroup {
        private final TextView[] fields;
        private final int[] widths, x, row;
        private final int gap = dp(8 * textScale);
        private int count, lineHeight;

        DetailRow(int columns, boolean lead) {
            super(PlayerDiagnostics.this.activity);
            fields = new TextView[columns];
            widths = new int[columns];
            x = new int[columns];
            row = new int[columns];
            for (int i = 0; i < columns; i++) {
                TextView field = line(lead && i == 0 ? palette.primary : palette.secondary,
                        compactPhone ? 9.5f : 10.5f);
                if (lead && i == 0) field.setTypeface(medium);
                field.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
                field.setEllipsize(TextUtils.TruncateAt.MIDDLE);
                fields[i] = field;
                addView(field, new LayoutParams(WRAP_CONTENT, WRAP_CONTENT));
            }
            setVisibility(GONE);
            body.addView(this, new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        }

        void show(String... items) {
            int n = 0;
            for (String item : items) {
                if (item.isEmpty()) continue;
                TextView field = fields[n++];
                setIfChanged(field, item);
                field.setVisibility(VISIBLE);
            }
            for (int i = n; i < fields.length; i++) fields[i].setVisibility(GONE);
            count = n;
            setVisibility(n == 0 ? GONE : VISIBLE);
        }

        @Override protected void onMeasure(int widthSpec, int heightSpec) {
            int width = MeasureSpec.getSize(widthSpec);
            lineHeight = dp((compactPhone ? 16 : 18) * textScale);
            // Measure the block number/status before giving the path its space.
            for (int i = count - 1; i >= 0; i--) {
                int available = width;
                if (this == script && i == 0 && count == 2 && width - widths[1] - gap >= dp(48)) {
                    available -= widths[1] + gap;
                }
                TextView field = fields[i];
                field.measure(MeasureSpec.makeMeasureSpec(available, MeasureSpec.AT_MOST),
                        MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED));
                widths[i] = field.getMeasuredWidth();
                lineHeight = Math.max(lineHeight, field.getMeasuredHeight() + dp(2));
            }
            int lines = arrangeDetails(width, gap, widths, count, x, row);
            setMeasuredDimension(width, resolveSize(lines * lineHeight, heightSpec));
        }

        @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
            for (int i = 0; i < count; i++) {
                int y = row[i] * lineHeight;
                fields[i].layout(x[i], y, x[i] + widths[i], y + lineHeight);
            }
        }
    }

    private void addMetricsRow(int first, String left, String right) {
        boolean primary = first == 2;
        LinearLayout row = new LinearLayout(activity);
        row.setGravity(Gravity.CENTER_VERTICAL);
        if (primary) {
            GradientDrawable fill = new GradientDrawable();
            fill.setColor((palette.accent & 0x00ffffff) | (palette.dark ? 0x20000000 : 0x13000000));
            fill.setCornerRadius(dp(8));
            row.setBackground(fill);
        }
        row.setPadding(dp(5), dp(primary ? 4 : 2), dp(5), dp(primary ? 4 : 2));
        if (Build.VERSION.SDK_INT >= 28) row.setScreenReaderFocusable(true);
        int labelWidth = dp((compactPhone ? 24 : 26) * textScale);
        for (int i = first; i <= first + 1; i++) {
            TextView label = line(primary ? palette.primary : palette.secondary, compactPhone ? 10 : 10.5f);
            label.setText(i == first ? left : right);
            if (i == 4) label.setContentDescription("帧耗时第 95 百分位");
            if (i == 5) label.setContentDescription("帧耗时峰值");
            LinearLayout.LayoutParams labelLp = new LinearLayout.LayoutParams(labelWidth, WRAP_CONTENT);
            if (i != first) labelLp.setMarginStart(dp(16));
            row.addView(label, labelLp);
            TextView value = line(primary ? palette.accent : palette.primary,
                    primary ? (compactPhone ? 12 : 13) : (compactPhone ? 10.5f : 11));
            if (primary) value.setTypeface(medium);
            value.setGravity(Gravity.END);
            value.setText("—");
            values[i] = value;
            row.addView(value, new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1));
        }
        body.addView(row, new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));
    }

    boolean contains(float x, float y) {
        return panel.isShown() && x >= panel.getLeft() && x < panel.getRight()
                && y >= panel.getTop() && y < panel.getBottom();
    }

    static final class PanelGesture {
        private float originX, originY;
        private boolean active, dragging;

        void begin(float x, float y) {
            originX = x;
            originY = y;
            active = true;
            dragging = false;
        }

        boolean drag(float x, float y, int slop) {
            if (!active) return false;
            float dx = x - originX;
            float dy = y - originY;
            if (dx * dx + dy * dy >= (float) slop * slop) dragging = true;
            return dragging;
        }

        boolean release() {
            boolean click = active && !dragging;
            active = false;
            return click;
        }

        void cancel() {
            active = false;
        }
    }

    private void attachPanelTouch(View target, int touchSlop, boolean toggleOnTap) {
        target.setOnTouchListener(new View.OnTouchListener() {
            private final PanelGesture gesture = new PanelGesture();
            private int fromRight, fromTop;

            @Override public boolean onTouch(View view, MotionEvent event) {
                float x = event.getRawX();
                float y = event.getRawY();
                int action = event.getActionMasked();
                switch (action) {
                    case MotionEvent.ACTION_DOWN:
                        gesture.begin(x, y);
                        fromRight = dragRight;
                        fromTop = dragTop;
                        break;
                    case MotionEvent.ACTION_MOVE:
                    case MotionEvent.ACTION_UP:
                        // A fast drag can deliver its last displacement only on UP.
                        if (gesture.drag(x, y, touchSlop)) {
                            dragRight = fromRight - Math.round(x - gesture.originX);
                            dragTop = fromTop + Math.round(y - gesture.originY);
                            clampDraggedPosition();
                        }
                        if (action == MotionEvent.ACTION_UP && gesture.release() && toggleOnTap)
                            view.performClick();
                        break;
                    case MotionEvent.ACTION_CANCEL:
                    case MotionEvent.ACTION_POINTER_DOWN:
                        gesture.cancel();
                        break;
                    default:
                        break;
                }
                return true;
            }
        });
    }

    private void toggleExpanded() {
        expanded = !expanded;
        body.setVisibility(expanded ? View.VISIBLE : View.GONE);
        updateHeaderText();
        applyViewportPlacement();
    }

    // Observe visible system bars on the HUD only. Do not consume insets,
    // resize the game SurfaceView or request another immersive transition.
    @SuppressWarnings("deprecation")
    private void updateSafeInsets(WindowInsets insets) {
        int left, top, right, bottom;
        if (Build.VERSION.SDK_INT >= 30) {
            android.graphics.Insets visible = insets.getInsets(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            left = visible.left;
            top = visible.top;
            right = visible.right;
            bottom = visible.bottom;
        } else {
            left = insets.getSystemWindowInsetLeft();
            top = insets.getSystemWindowInsetTop();
            right = insets.getSystemWindowInsetRight();
            bottom = insets.getSystemWindowInsetBottom();
            if (Build.VERSION.SDK_INT >= 28) {
                android.view.DisplayCutout cut = insets.getDisplayCutout();
                if (cut != null) {
                    left = Math.max(left, cut.getSafeInsetLeft());
                    top = Math.max(top, cut.getSafeInsetTop());
                    right = Math.max(right, cut.getSafeInsetRight());
                    bottom = Math.max(bottom, cut.getSafeInsetBottom());
                }
            }
        }
        if (safeLeft == left && safeTop == top && safeRight == right && safeBottom == bottom) return;
        safeLeft = left;
        safeTop = top;
        safeRight = right;
        safeBottom = bottom;
        applyViewportPlacement();
    }

    private void applyViewportPlacement() {
        DisplayMetrics dm = activity.getResources().getDisplayMetrics();
        int sw = parent.getWidth() > 0 ? parent.getWidth() : dm.widthPixels;
        int sh = parent.getHeight() > 0 ? parent.getHeight() : dm.heightPixels;
        if (sw <= 0 || sh <= 0) return;

        int[] vp = computeViewportInsets(sw, sh, gameCanvasW, gameCanvasH);
        setAxisBounds(bounds, 0, sw, vp[0], vp[2], safeLeft, safeRight, edgeMargin, dp(204 * textScale));
        setAxisBounds(bounds, 1, sh, vp[1], vp[3], safeTop, safeBottom, edgeMargin, dp(214 * textScale));
        int available = bounds[2] - bounds[0];
        int maxWidth = Math.min(available, dp((compactPhone ? 234 : 260) * textScale));
        int contentWidth = Math.max(1, maxWidth - headerInset);
        toggle.setMaxWidth(contentWidth);
        // Keep the badge width stable when the displayed metrics gain a digit.
        placePanel(sw, sh, expanded ? maxWidth : Math.min(maxWidth,
                dp((compactPhone ? 193 : 209) * textScale)));
    }

    // Prefer the game viewport. A small letterboxed viewport may need the
    // surrounding bars too. Never extend past a cutout or the actual window.
    static void setAxisBounds(int[] bounds, int axis, int size, int startBar, int endBar,
                              int startCutout, int endCutout, int margin, int minimum) {
        int start = Math.max(startBar, startCutout) + margin;
        int end = size - Math.max(endBar, endCutout) - margin;
        if (end - start < minimum) {
            start = startCutout + margin;
            end = size - endCutout - margin;
        }
        bounds[axis] = Math.max(0, Math.min(size - 1, start));
        bounds[axis + 2] = Math.min(size, Math.max(bounds[axis] + 1, end));
    }

    static int clampOffset(int offset, int start, int end, int extent) {
        return Math.max(0, Math.min(offset, end - start - extent));
    }

    private void clampDraggedPosition() {
        if (parent.getWidth() <= 0 || parent.getHeight() <= 0 || panel.getWidth() <= 0) return;
        placePanel(parent.getWidth(), parent.getHeight(), panel.getLayoutParams().width);
    }

    private void placePanel(int sw, int sh, int width) {
        // The SurfaceView's transparent region follows real layout bounds.
        // Translation alone can move the touch target outside its visible area.
        dragRight = clampOffset(dragRight, bounds[0], bounds[2], width);
        dragTop = clampOffset(dragTop, bounds[1], bounds[3], panel.getHeight());
        int top = bounds[1] + dragTop;
        int right = sw - bounds[2] + dragRight;
        // Preserve the measurement space for the expanded panel at the bottom.
        // Gravity.TOP uses the top margin for placement. Clamp again on resize.
        int bottom = sh - bounds[3] - dragTop;
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) panel.getLayoutParams();
        if (lp.width == width && lp.topMargin == top && lp.rightMargin == right
                && lp.leftMargin == bounds[0] && lp.bottomMargin == bottom) return;
        lp.width = width;
        lp.setMargins(bounds[0], top, right, bottom);
        panel.setLayoutParams(lp);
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
        return String.format(Locale.ROOT, "%.1f FPS   ·   P95 %.1f ms", fps, p95Ms);
    }

    static String formatTarget(int target) {
        return target == 0 ? "AUTO" : target + " FPS";
    }

    static String[] formatExpandedMetrics(int target, float hz, FrameStats.Sample sample, double heapMiB) {
        return new String[]{
                formatTarget(target),
                hz > 0 && Float.isFinite(hz) ? String.format(Locale.ROOT, "%.1f Hz", hz) : "—",
                String.format(Locale.ROOT, "%.1f /s", sample.updates),
                String.format(Locale.ROOT, "%.1f /s", sample.submissions),
                String.format(Locale.ROOT, "%.1f ms", sample.p95Ms),
                String.format(Locale.ROOT, "%.1f ms", sample.peakMs),
                String.format(Locale.ROOT, "%.1f MiB", heapMiB)
        };
    }

    private void updateHeaderText() {
        toggle.setText(expanded ? "运行监测" : lastBadge);
        toggle.setLayoutParams(new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1));
        toggle.setGravity(Gravity.CENTER_VERTICAL | (expanded ? Gravity.START : Gravity.CENTER_HORIZONTAL));
        heap.setVisibility(expanded ? View.VISIBLE : View.GONE);
        disclosure.setRotation(expanded ? 180f : 0f);
    }

    private static void setIfChanged(TextView field, String text) {
        if (!TextUtils.equals(field.getText(), text)) field.setText(text);
    }

    // The native status line rarely changes. Translate only its known tokens,
    // keeping unfamiliar provider states intact for diagnosis.
    private static String serviceLabels(String line) {
        return line.replace("Serica deferred", "Serica 按需加载")
                .replace("Serica disabled", "Serica 已停用")
                .replace("Serica loaded", "Serica 已加载")
                .replace("Serica linked", "Serica 已链接")
                .replace("Serica missing", "Serica 未找到")
                .replace("Serica incompatible", "Serica 不兼容")
                .replace("Serica not built", "Serica 未内置")
                .replace("Serica configured", "Serica 已配置")
                .replace("E-mote off", "E-mote 关").replace("E-mote on", "E-mote 开")
                .replace("AAudio off", "AAudio 关").replace("AAudio on", "AAudio 开");
    }

    // The native report has six positional rows. An empty renderer must not
    // move service status into the GPU field or counters into the script path.
    static String[] detailRows(String raw) {
        String[] rows = {"", "", "", "", "", ""};
        if (raw == null) return rows;
        String[] input = raw.split("\n", -1);
        for (int i = 0; i < Math.min(rows.length, input.length); i++) {
            String line = input[i].trim();
            if (i == 4) {
                // File names may themselves contain consecutive spaces.
                int block = line.lastIndexOf("  #");
                if (block >= 0) {
                    rows[i] = line.substring(0, block).trim() + " · "
                            + FIELD_BREAK.matcher(line.substring(block + 2)).replaceAll(" · ");
                    continue;
                }
            }
            rows[i] = FIELD_BREAK.matcher(line).replaceAll(" · ");
        }
        return rows;
    }

    static String[] platformFields(String header, String renderer) {
        int gl = header.lastIndexOf(" · GLES ");
        String gpu = renderer.replace(" (TM) ", " ");
        if (gl < 0) return new String[]{header, gpu};
        String api = header.substring(gl + 3);
        return new String[]{header.substring(0, gl), gpu.isEmpty() ? api : api + " · " + gpu};
    }

    static String[] scriptFields(String line) {
        int split = line.lastIndexOf(" · #");
        if (split < 0 && !line.startsWith("#")) return new String[]{line};
        String position = split < 0 ? line : line.substring(split + 3);
        return new String[]{split < 0 ? "" : line.substring(0, split),
                position.replace(" · status ", " · 状态 ").replace(" · Idle", " · 空闲")
                        .replace(" · Running", " · 运行中").replace(" · Waiting", " · 等待")
                        .replace(" · Stopped", " · 停驻").replace(" · Finished", " · 已结束")
                        .replace(" · Quit", " · 已退出")};
    }

    static String[] serviceFields(String line) {
        return serviceLabels(line).split(" · ", 3);
    }

    static String[] frameFields(String line) {
        return line.replace(" · frame ", " · 帧号 ").split(" · ", 3);
    }

    static String[] imageFields(String line) {
        return line.replace("Images ", "图像 ").replace("hits ", "命中 ")
                .replace("decode ", "解码 ").split(" · ", 3);
    }

    private void updateDetails(String[] lines) {
        if (!lines[0].equals(lastPlatform) || !lines[1].equals(lastRenderer)) {
            lastPlatform = lines[0];
            lastRenderer = lines[1];
            platform.show(platformFields(lines[0], lines[1]));
        }
        if (!lines[2].equals(lastServices)) {
            lastServices = lines[2];
            services.show(serviceFields(lines[2]));
        }
        script.show(scriptFields(lines[4]));
        frameInfo.show(frameFields(lines[3]));
        images.show(imageFields(lines[5]));
    }

    boolean needsNativeDetails() {
        return expanded || !requestedCanvas;
    }

    void publish(FrameStats.Sample sample, byte[] details) {
        // One initial canvas lookup also places the collapsed badge correctly.
        // While closed, skip further JNI details, heap reads and display queries.
        requestedCanvas = true;
        String badge = formatCollapsedBadge(sample.updates, sample.p95Ms);
        String detailText = details != null ? new String(details, StandardCharsets.UTF_8) : "";
        int[] nextCanvas = parseCanvasSize(detailText);
        boolean showExpanded = expanded;
        double heapMiB = showExpanded ? Debug.getNativeHeapAllocatedSize() / 1048576.0 : 0;
        String[] lines = showExpanded && details != null ? detailRows(detailText) : null;
        activity.runOnUiThread(() -> {
            if (activity.isFinishing() || activity.isDestroyed()) return;
            if (nextCanvas != null && (nextCanvas[0] != gameCanvasW || nextCanvas[1] != gameCanvasH)) {
                gameCanvasW = nextCanvas[0];
                gameCanvasH = nextCanvas[1];
                applyViewportPlacement();
            }
            lastBadge = badge;
            if (!expanded) {
                setIfChanged(toggle, lastBadge);
                return;
            }
            if (lines == null) return;
            Display display = panel.getDisplay();
            float hz = display == null ? 0f : display.getRefreshRate();
            String[] cells = formatExpandedMetrics(target, hz, sample, heapMiB);
            for (int i = 0; i < cells.length; i++) setIfChanged(values[i], cells[i]);
            updateDetails(lines);
        });
    }

    /** Vector chevron, independent of the installed font's triangle glyphs. */
    private static final class DisclosureIndicator extends View {
        private final Paint pen = new Paint(Paint.ANTI_ALIAS_FLAG);

        DisclosureIndicator(Activity activity, float density, int color) {
            super(activity);
            pen.setColor(color);
            pen.setStrokeCap(Paint.Cap.ROUND);
            pen.setStrokeWidth(Math.max(1f, density * 1.35f));
            setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        }

        @Override protected void onDraw(Canvas canvas) {
            float w = getWidth(), h = getHeight();
            canvas.drawLine(.16f * w, .34f * h, .5f * w, .68f * h, pen);
            canvas.drawLine(.5f * w, .68f * h, .84f * w, .34f * h, pen);
        }
    }
}
