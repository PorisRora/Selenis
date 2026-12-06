// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.app.Activity;
import android.app.Dialog;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.graphics.Typeface;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import com.tyranor.runtime.selenis.GameInspection;
import com.tyranor.runtime.selenis.SelenisPlayerActivity;
import java.util.List;

/**
 * Unified frosted-glass Settings modal sheet:
 * - Save mode (隔离模式 / 官核模式) & manual save management
 * - Appearance tone (素白 Light / 松夜 / 星蓝 / 墨玉) & visual effect tier (完整 / 淡化 / 极简)
 * - Runtime & controls (External Serica, Debug HUD, Back key mode, PC touch compat, Landscape orientation)
 * - Authorized game folder library, Kernel Report, and Open-Source Notices
 */
final class SettingsDialog {
    interface Host extends LibraryDialog.Actions {
        GameInspection getActiveInspection();
        SaveManager.SaveSummary getIsolatedSaveSummary();
        SaveManager.SaveSummary getGameOfficialSaveSummary();
        void onToneChanged(int newTone, int scrollY);
        void onEffectModeChanged(int newEffectMode, int scrollY);
        void onSaveModeChanged(int newSaveMode);
        void onRequestAllFilesAccess();
        void onOpenSaveManager();
        void onOpenInspectionReport();
        void onOpenLibraryFromSettings(Runnable onChanged, Runnable onSwitchedGame);
    }

    private SettingsDialog() {}

    static Dialog show(Activity activity, SelenisTheme theme, SharedPreferences prefs,
                       boolean sericaBundled, Host host, boolean animateEntrance, int initialScrollY) {
        Dialog dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        Window window = dialog.getWindow();
        boolean blurActive = SelenisTheme.applyDialogGlassWindow(
                activity, window, theme.dark ? 0.66f : 0.42f, 24, theme.allowWindowBlur());

        LinearLayout card = new LinearLayout(activity);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(theme.cardBackground(activity, 26, blurActive));
        int screenH = activity.getResources().getDisplayMetrics().heightPixels;
        boolean compactHeight = screenH < SelenisTheme.dp(activity, 460);
        int pad = SelenisTheme.dp(activity, compactHeight ? 16 : 22);
        card.setPadding(pad, pad, pad, pad);

        // Header
        LinearLayout header = new LinearLayout(activity);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        TextView title = new TextView(activity);
        title.setText("设置");
        title.setTextColor(theme.textPrimary);
        title.setTextSize(19.5f);
        title.setLetterSpacing(0.01f);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        header.addView(title, new LinearLayout.LayoutParams(0, -2, 1f));

        ImageView closeBtn = new ImageView(activity);
        closeBtn.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_close, theme.textSecondary, 18));
        closeBtn.setScaleType(ImageView.ScaleType.CENTER);
        closeBtn.setBackground(theme.pillButtonBackground(activity));
        closeBtn.setContentDescription("关闭");
        closeBtn.setOnClickListener(v -> dialog.dismiss());
        int closeSize = SelenisTheme.dp(activity, 36);
        header.addView(closeBtn, new LinearLayout.LayoutParams(closeSize, closeSize));
        card.addView(header);

        int maxBodyH = compactHeight
                ? Math.max(SelenisTheme.dp(activity, 120),
                        Math.min(Math.round(screenH * 0.64f), screenH - SelenisTheme.dp(activity, 136)))
                : Math.max(SelenisTheme.dp(activity, 160),
                        Math.min(Math.round(screenH * 0.72f), screenH - SelenisTheme.dp(activity, 136)));
        SelenisTheme.MaxHeightScrollView scroll = new SelenisTheme.MaxHeightScrollView(activity, maxBodyH);
        scroll.setVerticalScrollBarEnabled(false);
        LinearLayout body = new LinearLayout(activity);
        body.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(body);

        // Section 1: Save Mode & Manual Save Management
        addSectionTitle(activity, theme, body, "存档模式与管理", 16);
        final int[] activeSaveModeRef = {prefs.getInt(LauncherActivity.KEY_SAVE_MODE, SaveManager.MODE_ISOLATED)};
        boolean allFilesGranted = SaveManager.hasAllFilesAccess(activity);

        LinearLayout saveGroup = new LinearLayout(activity);
        saveGroup.setOrientation(LinearLayout.VERTICAL);
        saveGroup.setBackground(theme.recessedBackground(activity, 18));
        int sPad = SelenisTheme.dp(activity, 10);
        saveGroup.setPadding(sPad, sPad, sPad, sPad);

        LinearLayout saveModeBar = new LinearLayout(activity);
        saveModeBar.setOrientation(LinearLayout.HORIZONTAL);
        String[] saveModeLabels = {"隔离模式（默认）", "官核模式（共享）"};
        int[] saveModeValues = {SaveManager.MODE_ISOLATED, SaveManager.MODE_OFFICIAL};
        LinearLayout[] saveModeSegs = new LinearLayout[saveModeLabels.length];
        TextView[] saveModeTexts = new TextView[saveModeLabels.length];

        TextView saveModeDesc = new TextView(activity);
        saveModeDesc.setTextSize(11.5f);
        saveModeDesc.setLineSpacing(0f, 1.28f);

        LinearLayout permSection = new LinearLayout(activity);
        permSection.setOrientation(LinearLayout.VERTICAL);
        addInsetDivider(activity, theme, permSection, 8);
        LinearLayout permRow = buildLinkRow(
                activity, theme, R.drawable.ic_shield_alert, theme.warnAccent,
                "授予所有文件访问权限", "前往开启", theme.warnAccent);
        permRow.setOnClickListener(v -> {
            dialog.dismiss();
            host.onRequestAllFilesAccess();
        });
        permSection.addView(permRow, new LinearLayout.LayoutParams(-1, -2));

        LinearLayout manageSection = new LinearLayout(activity);
        manageSection.setOrientation(LinearLayout.VERTICAL);
        final TextView[] manageBadgeRef = {null};
        if (host.getActiveTree() != null) {
            addInsetDivider(activity, theme, manageSection, 8);
            LinearLayout manageRow = buildLinkRow(
                    activity, theme, R.drawable.ic_save, theme.pineAccent,
                    "手动管理存档（导入 / 导出）", "导入 / 导出", theme.textTertiary);
            manageBadgeRef[0] = findRowTrailingBadge(manageRow);
            manageRow.setOnClickListener(v -> host.onOpenSaveManager());
            manageSection.addView(manageRow, new LinearLayout.LayoutParams(-1, -2));
        }

        Runnable refreshSaveSection = () -> {
            int mode = activeSaveModeRef[0];
            boolean granted = SaveManager.hasAllFilesAccess(activity);
            for (int j = 0; j < saveModeSegs.length; j++) {
                boolean sel = (saveModeValues[j] == mode);
                saveModeSegs[j].setBackground(sel
                        ? theme.segmentedSelectedBackground(activity, 11)
                        : theme.selectableRowBackground(activity, 11, false));
                saveModeTexts[j].setTextColor(sel ? theme.ctaText : theme.textSecondary);
                saveModeTexts[j].setTypeface(Typeface.create(
                        sel ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
            }
            if (mode == SaveManager.MODE_OFFICIAL) {
                saveModeDesc.setText(granted
                        ? "已授予所有文件访问权限 · 直接读写游戏目录中的官核存档，切换模式不会删除任何存档。"
                        : "官核模式需要授予「所有文件访问权限」以直接读写游戏目录；切换模式不会删除任何存档。");
                saveModeDesc.setTextColor(granted ? theme.textSecondary : theme.warnAccent);
                permSection.setVisibility(granted ? View.GONE : View.VISIBLE);
            } else {
                saveModeDesc.setText("无需额外存储权限，存档保存在应用私有目录；官核存档可随时手动导入或导出，切换模式不删档。");
                saveModeDesc.setTextColor(theme.textSecondary);
                permSection.setVisibility(View.GONE);
            }
            if (manageBadgeRef[0] != null) {
                SaveManager.SaveSummary iso = host.getIsolatedSaveSummary();
                SaveManager.SaveSummary off = host.getGameOfficialSaveSummary();
                if (mode == SaveManager.MODE_ISOLATED && off != null && off.hasAnySaves()) {
                    if (iso == null || !iso.hasSlotSaves()) {
                        manageBadgeRef[0].setText("可安全导入 " + off.slotCount + " 槽");
                        manageBadgeRef[0].setTextColor(theme.readyAccent);
                    } else {
                        manageBadgeRef[0].setText("隔离 " + iso.slotCount + " 槽 · 目录含 " + off.slotCount + " 槽");
                        manageBadgeRef[0].setTextColor(theme.warnAccent);
                    }
                } else if (iso != null && iso.hasAnySaves()) {
                    manageBadgeRef[0].setText(iso.shortBadge());
                    manageBadgeRef[0].setTextColor(theme.pineAccent);
                } else {
                    manageBadgeRef[0].setText("导入 / 导出");
                    manageBadgeRef[0].setTextColor(theme.textTertiary);
                }
            }
        };

        for (int i = 0; i < saveModeLabels.length; i++) {
            final int val = saveModeValues[i];
            boolean selected = (val == activeSaveModeRef[0]);
            LinearLayout seg = buildSimpleSegment(activity, theme, saveModeLabels[i], selected, 12.8f);
            saveModeSegs[i] = seg;
            saveModeTexts[i] = (TextView) seg.getChildAt(0);
            seg.setOnClickListener(v -> {
                if (val != activeSaveModeRef[0]) {
                    // Switch save mode in-place without dismissing Settings back to home.
                    activeSaveModeRef[0] = val;
                    refreshSaveSection.run();
                    host.onSaveModeChanged(val);
                }
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, SelenisTheme.dp(activity, 38), 1f);
            if (i > 0) lp.setMarginStart(SelenisTheme.dp(activity, 6));
            saveModeBar.addView(seg, lp);
        }
        saveGroup.addView(saveModeBar, new LinearLayout.LayoutParams(-1, -2));

        LinearLayout.LayoutParams smdLp = new LinearLayout.LayoutParams(-1, -2);
        smdLp.topMargin = SelenisTheme.dp(activity, 8);
        smdLp.setMarginStart(SelenisTheme.dp(activity, 4));
        smdLp.setMarginEnd(SelenisTheme.dp(activity, 4));
        saveGroup.addView(saveModeDesc, smdLp);
        saveGroup.addView(permSection, new LinearLayout.LayoutParams(-1, -2));
        if (host.getActiveTree() != null) {
            saveGroup.addView(manageSection, new LinearLayout.LayoutParams(-1, -2));
        }
        refreshSaveSection.run();
        if (allFilesGranted) {
            permSection.setVisibility(View.GONE);
        }
        body.addView(saveGroup, new LinearLayout.LayoutParams(-1, -2));

        // Section 2: Appearance Tone (Light + 3 Dark themes) & Visual Effects Tier
        addSectionTitle(activity, theme, body, "外观主题与视觉特效", 18);
        LinearLayout visualGroup = new LinearLayout(activity);
        visualGroup.setOrientation(LinearLayout.VERTICAL);
        visualGroup.setBackground(theme.recessedBackground(activity, 18));
        visualGroup.setPadding(sPad, sPad, sPad, sPad);

        int currentTone = prefs.getInt(LauncherActivity.KEY_TONE, SelenisTheme.TONE_PINE_NIGHT);
        LinearLayout toneBar = new LinearLayout(activity);
        toneBar.setOrientation(LinearLayout.HORIZONTAL);
        String[] toneLabels = {"素白", "松夜", "星蓝", "墨玉"};
        int[] toneValues = {
                SelenisTheme.TONE_MOON_IVORY,
                SelenisTheme.TONE_PINE_NIGHT,
                SelenisTheme.TONE_INDIGO_MIST,
                SelenisTheme.TONE_OBSIDIAN
        };
        for (int i = 0; i < toneLabels.length; i++) {
            int val = toneValues[i];
            boolean selected = (val == currentTone);

            LinearLayout seg = new LinearLayout(activity);
            seg.setOrientation(LinearLayout.HORIZONTAL);
            seg.setGravity(Gravity.CENTER);
            seg.setBackground(selected
                    ? theme.segmentedSelectedBackground(activity, 12)
                    : theme.selectableRowBackground(activity, 12, false));
            seg.setOnClickListener(v -> {
                if (val != currentTone) {
                    int sy = scroll.getScrollY();
                    dialog.dismiss();
                    host.onToneChanged(val, sy);
                }
            });

            View swatch = new View(activity);
            int swatchStroke = selected
                    ? (theme.dark ? 0x5510241F : 0x88F8F3E5)
                    : SelenisTheme.toneSwatchRim(val);
            swatch.setBackground(theme.circleBackground(
                    SelenisTheme.toneSwatchColor(val), swatchStroke, Math.max(1, SelenisTheme.dp(activity, 1))));
            int swPx = SelenisTheme.dp(activity, 9.5f);
            LinearLayout.LayoutParams swLp = new LinearLayout.LayoutParams(swPx, swPx);
            swLp.setMarginEnd(SelenisTheme.dp(activity, 5));
            seg.addView(swatch, swLp);

            TextView segText = new TextView(activity);
            segText.setText(toneLabels[i]);
            segText.setTextSize(12.8f);
            segText.setSingleLine(true);
            segText.setTypeface(Typeface.create(selected ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
            segText.setTextColor(selected ? theme.ctaText : theme.textSecondary);
            seg.addView(segText);

            LinearLayout.LayoutParams segLp = new LinearLayout.LayoutParams(0, SelenisTheme.dp(activity, 38), 1f);
            if (i > 0) segLp.setMarginStart(SelenisTheme.dp(activity, 4));
            toneBar.addView(seg, segLp);
        }
        visualGroup.addView(toneBar, new LinearLayout.LayoutParams(-1, -2));

        addInsetDivider(activity, theme, visualGroup, 10);

        LinearLayout effLabelRow = new LinearLayout(activity);
        effLabelRow.setOrientation(LinearLayout.HORIZONTAL);
        effLabelRow.setGravity(Gravity.CENTER_VERTICAL);
        effLabelRow.setPadding(SelenisTheme.dp(activity, 4), SelenisTheme.dp(activity, 2),
                SelenisTheme.dp(activity, 4), SelenisTheme.dp(activity, 7));

        ImageView sparkIc = new ImageView(activity);
        sparkIc.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_sparkle, theme.pineAccent, 15));
        effLabelRow.addView(sparkIc, new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 15), SelenisTheme.dp(activity, 15)));

        TextView effHeading = new TextView(activity);
        effHeading.setText("背景粒子与视觉特效");
        effHeading.setTextColor(theme.textPrimary);
        effHeading.setTextSize(13.2f);
        effHeading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams ehLp = new LinearLayout.LayoutParams(0, -2, 1f);
        ehLp.setMarginStart(SelenisTheme.dp(activity, 7));
        effLabelRow.addView(effHeading, ehLp);
        visualGroup.addView(effLabelRow, new LinearLayout.LayoutParams(-1, -2));

        int currentEffect = SelenisTheme.sanitizeEffectMode(
                prefs.getInt(LauncherActivity.KEY_EFFECT_MODE, SelenisTheme.EFFECT_FULL));
        LinearLayout effectBar = new LinearLayout(activity);
        effectBar.setOrientation(LinearLayout.HORIZONTAL);
        String[] effLabels = {"完整特效", "淡化省电", "极简关闭"};
        int[] effValues = {SelenisTheme.EFFECT_FULL, SelenisTheme.EFFECT_REDUCED, SelenisTheme.EFFECT_MINIMAL};
        for (int i = 0; i < effLabels.length; i++) {
            int val = effValues[i];
            boolean selected = (val == currentEffect);
            LinearLayout seg = buildSimpleSegment(activity, theme, effLabels[i], selected, 12.5f);
            seg.setOnClickListener(v -> {
                if (val != currentEffect) {
                    int sy = scroll.getScrollY();
                    dialog.dismiss();
                    host.onEffectModeChanged(val, sy);
                }
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, SelenisTheme.dp(activity, 36), 1f);
            if (i > 0) lp.setMarginStart(SelenisTheme.dp(activity, 5));
            effectBar.addView(seg, lp);
        }
        visualGroup.addView(effectBar, new LinearLayout.LayoutParams(-1, -2));

        TextView effCaption = new TextView(activity);
        if (currentEffect == SelenisTheme.EFFECT_REDUCED) {
            effCaption.setText("淡化模式：减量低帧柔光粒子，关闭背景模糊与窗口实时模糊，显著降低低端机渲染压力。");
        } else if (currentEffect == SelenisTheme.EFFECT_MINIMAL) {
            effCaption.setText("极简模式：彻底关闭背景粒子、模糊与过渡动画，零空闲 GPU 开销。");
        } else {
            effCaption.setText("完整模式：启用月光粒子背景、封面氛围柔光与毛玻璃弹窗模糊。");
        }
        effCaption.setTextColor(theme.textSecondary);
        effCaption.setTextSize(11.3f);
        effCaption.setLineSpacing(0f, 1.26f);
        LinearLayout.LayoutParams ecLp = new LinearLayout.LayoutParams(-1, -2);
        ecLp.topMargin = SelenisTheme.dp(activity, 7);
        ecLp.setMarginStart(SelenisTheme.dp(activity, 4));
        ecLp.setMarginEnd(SelenisTheme.dp(activity, 4));
        visualGroup.addView(effCaption, ecLp);

        body.addView(visualGroup, new LinearLayout.LayoutParams(-1, -2));

        // Section 3: Runtime & Controls
        addSectionTitle(activity, theme, body, "引擎与操控", 18);
        LinearLayout optGroup = new LinearLayout(activity);
        optGroup.setOrientation(LinearLayout.VERTICAL);
        optGroup.setBackground(theme.recessedBackground(activity, 18));
        int gPad = SelenisTheme.dp(activity, 14);
        optGroup.setPadding(gPad, SelenisTheme.dp(activity, 4), gPad, SelenisTheme.dp(activity, 10));

        ImageView sericaIcon = new ImageView(activity);
        sericaIcon.setImageResource(R.drawable.serica_badge);
        sericaIcon.setScaleType(ImageView.ScaleType.FIT_CENTER);
        addSwitchRow(
                activity, theme, prefs, optGroup,
                sericaIcon, SelenisTheme.dp(activity, 30), theme.sericaSoftBg, theme.sericaRim,
                "使用外部 Serica",
                sericaBundled ? "已内置" : "未内置",
                theme.sericaAccent, theme.sericaSoftBg, theme.sericaRim,
                sericaBundled ? "启用轻绡 E-mote 动态立绘，关闭时自动回退" : "当前包未内置 libserica.so",
                LauncherActivity.KEY_EXTERNAL_SERICA, true, theme.sericaAccent);

        addSwitchDivider(activity, theme, optGroup);

        ImageView debugIcon = new ImageView(activity);
        debugIcon.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_terminal, theme.pineAccent, 18));
        debugIcon.setScaleType(ImageView.ScaleType.CENTER);
        addSwitchRow(
                activity, theme, prefs, optGroup,
                debugIcon, SelenisTheme.dp(activity, 18), theme.pineSoftBg, theme.strokeStrong,
                "游戏内调试信息",
                null, 0, 0, 0,
                "左上角悬浮显示 FPS、帧耗时与 GLES 状态",
                LauncherActivity.KEY_DEBUG, false, theme.pineAccent);

        addInsetDivider(activity, theme, optGroup, 4);

        TextView backLabel = new TextView(activity);
        backLabel.setText("游戏内返回键行为");
        backLabel.setTextColor(theme.textSecondary);
        backLabel.setTextSize(12);
        backLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams blLp = new LinearLayout.LayoutParams(-1, -2);
        blLp.topMargin = SelenisTheme.dp(activity, 4);
        blLp.bottomMargin = SelenisTheme.dp(activity, 7);
        optGroup.addView(backLabel, blLp);

        int currentBackAction = LauncherActivity.resolveStoredBackAction(prefs);
        LinearLayout backBar = new LinearLayout(activity);
        backBar.setOrientation(LinearLayout.HORIZONTAL);
        String[] backLabels = {"游戏内返回", "退出确认", "直接退出"};
        int[] backValues = {
                SelenisPlayerActivity.BACK_ACTION_GAME_KEY,
                SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM,
                SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT
        };
        LinearLayout[] backSegs = new LinearLayout[backLabels.length];
        TextView[] backTexts = new TextView[backLabels.length];
        TextView backCaption = new TextView(activity);
        backCaption.setTextColor(theme.textSecondary);
        backCaption.setTextSize(11.3f);
        backCaption.setLineSpacing(0f, 1.25f);
        Runnable updateBackCaption = () -> {
            int mode = LauncherActivity.resolveStoredBackAction(prefs);
            if (mode == SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM) {
                backCaption.setText("侧滑或按返回键时弹出退出确认框，防止误触退出丢进度。");
            } else if (mode == SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT) {
                backCaption.setText("按返回键立即结束当前会话并返回启动台。");
            } else {
                backCaption.setText("按手机逻辑映射为游戏返回键（关闭设置/存读档或隐藏文本框），通过游戏内退出返回启动台。");
            }
        };
        for (int i = 0; i < backLabels.length; i++) {
            final int idx = i;
            final int val = backValues[i];
            boolean selected = (val == currentBackAction);
            LinearLayout seg = buildSimpleSegment(activity, theme, backLabels[i], selected, 12.5f);
            backSegs[i] = seg;
            backTexts[i] = (TextView) seg.getChildAt(0);
            seg.setOnClickListener(v -> {
                prefs.edit()
                        .putInt(LauncherActivity.KEY_BACK_ACTION, val)
                        .putBoolean(LauncherActivity.KEY_BACK_CONFIRM,
                                val != SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT)
                        .apply();
                for (int j = 0; j < backSegs.length; j++) {
                    boolean active = (j == idx);
                    backSegs[j].setBackground(active
                            ? theme.segmentedSelectedBackground(activity, 11)
                            : theme.selectableRowBackground(activity, 11, false));
                    backTexts[j].setTextColor(active ? theme.ctaText : theme.textSecondary);
                    backTexts[j].setTypeface(Typeface.create(
                            active ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
                }
                updateBackCaption.run();
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, SelenisTheme.dp(activity, 36), 1f);
            if (i > 0) lp.setMarginStart(SelenisTheme.dp(activity, 5));
            backBar.addView(seg, lp);
        }
        optGroup.addView(backBar, new LinearLayout.LayoutParams(-1, -2));
        updateBackCaption.run();
        LinearLayout.LayoutParams bcLp = new LinearLayout.LayoutParams(-1, -2);
        bcLp.topMargin = SelenisTheme.dp(activity, 6);
        bcLp.bottomMargin = SelenisTheme.dp(activity, 4);
        optGroup.addView(backCaption, bcLp);

        addInsetDivider(activity, theme, optGroup, 4);

        TextView pcTouchLabel = new TextView(activity);
        pcTouchLabel.setText("PC 游戏触屏兼容");
        pcTouchLabel.setTextColor(theme.textSecondary);
        pcTouchLabel.setTextSize(12);
        pcTouchLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams ptLp = new LinearLayout.LayoutParams(-1, -2);
        ptLp.topMargin = SelenisTheme.dp(activity, 4);
        ptLp.bottomMargin = SelenisTheme.dp(activity, 7);
        optGroup.addView(pcTouchLabel, ptLp);

        String currentPcTouch = SelenisPlayerActivity.sanitizePcTouchCompat(
                prefs.getString(LauncherActivity.KEY_PC_TOUCH_COMPAT, SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO));
        LinearLayout pcTouchBar = new LinearLayout(activity);
        pcTouchBar.setOrientation(LinearLayout.HORIZONTAL);
        String[] pcTouchLabels = {"自动（推荐）", "始终开启", "关闭"};
        String[] pcTouchValues = {
                SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO,
                SelenisPlayerActivity.PC_TOUCH_COMPAT_ON,
                SelenisPlayerActivity.PC_TOUCH_COMPAT_OFF
        };
        LinearLayout[] pcTouchSegs = new LinearLayout[pcTouchLabels.length];
        TextView[] pcTouchTexts = new TextView[pcTouchLabels.length];
        TextView pcTouchCaption = new TextView(activity);
        pcTouchCaption.setTextColor(theme.textSecondary);
        pcTouchCaption.setTextSize(11.3f);
        pcTouchCaption.setLineSpacing(0f, 1.25f);
        Runnable updatePcTouchCaption = () -> {
            String mode = SelenisPlayerActivity.sanitizePcTouchCompat(
                    prefs.getString(LauncherActivity.KEY_PC_TOUCH_COMPAT, SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO));
            if (SelenisPlayerActivity.PC_TOUCH_COMPAT_ON.equals(mode)) {
                pcTouchCaption.setText("对所有游戏启用零时长等待光标延后清除，修复 Skip / Voice 按钮卡死。");
            } else if (SelenisPlayerActivity.PC_TOUCH_COMPAT_OFF.equals(mode)) {
                pcTouchCaption.setText("严格保持 Android Rev3294 原始触屏聚焦与清除时序。");
            } else {
                pcTouchCaption.setText("PC 表模式游戏自动启用触屏聚焦兼容（避免 Skip / Voice 卡死），原生安卓游戏保持官核时序。");
            }
        };
        for (int i = 0; i < pcTouchLabels.length; i++) {
            final int idx = i;
            final String val = pcTouchValues[i];
            boolean selected = val.equals(currentPcTouch);
            LinearLayout seg = buildSimpleSegment(activity, theme, pcTouchLabels[i], selected, 12.5f);
            pcTouchSegs[i] = seg;
            pcTouchTexts[i] = (TextView) seg.getChildAt(0);
            seg.setOnClickListener(v -> {
                prefs.edit().putString(LauncherActivity.KEY_PC_TOUCH_COMPAT, val).apply();
                for (int j = 0; j < pcTouchSegs.length; j++) {
                    boolean active = (j == idx);
                    pcTouchSegs[j].setBackground(active
                            ? theme.segmentedSelectedBackground(activity, 11)
                            : theme.selectableRowBackground(activity, 11, false));
                    pcTouchTexts[j].setTextColor(active ? theme.ctaText : theme.textSecondary);
                    pcTouchTexts[j].setTypeface(Typeface.create(
                            active ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
                }
                updatePcTouchCaption.run();
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, SelenisTheme.dp(activity, 36), 1f);
            if (i > 0) lp.setMarginStart(SelenisTheme.dp(activity, 5));
            pcTouchBar.addView(seg, lp);
        }
        optGroup.addView(pcTouchBar, new LinearLayout.LayoutParams(-1, -2));
        updatePcTouchCaption.run();
        LinearLayout.LayoutParams ptcLp = new LinearLayout.LayoutParams(-1, -2);
        ptcLp.topMargin = SelenisTheme.dp(activity, 6);
        ptcLp.bottomMargin = SelenisTheme.dp(activity, 4);
        optGroup.addView(pcTouchCaption, ptcLp);

        addInsetDivider(activity, theme, optGroup, 4);

        TextView orientLabel = new TextView(activity);
        orientLabel.setText("游戏横屏方向");
        orientLabel.setTextColor(theme.textSecondary);
        orientLabel.setTextSize(12);
        orientLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams olLp = new LinearLayout.LayoutParams(-1, -2);
        olLp.topMargin = SelenisTheme.dp(activity, 4);
        olLp.bottomMargin = SelenisTheme.dp(activity, 7);
        optGroup.addView(orientLabel, olLp);

        int currentOrientation = prefs.getInt(
                LauncherActivity.KEY_ORIENTATION, ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
        LinearLayout orientBar = new LinearLayout(activity);
        orientBar.setOrientation(LinearLayout.HORIZONTAL);
        String[] orientLabels = {"自动横屏", "正向横屏", "反向横屏"};
        int[] orientValues = {
                ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE,
                ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE,
                ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE
        };
        LinearLayout[] orientSegs = new LinearLayout[orientLabels.length];
        TextView[] orientTexts = new TextView[orientLabels.length];
        for (int i = 0; i < orientLabels.length; i++) {
            final int idx = i;
            final int val = orientValues[i];
            boolean selected = (val == currentOrientation);
            LinearLayout seg = new LinearLayout(activity);
            seg.setOrientation(LinearLayout.HORIZONTAL);
            seg.setGravity(Gravity.CENTER);
            seg.setBackground(selected
                    ? theme.segmentedSelectedBackground(activity, 11)
                    : theme.selectableRowBackground(activity, 11, false));
            TextView tv = new TextView(activity);
            tv.setText(orientLabels[i]);
            tv.setTextSize(12.5f);
            tv.setSingleLine(true);
            tv.setTypeface(Typeface.create(selected ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
            tv.setTextColor(selected ? theme.ctaText : theme.textSecondary);
            seg.addView(tv);
            orientSegs[i] = seg;
            orientTexts[i] = tv;
            seg.setOnClickListener(v -> {
                prefs.edit().putInt(LauncherActivity.KEY_ORIENTATION, val).apply();
                for (int j = 0; j < orientSegs.length; j++) {
                    boolean active = (j == idx);
                    orientSegs[j].setBackground(active
                            ? theme.segmentedSelectedBackground(activity, 11)
                            : theme.selectableRowBackground(activity, 11, false));
                    orientTexts[j].setTextColor(active ? theme.ctaText : theme.textSecondary);
                    orientTexts[j].setTypeface(Typeface.create(
                            active ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
                }
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, SelenisTheme.dp(activity, 36), 1f);
            if (i > 0) lp.setMarginStart(SelenisTheme.dp(activity, 5));
            orientBar.addView(seg, lp);
        }
        optGroup.addView(orientBar, new LinearLayout.LayoutParams(-1, -2));

        body.addView(optGroup, new LinearLayout.LayoutParams(-1, -2));

        // Section 4: Library, Diagnostics & About group (stacked sub-modals return cleanly to Settings)
        addSectionTitle(activity, theme, body, "游戏库与诊断", 18);
        LinearLayout infoGroup = new LinearLayout(activity);
        infoGroup.setOrientation(LinearLayout.VERTICAL);
        infoGroup.setBackground(theme.recessedBackground(activity, 18));
        int iPad = SelenisTheme.dp(activity, 6);
        infoGroup.setPadding(iPad, iPad, iPad, iPad);

        List<LauncherActivity.RecentEntry> recents = host.getRecentEntries();
        LinearLayout libRow = buildLinkRow(
                activity, theme, R.drawable.ic_library, theme.pineAccent,
                "已授权游戏目录",
                recents.isEmpty() ? "未添加" : (recents.size() + " 部"),
                recents.isEmpty() ? theme.textTertiary : theme.pineAccent);
        TextView libCountBadge = findRowTrailingBadge(libRow);
        libRow.setOnClickListener(v -> host.onOpenLibraryFromSettings(
                () -> {
                    if (libCountBadge != null) {
                        int n = host.getRecentEntries().size();
                        libCountBadge.setText(n == 0 ? "未添加" : (n + " 部"));
                        libCountBadge.setTextColor(n == 0 ? theme.textTertiary : theme.pineAccent);
                    }
                    refreshSaveSection.run();
                },
                dialog::dismiss));
        infoGroup.addView(libRow, new LinearLayout.LayoutParams(-1, -2));

        GameInspection activeInspect = host.getActiveInspection();
        if (host.getActiveTree() != null && activeInspect != null) {
            View libDiv = new View(activity);
            libDiv.setBackgroundColor(theme.divider);
            LinearLayout.LayoutParams ldLp = new LinearLayout.LayoutParams(-1, Math.max(1, SelenisTheme.dp(activity, 1)));
            ldLp.setMarginStart(SelenisTheme.dp(activity, 38));
            ldLp.topMargin = SelenisTheme.dp(activity, 2);
            ldLp.bottomMargin = SelenisTheme.dp(activity, 2);
            infoGroup.addView(libDiv, ldLp);

            int inspectTint;
            if (activeInspect.transportState == GameInspection.TransportState.PERMISSION_LOST) {
                inspectTint = theme.warnAccent;
            } else if (!activeInspect.canLaunch) {
                inspectTint = theme.dangerAccent;
            } else if (activeInspect.isKernelVerified()) {
                inspectTint = theme.readyAccent;
            } else {
                inspectTint = theme.sericaAccent;
            }
            LinearLayout inspectRow = buildLinkRow(
                    activity, theme,
                    activeInspect.canLaunch ? R.drawable.ic_terminal : R.drawable.ic_shield_alert,
                    inspectTint,
                    "内核校验报告",
                    GameInspectionDialog.concisePillLabel(activeInspect),
                    inspectTint);
            // Stack inspection report above Settings so closing returns to Settings.
            inspectRow.setOnClickListener(v -> host.onOpenInspectionReport());
            infoGroup.addView(inspectRow, new LinearLayout.LayoutParams(-1, -2));
        }

        View infoDiv = new View(activity);
        infoDiv.setBackgroundColor(theme.divider);
        LinearLayout.LayoutParams idLp = new LinearLayout.LayoutParams(-1, Math.max(1, SelenisTheme.dp(activity, 1)));
        idLp.setMarginStart(SelenisTheme.dp(activity, 38));
        idLp.topMargin = SelenisTheme.dp(activity, 2);
        idLp.bottomMargin = SelenisTheme.dp(activity, 2);
        infoGroup.addView(infoDiv, idLp);

        LinearLayout aboutRow = buildLinkRow(
                activity, theme, R.drawable.ic_info, theme.pineAccent,
                "关于 Selenis 与开源组件许可", "0.1.1", theme.textTertiary);
        aboutRow.setOnClickListener(v -> NoticesDialog.show(activity, theme, sericaBundled, host::onTrackDialog));
        infoGroup.addView(aboutRow, new LinearLayout.LayoutParams(-1, -2));

        body.addView(infoGroup, new LinearLayout.LayoutParams(-1, -2));

        card.addView(scroll, new LinearLayout.LayoutParams(-1, -2));

        SelenisTheme.applyDialogSheetContent(activity, dialog, card, 476);
        host.onTrackDialog(dialog);
        dialog.show();
        if (initialScrollY > 0) {
            scroll.post(() -> scroll.scrollTo(0, initialScrollY));
        }
        if (animateEntrance) {
            SelenisTheme.animateDialogEntrance(activity, card, theme.effectMode);
        }
        return dialog;
    }

    private static TextView findRowTrailingBadge(LinearLayout row) {
        // buildLinkRow adds: icon (0), title (1), optional trailing badge (2), chevron (3)
        if (row.getChildCount() >= 4 && row.getChildAt(2) instanceof TextView) {
            return (TextView) row.getChildAt(2);
        }
        return null;
    }

    private static LinearLayout buildSimpleSegment(Activity activity, SelenisTheme theme,
                                                   String label, boolean selected, float textSizeSp) {
        LinearLayout seg = new LinearLayout(activity);
        seg.setOrientation(LinearLayout.HORIZONTAL);
        seg.setGravity(Gravity.CENTER);
        seg.setBackground(selected
                ? theme.segmentedSelectedBackground(activity, 11)
                : theme.selectableRowBackground(activity, 11, false));
        TextView tv = new TextView(activity);
        tv.setText(label);
        tv.setTextSize(textSizeSp);
        tv.setSingleLine(true);
        tv.setTypeface(Typeface.create(selected ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
        tv.setTextColor(selected ? theme.ctaText : theme.textSecondary);
        seg.addView(tv);
        return seg;
    }

    private static void addInsetDivider(Activity activity, SelenisTheme theme, LinearLayout parent, int vMarginDp) {
        View div = new View(activity);
        div.setBackgroundColor(theme.divider);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, Math.max(1, SelenisTheme.dp(activity, 1)));
        lp.topMargin = SelenisTheme.dp(activity, vMarginDp);
        lp.bottomMargin = SelenisTheme.dp(activity, vMarginDp);
        parent.addView(div, lp);
    }

    private static void addSwitchDivider(Activity activity, SelenisTheme theme, LinearLayout parent) {
        View div = new View(activity);
        div.setBackgroundColor(theme.divider);
        LinearLayout.LayoutParams divLp = new LinearLayout.LayoutParams(-1, Math.max(1, SelenisTheme.dp(activity, 1)));
        divLp.setMarginStart(SelenisTheme.dp(activity, 52));
        parent.addView(div, divLp);
    }

    private static LinearLayout buildLinkRow(Activity activity, SelenisTheme theme,
                                             int iconRes, int iconColor,
                                             String title, String trailingText, int trailingColor) {
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setBackground(theme.selectableRowBackground(activity, 12, false));
        row.setPadding(SelenisTheme.dp(activity, 10), SelenisTheme.dp(activity, 11),
                SelenisTheme.dp(activity, 8), SelenisTheme.dp(activity, 11));
        row.setMinimumHeight(SelenisTheme.dp(activity, 46));

        ImageView ic = new ImageView(activity);
        ic.setImageDrawable(theme.tintedIcon(activity, iconRes, iconColor, 18));
        row.addView(ic, new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 18), SelenisTheme.dp(activity, 18)));

        TextView tv = new TextView(activity);
        tv.setText(title);
        tv.setTextColor(theme.textPrimary);
        tv.setTextSize(13.5f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams tvLp = new LinearLayout.LayoutParams(0, -2, 1f);
        tvLp.setMarginStart(SelenisTheme.dp(activity, 10));
        tvLp.setMarginEnd(SelenisTheme.dp(activity, 8));
        row.addView(tv, tvLp);

        if (trailingText != null && !trailingText.isEmpty()) {
            TextView badge = new TextView(activity);
            badge.setText(trailingText);
            badge.setTextColor(trailingColor);
            badge.setTextSize(11.5f);
            badge.setMaxLines(1);
            badge.setMaxWidth(SelenisTheme.dp(activity, 154));
            badge.setEllipsize(TextUtils.TruncateAt.END);
            LinearLayout.LayoutParams bLp = new LinearLayout.LayoutParams(-2, -2);
            bLp.setMarginEnd(SelenisTheme.dp(activity, 4));
            row.addView(badge, bLp);
        }

        ImageView chev = new ImageView(activity);
        chev.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_chevron_right, theme.textTertiary, 16));
        row.addView(chev, new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 16), SelenisTheme.dp(activity, 16)));
        return row;
    }

    private static void addSectionTitle(Activity activity, SelenisTheme theme, LinearLayout parent,
                                        String text, int topMarginDp) {
        TextView tv = new TextView(activity);
        tv.setText(text);
        tv.setTextColor(theme.textTertiary);
        tv.setTextSize(11.5f);
        tv.setLetterSpacing(0.07f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        lp.topMargin = SelenisTheme.dp(activity, topMarginDp);
        lp.bottomMargin = SelenisTheme.dp(activity, 8);
        parent.addView(tv, lp);
    }

    private static void addSwitchRow(Activity activity, SelenisTheme theme, SharedPreferences prefs,
                                     LinearLayout parent, View iconView, int iconSizePx,
                                     int haloColor, int haloRimColor,
                                     String title, String tagText, int tagTextColor,
                                     int tagBgColor, int tagRimColor,
                                     String subtitle, String prefKey, boolean defaultValue, int trackOnColor) {
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(0, SelenisTheme.dp(activity, 11), 0, SelenisTheme.dp(activity, 11));
        row.setMinimumHeight(SelenisTheme.dp(activity, 60));

        FrameLayout halo = new FrameLayout(activity);
        halo.setBackground(theme.circleBackground(
                haloColor, haloRimColor, Math.max(1, SelenisTheme.dp(activity, 0.85f))));
        halo.addView(iconView, new FrameLayout.LayoutParams(iconSizePx, iconSizePx, Gravity.CENTER));
        int haloSize = SelenisTheme.dp(activity, 40);
        row.addView(halo, new LinearLayout.LayoutParams(haloSize, haloSize));

        LinearLayout col = new LinearLayout(activity);
        col.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams colLp = new LinearLayout.LayoutParams(0, -2, 1f);
        colLp.setMarginStart(SelenisTheme.dp(activity, 12));
        colLp.setMarginEnd(SelenisTheme.dp(activity, 12));

        TitleBadgeRow titleRow = new TitleBadgeRow(activity, SelenisTheme.dp(activity, 6), SelenisTheme.dp(activity, 4));

        TextView tvTitle = new TextView(activity);
        tvTitle.setText(title);
        tvTitle.setTextColor(theme.textPrimary);
        tvTitle.setTextSize(14f);
        tvTitle.setMaxLines(1);
        tvTitle.setEllipsize(TextUtils.TruncateAt.END);
        tvTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        titleRow.addView(tvTitle);

        if (tagText != null) {
            TextView tag = new TextView(activity);
            tag.setText(tagText);
            tag.setSingleLine(true);
            tag.setTextColor(tagTextColor);
            tag.setTextSize(10.5f);
            tag.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            tag.setBackground(theme.chipBackground(activity, tagBgColor, tagRimColor));
            tag.setPadding(SelenisTheme.dp(activity, 6), SelenisTheme.dp(activity, 2),
                    SelenisTheme.dp(activity, 6), SelenisTheme.dp(activity, 2));
            titleRow.addView(tag);
        }
        col.addView(titleRow, new LinearLayout.LayoutParams(-1, -2));

        TextView tvSub = new TextView(activity);
        tvSub.setText(subtitle);
        tvSub.setTextColor(theme.textSecondary);
        tvSub.setTextSize(11.5f);
        tvSub.setLineSpacing(0f, 1.24f);
        LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(-1, -2);
        sLp.topMargin = SelenisTheme.dp(activity, 2);
        col.addView(tvSub, sLp);

        row.addView(col, colLp);

        PineSwitch sw = new PineSwitch(activity, theme, trackOnColor);
        sw.setCheckedImmediate(prefs.getBoolean(prefKey, defaultValue));
        sw.setOnCheckedChangeListener((v, checked) -> prefs.edit().putBoolean(prefKey, checked).apply());
        row.addView(sw, new LinearLayout.LayoutParams(-2, -2));

        row.setOnClickListener(v -> sw.toggle());
        parent.addView(row);
    }

    /**
     * Lays out a title and an optional trailing badge pill on one line when both fit intact,
     * and automatically wraps the badge neatly onto a second line on narrow portrait screens
     * or large system font scales so the badge is never squished or clipped.
     */
    private static final class TitleBadgeRow extends android.view.ViewGroup {
        private final int hGapPx;
        private final int vGapPx;
        private boolean wrapped;

        TitleBadgeRow(android.content.Context context, int hGapPx, int vGapPx) {
            super(context);
            this.hGapPx = hGapPx;
            this.vGapPx = vGapPx;
        }

        @Override
        protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
            int maxW = MeasureSpec.getMode(widthMeasureSpec) == MeasureSpec.UNSPECIFIED
                    ? Integer.MAX_VALUE : Math.max(0, MeasureSpec.getSize(widthMeasureSpec));
            int count = getChildCount();
            if (count == 0) {
                setMeasuredDimension(resolveSize(0, widthMeasureSpec), resolveSize(0, heightMeasureSpec));
                return;
            }
            View title = getChildAt(0);
            int childWSpec = maxW == Integer.MAX_VALUE
                    ? MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED)
                    : MeasureSpec.makeMeasureSpec(maxW, MeasureSpec.AT_MOST);
            int unspec = MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED);

            if (count == 1) {
                wrapped = false;
                title.measure(childWSpec, unspec);
                setMeasuredDimension(
                        resolveSize(title.getMeasuredWidth(), widthMeasureSpec),
                        resolveSize(title.getMeasuredHeight(), heightMeasureSpec));
                return;
            }

            View badge = getChildAt(1);
            // Measure badge intact first so short labels like "已内置" are never squished.
            badge.measure(childWSpec, unspec);
            title.measure(childWSpec, unspec);

            int combinedW = title.getMeasuredWidth() + hGapPx + badge.getMeasuredWidth();
            if (combinedW <= maxW) {
                wrapped = false;
                int h = Math.max(title.getMeasuredHeight(), badge.getMeasuredHeight());
                setMeasuredDimension(
                        resolveSize(combinedW, widthMeasureSpec),
                        resolveSize(h, heightMeasureSpec));
            } else {
                wrapped = true;
                int w = Math.max(title.getMeasuredWidth(), badge.getMeasuredWidth());
                int h = title.getMeasuredHeight() + vGapPx + badge.getMeasuredHeight();
                setMeasuredDimension(
                        resolveSize(w, widthMeasureSpec),
                        resolveSize(h, heightMeasureSpec));
            }
        }

        @Override
        protected void onLayout(boolean changed, int l, int t, int r, int b) {
            int count = getChildCount();
            if (count == 0) return;
            View title = getChildAt(0);
            int tw = title.getMeasuredWidth();
            int th = title.getMeasuredHeight();
            if (count == 1) {
                title.layout(0, 0, tw, th);
                return;
            }
            View badge = getChildAt(1);
            int bw = badge.getMeasuredWidth();
            int bh = badge.getMeasuredHeight();
            if (!wrapped) {
                int rowH = Math.max(th, bh);
                int ty = (rowH - th) / 2;
                int by = (rowH - bh) / 2;
                title.layout(0, ty, tw, ty + th);
                int bx = tw + hGapPx;
                badge.layout(bx, by, bx + bw, by + bh);
            } else {
                title.layout(0, 0, tw, th);
                int by = th + vGapPx;
                badge.layout(0, by, bw, by + bh);
            }
        }
    }
}
