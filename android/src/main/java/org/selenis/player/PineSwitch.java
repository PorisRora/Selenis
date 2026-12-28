// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.View;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.animation.DecelerateInterpolator;
import android.widget.Checkable;
import android.widget.Switch;

/** Switch state is presented here; the containing row handles input and accessibility. */
final class PineSwitch extends View implements Checkable {
    interface OnCheckedChangeListener {
        void onCheckedChanged(PineSwitch view, boolean isChecked);
    }

    private final Paint trackPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint trackStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint thumbPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint tick = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF trackRect = new RectF();

    private SelenisTheme theme;
    private final float inset;

    private boolean checked;
    private float progress;
    private ValueAnimator animator;
    private OnCheckedChangeListener listener;

    PineSwitch(Context context) {
        super(context);
        inset = SelenisTheme.dp(context, 3.4f);
        trackStrokePaint.setStyle(Paint.Style.STROKE);
        trackStrokePaint.setStrokeWidth(Math.max(1f, context.getResources().getDisplayMetrics().density * .75f));
        tick.setStrokeWidth(Math.max(1f, context.getResources().getDisplayMetrics().density * 1.5f));
        tick.setStrokeCap(Paint.Cap.ROUND);

        setClickable(false);
        setFocusable(false);
    }

    void applyTheme(SelenisTheme next) {
        theme = next;
        if ((!theme.allowMicroAnimations() || !ValueAnimator.areAnimatorsEnabled()) && animator != null) {
            animator.cancel();
            animator = null;
            progress = checked ? 1f : 0f;
        }
        invalidate();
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
        if (this.checked == value) {
            if (!animate && animator != null) {
                animator.cancel();
                animator = null;
                progress = value ? 1f : 0f;
                invalidate();
            }
            return;
        }
        this.checked = value;
        float target = value ? 1f : 0f;
        if (animator != null) {
            animator.cancel();
            animator = null;
        }
        if (animate && theme.allowMicroAnimations()
                && ValueAnimator.areAnimatorsEnabled() && isAttachedToWindow()) {
            animator = ValueAnimator.ofFloat(progress, target);
            animator.setDuration(theme.isFullEffects() ? 178L : 95L);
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

        trackPaint.setColor(blendArgb(theme.switchTrackOff, theme.pineAccent, progress));
        canvas.drawRoundRect(trackRect, radius, radius, trackPaint);

        trackStrokePaint.setColor(blendArgb(theme.switchStrokeOff, theme.switchStrokeOn, progress));
        canvas.drawRoundRect(trackRect, radius, radius, trackStrokePaint);

        float thumbRadius = Math.max(0, (h - inset * 2f) * 0.5f);
        float minCx = inset + thumbRadius;
        float maxCx = w - inset - thumbRadius;
        float cx = minCx + (maxCx - minCx) * progress;
        float cy = h * 0.5f;

        int onThumb = theme.dark ? theme.ctaText : theme.switchThumb;
        thumbPaint.setColor(blendArgb(theme.switchThumb, onThumb, progress));
        canvas.drawCircle(cx, cy, thumbRadius, thumbPaint);
        if (progress > .55f) {
            float scale = Math.min(1, (progress - .55f) / .45f);
            float r = thumbRadius * scale;
            tick.setColor(SelenisTheme.blendAlpha(theme.pineAccent, scale));
            canvas.drawLine(cx - r * .42f, cy, cx - r * .10f, cy + r * .28f, tick);
            canvas.drawLine(cx - r * .10f, cy + r * .28f, cx + r * .40f, cy - r * .27f, tick);
        }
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
