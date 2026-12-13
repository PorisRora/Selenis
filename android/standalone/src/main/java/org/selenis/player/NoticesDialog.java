// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.app.Activity;
import android.app.Dialog;
import android.content.res.AssetManager;
import android.graphics.Typeface;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.function.Consumer;

/** Editorial About & Open-Source Notices modal sheet matching Selenis optical glass styling. */
final class NoticesDialog {
    private NoticesDialog() {}

    static Dialog show(Activity activity, SelenisTheme theme, boolean sericaBundled, Consumer<Dialog> tracker) {
        Dialog dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        boolean blurActive = SelenisTheme.applyDialogGlassWindow(
                activity, dialog.getWindow(), theme.dark ? 0.44f : 0.34f, 18, theme.allowWindowBlur());

        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackground(theme.cardBackground(activity, 26, blurActive));
        int pad = SelenisTheme.dp(activity, 22);
        root.setPadding(pad, pad, pad, pad);

        // Header row: Brand wordmark + close button
        LinearLayout header = new LinearLayout(activity);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        ImageView wordmark = new ImageView(activity);
        wordmark.setImageResource(theme.dark ? R.drawable.selenis_wordmark_dark : R.drawable.selenis_wordmark_light);
        wordmark.setScaleType(ImageView.ScaleType.FIT_START);
        LinearLayout.LayoutParams wmLp = new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 134), SelenisTheme.dp(activity, 38));
        header.addView(wordmark, wmLp);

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
        root.addView(header);

        TextView subtitle = new TextView(activity);
        subtitle.setText("素月 Selenis · 独立 Artemis 兼容播放器");
        subtitle.setTextColor(theme.textSecondary);
        subtitle.setTextSize(13);
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(-1, -2);
        subLp.topMargin = SelenisTheme.dp(activity, 6);
        root.addView(subtitle, subLp);

        // Component summary badges
        LinearLayout infoBox = new LinearLayout(activity);
        infoBox.setOrientation(LinearLayout.VERTICAL);
        infoBox.setBackground(theme.recessedBackground(activity, 16));
        int boxPad = SelenisTheme.dp(activity, 14);
        infoBox.setPadding(boxPad, SelenisTheme.dp(activity, 12), boxPad, SelenisTheme.dp(activity, 12));
        LinearLayout.LayoutParams boxLp = new LinearLayout.LayoutParams(-1, -2);
        boxLp.topMargin = SelenisTheme.dp(activity, 14);

        addMetaRow(activity, theme, infoBox, "播放器版本", "0.1.3 · ARM64-v8a");
        addSericaBrandRow(activity, theme, infoBox, sericaBundled);
        addMetaRow(activity, theme, infoBox, "宿主架构", "隔离 / 官核双存档模式 · 校验与渲染全在内核");
        root.addView(infoBox, boxLp);

        // Notices list section
        TextView section = new TextView(activity);
        section.setText("开源组件与第三方许可");
        section.setTextColor(theme.textTertiary);
        section.setTextSize(11.5f);
        section.setLetterSpacing(0.07f);
        section.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams secLp = new LinearLayout.LayoutParams(-1, -2);
        secLp.topMargin = SelenisTheme.dp(activity, 16);
        secLp.bottomMargin = SelenisTheme.dp(activity, 8);
        root.addView(section, secLp);

        int screenH = activity.getResources().getDisplayMetrics().heightPixels;
        int maxListH = Math.max(
                SelenisTheme.dp(activity, 110),
                Math.min(Math.round(screenH * 0.36f), screenH - SelenisTheme.dp(activity, 270)));
        SelenisTheme.MaxHeightScrollView listScroll = new SelenisTheme.MaxHeightScrollView(activity, maxListH);
        listScroll.setBackground(theme.recessedBackground(activity, 16));
        LinearLayout listContainer = new LinearLayout(activity);
        listContainer.setOrientation(LinearLayout.VERTICAL);
        int lPad = SelenisTheme.dp(activity, 6);
        listContainer.setPadding(lPad, lPad, lPad, lPad);
        listScroll.addView(listContainer);

        List<String> noticeFiles = collectAssets(activity.getAssets(), "notices");
        if (noticeFiles.isEmpty()) {
            TextView empty = new TextView(activity);
            empty.setText("此构建未附带许可文档。");
            empty.setTextColor(theme.textSecondary);
            empty.setTextSize(13);
            empty.setPadding(SelenisTheme.dp(activity, 8), SelenisTheme.dp(activity, 8),
                    SelenisTheme.dp(activity, 8), SelenisTheme.dp(activity, 8));
            listContainer.addView(empty);
        } else {
            for (int i = 0; i < noticeFiles.size(); i++) {
                String path = noticeFiles.get(i);
                String display = formatNoticeLabel(path);
                LinearLayout row = new LinearLayout(activity);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setBackground(theme.selectableRowBackground(activity, 11, false));
                int rPadH = SelenisTheme.dp(activity, 10);
                int rPadV = SelenisTheme.dp(activity, 10);
                row.setPadding(rPadH, rPadV, rPadH, rPadV);
                row.setMinimumHeight(SelenisTheme.dp(activity, 42));

                TextView nameView = new TextView(activity);
                nameView.setText(display);
                nameView.setTextColor(theme.textPrimary);
                nameView.setTextSize(13);
                nameView.setMaxLines(1);
                nameView.setEllipsize(TextUtils.TruncateAt.MIDDLE);
                row.addView(nameView, new LinearLayout.LayoutParams(0, -2, 1f));

                ImageView arrow = new ImageView(activity);
                arrow.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_chevron_right, theme.textTertiary, 16));
                row.addView(arrow, new LinearLayout.LayoutParams(
                        SelenisTheme.dp(activity, 18), SelenisTheme.dp(activity, 18)));

                row.setOnClickListener(v -> showNoticeText(activity, theme, display, path, tracker));
                listContainer.addView(row);
            }
        }

        root.addView(listScroll, new LinearLayout.LayoutParams(-1, -2));

        SelenisTheme.applyDialogSheetContent(activity, dialog, root, 520);
        if (tracker != null) tracker.accept(dialog);
        dialog.show();
        SelenisTheme.animateDialogEntrance(activity, root, theme.effectMode);
        return dialog;
    }

    private static void showNoticeText(Activity activity, SelenisTheme theme, String title,
                                       String assetPath, Consumer<Dialog> tracker) {
        Dialog dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        boolean blurActive = SelenisTheme.applyDialogGlassWindow(
                activity, dialog.getWindow(), theme.dark ? 0.40f : 0.30f, 16, theme.allowWindowBlur());

        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackground(theme.cardBackground(activity, 26, blurActive));
        int pad = SelenisTheme.dp(activity, 20);
        root.setPadding(pad, pad, pad, pad);

        LinearLayout header = new LinearLayout(activity);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        TextView heading = new TextView(activity);
        heading.setText(title);
        heading.setTextColor(theme.textPrimary);
        heading.setTextSize(16);
        heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        heading.setMaxLines(2);
        header.addView(heading, new LinearLayout.LayoutParams(0, -2, 1f));

        ImageView closeBtn = new ImageView(activity);
        closeBtn.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_close, theme.textSecondary, 18));
        closeBtn.setScaleType(ImageView.ScaleType.CENTER);
        closeBtn.setBackground(theme.pillButtonBackground(activity));
        closeBtn.setContentDescription("关闭");
        closeBtn.setOnClickListener(v -> dialog.dismiss());
        int closeSize = SelenisTheme.dp(activity, 34);
        LinearLayout.LayoutParams closeLp = new LinearLayout.LayoutParams(closeSize, closeSize);
        closeLp.setMarginStart(SelenisTheme.dp(activity, 10));
        header.addView(closeBtn, closeLp);
        root.addView(header);

        int screenH = activity.getResources().getDisplayMetrics().heightPixels;
        int maxH = Math.max(
                SelenisTheme.dp(activity, 140),
                Math.min(Math.round(screenH * 0.56f), screenH - SelenisTheme.dp(activity, 150)));
        SelenisTheme.MaxHeightScrollView scroll = new SelenisTheme.MaxHeightScrollView(activity, maxH);
        scroll.setBackground(theme.recessedBackground(activity, 16));
        int textPad = SelenisTheme.dp(activity, 14);
        TextView body = new TextView(activity);
        body.setPadding(textPad, textPad, textPad, textPad);
        body.setTextColor(theme.textSecondary);
        body.setTextSize(11.5f);
        body.setTypeface(Typeface.MONOSPACE);
        body.setLineSpacing(0f, 1.28f);
        body.setTextIsSelectable(true);
        body.setText(readAsset(activity.getAssets(), assetPath));
        scroll.addView(body);

        LinearLayout.LayoutParams scrollLp = new LinearLayout.LayoutParams(-1, -2);
        scrollLp.topMargin = SelenisTheme.dp(activity, 14);
        root.addView(scroll, scrollLp);

        SelenisTheme.applyDialogSheetContent(activity, dialog, root, 580);
        if (tracker != null) tracker.accept(dialog);
        dialog.show();
        SelenisTheme.animateDialogEntrance(activity, root, theme.effectMode);
    }

    private static void addSericaBrandRow(Activity activity, SelenisTheme theme, LinearLayout parent,
                                          boolean sericaBundled) {
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        if (parent.getChildCount() > 0) lp.topMargin = SelenisTheme.dp(activity, 8);

        ImageView lockup = new ImageView(activity);
        lockup.setImageResource(theme.dark ? R.drawable.serica_logo_dark : R.drawable.serica_logo_light);
        lockup.setScaleType(ImageView.ScaleType.FIT_START);
        lockup.setAdjustViewBounds(true);
        lockup.setContentDescription("轻绡 Serica");
        LinearLayout.LayoutParams logoLp = new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 76), SelenisTheme.dp(activity, 32));
        logoLp.setMarginEnd(SelenisTheme.dp(activity, 8));
        row.addView(lockup, logoLp);

        TextView right = new TextView(activity);
        right.setText(sericaBundled ? "已内置 libserica.so（动态加载）" : "未内置（核心独立模式）");
        right.setTextColor(theme.textPrimary);
        right.setTextSize(12.5f);
        row.addView(right, new LinearLayout.LayoutParams(0, -2, 1f));
        parent.addView(row, lp);
    }

    private static void addMetaRow(Activity activity, SelenisTheme theme, LinearLayout parent,
                                   String label, String value) {
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        if (parent.getChildCount() > 0) lp.topMargin = SelenisTheme.dp(activity, 6);

        TextView left = new TextView(activity);
        left.setText(label);
        left.setTextColor(theme.textTertiary);
        left.setTextSize(12.5f);
        row.addView(left, new LinearLayout.LayoutParams(SelenisTheme.dp(activity, 84), -2));

        TextView right = new TextView(activity);
        right.setText(value);
        right.setTextColor(theme.textPrimary);
        right.setTextSize(12.5f);
        row.addView(right, new LinearLayout.LayoutParams(0, -2, 1f));
        parent.addView(row, lp);
    }

    private static List<String> collectAssets(AssetManager assets, String dir) {
        List<String> result = new ArrayList<>();
        walkAssets(assets, dir, result);
        Collections.sort(result, (a, b) -> {
            int pa = noticeSortRank(a);
            int pb = noticeSortRank(b);
            return pa != pb ? Integer.compare(pa, pb) : a.compareTo(b);
        });
        return result;
    }

    private static int noticeSortRank(String path) {
        String rel = path.startsWith("notices/") ? path.substring("notices/".length()) : path;
        if ("THIRD-PARTY.txt".equals(rel)) return 0;
        if (rel.startsWith("project/")) return 1;
        if ("sources.json".equals(rel)) return 2;
        if (rel.startsWith("embedded/")) return 3;
        if (rel.startsWith("ffmpeg/")) return 4;
        if (rel.startsWith("libiconv/")) return 5;
        if (rel.startsWith("libjpeg-turbo/")) return 6;
        if (rel.startsWith("freetype/")) return 7;
        if (rel.startsWith("shader/")) return 8;
        if (rel.startsWith("android/")) return 9;
        return 10;
    }

    private static void walkAssets(AssetManager assets, String path, List<String> out) {
        try {
            String[] children = assets.list(path);
            if (children == null || children.length == 0) {
                out.add(path);
                return;
            }
            for (String child : children) {
                walkAssets(assets, path + "/" + child, out);
            }
        } catch (IOException error) {
            LauncherWarning.NOTICES.report(error);
            // Skip unreadable asset branch.
        }
    }

    private static String formatNoticeLabel(String path) {
        String label = path.startsWith("notices/") ? path.substring("notices/".length()) : path;
        if ("THIRD-PARTY.txt".equals(label)) return "第三方许可总声明 · THIRD-PARTY.txt";
        if ("sources.json".equals(label)) return "组件与源码清单 · sources.json";
        if (label.startsWith("project/")) return "项目许可 · " + label.substring("project/".length());
        if (label.startsWith("embedded/")) return "内嵌库 · " + label.substring("embedded/".length());
        if (label.startsWith("ffmpeg/")) return "FFmpeg · " + label.substring("ffmpeg/".length());
        if (label.startsWith("libiconv/")) return "libiconv · " + label.substring("libiconv/".length());
        if (label.startsWith("libjpeg-turbo/")) return "libjpeg-turbo · " + label.substring("libjpeg-turbo/".length());
        if (label.startsWith("freetype/")) return "FreeType · " + label.substring("freetype/".length());
        if (label.startsWith("shader/")) return "Shader · " + label.substring("shader/".length());
        if (label.startsWith("android/")) return "Android NDK · " + label.substring("android/".length());
        return label;
    }

    private static String readAsset(AssetManager assets, String path) {
        try (InputStream in = assets.open(path); ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) != -1) out.write(buf, 0, n);
            return out.toString(StandardCharsets.UTF_8.name());
        } catch (IOException e) {
            return "无法读取该许可文件。";
        }
    }
}
