// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.app.Activity;
import android.app.Dialog;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.graphics.RectF;
import android.graphics.drawable.GradientDrawable;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.accessibility.AccessibilityNodeInfo;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import org.selenis.player.LibraryNavigation.Target;

import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.List;
import java.util.Locale;

import static android.view.ViewGroup.LayoutParams.MATCH_PARENT;
import static android.view.ViewGroup.LayoutParams.WRAP_CONTENT;

/** Authorized folders in launcher order. Directory access stays with the launcher. */
final class LibraryDialog {
    interface Actions {
        List<LauncherActivity.RecentEntry> getRecentEntries();
        Bitmap getLibraryCover(String tree);
        String getActiveTree();
        void onSelectRecent(LauncherActivity.RecentEntry entry, Target target);
        void onRemoveRecent(LauncherActivity.RecentEntry entry);
        void onPickNewFolder();
        void collapseCard();
        boolean showingPanel(View panel);
        void onTrackDialog(Dialog dialog);
    }

    private static final Typeface MEDIUM = Typeface.create("sans-serif-medium", Typeface.NORMAL);
    private static final View.AccessibilityDelegate BUTTON_ROLE = new View.AccessibilityDelegate() {
        @Override public void onInitializeAccessibilityNodeInfo(View host, AccessibilityNodeInfo info) {
            super.onInitializeAccessibilityNodeInfo(host, info);
            info.setClassName(android.widget.Button.class.getName());
        }
    };
    private final Activity activity;
    private final LinearLayout card;
    private final SelenisTheme theme;
    private final Actions actions;
    private final SimpleDateFormat date = new SimpleDateFormat("yyyy.MM.dd", Locale.ROOT);
    private final TextView count;
    private final TextView edit;
    private boolean editing;
    private final LinearLayout shelf;
    private final LinearLayout footer;
    private final View add;
    private final int contentWidth;
    private final boolean compact;
    private final float fontScale;

    static LinearLayout content(Activity activity, SelenisTheme theme, Actions actions, int width) {
        return new LibraryDialog(activity, theme, actions, width).card;
    }

    private LibraryDialog(Activity activity, SelenisTheme theme, Actions actions, int width) {
        this.activity = activity;
        this.theme = theme;
        this.actions = actions;
        List<LauncherActivity.RecentEntry> entries = actions.getRecentEntries();
        fontScale = activity.getResources().getConfiguration().fontScale;
        compact = activity.getResources().getDisplayMetrics().heightPixels < dp(520);
        int inset = dp(compact || width < dp(360) ? 14 : 18);
        contentWidth = width - 2 * inset;
        card = column();
        card.setAccessibilityPaneTitle("游戏库");
        card.setPadding(inset, dp(compact ? 9 : 12), inset, dp(compact ? 14 : 18));
        count = label("", 12.5f, theme.textSecondary, false);
        count.setSingleLine(true);
        count.setEllipsize(TextUtils.TruncateAt.END);
        count.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        edit = label("整理", 14, theme.pineAccent, true);
        edit.setGravity(Gravity.CENTER);
        edit.setAccessibilityDelegate(BUTTON_ROLE);
        edit.setMinWidth(dp(56));
        edit.setPaddingRelative(dp(7), 0, dp(7), 0);
        edit.setFocusable(true);
        edit.setBackground(theme.selectableRowBackground(activity, 16, false));
        edit.setOnClickListener(v -> {
            editing = !editing;
            populate(actions.getRecentEntries());
        });
        card.addView(header(), new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));

        ScrollView scroll = new ScrollView(activity);
        scroll.setVerticalScrollBarEnabled(true);
        scroll.setOverScrollMode(View.OVER_SCROLL_IF_CONTENT_SCROLLS);
        shelf = column();
        scroll.addView(shelf, new FrameLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        LinearLayout.LayoutParams scrollParams = new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT, 1f);
        scrollParams.topMargin = dp(compact ? 4 : 10);
        scrollParams.bottomMargin = dp(compact ? 8 : 16);
        card.addView(scroll, scrollParams);

        View divider = new View(activity);
        divider.setBackgroundColor(theme.divider);
        card.addView(divider, new LinearLayout.LayoutParams(MATCH_PARENT, Math.max(1, dp(.7f))));
        footer = row();
        footer.setPadding(0, dp(compact ? 8 : 14), 0, 0);
        add = addButton();
        footer.addView(add, new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        card.addView(footer, new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));

        populate(entries);
    }

    private int dp(float value) { return SelenisTheme.dp(activity, value); }

    private LinearLayout column() {
        LinearLayout layout = new LinearLayout(activity);
        layout.setOrientation(LinearLayout.VERTICAL);
        return layout;
    }

    private LinearLayout row() {
        LinearLayout layout = new LinearLayout(activity);
        layout.setOrientation(LinearLayout.HORIZONTAL);
        layout.setGravity(Gravity.CENTER_VERTICAL);
        layout.setBaselineAligned(false);
        return layout;
    }

    private TextView label(String value, float size, int color, boolean medium) {
        TextView view = new TextView(activity);
        view.setText(value);
        view.setTextColor(color);
        view.setTextSize(size);
        view.setIncludeFontPadding(false);
        if (medium) view.setTypeface(MEDIUM);
        return view;
    }

    private LinearLayout header() {
        LinearLayout header = row();
        header.setPaddingRelative(dp(6), 0, 0, 0);
        TextView title = label("游戏库", compact ? 19 : 21, theme.textPrimary, true);
        title.setAccessibilityHeading(true);
        title.setSingleLine(true);
        header.addView(title, new LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT));
        LinearLayout.LayoutParams countParams = new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f);
        countParams.setMarginStart(dp(12));
        countParams.topMargin = dp(2);
        header.addView(count, countParams);

        LinearLayout.LayoutParams toggle = new LinearLayout.LayoutParams(WRAP_CONTENT, dp(48));
        toggle.setMarginEnd(dp(6));
        header.addView(edit, toggle);
        ImageView close = theme.collapseControl(activity, actions::collapseCard);
        header.addView(close, new LinearLayout.LayoutParams(dp(48), dp(48)));
        return header;
    }

    private void populate(List<LauncherActivity.RecentEntry> entries) {
        shelf.removeAllViews();
        if (entries.isEmpty()) editing = false;
        edit.setVisibility(entries.isEmpty() ? View.GONE : View.VISIBLE);
        edit.setText(editing ? "完成" : "整理");
        count.setText(entries.isEmpty() ? "" : entries.size() + " 部作品");
        footer.setGravity(entries.isEmpty() ? Gravity.CENTER : Gravity.CENTER_VERTICAL);
        if (entries.isEmpty()) {
            TextView empty = label("还没有添加作品", 16, theme.textPrimary, true);
            empty.setGravity(Gravity.CENTER);
            empty.setCompoundDrawablesRelative(null,
                    theme.tintedIcon(activity, R.drawable.ic_library, theme.pineAccent, 34), null, null);
            empty.setCompoundDrawablePadding(dp(12));
            empty.setPadding(0, dp(compact ? 12 : 34), 0, dp(7));
            shelf.addView(empty);
            TextView help = label("选择游戏所在的文件夹，授权后即可加入游戏库。", 13, theme.textSecondary, false);
            help.setGravity(Gravity.CENTER);
            help.setPadding(dp(14), 0, dp(14), dp(compact ? 12 : 34));
            shelf.addView(help);
            return;
        }

        String active = actions.getActiveTree();
        for (int i = 0; i < entries.size(); i++) {
            LinearLayout.LayoutParams rowParams = new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT);
            if (i > 0) rowParams.topMargin = dp(compact ? 6 : 9);
            shelf.addView(entry(entries.get(i), active), rowParams);
        }
    }

    private View entry(LauncherActivity.RecentEntry entry, String activeTree) {
        boolean active = entry.uri.equals(activeTree);
        Bitmap bitmap = actions.getLibraryCover(entry.uri);
        boolean hasCover = bitmap != null && !bitmap.isRecycled();
        String name = TextUtils.isEmpty(entry.name) || entry.uri.equals(entry.name) ? "未命名作品" : entry.name;
        String stamp = entry.lastUsed > 0 ? date.format(new Date(entry.lastUsed)) : "";
        String status = active ? "当前作品" : stamp.isEmpty() ? "" : "最近使用  " + stamp;

        boolean stacked = !editing && contentWidth < dp((hasCover ? 302 : 263) * Math.max(1f, fontScale));
        LinearLayout tile = stacked ? column() : row();
        if (stacked) tile.setPaddingRelative(0, 0, 0, dp(8));
        tile.setBackground(active
                ? theme.tintedBannerBackground(activity, 16,
                        SelenisTheme.blendAlpha(theme.readySoftBg, .70f), theme.readyRim)
                : theme.tintedBannerBackground(activity, 16,
                        SelenisTheme.blendAlpha(theme.surfaceRecessed, .48f), theme.divider));
        LinearLayout body = row();
        body.setSelected(active);
        body.setFocusable(true);
        body.setAccessibilityDelegate(BUTTON_ROLE);
        body.setBackground(theme.selectableRowBackground(activity, 16, false));
        if (!editing) {
            SelenisTheme.attachPressScale(body, theme.effectMode);
            body.setContentDescription((active ? "返回当前作品 · " : "切换到 · ") + name
                    + (status.isEmpty() ? "" : "，" + status));
            body.setTooltipText(name);
            body.setOnClickListener(v -> choose(entry, Target.SELECT));
        } else {
            body.setContentDescription(name);
            body.setFocusable(false);
        }

        int artHeight = dp(compact || contentWidth < dp(308) ? 40 : 48);
        int inset = dp(compact ? 9 : 11);
        body.setPaddingRelative(inset, inset, dp(4), inset);
        View artwork;
        if (hasCover) {
            ImageView image = new ImageView(activity);
            GradientDrawable shape = new GradientDrawable();
            shape.setCornerRadius(dp(11));
            shape.setColor(theme.surfaceRecessed);
            image.setBackground(shape);
            image.setClipToOutline(true);
            image.setScaleType(ImageView.ScaleType.CENTER_CROP);
            image.setImageBitmap(bitmap);
            artwork = image;
        } else {
            artwork = new Monogram(activity, theme, name);
        }
        artwork.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        int artWidth = hasCover ? Math.round(artHeight * 16f / 9f) : artHeight;
        body.addView(artwork, new LinearLayout.LayoutParams(artWidth, artHeight));

        LinearLayout details = column();
        TextView title = label(name, 15.5f, theme.textPrimary, true);
        title.setMaxLines(2);
        title.setEllipsize(TextUtils.TruncateAt.END);
        title.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        details.addView(title, new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        if (!status.isEmpty()) {
            TextView meta = label(status, 12, active ? theme.readyAccent : theme.textSecondary, false);
            meta.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
            meta.setMaxLines(2);
            meta.setEllipsize(TextUtils.TruncateAt.END);
            meta.setGravity(Gravity.CENTER_VERTICAL);
            if (active) {
                meta.setCompoundDrawablesRelative(theme.tintedIcon(activity, R.drawable.ic_check,
                        theme.readyAccent, 14), null, null, null);
                meta.setCompoundDrawablePadding(dp(4));
            }
            meta.setPadding(0, dp(5), 0, 0);
            details.addView(meta, new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));
        }
        LinearLayout.LayoutParams text = new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f);
        text.setMarginStart(dp(9));
        body.addView(details, text);
        tile.addView(body, stacked ? new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT)
                : new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f));
        LinearLayout actionsRow = row();
        actionsRow.setPaddingRelative(dp(stacked ? 9 : 2), 0, dp(9), 0);
        tile.addView(actionsRow, new LinearLayout.LayoutParams(stacked ? MATCH_PARENT : WRAP_CONTENT, WRAP_CONTENT));
        if (!editing) {
            TextView saves = itemButton("存档", "管理存档 · " + name, false);
            saves.setOnClickListener(v -> choose(entry, Target.SAVES));
            actionsRow.addView(saves, actionSize(stacked));
            TextView play = itemButton("进入", "进入游戏 · " + name, true);
            play.setOnClickListener(v -> choose(entry, Target.PLAY));
            LinearLayout.LayoutParams launch = actionSize(stacked);
            launch.setMarginStart(dp(5));
            actionsRow.addView(play, launch);
        } else {
            TextView remove = itemButton("移出", "移出游戏库 · " + name, false);
            remove.setTextColor(theme.warnAccent);
            remove.setOnClickListener(v -> {
                boolean restoreFocus = v.hasFocus() && !v.isInTouchMode();
                SaveManagerDialog.showGlassConfirmDialog(activity, theme, R.drawable.ic_library,
                        theme.warnAccent, theme.warnSoftBg, theme.warnRim, "移出游戏库？",
                        "将移出「" + name + "」。游戏文件和存档都会保留。", "移出", "取消",
                        () -> {
                            if (!actions.showingPanel(card) || !editing) return;
                            actions.onRemoveRecent(entry);
                            populate(actions.getRecentEntries());
                            if (restoreFocus) {
                                View focus = edit.getVisibility() == View.VISIBLE ? edit : add;
                                focus.requestFocus();
                            }
                        }, null, actions::onTrackDialog);
            });
            actionsRow.addView(remove, actionSize(false));
        }
        return tile;
    }

    private LinearLayout.LayoutParams actionSize(boolean stacked) {
        return new LinearLayout.LayoutParams(stacked ? 0 : WRAP_CONTENT,
                WRAP_CONTENT, stacked ? 1f : 0f);
    }

    private TextView itemButton(String caption, String description, boolean primary) {
        TextView button = label(caption, 14, primary ? theme.ctaText : theme.pineAccent, true);
        button.setContentDescription(description);
        button.setAccessibilityDelegate(BUTTON_ROLE);
        button.setGravity(Gravity.CENTER);
        button.setMinWidth(dp(primary ? 63 : 54));
        button.setMinHeight(dp(48));
        button.setPadding(dp(8), dp(5), dp(8), dp(5));
        button.setFocusable(true);
        button.setBackground(primary ? theme.primaryButtonBackground(activity, true)
                : theme.selectableRowBackground(activity, 14, false));
        SelenisTheme.attachPressScale(button, theme.effectMode);
        return button;
    }

    private void choose(LauncherActivity.RecentEntry entry, Target target) {
        if (editing || !actions.showingPanel(card)) return;
        actions.onSelectRecent(entry, target);
    }

    private View addButton() {
        FrameLayout button = new FrameLayout(activity);
        button.setFocusable(true);
        button.setAccessibilityDelegate(BUTTON_ROLE);
        button.setBackground(theme.primaryButtonBackground(activity, true));
        button.setMinimumHeight(dp(48));
        button.setPadding(dp(18), dp(10), dp(18), dp(10));
        SelenisTheme.attachPressScale(button, theme.effectMode);
        TextView text = label("添加游戏文件夹", 14, theme.ctaText, true);
        text.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        text.setGravity(Gravity.CENTER);
        text.setCompoundDrawablesRelative(theme.tintedIcon(activity, R.drawable.ic_folder, theme.ctaText, 21),
                null, null, null);
        text.setCompoundDrawablePadding(dp(8));
        button.addView(text, new FrameLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT, Gravity.CENTER));
        button.setContentDescription("添加游戏文件夹");
        // Keep the list and its scroll position if the system chooser is cancelled.
        button.setOnClickListener(v -> actions.onPickNewFolder());
        return button;
    }

    /** Based on the display name alone. Moving or reordering a game cannot change its mark. */
    static final class TitleMark {
        static String letter(String name) {
            if (name != null) {
                for (int pos = 0; pos < name.length();) {
                    int c = name.codePointAt(pos);
                    if (Character.isLetterOrDigit(c)) {
                        return new String(Character.toChars(Character.toUpperCase(c)));
                    }
                    pos += Character.charCount(c);
                }
            }
            return "✦";
        }

        static int swatch(String name) {
            return (name == null ? 0 : name.hashCode() & 0x7fffffff) % 6;
        }
    }

    /** A small bookplate replaces generic scene art. No I/O, thumbnails or state tied to list order. */
    private static final class Monogram extends View {
        private static final int[] LIGHT = {
                0xFF3A6187, 0xFF61549D, 0xFF376C68, 0xFF925477, 0xFF886138, 0xFF495FA3
        };
        private static final int[] DARK = {
                0xFFACDBFF, 0xFFD4BBFF, 0xFF9BE4D4, 0xFFF0BBCF, 0xFFF4D098, 0xFFB9CFFF
        };
        private final Paint ink = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        private final RectF orbit = new RectF();
        private final String letter;
        private final int accent;
        private final float stroke;
        private float baseline;

        Monogram(Activity activity, SelenisTheme theme, String name) {
            super(activity);
            letter = TitleMark.letter(name);
            int n = TitleMark.swatch(name);
            accent = theme.dark ? DARK[n] : LIGHT[n];
            stroke = Math.max(1f, activity.getResources().getDisplayMetrics().density * .8f);
            GradientDrawable plate = new GradientDrawable(GradientDrawable.Orientation.TL_BR,
                    new int[]{SelenisTheme.withAlpha(accent, theme.dark ? 47 : 34),
                              SelenisTheme.withAlpha(accent, theme.dark ? 18 : 12)});
            plate.setCornerRadius(SelenisTheme.dp(activity, 13));
            plate.setStroke(1, SelenisTheme.withAlpha(accent, 46));
            setBackground(plate);
            setClipToOutline(true);
            ink.setTextAlign(Paint.Align.CENTER);
            ink.setTypeface(Typeface.create("serif", Typeface.NORMAL));
            ink.setStrokeCap(Paint.Cap.ROUND);
            ink.setStrokeWidth(stroke);
        }

        @Override protected void onSizeChanged(int w, int h, int oldWidth, int oldHeight) {
            super.onSizeChanged(w, h, oldWidth, oldHeight);
            ink.setTextSize(Math.max(1, h * .47f));
            android.graphics.Rect glyph = new android.graphics.Rect();
            ink.getTextBounds(letter, 0, letter.length(), glyph);
            baseline = (h - glyph.top - glyph.bottom) * .5f;
            orbit.set(w * .31f, h * .30f, w * 1.23f, h * 1.22f);
        }

        @Override protected void onDraw(Canvas canvas) {
            float w = getWidth(), h = getHeight();
            ink.setStyle(Paint.Style.STROKE);
            ink.setColor(SelenisTheme.withAlpha(accent, 71));
            canvas.drawArc(orbit, 170, 41, false, ink);
            canvas.drawArc(orbit, 267, 46, false, ink);
            ink.setStyle(Paint.Style.FILL);
            ink.setColor(accent);
            canvas.drawText(letter, w * .5f, baseline, ink);
            canvas.drawCircle(w * .78f, h * .3f, stroke * 1.7f, ink);
        }
    }
}
