// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.Manifest;
import android.app.Activity;
import android.app.Dialog;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.UriPermission;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.Outline;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewOutlineProvider;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;
import com.tyranor.runtime.selenis.GameInspection;
import com.tyranor.runtime.selenis.SelenisHost;
import com.tyranor.runtime.selenis.SelenisPlayerActivity;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Immersive 16:9 frosted-glass launcher stage for Selenis ("素月").
 * Supports nocturnal & daylight ivory light themes, performance-tiered ambient
 * moonlight particles (完整 / 淡化 / 极简), isolated vs official save modes with
 * strictly manual save import/export, and kernel-authoritative nativeInspect gating.
 */
public final class LauncherActivity extends Activity implements SettingsDialog.Host, SaveManagerDialog.Actions {
    private static final int PICK_TREE = 20;
    private static final int PICK_IMPORT_FOLDER = 21;
    private static final int PICK_EXPORT_FOLDER = 22;
    private static final int REQ_ALL_FILES_ACCESS = 23;
    private static final int REQ_LEGACY_STORAGE = 24;
    private static final int MAX_RECENT = 8;

    static final String KEY_TREE = "tree";
    static final String KEY_NAME = "name";
    static final String KEY_EXTERNAL_SERICA = "external_serica";
    static final String KEY_DEBUG = "debug";
    static final String KEY_TONE = "stage_tone";
    static final String KEY_EFFECT_MODE = "effect_mode";
    static final String KEY_SAVE_MODE = "save_mode";
    static final String KEY_ORIENTATION = "screen_orientation";
    static final String KEY_BACK_CONFIRM = "back_confirm";
    static final String KEY_BACK_ACTION = "back_action";
    static final String KEY_PC_TOUCH_COMPAT = "pc_touch_compat";
    private static final String KEY_RECENT = "recent_games";
    private static final String STATE_REOPEN_SETTINGS = "reopen_settings";
    private static final String STATE_SETTINGS_SCROLL_Y = "settings_scroll_y";

    private final ExecutorService io = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "SelenisStageLoader");
        t.setDaemon(true);
        return t;
    });
    private final AtomicInteger probeGeneration = new AtomicInteger();

    private SharedPreferences preferences;
    private SelenisTheme theme;
    private boolean sericaBundled;
    private boolean landscape;
    private boolean skipNextResumeRefresh;
    private boolean probeInFlight;
    private boolean launchingPlayer;
    private boolean reopenSettingsOnRecreate;
    private int reopenSettingsScrollY;
    private Dialog activeSettingsDialog;
    private Dialog activeLibraryDialog;
    private Dialog activeInspectionDialog;
    private Dialog activeSaveManagerDialog;

    private final List<Dialog> trackedDialogs = new ArrayList<>();
    private GameInspection activeInspection;
    private String inspectedTreeUri;
    private SaveManager.SaveSummary isolatedSaveSummary = SaveManager.SaveSummary.empty();
    private SaveManager.SaveSummary gameOfficialSaveSummary = SaveManager.SaveSummary.empty();
    private boolean stageShowingCover;

    private StageBackdrop.AmbientBackdropView ambientBackdrop;
    private StageBackdrop.HeroStageArtworkView heroArtwork;
    private LinearLayout centerShell;
    private LinearLayout stageColumn;
    private FrameLayout stageFrame;
    private FrameLayout coverContainer;
    private LinearLayout landscapeDock;
    private LinearLayout landscapeTitleCol;
    private ImageView topBarWordmark;
    private LinearLayout settingsBtn;
    private TextView settingsBtnLabel;
    private boolean topBarCompactPills;
    private int lastInsetLeft;
    private int lastInsetTop;
    private int lastInsetRight;
    private int lastInsetBottom;
    private int lastRootW = -1;
    private int lastRootH = -1;

    private LinearLayout statusPill;
    private View statusDot;
    private TextView statusPillText;
    private ImageView statusPillChevron;
    private TextView heroTitle;
    private TextView heroSubtitle;

    private LinearLayout primaryButton;
    private ImageView primaryIcon;
    private TextView primaryLabel;
    private LinearLayout secondaryButton;
    private LinearLayout savePill;
    private View savePillDot;
    private TextView savePillLabel;
    private LinearLayout libraryPill;
    private TextView libraryPillLabel;

    static final class RecentEntry {
        final String uri;
        final String name;
        final long lastUsed;

        RecentEntry(String uri, String name, long lastUsed) {
            this.uri = uri;
            this.name = name;
            this.lastUsed = lastUsed;
        }
    }

    private static final class StageProbe {
        final String treeUri;
        final GameInspection inspection;
        final SaveManager.SaveSummary isolatedSaves;
        final SaveManager.SaveSummary officialSaves;
        final Bitmap cover;
        final Bitmap ambient;
        final boolean coverFromSave;
        final boolean coverFromFolder;

        StageProbe(String treeUri, GameInspection inspection,
                   SaveManager.SaveSummary isolatedSaves, SaveManager.SaveSummary officialSaves,
                   Bitmap cover, Bitmap ambient, boolean coverFromSave, boolean coverFromFolder) {
            this.treeUri = treeUri;
            this.inspection = inspection;
            this.isolatedSaves = isolatedSaves;
            this.officialSaves = officialSaves;
            this.cover = cover;
            this.ambient = ambient;
            this.coverFromSave = coverFromSave;
            this.coverFromFolder = coverFromFolder;
        }
    }

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        preferences = getSharedPreferences("player", MODE_PRIVATE);
        int tone = preferences.getInt(KEY_TONE, SelenisTheme.TONE_PINE_NIGHT);
        int effectMode = preferences.getInt(KEY_EFFECT_MODE, SelenisTheme.EFFECT_FULL);
        theme = SelenisTheme.resolve(tone, effectMode);
        sericaBundled = hasBundledSerica();
        seedRecentFromLegacy();

        getWindow().setBackgroundDrawable(new ColorDrawable(theme.canvasBottom));

        Rect winBounds = currentWindowBounds();
        int screenW = winBounds.width();
        int screenH = winBounds.height();
        landscape = screenW > screenH;

        FrameLayout root = new FrameLayout(this);
        ambientBackdrop = new StageBackdrop.AmbientBackdropView(this, theme);
        root.addView(ambientBackdrop, new FrameLayout.LayoutParams(-1, -1));

        centerShell = new LinearLayout(this);
        centerShell.setOrientation(LinearLayout.VERTICAL);
        centerShell.setGravity(Gravity.CENTER);
        centerShell.setClipChildren(false);
        centerShell.setClipToPadding(false);
        int basePadH = dp(landscape ? 36 : 20);
        int basePadV = dp(landscape ? 22 : 24);
        centerShell.setPadding(basePadH, basePadV, basePadH, basePadV);

        // Single strictly aligned column locking TopBar left/right == StageCard left/right
        stageColumn = new LinearLayout(this);
        stageColumn.setOrientation(LinearLayout.VERTICAL);
        stageColumn.setGravity(Gravity.CENTER_HORIZONTAL);
        stageColumn.setClipChildren(false);
        stageColumn.setClipToPadding(false);

        View topBar = buildTopBar();
        stageColumn.addView(topBar, new LinearLayout.LayoutParams(-1, -2));

        stageFrame = landscape ? buildLandscapeStageCard() : buildPortraitStageCard();
        LinearLayout.LayoutParams stageLp = new LinearLayout.LayoutParams(-1, -2);
        stageLp.topMargin = dp(landscape ? 18 : 20);
        stageColumn.addView(stageFrame, stageLp);

        if (!landscape) {
            TextView colophon = new TextView(this);
            colophon.setText("SELENIS  ·  素月");
            colophon.setTextColor(SelenisTheme.blendAlpha(theme.textTertiary, theme.dark ? 0.56f : 0.72f));
            colophon.setTextSize(10.5f);
            colophon.setLetterSpacing(0.22f);
            colophon.setGravity(Gravity.CENTER);
            LinearLayout.LayoutParams colLp = new LinearLayout.LayoutParams(-2, -2);
            colLp.topMargin = dp(20);
            stageColumn.addView(colophon, colLp);
        }

        centerShell.addView(stageColumn, new LinearLayout.LayoutParams(-2, -2));
        root.addView(centerShell, new FrameLayout.LayoutParams(-1, -1));

        applyStageGeometry(screenW, screenH, 0, 0, 0, 0);

        root.setOnApplyWindowInsetsListener((v, insets) -> {
            int top, bottom, left, right;
            if (Build.VERSION.SDK_INT >= 30) {
                android.graphics.Insets bars = insets.getInsets(
                        WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
                top = bars.top;
                bottom = bars.bottom;
                left = bars.left;
                right = bars.right;
            } else {
                Rect legacy = readLegacySystemWindowInsets(insets);
                top = legacy.top;
                bottom = legacy.bottom;
                left = legacy.left;
                right = legacy.right;
            }
            lastInsetLeft = left;
            lastInsetTop = top;
            lastInsetRight = right;
            lastInsetBottom = bottom;
            Rect bounds = currentWindowBounds();
            int winW = v.getWidth() > 0 ? v.getWidth() : bounds.width();
            int winH = v.getHeight() > 0 ? v.getHeight() : bounds.height();
            lastRootW = winW;
            lastRootH = winH;
            applyStageGeometry(winW, winH, left, top, right, bottom);
            return insets;
        });
        root.addOnLayoutChangeListener((v, l, t, r, b, oldL, oldT, oldR, oldB) -> {
            int w = r - l;
            int h = b - t;
            if (w > 0 && h > 0 && (w != lastRootW || h != lastRootH)) {
                lastRootW = w;
                lastRootH = h;
                v.post(() -> {
                    if (!isFinishing() && !isDestroyed()) {
                        applyStageGeometry(w, h, lastInsetLeft, lastInsetTop, lastInsetRight, lastInsetBottom);
                    }
                });
            }
        });

        setContentView(root);
        configureWindowBars();
        skipNextResumeRefresh = true;
        refreshStageUi();
        if (state == null) {
            animateEntrance(topBar, stageFrame);
        } else if (state.getBoolean(STATE_REOPEN_SETTINGS, false)) {
            int savedScrollY = state.getInt(STATE_SETTINGS_SCROLL_Y, 0);
            root.post(() -> {
                if (!isFinishing() && !isDestroyed()) {
                    openSettings(false, savedScrollY);
                }
            });
        }
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        if (reopenSettingsOnRecreate) {
            outState.putBoolean(STATE_REOPEN_SETTINGS, true);
            outState.putInt(STATE_SETTINGS_SCROLL_Y, reopenSettingsScrollY);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        launchingPlayer = false;
        if (ambientBackdrop != null) {
            ambientBackdrop.setAnimationActive(true);
        }
        if (skipNextResumeRefresh) {
            skipNextResumeRefresh = false;
            return;
        }
        refreshStageUi();
    }

    @Override
    protected void onPause() {
        if (ambientBackdrop != null) {
            ambientBackdrop.setAnimationActive(false);
        }
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        if (ambientBackdrop != null) {
            ambientBackdrop.setAnimationActive(false);
        }
        probeGeneration.incrementAndGet();
        io.shutdownNow();
        for (Dialog d : new ArrayList<>(trackedDialogs)) {
            try {
                if (d != null && d.isShowing()) d.dismiss();
            } catch (RuntimeException error) {
                LauncherWarning.LAUNCHER_DISMISS.report(error);
            }
        }
        trackedDialogs.clear();
        activeSettingsDialog = null;
        activeLibraryDialog = null;
        activeInspectionDialog = null;
        activeSaveManagerDialog = null;
        super.onDestroy();
    }

    private Rect currentWindowBounds() {
        if (Build.VERSION.SDK_INT >= 30) {
            try {
                return new Rect(getWindowManager().getCurrentWindowMetrics().getBounds());
            } catch (RuntimeException error) {
                LauncherWarning.WINDOW_BOUNDS.report(error);
            }
        }
        return new Rect(0, 0,
                getResources().getDisplayMetrics().widthPixels,
                getResources().getDisplayMetrics().heightPixels);
    }

    static final class LandscapeStageMetrics {
        final boolean compactHeight;
        final boolean compactTopBarPills;
        final int padH;
        final int padTop;
        final int padBottom;
        final int topBarHeight;
        final int topBarGap;
        final int cardW;
        final int cardH;
        final int availW;
        final int availH;

        LandscapeStageMetrics(boolean compactHeight, boolean compactTopBarPills,
                              int padH, int padTop, int padBottom,
                              int topBarHeight, int topBarGap,
                              int cardW, int cardH, int availW, int availH) {
            this.compactHeight = compactHeight;
            this.compactTopBarPills = compactTopBarPills;
            this.padH = padH;
            this.padTop = padTop;
            this.padBottom = padBottom;
            this.topBarHeight = topBarHeight;
            this.topBarGap = topBarGap;
            this.cardW = cardW;
            this.cardH = cardH;
            this.availW = availW;
            this.availH = availH;
        }
    }

    private static int dpPx(float density, float dp) {
        return Math.round(dp * density);
    }

    static LandscapeStageMetrics computeLandscapeMetrics(
            int winW, int winH,
            int insetLeft, int insetTop, int insetRight, int insetBottom,
            float density) {
        int safeW = Math.max(1, winW - Math.max(0, insetLeft) - Math.max(0, insetRight));
        int safeH = Math.max(1, winH - Math.max(0, insetTop) - Math.max(0, insetBottom));

        // Compact height covers 20:9 / 19.5:9 / 16:9 landscape phones and short multi-window panes.
        boolean compactHeight = safeH < dpPx(density, 460f);

        int padH = dpPx(density, compactHeight ? 24f : 36f);
        int padTop = dpPx(density, compactHeight ? 10f : 22f);
        int padBottom = dpPx(density, compactHeight ? 12f : 22f);
        int topBarH = dpPx(density, compactHeight ? 38f : 40f);
        int topBarGap = dpPx(density, compactHeight ? 10f : 18f);

        int availW = Math.max(1, safeW - padH * 2);
        int availH = Math.max(1, safeH - padTop - padBottom);
        int headerReserve = topBarH + topBarGap;
        // Strict invariant: cardH never exceeds availH - headerReserve so the card bottom never clips.
        int maxCardH = Math.max(1, availH - headerReserve);

        int cardW;
        int cardH;
        if (compactHeight) {
            // Wide cinema-stage proportion on landscape phones (up to 2.75:1, capped at 760dp) so the
            // TopBar pills and bottom dock keep ample horizontal breathing room instead of collapsing.
            cardH = Math.min(maxCardH, dpPx(density, 320f));
            int wideTargetW = Math.round(cardH * 2.75f);
            cardW = Math.min(availW, Math.min(dpPx(density, 760f), wideTargetW));
            int maxHForWidth = Math.max(1, Math.round(cardW * 9f / 16f));
            if (cardH > maxHForWidth) {
                cardH = Math.min(maxCardH, Math.max(dpPx(density, 150f), maxHForWidth));
            }
        } else {
            // Spacious landscape (tablets / desktops): preserve classic 16:9 showcase card up to 920dp.
            cardW = Math.min(availW, dpPx(density, 920f));
            cardH = Math.round(cardW * 9f / 16f);
            if (cardH > maxCardH) {
                cardH = maxCardH;
                cardW = Math.min(availW, Math.round(cardH * 16f / 9f));
            }
        }

        boolean compactTopBarPills = cardW < dpPx(density, 520f);
        return new LandscapeStageMetrics(
                compactHeight, compactTopBarPills,
                padH, padTop, padBottom, topBarH, topBarGap,
                cardW, cardH, availW, availH);
    }

    private void applyStageGeometry(int winW, int winH, int insetLeft, int insetTop, int insetRight, int insetBottom) {
        if (winW <= 0 || winH <= 0) return;
        int left = Math.max(0, insetLeft);
        int top = Math.max(0, insetTop);
        int right = Math.max(0, insetRight);
        int bottom = Math.max(0, insetBottom);
        if (landscape) {
            float density = getResources().getDisplayMetrics().density;
            LandscapeStageMetrics m = computeLandscapeMetrics(winW, winH, left, top, right, bottom, density);
            centerShell.setPadding(m.padH + left, m.padTop + top, m.padH + right, m.padBottom + bottom);

            ViewGroup.LayoutParams colLp = stageColumn.getLayoutParams();
            colLp.width = m.cardW;
            stageColumn.setLayoutParams(colLp);

            LinearLayout.LayoutParams cardLp = (LinearLayout.LayoutParams) stageFrame.getLayoutParams();
            cardLp.width = m.cardW;
            cardLp.height = m.cardH;
            cardLp.topMargin = m.topBarGap;
            stageFrame.setLayoutParams(cardLp);

            applyLandscapeChromeDensity(m);
        } else {
            int basePadH = dp(20);
            int basePadV = dp(24);
            centerShell.setPadding(basePadH + left, basePadV + top, basePadH + right, basePadV + bottom);
            int availW = winW - (basePadH * 2 + left + right);
            int availH = winH - (basePadV * 2 + top + bottom);
            if (availW <= 0 || availH <= 0) return;
            int targetW = Math.min(availW, dp(460));
            int idealCoverH = Math.round(targetW * 9f / 16f);
            int coverH = Math.min(idealCoverH, Math.max(dp(150), Math.round(availH * 0.42f)));
            ViewGroup.LayoutParams colLp = stageColumn.getLayoutParams();
            colLp.width = targetW;
            stageColumn.setLayoutParams(colLp);

            ViewGroup.LayoutParams cardLp = stageFrame.getLayoutParams();
            cardLp.width = targetW;
            cardLp.height = ViewGroup.LayoutParams.WRAP_CONTENT;
            stageFrame.setLayoutParams(cardLp);

            if (coverContainer != null) {
                ViewGroup.LayoutParams covLp = coverContainer.getLayoutParams();
                covLp.width = ViewGroup.LayoutParams.MATCH_PARENT;
                covLp.height = coverH;
                coverContainer.setLayoutParams(covLp);
            }
        }
    }

    private void applyLandscapeChromeDensity(LandscapeStageMetrics m) {
        topBarCompactPills = m.compactTopBarPills;
        boolean compact = m.compactHeight;
        boolean showFullLabels = !m.compactTopBarPills;

        if (topBarWordmark != null) {
            ViewGroup.LayoutParams wmLp = topBarWordmark.getLayoutParams();
            wmLp.width = dp(compact ? 122 : 136);
            wmLp.height = dp(compact ? 36 : 40);
            topBarWordmark.setLayoutParams(wmLp);
        }
        if (savePill != null) {
            ViewGroup.LayoutParams lp = savePill.getLayoutParams();
            lp.height = m.topBarHeight;
            savePill.setLayoutParams(lp);
            savePill.setPadding(dp(showFullLabels ? 13 : 11), dp(4), dp(showFullLabels ? 14 : 11), dp(4));
            if (savePillLabel != null) {
                savePillLabel.setVisibility(showFullLabels ? View.VISIBLE : View.GONE);
            }
        }
        if (libraryPill != null) {
            ViewGroup.LayoutParams lp = libraryPill.getLayoutParams();
            lp.height = m.topBarHeight;
            libraryPill.setLayoutParams(lp);
            libraryPill.setPadding(dp(showFullLabels ? 13 : 11), dp(4), dp(showFullLabels ? 13 : 11), dp(4));
            updateLibraryPillLabel(loadRecentEntries().size());
        }
        if (settingsBtn != null) {
            ViewGroup.LayoutParams lp = settingsBtn.getLayoutParams();
            lp.height = m.topBarHeight;
            lp.width = showFullLabels ? ViewGroup.LayoutParams.WRAP_CONTENT : m.topBarHeight;
            settingsBtn.setLayoutParams(lp);
            if (showFullLabels) {
                settingsBtn.setPadding(dp(14), dp(4), dp(16), dp(4));
            } else {
                settingsBtn.setPadding(0, 0, 0, 0);
            }
            if (settingsBtnLabel != null) {
                settingsBtnLabel.setVisibility(showFullLabels ? View.VISIBLE : View.GONE);
            }
        }
        if (statusPill != null) {
            FrameLayout.LayoutParams pillLp = (FrameLayout.LayoutParams) statusPill.getLayoutParams();
            pillLp.topMargin = dp(compact ? 16 : 24);
            pillLp.setMarginStart(dp(compact ? 20 : 26));
            statusPill.setLayoutParams(pillLp);
        }
        if (landscapeDock != null) {
            int padH = dp(compact ? 22 : 28);
            landscapeDock.setPadding(padH, dp(compact ? 10 : 16), padH, dp(compact ? 18 : 26));
        }
        if (landscapeTitleCol != null) {
            LinearLayout.LayoutParams tcLp = (LinearLayout.LayoutParams) landscapeTitleCol.getLayoutParams();
            tcLp.setMarginEnd(dp(compact ? 18 : 22));
            landscapeTitleCol.setLayoutParams(tcLp);
        }
        if (heroTitle != null) {
            heroTitle.setTextSize(compact ? 22.5f : 26f);
        }
        if (heroSubtitle != null) {
            heroSubtitle.setTextSize(compact ? 12.5f : 13.5f);
            LinearLayout.LayoutParams subLp = (LinearLayout.LayoutParams) heroSubtitle.getLayoutParams();
            subLp.topMargin = dp(compact ? 4 : 6);
            heroSubtitle.setLayoutParams(subLp);
        }
        int btnH = dp(compact ? 42 : 48);
        if (secondaryButton != null) {
            LinearLayout.LayoutParams secLp = (LinearLayout.LayoutParams) secondaryButton.getLayoutParams();
            secLp.height = btnH;
            secLp.setMarginEnd(dp(compact ? 10 : 12));
            secondaryButton.setLayoutParams(secLp);
            secondaryButton.setPadding(dp(compact ? 15 : 17), 0, dp(compact ? 17 : 19), 0);
        }
        if (primaryButton != null) {
            ViewGroup.LayoutParams priLp = primaryButton.getLayoutParams();
            priLp.height = btnH;
            primaryButton.setLayoutParams(priLp);
            primaryButton.setPadding(dp(compact ? 20 : 24), 0, dp(compact ? 22 : 26), 0);
        }
    }

    private void updateLibraryPillLabel(int count) {
        if (libraryPillLabel == null) return;
        boolean showFull = landscape && !topBarCompactPills;
        libraryPillLabel.setText(showFull ? ("游戏库 · " + count) : String.valueOf(count));
    }

    @SuppressWarnings("deprecation")
    private static Rect readLegacySystemWindowInsets(WindowInsets insets) {
        return new Rect(
                insets.getSystemWindowInsetLeft(),
                insets.getSystemWindowInsetTop(),
                insets.getSystemWindowInsetRight(),
                insets.getSystemWindowInsetBottom());
    }

    @SuppressWarnings("deprecation")
    private void configureWindowBars() {
        Window window = getWindow();
        window.setStatusBarColor(Color.TRANSPARENT);
        window.setNavigationBarColor(Color.TRANSPARENT);
        if (Build.VERSION.SDK_INT >= 29) {
            window.setStatusBarContrastEnforced(false);
            window.setNavigationBarContrastEnforced(false);
        }
        if (Build.VERSION.SDK_INT >= 30) {
            window.setDecorFitsSystemWindows(false);
            WindowInsetsController controller = window.getInsetsController();
            if (controller != null) {
                int lightFlags = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                        | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                controller.setSystemBarsAppearance(theme.dark ? 0 : lightFlags, lightFlags);
            }
        } else {
            int flags = View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION;
            if (!theme.dark) {
                flags |= View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
            }
            window.getDecorView().setSystemUiVisibility(flags);
        }
    }

    private View buildTopBar() {
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);

        ImageView wordmark = new ImageView(this);
        topBarWordmark = wordmark;
        wordmark.setImageResource(theme.dark ? R.drawable.selenis_wordmark_dark : R.drawable.selenis_wordmark_light);
        wordmark.setScaleType(ImageView.ScaleType.FIT_START);
        wordmark.setContentDescription("Selenis");
        bar.addView(wordmark, new LinearLayout.LayoutParams(
                dp(landscape ? 136 : 116), dp(landscape ? 40 : 35)));

        View spacer = new View(this);
        bar.addView(spacer, new LinearLayout.LayoutParams(0, 1, 1f));

        // Quick Save Manager pill (shown whenever a game is selected)
        savePill = new LinearLayout(this);
        savePill.setOrientation(LinearLayout.HORIZONTAL);
        savePill.setGravity(Gravity.CENTER);
        savePill.setBackground(theme.glassPillBackground(this, 100));
        savePill.setContentDescription("存档管理");
        savePill.setOnClickListener(v -> onOpenSaveManager());
        SelenisTheme.attachPressScale(savePill, theme.effectMode);

        savePillDot = new View(this);
        savePillDot.setVisibility(View.GONE);
        LinearLayout.LayoutParams spdLp = new LinearLayout.LayoutParams(dp(7), dp(7));
        spdLp.setMarginEnd(dp(6));
        savePill.addView(savePillDot, spdLp);

        ImageView saveIc = new ImageView(this);
        saveIc.setImageDrawable(theme.tintedIcon(this, R.drawable.ic_save, theme.textPrimary, 16));
        savePill.addView(saveIc, new LinearLayout.LayoutParams(dp(16), dp(16)));

        if (landscape) {
            savePill.setPadding(dp(14), dp(4), dp(15), dp(4));
            savePillLabel = new TextView(this);
            savePillLabel.setText("存档");
            savePillLabel.setTextColor(theme.textPrimary);
            savePillLabel.setTextSize(13);
            savePillLabel.setSingleLine(true);
            savePillLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            LinearLayout.LayoutParams slLp = new LinearLayout.LayoutParams(-2, -2);
            slLp.setMarginStart(dp(6));
            savePill.addView(savePillLabel, slLp);
        } else {
            savePill.setPadding(dp(11), dp(4), dp(11), dp(4));
        }

        LinearLayout.LayoutParams savePillLp = new LinearLayout.LayoutParams(-2, dp(40));
        savePillLp.setMarginEnd(dp(8));
        savePill.setVisibility(View.GONE);
        bar.addView(savePill, savePillLp);

        // Dedicated quick game library switcher pill (shown whenever >= 1 game is saved)
        libraryPill = new LinearLayout(this);
        libraryPill.setOrientation(LinearLayout.HORIZONTAL);
        libraryPill.setGravity(Gravity.CENTER);
        libraryPill.setBackground(theme.glassPillBackground(this, 100));
        libraryPill.setPadding(dp(13), dp(4), dp(13), dp(4));
        libraryPill.setContentDescription("游戏库");
        libraryPill.setOnClickListener(v -> openLibrary());
        SelenisTheme.attachPressScale(libraryPill, theme.effectMode);

        ImageView libIcon = new ImageView(this);
        libIcon.setImageDrawable(theme.tintedIcon(this, R.drawable.ic_library, theme.textPrimary, 16));
        libraryPill.addView(libIcon, new LinearLayout.LayoutParams(dp(16), dp(16)));

        libraryPillLabel = new TextView(this);
        libraryPillLabel.setTextColor(theme.textPrimary);
        libraryPillLabel.setTextSize(13);
        libraryPillLabel.setSingleLine(true);
        libraryPillLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams llLp = new LinearLayout.LayoutParams(-2, -2);
        llLp.setMarginStart(dp(6));
        libraryPill.addView(libraryPillLabel, llLp);

        LinearLayout.LayoutParams libPillLp = new LinearLayout.LayoutParams(-2, dp(40));
        libPillLp.setMarginEnd(dp(8));
        libraryPill.setVisibility(View.GONE);
        bar.addView(libraryPill, libPillLp);

        // Single clean optical-glass Settings trigger
        settingsBtn = new LinearLayout(this);
        settingsBtn.setOrientation(LinearLayout.HORIZONTAL);
        settingsBtn.setGravity(Gravity.CENTER);
        settingsBtn.setBackground(theme.glassPillBackground(this, 100));
        settingsBtn.setContentDescription("设置");
        settingsBtn.setOnClickListener(v -> openSettings());
        SelenisTheme.attachPressScale(settingsBtn, theme.effectMode);

        ImageView gear = new ImageView(this);
        gear.setImageDrawable(theme.tintedIcon(this, R.drawable.ic_settings, theme.textPrimary, 17));
        settingsBtn.addView(gear, new LinearLayout.LayoutParams(dp(17), dp(17)));

        if (landscape) {
            settingsBtn.setPadding(dp(15), dp(4), dp(17), dp(4));
            settingsBtnLabel = new TextView(this);
            settingsBtnLabel.setText("设置");
            settingsBtnLabel.setTextColor(theme.textPrimary);
            settingsBtnLabel.setTextSize(13.5f);
            settingsBtnLabel.setSingleLine(true);
            settingsBtnLabel.setLetterSpacing(0.02f);
            settingsBtnLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            LinearLayout.LayoutParams tvLp = new LinearLayout.LayoutParams(-2, -2);
            tvLp.setMarginStart(dp(7));
            settingsBtn.addView(settingsBtnLabel, tvLp);
            bar.addView(settingsBtn, new LinearLayout.LayoutParams(-2, dp(40)));
        } else {
            bar.addView(settingsBtn, new LinearLayout.LayoutParams(dp(40), dp(40)));
        }

        return bar;
    }

    private FrameLayout buildLandscapeStageCard() {
        FrameLayout card = createClippedGlassStage(26f);

        heroArtwork = new StageBackdrop.HeroStageArtworkView(this, theme, true);
        card.addView(heroArtwork, new FrameLayout.LayoutParams(-1, -1));

        // Top-left interactive kernel status capsule
        statusPill = buildStatusPill();
        FrameLayout.LayoutParams pillLp = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.START);
        pillLp.topMargin = dp(24);
        pillLp.setMarginStart(dp(26));
        card.addView(statusPill, pillLp);

        // Bottom unified baseline dock inside the stage
        landscapeDock = new LinearLayout(this);
        landscapeDock.setOrientation(LinearLayout.HORIZONTAL);
        landscapeDock.setGravity(Gravity.BOTTOM);
        landscapeDock.setClipChildren(false);
        landscapeDock.setClipToPadding(false);
        int padH = dp(28);
        int padB = dp(26);
        landscapeDock.setPadding(padH, dp(16), padH, padB);

        landscapeTitleCol = new LinearLayout(this);
        landscapeTitleCol.setOrientation(LinearLayout.VERTICAL);

        heroTitle = new TextView(this);
        heroTitle.setTextColor(theme.textPrimary);
        heroTitle.setTextSize(26);
        heroTitle.setLetterSpacing(-0.015f);
        heroTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        heroTitle.setMaxLines(2);
        heroTitle.setEllipsize(TextUtils.TruncateAt.END);
        landscapeTitleCol.addView(heroTitle);

        heroSubtitle = new TextView(this);
        heroSubtitle.setTextColor(theme.dark ? 0xFFD5E1DA : theme.textSecondary);
        heroSubtitle.setTextSize(13.5f);
        heroSubtitle.setLetterSpacing(0.01f);
        heroSubtitle.setLineSpacing(0f, 1.22f);
        heroSubtitle.setMaxLines(2);
        heroSubtitle.setEllipsize(TextUtils.TruncateAt.END);
        heroSubtitle.setOnClickListener(v -> {
            if (activeInspection != null) onOpenInspectionReport();
        });
        heroSubtitle.setClickable(false);
        heroSubtitle.setEnabled(false);
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(-1, -2);
        subLp.topMargin = dp(6);
        landscapeTitleCol.addView(heroSubtitle, subLp);

        applyLandscapeHeroContrast(false);

        LinearLayout.LayoutParams tcLp = new LinearLayout.LayoutParams(0, -2, 1f);
        tcLp.setMarginEnd(dp(22));
        landscapeDock.addView(landscapeTitleCol, tcLp);

        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        btnRow.setGravity(Gravity.CENTER_VERTICAL);
        btnRow.setClipChildren(false);
        btnRow.setClipToPadding(false);

        secondaryButton = buildSecondaryButton("切换目录");
        LinearLayout.LayoutParams secLp = new LinearLayout.LayoutParams(-2, dp(48));
        secLp.setMarginEnd(dp(12));
        btnRow.addView(secondaryButton, secLp);

        primaryButton = buildPrimaryButton();
        btnRow.addView(primaryButton, new LinearLayout.LayoutParams(-2, dp(48)));

        landscapeDock.addView(btnRow, new LinearLayout.LayoutParams(-2, -2));

        card.addView(landscapeDock, new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM));

        // Optical directional specular glass rim foreground (zero measure distortion)
        card.setForeground(theme.stageRimDrawable(this, 26f));
        return card;
    }

    private void applyLandscapeHeroContrast(boolean overPhoto) {
        if (!landscape || heroTitle == null || heroSubtitle == null) return;
        boolean darkBacking = theme.dark || overPhoto;
        if (darkBacking) {
            heroTitle.setTextColor(0xFFF6F0E1);
            heroTitle.setShadowLayer(dp(4), 0f, dp(1), 0xB8000000);
            heroSubtitle.setShadowLayer(dp(3), 0f, dp(0.75f), 0xA8000000);
        } else {
            heroTitle.setTextColor(theme.textPrimary);
            heroTitle.setShadowLayer(0f, 0f, 0f, Color.TRANSPARENT);
            heroSubtitle.setShadowLayer(0f, 0f, 0f, Color.TRANSPARENT);
        }
    }

    private int normalSubtitleColor() {
        if (landscape && (theme.dark || stageShowingCover)) {
            return 0xFFD8E4DD;
        }
        return theme.textSecondary;
    }

    private FrameLayout buildPortraitStageCard() {
        FrameLayout card = createClippedGlassStage(26f);

        int opaqueDockTop = SelenisTheme.withAlpha(theme.surfaceTop, 0xFF);
        int opaqueDockBottom = SelenisTheme.withAlpha(theme.surfaceBottom, 0xFF);

        LinearLayout stack = new LinearLayout(this);
        stack.setOrientation(LinearLayout.VERTICAL);
        stack.setBackgroundColor(opaqueDockTop);

        // Top 16:9 Cover Window
        coverContainer = new FrameLayout(this);
        heroArtwork = new StageBackdrop.HeroStageArtworkView(this, theme, false);
        coverContainer.addView(heroArtwork, new FrameLayout.LayoutParams(-1, -1));

        // Seamless opaque-ended cinema feathering from cover window into bottom dock (zero seam)
        View bottomBlend = new View(this);
        bottomBlend.setBackground(new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                new int[]{
                    Color.TRANSPARENT,
                    SelenisTheme.withAlpha(opaqueDockTop, 0x62),
                    SelenisTheme.withAlpha(opaqueDockTop, 0xD2),
                    opaqueDockTop
                }));
        coverContainer.addView(bottomBlend, new FrameLayout.LayoutParams(-1, dp(64), Gravity.BOTTOM));

        statusPill = buildStatusPill();
        FrameLayout.LayoutParams pillLp = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.START);
        pillLp.topMargin = dp(16);
        pillLp.setMarginStart(dp(16));
        coverContainer.addView(statusPill, pillLp);

        stack.addView(coverContainer, new LinearLayout.LayoutParams(-1, dp(210)));

        // Bottom Frosted Glass Dock
        LinearLayout dock = new LinearLayout(this);
        dock.setOrientation(LinearLayout.VERTICAL);
        dock.setClipChildren(false);
        dock.setClipToPadding(false);
        dock.setBackground(new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                new int[]{opaqueDockTop, opaqueDockBottom}));
        int pad = dp(24);
        dock.setPadding(pad, dp(12), pad, pad);

        heroTitle = new TextView(this);
        heroTitle.setTextColor(theme.textPrimary);
        heroTitle.setTextSize(21);
        heroTitle.setLetterSpacing(-0.01f);
        heroTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        heroTitle.setMaxLines(2);
        heroTitle.setEllipsize(TextUtils.TruncateAt.END);
        dock.addView(heroTitle);

        heroSubtitle = new TextView(this);
        heroSubtitle.setTextColor(theme.textSecondary);
        heroSubtitle.setTextSize(13);
        heroSubtitle.setLineSpacing(0f, 1.28f);
        heroSubtitle.setMaxLines(2);
        heroSubtitle.setEllipsize(TextUtils.TruncateAt.END);
        heroSubtitle.setOnClickListener(v -> {
            if (activeInspection != null) onOpenInspectionReport();
        });
        heroSubtitle.setClickable(false);
        heroSubtitle.setEnabled(false);
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(-1, -2);
        subLp.topMargin = dp(5);
        dock.addView(heroSubtitle, subLp);

        primaryButton = buildPrimaryButton();
        LinearLayout.LayoutParams priLp = new LinearLayout.LayoutParams(-1, dp(52));
        priLp.topMargin = dp(22);
        dock.addView(primaryButton, priLp);

        secondaryButton = buildSecondaryButton("切换游戏目录");
        LinearLayout.LayoutParams secLp = new LinearLayout.LayoutParams(-1, dp(46));
        secLp.topMargin = dp(10);
        dock.addView(secondaryButton, secLp);

        stack.addView(dock, new LinearLayout.LayoutParams(-1, -2));
        card.addView(stack, new FrameLayout.LayoutParams(-1, -2));

        card.setForeground(theme.stageRimDrawable(this, 26f));
        return card;
    }

    private FrameLayout createClippedGlassStage(float radiusDp) {
        FrameLayout frame = new FrameLayout(this);
        float rPx = dp(radiusDp);
        // Explicit opaque rounded base prevents OEM/HWUI shadow bleed through background-less ViewGroups.
        GradientDrawable baseBg = new GradientDrawable();
        baseBg.setColor(theme.dark ? theme.canvasBottom : 0xFFFCF9F2);
        baseBg.setCornerRadius(rPx);
        frame.setBackground(baseBg);
        frame.setElevation(dp(theme.isMinimalEffects() ? (theme.dark ? 4 : 2) : (theme.dark ? 12 : 5)));
        if (Build.VERSION.SDK_INT >= 28) {
            frame.setOutlineSpotShadowColor(theme.dark ? 0x70060E0B : 0x2416241E);
            frame.setOutlineAmbientShadowColor(theme.dark ? 0x38060E0B : 0x1016241E);
        }
        frame.setOutlineProvider(new ViewOutlineProvider() {
            @Override
            public void getOutline(View view, Outline outline) {
                outline.setRoundRect(0, 0, view.getWidth(), view.getHeight(), rPx);
                outline.setAlpha(1.0f);
            }
        });
        frame.setClipToOutline(true);
        return frame;
    }

    private LinearLayout buildStatusPill() {
        LinearLayout pill = new LinearLayout(this);
        statusPill = pill;
        pill.setOrientation(LinearLayout.HORIZONTAL);
        pill.setGravity(Gravity.CENTER_VERTICAL);
        pill.setPadding(dp(12), dp(6.5f), dp(12), dp(6.5f));
        pill.setOnClickListener(v -> {
            if (activeInspection != null) onOpenInspectionReport();
        });
        SelenisTheme.attachPressScale(pill, theme.effectMode);

        statusDot = new View(this);
        setStatusDot(theme.pineAccent);
        LinearLayout.LayoutParams dLp = new LinearLayout.LayoutParams(dp(8), dp(8));
        dLp.setMarginEnd(dp(7));
        pill.addView(statusDot, dLp);

        statusPillText = new TextView(this);
        statusPillText.setTextColor(theme.stagePillText);
        statusPillText.setTextSize(12);
        statusPillText.setLetterSpacing(0.015f);
        statusPillText.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        statusPillText.setSingleLine(true);
        pill.addView(statusPillText);

        statusPillChevron = new ImageView(this);
        statusPillChevron.setImageDrawable(theme.tintedIcon(this, R.drawable.ic_chevron_right, theme.textSecondary, 14));
        LinearLayout.LayoutParams chLp = new LinearLayout.LayoutParams(dp(14), dp(14));
        chLp.setMarginStart(dp(4));
        statusPillChevron.setVisibility(View.GONE);
        pill.addView(statusPillChevron, chLp);

        styleStatusPillNeutral();
        pill.setEnabled(false);
        pill.setClickable(false);
        return pill;
    }

    private void setStatusDot(int color) {
        statusDot.setBackground(theme.circleBackground(
                color, SelenisTheme.blendAlpha(color, 0.42f), Math.max(1, dp(1.25f))));
    }

    private void setStatusPillInteractive(boolean interactive, int chevronColor) {
        statusPill.setEnabled(interactive);
        statusPill.setClickable(interactive);
        if (!interactive) {
            statusPill.animate().cancel();
            statusPill.setScaleX(1f);
            statusPill.setScaleY(1f);
        }
        statusPillChevron.setVisibility(interactive ? View.VISIBLE : View.GONE);
        if (interactive) {
            statusPillChevron.setImageDrawable(
                    theme.tintedIcon(this, R.drawable.ic_chevron_right, chevronColor, 14));
        }
    }

    private void styleStatusPillNeutral() {
        statusPill.setBackground(theme.interactiveStagePillBackground(
                this, theme.stagePillNeutralTop, theme.stagePillNeutralBottom, theme.specularStart));
    }

    private void styleStatusPillReady() {
        int top = SelenisTheme.withAlpha(theme.readySoftBg, theme.dark ? 0xB8 : 0xEB);
        int bot = SelenisTheme.withAlpha(theme.dark ? theme.canvasBottom : theme.readySoftBg, theme.dark ? 0xA4 : 0xDC);
        statusPill.setBackground(theme.interactiveStagePillBackground(this, top, bot, theme.readyRim));
    }

    private void styleStatusPillSerica() {
        int top = SelenisTheme.withAlpha(theme.sericaSoftBg, theme.dark ? 0xB8 : 0xEB);
        int bot = SelenisTheme.withAlpha(theme.dark ? theme.canvasBottom : theme.sericaSoftBg, theme.dark ? 0xA4 : 0xDC);
        statusPill.setBackground(theme.interactiveStagePillBackground(this, top, bot, theme.sericaRim));
    }

    private void styleStatusPillWarn() {
        int top = SelenisTheme.withAlpha(theme.warnSoftBg, theme.dark ? 0xC2 : 0xEE);
        int bot = SelenisTheme.withAlpha(theme.dark ? theme.canvasBottom : theme.warnSoftBg, theme.dark ? 0xAC : 0xE0);
        statusPill.setBackground(theme.interactiveStagePillBackground(this, top, bot, theme.warnRim));
    }

    private void styleStatusPillBlocked() {
        int top = SelenisTheme.withAlpha(theme.dangerSoftBg, theme.dark ? 0xC6 : 0xEE);
        int bot = SelenisTheme.withAlpha(theme.dark ? theme.canvasBottom : theme.dangerSoftBg, theme.dark ? 0xB0 : 0xE2);
        statusPill.setBackground(theme.interactiveStagePillBackground(this, top, bot, theme.dangerRim));
    }

    private LinearLayout buildPrimaryButton() {
        LinearLayout btn = new LinearLayout(this);
        btn.setOrientation(LinearLayout.HORIZONTAL);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(dp(24), 0, dp(26), 0);
        btn.setBackground(theme.primaryButtonBackground(this, true));
        SelenisTheme.attachPressScale(btn, theme.effectMode);

        primaryIcon = new ImageView(this);
        btn.addView(primaryIcon, new LinearLayout.LayoutParams(dp(18), dp(18)));

        primaryLabel = new TextView(this);
        primaryLabel.setTextColor(theme.ctaText);
        primaryLabel.setTextSize(15);
        primaryLabel.setSingleLine(true);
        primaryLabel.setLetterSpacing(0.015f);
        primaryLabel.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams lLp = new LinearLayout.LayoutParams(-2, -2);
        lLp.setMarginStart(dp(8));
        btn.addView(primaryLabel, lLp);
        return btn;
    }

    private LinearLayout buildSecondaryButton(String label) {
        LinearLayout btn = new LinearLayout(this);
        btn.setOrientation(LinearLayout.HORIZONTAL);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(dp(17), 0, dp(19), 0);
        btn.setBackground(theme.secondaryGlassButtonBackground(this));
        btn.setOnClickListener(v -> pick());
        SelenisTheme.attachPressScale(btn, theme.effectMode);

        ImageView ic = new ImageView(this);
        ic.setImageDrawable(theme.tintedIcon(this, R.drawable.ic_folder, theme.textPrimary, 17));
        btn.addView(ic, new LinearLayout.LayoutParams(dp(17), dp(17)));

        TextView tv = new TextView(this);
        tv.setText(label);
        tv.setTextColor(theme.textPrimary);
        tv.setTextSize(14);
        tv.setSingleLine(true);
        tv.setLetterSpacing(0.01f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams lLp = new LinearLayout.LayoutParams(-2, -2);
        lLp.setMarginStart(dp(7));
        btn.addView(tv, lLp);
        return btn;
    }

    private void setPrimaryCta(boolean enabled, int iconRes, String label, View.OnClickListener clickListener) {
        primaryButton.animate().cancel();
        primaryButton.setScaleX(1f);
        primaryButton.setScaleY(1f);
        primaryButton.setEnabled(enabled);
        primaryButton.setClickable(enabled);
        primaryButton.setElevation(enabled ? dp(theme.dark ? 4 : 3) : 0f);
        if (Build.VERSION.SDK_INT >= 28) {
            primaryButton.setOutlineSpotShadowColor(theme.dark ? 0x52000000 : 0x3414332A);
            primaryButton.setOutlineAmbientShadowColor(theme.dark ? 0x24000000 : 0x1414332A);
        }
        primaryButton.setBackground(theme.primaryButtonBackground(this, enabled));
        int fg = enabled ? theme.ctaText : theme.ctaTextDisabled;
        primaryIcon.setImageDrawable(theme.tintedIcon(this, iconRes, fg, 18));
        primaryLabel.setTextColor(fg);
        primaryLabel.setText(label);
        primaryButton.setOnClickListener(enabled ? clickListener : null);
    }

    private void updateSavePill() {
        String tree = savedTree();
        if (tree == null) {
            savePill.setVisibility(View.GONE);
            return;
        }
        savePill.setVisibility(View.VISIBLE);
        int saveMode = currentSaveMode();
        if (saveMode == SaveManager.MODE_OFFICIAL) {
            boolean granted = SaveManager.hasAllFilesAccess(this);
            savePillDot.setVisibility(View.VISIBLE);
            savePillDot.setBackground(theme.circleBackground(
                    granted ? theme.sericaAccent : theme.warnAccent, Color.TRANSPARENT, 0));
            if (savePillLabel != null) {
                savePillLabel.setText(granted ? "官核存档" : "官核·待授权");
            }
            return;
        }
        if (gameOfficialSaveSummary != null && gameOfficialSaveSummary.hasAnySaves()) {
            boolean safeImport = gameOfficialSaveSummary.conflictsWith(isolatedSaveSummary).isEmpty();
            savePillDot.setVisibility(View.VISIBLE);
            savePillDot.setBackground(theme.circleBackground(
                    safeImport ? theme.readyAccent : theme.warnAccent, Color.TRANSPARENT, 0));
            if (savePillLabel != null) {
                savePillLabel.setText(safeImport ? "存档 · 可导入" : "存档管理");
            }
        } else {
            savePillDot.setVisibility(View.GONE);
            if (savePillLabel != null) {
                savePillLabel.setText("存档管理");
            }
        }
    }

    private int currentSaveMode() {
        return preferences.getInt(KEY_SAVE_MODE, SaveManager.MODE_ISOLATED);
    }

    private void refreshStageUi() {
        String tree = savedTree();
        List<RecentEntry> recents = loadRecentEntries();
        if (!recents.isEmpty()) {
            libraryPill.setVisibility(View.VISIBLE);
            updateLibraryPillLabel(recents.size());
        } else {
            libraryPill.setVisibility(View.GONE);
        }

        if (tree == null) {
            probeGeneration.incrementAndGet();
            probeInFlight = false;
            activeInspection = null;
            inspectedTreeUri = null;
            isolatedSaveSummary = SaveManager.SaveSummary.empty();
            gameOfficialSaveSummary = SaveManager.SaveSummary.empty();
            stageShowingCover = false;
            heroArtwork.setCoverBitmap(null);
            ambientBackdrop.setAmbientBitmap(null);
            applyLandscapeHeroContrast(false);
            updateSavePill();
            styleStatusPillNeutral();
            setStatusDot(theme.textTertiary);
            statusPillText.setText("尚未选择目录");
            setStatusPillInteractive(false, theme.textSecondary);
            heroTitle.setText("选择一部作品开始游玩");
            heroSubtitle.setText("选择包含游戏封包的文件夹即可开始");
            heroSubtitle.setTextColor(normalSubtitleColor());
            heroSubtitle.setClickable(false);
            heroSubtitle.setEnabled(false);
            setPrimaryCta(true, R.drawable.ic_folder, "选择游戏文件夹", v -> pick());
            secondaryButton.setVisibility(View.GONE);
            return;
        }

        String name = preferences.getString(KEY_NAME, tree);
        boolean switchedFolder = !tree.equals(inspectedTreeUri);
        // Always invalidate stale inspection verdict while a new probe is in flight
        activeInspection = null;
        if (switchedFolder) {
            inspectedTreeUri = tree;
            isolatedSaveSummary = SaveManager.SaveSummary.empty();
            gameOfficialSaveSummary = SaveManager.SaveSummary.empty();
            stageShowingCover = false;
            heroArtwork.setCoverBitmap(null);
            ambientBackdrop.setAmbientBitmap(null);
            applyLandscapeHeroContrast(false);
        }
        updateSavePill();

        heroTitle.setText(name);
        heroSubtitle.setText("正在交由 Selenis 内核只读校验…");
        heroSubtitle.setTextColor(normalSubtitleColor());
        heroSubtitle.setClickable(false);
        heroSubtitle.setEnabled(false);
        styleStatusPillSerica();
        setStatusDot(theme.sericaAccent);
        statusPillText.setText("内核校验中…");
        setStatusPillInteractive(false, theme.sericaAccent);

        // Keep launch gated while kernel inspection is in flight
        setPrimaryCta(false, R.drawable.ic_play, "内核校验中…", null);
        secondaryButton.setVisibility(View.VISIBLE);

        startStageProbe(tree, false);
    }

    private void startStageProbe(String treeUriString, boolean prepareVolumes) {
        int gen = probeGeneration.incrementAndGet();
        probeInFlight = true;
        boolean allowBlur = theme.allowAmbientCoverBlur();
        int saveMode = currentSaveMode();
        io.execute(() -> {
            StageProbe probe = probeStageAndCover(treeUriString, gen, allowBlur, saveMode, prepareVolumes);
            if (probe == null) return;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed() || gen != probeGeneration.get()) {
                    if (probe.cover != null) probe.cover.recycle();
                    if (probe.ambient != null) probe.ambient.recycle();
                    return;
                }
                probeInFlight = false;
                applyStageProbe(probe);
            });
        });
    }

    private StageProbe probeStageAndCover(String treeUriString, int gen, boolean allowBlur, int saveMode,
                                          boolean prepareVolumes) {
        if (gen != probeGeneration.get()) return null;
        Uri uri = Uri.parse(treeUriString);
        // 1. Delegate 100% of game readiness & platform table inspection to the C++ kernel
        GameInspection inspection = SelenisPlayerActivity.inspectDocumentTree(
                this, uri, () -> gen != probeGeneration.get(), prepareVolumes);
        if (gen != probeGeneration.get()) return null;

        // 2. Read-only inspection of isolated store + official Android saves in the game directory
        File storeDir = SaveManager.isolatedStoreDir(this, treeUriString);
        SaveManager.SaveSummary isolatedSaves = SaveManager.inspectIsolatedStore(storeDir);
        SaveManager.SaveSummary officialSaves = SaveManager.SaveSummary.empty();
        if (inspection.transportState != GameInspection.TransportState.PERMISSION_LOST) {
            officialSaves = SaveManager.scanSafTreeForOfficialSaves(this, uri);
        }
        if (gen != probeGeneration.get()) return null;

        // 3. Cosmetic artwork discovery (active save mode's thumbnail first, then root cover image)
        Bitmap cover = null;
        boolean coverFromSave = false;
        boolean coverFromFolder = false;
        if (saveMode == SaveManager.MODE_OFFICIAL) {
            SaveManager.DetectedFile bestOfficialThumb = pickBestOfficialThumbnail(officialSaves);
            if (bestOfficialThumb != null) {
                cover = bestOfficialThumb.localFile != null
                        ? decodeSampledFile(bestOfficialThumb.localFile, 1280)
                        : decodeSampledUri(bestOfficialThumb.safUri, 1280);
                if (cover != null) coverFromSave = true;
            }
        } else {
            File privateThumb = findLatestImageFile(storeDir, 2);
            if (privateThumb != null) {
                cover = decodeSampledFile(privateThumb, 1280);
                if (cover != null) coverFromSave = true;
            }
        }
        if (cover == null && gen == probeGeneration.get()
                && inspection.transportState != GameInspection.TransportState.PERMISSION_LOST) {
            Uri safCoverUri = findRootCoverImageUri(uri);
            if (safCoverUri != null && gen == probeGeneration.get()) {
                cover = decodeSampledUri(safCoverUri, 1280);
                if (cover != null) coverFromFolder = true;
            }
        }
        if (gen != probeGeneration.get()) {
            if (cover != null) cover.recycle();
            return null;
        }
        Bitmap ambient = (allowBlur && cover != null) ? StageBackdrop.createAmbientBlur(cover) : null;
        if (gen != probeGeneration.get()) {
            if (cover != null) cover.recycle();
            if (ambient != null) ambient.recycle();
            return null;
        }
        return new StageProbe(treeUriString, inspection, isolatedSaves, officialSaves,
                cover, ambient, coverFromSave, coverFromFolder);
    }

    private static SaveManager.DetectedFile pickBestOfficialThumbnail(SaveManager.SaveSummary officialSaves) {
        if (officialSaves == null || !officialSaves.hasAnySaves()) return null;
        SaveManager.DetectedFile best = null;
        long bestScore = Long.MIN_VALUE;
        for (SaveManager.DetectedFile f : officialSaves.files) {
            if (f.kind != SaveManager.FileKind.THUMBNAIL) continue;
            if (f.size > 0 && f.size < 1024L) continue;
            String lower = f.name.toLowerCase(Locale.ROOT);
            long score = lower.contains("_l.") ? 1_000_000_000L : 0L;
            if (f.localFile != null) {
                score += Math.max(0L, f.localFile.lastModified() / 1000L);
            } else {
                score += Math.min(999_999_999L, Math.max(0L, f.size));
            }
            if (best == null || score > bestScore
                    || (score == bestScore && SaveManager.UTF8_BYTE_ORDER.compare(f.name, best.name) > 0)) {
                bestScore = score;
                best = f;
            }
        }
        return best;
    }

    private Uri findRootCoverImageUri(Uri treeUri) {
        Uri bestUri = null;
        long bestScore = -1;
        try {
            String docId = DocumentsContract.getTreeDocumentId(treeUri);
            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, docId);
            String[] cols = {
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_SIZE,
                DocumentsContract.Document.COLUMN_LAST_MODIFIED
            };
            try (Cursor c = getContentResolver().query(children, cols, null, null, null)) {
                while (c != null && c.moveToNext()) {
                    String childId = c.getString(0);
                    String entry = c.getString(1);
                    long size = c.isNull(2) ? 0L : c.getLong(2);
                    long modified = c.isNull(3) ? 0L : c.getLong(3);
                    if (entry == null || size < 4096) continue;
                    String lower = entry.toLowerCase(Locale.ROOT);
                    if (isImageName(lower)) {
                        long score = coverPriority(lower, modified);
                        if (score > bestScore) {
                            bestScore = score;
                            bestUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, childId);
                        }
                    }
                }
            }
        } catch (RuntimeException error) {
            LauncherWarning.COVER_QUERY.report(error);
        }
        return bestUri;
    }

    private void applyStageProbe(StageProbe probe) {
        activeInspection = probe.inspection;
        inspectedTreeUri = probe.treeUri;
        isolatedSaveSummary = probe.isolatedSaves != null ? probe.isolatedSaves : SaveManager.SaveSummary.empty();
        gameOfficialSaveSummary = probe.officialSaves != null ? probe.officialSaves : SaveManager.SaveSummary.empty();
        stageShowingCover = probe.cover != null;

        heroArtwork.setCoverBitmap(probe.cover);
        ambientBackdrop.setAmbientBitmap(probe.ambient);
        applyLandscapeHeroContrast(stageShowingCover);
        updateSavePill();

        GameInspection info = probe.inspection;
        statusPillText.setText(GameInspectionDialog.concisePillLabel(info));
        int activeSaveMode = currentSaveMode();
        boolean hasIsolatedSaves = activeSaveMode == SaveManager.MODE_ISOLATED
                && isolatedSaveSummary.hasAnySaves();
        String baseSub = GameInspectionDialog.conciseStageSubtitle(
                info, probe.coverFromSave, probe.coverFromFolder, hasIsolatedSaves);
        if (info.canLaunch && activeSaveMode == SaveManager.MODE_ISOLATED
                && gameOfficialSaveSummary.hasAnySaves()) {
            baseSub = baseSub + (!gameOfficialSaveSummary.conflictsWith(isolatedSaveSummary).isEmpty()
                    ? " · 目录含官核存档" : " · 检出官核存档可手动导入");
        } else if (info.canLaunch && activeSaveMode == SaveManager.MODE_OFFICIAL) {
            baseSub += gameOfficialSaveSummary.fromSubfolder()
                    ? " · 共享根目录，子目录存档可手动导入"
                    : (gameOfficialSaveSummary.hasAnySaves() ? " · 官核共享存档（含存档）" : " · 官核共享存档");
        }
        heroSubtitle.setText(baseSub);
        heroSubtitle.setClickable(true);
        heroSubtitle.setEnabled(true);

        if (info.transportState == GameInspection.TransportState.LOCAL_VOLUMES_REQUIRED) {
            styleStatusPillWarn();
            setStatusDot(theme.warnAccent);
            setStatusPillInteractive(true, theme.warnAccent);
            heroSubtitle.setTextColor(theme.warnAccent);
            setPrimaryCta(true, R.drawable.ic_folder, "准备分卷", v ->
                    confirmVolumePreparation(probe.treeUri, info));
            return;
        }
        if (info.transportState == GameInspection.TransportState.PERMISSION_LOST) {
            styleStatusPillWarn();
            setStatusDot(theme.warnAccent);
            setStatusPillInteractive(true, theme.warnAccent);
            heroSubtitle.setTextColor(theme.warnAccent);
            setPrimaryCta(true, R.drawable.ic_folder, "重新授权目录", v -> pick());
            return;
        }

        if (info.transportState == GameInspection.TransportState.KERNEL_UNAVAILABLE) {
            styleStatusPillSerica();
            setStatusDot(theme.sericaAccent);
            setStatusPillInteractive(true, theme.sericaAccent);
            heroSubtitle.setTextColor(normalSubtitleColor());
            setPrimaryCta(true, R.drawable.ic_play, "进入游戏", v -> launch());
            return;
        }

        if (!info.canLaunch) {
            styleStatusPillBlocked();
            setStatusDot(theme.dangerAccent);
            setStatusPillInteractive(true, theme.dangerAccent);
            heroSubtitle.setTextColor(theme.dangerAccent);
            setPrimaryCta(false, R.drawable.ic_lock, "无法启动", null);
            return;
        }

        // Kernel explicitly returned can_launch == true
        styleStatusPillReady();
        setStatusDot(theme.readyAccent);
        setStatusPillInteractive(true, theme.readyAccent);
        heroSubtitle.setTextColor(normalSubtitleColor());
        setPrimaryCta(true, R.drawable.ic_play, "进入游戏", v -> launch());
    }

    private void confirmVolumePreparation(String tree, GameInspection info) {
        if (probeInFlight || info != activeInspection || !tree.equals(savedTree())) return;
        SaveManagerDialog.showGlassConfirmDialog(this, theme, R.drawable.ic_folder,
                theme.warnAccent, theme.warnSoftBg, theme.warnRim, "准备本地分卷",
                info.detail + "\n\n只将这些分卷复制到应用私有目录，再由内核重新校验。原目录和存档保持不变。"
                        + "文件提供方未给出大小或修改时间时，启动需再次读取。也可以改选本机游戏目录。",
                "准备并复检", "取消", () -> {
                    if (probeInFlight || info != activeInspection || !tree.equals(savedTree())) return;
                    activeInspection = null;
                    heroSubtitle.setText("正在准备本地分卷…");
                    statusPillText.setText("准备中…");
                    setStatusPillInteractive(false, theme.warnAccent);
                    setPrimaryCta(true, R.drawable.ic_folder, "取消准备", v -> refreshStageUi());
                    startStageProbe(tree, true);
                }, () -> {}, this::onTrackDialog);
    }

    static int resolveStoredBackAction(SharedPreferences prefs) {
        if (prefs.contains(KEY_BACK_ACTION)) {
            int raw = prefs.getInt(KEY_BACK_ACTION, SelenisPlayerActivity.BACK_ACTION_GAME_KEY);
            if (raw == SelenisPlayerActivity.BACK_ACTION_GAME_KEY
                    || raw == SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM
                    || raw == SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT) {
                return raw;
            }
            return SelenisPlayerActivity.BACK_ACTION_GAME_KEY;
        }
        if (prefs.contains(KEY_BACK_CONFIRM) && !prefs.getBoolean(KEY_BACK_CONFIRM, true)) {
            return SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT;
        }
        return SelenisPlayerActivity.BACK_ACTION_GAME_KEY;
    }

    private void openLibrary() {
        if (activeLibraryDialog != null && activeLibraryDialog.isShowing()) {
            return;
        }
        activeLibraryDialog = LibraryDialog.show(this, theme, this, null, null);
    }

    @Override
    public void onOpenLibraryFromSettings(Runnable onChanged, Runnable onSwitchedGame) {
        if (activeLibraryDialog != null && activeLibraryDialog.isShowing()) {
            return;
        }
        activeLibraryDialog = LibraryDialog.show(this, theme, this, onChanged, onSwitchedGame);
    }

    private void openSettings() {
        openSettings(true, 0);
    }

    private void openSettings(boolean animateEntrance, int initialScrollY) {
        if (activeSettingsDialog != null && activeSettingsDialog.isShowing()) {
            return;
        }
        activeSettingsDialog = SettingsDialog.show(
                this, theme, preferences, sericaBundled, this, animateEntrance, initialScrollY);
    }

    @Override
    public void onTrackDialog(Dialog dialog) {
        if (dialog == null) return;
        trackedDialogs.add(dialog);
        dialog.setOnDismissListener(d -> {
            trackedDialogs.remove(d);
            if (d == activeSettingsDialog) activeSettingsDialog = null;
            if (d == activeLibraryDialog) activeLibraryDialog = null;
            if (d == activeInspectionDialog) activeInspectionDialog = null;
            if (d == activeSaveManagerDialog) activeSaveManagerDialog = null;
        });
    }

    @Override
    public void onOpenInspectionReport() {
        if (activeInspection == null) return;
        if (activeInspectionDialog != null && activeInspectionDialog.isShowing()) {
            return;
        }
        String name = preferences.getString(KEY_NAME, savedTree());
        boolean extSerica = preferences.getBoolean(KEY_EXTERNAL_SERICA, true);
        Dialog dialog = GameInspectionDialog.show(this, theme, name, activeInspection, extSerica, sericaBundled,
                new GameInspectionDialog.Actions() {
                    @Override public void onRecheck() { refreshStageUi(); }
                    @Override public void onPickFolder() { pick(); }
                    @Override public void onOpenSettings() { openSettings(); }
                });
        activeInspectionDialog = dialog;
        onTrackDialog(dialog);
    }

    @Override
    public void onOpenSaveManager() {
        if (activeSaveManagerDialog != null && activeSaveManagerDialog.isShowing()) {
            return;
        }
        String tree = savedTree();
        if (tree == null) {
            Toast.makeText(this, "请先选择一部游戏目录", Toast.LENGTH_SHORT).show();
            return;
        }
        if (probeInFlight) {
            Toast.makeText(this, "正在扫描目录与存档，请稍候…", Toast.LENGTH_SHORT).show();
            return;
        }
        String name = preferences.getString(KEY_NAME, tree);
        activeSaveManagerDialog = SaveManagerDialog.show(
                this, theme, name, currentSaveMode(),
                isolatedSaveSummary, gameOfficialSaveSummary,
                this, this::onTrackDialog);
    }

    @Override
    public void onImportFromGameFolder(SaveManager.SaveSummary officialSource, Set<String> approved) {
        String tree = savedTree();
        if (tree == null || officialSource == null || !officialSource.hasAnySaves()) return;
        File storeDir = SaveManager.isolatedStoreDir(this, tree);
        Toast.makeText(this, "正在导入官核存档到隔离库…", Toast.LENGTH_SHORT).show();
        io.execute(() -> {
            try {
                SaveManager.TransferResult res = SaveManager.importOfficialSavesToIsolated(
                        this, storeDir, officialSource, approved);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    Toast.makeText(this,
                            (approved.isEmpty() ? "已导入 " : "已覆盖导入 ")
                                    + res.filesCopied + " 个文件（含 " + res.slotCount + " 个槽位）到隔离库",
                            Toast.LENGTH_LONG).show();
                    refreshStageUi();
                });
            } catch (IOException | RuntimeException error) {
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    Toast.makeText(this, "导入失败：" + error.getMessage(), Toast.LENGTH_LONG).show();
                });
            }
        });
    }

    @Override
    public void onPickImportFolder() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        skipNextResumeRefresh = true;
        startActivityForResult(intent, PICK_IMPORT_FOLDER);
    }

    @Override
    public void onPickExportFolder() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        skipNextResumeRefresh = true;
        startActivityForResult(intent, PICK_EXPORT_FOLDER);
    }

    @Override
    public void onRefreshSaveScan() {
        refreshStageUi();
    }

    @Override public List<RecentEntry> getRecentEntries() { return loadRecentEntries(); }
    @Override public String getActiveTree() { return savedTree(); }
    @Override public GameInspection getActiveInspection() { return activeInspection; }
    @Override public SaveManager.SaveSummary getIsolatedSaveSummary() { return isolatedSaveSummary; }
    @Override public SaveManager.SaveSummary getGameOfficialSaveSummary() { return gameOfficialSaveSummary; }

    @Override
    public void onSelectRecent(RecentEntry entry) {
        preferences.edit().putString(KEY_TREE, entry.uri).putString(KEY_NAME, entry.name).apply();
        upsertRecentEntry(entry.uri, entry.name);
        refreshStageUi();
    }

    @Override
    public void onRemoveRecent(RecentEntry entry) {
        removeRecentEntry(entry);
        // Removing a library entry never authorizes deleting files. Offer a
        // separate, explicit choice after measuring this directory off the UI.
        Uri tree = Uri.parse(entry.uri);
        io.execute(() -> {
            try {
                long bytes = SelenisHost.documentCacheBytes(this, tree);
                if (bytes <= 0) return;
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    for (RecentEntry current : loadRecentEntries())
                        if (entry.uri.equals(current.uri)) return;
                    String size = android.text.format.Formatter.formatFileSize(this, bytes);
                    SaveManagerDialog.showGlassConfirmDialog(this, theme, R.drawable.ic_folder,
                            theme.warnAccent, theme.warnSoftBg, theme.warnRim, "同时清理资源缓存？",
                            "已移出「" + entry.name + "」。这部作品的本地资源缓存占用 " + size
                            + "。清理后再次打开时需重新读取资源。原游戏文件和存档均会保留。",
                            "清理缓存", "保留缓存", () -> clearMirror(tree), () -> {}, this::onTrackDialog);
                });
            } catch (IOException | RuntimeException error) {
                LauncherWarning.CACHE_SIZE.report(error);
            }
        });
    }

    private void clearMirror(Uri tree) {
        io.execute(() -> {
            boolean cleared;
            try {
                SelenisHost.clearDocumentCache(this, tree);
                cleared = true;
            } catch (IOException | RuntimeException error) {
                LauncherWarning.CACHE_CLEAR.report(error);
                cleared = false;
            }
            String message = cleared ? "资源缓存已清理" : "未能清理全部缓存，请稍后重试";
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed())
                    Toast.makeText(this, message, Toast.LENGTH_SHORT).show();
            });
        });
    }

    @Override
    public void onPickNewFolder() {
        pick();
    }

    @Override
    public void onToneChanged(int newTone, int scrollY) {
        preferences.edit().putInt(KEY_TONE, newTone).apply();
        reopenSettingsOnRecreate = true;
        reopenSettingsScrollY = Math.max(0, scrollY);
        recreateWithTransition();
    }

    @Override
    public void onEffectModeChanged(int newEffectMode, int scrollY) {
        preferences.edit().putInt(KEY_EFFECT_MODE, SelenisTheme.sanitizeEffectMode(newEffectMode)).apply();
        reopenSettingsOnRecreate = true;
        reopenSettingsScrollY = Math.max(0, scrollY);
        recreateWithTransition();
    }

    @Override
    public void onSaveModeChanged(int newSaveMode) {
        int clean = (newSaveMode == SaveManager.MODE_OFFICIAL)
                ? SaveManager.MODE_OFFICIAL : SaveManager.MODE_ISOLATED;
        preferences.edit().putInt(KEY_SAVE_MODE, clean).apply();
        if (clean == SaveManager.MODE_OFFICIAL && !SaveManager.hasAllFilesAccess(this)) {
            SaveManagerDialog.showGlassConfirmDialog(
                    this, theme, R.drawable.ic_shield_alert,
                    theme.warnAccent, theme.warnSoftBg, theme.warnRim,
                    "开启官核模式需要所有文件访问权限",
                    "官核模式会直接读写游戏目录中的官核存档（与官核共享），系统要求先授予「所有文件访问权限」。\n\n切换模式不会删除隔离库或游戏目录中的任何存档。",
                    "前往系统设置授权",
                    "稍后授权",
                    this::onRequestAllFilesAccess,
                    this::refreshStageUi,
                    this::onTrackDialog);
            return;
        }
        Toast.makeText(this,
                clean == SaveManager.MODE_OFFICIAL
                        ? "已切换为官核模式（保留隔离库存档）"
                        : "已切换为隔离模式（保留目录官核存档）",
                Toast.LENGTH_SHORT).show();
        refreshStageUi();
    }

    @Override
    public void onRequestAllFilesAccess() {
        if (Build.VERSION.SDK_INT < 30) {
            if (!SaveManager.hasAllFilesAccess(this)) {
                requestPermissions(
                        new String[]{Manifest.permission.READ_EXTERNAL_STORAGE, Manifest.permission.WRITE_EXTERNAL_STORAGE},
                        REQ_LEGACY_STORAGE);
            } else {
                refreshStageUi();
            }
            return;
        }
        try {
            startActivityForResult(SaveManager.buildAllFilesAccessIntent(this), REQ_ALL_FILES_ACCESS);
        } catch (RuntimeException error) {
            Toast.makeText(this, "无法打开系统权限设置页，请在系统设置中手动授予所有文件访问权限", Toast.LENGTH_LONG).show();
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQ_LEGACY_STORAGE) {
            boolean granted = SaveManager.hasAllFilesAccess(this);
            if (!granted) {
                boolean anyGranted = false;
                for (int r : grantResults) {
                    if (r == PackageManager.PERMISSION_GRANTED) anyGranted = true;
                }
                if (!anyGranted) {
                    Toast.makeText(this, "未授予存储读写权限，可在系统应用设置中开启或切回隔离模式", Toast.LENGTH_LONG).show();
                }
            }
            skipNextResumeRefresh = true;
            refreshStageUi();
        }
    }

    private void recreateWithTransition() {
        recreate();
        if (theme.allowMicroAnimations()) {
            applyLegacyFadeTransition();
        }
    }

    @SuppressWarnings("deprecation")
    private void applyLegacyFadeTransition() {
        overridePendingTransition(android.R.anim.fade_in, android.R.anim.fade_out);
    }

    private void animateEntrance(View... views) {
        if (theme.isMinimalEffects()) return;
        float scale = Settings.Global.getFloat(
                getContentResolver(), Settings.Global.ANIMATOR_DURATION_SCALE, 1f);
        if (scale == 0f) return;
        if (theme.isReducedEffects()) {
            for (View v : views) {
                v.setAlpha(0f);
                v.animate().alpha(1f).setDuration(120L).start();
            }
            return;
        }
        DecelerateInterpolator ease = new DecelerateInterpolator(2.1f);
        for (int i = 0; i < views.length; i++) {
            View v = views[i];
            v.setAlpha(0f);
            v.setTranslationY(dp(12));
            v.animate()
                    .alpha(1f)
                    .translationY(0f)
                    .setStartDelay(i * 55L)
                    .setDuration(250L)
                    .setInterpolator(ease)
                    .start();
        }
    }

    private String savedTree() {
        return preferences.getString(KEY_TREE, null);
    }

    private void pick() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        if (savedTree() != null) {
            intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, Uri.parse(savedTree()));
        }
        startActivityForResult(intent, PICK_TREE);
    }

    @Override
    protected void onActivityResult(int code, int result, Intent data) {
        super.onActivityResult(code, result, data);
        if (code == REQ_ALL_FILES_ACCESS) {
            skipNextResumeRefresh = true;
            refreshStageUi();
            return;
        }
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        Uri pickedUri = data.getData();

        if (code == PICK_TREE) {
            try {
                getContentResolver().takePersistableUriPermission(pickedUri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
                String name = resolveTreeDisplayName(pickedUri);
                preferences.edit()
                        .putString(KEY_TREE, pickedUri.toString())
                        .putString(KEY_NAME, name)
                        .apply();
                upsertRecentEntry(pickedUri.toString(), name);
                skipNextResumeRefresh = true;
                refreshStageUi();
            } catch (RuntimeException e) {
                LauncherWarning.PICK_TREE.report(e);
                Toast.makeText(this, "无法保留文件夹权限，请重新选择", Toast.LENGTH_LONG).show();
            }
            return;
        }

        if (code == PICK_IMPORT_FOLDER) {
            String activeTree = savedTree();
            if (activeTree == null) return;
            String pickedLabel = resolveTreeDisplayName(pickedUri);
            File storeDir = SaveManager.isolatedStoreDir(this, activeTree);
            Toast.makeText(this, "正在扫描所选目录中的官核存档…", Toast.LENGTH_SHORT).show();
            io.execute(() -> {
                SaveManager.SaveSummary scanned = SaveManager.scanSafTreeForOfficialSaves(this, pickedUri);
                SaveManager.SaveSummary currentIso = SaveManager.inspectIsolatedStore(storeDir);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    if (currentIso.hasPendingJournal) {
                        Toast.makeText(this, "隔离库存在未完成存盘事务，请先启动一次游戏自动恢复后再导入", Toast.LENGTH_LONG).show();
                        return;
                    }
                    if (currentIso.manifestCorrupt) {
                        Toast.makeText(this, "隔离库清单异常，已中止导入以保护数据", Toast.LENGTH_LONG).show();
                        return;
                    }
                    if (!scanned.hasAnySaves()) {
                        Toast.makeText(this, "所选文件夹未检测到官核存档（BOWS/BOWG/BOWX）", Toast.LENGTH_LONG).show();
                        return;
                    }
                    if (!activeTree.equals(savedTree())) return;
                    SaveManagerDialog.showImportConfirmation(
                            this, theme, pickedLabel, scanned, currentIso,
                            () -> {
                                if (activeTree.equals(savedTree()))
                                    onImportFromGameFolder(scanned, scanned.conflictsWith(currentIso));
                            },
                            this::onTrackDialog);
                });
            });
            return;
        }

        if (code == PICK_EXPORT_FOLDER) {
            String activeTree = savedTree();
            if (activeTree == null) return;
            File storeDir = SaveManager.isolatedStoreDir(this, activeTree);
            Toast.makeText(this, "正在导出隔离存档…", Toast.LENGTH_SHORT).show();
            io.execute(() -> {
                try {
                    SaveManager.TransferResult res = SaveManager.exportIsolatedSavesToSaf(this, storeDir, pickedUri);
                    runOnUiThread(() -> {
                        if (isFinishing() || isDestroyed()) return;
                        Toast.makeText(this,
                                "已导出 " + res.filesCopied + " 个存档文件（含 " + res.slotCount + " 个槽位，"
                                        + SaveManager.formatBytes(res.totalBytes) + "）"
                                        + (res.subfolder.isEmpty() ? "" : "\n备份文件夹 " + res.subfolder),
                                Toast.LENGTH_LONG).show();
                    });
                } catch (IOException | RuntimeException error) {
                    runOnUiThread(() -> {
                        if (isFinishing() || isDestroyed()) return;
                        Toast.makeText(this, "导出失败：" + error.getMessage(), Toast.LENGTH_LONG).show();
                    });
                }
            });
        }
    }

    private String resolveTreeDisplayName(Uri tree) {
        String name = DocumentsContract.getTreeDocumentId(tree);
        Uri doc = DocumentsContract.buildDocumentUriUsingTree(tree, name);
        try (Cursor c = getContentResolver().query(doc,
                new String[]{DocumentsContract.Document.COLUMN_DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) name = c.getString(0);
        } catch (RuntimeException error) {
            LauncherWarning.TREE_LABEL.report(error);
        }
        return name;
    }

    private void launch() {
        launchWithSaveMode(currentSaveMode());
    }

    private void launchWithSaveMode(int requestedSaveMode) {
        if (launchingPlayer) return;
        String key = savedTree();
        if (key == null) return;
        // Authoritative kernel launch gate: never bypass can_launch == false
        if (activeInspection == null || !key.equals(inspectedTreeUri)) {
            Toast.makeText(this, "正在等待内核校验完成…", Toast.LENGTH_SHORT).show();
            return;
        }
        if (!activeInspection.canLaunch) {
            onOpenInspectionReport();
            return;
        }
        Uri uri = Uri.parse(key);
        boolean granted = false;
        for (UriPermission p : getContentResolver().getPersistedUriPermissions()) {
            if (p.isReadPermission() && p.getUri().equals(uri)) {
                granted = true;
                break;
            }
        }
        if (!granted) {
            Toast.makeText(this, "文件夹权限已失效，请重新选择", Toast.LENGTH_LONG).show();
            pick();
            return;
        }

        String officialSavePath = null;
        if (requestedSaveMode == SaveManager.MODE_OFFICIAL) {
            if (!SaveManager.hasAllFilesAccess(this)) {
                SaveManagerDialog.showGlassConfirmDialog(
                        this, theme, R.drawable.ic_shield_alert,
                        theme.warnAccent, theme.warnSoftBg, theme.warnRim,
                        "官核模式尚未授予文件访问权限",
                        "请先授予「所有文件访问权限」以便在游戏目录中读写官核存档，或本次临时以隔离模式启动（不删除任何存档）。",
                        "前往授权",
                        "改用隔离模式启动",
                        this::onRequestAllFilesAccess,
                        () -> launchWithSaveMode(SaveManager.MODE_ISOLATED),
                        this::onTrackDialog);
                return;
            }
            File resolvedDir = SaveManager.resolveLocalDirectory(uri);
            if (resolvedDir == null || !resolvedDir.isDirectory() || !resolvedDir.canRead() || !resolvedDir.canWrite()) {
                SaveManagerDialog.showGlassConfirmDialog(
                        this, theme, R.drawable.ic_shield_alert,
                        theme.warnAccent, theme.warnSoftBg, theme.warnRim,
                        "当前目录不支持官核直接写入",
                        "所选目录无法映射为本机可写路径（可能来自非本地存储或系统受限目录）。建议改用隔离模式启动，并按需手动导入/导出存档。",
                        "改用隔离模式启动",
                        "取消",
                        () -> launchWithSaveMode(SaveManager.MODE_ISOLATED),
                        null,
                        this::onTrackDialog);
                return;
            }
            officialSavePath = resolvedDir.getPath();
        }

        String name = preferences.getString(KEY_NAME, "");
        upsertRecentEntry(key, name);
        int backAction = resolveStoredBackAction(preferences);
        String pcTouchCompat = SelenisPlayerActivity.sanitizePcTouchCompat(
                preferences.getString(KEY_PC_TOUCH_COMPAT, SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO));
        Intent intent = new Intent(this, SelenisPlayerActivity.class)
                .putExtra(SelenisPlayerActivity.DOCUMENT_TREE, key)
                .putExtra(SelenisPlayerActivity.EXTERNAL_SERICA, preferences.getBoolean(KEY_EXTERNAL_SERICA, true))
                .putExtra(SelenisPlayerActivity.DEBUG_HUD, preferences.getBoolean(KEY_DEBUG, false))
                .putExtra(SelenisPlayerActivity.GAME_TITLE, name)
                .putExtra("orientation", preferences.getInt(KEY_ORIENTATION, ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE))
                .putExtra(SelenisPlayerActivity.BACK_ACTION, backAction)
                .putExtra(SelenisPlayerActivity.BACK_CONFIRM, backAction != SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT)
                .putExtra(SelenisPlayerActivity.PC_TOUCH_COMPAT, pcTouchCompat)
                .putExtra(SelenisPlayerActivity.REDUCED_EFFECTS, !theme.isFullEffects());
        if (officialSavePath != null) {
            intent.putExtra(SelenisPlayerActivity.SAVE_DATA_PATH, officialSavePath);
        }
        launchingPlayer = true;
        startActivity(intent);
    }

    private void seedRecentFromLegacy() {
        String existing = savedTree();
        if (existing == null || !loadRecentEntries().isEmpty()) return;
        String name = preferences.getString(KEY_NAME, existing);
        upsertRecentEntry(existing, name);
    }

    private List<RecentEntry> loadRecentEntries() {
        List<RecentEntry> list = new ArrayList<>();
        String raw = preferences.getString(KEY_RECENT, null);
        if (raw == null || raw.isEmpty()) return list;
        try {
            JSONArray array = new JSONArray(raw);
            for (int i = 0; i < array.length(); i++) {
                JSONObject obj = array.optJSONObject(i);
                if (obj == null) continue;
                String uri = obj.optString("uri", "");
                String name = obj.optString("name", uri);
                if (!uri.isEmpty()) {
                    list.add(new RecentEntry(uri, name, obj.optLong("lastUsed", 0L)));
                }
            }
        } catch (JSONException error) {
            LauncherWarning.LIBRARY_READ.report(error);
        }
        return list;
    }

    private void saveRecentEntries(List<RecentEntry> entries) {
        JSONArray array = new JSONArray();
        for (RecentEntry e : entries) {
            try {
                JSONObject obj = new JSONObject();
                obj.put("uri", e.uri);
                obj.put("name", e.name);
                obj.put("lastUsed", e.lastUsed);
                array.put(obj);
            } catch (JSONException error) {
                LauncherWarning.LIBRARY_WRITE.report(error);
            }
        }
        preferences.edit().putString(KEY_RECENT, array.toString()).apply();
    }

    private void upsertRecentEntry(String uri, String name) {
        List<RecentEntry> entries = loadRecentEntries();
        List<RecentEntry> updated = new ArrayList<>();
        updated.add(new RecentEntry(uri, name, System.currentTimeMillis()));
        for (RecentEntry e : entries) {
            if (!e.uri.equals(uri)) updated.add(e);
        }
        while (updated.size() > MAX_RECENT) {
            RecentEntry dropped = updated.remove(updated.size() - 1);
            releaseUriQuietly(dropped.uri);
        }
        saveRecentEntries(updated);
    }

    private void removeRecentEntry(RecentEntry target) {
        List<RecentEntry> entries = loadRecentEntries();
        List<RecentEntry> remaining = new ArrayList<>();
        for (RecentEntry e : entries) {
            if (!e.uri.equals(target.uri)) remaining.add(e);
        }
        saveRecentEntries(remaining);
        releaseUriQuietly(target.uri);
        if (target.uri.equals(savedTree())) {
            SharedPreferences.Editor ed = preferences.edit();
            if (remaining.isEmpty()) {
                ed.remove(KEY_TREE).remove(KEY_NAME);
            } else {
                RecentEntry next = remaining.get(0);
                ed.putString(KEY_TREE, next.uri).putString(KEY_NAME, next.name);
            }
            ed.apply();
        }
        refreshStageUi();
    }

    private void releaseUriQuietly(String uri) {
        try {
            getContentResolver().releasePersistableUriPermission(
                    Uri.parse(uri), Intent.FLAG_GRANT_READ_URI_PERMISSION);
        } catch (SecurityException | IllegalArgumentException error) {
            LauncherWarning.TREE_RELEASE.report(error);
        }
    }

    private boolean hasBundledSerica() {
        String libDir = getApplicationInfo().nativeLibraryDir;
        return libDir != null && new File(libDir, "libserica.so").isFile();
    }

    private Bitmap decodeSampledFile(File file, int maxDim) {
        try {
            BitmapFactory.Options bounds = new BitmapFactory.Options();
            bounds.inJustDecodeBounds = true;
            BitmapFactory.decodeFile(file.getPath(), bounds);
            if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null;
            BitmapFactory.Options opts = new BitmapFactory.Options();
            opts.inSampleSize = computeSampleSize(bounds.outWidth, bounds.outHeight, maxDim);
            opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
            return BitmapFactory.decodeFile(file.getPath(), opts);
        } catch (RuntimeException | OutOfMemoryError error) {
            if (error instanceof OutOfMemoryError) android.util.Log.w("Selenis", "COVER_MEMORY");
            else LauncherWarning.COVER_FILE.report(error);
            return null;
        }
    }

    private Bitmap decodeSampledUri(Uri uri, int maxDim) {
        try {
            BitmapFactory.Options bounds = new BitmapFactory.Options();
            bounds.inJustDecodeBounds = true;
            try (InputStream in = getContentResolver().openInputStream(uri)) {
                if (in == null) return null;
                BitmapFactory.decodeStream(in, null, bounds);
            }
            if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null;
            BitmapFactory.Options opts = new BitmapFactory.Options();
            opts.inSampleSize = computeSampleSize(bounds.outWidth, bounds.outHeight, maxDim);
            opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
            try (InputStream in = getContentResolver().openInputStream(uri)) {
                if (in == null) return null;
                return BitmapFactory.decodeStream(in, null, opts);
            }
        } catch (IOException | RuntimeException | OutOfMemoryError error) {
            if (error instanceof OutOfMemoryError) android.util.Log.w("Selenis", "COVER_MEMORY");
            else LauncherWarning.COVER_DOCUMENT.report(error);
            return null;
        }
    }

    private static int computeSampleSize(int w, int h, int maxDim) {
        int sample = 1;
        int longest = Math.max(w, h);
        while (longest / (sample * 2) >= maxDim) sample *= 2;
        return sample;
    }

    private static File findLatestImageFile(File dir, int maxDepth) {
        if (!dir.isDirectory() || maxDepth < 0) return null;
        File[] children = dir.listFiles();
        if (children == null) return null;
        File best = null;
        long bestScore = -1;
        for (File f : children) {
            if (f.isFile() && f.length() >= 4096 && isImageName(f.getName().toLowerCase(Locale.ROOT))) {
                long score = coverPriority(f.getName().toLowerCase(Locale.ROOT), f.lastModified());
                if (score > bestScore) {
                    bestScore = score;
                    best = f;
                }
            } else if (f.isDirectory() && maxDepth > 0) {
                File nested = findLatestImageFile(f, maxDepth - 1);
                if (nested != null) {
                    long score = coverPriority(nested.getName().toLowerCase(Locale.ROOT), nested.lastModified());
                    if (score > bestScore) {
                        bestScore = score;
                        best = nested;
                    }
                }
            }
        }
        return best;
    }

    private static boolean isImageName(String lower) {
        return lower.endsWith(".png") || lower.endsWith(".jpg") || lower.endsWith(".jpeg") || lower.endsWith(".webp");
    }

    private static long coverPriority(String lower, long modified) {
        long base = Math.max(0L, modified);
        // Prefer full-resolution Artemis "_l.png" save thumbnails over tiny sibling ".png" thumbnails.
        if (lower.contains("_l.")) base += 60_000L;
        if (lower.startsWith("cover.") || lower.startsWith("title.")) return Long.MAX_VALUE / 2 + base;
        if (lower.startsWith("save") || lower.startsWith("auto")) return Long.MAX_VALUE / 4 + base;
        return base;
    }

    static String sha256Hex(String value) {
        try {
            byte[] bytes = MessageDigest.getInstance("SHA-256").digest(value.getBytes(StandardCharsets.UTF_8));
            StringBuilder out = new StringBuilder(64);
            for (byte b : bytes) {
                out.append(Character.forDigit((b & 255) >> 4, 16))
                        .append(Character.forDigit(b & 15, 16));
            }
            return out.toString();
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
    }

    private int dp(float value) {
        return SelenisTheme.dp(this, value);
    }
}
