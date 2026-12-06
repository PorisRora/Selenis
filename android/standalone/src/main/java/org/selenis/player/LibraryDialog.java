// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.app.Activity;
import android.app.Dialog;
import android.graphics.Typeface;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.util.List;

/**
 * Dedicated quick game library switcher modal triggered by the top-bar folder pill
 * (or from Settings). Supports 1-tap switching to another authorized folder, in-place
 * removal via the row '×' button without dismissing the sheet, and adding a new folder.
 */
final class LibraryDialog {
    interface Actions {
        List<LauncherActivity.RecentEntry> getRecentEntries();
        String getActiveTree();
        void onSelectRecent(LauncherActivity.RecentEntry entry);
        void onRemoveRecent(LauncherActivity.RecentEntry entry);
        void onPickNewFolder();
        void onTrackDialog(Dialog dialog);
    }

    private LibraryDialog() {}

    static Dialog show(Activity activity, SelenisTheme theme, Actions actions,
                       Runnable onChanged, Runnable onSwitchedGame) {
        Dialog dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        boolean blurActive = SelenisTheme.applyDialogGlassWindow(
                activity, dialog.getWindow(), theme.dark ? 0.56f : 0.38f, 20, theme.allowWindowBlur());

        LinearLayout card = new LinearLayout(activity);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(theme.cardBackground(activity, 26, blurActive));
        int screenH = activity.getResources().getDisplayMetrics().heightPixels;
        boolean compactHeight = screenH < SelenisTheme.dp(activity, 460);
        int pad = SelenisTheme.dp(activity, compactHeight ? 16 : 22);
        card.setPadding(pad, pad, pad, pad);

        // Header: Title + live count pill + close button
        LinearLayout header = new LinearLayout(activity);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        TextView title = new TextView(activity);
        title.setText("游戏库");
        title.setTextColor(theme.textPrimary);
        title.setTextSize(19.5f);
        title.setLetterSpacing(0.01f);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        header.addView(title, new LinearLayout.LayoutParams(-2, -2));

        TextView countBadge = new TextView(activity);
        countBadge.setTextColor(theme.pineAccent);
        countBadge.setTextSize(11f);
        countBadge.setSingleLine(true);
        countBadge.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        countBadge.setBackground(theme.chipBackground(activity, theme.pineSoftBg, theme.strokeStrong));
        countBadge.setPadding(SelenisTheme.dp(activity, 8), SelenisTheme.dp(activity, 2.5f),
                SelenisTheme.dp(activity, 8), SelenisTheme.dp(activity, 2.5f));
        LinearLayout.LayoutParams cbLp = new LinearLayout.LayoutParams(-2, -2);
        cbLp.setMarginStart(SelenisTheme.dp(activity, 9));
        header.addView(countBadge, cbLp);

        View spacer = new View(activity);
        header.addView(spacer, new LinearLayout.LayoutParams(0, 1, 1f));

        ImageView closeBtn = new ImageView(activity);
        closeBtn.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_close, theme.textSecondary, 18));
        closeBtn.setScaleType(ImageView.ScaleType.CENTER);
        closeBtn.setBackground(theme.pillButtonBackground(activity));
        closeBtn.setContentDescription("关闭");
        closeBtn.setOnClickListener(v -> dialog.dismiss());
        int closeSize = SelenisTheme.dp(activity, 36);
        header.addView(closeBtn, new LinearLayout.LayoutParams(closeSize, closeSize));
        card.addView(header);

        TextView subtitle = new TextView(activity);
        subtitle.setText("点击作品即可切换，点右侧 × 移出列表（不删本地文件与存档）");
        subtitle.setTextColor(theme.textSecondary);
        subtitle.setTextSize(12f);
        subtitle.setLineSpacing(0f, 1.25f);
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(-1, -2);
        subLp.topMargin = SelenisTheme.dp(activity, compactHeight ? 4 : 6);
        subLp.bottomMargin = SelenisTheme.dp(activity, compactHeight ? 10 : 14);
        card.addView(subtitle, subLp);

        int maxListH = compactHeight
                ? Math.max(SelenisTheme.dp(activity, 88),
                        Math.min(Math.round(screenH * 0.42f), screenH - SelenisTheme.dp(activity, 215)))
                : Math.max(SelenisTheme.dp(activity, 140),
                        Math.min(Math.round(screenH * 0.56f), screenH - SelenisTheme.dp(activity, 240)));
        SelenisTheme.MaxHeightScrollView scroll = new SelenisTheme.MaxHeightScrollView(activity, maxListH);
        scroll.setVerticalScrollBarEnabled(false);
        scroll.setBackground(theme.recessedBackground(activity, 18));

        LinearLayout listContainer = new LinearLayout(activity);
        listContainer.setOrientation(LinearLayout.VERTICAL);
        int lPad = SelenisTheme.dp(activity, 8);
        listContainer.setPadding(lPad, lPad, lPad, lPad);
        scroll.addView(listContainer);
        card.addView(scroll, new LinearLayout.LayoutParams(-1, -2));

        // Populate & allow seamless in-place re-render when removing items
        Runnable[] rebuildRef = new Runnable[1];
        rebuildRef[0] = () -> {
            listContainer.removeAllViews();
            List<LauncherActivity.RecentEntry> recents = actions.getRecentEntries();
            String activeTree = actions.getActiveTree();
            countBadge.setText(recents.size() + " 部已授权");
            if (recents.isEmpty()) {
                TextView empty = new TextView(activity);
                empty.setText("暂无已授权游戏目录，点击下方按钮添加");
                empty.setTextColor(theme.textSecondary);
                empty.setTextSize(13f);
                empty.setGravity(Gravity.CENTER);
                empty.setPadding(SelenisTheme.dp(activity, 14), SelenisTheme.dp(activity, 22),
                        SelenisTheme.dp(activity, 14), SelenisTheme.dp(activity, 22));
                listContainer.addView(empty, new LinearLayout.LayoutParams(-1, -2));
                return;
            }
            for (int i = 0; i < recents.size(); i++) {
                LauncherActivity.RecentEntry entry = recents.get(i);
                boolean active = entry.uri.equals(activeTree);

                LinearLayout row = new LinearLayout(activity);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setBackground(theme.selectableRowBackground(activity, 12, active));
                row.setPadding(SelenisTheme.dp(activity, 11), SelenisTheme.dp(activity, 9),
                        SelenisTheme.dp(activity, 6), SelenisTheme.dp(activity, 9));
                row.setMinimumHeight(SelenisTheme.dp(activity, 46));

                ImageView lead = new ImageView(activity);
                lead.setImageDrawable(theme.tintedIcon(
                        activity,
                        active ? R.drawable.ic_check : R.drawable.ic_library,
                        active ? theme.readyAccent : theme.textTertiary,
                        17));
                row.addView(lead, new LinearLayout.LayoutParams(
                        SelenisTheme.dp(activity, 17), SelenisTheme.dp(activity, 17)));

                TextView name = new TextView(activity);
                name.setText(entry.name);
                name.setTextColor(active ? theme.textPrimary : theme.textSecondary);
                name.setTextSize(14f);
                name.setTypeface(Typeface.create(active ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
                name.setMaxLines(1);
                name.setEllipsize(TextUtils.TruncateAt.END);
                LinearLayout.LayoutParams nameLp = new LinearLayout.LayoutParams(0, -2, 1f);
                nameLp.setMarginStart(SelenisTheme.dp(activity, 10));
                nameLp.setMarginEnd(SelenisTheme.dp(activity, 6));
                row.addView(name, nameLp);

                ImageView del = new ImageView(activity);
                del.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_close, theme.textTertiary, 15));
                del.setScaleType(ImageView.ScaleType.CENTER);
                del.setBackground(theme.selectableRowBackground(activity, 100, false));
                del.setContentDescription("移出目录");
                del.setOnClickListener(v -> {
                    // Remove in-place without dismissing the library sheet so multiple folders can be tidied smoothly.
                    actions.onRemoveRecent(entry);
                    rebuildRef[0].run();
                    if (onChanged != null) onChanged.run();
                });
                row.addView(del, new LinearLayout.LayoutParams(
                        SelenisTheme.dp(activity, 34), SelenisTheme.dp(activity, 34)));

                row.setOnClickListener(v -> {
                    if (active) return;
                    actions.onSelectRecent(entry);
                    if (onChanged != null) onChanged.run();
                    dialog.dismiss();
                    if (onSwitchedGame != null) onSwitchedGame.run();
                });

                LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(-1, -2);
                if (i > 0) rowLp.topMargin = SelenisTheme.dp(activity, 4);
                listContainer.addView(row, rowLp);
            }
        };
        rebuildRef[0].run();

        // Footer: Add new game folder button
        LinearLayout addBtn = new LinearLayout(activity);
        addBtn.setOrientation(LinearLayout.HORIZONTAL);
        addBtn.setGravity(Gravity.CENTER);
        addBtn.setBackground(theme.secondaryGlassButtonBackground(activity));
        addBtn.setPadding(SelenisTheme.dp(activity, 16), 0, SelenisTheme.dp(activity, 18), 0);
        SelenisTheme.attachPressScale(addBtn, theme.effectMode);

        ImageView addIc = new ImageView(activity);
        addIc.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_folder, theme.textPrimary, 17));
        addBtn.addView(addIc, new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 17), SelenisTheme.dp(activity, 17)));

        TextView addLabel = new TextView(activity);
        addLabel.setText("添加游戏目录");
        addLabel.setTextColor(theme.textPrimary);
        addLabel.setTextSize(14f);
        addLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams alLp = new LinearLayout.LayoutParams(-2, -2);
        alLp.setMarginStart(SelenisTheme.dp(activity, 8));
        addBtn.addView(addLabel, alLp);

        addBtn.setOnClickListener(v -> {
            dialog.dismiss();
            if (onSwitchedGame != null) onSwitchedGame.run();
            actions.onPickNewFolder();
        });

        LinearLayout.LayoutParams addLp = new LinearLayout.LayoutParams(-1, SelenisTheme.dp(activity, compactHeight ? 42 : 44));
        addLp.topMargin = SelenisTheme.dp(activity, compactHeight ? 10 : 14);
        card.addView(addBtn, addLp);

        SelenisTheme.applyDialogSheetContent(activity, dialog, card, 460);
        actions.onTrackDialog(dialog);
        dialog.show();
        SelenisTheme.animateDialogEntrance(activity, card, theme.effectMode);
        return dialog;
    }
}
