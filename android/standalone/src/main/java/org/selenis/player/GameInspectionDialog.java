// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.app.Activity;
import android.app.Dialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;
import com.tyranor.runtime.selenis.GameInspection;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Frosted-glass kernel inspection report modal sheet.
 * Renders the Selenis C++ kernel's nativeInspect verdict verbatim: readiness,
 * framework, script_os_mode, entry, pack_count, languages, E-mote/Serica hint,
 * detected & missing platform tables, and collapsible raw schema JSON.
 */
final class GameInspectionDialog {
    interface Actions {
        void onRecheck();
        void onPickFolder();
        void onOpenSettings();
    }

    private GameInspectionDialog() {}

    static String concisePillLabel(GameInspection info) {
        if (info == null) return "正在校验…";
        switch (info.transportState) {
            case PERMISSION_LOST:
                return "授权已失效";
            case KERNEL_UNAVAILABLE:
                return "待内核校验";
            case HOST_IO_ERROR:
                return "目录读取失败";
            case LOCAL_VOLUMES_REQUIRED:
                return "需准备分卷 · " + info.packCount + " 卷";
            case KERNEL_PROTOCOL_ERROR:
                return "校验结果异常";
            case KERNEL_VERIFIED:
            default:
                break;
        }
        String suffix = info.packCount > 0 ? (" · " + info.packCount + " 卷") : "";
        if ("ready_android_tables".equals(info.status)) {
            if ("forced_android".equals(info.scriptOsMode)) {
                return "安卓锁定包" + suffix;
            }
            if ("dynamic".equals(info.scriptOsMode)) {
                return "原生安卓" + suffix;
            }
            return "安卓表模式" + suffix;
        }
        if ("ready_script_windows".equals(info.status)) {
            return "PC 表模式" + suffix;
        }
        if ("ready_legacy_android".equals(info.status)) {
            return "经典安卓" + suffix;
        }
        if ("ready_custom_script".equals(info.status)) {
            return "自定义脚本" + suffix;
        }
        if ("blocked_missing_android_tables".equals(info.status)) {
            int req = info.missingRequiredTables.size();
            int lang = info.missingLanguageTables.size();
            int total = info.allMissingTables().size();
            if (req > 0 && lang == 0 && total == req) {
                return req > 1 ? ("缺 " + req + " 项 Android 主表") : "缺 Android 必需主表";
            }
            if (req == 0 && lang > 0 && total == lang) {
                return "缺 " + lang + " 项 Android 语言表";
            }
            return total > 0 ? ("缺少 " + total + " 项 Android 列表") : "缺少 Android 列表";
        }
        if ("blocked_missing_windows_tables".equals(info.status)) {
            int req = info.missingRequiredTables.size();
            int lang = info.missingLanguageTables.size();
            int total = info.allMissingTables().size();
            if (req > 0 && lang == 0 && total == req) {
                return req > 1 ? ("缺 " + req + " 项 Windows 主表") : "缺 Windows 必需主表";
            }
            if (req == 0 && lang > 0 && total == lang) {
                return "缺 " + lang + " 项 Windows 语言表";
            }
            return total > 0 ? ("缺少 " + total + " 项 Windows 列表") : "缺少 Windows 列表";
        }
        if ("blocked_missing_entry".equals(info.status)) {
            return "未检出启动入口";
        }
        if ("blocked_startup_configuration".equals(info.status)) return "启动配置不兼容";
        if ("blocked_invalid_mount".equals(info.status)) {
            return "目录挂载无效";
        }
        return info.canLaunch ? ("内核允许启动" + suffix) : "内核已拦截";
    }

    static String conciseStageSubtitle(GameInspection info, boolean coverFromSave,
                                       boolean coverFromFolder, boolean hasSaves) {
        if (info == null) return "正在交由 Selenis 内核只读校验…";
        if (info.transportState == GameInspection.TransportState.LOCAL_VOLUMES_REQUIRED) return info.detail;
        switch (info.transportState) {
            case PERMISSION_LOST:
                return "系统只读授权已失效 · 请重新选择目录";
            case KERNEL_UNAVAILABLE:
                if (coverFromSave) return "已载入存档封面 · 兼容直启（点击状态查看说明）";
                if (coverFromFolder) return "已载入目录封面 · 兼容直启（点击状态查看说明）";
                return hasSaves ? "已检测到私有存档 · 兼容直启" : "只读挂载 · 当前内核未导出校验接口，支持兼容直启";
            case HOST_IO_ERROR:
            case KERNEL_PROTOCOL_ERROR:
                return (info.detail != null ? info.detail : "无法完成目录校验") + " · 点击查看详情";
            case KERNEL_VERIFIED:
            default:
                break;
        }
        if (!info.canLaunch) {
            if ("blocked_missing_android_tables".equals(info.status)) {
                return blockedMissingSubtitle("Android", info);
            }
            if ("blocked_missing_windows_tables".equals(info.status)) {
                return blockedMissingSubtitle("Windows", info);
            }
            if ("blocked_missing_entry".equals(info.status)) {
                return "内核已拦截：目录中未检出可执行的启动入口 · 点击查看详情";
            }
            if (info.detail != null && !info.detail.isEmpty()) {
                return "内核已拦截：" + info.detail + " · 点击查看详情";
            }
            return "内核已拦截该目录 · 点击状态查看诊断报告";
        }
        StringBuilder sb = new StringBuilder();
        if ("ready_custom_script".equals(info.status)) {
            sb.append("静态体检未发现已知阻碍");
        } else if ("ready_script_windows".equals(info.status)) {
            sb.append("PC 表模式（脚本锁定）");
        } else if ("ready_android_tables".equals(info.status)) {
            if ("forced_android".equals(info.scriptOsMode)) {
                sb.append("安卓锁定包");
            } else if ("dynamic".equals(info.scriptOsMode)) {
                sb.append("原生安卓");
            } else {
                sb.append("Android 表模式");
            }
        } else if ("ready_legacy_android".equals(info.status)) {
            sb.append("经典 Android 双入口");
        }
        if (!info.missingLanguageTables.isEmpty()) {
            if (sb.length() > 0) sb.append(" · ");
            sb.append("缺 ").append(info.missingLanguageTables.size()).append(" 项语言表");
        } else if (info.hasAnyMissingTables()) {
            if (sb.length() > 0) sb.append(" · ");
            sb.append("缺 ").append(info.allMissingTables().size()).append(" 项可选表");
        }
        if (info.hasEmote) {
            if (sb.length() > 0) sb.append(" · ");
            sb.append("含 E-mote 演出");
        }
        if (!info.languages.isEmpty()) {
            if (sb.length() > 0) sb.append(" · ");
            sb.append(joinUpper(info.languages, "/"));
        }
        if (coverFromSave) {
            if (sb.length() > 0) sb.append(" · ");
            sb.append("已载入存档封面");
        } else if (coverFromFolder) {
            if (sb.length() > 0) sb.append(" · ");
            sb.append("已载入目录封面");
        } else if (hasSaves) {
            if (sb.length() > 0) sb.append(" · ");
            sb.append("已有私有存档");
        }
        if (sb.length() == 0) {
            sb.append("静态体检未发现已知阻碍 · 点击进入游戏");
        }
        return sb.toString();
    }

    private static String blockedMissingSubtitle(String platform, GameInspection info) {
        int req = info.missingRequiredTables.size();
        int lang = info.missingLanguageTables.size();
        int total = info.allMissingTables().size();
        int extra = computeExtraMissing(info).size();
        if (req > 0 && lang > 0) {
            return extra > 0
                    ? ("内核已拦截：缺少 " + platform + " 必需主表（" + req + "）、对应语言表（" + lang + "）及其他列表（" + extra + "） · 点击查看缺失清单")
                    : ("内核已拦截：缺少 " + platform + " 必需主表（" + req + "）及对应语言表（" + lang + "） · 点击查看缺失清单");
        }
        if (req > 0) {
            return extra > 0
                    ? ("内核已拦截：缺少 " + platform + " 必需主表（" + req + "）及其他列表（" + extra + "） · 点击查看缺失清单")
                    : ("内核已拦截：缺少 " + req + " 项 " + platform + " 必需主表 · 点击查看缺失清单");
        }
        if (lang > 0) {
            return extra > 0
                    ? ("内核已拦截：缺少 " + platform + " 对应语言表（" + lang + "）及其他列表（" + extra + "） · 点击查看缺失清单")
                    : ("内核已拦截：缺少 " + lang + " 项 " + platform + " 对应语言表 · 点击查看缺失清单");
        }
        if (total > 0) {
            return "内核已拦截：缺少 " + total + " 项 " + platform + " 列表 · 点击查看缺失清单";
        }
        return "内核已拦截：缺少 " + platform + " 平台列表 · 点击查看缺失清单";
    }

    static Dialog show(Activity activity, SelenisTheme theme, String gameName,
                       GameInspection info, boolean externalSericaEnabled,
                       boolean sericaBundled, Actions actions) {
        if (info == null) return null;
        Dialog dialog = new Dialog(activity);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        Window window = dialog.getWindow();
        boolean blurActive = SelenisTheme.applyDialogGlassWindow(
                activity, window, theme.dark ? 0.68f : 0.44f, 24, theme.allowWindowBlur());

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
        heading.setText("内核校验报告");
        heading.setTextColor(theme.textPrimary);
        heading.setTextSize(18.5f);
        heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        titleCol.addView(heading);

        if (gameName != null && !gameName.isEmpty()) {
            TextView sub = new TextView(activity);
            sub.setText(gameName);
            sub.setTextColor(theme.textTertiary);
            sub.setTextSize(12);
            sub.setMaxLines(1);
            sub.setEllipsize(TextUtils.TruncateAt.END);
            LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(-1, -2);
            sLp.topMargin = SelenisTheme.dp(activity, 2);
            titleCol.addView(sub, sLp);
        }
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
                ? Math.max(SelenisTheme.dp(activity, 100),
                        Math.min(Math.round(screenH * 0.50f), screenH - SelenisTheme.dp(activity, 196)))
                : Math.max(SelenisTheme.dp(activity, 140),
                        Math.min(Math.round(screenH * 0.60f), screenH - SelenisTheme.dp(activity, 200)));
        SelenisTheme.MaxHeightScrollView scroll = new SelenisTheme.MaxHeightScrollView(activity, maxBodyH);
        scroll.setVerticalScrollBarEnabled(false);
        LinearLayout body = new LinearLayout(activity);
        body.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(body);

        // 1. Verdict Hero Banner
        addVerdictBanner(activity, theme, body, info);

        // 2. If kernel returned structured data, render every field cleanly & verbatim
        if (info.isKernelVerified()) {
            // Missing tables (highest urgency when blocked or missing language variants)
            if (info.hasAnyMissingTables()) {
                addSectionTitle(activity, theme, body, missingSectionTitle(info), 16);
                addMissingTablesCard(activity, theme, body, info);
            }

            // Structured 2-column kernel metadata grid
            addSectionTitle(activity, theme, body, "内核识别摘要", 16);
            addMetadataGrid(activity, theme, body, info);

            // E-mote / Serica section
            addSectionTitle(activity, theme, body, "E-mote 与轻绡 Serica", 16);
            addSericaCard(activity, theme, body, info, externalSericaEnabled, sericaBundled, () -> {
                dialog.dismiss();
                if (actions != null) actions.onOpenSettings();
            });

            // Detected platform tables
            addSectionTitle(activity, theme, body, "已检出平台列表", 16);
            addDetectedTablesCard(activity, theme, body, info);
        } else {
            // Host fallback / unavailable detail box
            addHostStateExplanation(activity, theme, body, info);
        }

        // 3. Raw Kernel JSON collapsible drawer (when present)
        if (info.rawJson != null && !info.rawJson.isEmpty()) {
            addRawJsonDrawer(activity, theme, body, info);
        }

        LinearLayout.LayoutParams scrollLp = new LinearLayout.LayoutParams(-1, -2);
        scrollLp.topMargin = SelenisTheme.dp(activity, 14);
        card.addView(scroll, scrollLp);

        // Footer actions
        LinearLayout footer = new LinearLayout(activity);
        footer.setOrientation(LinearLayout.HORIZONTAL);
        footer.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams footLp = new LinearLayout.LayoutParams(-1, -2);
        footLp.topMargin = SelenisTheme.dp(activity, 16);

        LinearLayout recheckBtn = buildActionPill(activity, theme, R.drawable.ic_refresh, "重新校验", false);
        recheckBtn.setOnClickListener(v -> {
            dialog.dismiss();
            if (actions != null) actions.onRecheck();
        });
        LinearLayout.LayoutParams rcLp = new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 42));
        rcLp.setMarginEnd(SelenisTheme.dp(activity, 10));
        footer.addView(recheckBtn, rcLp);

        if (!info.canLaunch) {
            LinearLayout pickBtn = buildActionPill(activity, theme, R.drawable.ic_folder, "重新选择目录", true);
            pickBtn.setOnClickListener(v -> {
                dialog.dismiss();
                if (actions != null) actions.onPickFolder();
            });
            footer.addView(pickBtn, new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 42)));
        } else {
            LinearLayout doneBtn = buildActionPill(activity, theme, 0, "完成", true);
            doneBtn.setOnClickListener(v -> dialog.dismiss());
            footer.addView(doneBtn, new LinearLayout.LayoutParams(-2, SelenisTheme.dp(activity, 42)));
        }
        card.addView(footer, footLp);

        SelenisTheme.applyDialogSheetContent(activity, dialog, card, 500);
        dialog.show();
        SelenisTheme.animateDialogEntrance(activity, card, theme.effectMode);
        return dialog;
    }

    private static void addVerdictBanner(Activity activity, SelenisTheme theme,
                                         LinearLayout parent, GameInspection info) {
        int accent, fill, rim, iconRes;
        String headline;
        if (info.transportState == GameInspection.TransportState.LOCAL_VOLUMES_REQUIRED) {
            accent = theme.warnAccent;
            fill = theme.warnSoftBg;
            rim = theme.warnRim;
            iconRes = R.drawable.ic_info;
            headline = "准备本地分卷后可继续校验";
        } else if (info.transportState == GameInspection.TransportState.KERNEL_UNAVAILABLE) {
            accent = theme.sericaAccent;
            fill = theme.sericaSoftBg;
            rim = theme.sericaRim;
            iconRes = R.drawable.ic_info;
            headline = "等待新版内核校验接口";
        } else if (info.transportState == GameInspection.TransportState.PERMISSION_LOST) {
            accent = theme.warnAccent;
            fill = theme.warnSoftBg;
            rim = theme.warnRim;
            iconRes = R.drawable.ic_shield_alert;
            headline = "文件夹只读授权已失效";
        } else if (!info.canLaunch) {
            accent = theme.dangerAccent;
            fill = theme.dangerSoftBg;
            rim = theme.dangerRim;
            iconRes = R.drawable.ic_shield_alert;
            headline = verdictHeadline(info);
        } else {
            accent = theme.readyAccent;
            fill = theme.readySoftBg;
            rim = theme.readyRim;
            iconRes = R.drawable.ic_check;
            headline = verdictHeadline(info);
        }

        LinearLayout banner = new LinearLayout(activity);
        banner.setOrientation(LinearLayout.VERTICAL);
        banner.setBackground(theme.tintedBannerBackground(activity, 18, fill, rim));
        int p = SelenisTheme.dp(activity, 15);
        banner.setPadding(p, p, p, p);

        LinearLayout topRow = new LinearLayout(activity);
        topRow.setOrientation(LinearLayout.HORIZONTAL);
        topRow.setGravity(Gravity.CENTER_VERTICAL);

        FrameLayout badge = new FrameLayout(activity);
        badge.setBackground(theme.circleBackground(SelenisTheme.blendAlpha(accent, 0.22f), rim, Math.max(1, SelenisTheme.dp(activity, 0.8f))));
        ImageView ic = new ImageView(activity);
        ic.setImageDrawable(theme.tintedIcon(activity, iconRes, accent, 17));
        badge.addView(ic, new FrameLayout.LayoutParams(
                SelenisTheme.dp(activity, 17), SelenisTheme.dp(activity, 17), Gravity.CENTER));
        int bSize = SelenisTheme.dp(activity, 34);
        topRow.addView(badge, new LinearLayout.LayoutParams(bSize, bSize));

        LinearLayout textCol = new LinearLayout(activity);
        textCol.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams tcLp = new LinearLayout.LayoutParams(0, -2, 1f);
        tcLp.setMarginStart(SelenisTheme.dp(activity, 12));

        TextView headTv = new TextView(activity);
        headTv.setText(headline);
        headTv.setTextColor(theme.textPrimary);
        headTv.setTextSize(15);
        headTv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        textCol.addView(headTv);

        TextView rawTag = new TextView(activity);
        StringBuilder meta = new StringBuilder();
        meta.append(info.status);
        meta.append("  ·  can_launch=").append(info.canLaunch);
        if (info.reasonCode != null) {
            meta.append("  ·  ").append(info.reasonCode);
        }
        rawTag.setText(meta.toString());
        rawTag.setTextColor(accent);
        rawTag.setTextSize(11);
        rawTag.setTypeface(Typeface.MONOSPACE);
        LinearLayout.LayoutParams rtLp = new LinearLayout.LayoutParams(-1, -2);
        rtLp.topMargin = SelenisTheme.dp(activity, 3);
        textCol.addView(rawTag, rtLp);

        topRow.addView(textCol, tcLp);
        banner.addView(topRow);

        String bannerDetail = info.detail;
        if ((bannerDetail == null || bannerDetail.isEmpty()) && "ready_custom_script".equals(info.status)) {
            bannerDetail = "非标准平台列表框架，静态体检未发现已知阻碍；实际运行表现以内核启动后执行为准。";
        }
        if (bannerDetail != null && !bannerDetail.isEmpty()) {
            TextView detailTv = new TextView(activity);
            detailTv.setText(bannerDetail);
            detailTv.setTextColor(theme.textSecondary);
            detailTv.setTextSize(12.5f);
            detailTv.setLineSpacing(0f, 1.32f);
            LinearLayout.LayoutParams dLp = new LinearLayout.LayoutParams(-1, -2);
            dLp.topMargin = SelenisTheme.dp(activity, 10);
            banner.addView(detailTv, dLp);
        }

        parent.addView(banner, new LinearLayout.LayoutParams(-1, -2));
    }

    private static void addMissingTablesCard(Activity activity, SelenisTheme theme,
                                             LinearLayout parent, GameInspection info) {
        boolean severe = !info.canLaunch || !info.missingRequiredTables.isEmpty();
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackground(theme.tintedBannerBackground(
                activity,
                16,
                severe ? theme.dangerSoftBg : theme.warnSoftBg,
                severe ? theme.dangerRim : theme.warnRim));
        int pad = SelenisTheme.dp(activity, 14);
        box.setPadding(pad, SelenisTheme.dp(activity, 12), pad, SelenisTheme.dp(activity, 12));

        String noteText = missingCardNote(info);
        if (noteText != null) {
            TextView note = new TextView(activity);
            note.setText(noteText);
            note.setTextColor(theme.textSecondary);
            note.setTextSize(12);
            note.setLineSpacing(0f, 1.32f);
            LinearLayout.LayoutParams nLp = new LinearLayout.LayoutParams(-1, -2);
            nLp.bottomMargin = SelenisTheme.dp(activity, 10);
            box.addView(note, nLp);
        }

        if (info.hasStructuredMissingTables()) {
            boolean hasPrev = false;
            if (!info.missingRequiredTables.isEmpty()) {
                addMissingTableGroup(activity, theme, box, "必需主表缺失",
                        info.missingRequiredTables, theme.dangerAccent, hasPrev);
                hasPrev = true;
            }
            if (!info.missingLanguageTables.isEmpty()) {
                addMissingTableGroup(activity, theme, box, "对应语言表缺失",
                        info.missingLanguageTables, theme.warnAccent, hasPrev);
                hasPrev = true;
            }
            List<String> extra = computeExtraMissing(info);
            if (!extra.isEmpty()) {
                addMissingTableGroup(activity, theme, box, "其他缺失列表",
                        extra, severe ? theme.dangerAccent : theme.warnAccent, hasPrev);
            }
        } else {
            addMissingPathRows(activity, theme, box, info.missingTables,
                    severe ? theme.dangerAccent : theme.warnAccent);
        }
        parent.addView(box, new LinearLayout.LayoutParams(-1, -2));
    }

    private static void addMissingTableGroup(Activity activity, SelenisTheme theme, LinearLayout box,
                                             String titleText, List<String> paths, int accentColor,
                                             boolean dividerAbove) {
        if (dividerAbove) {
            View div = new View(activity);
            div.setBackgroundColor(theme.divider);
            LinearLayout.LayoutParams dLp = new LinearLayout.LayoutParams(-1, Math.max(1, SelenisTheme.dp(activity, 1)));
            dLp.topMargin = SelenisTheme.dp(activity, 10);
            dLp.bottomMargin = SelenisTheme.dp(activity, 10);
            box.addView(div, dLp);
        }
        LinearLayout head = new LinearLayout(activity);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);

        TextView label = new TextView(activity);
        label.setText(titleText);
        label.setTextColor(accentColor);
        label.setTextSize(12);
        label.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        head.addView(label, new LinearLayout.LayoutParams(0, -2, 1f));

        TextView count = new TextView(activity);
        count.setText(paths.size() + " 项");
        count.setTextColor(accentColor);
        count.setTextSize(11.5f);
        count.setTypeface(Typeface.MONOSPACE);
        head.addView(count);

        LinearLayout.LayoutParams hLp = new LinearLayout.LayoutParams(-1, -2);
        hLp.bottomMargin = SelenisTheme.dp(activity, 6);
        box.addView(head, hLp);

        addMissingPathRows(activity, theme, box, paths, accentColor);
    }

    private static void addMissingPathRows(Activity activity, SelenisTheme theme, LinearLayout box,
                                           List<String> paths, int dotColor) {
        for (int i = 0; i < paths.size(); i++) {
            String path = paths.get(i);
            LinearLayout row = new LinearLayout(activity);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            LinearLayout.LayoutParams rLp = new LinearLayout.LayoutParams(-1, -2);
            if (i > 0) rLp.topMargin = SelenisTheme.dp(activity, 5);

            View dot = new View(activity);
            dot.setBackground(theme.circleBackground(dotColor, Color.TRANSPARENT, 0));
            int dotPx = SelenisTheme.dp(activity, 5);
            LinearLayout.LayoutParams dLp = new LinearLayout.LayoutParams(dotPx, dotPx);
            dLp.setMarginEnd(SelenisTheme.dp(activity, 8));
            row.addView(dot, dLp);

            TextView tv = new TextView(activity);
            tv.setText(path);
            tv.setTextColor(theme.textPrimary);
            tv.setTextSize(12);
            tv.setTypeface(Typeface.MONOSPACE);
            tv.setTextIsSelectable(true);
            row.addView(tv, new LinearLayout.LayoutParams(0, -2, 1f));
            box.addView(row, rLp);
        }
    }

    private static void addMetadataGrid(Activity activity, SelenisTheme theme,
                                        LinearLayout parent, GameInspection info) {
        LinearLayout grid = new LinearLayout(activity);
        grid.setOrientation(LinearLayout.VERTICAL);

        grid.addView(makeMetaPairRow(activity, theme,
                "脚本框架", formatFramework(info.framework),
                "OS 模式", formatOsMode(info.scriptOsMode)),
                new LinearLayout.LayoutParams(-1, -2));

        LinearLayout.LayoutParams row2Lp = new LinearLayout.LayoutParams(-1, -2);
        row2Lp.topMargin = SelenisTheme.dp(activity, 8);
        grid.addView(makeMetaPairRow(activity, theme,
                "封包卷数", info.packCount + " 个有效卷",
                "语言列表", info.languages.isEmpty() ? "未检出" : joinUpper(info.languages, " · ")),
                row2Lp);

        // Full-width entry row
        LinearLayout entryBox = new LinearLayout(activity);
        entryBox.setOrientation(LinearLayout.VERTICAL);
        entryBox.setBackground(theme.recessedBackground(activity, 14));
        int p = SelenisTheme.dp(activity, 12);
        entryBox.setPadding(p, SelenisTheme.dp(activity, 10), p, SelenisTheme.dp(activity, 10));

        TextView k = new TextView(activity);
        k.setText("启动入口 (entry)");
        k.setTextColor(theme.textTertiary);
        k.setTextSize(11);
        entryBox.addView(k);

        TextView v = new TextView(activity);
        v.setText(info.entry != null ? info.entry : "未检出 (null)");
        v.setTextColor(info.entry != null ? theme.textPrimary : theme.dangerAccent);
        v.setTextSize(12.5f);
        v.setTypeface(Typeface.MONOSPACE);
        v.setTextIsSelectable(true);
        LinearLayout.LayoutParams vLp = new LinearLayout.LayoutParams(-1, -2);
        vLp.topMargin = SelenisTheme.dp(activity, 3);
        entryBox.addView(v, vLp);

        LinearLayout.LayoutParams entryLp = new LinearLayout.LayoutParams(-1, -2);
        entryLp.topMargin = SelenisTheme.dp(activity, 8);
        grid.addView(entryBox, entryLp);

        parent.addView(grid, new LinearLayout.LayoutParams(-1, -2));
    }

    private static LinearLayout makeMetaPairRow(Activity activity, SelenisTheme theme,
                                                String k1, String v1, String k2, String v2) {
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setBaselineAligned(false);
        LinearLayout c1 = makeMetaCell(activity, theme, k1, v1);
        LinearLayout c2 = makeMetaCell(activity, theme, k2, v2);
        LinearLayout.LayoutParams lp1 = new LinearLayout.LayoutParams(0, -1, 1f);
        lp1.setMarginEnd(SelenisTheme.dp(activity, 8));
        row.addView(c1, lp1);
        row.addView(c2, new LinearLayout.LayoutParams(0, -1, 1f));
        return row;
    }

    private static LinearLayout makeMetaCell(Activity activity, SelenisTheme theme, String label, String value) {
        LinearLayout cell = new LinearLayout(activity);
        cell.setOrientation(LinearLayout.VERTICAL);
        cell.setBackground(theme.recessedBackground(activity, 14));
        int p = SelenisTheme.dp(activity, 12);
        cell.setPadding(p, SelenisTheme.dp(activity, 10), p, SelenisTheme.dp(activity, 10));

        TextView k = new TextView(activity);
        k.setText(label);
        k.setTextColor(theme.textTertiary);
        k.setTextSize(11);
        cell.addView(k);

        TextView v = new TextView(activity);
        v.setText(value);
        v.setTextColor(theme.textPrimary);
        v.setTextSize(13);
        v.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams vLp = new LinearLayout.LayoutParams(-1, -2);
        vLp.topMargin = SelenisTheme.dp(activity, 3);
        cell.addView(v, vLp);
        return cell;
    }

    private static void addSericaCard(Activity activity, SelenisTheme theme, LinearLayout parent,
                                      GameInspection info, boolean externalSericaEnabled,
                                      boolean sericaBundled, Runnable openSettings) {
        LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        boolean canJumpToSettings = info.hasEmote && sericaBundled && !externalSericaEnabled;
        Drawable rowBg = info.hasEmote
                ? theme.tintedBannerBackground(activity, 16, theme.sericaSoftBg, theme.sericaRim)
                : theme.recessedBackground(activity, 16);
        if (canJumpToSettings) {
            GradientDrawable mask = new GradientDrawable();
            mask.setColor(Color.WHITE);
            mask.setCornerRadius(SelenisTheme.dp(activity, 16));
            row.setBackground(new RippleDrawable(ColorStateList.valueOf(theme.rowRipple), rowBg, mask));
            SelenisTheme.attachPressScale(row, theme.effectMode);
        } else {
            row.setBackground(rowBg);
        }
        int pad = SelenisTheme.dp(activity, 14);
        row.setPadding(pad, SelenisTheme.dp(activity, 12), pad, SelenisTheme.dp(activity, 12));

        FrameLayout medallion = new FrameLayout(activity);
        medallion.setBackground(theme.circleBackground(
                theme.sericaSoftBg, theme.sericaRim, Math.max(1, SelenisTheme.dp(activity, 0.8f))));
        ImageView sericaMark = new ImageView(activity);
        sericaMark.setImageResource(R.drawable.serica_badge);
        sericaMark.setScaleType(ImageView.ScaleType.FIT_CENTER);
        int markPx = SelenisTheme.dp(activity, 28);
        medallion.addView(sericaMark, new FrameLayout.LayoutParams(markPx, markPx, Gravity.CENTER));
        int medSize = SelenisTheme.dp(activity, 38);
        row.addView(medallion, new LinearLayout.LayoutParams(medSize, medSize));

        LinearLayout col = new LinearLayout(activity);
        col.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(0, -2, 1f);
        cLp.setMarginStart(SelenisTheme.dp(activity, 12));

        TextView title = new TextView(activity);
        title.setText(info.hasEmote ? "检测到 E-mote 动态立绘" : "未检出 E-mote 资源");
        title.setTextColor(theme.textPrimary);
        title.setTextSize(13.5f);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        col.addView(title);

        TextView sub = new TextView(activity);
        String subText;
        if (!info.hasEmote) {
            subText = "has_emote=false · 当前作品无需调用轻绡 Serica";
        } else if (!sericaBundled) {
            subText = "has_emote=true · 当前 APK 未内置 libserica.so，将使用回退模式";
        } else if (externalSericaEnabled) {
            subText = "has_emote=true · 已启用外部轻绡 Serica（libserica.so 已内置）";
        } else {
            subText = "has_emote=true · 当前设置已关闭外部 Serica，点击前往设置开启";
        }
        sub.setText(subText);
        sub.setTextColor(theme.textSecondary);
        sub.setTextSize(11.5f);
        sub.setLineSpacing(0f, 1.28f);
        LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(-1, -2);
        sLp.topMargin = SelenisTheme.dp(activity, 2);
        col.addView(sub, sLp);

        row.addView(col, cLp);

        if (info.hasEmote && sericaBundled && !externalSericaEnabled) {
            ImageView arrow = new ImageView(activity);
            arrow.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_chevron_right, theme.sericaAccent, 16));
            row.addView(arrow, new LinearLayout.LayoutParams(
                    SelenisTheme.dp(activity, 16), SelenisTheme.dp(activity, 16)));
            row.setOnClickListener(v -> openSettings.run());
        }

        parent.addView(row, new LinearLayout.LayoutParams(-1, -2));
    }

    private static void addDetectedTablesCard(Activity activity, SelenisTheme theme,
                                              LinearLayout parent, GameInspection info) {
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackground(theme.recessedBackground(activity, 16));
        int pad = SelenisTheme.dp(activity, 14);
        box.setPadding(pad, SelenisTheme.dp(activity, 12), pad, SelenisTheme.dp(activity, 12));

        addTableGroupRow(activity, theme, box, "Android 列表", info.androidTables,
                info.androidTables.isEmpty() ? theme.textTertiary : theme.readyAccent, false);
        addTableGroupRow(activity, theme, box, "Windows 列表", info.windowsTables,
                info.windowsTables.isEmpty() ? theme.textTertiary : theme.pineAccent, true);
        if (!info.otherPlatformTables.isEmpty()) {
            addTableGroupRow(activity, theme, box, "其他平台列表", info.otherPlatformTables,
                    theme.sericaAccent, true);
        }
        parent.addView(box, new LinearLayout.LayoutParams(-1, -2));
    }

    private static void addTableGroupRow(Activity activity, SelenisTheme theme, LinearLayout parent,
                                         String label, List<String> items, int countColor, boolean dividerAbove) {
        if (dividerAbove) {
            View div = new View(activity);
            div.setBackgroundColor(theme.divider);
            LinearLayout.LayoutParams dLp = new LinearLayout.LayoutParams(-1, Math.max(1, SelenisTheme.dp(activity, 1)));
            dLp.topMargin = SelenisTheme.dp(activity, 10);
            dLp.bottomMargin = SelenisTheme.dp(activity, 10);
            parent.addView(div, dLp);
        }
        LinearLayout head = new LinearLayout(activity);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);

        TextView title = new TextView(activity);
        title.setText(label);
        title.setTextColor(theme.textSecondary);
        title.setTextSize(12);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        head.addView(title, new LinearLayout.LayoutParams(0, -2, 1f));

        TextView count = new TextView(activity);
        count.setText(items.size() + " 项");
        count.setTextColor(countColor);
        count.setTextSize(11.5f);
        count.setTypeface(Typeface.MONOSPACE);
        head.addView(count);
        parent.addView(head);

        TextView listTv = new TextView(activity);
        if (items.isEmpty()) {
            listTv.setText("无");
            listTv.setTextColor(theme.textTertiary);
        } else {
            listTv.setText(joinStrings(items, "  ·  "));
            listTv.setTextColor(theme.textPrimary);
        }
        listTv.setTextSize(11.5f);
        listTv.setTypeface(Typeface.MONOSPACE);
        listTv.setLineSpacing(0f, 1.32f);
        listTv.setTextIsSelectable(true);
        LinearLayout.LayoutParams lLp = new LinearLayout.LayoutParams(-1, -2);
        lLp.topMargin = SelenisTheme.dp(activity, 4);
        parent.addView(listTv, lLp);
    }

    private static void addHostStateExplanation(Activity activity, SelenisTheme theme,
                                                LinearLayout parent, GameInspection info) {
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackground(theme.recessedBackground(activity, 16));
        int pad = SelenisTheme.dp(activity, 14);
        box.setPadding(pad, pad, pad, pad);

        TextView body = new TextView(activity);
        body.setTextColor(theme.textSecondary);
        body.setTextSize(12.5f);
        body.setLineSpacing(0f, 1.36f);
        if (info.transportState == GameInspection.TransportState.KERNEL_UNAVAILABLE) {
            body.setText("APK 宿主遵循「只传递句柄、校验逻辑全在内核」架构，不在 Java 层解析封包或脚本。\n\n"
                    + "当前内置的 libselenis_android.so 尚未包含 nativeInspect 接口，已自动保持兼容直启模式；"
                    + "待新版内核库合入后，此处将实时呈现平台列表、E-mote 演出与启动拦截状态。");
        } else if (info.transportState == GameInspection.TransportState.PERMISSION_LOST) {
            body.setText("系统已回收该游戏文件夹的 SAF 持久读取权限。请点击下方「重新选择目录」再次授予只读权限，既有私有存档不受影响。");
        } else if (info.transportState == GameInspection.TransportState.LOCAL_VOLUMES_REQUIRED) {
            body.setText("当前文件提供方只支持顺序读取。可返回启动页选择「准备分卷」后复检，或改用本机目录。");
        } else {
            body.setText("宿主尝试向内核递交只读句柄时遇到异常，已禁止启动以保护状态。请确认存储介质可用或重新选择游戏根目录。");
        }
        box.addView(body);

        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        lp.topMargin = SelenisTheme.dp(activity, 12);
        parent.addView(box, lp);
    }

    private static void addRawJsonDrawer(Activity activity, SelenisTheme theme, LinearLayout parent,
                                         GameInspection info) {
        LinearLayout container = new LinearLayout(activity);
        container.setOrientation(LinearLayout.VERTICAL);
        container.setBackground(theme.recessedBackground(activity, 14));
        int pad = SelenisTheme.dp(activity, 12);
        container.setPadding(pad, SelenisTheme.dp(activity, 10), pad, SelenisTheme.dp(activity, 10));

        final String[] formattedCache = new String[1];
        String labelCore = info.schemaVersion > 0
                ? ("内核原始 JSON（schema v" + info.schemaVersion + "）")
                : "内核原始响应";

        LinearLayout header = new LinearLayout(activity);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        TextView toggleLabel = new TextView(activity);
        toggleLabel.setText("查看" + labelCore + " ▾");
        toggleLabel.setTextColor(theme.textSecondary);
        toggleLabel.setTextSize(12);
        toggleLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        header.addView(toggleLabel, new LinearLayout.LayoutParams(0, -2, 1f));

        LinearLayout copyBtn = new LinearLayout(activity);
        copyBtn.setOrientation(LinearLayout.HORIZONTAL);
        copyBtn.setGravity(Gravity.CENTER);
        copyBtn.setBackground(theme.chipBackground(activity, theme.pineSoftBg, theme.strokeStrong));
        copyBtn.setPadding(SelenisTheme.dp(activity, 9), SelenisTheme.dp(activity, 4),
                SelenisTheme.dp(activity, 10), SelenisTheme.dp(activity, 4));
        ImageView copyIc = new ImageView(activity);
        copyIc.setImageDrawable(theme.tintedIcon(activity, R.drawable.ic_copy, theme.textPrimary, 13));
        copyBtn.addView(copyIc, new LinearLayout.LayoutParams(
                SelenisTheme.dp(activity, 13), SelenisTheme.dp(activity, 13)));
        TextView copyTv = new TextView(activity);
        copyTv.setText("复制");
        copyTv.setTextColor(theme.textPrimary);
        copyTv.setTextSize(11);
        LinearLayout.LayoutParams ctLp = new LinearLayout.LayoutParams(-2, -2);
        ctLp.setMarginStart(SelenisTheme.dp(activity, 4));
        copyBtn.addView(copyTv, ctLp);
        copyBtn.setOnClickListener(v -> {
            if (formattedCache[0] == null) formattedCache[0] = prettyJson(info.rawJson);
            ClipboardManager cm = (ClipboardManager) activity.getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm != null) {
                cm.setPrimaryClip(ClipData.newPlainText("Selenis Inspect JSON", formattedCache[0]));
                Toast.makeText(activity, "已复制内核校验 JSON", Toast.LENGTH_SHORT).show();
            }
        });
        header.addView(copyBtn, new LinearLayout.LayoutParams(-2, -2));
        container.addView(header);

        TextView rawView = new TextView(activity);
        rawView.setTextColor(theme.textSecondary);
        rawView.setTextSize(11);
        rawView.setTypeface(Typeface.MONOSPACE);
        rawView.setLineSpacing(0f, 1.25f);
        rawView.setTextIsSelectable(true);
        rawView.setVisibility(View.GONE);
        LinearLayout.LayoutParams rvLp = new LinearLayout.LayoutParams(-1, -2);
        rvLp.topMargin = SelenisTheme.dp(activity, 10);
        container.addView(rawView, rvLp);

        header.setOnClickListener(v -> {
            boolean show = rawView.getVisibility() != View.VISIBLE;
            if (show && formattedCache[0] == null) {
                formattedCache[0] = prettyJson(info.rawJson);
                rawView.setText(formattedCache[0]);
            }
            rawView.setVisibility(show ? View.VISIBLE : View.GONE);
            toggleLabel.setText((show ? "收起" : "查看") + labelCore + (show ? " ▴" : " ▾"));
        });

        LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(-1, -2);
        cLp.topMargin = SelenisTheme.dp(activity, 14);
        parent.addView(container, cLp);
    }

    private static LinearLayout buildActionPill(Activity activity, SelenisTheme theme,
                                                int iconRes, String label, boolean primary) {
        LinearLayout btn = new LinearLayout(activity);
        btn.setOrientation(LinearLayout.HORIZONTAL);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(SelenisTheme.dp(activity, 14), 0, SelenisTheme.dp(activity, 16), 0);
        btn.setBackground(primary ? theme.primaryButtonBackground(activity, true)
                : theme.secondaryGlassButtonBackground(activity));
        SelenisTheme.attachPressScale(btn, theme.effectMode);

        int fg = primary ? theme.ctaText : theme.textPrimary;
        if (iconRes != 0) {
            ImageView ic = new ImageView(activity);
            ic.setImageDrawable(theme.tintedIcon(activity, iconRes, fg, 16));
            LinearLayout.LayoutParams icLp = new LinearLayout.LayoutParams(
                    SelenisTheme.dp(activity, 16), SelenisTheme.dp(activity, 16));
            icLp.setMarginEnd(SelenisTheme.dp(activity, 6));
            btn.addView(ic, icLp);
        }
        TextView tv = new TextView(activity);
        tv.setText(label);
        tv.setSingleLine(true);
        tv.setEllipsize(TextUtils.TruncateAt.END);
        tv.setTextColor(fg);
        tv.setTextSize(13.5f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        btn.addView(tv);
        return btn;
    }

    private static void addSectionTitle(Activity activity, SelenisTheme theme,
                                        LinearLayout parent, String text, int topMarginDp) {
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

    static String missingSectionTitle(GameInspection info) {
        int req = info.missingRequiredTables.size();
        int lang = info.missingLanguageTables.size();
        List<String> extra = computeExtraMissing(info);
        if (req > 0 && lang > 0) {
            if (!extra.isEmpty()) {
                return "缺失平台列表（必需主表 " + req + " · 语言表 " + lang + " · 其他 " + extra.size() + "）";
            }
            return "缺失平台列表（必需主表 " + req + " · 语言表 " + lang + "）";
        }
        if (req > 0) {
            return extra.isEmpty()
                    ? ("必需主表缺失（" + req + "）")
                    : ("缺失平台列表（必需主表 " + req + " · 其他 " + extra.size() + "）");
        }
        if (lang > 0) {
            return extra.isEmpty()
                    ? ("对应语言表缺失（" + lang + "）")
                    : ("缺失平台列表（语言表 " + lang + " · 其他 " + extra.size() + "）");
        }
        return "缺失平台列表（" + info.allMissingTables().size() + "）";
    }

    static String missingCardNote(GameInspection info) {
        if ("blocked_missing_android_tables".equals(info.status)) {
            return "该作品脚本需要读取 Android 平台列表，封包与松散目录中缺少以下表文件，内核已阻止进入以避免启动报错：";
        }
        if ("blocked_missing_windows_tables".equals(info.status)) {
            return "该作品脚本锁定读取 Windows（PC）平台列表，封包与松散目录中缺少以下表文件，内核已阻止进入：";
        }
        if (info.canLaunch && info.missingRequiredTables.isEmpty() && !info.missingLanguageTables.isEmpty()) {
            return "必需主表已就绪，但缺少以下对应语言表（切换对应语言时可能受限）：";
        }
        if (info.canLaunch && info.missingRequiredTables.isEmpty() && info.hasAnyMissingTables()) {
            return "主启动条件已满足，但缺少以下可选平台列表：";
        }
        return null;
    }

    static List<String> computeExtraMissing(GameInspection info) {
        if (!info.hasStructuredMissingTables() || info.missingTables.isEmpty()) {
            return Collections.emptyList();
        }
        Set<String> known = new HashSet<>();
        known.addAll(info.missingRequiredTables);
        known.addAll(info.missingLanguageTables);
        List<String> extra = new ArrayList<>();
        for (String item : info.missingTables) {
            if (known.add(item)) {
                extra.add(item);
            }
        }
        return extra;
    }

    static String verdictHeadline(GameInspection info) {
        boolean partialLangMissing = info.canLaunch && !info.missingLanguageTables.isEmpty();
        boolean partialOptionalMissing = info.canLaunch && !partialLangMissing && info.hasAnyMissingTables();
        String partialSuffix = partialLangMissing ? "部分语言表缺失" : (partialOptionalMissing ? "部分可选列表缺失" : null);
        if ("ready_android_tables".equals(info.status)) {
            if ("forced_android".equals(info.scriptOsMode)) {
                return partialSuffix != null
                        ? ("可启动 · 安卓锁定包（" + partialSuffix + "）")
                        : "可启动 · 安卓锁定包（Android 列表完整）";
            }
            if ("dynamic".equals(info.scriptOsMode)) {
                return partialSuffix != null
                        ? ("可启动 · 原生安卓（" + partialSuffix + "）")
                        : "可启动 · 原生安卓（动态适配 Android 列表）";
            }
            return partialSuffix != null
                    ? ("可启动 · Android 主表就绪（" + partialSuffix + "）")
                    : "可启动 · Android 平台列表完整";
        }
        if ("ready_script_windows".equals(info.status)) {
            return partialSuffix != null
                    ? ("可启动 · PC 表模式（脚本锁定，" + partialSuffix + "）")
                    : "可启动 · PC 表模式（脚本锁定 Windows）";
        }
        if ("ready_legacy_android".equals(info.status)) return "可启动 · 经典 Android 双入口";
        if ("ready_custom_script".equals(info.status)) return "可启动 · 静态体检未发现已知阻碍";
        if ("blocked_missing_android_tables".equals(info.status)) {
            if (!info.missingRequiredTables.isEmpty() && !info.missingLanguageTables.isEmpty()) {
                return "已拦截 · 缺少 Android 必需主表及对应语言表";
            }
            if (!info.missingRequiredTables.isEmpty()) {
                return "已拦截 · 缺少 Android 必需主表";
            }
            if (!info.missingLanguageTables.isEmpty()) {
                return "已拦截 · 缺少 Android 对应语言表";
            }
            return "已拦截 · 缺少 Android 平台列表";
        }
        if ("blocked_missing_windows_tables".equals(info.status)) {
            if (!info.missingRequiredTables.isEmpty() && !info.missingLanguageTables.isEmpty()) {
                return "已拦截 · 缺少 Windows 必需主表及对应语言表";
            }
            if (!info.missingRequiredTables.isEmpty()) {
                return "已拦截 · 缺少 Windows 必需主表";
            }
            if (!info.missingLanguageTables.isEmpty()) {
                return "已拦截 · 缺少 Windows 对应语言表";
            }
            return "已拦截 · 缺少 Windows 平台列表";
        }
        if ("blocked_missing_entry".equals(info.status)) return "已拦截 · 未检出启动入口";
        if ("blocked_invalid_mount".equals(info.status)) return "已拦截 · 目录挂载无效";
        return info.canLaunch ? "可启动 · 静态体检未发现已知阻碍" : "已拦截 · 内核不允许启动";
    }

    static String formatFramework(String fw) {
        if ("imel_table".equals(fw)) return "IMEL 列表框架 (imel_table)";
        if ("legacy_dual_init".equals(fw)) return "经典双初始化 (legacy_dual_init)";
        if ("custom".equals(fw)) return "自定义脚本 (custom)";
        return fw != null ? fw : "unknown";
    }

    static String formatOsMode(String mode) {
        if ("dynamic".equals(mode)) return "动态按系统判断 (dynamic)";
        if ("forced_windows".equals(mode)) return "脚本锁定 Windows (forced_windows)";
        if ("forced_android".equals(mode)) return "脚本锁定 Android (forced_android)";
        if ("none".equals(mode)) return "无 OS 分支 (none)";
        return mode != null ? mode : "none";
    }

    private static String joinUpper(List<String> items, String sep) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < items.size(); i++) {
            if (i > 0) sb.append(sep);
            sb.append(items.get(i).toUpperCase(Locale.ROOT));
        }
        return sb.toString();
    }

    private static String joinStrings(List<String> items, String sep) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < items.size(); i++) {
            if (i > 0) sb.append(sep);
            sb.append(items.get(i));
        }
        return sb.toString();
    }

    private static String prettyJson(String raw) {
        if (raw == null) return "";
        try {
            return new JSONObject(raw).toString(2);
        } catch (JSONException error) {
            LauncherWarning.INSPECTION_JSON.report(error);
            return raw;
        }
    }
}
