// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.provider.Settings;
import android.view.View;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.animation.DecelerateInterpolator;
import android.widget.Checkable;
import android.widget.Switch;

/** Custom hardware-accelerated pill switch with optical rim detail, immune to OEM ROM distortion. */
final class PineSwitch extends View implements Checkable {
    interface OnCheckedChangeListener {
        void onCheckedChanged(PineSwitch view, boolean isChecked);
    }

    private final Paint trackPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint trackStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint shadowPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint thumbPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint thumbRimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF trackRect = new RectF();

    private final int offTrackColor;
    private final int onTrackColor;
    private final int offStrokeColor;
    private final int onStrokeColor;
    private final int thumbColor;
    private final boolean allowAnimations;

    private boolean checked;
    private float progress;
    private ValueAnimator animator;
    private OnCheckedChangeListener listener;

    PineSwitch(Context context, SelenisTheme theme, int onTrackColor) {
        super(context);
        this.offTrackColor = theme.switchTrackOff;
        this.onTrackColor = onTrackColor;
        this.offStrokeColor = theme.switchStrokeOff;
        this.onStrokeColor = theme.switchStrokeOn;
        this.thumbColor = theme.switchThumb;
        this.allowAnimations = theme.allowMicroAnimations();

        trackStrokePaint.setStyle(Paint.Style.STROKE);
        trackStrokePaint.setStrokeWidth(Math.max(1f, SelenisTheme.dp(context, 0.9f)));

        shadowPaint.setColor(theme.switchShadow);
        thumbRimPaint.setStyle(Paint.Style.STROKE);
        thumbRimPaint.setStrokeWidth(Math.max(1f, SelenisTheme.dp(context, 0.75f)));
        thumbRimPaint.setColor(theme.switchThumbRim);

        setClickable(false);
        setFocusable(false);
    }

    void setOnCheckedChangeListener(OnCheckedChangeListener listener) {
        this.listener = listener;
    }

    @Override
    public boolean isChecked() {
        return checked;
    }

    @Override
    public void setChecked(boolean checked) {
        setChecked(checked, true);
    }

    void setCheckedImmediate(boolean checked) {
        setChecked(checked, false);
    }

    private void setChecked(boolean value, boolean animate) {
        if (this.checked == value && (!animate || animator == null)) {
            this.progress = value ? 1f : 0f;
            invalidate();
            return;
        }
        this.checked = value;
        float target = value ? 1f : 0f;
        if (animator != null) {
            animator.cancel();
            animator = null;
        }
        float scale = Settings.Global.getFloat(
                getContext().getContentResolver(), Settings.Global.ANIMATOR_DURATION_SCALE, 1f);
        if (animate && allowAnimations && scale > 0f && isAttachedToWindow()) {
            animator = ValueAnimator.ofFloat(progress, target);
            animator.setDuration(175L);
            animator.setInterpolator(new DecelerateInterpolator(2.1f));
            animator.addUpdateListener(a -> {
                progress = (Float) a.getAnimatedValue();
                invalidate();
            });
            animator.start();
        } else {
            progress = target;
            invalidate();
        }
        if (listener != null) {
            listener.onCheckedChanged(this, value);
        }
    }

    @Override
    protected void onDetachedFromWindow() {
        if (animator != null) {
            animator.cancel();
            animator = null;
            progress = checked ? 1f : 0f;
        }
        super.onDetachedFromWindow();
    }

    @Override
    public void toggle() {
        setChecked(!checked, true);
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        int w = SelenisTheme.dp(getContext(), 48);
        int h = SelenisTheme.dp(getContext(), 28);
        setMeasuredDimension(resolveSize(w, widthMeasureSpec), resolveSize(h, heightMeasureSpec));
    }

    @Override
    protected void onDraw(Canvas canvas) {
        float w = getWidth();
        float h = getHeight();
        float strokeInset = trackStrokePaint.getStrokeWidth() * 0.5f;
        trackRect.set(strokeInset, strokeInset, w - strokeInset, h - strokeInset);
        float radius = h * 0.5f;

        trackPaint.setColor(blendArgb(offTrackColor, onTrackColor, progress));
        canvas.drawRoundRect(trackRect, radius, radius, trackPaint);

        trackStrokePaint.setColor(blendArgb(offStrokeColor, onStrokeColor, progress));
        canvas.drawRoundRect(trackRect, radius, radius, trackStrokePaint);

        float inset = SelenisTheme.dp(getContext(), 3.4f);
        float thumbRadius = (h - inset * 2f) * 0.5f;
        float minCx = inset + thumbRadius;
        float maxCx = w - inset - thumbRadius;
        float cx = minCx + (maxCx - minCx) * progress;
        float cy = h * 0.5f;

        canvas.drawCircle(cx, cy + SelenisTheme.dp(getContext(), 1.1f), thumbRadius, shadowPaint);
        thumbPaint.setColor(thumbColor);
        canvas.drawCircle(cx, cy, thumbRadius, thumbPaint);
        canvas.drawCircle(cx, cy, thumbRadius - thumbRimPaint.getStrokeWidth() * 0.5f, thumbRimPaint);
    }

    @Override
    public CharSequence getAccessibilityClassName() {
        return Switch.class.getName();
    }

    @SuppressWarnings("deprecation")
    @Override
    public void onInitializeAccessibilityNodeInfo(AccessibilityNodeInfo info) {
        super.onInitializeAccessibilityNodeInfo(info);
        info.setCheckable(true);
        info.setChecked(checked);
    }

    private static int blendArgb(int from, int to, float t) {
        float inv = 1f - t;
        int a = Math.round(Color.alpha(from) * inv + Color.alpha(to) * t);
        int r = Math.round(Color.red(from) * inv + Color.red(to) * t);
        int g = Math.round(Color.green(from) * inv + Color.green(to) * t);
        int b = Math.round(Color.blue(from) * inv + Color.blue(to) * t);
        return Color.argb(a, r, g, b);
    }
}
