// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.animation.ValueAnimator;
import android.app.Dialog;
import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Shader;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.LayerDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.Build;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

final class SelenisTheme {
    static final int TONE_PINE_NIGHT = 0;   // 极光
    static final int TONE_INDIGO_MIST = 1;  // 星雾
    static final int TONE_OBSIDIAN = 2;     // 曜黑
    static final int TONE_MOON_IVORY = 3;   // 月白

    static final int DEFAULT_TONE = TONE_MOON_IVORY;

    static final int EFFECT_FULL = 0;
    static final int EFFECT_REDUCED = 1;
    static final int EFFECT_MINIMAL = 2;

    final boolean dark;
    final int tone;
    final int effectMode;
    final int canvasTop;
    final int canvasBottom;
    final int surface;
    final int surfaceElevated;
    final int surfaceRecessed;
    final int stroke;
    final int strokeStrong;
    final int divider;
    final int textPrimary;
    final int textSecondary;
    final int textTertiary;
    final int ctaBg;
    final int ctaBgDisabled;
    final int ctaRimDisabled;
    final int ctaText;
    final int ctaTextDisabled;
    final int ctaRipple;
    final int secondaryRipple;
    final int pineAccent;
    final int pineSoftBg;
    final int readyAccent;
    final int readySoftBg;
    final int readyRim;
    final int sericaAccent;
    final int sericaSoftBg;
    final int sericaRim;
    final int warnAccent;
    final int warnSoftBg;
    final int warnRim;
    final int dangerAccent;
    final int dangerSoftBg;
    final int dangerRim;
    final int switchTrackOff;
    final int switchThumb;
    final int switchStrokeOff;
    final int switchStrokeOn;
    final int rowRipple;
    final int stagePillText;
    final int[] particleColors;

    private SelenisTheme(int tone, int effectMode) {
        this.tone = tone;
        this.effectMode = sanitizeEffectMode(effectMode);
        if (tone == TONE_MOON_IVORY) {
            // 月白
            dark = false;
            canvasTop = 0xFFF8FBFF;
            canvasBottom = 0xFFEDF3FA;
            surface = 0xD8F8FBFF;
            surfaceElevated = 0xEBFFFFFF;
            surfaceRecessed = 0x48B5C7DE;
            stroke = 0x539CB1CA;
            strokeStrong = 0x8C93ACCA;
            divider = 0x425579A0;
            textPrimary = 0xFF1B2B42;
            textSecondary = 0xFF43556E;
            textTertiary = 0xFF526681;
            ctaBg = 0xFF31557D;
            ctaBgDisabled = 0x85D4DEEC;
            ctaRimDisabled = 0x4794AECB;
            ctaText = 0xFFFFFFFF;
            ctaTextDisabled = 0xFF50617A;
            ctaRipple = 0x36FFFFFF;
            secondaryRipple = 0x23476EAC;
            pineAccent = 0xFF335980;
            pineSoftBg = 0xCCFFFFFF;
            readyAccent = 0xFF246159;
            readySoftBg = 0xD4E1F7F1;
            readyRim = 0x7760AA99;
            sericaAccent = 0xFF58538B;
            sericaSoftBg = 0xDDEEEAFF;
            sericaRim = 0x777D7DC2;
            warnAccent = 0xFF875010;
            warnSoftBg = 0xFFFDF5E7;
            warnRim = 0x86BF8738;
            dangerAccent = 0xFFAB362B;
            dangerSoftBg = 0xFFFCEDE9;
            dangerRim = 0x86D78273;
            switchTrackOff = 0xB8B9C9DE;
            switchThumb = 0xFFFFFFFF;
            switchStrokeOff = 0x4A7999BD;
            switchStrokeOn = 0x5278808F;
            rowRipple = 0x1C3A679D;
            stagePillText = 0xFF24415F;
            particleColors = new int[]{0xFF8795A9, 0xFFA8B2C0, 0xFFFCFDFF};
        } else if (tone == TONE_INDIGO_MIST) {
            // 星雾
            dark = true;
            canvasTop = 0xFF181531;
            canvasBottom = 0xFF0C0A21;
            surface = 0xDE211D40;
            surfaceElevated = 0xEB39315B;
            surfaceRecessed = 0x69141032;
            stroke = 0x665F5884;
            strokeStrong = 0x89A89CDA;
            divider = 0x3AACA4DA;
            textPrimary = 0xFFFBF9FF;
            textSecondary = 0xFFD9D2F1;
            textTertiary = 0xFFB3ABD0;
            ctaBg = 0xFFE3DCFF;
            ctaBgDisabled = 0xB5322A56;
            ctaRimDisabled = 0x598B83AC;
            ctaText = 0xFF251548;
            ctaTextDisabled = 0xFFC2BAE0;
            ctaRipple = 0x261F104D;
            secondaryRipple = 0x2CF6EDFF;
            pineAccent = 0xFFD1C1FF;
            pineSoftBg = 0xB244386F;
            readyAccent = 0xFFD9CFFF;
            readySoftBg = 0xAD372B60;
            readyRim = 0x788D7ED6;
            sericaAccent = 0xFFD6C9FF;
            sericaSoftBg = 0xD73B305D;
            sericaRim = 0x5AB69CEE;
            warnAccent = 0xFFE8BC78;
            warnSoftBg = 0xFF31271A;
            warnRim = 0x52E8BC78;
            dangerAccent = 0xFFED9E87;
            dangerSoftBg = 0xFF331E21;
            dangerRim = 0x5CED9E87;
            switchTrackOff = 0x995B5579;
            switchThumb = 0xFFFBF7FF;
            switchStrokeOff = 0x4DB7A5ED;
            switchStrokeOn = 0x6BFFF8FF;
            rowRipple = 0x1EE6DBFF;
            stagePillText = 0xFFF9F5FF;
            particleColors = new int[]{0xFFFBF4FF, 0xFFCFC0FF, 0xFFA58AF8};
        } else if (tone == TONE_OBSIDIAN) {
            // 曜黑
            dark = true;
            canvasTop = 0xFF141317;
            canvasBottom = 0xFF0D0D13;
            surface = 0xE1211F24;
            surfaceElevated = 0xEB39343D;
            surfaceRecessed = 0x62100F16;
            stroke = 0x7075665A;
            strokeStrong = 0x89938473;
            divider = 0x3AC5A884;
            textPrimary = 0xFFFFFAF1;
            textSecondary = 0xFFE6D8C7;
            textTertiary = 0xFFC4B8AA;
            ctaBg = 0xFFF6DEB6;
            ctaBgDisabled = 0xBC383137;
            ctaRimDisabled = 0x5BA89780;
            ctaText = 0xFF2C1D0E;
            ctaTextDisabled = 0xFFCEC6BF;
            ctaRipple = 0x261F180E;
            secondaryRipple = 0x2DFFF1D7;
            pineAccent = 0xFFF5D39D;
            pineSoftBg = 0xAE493F33;
            readyAccent = 0xFFF3DCBA;
            readySoftBg = 0xBE43382F;
            readyRim = 0x8D978055;
            sericaAccent = 0xFFDBD1BC;
            sericaSoftBg = 0xD3372F2C;
            sericaRim = 0x59EEC394;
            warnAccent = 0xFFE6B976;
            warnSoftBg = 0xFF30261A;
            warnRim = 0x52E6B976;
            dangerAccent = 0xFFEB9B82;
            dangerSoftBg = 0xFF321E1D;
            dangerRim = 0x5CEB9B82;
            switchTrackOff = 0x99716B72;
            switchThumb = 0xFFFBF4E4;
            switchStrokeOff = 0x4CCDAB8A;
            switchStrokeOn = 0x65FFFAE7;
            rowRipple = 0x1DFDEDD1;
            stagePillText = 0xFFFCF6EA;
            particleColors = new int[]{0xFFFFF2D7, 0xFFE6BC88, 0xFFEED9BB};
        } else {
            // 极光
            dark = true;
            canvasTop = 0xFF0B273B;
            canvasBottom = 0xFF04131E;
            surface = 0xDE10283A;
            surfaceElevated = 0xEB234458;
            surfaceRecessed = 0x65102030;
            stroke = 0x606795AB;
            strokeStrong = 0x8890BAC9;
            divider = 0x3B90BAC9;
            textPrimary = 0xFFF3FBFF;
            textSecondary = 0xFFC0DCE6;
            textTertiary = 0xFFB3CDD8;
            ctaBg = 0xFFC9F2F1;
            ctaBgDisabled = 0xAE254558;
            ctaRimDisabled = 0x507EABC4;
            ctaText = 0xFF092C36;
            ctaTextDisabled = 0xFFABC5CF;
            ctaRipple = 0x24113040;
            secondaryRipple = 0x29D9EDF6;
            pineAccent = 0xFF9BE3E6;
            pineSoftBg = 0xA32A5165;
            readyAccent = 0xFFA3ECE6;
            readySoftBg = 0xAB163F4C;
            readyRim = 0x7488C6C7;
            sericaAccent = 0xFFC4D4FD;
            sericaSoftBg = 0xD621394D;
            sericaRim = 0x738BBCDA;
            warnAccent = 0xFFE7BA77;
            warnSoftBg = 0xFF322719;
            warnRim = 0x52E7BA77;
            dangerAccent = 0xFFEC9D84;
            dangerSoftBg = 0xFF331F1E;
            dangerRim = 0x5EEC9D84;
            switchTrackOff = 0x9954788B;
            switchThumb = 0xFFF5FBFE;
            switchStrokeOff = 0x4CA5CBDB;
            switchStrokeOn = 0x69DFF8FF;
            rowRipple = 0x1CD7F2FF;
            stagePillText = 0xFFF3FAFF;
            particleColors = new int[]{0xFFEAFBFF, 0xFFA9EAFF, 0xFFADCCFF};
        }
    }

    static SelenisTheme resolve(int tone) {
        return resolve(tone, EFFECT_FULL);
    }

    static SelenisTheme resolve(int tone, int effectMode) {
        return new SelenisTheme(sanitizeTone(tone), effectMode);
    }

    static int sanitizeTone(int tone) {
        // A missing preference uses DEFAULT_TONE. Keep the legacy fallback for invalid saved IDs.
        return (tone == TONE_INDIGO_MIST || tone == TONE_OBSIDIAN || tone == TONE_MOON_IVORY)
                ? tone : TONE_PINE_NIGHT;
    }

    static int sanitizeEffectMode(int mode) {
        if (mode == EFFECT_REDUCED || mode == EFFECT_MINIMAL) return mode;
        return EFFECT_FULL;
    }

    boolean isFullEffects() {
        return effectMode == EFFECT_FULL;
    }

    boolean isReducedEffects() {
        return effectMode == EFFECT_REDUCED;
    }

    boolean isMinimalEffects() {
        return effectMode == EFFECT_MINIMAL;
    }

    boolean allowWindowBlur() {
        return effectMode == EFFECT_FULL;
    }

    boolean allowMicroAnimations() {
        return effectMode != EFFECT_MINIMAL;
    }

    static int dp(Context context, float value) {
        return Math.round(value * context.getResources().getDisplayMetrics().density);
    }

    /** Configure translucent dialog window with optional API 31+ real-time GPU blur behind. */
    static boolean applyDialogGlassWindow(Context context, Window window, float dimAmount,
                                          int blurRadiusDp, boolean allowBlur) {
        if (window == null) return false;
        View decor = window.peekDecorView();
        if (decor == null || !decor.isAttachedToWindow()) {
            window.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            // Mark the initial values explicit before the platform applies the dialog style.
            window.addFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
            window.setDimAmount(dimAmount);
        }
        // Update the existing window in one transaction. Switching to reduced
        // effects must also remove blur that an earlier palette enabled.
        WindowManager.LayoutParams lp = window.getAttributes();
        lp.flags |= WindowManager.LayoutParams.FLAG_DIM_BEHIND;
        lp.dimAmount = dimAmount;
        boolean blurActive = false;
        if (Build.VERSION.SDK_INT >= 31) {
            lp.flags &= ~WindowManager.LayoutParams.FLAG_BLUR_BEHIND;
            try {
                WindowManager wm = window.getWindowManager();
                blurActive = allowBlur && blurRadiusDp > 0 && wm != null && wm.isCrossWindowBlurEnabled();
                lp.setBlurBehindRadius(blurActive ? dp(context, blurRadiusDp) : 0);
                if (blurActive) lp.flags |= WindowManager.LayoutParams.FLAG_BLUR_BEHIND;
            } catch (RuntimeException error) {
                blurActive = false;
                LauncherWarning.WINDOW_BLUR.report(error);
            }
        }
        window.setAttributes(lp);
        return blurActive;
    }

    /** Keep the footer reachable even when the body needs to scroll. */
    static LinearLayout dialogFooter(Context activity, LinearLayout card, View scroll) {
        LinearLayout.LayoutParams scrollLp = new LinearLayout.LayoutParams(-1, -2, 1f);
        scrollLp.topMargin = dp(activity, 14);
        card.addView(scroll, scrollLp);

        LinearLayout footer = new DialogActions(activity);
        LinearLayout.LayoutParams footLp = new LinearLayout.LayoutParams(-1, -2);
        footLp.topMargin = dp(activity, 13);
        card.addView(footer, footLp);
        return footer;
    }

    /** Measure the actual labels, including accessibility fonts, before choosing a layout. */
    static final class DialogActions extends LinearLayout {
        private final int gap;

        DialogActions(Context context) {
            super(context);
            gap = dp(context, 10);
            setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
            setBaselineAligned(false);
        }

        @Override protected void onMeasure(int widthSpec, int heightSpec) {
            int available = MeasureSpec.getSize(widthSpec) - getPaddingLeft() - getPaddingRight();
            int requested = Math.max(0, getChildCount() - 1) * gap;
            for (int i = 0; i < getChildCount(); ++i) {
                View child = getChildAt(i);
                child.measure(MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED),
                        MeasureSpec.makeMeasureSpec(child.getLayoutParams().height, MeasureSpec.EXACTLY));
                requested += child.getMeasuredWidth();
            }
            boolean stack = requested > available && MeasureSpec.getMode(widthSpec) != MeasureSpec.UNSPECIFIED;
            setOrientation(stack ? VERTICAL : HORIZONTAL);
            for (int i = 0; i < getChildCount(); ++i) {
                LayoutParams lp = (LayoutParams) getChildAt(i).getLayoutParams();
                lp.width = stack ? LayoutParams.MATCH_PARENT : LayoutParams.WRAP_CONTENT;
                lp.setMarginEnd(!stack && i + 1 < getChildCount() ? gap : 0);
                lp.topMargin = stack && i > 0 ? gap : 0;
            }
            super.onMeasure(widthSpec, heightSpec);
        }
    }

    /** One quiet readout, with a separator that follows the available reading width. */
    LinearLayout propertyPair(Context context, View first, View second) {
        float fontScale = Math.max(1f, context.getResources().getConfiguration().fontScale);
        int width = context.getResources().getDisplayMetrics().widthPixels;
        boolean stack = Math.min(width, dp(context, 560)) < dp(context, 345 * fontScale);
        LinearLayout group = new LinearLayout(context);
        group.setBaselineAligned(false);
        group.setOrientation(stack ? LinearLayout.VERTICAL : LinearLayout.HORIZONTAL);
        View rule = new View(context);
        rule.setBackgroundColor(divider);
        int inset = dp(context, 10);
        if (stack) {
            group.addView(first, new LinearLayout.LayoutParams(-1, -2));
            LinearLayout.LayoutParams split = new LinearLayout.LayoutParams(-1, 1);
            split.setMargins(inset, 0, inset, 0);
            group.addView(rule, split);
            group.addView(second, new LinearLayout.LayoutParams(-1, -2));
        } else {
            group.addView(first, new LinearLayout.LayoutParams(0, -1, 1f));
            LinearLayout.LayoutParams split = new LinearLayout.LayoutParams(1, -1);
            split.setMargins(0, inset, 0, inset);
            group.addView(rule, split);
            group.addView(second, new LinearLayout.LayoutParams(0, -1, 1f));
        }
        return group;
    }

    LinearLayout dialogButton(Context activity, int iconRes, String label, boolean primary, boolean compact) {
        LinearLayout btn = new LinearLayout(activity);
        btn.setOrientation(LinearLayout.HORIZONTAL);
        btn.setFocusable(true);
        btn.setContentDescription(label);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(dp(activity, compact ? 14 : 16), 0, dp(activity, compact ? 16 : 18), 0);
        btn.setBackground(primary ? primaryButtonBackground(activity, true)
                : secondaryGlassButtonBackground(activity));
        attachPressScale(btn, effectMode);

        int fg = primary ? ctaText : textPrimary;
        if (iconRes != 0) {
            int size = compact ? 16 : 15;
            ImageView ic = new ImageView(activity);
            ic.setImageDrawable(tintedIcon(activity, iconRes, fg, size));
            LinearLayout.LayoutParams icLp = new LinearLayout.LayoutParams(
                    dp(activity, size), dp(activity, size));
            icLp.setMarginEnd(dp(activity, 6));
            btn.addView(ic, icLp);
        }
        TextView tv = new TextView(activity);
        tv.setText(label);
        tv.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        tv.setSingleLine(true);
        tv.setEllipsize(TextUtils.TruncateAt.END);
        tv.setTextColor(fg);
        tv.setTextSize(14);
        tv.setLetterSpacing(.015f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        btn.addView(tv);
        return btn;
    }

    static void applyDialogSheetContent(Context context, Dialog dialog, View card, int maxCardWidthDp) {
        FrameLayout frame = new FrameLayout(context);
        frame.setClipChildren(false);
        frame.setClipToPadding(false);
        int screenH = context.getResources().getDisplayMetrics().heightPixels;
        boolean compactHeight = screenH < dp(context, 460);
        int marginH = dp(context, context.getResources().getDisplayMetrics().widthPixels < dp(context, 390) ? 12 : 20);
        int marginTop = dp(context, compactHeight ? 10 : 16);
        int marginBottom = dp(context, compactHeight ? 10 : 16);
        frame.setPadding(marginH, marginTop, marginH, marginBottom);
        frame.addView(card, new FrameLayout.LayoutParams(-1, -2));
        dialog.setContentView(frame);
        Window window = dialog.getWindow();
        if (window != null) {
            int screenW = context.getResources().getDisplayMetrics().widthPixels;
            int cardMaxPx = dp(context, maxCardWidthDp);
            int targetCardW = Math.min(screenW - marginH * 2, cardMaxPx);
            window.setLayout(targetCardW + marginH * 2, ViewGroup.LayoutParams.WRAP_CONTENT);
        }
    }

    /** Synchronous AT_MOST height-capped ScrollView immune to post-layout race conditions. */
    static final class MaxHeightScrollView extends ScrollView {
        private final int maxHeightPx;

        MaxHeightScrollView(Context context, int maxHeightPx) {
            super(context);
            this.maxHeightPx = Math.max(1, maxHeightPx);
        }

        @Override
        protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
            int mode = MeasureSpec.getMode(heightMeasureSpec);
            if (mode == MeasureSpec.EXACTLY) {
                // A weighted parent can remeasure us after reserving the fixed header and footer.
                super.onMeasure(widthMeasureSpec, heightMeasureSpec);
                return;
            }
            int limit = mode == MeasureSpec.AT_MOST
                    ? Math.min(maxHeightPx, MeasureSpec.getSize(heightMeasureSpec)) : maxHeightPx;
            super.onMeasure(widthMeasureSpec, MeasureSpec.makeMeasureSpec(limit, MeasureSpec.AT_MOST));
        }
    }

    static void finishEntrance(View view) {
        view.animate().cancel();
        view.setAlpha(1f);
        view.setScaleX(1f);
        view.setScaleY(1f);
        view.setTranslationY(0f);
        view.setTranslationX(0f);
    }

    /** Subtle modal sheet emergence animation respecting effect mode and system animator scale. */
    static void animateDialogEntrance(Context context, View card, int effectMode) {
        if (effectMode == EFFECT_MINIMAL || !ValueAnimator.areAnimatorsEnabled()) return;
        if (effectMode == EFFECT_REDUCED) {
            card.setAlpha(0f);
            card.animate().alpha(1f).setDuration(110L).start();
            return;
        }
        card.setAlpha(0f);
        card.setScaleX(.986f);
        card.setScaleY(.986f);
        card.setTranslationY(dp(context, 9));
        card.animate()
                .alpha(1f)
                .scaleX(1f)
                .scaleY(1f)
                .translationY(0f)
                .setDuration(206L)
                .setInterpolator(new DecelerateInterpolator(2.2f))
                .start();
    }

    LinearLayout dialogCard(Context context, Dialog dialog, String title, String subtitle, boolean compactHeight) {
        boolean blurActive = applyDialogGlassWindow(context, dialog.getWindow(),
                dark ? 0.32f : 0.14f, 24, allowWindowBlur());
        LinearLayout card = new LinearLayout(context);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(cardBackground(context, 26, blurActive));
        int pad = dp(context, compactHeight ? 16 : 22);
        card.setPadding(pad, pad, pad, dp(context, compactHeight ? 16 : 20));

        LinearLayout header = new LinearLayout(context);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout titleCol = new LinearLayout(context);
        titleCol.setOrientation(LinearLayout.VERTICAL);

        TextView heading = new TextView(context);
        heading.setText(title);
        heading.setTextColor(textPrimary);
        heading.setTextSize(compactHeight ? 19 : 21);
        heading.setAccessibilityHeading(true);
        heading.setLetterSpacing(.02f);
        heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        titleCol.addView(heading);

        if (subtitle != null && !subtitle.isEmpty()) {
            TextView sub = new TextView(context);
            sub.setText(subtitle);
            sub.setTextColor(textTertiary);
            sub.setTextSize(12.5f);
            sub.setMaxLines(1);
            sub.setEllipsize(TextUtils.TruncateAt.END);
            LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(-1, -2);
            sLp.topMargin = dp(context, 2);
            titleCol.addView(sub, sLp);
        }
        header.addView(titleCol, new LinearLayout.LayoutParams(0, -2, 1f));

        ImageView closeBtn = closeControl(context, dialog);
        int closeSize = dp(context, 48);
        header.addView(closeBtn, new LinearLayout.LayoutParams(closeSize, closeSize));
        card.addView(header);
        return card;
    }

    ImageView collapseControl(Context context, Runnable collapse) {
        ImageView button = new ImageView(context);
        button.setImageDrawable(tintedIcon(context, R.drawable.ic_chevron_right, textPrimary, 20));
        button.setRotation(90f);
        button.setScaleType(ImageView.ScaleType.CENTER);
        button.setBackground(selectableRowBackground(context, 24, false));
        button.setContentDescription("收起");
        button.setTooltipText("收起");
        button.setFocusable(true);
        button.setOnClickListener(v -> collapse.run());
        attachPressScale(button, effectMode);
        return button;
    }

    ImageView closeControl(Context context, Dialog dialog) {
        ImageView close = new ImageView(context);
        close.setImageDrawable(tintedIcon(context, R.drawable.ic_close, textSecondary, 20));
        close.setScaleType(ImageView.ScaleType.FIT_CENTER);
        int pad = dp(context, 14);
        close.setPadding(pad, pad, pad, pad);
        close.setBackground(pillButtonBackground(context));
        close.setContentDescription("关闭");
        close.setFocusable(true);
        close.setOnClickListener(v -> dialog.dismiss());
        attachPressScale(close, effectMode);
        return close;
    }

    void addSectionTitle(Context context, LinearLayout parent, String text, int topMarginDp) {
        TextView tv = new TextView(context);
        tv.setText(text);
        tv.setTextColor(textTertiary);
        tv.setTextSize(12.5f);
        tv.setAccessibilityHeading(true);
        tv.setLetterSpacing(0.035f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        lp.topMargin = dp(context, topMarginDp);
        lp.bottomMargin = dp(context, 8);
        parent.addView(tv, lp);
    }

    /**
     * The backdrop is the illustration, never a screenshot of another window.
     * The tint, rim and soft reflection need no animation clock or extra surface.
     */
    private static final class FrostedSheet extends GradientDrawable {
        private final StageBackdrop.HeroStageArtworkView backdrop;
        private final RectF area = new RectF();
        private final RectF rim = new RectF();
        private final Paint edgePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final int radius;
        private final int highlight;
        private final int shade;

        FrostedSheet(Context context, StageBackdrop.HeroStageArtworkView backdrop, int radius,
                     int[] tints, int highlight, int shade) {
            super(Orientation.TL_BR, tints);
            this.backdrop = backdrop;
            this.radius = radius;
            this.highlight = highlight;
            this.shade = shade;
            setCornerRadius(radius);
            edgePaint.setStyle(Paint.Style.STROKE);
            edgePaint.setStrokeWidth(Math.max(1, .8f * context.getResources().getDisplayMetrics().density));
        }

        @Override protected void onBoundsChange(Rect bounds) {
            super.onBoundsChange(bounds);
            area.set(bounds);
            rim.set(area);
            float inset = edgePaint.getStrokeWidth() * .5f;
            rim.inset(inset, inset);
            if (rim.isEmpty()) return;
            edgePaint.setShader(new LinearGradient(rim.left, rim.top, rim.right, rim.bottom,
                    new int[]{highlight, blendAlpha(highlight, .46f), shade, blendAlpha(highlight, .65f)},
                    new float[]{0, .4f, .76f, 1}, Shader.TileMode.CLAMP));
        }

        @Override public void draw(Canvas canvas) {
            if (area.isEmpty()) return;
            if (backdrop != null && getCallback() instanceof View) {
                backdrop.drawFrost(canvas, (View) getCallback(), area, radius, getAlpha() * 9 / 10);
            }
            super.draw(canvas);
            if (rim.isEmpty()) return;
            float inner = radius - edgePaint.getStrokeWidth() * .5f;
            edgePaint.setAlpha(getAlpha());
            canvas.drawRoundRect(rim, inner, inner, edgePaint);
        }
    }

    private int edge() {
        return dark ? 0x40FFFFFF : 0xD8FFFFFF;
    }

    private static GradientDrawable panel(int radius, int fill, int line) {
        GradientDrawable result = new GradientDrawable();
        result.setCornerRadius(radius);
        result.setColor(fill);
        if (line != Color.TRANSPARENT) result.setStroke(1, line);
        return result;
    }

    private Drawable sheet(Context context, StageBackdrop.HeroStageArtworkView backdrop,
                           int radius, int opacity) {
        if (!isFullEffects()) return panel(radius, withAlpha(surface, 245), edge());
        int top = withAlpha(dark ? surfaceElevated : Color.WHITE, opacity + (dark ? 15 : 37));
        int base = withAlpha(surface, opacity);
        int bottom = withAlpha(dark ? surface : 0xFFEEF5FF, opacity + 18);
        return new FrostedSheet(context, backdrop, radius, new int[]{top, base, bottom},
                dark ? 0x78FFFFFF : 0xFFFFFFFF, withAlpha(pineAccent, dark ? 50 : 44));
    }

    Drawable landingBackground(Context context, StageBackdrop.HeroStageArtworkView artwork) {
        return sheet(context, artwork, dp(context, 24), dark ? 158 : 105);
    }

    Drawable toolbarBackground(Context context, StageBackdrop.HeroStageArtworkView artwork) {
        return sheet(context, artwork, dp(context, 29), dark ? 153 : 120);
    }

    Drawable cardBackground(Context context, float radiusDp, boolean blurActive) {
        boolean sample = !blurActive && isFullEffects() && context instanceof LauncherActivity;
        int opacity = blurActive || sample ? (dark ? 185 : 166) : 245;
        return sheet(context, sample ? ((LauncherActivity) context).backdrop() : null,
                dp(context, radiusDp), opacity);
    }

    Drawable recessedBackground(Context context, float radiusDp) {
        return panel(dp(context, radiusDp), surfaceRecessed, Color.TRANSPARENT);
    }

    Drawable tintedBannerBackground(Context context, float radiusDp, int fillColor, int rimColor) {
        return panel(dp(context, radiusDp), fillColor, blendAlpha(rimColor, .65f));
    }

    Drawable glassPillBackground(Context context, float radiusDp) {
        int radius = dp(context, radiusDp);
        int fill = dark ? withAlpha(surfaceElevated, 152) : 0xA9FFFFFF;
        return feedback(panel(radius, fill, edge()), radius, secondaryRipple);
    }

    Drawable interactiveStagePillBackground(Context context, int fill, int line) {
        int radius = dp(context, 100);
        return feedback(panel(radius, fill, blendAlpha(line, .72f)), radius, secondaryRipple);
    }

    Drawable interactivePanel(Context context, Drawable background, float radiusDp) {
        return feedback(background, dp(context, radiusDp), rowRipple);
    }

    Drawable circleBackground(int fillColor, int strokeColor, int strokePx) {
        GradientDrawable bg = new GradientDrawable();
        bg.setShape(GradientDrawable.OVAL);
        bg.setColor(fillColor);
        if (strokeColor != Color.TRANSPARENT && strokePx > 0) {
            bg.setStroke(strokePx, strokeColor);
        }
        return bg;
    }

    Drawable primaryButtonBackground(Context context, boolean enabled) {
        int radius = dp(context, 16);
        if (!enabled) return panel(radius, ctaBgDisabled, ctaRimDisabled);
        GradientDrawable button = panel(radius, ctaBg, dark ? 0xBBFFFFFF : 0x4A1E4573);
        if (isFullEffects()) {
            int gleam;
            switch (tone) {
                case TONE_MOON_IVORY: gleam = 0xFF426D93; break;
                case TONE_INDIGO_MIST: gleam = 0xFFF7F3FF; break;
                case TONE_OBSIDIAN: gleam = 0xFFFFF2DB; break;
                default: gleam = 0xFFEBFFFF;
            }
            button.setOrientation(GradientDrawable.Orientation.TL_BR);
            button.setColors(new int[]{gleam, ctaBg});
        }
        return feedback(button, radius, ctaRipple);
    }

    Drawable selectedPane(Context context, int radiusDp) {
        return panel(dp(context, radiusDp), withAlpha(surfaceElevated, dark ? 228 : 242),
                dark ? withAlpha(pineAccent, 65) : Color.WHITE);
    }

    Drawable iconPlate(Context context) {
        return panel(dp(context, 11), withAlpha(pineAccent, dark ? 32 : 19), Color.TRANSPARENT);
    }

    Drawable secondaryGlassButtonBackground(Context context) {
        return glassPillBackground(context, 16);
    }

    Drawable pillButtonBackground(Context context) {
        return glassPillBackground(context, 100);
    }

    Drawable selectableRowBackground(Context context, float radiusDp, boolean highlighted) {
        int radius = dp(context, radiusDp);
        return feedback(panel(radius, highlighted ? pineSoftBg : Color.TRANSPARENT, highlighted ? edge() : Color.TRANSPARENT),
                radius, rowRipple);
    }

    private Drawable feedback(Drawable content, int radius, int tint) {
        GradientDrawable shape = new GradientDrawable();
        shape.setCornerRadius(radius);
        if (isMinimalEffects() || !ValueAnimator.areAnimatorsEnabled()) {
            // Retain immediate touch and keyboard feedback without scheduling animation frames.
            shape.setColor(new ColorStateList(new int[][]{
                    {android.R.attr.state_enabled, android.R.attr.state_pressed},
                    {android.R.attr.state_enabled, android.R.attr.state_focused}, {}
            }, new int[]{tint, blendAlpha(tint, .7f), Color.TRANSPARENT}));
            return new LayerDrawable(new Drawable[]{content, shape});
        }
        shape.setColor(Color.WHITE);
        int ripple = isReducedEffects() ? blendAlpha(tint, .68f) : tint;
        return new RippleDrawable(ColorStateList.valueOf(ripple), content, shape);
    }

    Drawable tintedIcon(Context context, int resId, int color, int sizeDp) {
        Drawable d = context.getDrawable(resId);
        if (d == null) return null;
        d = d.mutate();
        d.setTint(color);
        int px = dp(context, sizeDp);
        d.setBounds(0, 0, px, px);
        return d;
    }

    static void attachPressScale(View view, int effectMode) {
        if (effectMode == EFFECT_MINIMAL || !ValueAnimator.areAnimatorsEnabled()) {
            view.setOnTouchListener(null);
            view.animate().cancel();
            view.setScaleX(1f);
            view.setScaleY(1f);
            return;
        }
        final float targetScale = effectMode == EFFECT_REDUCED ? .992f : .972f;
        final DecelerateInterpolator ease = new DecelerateInterpolator(1.7f);
        final long downMs = effectMode == EFFECT_REDUCED ? 55L : 76L;
        final long upMs = effectMode == EFFECT_REDUCED ? 95L : 150L;
        view.setOnTouchListener((v, event) -> {
            if (!v.isEnabled()) return false;
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) {
                v.animate().scaleX(targetScale).scaleY(targetScale)
                        .setInterpolator(ease).setDuration(downMs).start();
            } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                v.animate().scaleX(1f).scaleY(1f)
                        .setInterpolator(ease).setDuration(upMs).start();
            }
            return false;
        });
    }

    static int blendAlpha(int color, float factor) {
        int a = Math.max(0, Math.min(255, Math.round(Color.alpha(color) * factor)));
        return (color & 0x00FFFFFF) | (a << 24);
    }

    static int withAlpha(int color, int alpha) {
        int a = Math.max(0, Math.min(255, alpha));
        return (color & 0x00FFFFFF) | (a << 24);
    }
}
