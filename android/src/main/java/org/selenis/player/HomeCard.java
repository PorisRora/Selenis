// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Outline;
import android.graphics.Rect;
import android.graphics.drawable.Drawable;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewOutlineProvider;
import android.view.animation.PathInterpolator;
import android.widget.FrameLayout;

/** One pane of glass. Its bounds move, while text, icons and touch targets stay unscaled. */
final class HomeCard extends FrameLayout {
    private final ViewGroup home;
    private static final int GRAVITY = Gravity.START | Gravity.BOTTOM;
    private final int radius;
    private final Rect start = new Rect(), edge = new Rect(), target = new Rect();
    private final ValueAnimator motion = ValueAnimator.ofFloat(0, 1);
    private ViewGroup active, outgoing;
    private Drawable glass;
    private Runnable edgeListener;
    private int limit;
    private boolean fullMotion, noMotion, animateNext, fillHeight, retargeting;

    HomeCard(Context context, ViewGroup home) {
        super(context);
        this.home = active = home;
        radius = SelenisTheme.dp(context, 24);
        setMotionEventSplittingEnabled(false);
        addView(home, new LayoutParams(-1, -2, GRAVITY));
        setOutlineProvider(new ViewOutlineProvider() {
            @Override public void getOutline(View view, Outline outline) {
                if (edge.isEmpty()) outline.setEmpty();
                else outline.setRoundRect(edge, radius);
            }
        });
        setClipToOutline(true);
        motion.setInterpolator(new PathInterpolator(.35f, 0f, .25f, 1f));
        motion.addUpdateListener(a -> interpolate(a.getAnimatedFraction()));
        motion.addListener(new AnimatorListenerAdapter() {
            @Override public void onAnimationEnd(Animator a) { finishSwitch(); }
        });
    }

    void style(SelenisTheme theme, StageBackdrop.HeroStageArtworkView art) {
        noMotion = theme.isMinimalEffects();
        fullMotion = theme.isFullEffects();
        if (!fullMotion) settle();
        if (glass != null) glass.setCallback(null);
        glass = theme.landingBackground(getContext(), art);
        glass.setCallback(this);
        invalidate();
    }

    void setPanelHeight(int pixels) {
        if (limit == pixels) return;
        limit = pixels;
        requestLayout();
    }

    void onEdgeMoved(Runnable listener) { edgeListener = listener; }

    void copyEdge(Rect out) { out.set(edge); }

    // The parent's portrait viewport and the library's scroll area have
    // separate limits. Never let a long list push the fixed controls away.
    @Override protected void onMeasure(int widthSpec, int heightSpec) {
        home.measure(widthSpec, MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED));
        int height = Math.max(getSuggestedMinimumHeight(), home.getMeasuredHeight());
        int width = home.getMeasuredWidth();
        if (active != home) {
            active.measure(MeasureSpec.makeMeasureSpec(width, MeasureSpec.EXACTLY),
                    MeasureSpec.makeMeasureSpec(limit, fillHeight ? MeasureSpec.EXACTLY : MeasureSpec.AT_MOST));
            height = Math.max(getSuggestedMinimumHeight(), active.getMeasuredHeight());
        }
        setMeasuredDimension(resolveSize(width, widthSpec), resolveSize(height, heightSpec));
    }

    void show(ViewGroup panel, boolean fill, boolean animate) {
        ViewGroup next = panel == null ? home : panel;
        if (active == next) return;
        // A quick change of destination starts at the visible edge, not at
        // the end of the interrupted transition. Never stack more pages.
        start.set(edge);
        retargeting = true;
        if (motion.isStarted()) motion.cancel();
        else if (outgoing != null) finishSwitch();
        retargeting = false;
        ViewGroup old = active;
        old.cancelPendingInputEvents();
        old.clearFocus();
        old.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS);
        old.setDescendantFocusability(FOCUS_BLOCK_DESCENDANTS);
        active = next;
        fillHeight = next != home && fill;
        if (next != home) {
            addView(next, new LayoutParams(-1, -2, GRAVITY));
        } else {
            home.setVisibility(VISIBLE);
            home.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_AUTO);
            home.setDescendantFocusability(FOCUS_BEFORE_DESCENDANTS);
            home.bringToFront();
        }
        outgoing = old;
        animateNext = animate && !noMotion && isShown() && !start.isEmpty()
                && ValueAnimator.areAnimatorsEnabled();
        if (!animateNext) finishSwitch();
        requestLayout();
        invalidate();
    }

    boolean showing(View panel) { return active == panel; }
    boolean contains(int x, int y) { return edge.contains(x, y); }

    void settle() {
        if (motion.isStarted()) motion.end();
        else if (outgoing != null) finishSwitch();
    }

    private void finishSwitch() {
        animateNext = false;
        if (outgoing != null) {
            if (outgoing == home) home.setVisibility(INVISIBLE);
            else removeView(outgoing);
            outgoing.setAlpha(1f);
            outgoing = null;
        }
        active.setAlpha(1f);
        if (!retargeting) {
            edge.set(target);
            updateEdge();
        }
    }

    @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
        super.onLayout(changed, l, t, r, b);
        target.set(active.getLeft(), active.getTop(), active.getRight(), active.getBottom());
        if (animateNext) {
            animateNext = false;
            motion.setDuration(fullMotion ? (active == home ? 480L : 540L) : 260L);
            motion.start();
        } else if (!motion.isStarted()) {
            edge.set(target);
            invalidateOutline();
        }
    }

    private static float smooth(float p) {
        float t = Math.min(1f, Math.max(0f, p));
        return t * t * (3f - 2f * t);
    }

    private void interpolate(float p) {
        edge.set(target.left, start.top + Math.round(p * (target.top - start.top)),
                target.right, start.bottom + Math.round(p * (target.bottom - start.bottom)));
        // Keep the two sets of labels distinct. Only the glass changes shape.
        if (outgoing != null) outgoing.setAlpha(1f - smooth(p / .34f));
        active.setAlpha(smooth((p - .23f) / .62f));
        updateEdge();
    }

    private void updateEdge() {
        invalidateOutline();
        invalidate();
        if (edgeListener != null) edgeListener.run();
    }

    @Override protected void dispatchDraw(Canvas canvas) {
        if (glass != null && !edge.isEmpty()) {
            glass.setBounds(edge);
            glass.draw(canvas);
        }
        super.dispatchDraw(canvas);
    }

    @Override public boolean dispatchTouchEvent(MotionEvent event) {
        if (event.getActionMasked() == MotionEvent.ACTION_DOWN) {
            int x = (int) event.getX(), y = (int) event.getY();
            if (!edge.contains(x, y)) return false;
            // A finger on the departing page must not press its replacement.
            if (outgoing != null) {
                if (!target.contains(x, y) || animateNext || active.getAlpha() < .5f) return true;
                // The new controls are stationary. A tap need not snap the camera to its endpoint.
                outgoing.setVisibility(INVISIBLE);
            }
        }
        return super.dispatchTouchEvent(event) || active != home;
    }

    @Override protected void onDetachedFromWindow() {
        settle();
        super.onDetachedFromWindow();
    }
}
