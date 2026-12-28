// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.animation.ValueAnimator;
import android.app.Activity;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.res.ColorStateList;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.os.Build;
import android.os.Handler;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.ScrollView;
import android.widget.LinearLayout;
import android.widget.LinearLayout.LayoutParams;
import android.widget.TextView;
import com.tyranor.runtime.selenis.GameInspection;
import com.tyranor.runtime.selenis.SelenisPlayerActivity;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.function.IntSupplier;
import java.util.function.IntConsumer;

import static android.view.ViewGroup.LayoutParams.MATCH_PARENT;
import static android.view.ViewGroup.LayoutParams.WRAP_CONTENT;

/** One settings surface. Only the content scrolls, so the navigation stays in place. */
final class SettingsDialog {
    interface Host extends LibraryDialog.Actions {
        GameInspection getActiveInspection();
        String getActiveName();
        View createSaveTools();
        void rescanSaves();
        int getSelectedTone();
        void onToneChanged(int newTone);
        void onEffectModeChanged(int newEffectMode);
        void onSaveModeChanged(int newSaveMode);
        void onRequestAllFilesAccess();
        void onHideGameMedia();
        void onOpenInspectionReport();
    }

    static final int PLAYBACK = 0, APPEARANCE = 1, CONTROLS = 2, MORE = 3, SAVES = 4;
    private static final String[] TABS = {"播放", "外观", "操控", "更多"};
    private static final String[] HEADINGS = {"游戏帧率上限 (FPS)", "界面主题", "返回键操作", "游戏与应用"};
    private static final Typeface MEDIUM = Typeface.create("sans-serif-medium", Typeface.NORMAL);

    private final Activity activity;
    private SelenisTheme theme;
    private final List<Runnable> paletteBindings = new ArrayList<>();
    private Runnable updateSelection;
    final LinearLayout card;
    final ScrollView content;
    int page;
    private OptionStrip nav;
    private final SharedPreferences prefs;
    private final Host host;
    private final boolean sericaBundled, compact, narrow;
    private final LinearLayout[] pages = new LinearLayout[TABS.length];
    private final LinearLayout[] tabs = new LinearLayout[TABS.length];
    private final TextView[] tabLabels = new TextView[TABS.length];
    private final TextView heading;
    private Runnable refreshSaves, refreshMore;

    SettingsDialog(Activity activity, SelenisTheme theme, SharedPreferences prefs,
            boolean sericaBundled, Host host, int width, int initialPage, int initialScrollY) {
        this.activity = activity;
        this.theme = theme;
        this.prefs = prefs;
        this.host = host;
        this.sericaBundled = sericaBundled;
        compact = activity.getResources().getDisplayMetrics().heightPixels < dp(520);
        narrow = width < dp(390);
        int inset = dp(width < dp(318) ? 12 : narrow ? 16 : 20);
        card = column();
        boolean storage = initialPage == SAVES;
        card.setAccessibilityPaneTitle(storage ? "存档管理" : "设置");
        card.setPadding(inset, dp(compact ? 8 : 15), inset, dp(compact ? 10 : 16));
        heading = label("", () -> this.theme.textPrimary, storage ? 19 : 15, true);
        heading.setAccessibilityHeading(true);
        heading.setSingleLine(true);
        heading.setEllipsize(TextUtils.TruncateAt.END);

        LinearLayout header = row();
        if (storage) {
            page = SAVES;
            heading.setText("存档");
            header.addView(heading);
            TextView name = label(host.getActiveName(), () -> this.theme.textSecondary, 13, false);
            name.setSingleLine(true);
            name.setEllipsize(TextUtils.TruncateAt.END);
            name.setPadding(dp(10), 0, 0, 0);
            header.addView(name, new LayoutParams(0, MATCH_PARENT, 1));
            name.setGravity(Gravity.CENTER_VERTICAL);
            if (host.getActiveTree() != null) {
                ImageView scan = icon(R.drawable.ic_refresh, () -> this.theme.pineAccent, 20);
                scan.setPadding(dp(14), dp(14), dp(14), dp(14));
                scan.setContentDescription("重新扫描");
                scan.setTooltipText("重新扫描");
                scan.setFocusable(true);
                scan.setOnClickListener(v -> host.rescanSaves());
                bindPalette(() -> scan.setBackground(this.theme.selectableRowBackground(activity, 24, false)));
                header.addView(scan, new LayoutParams(dp(48), dp(48)));
            }
        } else {
            // The toolbar already contains the library and storage actions.
            // Keep these four settings sections a single tap apart.
            LinearLayout tabsHost = column();
            addStrip(tabsHost, navigation(), tabs.length);
            header.addView(tabsHost, new LayoutParams(0, WRAP_CONTENT, 1));
        }
        ImageView close = theme.collapseControl(activity, host::collapseCard);
        bindPalette(() -> {
            close.setImageDrawable(this.theme.tintedIcon(activity, R.drawable.ic_chevron_right,
                    this.theme.textPrimary, 20));
            close.setBackground(this.theme.selectableRowBackground(activity, 24, false));
            SelenisTheme.attachPressScale(close, this.theme.effectMode);
        });
        LayoutParams closeBox = new LayoutParams(dp(48), dp(48));
        closeBox.setMarginStart(dp(storage ? 0 : 4));
        header.addView(close, closeBox);
        card.addView(header, new LayoutParams(MATCH_PARENT, WRAP_CONTENT));

        content = new ScrollView(activity);
        content.setVerticalScrollBarEnabled(true);
        content.setScrollBarStyle(View.SCROLLBARS_INSIDE_OVERLAY);
        content.setOverScrollMode(View.OVER_SCROLL_IF_CONTENT_SCROLLS);
        LinearLayout body = column();
        content.addView(body);
        card.addView(content, new LayoutParams(MATCH_PARENT, 0, 1));
        if (storage) {
            body.setPadding(0, dp(6), 0, 0);
            saves(body);
            refreshSaves.run();
        } else {
            body.addView(heading, new LayoutParams(MATCH_PARENT, dp(compact ? 33 : 46)));
            heading.setGravity(Gravity.CENTER_VERTICAL);
            for (int i = 0; i < pages.length; ++i) {
                pages[i] = column();
                body.addView(pages[i], new LayoutParams(MATCH_PARENT, WRAP_CONTENT));
            }
            showPage(initialPage >= PLAYBACK && initialPage <= MORE ? initialPage : PLAYBACK);
        }
        if (initialScrollY > 0) {
            pendingScroll = initialScrollY;
            restoreScroll(initialPage);
        }
    }

    private int pendingScroll;

    private void restoreScroll(int initialPage) {
        content.post(() -> {
            if (pendingScroll <= 0 || !host.showingPanel(card) || page != initialPage) return;
            content.scrollTo(0, pendingScroll);
            if (page != SAVES || content.getScrollY() == pendingScroll) pendingScroll = 0;
        });
    }

    void onInspectionUpdated() {
        if (refreshSaves != null) refreshSaves.run();
        if (refreshMore != null) refreshMore.run();
        if (pendingScroll > 0) restoreScroll(page);
    }

    // Bind colors to the controls once. Neither the window nor its children
    // are replaced on selection, so focus, scrolling and decoded samples survive.
    private void bindPalette(Runnable update) {
        paletteBindings.add(update);
        update.run();
    }

    void updatePalette(SelenisTheme next) {
        if (theme != next) {
            theme = next;
            if (next.isMinimalEffects() && nav != null) SelenisTheme.finishEntrance(pages[page]);
            for (Runnable update : paletteBindings) update.run();
            if (nav != null) styleTabs();
            if (refreshSaves != null) refreshSaves.run();
        }
        if (updateSelection != null) updateSelection.run();
        card.invalidate();
    }

    private LinearLayout navigation() {
        nav = new OptionStrip();
        for (int i = 0; i < tabs.length; i++) {
            int index = i;
            LinearLayout tab = row();
            tabs[i] = tab;
            tab.setContentDescription(TABS[i]);
            tab.setFocusable(true);
            tab.setOnClickListener(v -> showPage(index));
            TextView text = label(TABS[i], () -> theme.textSecondary, 14, false);
            text.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
            tabLabels[i] = text;
            text.setGravity(Gravity.CENTER);
            fit(text, 14);
            tab.addView(text, new LayoutParams(0, MATCH_PARENT, 1));
            LayoutParams lp = new LayoutParams(0, MATCH_PARENT, 1);
            nav.addView(tab, lp);
        }
        return nav;
    }

    void showPlayback() {
        if (nav != null) showPage(PLAYBACK);
    }

    private void showPage(int index) {
        pendingScroll = 0;
        boolean changed = index != this.page;
        this.page = index;
        heading.setText(HEADINGS[index]);
        LinearLayout page = pages[index];
        if (page.getChildCount() == 0) {
            switch (index) {
                case PLAYBACK: playback(page); break;
                case APPEARANCE: appearance(page); break;
                case CONTROLS: controls(page); break;
                case MORE: more(page); break;
            }
        }
        if (index == MORE) refreshMore.run();
        for (int i = 0; i < pages.length; i++) {
            if (pages[i].getVisibility() == View.VISIBLE) SelenisTheme.finishEntrance(pages[i]);
            pages[i].setVisibility(i == index ? View.VISIBLE : View.GONE);
        }
        if (changed && host.showingPanel(card) && theme.isFullEffects() && ValueAnimator.areAnimatorsEnabled()) {
            // Never hide the whole sheet or interrupt the incoming page's input.
            page.setTranslationY(dp(3));
            page.animate().translationY(0).setDuration(260L)
                    .setInterpolator(new DecelerateInterpolator(1.8f)).start();
        }
        styleTabs();
        content.scrollTo(0, 0);
    }

    private void styleTabs() {
        nav.select(this.page);
        for (int i = 0; i < tabs.length; i++) {
            boolean active = i == this.page;
            tabs[i].setSelected(active);
            tabs[i].setBackground(theme.selectableRowBackground(activity, 12, false));
            tabLabels[i].setTextColor(active ? theme.pineAccent : theme.textSecondary);
            tabLabels[i].setTypeface(active ? MEDIUM : Typeface.DEFAULT);
        }
    }

    private void playback(LinearLayout page) {
        int[] rates = {SelenisPlayerActivity.FRAME_RATE_AUTO, 30, 60, 90, 120};
        choices(page, new String[]{"AUTO", "30", "60", "90", "120"},
                indexOf(rates, LauncherActivity.resolveStoredFrameRate(prefs)),
                i -> prefs.edit().putInt(LauncherActivity.KEY_FRAME_RATE, rates[i]).apply());
        page.addView(caption("AUTO 跟随系统，实际帧率取决于游戏和设备。"));
        divide(page, 0, compact ? 4 : 14);
        ImageView serica = new ImageView(activity);
        serica.setImageResource(R.drawable.serica_badge);
        serica.setScaleType(ImageView.ScaleType.FIT_CENTER);
        switchRow(page, serica, "Serica 动态立绘",
                sericaBundled ? "为支持 E-mote 的游戏启用角色动画" : "当前版本未内置 Serica",
                LauncherActivity.KEY_EXTERNAL_SERICA, true);
        divide(page, 45, 0);
        switchRow(page, icon(R.drawable.ic_terminal, () -> theme.pineAccent, 22), "游戏内调试信息",
                "帧率、帧耗时和原生堆占用", LauncherActivity.KEY_DEBUG, false);
    }

    private void saves(LinearLayout page) {
        int[] modes = {SaveManager.MODE_ISOLATED, SaveManager.MODE_OFFICIAL};
        int selected = indexOf(modes, prefs.getInt(LauncherActivity.KEY_SAVE_MODE, modes[0]));
        int[] active = {modes[selected]};
        choices(page, new String[]{"隔离模式", "官核共享"}, selected, i -> {
            active[0] = modes[i];
            host.onSaveModeChanged(active[0]);
        });
        TextView description = caption("");
        page.addView(description);
        divide(page, 0, compact ? 5 : 10);
        LinearLayout pick = action(page, R.drawable.ic_folder, () -> theme.pineAccent, "选择游戏目录",
                "选择后即可管理存档", host::onPickNewFolder);
        LinearLayout permission = action(page, R.drawable.ic_shield_alert, () -> theme.warnAccent,
                Build.VERSION.SDK_INT >= 30 ? "授予所有文件访问权限" : "授予存储权限",
                Build.VERSION.SDK_INT >= 30 ? "前往系统设置授权" : "允许读写游戏目录",
                host::onRequestAllFilesAccess);
        LinearLayout tools = column();
        page.addView(tools, new LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        LinearLayout gallery = action(page, R.drawable.ic_folder, () -> theme.pineAccent, "对相册隐藏此游戏目录",
                "也会影响子目录中的图片、视频和音乐", host::onHideGameMedia);
        refreshSaves = () -> {
            boolean shared = active[0] == SaveManager.MODE_OFFICIAL;
            boolean granted = !shared || SaveManager.hasAllFilesAccess(activity);
            boolean selectedGame = host.getActiveTree() != null;
            if (!shared) {
                description.setText("存档在应用内，卸载前请导出。切换模式不删档。");
            } else if (granted) {
                description.setText("与官核共用游戏目录，缩略图可能出现在相册。切换模式不会删档。");
            } else {
                description.setText("共享需要授权读写游戏目录。切换模式不会删档。");
            }
            description.setTextColor(granted ? theme.textSecondary : theme.warnAccent);
            permission.setVisibility(granted ? View.GONE : View.VISIBLE);
            pick.setVisibility(selectedGame ? View.GONE : View.VISIBLE);
            gallery.setVisibility(shared && granted && selectedGame ? View.VISIBLE : View.GONE);
            // A scan invalidates the previous generation of transfer callbacks.
            tools.removeAllViews();
            if (!selectedGame) return;
            View transfers = host.createSaveTools();
            if (transfers == null) {
                TextView pending = new TextView(activity);
                pending.setText("正在扫描存档…");
                pending.setTextColor(theme.textSecondary);
                pending.setGravity(Gravity.CENTER);
                pending.setMinHeight(dp(60));
                transfers = pending;
            }
            tools.addView(transfers, new LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        };
    }

    private void appearance(LinearLayout page) {
        String[] names = {"月白", "极光", "星雾", "曜黑"};
        int[] tones = {SelenisTheme.TONE_MOON_IVORY, SelenisTheme.TONE_PINE_NIGHT,
                SelenisTheme.TONE_INDIGO_MIST, SelenisTheme.TONE_OBSIDIAN};
        LinearLayout samples = row();
        int width = activity.getResources().getDisplayMetrics().widthPixels;
        // The compact strip is only 48 dp high. In a nearly square window its
        // cells become too wide for the complete crescent in a portrait crop.
        boolean wide = width > activity.getResources().getDisplayMetrics().heightPixels
                || (compact && width >= dp(365));
        ToneSample[] targets = new ToneSample[tones.length];
        LinearLayout[] options = new LinearLayout[tones.length];
        TextView[] labels = new TextView[tones.length];
        for (int i = 0; i < names.length; i++) {
            int tone = tones[i];
            LinearLayout option = column();
            options[i] = option;
            option.setContentDescription(names[i]);
            option.setFocusable(true);
            bindPalette(() -> {
                option.setBackground(theme.selectableRowBackground(activity, 12, false));
                SelenisTheme.attachPressScale(option, theme.effectMode);
            });
            option.setOnClickListener(v -> host.onToneChanged(tone));
            targets[i] = new ToneSample(activity, tone, wide);
            option.addView(targets[i], new LayoutParams(MATCH_PARENT, dp(compact ? 56 : 89)));
            TextView name = label(names[i], () -> theme.textSecondary, 13, false);
            name.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
            labels[i] = name;
            name.setGravity(Gravity.CENTER);
            fit(name, 13);
            option.addView(name, new LayoutParams(MATCH_PARENT, dp(compact ? 26 : 32)));
            LayoutParams lp = new LayoutParams(0, WRAP_CONTENT, 1);
            if (i > 0) lp.setMarginStart(dp(narrow ? 6 : 10));
            samples.addView(option, lp);
        }
        // The ring responds on tap while the full painting decodes independently.
        updateSelection = () -> {
            int selected = host.getSelectedTone();
            for (int i = 0; i < tones.length; i++) {
                boolean active = selected == tones[i];
                options[i].setSelected(active);
                targets[i].select(active, theme.pineAccent);
                labels[i].setTextColor(active ? theme.pineAccent : theme.textSecondary);
                labels[i].setTypeface(active ? MEDIUM : Typeface.DEFAULT);
            }
        };
        updateSelection.run();
        samples.addOnAttachStateChangeListener(new PreviewLoader(targets));
        page.addView(samples);
        divide(page, 0, compact ? 4 : 14);
        section(page, "界面动效");
        int[] levels = {SelenisTheme.EFFECT_FULL, SelenisTheme.EFFECT_REDUCED, SelenisTheme.EFFECT_MINIMAL};
        choices(page, new String[]{"完整", "淡化", "极简"}, indexOf(levels, theme.effectMode),
                i -> host.onEffectModeChanged(levels[i]));
        TextView hint = caption("");
        bindPalette(() -> hint.setText(theme.isMinimalEffects() ? "仅显示静态插画。"
                : theme.isReducedEffects() ? "保留少量微光，关闭背景模糊。"
                : "云光与月牙相随，微尘沿月弧缓缓流动。"));
        page.addView(hint);
    }

    private void controls(LinearLayout page) {
        int[] actions = {SelenisPlayerActivity.BACK_ACTION_GAME_KEY,
                SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM, SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT};
        String[] descriptions = {"交给游戏处理，退出时请使用游戏内菜单。", "退出前询问，避免误触丢失进度。",
                "直接返回启动器，未保存的进度可能丢失。"};
        int back = indexOf(actions, LauncherActivity.resolveStoredBackAction(prefs));
        TextView backHint = caption(descriptions[back]);
        choices(page, new String[]{"游戏内返回", "退出确认", "直接退出"}, back, i -> {
            int action = actions[i];
            prefs.edit().putInt(LauncherActivity.KEY_BACK_ACTION, action)
                    .putBoolean(LauncherActivity.KEY_BACK_CONFIRM,
                            action != SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT).apply();
            backHint.setText(descriptions[i]);
        });
        page.addView(backHint);
        divide(page, 0, compact ? 5 : 9);
        section(page, "PC 游戏触屏兼容");
        String[] modes = {SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO, SelenisPlayerActivity.PC_TOUCH_COMPAT_ON,
                SelenisPlayerActivity.PC_TOUCH_COMPAT_OFF};
        int touch = Arrays.asList(modes).indexOf(SelenisPlayerActivity.sanitizePcTouchCompat(
                prefs.getString(LauncherActivity.KEY_PC_TOUCH_COMPAT, modes[0])));
        String[] hints = {"仅在 PC 表模式下修正触屏按钮响应。",
                "所有游戏都延后清除触屏焦点。", "保留安卓官核的触屏焦点时序。"};
        TextView touchHint = caption(hints[touch]);
        choices(page, new String[]{"自动", "始终开启", "关闭"}, touch, i -> {
            prefs.edit().putString(LauncherActivity.KEY_PC_TOUCH_COMPAT, modes[i]).apply();
            touchHint.setText(hints[i]);
        });
        page.addView(touchHint);
        divide(page, 0, compact ? 5 : 9);
        section(page, "游戏横屏方向");
        int[] orientations = {ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE,
                ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE, ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE};
        choices(page, new String[]{"自动", "正向", "反向"},
                indexOf(orientations, prefs.getInt(LauncherActivity.KEY_ORIENTATION, orientations[0])),
                i -> prefs.edit().putInt(LauncherActivity.KEY_ORIENTATION, orientations[i]).apply());
    }

    private void more(LinearLayout page) {
        ImageView mark = new ImageView(activity);
        mark.setScaleType(ImageView.ScaleType.FIT_CENTER);
        TextView detail = new TextView(activity);
        LinearLayout inspect = actionRow(page, mark, "内核校验报告", detail, arrow(), () -> {
            if (host.getActiveTree() == null || host.getActiveInspection() == null) return;
            host.onOpenInspectionReport();
        });
        View separator = divide(page, 45, 0);
        refreshMore = () -> {
            GameInspection report = host.getActiveInspection();
            int visibility = host.getActiveTree() == null ? View.GONE : View.VISIBLE;
            inspect.setVisibility(visibility);
            separator.setVisibility(visibility);
            inspect.setEnabled(report != null);
            inspect.setAlpha(report == null ? .72f : 1f);
            int tint = report == null ? theme.textSecondary
                    : report.transportState == GameInspection.TransportState.PERMISSION_LOST ? theme.warnAccent
                    : !report.canLaunch ? theme.dangerAccent
                    : report.isKernelVerified() ? theme.pineAccent : theme.sericaAccent;
            mark.setImageResource(report != null && !report.canLaunch
                    ? R.drawable.ic_shield_alert : R.drawable.ic_terminal);
            mark.setImageTintList(ColorStateList.valueOf(tint));
            detail.setText(report == null ? "正在校验游戏…" : GameInspectionDialog.concisePillLabel(report));
            detail.setTextColor(tint);
        };
        bindPalette(refreshMore);
        action(page, R.drawable.ic_info, () -> theme.pineAccent, "关于与开源许可",
                "Selenis " + NoticesDialog.version(activity),
                () -> NoticesDialog.show(activity, theme, sericaBundled, host::onTrackDialog));
    }

    private int dp(float value) {
        return SelenisTheme.dp(activity, value);
    }

    private LinearLayout column() {
        LinearLayout view = new LinearLayout(activity);
        view.setOrientation(LinearLayout.VERTICAL);
        return view;
    }

    private LinearLayout row() {
        LinearLayout view = new LinearLayout(activity);
        view.setOrientation(LinearLayout.HORIZONTAL);
        view.setGravity(Gravity.CENTER_VERTICAL);
        view.setBaselineAligned(false);
        return view;
    }

    private TextView label(String text, IntSupplier color, float sp, boolean medium) {
        TextView view = new TextView(activity);
        view.setText(text);
        bindPalette(() -> view.setTextColor(color.getAsInt()));
        view.setTextSize(sp);
        view.setGravity(Gravity.CENTER_VERTICAL);
        if (medium) view.setTypeface(MEDIUM);
        return view;
    }

    private void fit(TextView text, int maxSp) {
        text.setMaxLines(1);
        text.setEllipsize(TextUtils.TruncateAt.END);
        // A scaled minimum in sp can truncate even short choices at large font
        // scales. Scale the preferred size and let a constrained cell shrink.
        int min = Math.max(1, dp(9.5f));
        int max = Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_SP, maxSp,
                activity.getResources().getDisplayMetrics()));
        text.setAutoSizeTextTypeUniformWithConfiguration(min, Math.max(min + 1, max),
                Math.max(1, dp(0.5f)), TypedValue.COMPLEX_UNIT_PX);
    }

    private ImageView icon(int res, IntSupplier tint, int size) {
        ImageView image = new ImageView(activity);
        image.setImageResource(res);
        bindPalette(() -> image.setImageTintList(ColorStateList.valueOf(tint.getAsInt())));
        image.setScaleType(ImageView.ScaleType.FIT_CENTER);
        image.setLayoutParams(new LayoutParams(dp(size), dp(size)));
        return image;
    }

    private ImageView arrow() {
        return icon(R.drawable.ic_chevron_right, () -> theme.textTertiary, 17);
    }

    private View rule() {
        View rule = new View(activity);
        bindPalette(() -> rule.setBackgroundColor(theme.divider));
        return rule;
    }

    private View divide(LinearLayout parent, int startDp, int gapDp) {
        View rule = rule();
        LayoutParams lp = new LayoutParams(MATCH_PARENT, Math.max(1, dp(0.6f)));
        lp.setMarginStart(dp(startDp));
        lp.topMargin = lp.bottomMargin = dp(gapDp);
        parent.addView(rule, lp);
        return rule;
    }

    private void section(LinearLayout page, String text) {
        TextView title = label(text, () -> theme.textPrimary, 14.5f, true);
        title.setAccessibilityHeading(true);
        title.setLetterSpacing(.012f);
        title.setPadding(0, 0, 0, dp(compact ? 5 : 8));
        page.addView(title);
    }

    private TextView caption(String text) {
        TextView view = label(text, () -> theme.textSecondary, 12.5f, false);
        view.setLineSpacing(0, 1.16f);
        view.setPadding(dp(2), dp(compact ? 5 : 9), dp(2), 0);
        return view;
    }

    private static int indexOf(int[] values, int selected) {
        for (int i = 0; i < values.length; i++) if (values[i] == selected) return i;
        return 0;
    }

    /** The highlight moves under the controls; Android still owns each individual hit target. */
    private final class OptionStrip extends LinearLayout {
        private final Rect start = new Rect();
        private final Rect goal = new Rect();
        private final Rect current = new Rect();
        private Drawable highlight;
        private int choice = -1;
        private ValueAnimator motion;

        OptionStrip() {
            super(SettingsDialog.this.activity);
            setOrientation(HORIZONTAL);
            setBaselineAligned(false);
            int pad = dp(3);
            setPadding(pad, pad, pad, pad);
            bindPalette(() -> {
                setBackground(theme.recessedBackground(activity, 15));
                highlight = theme.selectedPane(activity, 12);
                if (!theme.isFullEffects()) settle();
                invalidate();
            });
        }

        void select(int index) {
            if (choice == index) return;
            choice = index;
            if (motion != null) motion.cancel();
            if (index < 0 || index >= getChildCount() || !isLaidOut()) return;
            start.set(current);
            destination();
            if (start.isEmpty() || !isShown() || !theme.isFullEffects()
                    || !ValueAnimator.areAnimatorsEnabled()) {
                settle();
                return;
            }
            if (motion == null) {
                motion = ValueAnimator.ofFloat(0, 1);
                motion.setDuration(300L);
                motion.setInterpolator(new DecelerateInterpolator(1.9f));
                motion.addUpdateListener(a -> {
                    float p = a.getAnimatedFraction();
                    current.set(lerp(start.left, goal.left, p), lerp(start.top, goal.top, p),
                            lerp(start.right, goal.right, p), lerp(start.bottom, goal.bottom, p));
                    invalidate();
                });
            }
            motion.start();
        }

        private int lerp(int a, int b, float p) {
            return a + Math.round((b - a) * p);
        }

        private void destination() {
            View v = getChildAt(choice);
            goal.set(v.getLeft(), v.getTop(), v.getRight(), v.getBottom());
        }

        private void settle() {
            if (motion != null) motion.cancel();
            current.set(goal);
            invalidate();
        }

        @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
            super.onLayout(changed, l, t, r, b);
            if (choice < 0 || choice >= getChildCount()) return;
            View v = getChildAt(choice);
            if (changed || goal.left != v.getLeft() || goal.right != v.getRight()
                    || goal.top != v.getTop() || goal.bottom != v.getBottom()) {
                destination();
                settle();
            }
        }

        @Override protected void dispatchDraw(Canvas canvas) {
            if (!current.isEmpty()) {
                highlight.setBounds(current);
                highlight.draw(canvas);
            }
            super.dispatchDraw(canvas);
        }

        @Override protected void onDetachedFromWindow() {
            settle();
            super.onDetachedFromWindow();
        }
    }

    private void choices(LinearLayout page, String[] labels, int initial, IntConsumer onSelected) {
        OptionStrip bar = new OptionStrip();
        for (int i = 0; i < labels.length; i++) {
            int index = i;
            TextView option = label(labels[i], () -> theme.textSecondary, 14, false);
            option.setGravity(Gravity.CENTER);
            option.setContentDescription(labels[i]);
            option.setFocusable(true);
            fit(option, 14);
            option.setSelected(i == initial);
            bindPalette(() -> {
                option.setBackground(theme.selectableRowBackground(activity, 12, false));
                highlight(option, option.isSelected());
            });
            option.setOnClickListener(v -> {
                if (v.isSelected()) return;
                for (int j = 0; j < bar.getChildCount(); j++) {
                    TextView other = (TextView) bar.getChildAt(j);
                    if (other.isSelected() != (j == index)) highlight(other, j == index);
                }
                bar.select(index);
                onSelected.accept(index);
            });
            LayoutParams lp = new LayoutParams(0, MATCH_PARENT, 1);
            if (i > 0) lp.setMarginStart(dp(2));
            bar.addView(option, lp);
        }
        bar.select(initial);
        addStrip(page, bar, labels.length);
    }

    // The two 3dp insets are outside the hit areas. In narrow windows let the
    // strip scroll rather than squeeze five options below the touch target.
    private void addStrip(LinearLayout parent, LinearLayout strip, int count) {
        int min = count * dp(48) + 2 * dp(3) + (count - 1) * dp(2);
        strip.setMinimumWidth(min);
        HorizontalScrollView scroller = new HorizontalScrollView(activity);
        scroller.setFillViewport(true);
        scroller.setOverScrollMode(View.OVER_SCROLL_IF_CONTENT_SCROLLS);
        scroller.addView(strip, new FrameLayout.LayoutParams(WRAP_CONTENT, MATCH_PARENT));
        int hit = dp(compact ? 48 : 50);
        parent.addView(scroller, new LayoutParams(MATCH_PARENT, hit + 2 * dp(3)));
    }

    private void highlight(TextView view, boolean selected) {
        view.setSelected(selected);
        view.setTextColor(selected ? theme.pineAccent : theme.textSecondary);
        view.setTypeface(selected ? MEDIUM : Typeface.DEFAULT);
    }

    private LinearLayout action(LinearLayout page, int res, IntSupplier tint, String title, String subtitle, Runnable onClick) {
        TextView detail = new TextView(activity);
        detail.setText(subtitle);
        return actionRow(page, icon(res, tint, 22), title, detail, arrow(), onClick);
    }

    private LinearLayout actionRow(LinearLayout page, ImageView image, String title,
                                   TextView detail, View trailing, Runnable onClick) {
        LinearLayout view = row();
        view.setMinimumHeight(dp(compact ? 57 : 72));
        view.setFocusable(true);
        view.setPadding(0, dp(compact ? 5 : 11), dp(3), dp(compact ? 5 : 11));
        bindPalette(() -> view.setBackground(theme.selectableRowBackground(activity, 12, false)));
        view.setOnClickListener(v -> onClick.run());
        image.setPadding(dp(5), dp(5), dp(5), dp(5));
        bindPalette(() -> image.setBackground(theme.iconPlate(activity)));
        view.addView(image, new LayoutParams(dp(34), dp(34)));
        LinearLayout text = column();
        text.addView(label(title, () -> theme.textPrimary, 15, true));
        detail.setTextSize(12.5f);
        bindPalette(() -> detail.setTextColor(theme.textSecondary));
        detail.setLineSpacing(0, 1.14f);
        detail.setPadding(0, dp(2), 0, 0);
        text.addView(detail);
        LayoutParams middle = new LayoutParams(0, WRAP_CONTENT, 1);
        middle.setMarginStart(dp(11));
        middle.setMarginEnd(dp(narrow ? 7 : 13));
        view.addView(text, middle);
        view.addView(trailing);
        page.addView(view, new LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        return view;
    }

    private void switchRow(LinearLayout page, ImageView image, String title, String subtitle,
                           String key, boolean defaultValue) {
        PineSwitch toggle = new PineSwitch(activity);
        bindPalette(() -> toggle.applyTheme(theme));
        toggle.setCheckedImmediate(prefs.getBoolean(key, defaultValue));
        toggle.setOnCheckedChangeListener((v, checked) -> prefs.edit().putBoolean(key, checked).apply());
        TextView detail = new TextView(activity);
        detail.setText(subtitle);
        LinearLayout view = actionRow(page, image, title, detail, toggle, toggle::toggle);
        // The entire row is the switch target, including its label and description.
        toggle.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        view.setAccessibilityDelegate(new View.AccessibilityDelegate() {
            @SuppressWarnings("deprecation")
            @Override public void onInitializeAccessibilityNodeInfo(View v, AccessibilityNodeInfo info) {
                super.onInitializeAccessibilityNodeInfo(v, info);
                info.setClassName(toggle.getAccessibilityClassName());
                info.setCheckable(true);
                info.setChecked(toggle.isChecked());
            }
        });
    }

    /** One serial decode pass per window, started only when Appearance is first opened. */
    private static final class PreviewLoader implements View.OnAttachStateChangeListener {
        private final ToneSample[] targets;
        private Thread worker;

        PreviewLoader(ToneSample[] targets) {
            this.targets = targets;
        }

        @Override public void onViewAttachedToWindow(View view) {
            Resources resources = view.getResources();
            Handler ui = view.getHandler();
            int sample = resources.getDisplayMetrics().density <= (targets[0].wide ? 1.5f : 1f) ? 8 : 4;
            worker = new Thread(() -> {
                Thread owner = Thread.currentThread();
                StageBackdrop.Studio thumbnails = new StageBackdrop.Studio();
                for (ToneSample target : targets) {
                    if (owner.isInterrupted()) return;
                    Bitmap image = StageBackdrop.preview(resources, thumbnails, target.palette.tone, target.wide, sample);
                    if (image == null) continue;
                    if (owner.isInterrupted() || !ui.post(() -> {
                        if (worker == owner) target.show(image);
                        else image.recycle();
                    })) {
                        image.recycle();
                        return;
                    }
                }
            }, "Selenis-theme-preview");
            worker.start();
        }

        @Override public void onViewDetachedFromWindow(View view) {
            if (worker != null) worker.interrupt();
            worker = null;
            // The renderer may still hold a display list. Only recycle bitmaps
            // that were never published, and release displayed references here.
            for (ToneSample target : targets) target.painting = null;
        }

    }

    /** The palette swatch is also the placeholder if a bundled painting fails to decode. */
    private static final class ToneSample extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private final RectF bounds = new RectF();
        private final Rect source = new Rect();
        private final Path edge = new Path();
        private final SelenisTheme palette;
        private final Drawable fallback;
        private final boolean wide;
        private boolean active;
        private int ring;
        private final RectF outline = new RectF();
        private final float unit;
        private Bitmap painting;
        private LinearGradient sky;

        ToneSample(Activity activity, int tone, boolean wide) {
            super(activity);
            this.palette = SelenisTheme.resolve(tone);
            this.wide = wide;
            fallback = palette.tintedIcon(activity, R.drawable.selenis_crescent_light, palette.pineAccent, 32);
            unit = activity.getResources().getDisplayMetrics().density;
            setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        }

        void select(boolean selected, int accent) {
            if (active == selected && ring == accent) return;
            active = selected;
            ring = accent;
            invalidate();
        }

        void show(Bitmap bitmap) {
            painting = bitmap;
            updateCrop();
            invalidate();
        }

        private void updateCrop() {
            if (painting == null || bounds.isEmpty()) return;
            int w = painting.getWidth(), h = painting.getHeight();
            float aspect = bounds.width() / bounds.height();
            int cropW = Math.max(1, Math.min(w, Math.round(h * aspect)));
            int cropH = Math.max(1, Math.min(h, Math.round(w / aspect)));
            int left = Math.max(0, Math.min(w - cropW, (w - cropW) / 2));
            int top = Math.max(0, Math.min(h - cropH, (h - cropH) / 2));
            source.set(left, top, left + cropW, top + cropH);
        }

        @Override protected void onSizeChanged(int w, int h, int oldW, int oldH) {
            if (w <= 0 || h <= 0) return;
            float inset = unit * 3.5f;
            outline.set(unit, unit, w - unit, h - unit);
            bounds.set(inset, inset, w - inset, h - inset);
            updateCrop();
            edge.reset();
            edge.addRoundRect(bounds, unit * 11, unit * 11, Path.Direction.CW);
            sky = new LinearGradient(0, 0, w, h, palette.surfaceElevated,
                    palette.canvasBottom, Shader.TileMode.CLAMP);
            int size = Math.min(w, h);
            int x = (w - size) / 2, y = (h - size) / 2;
            if (fallback != null) fallback.setBounds(x, y, x + size, y + size);
        }

        @Override protected void onDraw(Canvas canvas) {
            int saved = canvas.save();
            canvas.clipPath(edge);
            paint.setStyle(Paint.Style.FILL);
            paint.setAlpha(255);
            if (painting != null && !source.isEmpty()) {
                canvas.drawBitmap(painting, source, bounds, paint);
            } else {
                drawSwatch(canvas);
            }
            canvas.restoreToCount(saved);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(Math.max(1, .6f * unit));
            paint.setColor(SelenisTheme.blendAlpha(palette.textTertiary, .4f));
            canvas.drawPath(edge, paint);
            if (!active) return;
            paint.setStrokeWidth(1.8f * unit);
            paint.setColor(ring);
            canvas.drawRoundRect(outline, unit * 13.5f, unit * 13.5f, paint);
            // Also identify the selection without relying on color alone.
            if (bounds.width() < 43 * unit) return;
            float x = bounds.left + 12 * unit, y = bounds.top + 12 * unit;
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(palette.pineAccent);
            canvas.drawCircle(x, y, 7.2f * unit, paint);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeWidth(1.45f * unit);
            paint.setColor(palette.canvasBottom);
            canvas.drawLine(x - 3 * unit, y, x - unit, y + 2 * unit, paint);
            canvas.drawLine(x - unit, y + 2 * unit, x + 3 * unit, y - 2 * unit, paint);
        }

        private void drawSwatch(Canvas canvas) {
            paint.setShader(sky);
            canvas.drawRect(bounds, paint);
            paint.setShader(null);
            if (fallback != null) fallback.draw(canvas);
        }
    }
}
