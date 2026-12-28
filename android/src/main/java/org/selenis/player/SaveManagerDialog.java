// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.app.Activity;
import android.app.Dialog;
import android.graphics.Typeface;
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

/** Inline transfer controls. Only a confirmed operation can replace existing files. */
final class SaveManagerDialog {
    interface Actions {
        void onImportFromGameFolder(SaveManager.SaveSummary officialSource, Set<String> approved);
        void onPickImportFolder();
        void onPickExportFolder();
    }

    private SaveManagerDialog() {}

    static View tools(Activity activity, SelenisTheme theme, int saveMode,
            SaveManager.SaveSummary isolated, SaveManager.SaveSummary gameOfficial,
            Actions actions, Consumer<Dialog> tracker) {
        SaveManager.SaveSummary iso = isolated != null ? isolated : SaveManager.SaveSummary.empty();
        SaveManager.SaveSummary off = gameOfficial != null ? gameOfficial : SaveManager.SaveSummary.empty();

        LinearLayout body = new LinearLayout(activity);
        body.setOrientation(LinearLayout.VERTICAL);
        LinearLayout summary = new LinearLayout(activity);
        summary.setOrientation(LinearLayout.VERTICAL);
        boolean unverified = iso.manifestCorrupt || iso.hasPendingJournal;
        if (unverified) theme.addSectionTitle(activity, body,
                iso.manifestCorrupt ? "隔离库清单异常，已停用导入与导出" : "请先恢复隔离库", 0);
        LinearLayout isoCell = makeStoreCard(activity, theme,
                "隔离私有存档库",
                iso.manifestCorrupt ? "清单异常" : iso.hasPendingJournal ? "待恢复"
                        : iso.hasSlotSaves() ? (iso.slotCount + " 个槽位") : "尚无槽位",
                unverified ? "暂时无法核对存档" : buildDetailLine(iso),
                unverified ? theme.warnAccent : iso.hasSlotSaves() ? theme.readyAccent : theme.textSecondary);
        LinearLayout offCell = makeStoreCard(activity, theme,
                off.fromSubfolder() ? "子目录 " + off.sourceSubfolder + "/" : "游戏目录官核存档",
                off.hasSlotSaves() ? (off.slotCount + " 个槽位") : (off.hasAnySaves() ? "仅系统配置" : "未检测到"),
                buildDetailLine(off),
                off.hasAnySaves() ? theme.sericaAccent : theme.textTertiary);

        LinearLayout pairRow = theme.propertyPair(activity, isoCell, offCell);
        pairRow.setBackground(theme.recessedBackground(activity, 16));
        summary.addView(pairRow, new LinearLayout.LayoutParams(-1, -2));
        String conflictError = unverified ? null : off.conflictError(iso);
        if (unverified || conflictError != null || off.hasAnySaves() || saveMode == SaveManager.MODE_OFFICIAL) {
            summary.addView(new View(activity), new LinearLayout.LayoutParams(-1, SelenisTheme.dp(activity, 9)));
            addStatusBanner(activity, theme, summary, saveMode, iso, off);
        }

        boolean canImportFromGame = !unverified && conflictError == null && off.hasAnySaves();
        String gameImportSub;
        int gameImportAccent;
        if (unverified) {
            gameImportSub = iso.manifestCorrupt ? "无法核对隔离库，请保留原有数据" : "请先恢复隔离库存档";
            gameImportAccent = theme.warnAccent;
        } else if (conflictError != null) {
            gameImportSub = conflictError;
            gameImportAccent = theme.warnAccent;
        } else if (!off.hasAnySaves()) {
            gameImportSub = "当前目录没有可导入的官核存档";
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
                "导入本作官核存档",
                gameImportSub,
                canImportFromGame);
        if (canImportFromGame) {
            importGameRow.setOnClickListener(v -> showImportConfirmation(
                    activity, theme, "当前游戏目录", off, iso,
                    () -> actions.onImportFromGameFolder(off, off.conflictsWith(iso)), tracker));
        }
        LinearLayout importPickRow = transferButton(activity, theme, R.drawable.ic_folder,
                "从文件夹导入", !unverified, false);
        if (!unverified) importPickRow.setOnClickListener(v -> actions.onPickImportFolder());
        boolean canExport = !unverified && iso.hasAnySaves();
        LinearLayout exportRow = transferButton(activity, theme, R.drawable.ic_export,
                "导出备份", canExport, true);
        if (canExport) exportRow.setOnClickListener(v -> actions.onPickExportFolder());
        LinearLayout transfers = new LinearLayout(activity);
        transfers.setOrientation(LinearLayout.HORIZONTAL);
        transfers.setBaselineAligned(false);
        LinearLayout.LayoutParams importButton = new LinearLayout.LayoutParams(0, -1, 1);
        importButton.setMarginEnd(SelenisTheme.dp(activity, 10));
        transfers.addView(importPickRow, importButton);
        transfers.addView(exportRow, new LinearLayout.LayoutParams(0, -1, 1));
        body.addView(transfers, new LinearLayout.LayoutParams(-1, -2));
        LinearLayout.LayoutParams stores = new LinearLayout.LayoutParams(-1, -2);
        stores.topMargin = SelenisTheme.dp(activity, 10);
        LinearLayout.LayoutParams fromGame = new LinearLayout.LayoutParams(-1, -2);
        fromGame.topMargin = SelenisTheme.dp(activity, 8);
        if (canImportFromGame) body.addView(importGameRow, fromGame);
        body.addView(summary, stores);
        if (!canImportFromGame) body.addView(importGameRow, fromGame);

        TextView footNote = new TextView(activity);
        String exportHint = canExport
                ? "导出 " + iso.totalFiles() + " 个文件（" + SaveManager.formatBytes(iso.totalBytes)
                        + "）。目标目录非空时会新建备份文件夹。"
                : "隔离库暂无可导出的文件。";
        footNote.setText(unverified ? "请保留原文件，核对存档后再试。"
                : exportHint + "导入前会请求确认。备份时请保留整个目录和索引。");
        footNote.setTextColor(theme.textTertiary);
        footNote.setTextSize(12);
        footNote.setLineSpacing(0f, 1.2f);
        LinearLayout.LayoutParams fnLp = new LinearLayout.LayoutParams(-1, -2);
        fnLp.topMargin = SelenisTheme.dp(activity, 12);
        body.addView(footNote, fnLp);
        return body;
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
        String title = overwrite ? "确认覆盖存档？" : (source.isBackup() ? "恢复隔离备份" : "导入官核存档");
        StringBuilder msg = new StringBuilder();
        msg.append("来源：").append(sourceLabel);
        if (source.fromSubfolder()) {
            msg.append(" / ").append(source.sourceSubfolder);
        }
        msg.append("\n检测到 ").append(source.slotCount).append(" 个剧情槽位");
        if (source.otherCount > 0) msg.append("、").append(source.otherCount).append(" 个游戏自定义文件");
        int aux = source.systemCount + source.plutoCount;
        if (aux > 0) msg.append("、").append(aux).append(" 个系统/配置文件");
        if (source.thumbnailCount > 0) msg.append("、").append(source.thumbnailCount).append(" 张缩略图");
        msg.append("（共 ").append(source.totalFiles()).append(" 个文件，")
           .append(source.hasUnknownSizes() ? "部分文件大小未知" : SaveManager.formatBytes(source.totalBytes))
           .append("）。\n\n");
        if (overwrite) {
            int stale = source.stalePictures(isolated).size();
            msg.append("将覆盖 ").append(conflicts.size() - stale).append(" 个文件，可能影响剧情、已读记录或设置。\n");
            if (stale != 0) msg.append("新存档未附原来的缩略图，将同时移除 ").append(stale).append(" 张旧图。\n");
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
                                         Runnable onOk, Runnable onSecondary,
                                         Consumer<Dialog> tracker) {
        return showGlassConfirmDialog(activity, theme, iconRes, accent, softBg, rim,
                titleText, bodyText, okLabel, cancelLabel, onOk, onSecondary, null, tracker);
    }

    static Dialog showGlassConfirmDialog(Activity activity, SelenisTheme theme,
                                         int iconRes, int accent, int softBg, int rim,
                                         String titleText, String bodyText,
                                         String okLabel, String cancelLabel,
                                         Runnable onOk, Runnable onSecondary, Runnable onSystemCancel,
                                         Consumer<Dialog> tracker) {
        Dialog dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        dialog.setCanceledOnTouchOutside(true);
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
        heading.setTextSize(18);
        heading.setAccessibilityHeading(true);
        heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        head.addView(heading, new LinearLayout.LayoutParams(0, -2, 1f));
        card.addView(head);

        TextView body = new TextView(activity);
        body.setText(bodyText);
        body.setTextColor(theme.textSecondary);
        body.setTextSize(13.5f);
        body.setLineSpacing(0f, 1.24f);
        LinearLayout.LayoutParams bodyLp = new LinearLayout.LayoutParams(-1, -2, 1f);
        bodyLp.topMargin = SelenisTheme.dp(activity, 12);
        // Leave the actions reachable on short landscape displays even for
        // a long folder label and several conflicting filenames.
        int available = Math.max(SelenisTheme.dp(activity, 60), screenH - SelenisTheme.dp(activity, 218));
        SelenisTheme.MaxHeightScrollView details = new SelenisTheme.MaxHeightScrollView(activity, available);
        details.addView(body, new FrameLayout.LayoutParams(-1, -2));
        card.addView(details, bodyLp);

        LinearLayout btnRow = new SelenisTheme.DialogActions(activity);
        LinearLayout.LayoutParams brLp = new LinearLayout.LayoutParams(-1, -2);
        brLp.topMargin = SelenisTheme.dp(activity, 14);

        AtomicBoolean settled = new AtomicBoolean(false);
        if (cancelLabel != null && !cancelLabel.isEmpty()) {
            LinearLayout cancelBtn = theme.dialogButton(activity, 0, cancelLabel, false, false);
            cancelBtn.setMinimumWidth(SelenisTheme.dp(activity, 88));
            cancelBtn.setOnClickListener(v -> {
                if (!dialog.isShowing() || !settled.compareAndSet(false, true)) return;
                dialog.dismiss();
                if (onSecondary != null) onSecondary.run();
            });
            LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 52));
            cLp.setMarginEnd(SelenisTheme.dp(activity, 10));
            btnRow.addView(cancelBtn, cLp);
        }

        LinearLayout okBtn = theme.dialogButton(activity, 0, okLabel, true, false);
        okBtn.setMinimumWidth(SelenisTheme.dp(activity, 100));
        okBtn.setOnClickListener(v -> {
            if (!dialog.isShowing() || !settled.compareAndSet(false, true)) return;
            dialog.dismiss();
            if (onOk != null) onOk.run();
        });
        btnRow.addView(okBtn, new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 52)));
        card.addView(btnRow, brLp);

        // Back and outside touches are never explicit consent to the secondary action.
        dialog.setOnCancelListener(d -> {
            if (settled.compareAndSet(false, true) && onSystemCancel != null) onSystemCancel.run();
        });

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
        if (iso.hasPendingJournal || iso.manifestCorrupt) {
            accent = theme.warnAccent;
            fill = theme.warnSoftBg;
            rim = theme.warnRim;
            iconRes = R.drawable.ic_shield_alert;
            headline = iso.manifestCorrupt ? "无法核对隔离库清单" : "隔离库需要恢复";
            detail = iso.manifestCorrupt ? "此状态不能确定实际存档数量。请先检查原有数据。"
                    : "上次写入未完成。请切到隔离模式并启动一次游戏。";
        } else if (off.conflictError(iso) != null) {
            accent = theme.warnAccent;
            fill = theme.warnSoftBg;
            rim = theme.warnRim;
            iconRes = R.drawable.ic_shield_alert;
            headline = "暂不能导入";
            detail = off.conflictError(iso);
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
            headline = "检测到可导入的官核存档";
            detail = "隔离库中没有同名文件。需要时可手动导入。";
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
            headline = "存档保存在应用私有目录";
            detail = "无需额外文件权限。可手动导入官核存档，卸载应用前请先导出备份。";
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
        head.setTextSize(15);
        head.setAccessibilityHeading(true);
        head.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        col.addView(head);

        TextView desc = new TextView(activity);
        desc.setText(detail);
        desc.setTextColor(theme.textSecondary);
        desc.setTextSize(12.5f);
        desc.setLineSpacing(0f, 1.17f);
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
        int p = SelenisTheme.dp(activity, 12);
        box.setPadding(p, SelenisTheme.dp(activity, 11), p, SelenisTheme.dp(activity, 11));

        TextView k = new TextView(activity);
        k.setText(label);
        k.setTextColor(theme.textTertiary);
        k.setTextSize(12);
        k.setAccessibilityHeading(true);
        box.addView(k);

        TextView v = new TextView(activity);
        v.setText(mainStat);
        v.setTextColor(statColor);
        v.setTextSize(17);
        v.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams vLp = new LinearLayout.LayoutParams(-1, -2);
        vLp.topMargin = SelenisTheme.dp(activity, 4);
        box.addView(v, vLp);

        TextView s = new TextView(activity);
        s.setText(subStat);
        s.setTextColor(theme.textSecondary);
        s.setTextSize(12);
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
        row.setBackground(theme.selectableRowBackground(activity, 14, enabled));
        row.setPadding(SelenisTheme.dp(activity, 10), SelenisTheme.dp(activity, 11),
                SelenisTheme.dp(activity, 8), SelenisTheme.dp(activity, 11));
        row.setMinimumHeight(SelenisTheme.dp(activity, 62));
        row.setEnabled(enabled);
        row.setClickable(enabled);
        row.setFocusable(enabled);

        ImageView ic = new ImageView(activity);
        ic.setImageDrawable(theme.tintedIcon(activity, iconRes, iconColor, 20));
        ic.setScaleType(ImageView.ScaleType.FIT_CENTER);
        int pad = SelenisTheme.dp(activity, 7);
        ic.setPadding(pad, pad, pad, pad);
        ic.setBackground(theme.iconPlate(activity));
        ic.setAlpha(enabled ? 1f : .68f);
        row.addView(ic, new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 34), SelenisTheme.dp(activity, 34)));

        LinearLayout col = new LinearLayout(activity);
        col.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(0, -2, 1f);
        cLp.setMarginStart(SelenisTheme.dp(activity, 11));
        cLp.setMarginEnd(SelenisTheme.dp(activity, 8));

        TextView tvTitle = new TextView(activity);
        tvTitle.setText(title);
        tvTitle.setTextColor(enabled ? theme.textPrimary : theme.textTertiary);
        tvTitle.setTextSize(14);
        tvTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        col.addView(tvTitle);

        TextView tvSub = new TextView(activity);
        tvSub.setText(subtitle);
        tvSub.setTextColor(theme.textSecondary);
        tvSub.setTextSize(12.5f);
        tvSub.setLineSpacing(0f, 1.16f);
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

    private static LinearLayout transferButton(Activity activity, SelenisTheme theme, int icon,
                                               String text, boolean enabled, boolean primary) {
        LinearLayout button = new LinearLayout(activity);
        button.setOrientation(LinearLayout.VERTICAL);
        button.setGravity(Gravity.CENTER);
        button.setEnabled(enabled);
        button.setFocusable(enabled);
        button.setMinimumHeight(SelenisTheme.dp(activity, 64));
        button.setContentDescription(text);
        int padding = SelenisTheme.dp(activity, 8);
        button.setPadding(padding, padding, padding, padding);
        button.setBackground(primary || !enabled ? theme.primaryButtonBackground(activity, enabled)
                : theme.secondaryGlassButtonBackground(activity));
        if (enabled) SelenisTheme.attachPressScale(button, theme.effectMode);
        int tint = !enabled ? theme.ctaTextDisabled : primary ? theme.ctaText : theme.pineAccent;
        ImageView glyph = new ImageView(activity);
        glyph.setImageDrawable(theme.tintedIcon(activity, icon, tint, 23));
        glyph.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        int size = SelenisTheme.dp(activity, 23);
        button.addView(glyph, new LinearLayout.LayoutParams(size, size));
        TextView title = new TextView(activity);
        title.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        title.setText(text);
        title.setTextSize(14);
        title.setGravity(Gravity.CENTER);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        title.setTextColor(tint);
        title.setPadding(0, SelenisTheme.dp(activity, 5), 0, 0);
        button.addView(title, new LinearLayout.LayoutParams(-1, -2));
        return button;
    }

}
