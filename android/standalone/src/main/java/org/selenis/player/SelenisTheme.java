// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.app.Dialog;
import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.LinearGradient;
import android.graphics.Outline;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.Build;
import android.provider.Settings;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.ScrollView;

/**
 * Curated frosted-glass design system for Selenis ("素月").
 * Supports three nocturnal themes (松夜 / 星蓝 / 墨玉) plus a daylight ivory-parchment
 * Light Theme (素白), and three performance-aware visual effect tiers (完整 / 淡化 / 极简)
 * so low-end Android devices stay crisp and responsive.
 */
final class SelenisTheme {
    static final int TONE_PINE_NIGHT = 0;   // 松夜 (Signature Pine-Rain nocturnal)
    static final int TONE_INDIGO_MIST = 1;  // 星蓝 (Serica misty midnight)
    static final int TONE_OBSIDIAN = 2;     // 墨玉 (Pure cinema obsidian)
    static final int TONE_MOON_IVORY = 3;   // 素白 (Moonlit ivory parchment light theme)

    static final int EFFECT_FULL = 0;       // 完整特效（背景粒子、柔和模糊与丝滑过渡）
    static final int EFFECT_REDUCED = 1;    // 淡化特效（低端机省电：减量低帧粒子、关闭实时模糊）
    static final int EFFECT_MINIMAL = 2;    // 极简模式（关闭粒子与模糊，零后台绘制开销）

    final boolean dark;
    final int tone;
    final int effectMode;
    final int canvasTop;
    final int canvasBottom;
    final int glowPrimary;
    final int glowSecondary;
    final int surface;
    final int surfaceTop;
    final int surfaceBottom;
    final int surfaceElevated;
    final int surfaceRecessed;
    final int recessedSheen;
    final int recessedRimStart;
    final int recessedRimMid;
    final int recessedRimEnd;
    final int glassPillTop;
    final int glassPillBottom;
    final int glassSheenTop;
    final int specularStart;
    final int specularMid;
    final int specularEnd;
    final int stageRimGlint;
    final int stroke;
    final int strokeStrong;
    final int divider;
    final int textPrimary;
    final int textSecondary;
    final int textTertiary;
    final int ctaBg;
    final int ctaBgTop;
    final int ctaBgBottom;
    final int ctaSheen;
    final int ctaRimStart;
    final int ctaRimMid;
    final int ctaRimEnd;
    final int ctaBgDisabled;
    final int ctaRimDisabled;
    final int ctaText;
    final int ctaTextDisabled;
    final int ctaRipple;
    final int secondaryBgTop;
    final int secondaryBgBottom;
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
    final int switchShadow;
    final int switchThumbRim;
    final int rowRipple;
    final int stagePillNeutralTop;
    final int stagePillNeutralBottom;
    final int stagePillText;
    final int[] particleColors;

    private SelenisTheme(int tone, int effectMode) {
        this.tone = tone;
        this.effectMode = sanitizeEffectMode(effectMode);
        if (tone == TONE_MOON_IVORY) {
            // 素白宣月 (Warm moonlit ivory parchment & deep pine ink — Daylight Light Theme)
            dark = false;
            canvasTop = 0xFFF2ECE0;
            canvasBottom = 0xFFE3DAC7;
            glowPrimary = 0x58C2DBC9;
            glowSecondary = 0x4CE4D1AC;
            surface = 0xF7FCF9F3;
            surfaceTop = 0xFAFFFDF8;
            surfaceBottom = 0xF8F4EFE4;
            surfaceElevated = 0xFFFFFFFF;
            surfaceRecessed = 0xEAEDE6D9;
            recessedSheen = 0x38FFFFFF;
            recessedRimStart = 0x4882988D;
            recessedRimMid = 0x308CA297;
            recessedRimEnd = 0x3A7A9085;
            glassPillTop = 0xF2FFFDF8;
            glassPillBottom = 0xE6F3ECE0;
            glassSheenTop = 0x48FFFFFF;
            specularStart = 0x56849A8F;
            specularMid = 0x348FA59A;
            specularEnd = 0x487A9085;
            stageRimGlint = Color.TRANSPARENT;
            stroke = 0xFFD0C9B9;
            strokeStrong = 0xFF9EB3A8;
            divider = 0xFFDBD4C5;
            textPrimary = 0xFF152C25;
            textSecondary = 0xFF476057;
            textTertiary = 0xFF677E76;
            ctaBg = 0xFF1E473D;
            ctaBgTop = 0xFF28584C;
            ctaBgBottom = 0xFF173830;
            ctaSheen = 0x26FFFFFF;
            ctaRimStart = 0x5CA9D2BF;
            ctaRimMid = 0x28A9D2BF;
            ctaRimEnd = 0x2A0B1C18;
            ctaBgDisabled = 0xCCE2DDD0;
            ctaRimDisabled = 0x448BA096;
            ctaText = 0xFFF9F4E7;
            ctaTextDisabled = 0xFF83968E;
            ctaRipple = 0x30FFFFFF;
            secondaryBgTop = 0xECFCF9F2;
            secondaryBgBottom = 0xDEF0E9DB;
            secondaryRipple = 0x1E152C25;
            pineAccent = 0xFF236854;
            pineSoftBg = 0xFFDFEFE8;
            readyAccent = 0xFF197A53;
            readySoftBg = 0xFFE0F2EA;
            readyRim = 0x7E59B28B;
            sericaAccent = 0xFF2A698A;
            sericaSoftBg = 0xFFE0EFF6;
            sericaRim = 0x7E69A4C5;
            warnAccent = 0xFFA76112;
            warnSoftBg = 0xFFFAF0DE;
            warnRim = 0x86D49A4A;
            dangerAccent = 0xFFB84130;
            dangerSoftBg = 0xFFFCE9E5;
            dangerRim = 0x86DA8275;
            switchTrackOff = 0xFFCCD6D0;
            switchThumb = 0xFFFFFFFF;
            switchStrokeOff = 0x58869D93;
            switchStrokeOn = 0x45FFFFFF;
            switchShadow = 0x2810241F;
            switchThumbRim = 0x2410241F;
            rowRipple = 0x16152C25;
            stagePillNeutralTop = 0xF5FFFDF8;
            stagePillNeutralBottom = 0xECF5EFE3;
            stagePillText = 0xFF152C25;
            particleColors = new int[]{0xFFC8A055, 0xFF5A9C84, 0xFF79A3BD};
        } else if (tone == TONE_INDIGO_MIST) {
            // 轻绡星蓝 (Deep twilight indigo & luminous silver silk)
            dark = true;
            canvasTop = 0xFF0E1826;
            canvasBottom = 0xFF060B12;
            glowPrimary = 0x4C32587D;
            glowSecondary = 0x38436A8A;
            surface = 0xEA101A28;
            surfaceTop = 0xED172538;
            surfaceBottom = 0xF20C1420;
            surfaceElevated = 0xFF1A293D;
            surfaceRecessed = 0xCC0A111B;
            recessedSheen = 0x08FFFFFF;
            recessedRimStart = 0x24FFFFFF;
            recessedRimMid = 0x14FFFFFF;
            recessedRimEnd = 0x0AFFFFFF;
            glassPillTop = 0x8018283C;
            glassPillBottom = 0x700D1724;
            glassSheenTop = 0x1AE4EFF8;
            specularStart = 0x5EE2EFF8;
            specularMid = 0x24A8C2D8;
            specularEnd = 0x12A8C2D8;
            stageRimGlint = 0x48FFFDF6;
            stroke = 0xFF233750;
            strokeStrong = 0xFF395575;
            divider = 0xFF1B2B40;
            textPrimary = 0xFFF4F6FA;
            textSecondary = 0xFFA9BACB;
            textTertiary = 0xFF6E8398;
            ctaBg = 0xFFF2EFE7;
            ctaBgTop = 0xFFF8F5EE;
            ctaBgBottom = 0xFFE5DFD2;
            ctaSheen = 0x36FFFFFF;
            ctaRimStart = 0x99FFFDF6;
            ctaRimMid = 0x38FFFDF6;
            ctaRimEnd = 0x1A10241F;
            ctaBgDisabled = 0x99162231;
            ctaRimDisabled = 0x26A8C2D8;
            ctaText = 0xFF0D1826;
            ctaTextDisabled = 0xFF6D8298;
            ctaRipple = 0x28101926;
            secondaryBgTop = 0x6E1A2B40;
            secondaryBgBottom = 0x5C101B2B;
            secondaryRipple = 0x2AFFFFFF;
            pineAccent = 0xFF8FBCE0;
            pineSoftBg = 0xFF192D42;
            readyAccent = 0xFF7FD1B2;
            readySoftBg = 0xFF132E2D;
            readyRim = 0x527FD1B2;
            sericaAccent = 0xFFA9CCE0;
            sericaSoftBg = 0xFF192E40;
            sericaRim = 0x4FA9CCE0;
            warnAccent = 0xFFE8BC78;
            warnSoftBg = 0xFF31271A;
            warnRim = 0x52E8BC78;
            dangerAccent = 0xFFED9E87;
            dangerSoftBg = 0xFF331E21;
            dangerRim = 0x5CED9E87;
            switchTrackOff = 0xFF26384E;
            switchThumb = 0xFFF7F9FC;
            switchStrokeOff = 0x42DCE8E0;
            switchStrokeOn = 0x55FFFDF6;
            switchShadow = 0x40000000;
            switchThumbRim = 0x28081412;
            rowRipple = 0x1CFFFFFF;
            stagePillNeutralTop = 0xA8172538;
            stagePillNeutralBottom = 0x9C060B12;
            stagePillText = 0xFFF0F4F0;
            particleColors = new int[]{0xFFE6F0FA, 0xFF9AC5E6, 0xFFF2E9D1};
        } else if (tone == TONE_OBSIDIAN) {
            // 静谧墨玉 (Pure cinema obsidian & champagne moonlight)
            dark = true;
            canvasTop = 0xFF121418;
            canvasBottom = 0xFF07080A;
            glowPrimary = 0x3A384542;
            glowSecondary = 0x2A2D3742;
            surface = 0xEC131519;
            surfaceTop = 0xEF1A1D22;
            surfaceBottom = 0xF30D0F12;
            surfaceElevated = 0xFF1E2228;
            surfaceRecessed = 0xCC0B0D10;
            recessedSheen = 0x08FFFFFF;
            recessedRimStart = 0x24FFFFFF;
            recessedRimMid = 0x14FFFFFF;
            recessedRimEnd = 0x0AFFFFFF;
            glassPillTop = 0x801F2329;
            glassPillBottom = 0x70111317;
            glassSheenTop = 0x16FFFDF8;
            specularStart = 0x52F6EFE0;
            specularMid = 0x20FFFFFF;
            specularEnd = 0x10FFFFFF;
            stageRimGlint = 0x48FFFDF6;
            stroke = 0xFF262A32;
            strokeStrong = 0xFF3D434E;
            divider = 0xFF1E2228;
            textPrimary = 0xFFF6F2EA;
            textSecondary = 0xFFA8ACB2;
            textTertiary = 0xFF71767E;
            ctaBg = 0xFFF3E9D2;
            ctaBgTop = 0xFFFAF3E2;
            ctaBgBottom = 0xFFE6D8B8;
            ctaSheen = 0x36FFFFFF;
            ctaRimStart = 0x99FFFDF6;
            ctaRimMid = 0x38FFFDF6;
            ctaRimEnd = 0x1A10241F;
            ctaBgDisabled = 0x991C1F25;
            ctaRimDisabled = 0x24FFFFFF;
            ctaText = 0xFF111316;
            ctaTextDisabled = 0xFF6B7078;
            ctaRipple = 0x28000000;
            secondaryBgTop = 0x6E22262D;
            secondaryBgBottom = 0x5C14171C;
            secondaryRipple = 0x2AFFFFFF;
            pineAccent = 0xFFA2C4B2;
            pineSoftBg = 0xFF1E2B25;
            readyAccent = 0xFF83CFA9;
            readySoftBg = 0xFF172B23;
            readyRim = 0x5283CFA9;
            sericaAccent = 0xFF9EC0D4;
            sericaSoftBg = 0xFF1B2732;
            sericaRim = 0x4F9EC0D4;
            warnAccent = 0xFFE6B976;
            warnSoftBg = 0xFF30261A;
            warnRim = 0x52E6B976;
            dangerAccent = 0xFFEB9B82;
            dangerSoftBg = 0xFF321E1D;
            dangerRim = 0x5CEB9B82;
            switchTrackOff = 0xFF2B2F37;
            switchThumb = 0xFFF9F6EE;
            switchStrokeOff = 0x42DCE8E0;
            switchStrokeOn = 0x55FFFDF6;
            switchShadow = 0x40000000;
            switchThumbRim = 0x28081412;
            rowRipple = 0x1AFFFFFF;
            stagePillNeutralTop = 0xA81A1D22;
            stagePillNeutralBottom = 0x9C07080A;
            stagePillText = 0xFFF0F4F0;
            particleColors = new int[]{0xFFF4EBD4, 0xFFD0D8D4, 0xFFA2C4B2};
        } else {
            // 松墨夜月 (Signature Pine-Rain nocturnal frosted glass)
            dark = true;
            canvasTop = 0xFF0E201C;
            canvasBottom = 0xFF060E0C;
            glowPrimary = 0x4E295B4E;
            glowSecondary = 0x382A4F63;
            surface = 0xEA10211D;
            surfaceTop = 0xED172E29;
            surfaceBottom = 0xF20B1714;
            surfaceElevated = 0xFF19322C;
            surfaceRecessed = 0xCC091512;
            recessedSheen = 0x08FFFFFF;
            recessedRimStart = 0x24FFFFFF;
            recessedRimMid = 0x14FFFFFF;
            recessedRimEnd = 0x0AFFFFFF;
            glassPillTop = 0x8018312B;
            glassPillBottom = 0x700C1A17;
            glassSheenTop = 0x18F5EFE0;
            specularStart = 0x5AF5EFE0;
            specularMid = 0x24C8DCD2;
            specularEnd = 0x129FB7A5;
            stageRimGlint = 0x48FFFDF6;
            stroke = 0xFF223D36;
            strokeStrong = 0xFF365D53;
            divider = 0xFF1A312B;
            textPrimary = 0xFFF6F0E1;
            textSecondary = 0xFFA7BCB2;
            textTertiary = 0xFF6F8A7F;
            ctaBg = 0xFFF2E8CF;
            ctaBgTop = 0xFFF9F2E0;
            ctaBgBottom = 0xFFE5D7B6;
            ctaSheen = 0x36FFFFFF;
            ctaRimStart = 0x99FFFDF6;
            ctaRimMid = 0x38FFFDF6;
            ctaRimEnd = 0x1A10241F;
            ctaBgDisabled = 0x99152622;
            ctaRimDisabled = 0x26C8DCD2;
            ctaText = 0xFF0F221D;
            ctaTextDisabled = 0xFF647D74;
            ctaRipple = 0x280F221D;
            secondaryBgTop = 0x6E1B352E;
            secondaryBgBottom = 0x5C0E1F1B;
            secondaryRipple = 0x2AFFFFFF;
            pineAccent = 0xFF9EC7B3;
            pineSoftBg = 0xFF1A352E;
            readyAccent = 0xFF80D2AC;
            readySoftBg = 0xFF153129;
            readyRim = 0x5480D2AC;
            sericaAccent = 0xFFA4C7DB;
            sericaSoftBg = 0xFF182E3B;
            sericaRim = 0x52A4C7DB;
            warnAccent = 0xFFE7BA77;
            warnSoftBg = 0xFF322719;
            warnRim = 0x52E7BA77;
            dangerAccent = 0xFFEC9D84;
            dangerSoftBg = 0xFF331F1E;
            dangerRim = 0x5EEC9D84;
            switchTrackOff = 0xFF264039;
            switchThumb = 0xFFF9F3E4;
            switchStrokeOff = 0x42DCE8E0;
            switchStrokeOn = 0x55FFFDF6;
            switchShadow = 0x40000000;
            switchThumbRim = 0x28081412;
            rowRipple = 0x1CF2E9D1;
            stagePillNeutralTop = 0xA8172E29;
            stagePillNeutralBottom = 0x9C060E0C;
            stagePillText = 0xFFF0F4F0;
            particleColors = new int[]{0xFFF4ECDA, 0xFF9EC7B3, 0xFFA4C7DB};
        }
    }

    static SelenisTheme resolve(int tone) {
        return resolve(tone, EFFECT_FULL);
    }

    static SelenisTheme resolve(int tone, int effectMode) {
        int cleanTone = (tone == TONE_INDIGO_MIST || tone == TONE_OBSIDIAN || tone == TONE_MOON_IVORY)
                ? tone : TONE_PINE_NIGHT;
        return new SelenisTheme(cleanTone, sanitizeEffectMode(effectMode));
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

    boolean allowAmbientCoverBlur() {
        return effectMode == EFFECT_FULL;
    }

    boolean allowMicroAnimations() {
        return effectMode != EFFECT_MINIMAL;
    }

    static int toneSwatchColor(int tone) {
        if (tone == TONE_MOON_IVORY) return 0xFFF2ECE0;
        if (tone == TONE_INDIGO_MIST) return 0xFF244263;
        if (tone == TONE_OBSIDIAN) return 0xFF252930;
        return 0xFF1F473D;
    }

    static int toneSwatchRim(int tone) {
        if (tone == TONE_MOON_IVORY) return 0xFF6B8E7F;
        if (tone == TONE_INDIGO_MIST) return 0xFFA8CCE0;
        if (tone == TONE_OBSIDIAN) return 0xFFE6D8B8;
        return 0xFF9EC7B3;
    }

    static int dp(Context context, float value) {
        return Math.round(value * context.getResources().getDisplayMetrics().density);
    }

    /** Configure translucent dialog window with optional API 31+ real-time GPU blur behind. */
    static boolean applyDialogGlassWindow(Context context, Window window, float dimAmount,
                                          int blurRadiusDp, boolean allowBlur) {
        if (window == null) return false;
        window.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        window.addFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        window.setDimAmount(dimAmount);
        boolean blurActive = false;
        if (allowBlur && Build.VERSION.SDK_INT >= 31 && blurRadiusDp > 0) {
            try {
                WindowManager wm = window.getWindowManager();
                boolean enabled = wm == null || wm.isCrossWindowBlurEnabled();
                if (enabled) {
                    window.addFlags(WindowManager.LayoutParams.FLAG_BLUR_BEHIND);
                    WindowManager.LayoutParams lp = window.getAttributes();
                    lp.setBlurBehindRadius(dp(context, blurRadiusDp));
                    window.setAttributes(lp);
                    blurActive = true;
                }
            } catch (RuntimeException error) {
                LauncherWarning.WINDOW_BLUR.report(error);
                // Keep dim-only fallback on devices without blur compositor support.
            }
        }
        return blurActive;
    }

    /** Wrap a dialog card in a non-clipping margin frame, set content, then size window cleanly. */
    static void applyDialogSheetContent(Context context, Dialog dialog, View card, int maxCardWidthDp) {
        card.setElevation(dp(context, 10));
        if (Build.VERSION.SDK_INT >= 28) {
            card.setOutlineSpotShadowColor(0x52000000);
            card.setOutlineAmbientShadowColor(0x28000000);
        }
        FrameLayout frame = new FrameLayout(context);
        frame.setClipChildren(false);
        frame.setClipToPadding(false);
        int screenH = context.getResources().getDisplayMetrics().heightPixels;
        boolean compactHeight = screenH < dp(context, 460);
        int marginH = dp(context, 20);
        int marginTop = dp(context, compactHeight ? 10 : 16);
        int marginBottom = dp(context, compactHeight ? 12 : 28);
        frame.setPadding(marginH, marginTop, marginH, marginBottom);
        frame.addView(card, new FrameLayout.LayoutParams(-1, -2));
        dialog.setContentView(frame);
        Window window = dialog.getWindow();
        if (window != null) {
            int screenW = context.getResources().getDisplayMetrics().widthPixels;
            int cardMaxPx = dp(context, maxCardWidthDp);
            int targetCardW = Math.min(screenW - dp(context, 40), cardMaxPx);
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
            int capped = MeasureSpec.makeMeasureSpec(maxHeightPx, MeasureSpec.AT_MOST);
            super.onMeasure(widthMeasureSpec, capped);
        }
    }

    /** Subtle modal sheet emergence animation respecting effect mode and system animator scale. */
    static void animateDialogEntrance(Context context, View card, int effectMode) {
        if (effectMode == EFFECT_MINIMAL) return;
        float scale = Settings.Global.getFloat(
                context.getContentResolver(), Settings.Global.ANIMATOR_DURATION_SCALE, 1f);
        if (scale == 0f) return;
        if (effectMode == EFFECT_REDUCED) {
            card.setAlpha(0f);
            card.animate().alpha(1f).setDuration(110L).start();
            return;
        }
        card.setAlpha(0f);
        card.setScaleX(0.965f);
        card.setScaleY(0.965f);
        card.setTranslationY(dp(context, 8));
        card.animate()
                .alpha(1f)
                .scaleX(1f)
                .scaleY(1f)
                .translationY(0f)
                .setDuration(190L)
                .setInterpolator(new DecelerateInterpolator(2.2f))
                .start();
    }

    Drawable cardBackground(Context context, float radiusDp, boolean blurActive) {
        int top = blurActive ? blendAlpha(surfaceTop, dark ? 0.90f : 0.92f) : surfaceTop;
        int bottom = blurActive ? blendAlpha(surfaceBottom, dark ? 0.94f : 0.96f) : surfaceBottom;
        return new GlassPanelDrawable(
                top,
                bottom,
                glassSheenTop,
                specularStart,
                specularMid,
                specularEnd,
                dp(context, radiusDp),
                Math.max(1f, dp(context, 1.05f)));
    }

    Drawable recessedBackground(Context context, float radiusDp) {
        return new GlassPanelDrawable(
                surfaceRecessed,
                surfaceRecessed,
                recessedSheen,
                recessedRimStart,
                recessedRimMid,
                recessedRimEnd,
                dp(context, radiusDp),
                Math.max(1f, dp(context, 0.9f)));
    }

    Drawable tintedBannerBackground(Context context, float radiusDp, int fillColor, int rimColor) {
        return new GlassPanelDrawable(
                fillColor,
                blendAlpha(fillColor, dark ? 0.88f : 0.95f),
                dark ? 0x10FFFFFF : 0x44FFFFFF,
                rimColor,
                blendAlpha(rimColor, 0.45f),
                blendAlpha(rimColor, 0.22f),
                dp(context, radiusDp),
                Math.max(1f, dp(context, 1f)));
    }

    Drawable stageRimDrawable(Context context, float radiusDp) {
        return new StageRimDrawable(
                specularStart,
                specularMid,
                specularEnd,
                stageRimGlint,
                dp(context, radiusDp),
                Math.max(1f, dp(context, 1.15f)));
    }

    Drawable glassPillBackground(Context context, float radiusDp) {
        Drawable content = new GlassPanelDrawable(
                glassPillTop,
                glassPillBottom,
                dark ? 0x14FFFFFF : 0x54FFFFFF,
                specularStart,
                specularMid,
                specularEnd,
                dp(context, radiusDp),
                Math.max(1f, dp(context, 1f)));
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(context, radiusDp));
        return new RippleDrawable(ColorStateList.valueOf(secondaryRipple), content, mask);
    }

    Drawable interactiveStagePillBackground(Context context, int fillTop, int fillBottom, int rimStart) {
        Drawable content = new GlassPanelDrawable(
                fillTop,
                fillBottom,
                dark ? 0x14FFFFFF : 0x52FFFFFF,
                rimStart,
                blendAlpha(rimStart, 0.45f),
                blendAlpha(rimStart, 0.22f),
                dp(context, 100),
                Math.max(1f, dp(context, 0.95f)));
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(context, 100));
        return new RippleDrawable(ColorStateList.valueOf(secondaryRipple), content, mask);
    }

    Drawable chipBackground(Context context, int fillColor, int strokeColor) {
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(fillColor);
        bg.setCornerRadius(dp(context, 100));
        if (strokeColor != Color.TRANSPARENT) {
            bg.setStroke(Math.max(1, dp(context, 0.8f)), strokeColor);
        }
        return bg;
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
        if (!enabled) {
            return new GlassPanelDrawable(
                    ctaBgDisabled,
                    ctaBgDisabled,
                    dark ? 0x06FFFFFF : 0x26FFFFFF,
                    ctaRimDisabled,
                    blendAlpha(ctaRimDisabled, 0.55f),
                    blendAlpha(ctaRimDisabled, 0.25f),
                    dp(context, 16),
                    Math.max(1f, dp(context, 1f)));
        }
        Drawable content = new GlassPanelDrawable(
                ctaBgTop,
                ctaBgBottom,
                ctaSheen,
                ctaRimStart,
                ctaRimMid,
                ctaRimEnd,
                dp(context, 16),
                Math.max(1f, dp(context, 1f)));
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(context, 16));
        return new RippleDrawable(ColorStateList.valueOf(ctaRipple), content, mask);
    }

    Drawable segmentedSelectedBackground(Context context, float radiusDp) {
        Drawable content = new GlassPanelDrawable(
                ctaBgTop,
                ctaBgBottom,
                ctaSheen,
                ctaRimStart,
                ctaRimMid,
                ctaRimEnd,
                dp(context, radiusDp),
                Math.max(1f, dp(context, 0.9f)));
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(context, radiusDp));
        return new RippleDrawable(ColorStateList.valueOf(ctaRipple), content, mask);
    }

    Drawable secondaryGlassButtonBackground(Context context) {
        Drawable content = new GlassPanelDrawable(
                secondaryBgTop,
                secondaryBgBottom,
                dark ? 0x16FFFFFF : 0x52FFFFFF,
                specularStart,
                specularMid,
                specularEnd,
                dp(context, 16),
                Math.max(1f, dp(context, 1.05f)));
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(context, 16));
        return new RippleDrawable(ColorStateList.valueOf(secondaryRipple), content, mask);
    }

    Drawable pillButtonBackground(Context context) {
        return glassPillBackground(context, 100);
    }

    Drawable selectableRowBackground(Context context, float radiusDp, boolean highlighted) {
        Drawable content;
        if (highlighted) {
            content = new GlassPanelDrawable(
                    pineSoftBg,
                    blendAlpha(pineSoftBg, 0.94f),
                    dark ? 0x10FFFFFF : 0x38FFFFFF,
                    specularMid,
                    strokeStrong,
                    blendAlpha(strokeStrong, 0.55f),
                    dp(context, radiusDp),
                    Math.max(1f, dp(context, 1f)));
        } else {
            GradientDrawable plain = new GradientDrawable();
            plain.setColor(Color.TRANSPARENT);
            plain.setCornerRadius(dp(context, radiusDp));
            content = plain;
        }
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(context, radiusDp));
        return new RippleDrawable(ColorStateList.valueOf(rowRipple), content, mask);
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
        if (effectMode == EFFECT_MINIMAL) return;
        final float targetScale = effectMode == EFFECT_REDUCED ? 0.988f : 0.975f;
        final long downMs = effectMode == EFFECT_REDUCED ? 60L : 85L;
        final long upMs = effectMode == EFFECT_REDUCED ? 95L : 150L;
        view.setOnTouchListener((v, event) -> {
            if (!v.isEnabled()) return false;
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) {
                v.animate().scaleX(targetScale).scaleY(targetScale).setDuration(downMs).start();
            } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                v.animate().scaleX(1f).scaleY(1f).setDuration(upMs).start();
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

    /** Multi-layer optical frosted glass surface with subtle top sheen & directional specular rim. */
    private static final class GlassPanelDrawable extends Drawable {
        private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint sheenPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint rimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private final Rect lastBounds = new Rect();
        private final int topFill, bottomFill, sheenTop, rimStart, rimMid, rimEnd;
        private final float radius, strokeWidth;

        GlassPanelDrawable(int topFill, int bottomFill, int sheenTop,
                           int rimStart, int rimMid, int rimEnd,
                           float radius, float strokeWidth) {
            this.topFill = topFill;
            this.bottomFill = bottomFill;
            this.sheenTop = sheenTop;
            this.rimStart = rimStart;
            this.rimMid = rimMid;
            this.rimEnd = rimEnd;
            this.radius = radius;
            this.strokeWidth = strokeWidth;
            rimPaint.setStyle(Paint.Style.STROKE);
            rimPaint.setStrokeWidth(strokeWidth);
        }

        @Override
        public void draw(Canvas canvas) {
            Rect b = getBounds();
            int w = b.width(), h = b.height();
            if (w <= 0 || h <= 0) return;
            if (!b.equals(lastBounds)) {
                lastBounds.set(b);
                fillPaint.setShader(new LinearGradient(
                        b.left, b.top, b.left, b.bottom, topFill, bottomFill, Shader.TileMode.CLAMP));
                float sheenBottom = b.top + Math.max(1f, Math.min(h * 0.34f, radius * 2.2f));
                sheenPaint.setShader(new LinearGradient(
                        b.left, b.top, b.left, sheenBottom, sheenTop, Color.TRANSPARENT, Shader.TileMode.CLAMP));
                rimPaint.setShader(new LinearGradient(
                        b.left, b.top, b.right, b.bottom,
                        new int[]{rimStart, rimMid, rimEnd},
                        new float[]{0f, 0.42f, 1f},
                        Shader.TileMode.CLAMP));
            }
            float r = Math.min(radius, Math.min(w, h) * 0.5f);
            float half = strokeWidth * 0.5f;
            rect.set(b.left + half, b.top + half, b.right - half, b.bottom - half);
            canvas.drawRoundRect(rect, r, r, fillPaint);
            if (Color.alpha(sheenTop) > 0) {
                canvas.drawRoundRect(rect, r, r, sheenPaint);
            }
            canvas.drawRoundRect(rect, r, r, rimPaint);
        }

        @Override
        public void getOutline(Outline outline) {
            Rect b = getBounds();
            if (b.isEmpty()) return;
            float r = Math.min(radius, Math.min(b.width(), b.height()) * 0.5f);
            outline.setRoundRect(b, r);
            outline.setAlpha(Color.alpha(topFill) / 255f);
        }

        @Override public void setAlpha(int alpha) {
            fillPaint.setAlpha(alpha);
            sheenPaint.setAlpha(alpha);
            rimPaint.setAlpha(alpha);
        }
        @Override public void setColorFilter(ColorFilter colorFilter) {
            fillPaint.setColorFilter(colorFilter);
            sheenPaint.setColorFilter(colorFilter);
            rimPaint.setColorFilter(colorFilter);
        }
        @SuppressWarnings("deprecation")
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }

    /** Transparent foreground specular edge rim for clipped 16:9 hero stage frames. */
    private static final class StageRimDrawable extends Drawable {
        private final Paint rimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint topGlintPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private final Rect lastBounds = new Rect();
        private final int rimStart, rimMid, rimEnd, glintColor;
        private final float radius, strokeWidth;

        StageRimDrawable(int rimStart, int rimMid, int rimEnd, int glintColor, float radius, float strokeWidth) {
            this.rimStart = rimStart;
            this.rimMid = rimMid;
            this.rimEnd = rimEnd;
            this.glintColor = glintColor;
            this.radius = radius;
            this.strokeWidth = strokeWidth;
            rimPaint.setStyle(Paint.Style.STROKE);
            rimPaint.setStrokeWidth(strokeWidth);
            topGlintPaint.setStyle(Paint.Style.STROKE);
            topGlintPaint.setStrokeWidth(Math.max(1f, strokeWidth * 0.85f));
        }

        @Override
        public void draw(Canvas canvas) {
            Rect b = getBounds();
            int w = b.width(), h = b.height();
            if (w <= 0 || h <= 0) return;
            if (!b.equals(lastBounds)) {
                lastBounds.set(b);
                rimPaint.setShader(new LinearGradient(
                        b.left, b.top, b.right, b.bottom,
                        new int[]{rimStart, rimMid, rimEnd},
                        new float[]{0f, 0.45f, 1f},
                        Shader.TileMode.CLAMP));
                topGlintPaint.setShader(new LinearGradient(
                        b.left + w * 0.08f, b.top, b.right - w * 0.08f, b.top,
                        new int[]{Color.TRANSPARENT, glintColor, Color.TRANSPARENT},
                        new float[]{0f, 0.35f, 1f},
                        Shader.TileMode.CLAMP));
            }
            float r = Math.min(radius, Math.min(w, h) * 0.5f);
            float half = strokeWidth * 0.5f;
            rect.set(b.left + half, b.top + half, b.right - half, b.bottom - half);
            canvas.drawRoundRect(rect, r, r, rimPaint);
            if (Color.alpha(glintColor) > 0) {
                float glintY = b.top + strokeWidth * 1.15f;
                float glintLeft = b.left + r * 1.1f;
                float glintRight = b.right - r * 1.1f;
                if (glintRight > glintLeft) {
                    canvas.drawLine(glintLeft, glintY, glintRight, glintY, topGlintPaint);
                }
            }
        }

        @Override public void setAlpha(int alpha) { rimPaint.setAlpha(alpha); topGlintPaint.setAlpha(alpha); }
        @Override public void setColorFilter(ColorFilter colorFilter) {
            rimPaint.setColorFilter(colorFilter);
            topGlintPaint.setColorFilter(colorFilter);
        }
        @SuppressWarnings("deprecation")
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }
}
