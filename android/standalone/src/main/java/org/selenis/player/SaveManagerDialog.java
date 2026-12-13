// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.app.Activity;
import android.app.Dialog;
import android.graphics.Typeface;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.util.Set;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.Consumer;

/**
 * Frosted-glass manual save management modal for Selenis.
 * Shows side-by-side status of the isolated private store and game-folder official saves,
 * and gates every manual import behind explicit safe-import or overwrite confirmation.
 */
final class SaveManagerDialog {
    interface Actions {
        void onImportFromGameFolder(SaveManager.SaveSummary officialSource, Set<String> approved);
        void onPickImportFolder();
        void onPickExportFolder();
        void onRefreshSaveScan();
    }

    private SaveManagerDialog() {}

    static Dialog show(Activity activity, SelenisTheme theme, String gameName,
                       int saveMode, SaveManager.SaveSummary isolated,
                       SaveManager.SaveSummary gameOfficial,
                       Actions actions, Consumer<Dialog> tracker) {
        SaveManager.SaveSummary iso = isolated != null ? isolated : SaveManager.SaveSummary.empty();
        SaveManager.SaveSummary off = gameOfficial != null ? gameOfficial : SaveManager.SaveSummary.empty();

        Dialog dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        boolean blurActive = SelenisTheme.applyDialogGlassWindow(
                activity, dialog.getWindow(), theme.dark ? 0.68f : 0.44f, 24, theme.allowWindowBlur());

        LinearLayout card = new LinearLayout(activity);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(theme.cardBackground(activity, 26, blurActive));
        int screenH = activity.getResources().getDisplayMetrics().heightPixels;
        boolean compactHeight = screenH < SelenisTheme.dp(activity, 460);
        int pad = SelenisTheme.dp(activity, compactHeight ? 16 : 22);
        card.setPadding(pad, pad, pad, SelenisTheme.dp(activity, compactHeight ? 16 : 20));

        // Header
        LinearLayout header = new LinearLayout(activity);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout titleCol = new LinearLayout(activity);
        titleCol.setOrientation(LinearLayout.VERTICAL);

        TextView heading = new TextView(activity);
        heading.setText("手动存档管理");
        heading.setTextColor(theme.textPrimary);
        heading.setTextSize(18.5f);
        heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        titleCol.addView(heading);

        String subLine = (gameName != null && !gameName.isEmpty() ? (gameName + "  ·  ") : "")
                + (saveMode == SaveManager.MODE_OFFICIAL ? "当前为官核模式" : "当前为隔离模式");
        TextView sub = new TextView(activity);
        sub.setText(subLine);
        sub.setTextColor(theme.textTertiary);
        sub.setTextSize(12);
        sub.setMaxLines(1);
        sub.setEllipsize(TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(-1, -2);
        sLp.topMargin = SelenisTheme.dp(activity, 2);
        titleCol.addView(sub, sLp);
        header.addView(titleCol, new LinearLayout.LayoutParams(0, -2, 1f));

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
                ? Math.max(SelenisTheme.dp(activity, 110),
                        Math.min(Math.round(screenH * 0.58f), screenH - SelenisTheme.dp(activity, 152)))
                : Math.max(SelenisTheme.dp(activity, 160),
                        Math.min(Math.round(screenH * 0.66f), screenH - SelenisTheme.dp(activity, 150)));
        SelenisTheme.MaxHeightScrollView scroll = new SelenisTheme.MaxHeightScrollView(activity, maxBodyH);
        scroll.setVerticalScrollBarEnabled(false);
        LinearLayout body = new LinearLayout(activity);
        body.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(body);

        // 1. Status banner
        addStatusBanner(activity, theme, body, saveMode, iso, off);

        // 2. Dual store comparison cards
        addSectionTitle(activity, theme, body, "当前作品存档概览", 16);
        LinearLayout pairRow = new LinearLayout(activity);
        pairRow.setOrientation(LinearLayout.HORIZONTAL);
        pairRow.setBaselineAligned(false);

        LinearLayout isoCell = makeStoreCard(activity, theme,
                "隔离私有存档库",
                iso.hasSlotSaves() ? (iso.slotCount + " 个槽位") : "尚无槽位",
                buildDetailLine(iso),
                iso.hasSlotSaves() ? theme.readyAccent : theme.textSecondary);
        LinearLayout offCell = makeStoreCard(activity, theme,
                off.fromSubfolder() ? "子目录 " + off.sourceSubfolder + "/" : "游戏目录官核存档",
                off.hasSlotSaves() ? (off.slotCount + " 个槽位") : (off.hasAnySaves() ? "仅系统配置" : "未检测到"),
                buildDetailLine(off),
                off.hasAnySaves() ? theme.sericaAccent : theme.textTertiary);

        LinearLayout.LayoutParams leftLp = new LinearLayout.LayoutParams(0, -1, 1f);
        leftLp.setMarginEnd(SelenisTheme.dp(activity, 8));
        pairRow.addView(isoCell, leftLp);
        pairRow.addView(offCell, new LinearLayout.LayoutParams(0, -1, 1f));
        body.addView(pairRow, new LinearLayout.LayoutParams(-1, -2));

        // 3. Manual actions group
        addSectionTitle(activity, theme, body, "手动导入与导出（隔离库）", 16);
        LinearLayout actionGroup = new LinearLayout(activity);
        actionGroup.setOrientation(LinearLayout.VERTICAL);
        actionGroup.setBackground(theme.recessedBackground(activity, 18));
        int gPad = SelenisTheme.dp(activity, 6);
        actionGroup.setPadding(gPad, gPad, gPad, gPad);

        boolean canImportFromGame = off.hasAnySaves() && !iso.hasPendingJournal && !iso.manifestCorrupt;
        String gameImportSub;
        int gameImportAccent;
        if (iso.hasPendingJournal) {
            gameImportSub = "隔离库存在未完成的存盘事务，请先启动一次游戏自动恢复";
            gameImportAccent = theme.warnAccent;
        } else if (!off.hasAnySaves()) {
            gameImportSub = "当前游戏目录未检出 BOWS/BOWG/BOWX 官核存档";
            gameImportAccent = theme.textTertiary;
        } else if (off.conflictsWith(iso).isEmpty()) {
            gameImportSub = "无同名存档 · 可导入 " + off.totalFiles() + " 个文件";
            gameImportAccent = theme.readyAccent;
        } else {
            gameImportSub = "隔离库有同名文件 · 需确认后覆盖导入";
            gameImportAccent = theme.warnAccent;
        }
        LinearLayout importGameRow = buildActionRow(
                activity, theme, R.drawable.ic_import, gameImportAccent,
                "从当前游戏目录导入官核存档",
                gameImportSub,
                canImportFromGame);
        if (canImportFromGame) {
            importGameRow.setOnClickListener(v -> showImportConfirmation(
                    activity, theme, "当前游戏目录", off, iso,
                    () -> {
                        dialog.dismiss();
                        if (actions != null) {
                            actions.onImportFromGameFolder(off, off.conflictsWith(iso));
                        }
                    }, tracker));
        }
        actionGroup.addView(importGameRow, new LinearLayout.LayoutParams(-1, -2));

        addRowDivider(activity, theme, actionGroup);

        boolean canPickImport = !iso.hasPendingJournal && !iso.manifestCorrupt;
        LinearLayout importPickRow = buildActionRow(
                activity, theme, R.drawable.ic_folder, canPickImport ? theme.pineAccent : theme.textTertiary,
                "从其他文件夹手动导入存档",
                canPickImport ? "选择官核存档或备份目录（只读扫描并确认后写入隔离库）" : "请先恢复隔离库后再导入",
                canPickImport);
        if (canPickImport) {
            importPickRow.setOnClickListener(v -> {
                dialog.dismiss();
                if (actions != null) actions.onPickImportFolder();
            });
        }
        actionGroup.addView(importPickRow, new LinearLayout.LayoutParams(-1, -2));

        addRowDivider(activity, theme, actionGroup);

        boolean canExport = iso.hasAnySaves() && !iso.hasPendingJournal && !iso.manifestCorrupt;
        LinearLayout exportRow = buildActionRow(
                activity, theme, R.drawable.ic_export, canExport ? theme.sericaAccent : theme.textTertiary,
                "手动导出隔离存档到文件夹",
                canExport
                        ? ("导出 " + iso.totalFiles() + " 个文件（" + SaveManager.formatBytes(iso.totalBytes) + "）。目标目录非空时自动新建备份文件夹")
                        : (iso.hasAnySaves() ? "请先恢复隔离库再导出" : "当前隔离存档库尚无可导出的存档文件"),
                canExport);
        if (canExport) {
            exportRow.setOnClickListener(v -> {
                dialog.dismiss();
                if (actions != null) actions.onPickExportFolder();
            });
        }
        actionGroup.addView(exportRow, new LinearLayout.LayoutParams(-1, -2));

        body.addView(actionGroup, new LinearLayout.LayoutParams(-1, -2));

        TextView footNote = new TextView(activity);
        footNote.setText("导入与导出均为单向复制操作，绝不删除源目录存档；切换隔离/官核模式亦各自保留数据。");
        footNote.setTextColor(theme.textTertiary);
        footNote.setTextSize(11.5f);
        footNote.setLineSpacing(0f, 1.32f);
        LinearLayout.LayoutParams fnLp = new LinearLayout.LayoutParams(-1, -2);
        fnLp.topMargin = SelenisTheme.dp(activity, 12);
        body.addView(footNote, fnLp);

        LinearLayout.LayoutParams scrollLp = new LinearLayout.LayoutParams(-1, -2);
        scrollLp.topMargin = SelenisTheme.dp(activity, 14);
        card.addView(scroll, scrollLp);

        // Footer
        LinearLayout footer = new LinearLayout(activity);
        footer.setOrientation(LinearLayout.HORIZONTAL);
        footer.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams footLp = new LinearLayout.LayoutParams(-1, -2);
        footLp.topMargin = SelenisTheme.dp(activity, 16);

        LinearLayout refreshBtn = buildPillButton(activity, theme, R.drawable.ic_refresh, "重新扫描", false);
        refreshBtn.setOnClickListener(v -> {
            dialog.dismiss();
            if (actions != null) actions.onRefreshSaveScan();
        });
        LinearLayout.LayoutParams rfLp = new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 42));
        rfLp.setMarginEnd(SelenisTheme.dp(activity, 10));
        footer.addView(refreshBtn, rfLp);

        LinearLayout doneBtn = buildPillButton(activity, theme, 0, "完成", true);
        doneBtn.setOnClickListener(v -> dialog.dismiss());
        footer.addView(doneBtn, new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 42)));
        card.addView(footer, footLp);

        SelenisTheme.applyDialogSheetContent(activity, dialog, card, 488);
        if (tracker != null) tracker.accept(dialog);
        dialog.show();
        SelenisTheme.animateDialogEntrance(activity, card, theme.effectMode);
        return dialog;
    }

    /**
     * Show explicit Safe-Import vs Overwrite-Import confirmation modal before mutating the isolated store.
     */
    static Dialog showImportConfirmation(Activity activity, SelenisTheme theme,
                                         String sourceLabel,
                                         SaveManager.SaveSummary source,
                                         SaveManager.SaveSummary isolated,
                                         Runnable onConfirm,
                                         Consumer<Dialog> tracker) {
        Set<String> conflicts = source.conflictsWith(isolated);
        boolean overwrite = !conflicts.isEmpty();
        String title = overwrite ? "确认覆盖同名存档？" : "导入官核存档";
        StringBuilder msg = new StringBuilder();
        msg.append("来源：").append(sourceLabel);
        if (source.fromSubfolder()) {
            msg.append(" / ").append(source.sourceSubfolder);
        }
        msg.append("\n检测到 ").append(source.slotCount).append(" 个剧情槽位");
        int aux = source.systemCount + source.plutoCount;
        if (aux > 0) msg.append("、").append(aux).append(" 个系统/配置文件");
        if (source.thumbnailCount > 0) msg.append("、").append(source.thumbnailCount).append(" 张缩略图");
        msg.append("（共 ").append(source.totalFiles()).append(" 个文件，")
           .append(source.hasUnknownSizes() ? "部分文件大小未知" : SaveManager.formatBytes(source.totalBytes))
           .append("）。\n\n");
        if (overwrite) {
            msg.append("将替换隔离库中的 ").append(conflicts.size()).append(" 个同名文件，可能影响剧情、已读记录或设置。\n");
            int listed = 0;
            for (String name : conflicts) {
                if (listed++ == 4) { msg.append("…\n"); break; }
                msg.append(name).append('\n');
            }
            msg.append("建议先导出备份。源目录文件保持不变。");
        } else {
            msg.append("隔离库中没有同名文件。导入不会修改源目录。");
        }
        String confirmText = overwrite ? "确认覆盖导入" : "导入";
        int accent = overwrite ? theme.warnAccent : theme.readyAccent;
        int softBg = overwrite ? theme.warnSoftBg : theme.readySoftBg;
        int rim = overwrite ? theme.warnRim : theme.readyRim;
        int iconRes = overwrite ? R.drawable.ic_shield_alert : R.drawable.ic_import;

        return showGlassConfirmDialog(
                activity, theme, iconRes, accent, softBg, rim,
                title, msg.toString(), confirmText, "取消", onConfirm, null, tracker);
    }

    static Dialog showGlassConfirmDialog(Activity activity, SelenisTheme theme,
                                         int iconRes, int accent, int softBg, int rim,
                                         String titleText, String bodyText,
                                         String okLabel, String cancelLabel,
                                         Runnable onOk, Runnable onCancel,
                                         Consumer<Dialog> tracker) {
        Dialog dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        boolean blurActive = SelenisTheme.applyDialogGlassWindow(
                activity, dialog.getWindow(), theme.dark ? 0.66f : 0.42f, 22, theme.allowWindowBlur());

        LinearLayout card = new LinearLayout(activity);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(theme.cardBackground(activity, 24, blurActive));
        int screenH = activity.getResources().getDisplayMetrics().heightPixels;
        boolean compactHeight = screenH < SelenisTheme.dp(activity, 460);
        int pad = SelenisTheme.dp(activity, compactHeight ? 16 : 22);
        card.setPadding(pad, pad, pad, SelenisTheme.dp(activity, compactHeight ? 16 : 20));

        LinearLayout head = new LinearLayout(activity);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);

        if (iconRes != 0) {
            FrameLayout badge = new FrameLayout(activity);
            badge.setBackground(theme.circleBackground(softBg, rim, Math.max(1, SelenisTheme.dp(activity, 0.85f))));
            ImageView ic = new ImageView(activity);
            ic.setImageDrawable(theme.tintedIcon(activity, iconRes, accent, 18));
            badge.addView(ic, new FrameLayout.LayoutParams(
                    SelenisTheme.dp(activity, 18), SelenisTheme.dp(activity, 18), Gravity.CENTER));
            int bSize = SelenisTheme.dp(activity, 36);
            LinearLayout.LayoutParams bLp = new LinearLayout.LayoutParams(bSize, bSize);
            bLp.setMarginEnd(SelenisTheme.dp(activity, 12));
            head.addView(badge, bLp);
        }

        TextView heading = new TextView(activity);
        heading.setText(titleText);
        heading.setTextColor(theme.textPrimary);
        heading.setTextSize(17.5f);
        heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        head.addView(heading, new LinearLayout.LayoutParams(0, -2, 1f));
        card.addView(head);

        TextView body = new TextView(activity);
        body.setText(bodyText);
        body.setTextColor(theme.textSecondary);
        body.setTextSize(13.5f);
        body.setLineSpacing(0f, 1.36f);
        LinearLayout.LayoutParams bodyLp = new LinearLayout.LayoutParams(-1, -2);
        bodyLp.topMargin = SelenisTheme.dp(activity, 12);
        // Leave the actions reachable on short landscape displays even for
        // a long folder label and several conflicting filenames.
        int available = Math.max(SelenisTheme.dp(activity, 60), screenH - SelenisTheme.dp(activity, 202));
        SelenisTheme.MaxHeightScrollView details = new SelenisTheme.MaxHeightScrollView(activity, available);
        details.addView(body, new FrameLayout.LayoutParams(-1, -2));
        card.addView(details, bodyLp);

        LinearLayout btnRow = new LinearLayout(activity);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        btnRow.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams brLp = new LinearLayout.LayoutParams(-1, -2);
        brLp.topMargin = SelenisTheme.dp(activity, 20);

        AtomicBoolean settled = new AtomicBoolean(false);
        if (cancelLabel != null && !cancelLabel.isEmpty()) {
            LinearLayout cancelBtn = buildPillButton(activity, theme, 0, cancelLabel, false);
            cancelBtn.setOnClickListener(v -> {
                dialog.dismiss();
                if (settled.compareAndSet(false, true) && onCancel != null) onCancel.run();
            });
            LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 42));
            cLp.setMarginEnd(SelenisTheme.dp(activity, 10));
            btnRow.addView(cancelBtn, cLp);
        }

        LinearLayout okBtn = buildPillButton(activity, theme, 0, okLabel, true);
        okBtn.setOnClickListener(v -> {
            dialog.dismiss();
            if (settled.compareAndSet(false, true) && onOk != null) onOk.run();
        });
        btnRow.addView(okBtn, new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 42)));
        card.addView(btnRow, brLp);

        if (onCancel != null) {
            dialog.setOnCancelListener(d -> {
                if (settled.compareAndSet(false, true)) onCancel.run();
            });
        }

        SelenisTheme.applyDialogSheetContent(activity, dialog, card, 444);
        if (tracker != null) tracker.accept(dialog);
        dialog.show();
        SelenisTheme.animateDialogEntrance(activity, card, theme.effectMode);
        return dialog;
    }

    private static void addStatusBanner(Activity activity, SelenisTheme theme, LinearLayout parent,
                                        int saveMode, SaveManager.SaveSummary iso, SaveManager.SaveSummary off) {
        int accent, fill, rim, iconRes;
        String headline, detail;
        if (iso.hasPendingJournal) {
            accent = theme.warnAccent;
            fill = theme.warnSoftBg;
            rim = theme.warnRim;
            iconRes = R.drawable.ic_shield_alert;
            headline = "检测到待恢复的隔离存档事务";
            detail = "上次游戏存盘可能意外中断。请先启动一次游戏由内核自动恢复，再执行手动导入。";
        } else if (saveMode == SaveManager.MODE_OFFICIAL) {
            accent = theme.sericaAccent;
            fill = theme.sericaSoftBg;
            rim = theme.sericaRim;
            iconRes = R.drawable.ic_save;
            headline = "当前使用官核共享存档模式";
            detail = off.fromSubfolder()
                    ? "共享模式读写游戏根目录。检测到的存档位于 " + off.sourceSubfolder
                            + "/，可手动导入后切换到隔离模式使用。不同目录的存档不会自动合并。"
                    : "共享模式读写游戏根目录。你仍可在此手动导入或导出隔离库存档。";
        } else if (off.hasAnySaves() && off.conflictsWith(iso).isEmpty()) {
            accent = theme.readyAccent;
            fill = theme.readySoftBg;
            rim = theme.readyRim;
            iconRes = R.drawable.ic_check;
            headline = "检测到官核存档，可安全手动导入";
            detail = "隔离库中没有同名文件。需要时可在下方手动导入。";
        } else if (off.hasAnySaves()) {
            accent = theme.warnAccent;
            fill = theme.warnSoftBg;
            rim = theme.warnRim;
            iconRes = R.drawable.ic_shield_alert;
            headline = "隔离库有同名存档";
            detail = "同名文件可能包含已读记录、全局进度或设置。建议先导出备份，再确认覆盖。";
        } else {
            accent = theme.pineAccent;
            fill = theme.pineSoftBg;
            rim = theme.strokeStrong;
            iconRes = R.drawable.ic_save;
            headline = "隔离模式 · 存档完全由应用私有保护";
            detail = "无需授予额外文件权限。可从外部文件夹手动导入官核存档，或将当前隔离存档导出到任意目录。";
        }

        LinearLayout banner = new LinearLayout(activity);
        banner.setOrientation(LinearLayout.HORIZONTAL);
        banner.setGravity(Gravity.CENTER_VERTICAL);
        banner.setBackground(theme.tintedBannerBackground(activity, 18, fill, rim));
        int p = SelenisTheme.dp(activity, 14);
        banner.setPadding(p, p, p, p);

        FrameLayout badge = new FrameLayout(activity);
        badge.setBackground(theme.circleBackground(
                SelenisTheme.blendAlpha(accent, theme.dark ? 0.22f : 0.16f),
                rim, Math.max(1, SelenisTheme.dp(activity, 0.85f))));
        ImageView ic = new ImageView(activity);
        ic.setImageDrawable(theme.tintedIcon(activity, iconRes, accent, 17));
        badge.addView(ic, new FrameLayout.LayoutParams(
                SelenisTheme.dp(activity, 17), SelenisTheme.dp(activity, 17), Gravity.CENTER));
        int bSize = SelenisTheme.dp(activity, 34);
        banner.addView(badge, new LinearLayout.LayoutParams(bSize, bSize));

        LinearLayout col = new LinearLayout(activity);
        col.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(0, -2, 1f);
        cLp.setMarginStart(SelenisTheme.dp(activity, 12));

        TextView head = new TextView(activity);
        head.setText(headline);
        head.setTextColor(theme.textPrimary);
        head.setTextSize(14);
        head.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        col.addView(head);

        TextView desc = new TextView(activity);
        desc.setText(detail);
        desc.setTextColor(theme.textSecondary);
        desc.setTextSize(11.8f);
        desc.setLineSpacing(0f, 1.3f);
        LinearLayout.LayoutParams dLp = new LinearLayout.LayoutParams(-1, -2);
        dLp.topMargin = SelenisTheme.dp(activity, 3);
        col.addView(desc, dLp);

        banner.addView(col, cLp);
        parent.addView(banner, new LinearLayout.LayoutParams(-1, -2));
    }

    private static LinearLayout makeStoreCard(Activity activity, SelenisTheme theme,
                                              String label, String mainStat, String subStat, int statColor) {
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackground(theme.recessedBackground(activity, 14));
        int p = SelenisTheme.dp(activity, 12);
        box.setPadding(p, SelenisTheme.dp(activity, 11), p, SelenisTheme.dp(activity, 11));

        TextView k = new TextView(activity);
        k.setText(label);
        k.setTextColor(theme.textTertiary);
        k.setTextSize(11);
        box.addView(k);

        TextView v = new TextView(activity);
        v.setText(mainStat);
        v.setTextColor(statColor);
        v.setTextSize(15);
        v.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams vLp = new LinearLayout.LayoutParams(-1, -2);
        vLp.topMargin = SelenisTheme.dp(activity, 4);
        box.addView(v, vLp);

        TextView s = new TextView(activity);
        s.setText(subStat);
        s.setTextColor(theme.textSecondary);
        s.setTextSize(11);
        s.setLineSpacing(0f, 1.25f);
        LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(-1, -2);
        sLp.topMargin = SelenisTheme.dp(activity, 3);
        box.addView(s, sLp);

        return box;
    }

    private static String buildDetailLine(SaveManager.SaveSummary s) {
        if (!s.hasAnySaves()) return "共 0 个文件";
        StringBuilder sb = new StringBuilder();
        sb.append("共 ").append(s.totalFiles()).append(" 文件");
        int sys = s.systemCount + s.plutoCount;
        if (sys > 0) sb.append(" · 系统 ").append(sys);
        if (s.thumbnailCount > 0) sb.append(" · 缩略图 ").append(s.thumbnailCount);
        sb.append("\n").append(SaveManager.formatBytes(s.totalBytes));
        return sb.toString();
    }

    private static LinearLayout buildActionRow(Activity activity, SelenisTheme theme,
                                               int iconRes, int iconColor,
                                               String title, String subtitle, boolean enabled) {
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setBackground(theme.selectableRowBackground(activity, 12, false));
        row.setPadding(SelenisTheme.dp(activity, 10), SelenisTheme.dp(activity, 11),
                SelenisTheme.dp(activity, 8), SelenisTheme.dp(activity, 11));
        row.setMinimumHeight(SelenisTheme.dp(activity, 54));
        row.setEnabled(enabled);
        row.setClickable(enabled);
        row.setAlpha(enabled ? 1f : 0.56f);

        ImageView ic = new ImageView(activity);
        ic.setImageDrawable(theme.tintedIcon(activity, iconRes, iconColor, 19));
        row.addView(ic, new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 19), SelenisTheme.dp(activity, 19)));

        LinearLayout col = new LinearLayout(activity);
        col.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(0, -2, 1f);
        cLp.setMarginStart(SelenisTheme.dp(activity, 11));
        cLp.setMarginEnd(SelenisTheme.dp(activity, 8));

        TextView tvTitle = new TextView(activity);
        tvTitle.setText(title);
        tvTitle.setTextColor(theme.textPrimary);
        tvTitle.setTextSize(13.8f);
        tvTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        col.addView(tvTitle);

        TextView tvSub = new TextView(activity);
        tvSub.setText(subtitle);
        tvSub.setTextColor(theme.textSecondary);
        tvSub.setTextSize(11.3f);
        tvSub.setLineSpacing(0f, 1.24f);
        LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(-1, -2);
        sLp.topMargin = SelenisTheme.dp(activity, 2);
        col.addView(tvSub, sLp);

        row.addView(col, cLp);

        if (enabled) {
            ImageView chev = new ImageView(activity);
            chev.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_chevron_right, theme.textTertiary, 16));
            row.addView(chev, new LinearLayout.LayoutParams(
                    SelenisTheme.dp(activity, 16), SelenisTheme.dp(activity, 16)));
        }
        return row;
    }

    private static void addRowDivider(Activity activity, SelenisTheme theme, LinearLayout parent) {
        View div = new View(activity);
        div.setBackgroundColor(theme.divider);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, Math.max(1, SelenisTheme.dp(activity, 1)));
        lp.setMarginStart(SelenisTheme.dp(activity, 40));
        lp.topMargin = SelenisTheme.dp(activity, 2);
        lp.bottomMargin = SelenisTheme.dp(activity, 2);
        parent.addView(div, lp);
    }

    private static void addSectionTitle(Activity activity, SelenisTheme theme, LinearLayout parent,
                                        String text, int topMarginDp) {
        TextView tv = new TextView(activity);
        tv.setText(text);
        tv.setTextColor(theme.textTertiary);
        tv.setTextSize(11.5f);
        tv.setLetterSpacing(0.06f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        lp.topMargin = SelenisTheme.dp(activity, topMarginDp);
        lp.bottomMargin = SelenisTheme.dp(activity, 8);
        parent.addView(tv, lp);
    }

    private static LinearLayout buildPillButton(Activity activity, SelenisTheme theme,
                                                int iconRes, String label, boolean primary) {
        LinearLayout btn = new LinearLayout(activity);
        btn.setOrientation(LinearLayout.HORIZONTAL);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(SelenisTheme.dp(activity, 16), 0, SelenisTheme.dp(activity, 18), 0);
        btn.setBackground(primary ? theme.primaryButtonBackground(activity, true)
                : theme.secondaryGlassButtonBackground(activity));
        SelenisTheme.attachPressScale(btn, theme.effectMode);

        int fg = primary ? theme.ctaText : theme.textPrimary;
        if (iconRes != 0) {
            ImageView ic = new ImageView(activity);
            ic.setImageDrawable(theme.tintedIcon(activity, iconRes, fg, 15));
            LinearLayout.LayoutParams icLp = new LinearLayout.LayoutParams(
                    SelenisTheme.dp(activity, 15), SelenisTheme.dp(activity, 15));
            icLp.setMarginEnd(SelenisTheme.dp(activity, 6));
            btn.addView(ic, icLp);
        }
        TextView tv = new TextView(activity);
        tv.setText(label);
        tv.setSingleLine(true);
        tv.setTextColor(fg);
        tv.setTextSize(13.5f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        btn.addView(tv);
        return btn;
    }
}
