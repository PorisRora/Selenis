// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.Manifest;
import android.app.Activity;
import android.app.Dialog;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.text.TextUtils;
import android.view.DisplayCutout;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import com.tyranor.runtime.selenis.GameInspection;
import com.tyranor.runtime.selenis.SelenisHost;
import com.tyranor.runtime.selenis.SelenisPlayerActivity;
import org.selenis.player.LibraryNavigation.Panel;
import org.selenis.player.LibraryNavigation.Selection;
import org.selenis.player.LibraryNavigation.Target;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Adaptive launcher for Selenis. Artwork never hosts interactive controls.
 * Supports nocturnal & daylight ivory light themes, performance-tiered ambient
 * moonlight particles (完整 / 淡化 / 极简), isolated vs official save modes with
 * strictly manual save import/export, and kernel-authoritative nativeInspect gating.
 */
public final class LauncherActivity extends Activity implements SettingsDialog.Host {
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
    static final String KEY_FRAME_RATE = "frame_rate";
    static final String KEY_ORIENTATION = "screen_orientation";
    static final String KEY_BACK_CONFIRM = "back_confirm";
    static final String KEY_BACK_ACTION = "back_action";
    static final String KEY_PC_TOUCH_COMPAT = "pc_touch_compat";
    private static final String KEY_SELECTION = "library_selection_revision";
    private static final String STATE_PICKER = "library_picker";
    private static final String STATE_PANEL = "library_panel";
    private static final String KEY_RECENT = "recent_games";
    private static final String STATE_REOPEN_SETTINGS = "reopen_settings";
    private static final String STATE_SETTINGS_PAGE = "settings_page";
    private static final String STATE_SETTINGS_SCROLL_Y = "settings_scroll_y";

    private final ExecutorService io = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "SelenisStageLoader");
        t.setDaemon(true);
        return t;
    });
    private final AtomicInteger probeGeneration = new AtomicInteger();
    // Artwork must not queue behind a slow document provider or cancel a game probe.
    private final ExecutorService sceneIo = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "SelenisThemeLoader");
        t.setDaemon(true);
        return t;
    });
    private final AtomicInteger sceneGeneration = new AtomicInteger();
    private final List<Runnable> paletteBindings = new ArrayList<>();
    private final LibraryNavigation navigation = new LibraryNavigation();
    private Selection inspectedSelection;
    private int cacheOffer;
    private int selectedTone;
    private boolean resumed;

    // Only the small covers already decoded for this activity. Never open all library trees.
    private final Map<String, Bitmap> libraryCovers = new HashMap<>();
    private SharedPreferences preferences;
    private SelenisTheme theme;
    private boolean sericaBundled;
    private boolean landscape;
    private boolean skipNextResumeRefresh;
    private boolean probeInFlight;
    private boolean launchingPlayer;
    private HomeCard homeCard;
    private SettingsDialog activeSettings;
    private LinearLayout libraryCard;
    private Dialog activeInspectionDialog;
    private Runnable unregisterBack;
    private int lastSettingsPage = SettingsDialog.PLAYBACK;
    private final int[] touchOrigin = new int[2];
    private float pressX, pressY;
    private boolean outsidePress, draggedOutside;

    private final List<Dialog> trackedDialogs = new ArrayList<>();
    private GameInspection activeInspection;
    private String inspectedTreeUri;
    private SaveManager.SaveSummary isolatedSaveSummary = SaveManager.SaveSummary.empty();
    private SaveManager.SaveSummary gameOfficialSaveSummary = SaveManager.SaveSummary.empty();
    private boolean showingCover;

    private CelestialStage ambientBackdrop;
    private StageBackdrop.HeroStageArtworkView heroArtwork;
    private final StageBackdrop.Studio sceneStudio = new StageBackdrop.Studio();
    private ImageView wordmark;
    private LinearLayout tools;
    private ColorDrawable windowColor;
    private LinearLayout centerShell;
    private LinearLayout stageColumn;
    private ScrollView stageFrame;
    private LinearLayout intro;
    private LinearLayout settingsBtn;
    private int lastInsetLeft;
    private int lastInsetTop;
    private int lastInsetRight;
    private int lastInsetBottom;
    private int lastRootW = -1;
    private int lastRootH = -1;

    private enum StageStatus { NEUTRAL, READY, SERICA, WARNING, BLOCKED }
    private StageStatus stageStatus;
    private LinearLayout statusPill;
    private View statusDot;
    private TextView statusPillText;
    private ImageView statusPillChevron;
    private TextView heroTitle;
    private ImageView previousGame, nextGame;
    private TextView heroSubtitle;

    private LinearLayout primaryButton;
    private ImageView primaryIcon;
    private TextView primaryLabel;
    private LinearLayout secondaryButton;
    private ImageView secondaryIcon;
    private TextView secondaryLabel;
    private LinearLayout stageActions;
    private LinearLayout savePill;
    private View savePillDot;
    private LinearLayout libraryPill;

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
        final Bitmap preview;
        final boolean coverFromFolder;

        StageProbe(String treeUri, GameInspection inspection,
                   SaveManager.SaveSummary isolatedSaves, SaveManager.SaveSummary officialSaves,
                   Bitmap cover, Bitmap preview, boolean coverFromFolder) {
            this.treeUri = treeUri;
            this.inspection = inspection;
            this.isolatedSaves = isolatedSaves;
            this.officialSaves = officialSaves;
            this.cover = cover;
            this.preview = preview;
            this.coverFromFolder = coverFromFolder;
        }
    }

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        preferences = getSharedPreferences("player", MODE_PRIVATE);
        int tone = preferences.getInt(KEY_TONE, SelenisTheme.DEFAULT_TONE);
        int effectMode = preferences.getInt(KEY_EFFECT_MODE, SelenisTheme.EFFECT_FULL);
        theme = SelenisTheme.resolve(tone, effectMode);
        selectedTone = theme.tone;
        sericaBundled = hasBundledSerica();
        seedRecentFromLegacy();
        Bundle picker = state == null ? null : state.getBundle(STATE_PICKER);
        if (picker != null) {
            int code = picker.getInt("code");
            if (code == PICK_TREE || code == PICK_IMPORT_FOLDER || code == PICK_EXPORT_FOLDER) {
                navigation.startPicker(code, restoredSelection(picker));
            }
        }

        Bundle panel = state == null ? null : state.getBundle(STATE_PANEL);
        if (panel != null) {
            navigation.rememberPanel(panel.getBoolean("library") ? Panel.LIBRARY : Panel.SAVES,
                    restoredSelection(panel));
        }
        windowColor = new ColorDrawable(theme.canvasBottom);
        getWindow().setBackgroundDrawable(windowColor);

        Rect winBounds = currentWindowBounds();
        int screenW = winBounds.width();
        int screenH = winBounds.height();
        landscape = screenW > screenH;

        FrameLayout root = new FrameLayout(this);
        root.setMotionEventSplittingEnabled(false);
        heroArtwork = new StageBackdrop.HeroStageArtworkView(this, theme, landscape);
        root.addView(heroArtwork, new FrameLayout.LayoutParams(-1, -1));
        // The system bars and the controls use insets. The illustration extends under both.
        ambientBackdrop = new CelestialStage(this, theme, landscape);
        root.addView(ambientBackdrop, new FrameLayout.LayoutParams(-1, -1));
        heroArtwork.attachLights(ambientBackdrop);
        requestScene(selectedTone);

        centerShell = new LinearLayout(this);
        centerShell.setOrientation(LinearLayout.VERTICAL);
        centerShell.setGravity(landscape ? Gravity.START | Gravity.CENTER_VERTICAL : Gravity.CENTER);
        centerShell.setClipChildren(false);
        centerShell.setClipToPadding(false);
        int basePadH = dp(landscape ? 36 : 20);
        int basePadV = dp(landscape ? 22 : 24);
        centerShell.setPadding(basePadH, basePadV, basePadH, basePadV);

        // The safe column contains interactive controls only. The art can bleed into the cutout area.
        stageColumn = new LinearLayout(this);
        stageColumn.setOrientation(LinearLayout.VERTICAL);
        stageColumn.setGravity(Gravity.CENTER_HORIZONTAL);
        stageColumn.setClipChildren(false);
        stageColumn.setClipToPadding(false);

        wordmark = new ImageView(this);
        bindPalette(() -> wordmark.setImageResource(
                theme.dark ? R.drawable.selenis_wordmark_dark : R.drawable.selenis_wordmark_light));
        wordmark.setScaleType(landscape ? ImageView.ScaleType.FIT_START : ImageView.ScaleType.FIT_CENTER);
        wordmark.setContentDescription("Selenis");
        stageColumn.addView(wordmark, new LinearLayout.LayoutParams(-1, -2));

        stageFrame = buildReadingStage();
        stageColumn.addView(stageFrame, new LinearLayout.LayoutParams(-1, -2));
        buildDock();
        stageColumn.addView(tools, new LinearLayout.LayoutParams(-1, -2));
        centerShell.addView(stageColumn, new LinearLayout.LayoutParams(-2, -2));
        root.addView(centerShell, new FrameLayout.LayoutParams(-1, -1));

        Rect region = new Rect();
        Runnable alignArtwork = () -> {
            if (!homeCard.isLaidOut() || !tools.isLaidOut()) return;
            homeCard.copyEdge(region);
            if (region.isEmpty()) return;
            root.offsetDescendantRectToMyCoords(homeCard, region);
            int edge = region.right, footer = region.top;
            int header = lastInsetTop;
            if (!landscape && wordmark.getVisibility() == View.VISIBLE) {
                wordmark.getDrawingRect(region);
                root.offsetDescendantRectToMyCoords(wordmark, region);
                header = Math.max(header, region.bottom);
            }
            heroArtwork.reserve(landscape ? edge : 0, header, Math.min(root.getHeight(), footer),
                    lastInsetRight, lastInsetTop, lastInsetBottom);
            tools.invalidate();
        };
        root.getViewTreeObserver().addOnGlobalLayoutListener(alignArtwork::run);
        homeCard.onEdgeMoved(alignArtwork);
        stageFrame.getViewTreeObserver().addOnScrollChangedListener(() -> {
            alignArtwork.run();
            homeCard.invalidate();
        });

        applyStageGeometry(screenW, screenH, 0, 0, 0, 0);

        root.setOnApplyWindowInsetsListener((v, insets) -> {
            int top, bottom, left, right;
            if (Build.VERSION.SDK_INT >= 30) {
                // A transient swipe of the system bars must not move the artwork.
                int types = WindowInsets.Type.displayCutout() | WindowInsets.Type.mandatorySystemGestures()
                        | WindowInsets.Type.captionBar();
                if (isInMultiWindowMode()) types |= WindowInsets.Type.systemBars();
                android.graphics.Insets limits = insets.getInsetsIgnoringVisibility(types);
                top = limits.top;
                bottom = limits.bottom;
                left = limits.left;
                right = limits.right;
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
            animateEntrance(wordmark, stageFrame, tools);
        } else if (state.getBoolean(STATE_REOPEN_SETTINGS, false)) {
            int savedPage = state.getInt(STATE_SETTINGS_PAGE, SettingsDialog.PLAYBACK);
            int savedScrollY = state.getInt(STATE_SETTINGS_SCROLL_Y, 0);
            openSettings(false, savedPage, savedScrollY);
        }
    }

    private static Bundle saveSelection(Selection selection) {
        Bundle state = new Bundle();
        state.putString("tree", selection.tree);
        state.putInt("mode", selection.mode);
        state.putLong("revision", selection.revision);
        return state;
    }

    private static Selection restoredSelection(Bundle state) {
        return new Selection(state.getString("tree"), state.getInt("mode"), state.getLong("revision"));
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        Selection selection = navigation.pickerSelection();
        if (selection != null) {
            Bundle picker = saveSelection(selection);
            picker.putInt("code", navigation.pickerCode());
            outState.putBundle(STATE_PICKER, picker);
        }
        if (activeSettings != null) {
            outState.putBoolean(STATE_REOPEN_SETTINGS, true);
            outState.putInt(STATE_SETTINGS_PAGE, activeSettings.page);
            outState.putInt(STATE_SETTINGS_SCROLL_Y, activeSettings.content.getScrollY());
        } else {
            Panel panel = navigation.savedPanel();
            Selection owner = navigation.savedOwner();
            if (libraryCard != null) {
                panel = Panel.LIBRARY;
                owner = selection();
            }
            if (panel != Panel.NONE && owner != null) {
                Bundle sheet = saveSelection(owner);
                sheet.putBoolean("library", panel == Panel.LIBRARY);
                outState.putBundle(STATE_PANEL, sheet);
            }
        }
    }

    private boolean over(View view, float x, float y) {
        view.getLocationOnScreen(touchOrigin);
        int localX = (int) x - touchOrigin[0];
        int localY = (int) y - touchOrigin[1];
        if (view == homeCard) return homeCard.contains(localX, localY);
        return localX >= 0 && localY >= 0 && localX < view.getWidth() && localY < view.getHeight();
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            navigation.clearAction();
            pressX = event.getRawX();
            pressY = event.getRawY();
            outsidePress = panelOpen() && !over(tools, pressX, pressY) && !over(homeCard, pressX, pressY);
            draggedOutside = false;
        }
        // Consume the entire outside gesture. Its UP must never reach the launch button.
        if (outsidePress) {
            int slop = android.view.ViewConfiguration.get(this).getScaledTouchSlop();
            draggedOutside |= event.getPointerCount() != 1 || Math.abs(pressX - event.getRawX()) > slop
                    || Math.abs(pressY - event.getRawY()) > slop;
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                outsidePress = false;
                if (action == MotionEvent.ACTION_UP && !draggedOutside) collapseCard();
            }
            return true;
        }
        return super.dispatchTouchEvent(event);
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (event.getAction() == KeyEvent.ACTION_DOWN) navigation.clearAction();
        return super.dispatchKeyEvent(event);
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        launchingPlayer = false;
        configureWindowBars();
        if (ambientBackdrop != null) {
            ambientBackdrop.setAnimationActive(true);
        }
        if (skipNextResumeRefresh) {
            skipNextResumeRefresh = false;
        } else {
            // A visible save pane rebinds to the new scan in place.
            refreshStageUi();
        }
        restorePanel();
    }

    private void restorePanel() {
        if (!resumed || launchingPlayer || isFinishing() || isDestroyed()) return;
        Panel panel = navigation.takePanel(selection());
        if (panel == Panel.NONE) return;
        for (Dialog open : trackedDialogs) if (open.isShowing()) return;
        if (panelOpen()) return;
        if (panel == Panel.LIBRARY) openLibrary(false);
        else if (panel == Panel.SAVES) openSettings(false, SettingsDialog.SAVES, 0);
    }

    @Override
    protected void onPause() {
        resumed = false;
        navigation.clearAction();
        cacheOffer++;
        if (heroArtwork != null) heroArtwork.finishTransition();
        if (homeCard != null) homeCard.settle();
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
        sceneGeneration.incrementAndGet();
        sceneIo.shutdownNow();
        for (Dialog d : new ArrayList<>(trackedDialogs)) {
            try {
                if (d != null && d.isShowing()) d.dismiss();
            } catch (RuntimeException error) {
                LauncherWarning.LAUNCHER_DISMISS.report(error);
            }
        }
        trackedDialogs.clear();
        if (unregisterBack != null) unregisterBack.run();
        unregisterBack = null;
        activeSettings = null;
        libraryCard = null;
        activeInspectionDialog = null;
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

    private void applyStageGeometry(int winW, int winH, int insetLeft, int insetTop, int insetRight, int insetBottom) {
        if (winW <= 0 || winH <= 0) return;
        float fontScale = Math.max(1f, getResources().getConfiguration().fontScale);
        StageLayout m = new StageLayout(winW, winH, Math.max(0, insetLeft), Math.max(0, insetTop),
                Math.max(0, insetRight), Math.max(0, insetBottom),
                getResources().getDisplayMetrics().density, fontScale, landscape);
        centerShell.setPadding(m.outerStart, m.outerTop, m.outerEnd, m.outerBottom);
        ViewGroup.LayoutParams column = stageColumn.getLayoutParams();
        column.width = m.columnWidth;
        column.height = m.columnHeight;
        stageColumn.setLayoutParams(column);
        wordmark.setVisibility(m.logoHeight > 0 ? View.VISIBLE : View.GONE);
        wordmark.setLayoutParams(new LinearLayout.LayoutParams(-1, m.logoHeight));
        LinearLayout.LayoutParams middle = new LinearLayout.LayoutParams(-1, m.bodyHeight);
        middle.topMargin = m.logoGap;
        stageFrame.setLayoutParams(middle);
        homeCard.setPanelHeight(m.panelHeight);
        sizeDock(m);
        if (landscape) {
            applyLandscapeChromeDensity(m, fontScale);
        } else {
            boolean shortWindow = m.compact;
            int targetW = m.columnWidth;
            statusPillText.setMaxWidth(Math.max(dp(70), targetW - dp(100)));
            int gutter = dp(targetW < dp(325) || shortWindow ? 16 : 23);
            sizeFolderButton(targetW - 2 * gutter, dp(52));
            primaryLabel.setAutoSizeTextTypeUniformWithConfiguration(11, 16, 1,
                    android.util.TypedValue.COMPLEX_UNIT_SP);
            intro.setPadding(gutter, dp(shortWindow ? 13 : 21), gutter, dp(shortWindow ? 16 : 22));
            primaryButton.setPadding(dp(8), 0, dp(8), 0);
            LinearLayout.LayoutParams gap = (LinearLayout.LayoutParams) stageActions.getLayoutParams();
            gap.topMargin = dp(shortWindow ? 13 : 20);
            stageActions.setLayoutParams(gap);
            heroTitle.setTextSize((shortWindow ? 22 : targetW < dp(330) ? 25 : 27) / Math.max(1f, fontScale / 1.3f));
            heroTitle.setMaxLines(shortWindow ? 1 : 2);
            heroSubtitle.setMaxLines(shortWindow ? 2 : 3);
        }
    }

    private void applyLandscapeChromeDensity(StageLayout m, float fontScale) {
        int controls = m.columnWidth;
        boolean compact = m.compact;
        boolean narrow = controls < dp(327 * fontScale);
        boolean shortStage = m.bodyHeight < dp(237 * Math.min(1.3f, fontScale));
        int gutter = dp(shortStage ? 15 : controls < dp(315) ? 18 : 24);
        int contentWidth = controls - 2 * gutter;
        intro.setPadding(gutter, dp(shortStage ? 13 : compact ? 17 : 22),
                gutter, dp(shortStage ? 14 : compact ? 18 : 23));
        heroTitle.setTextSize((shortStage ? 22 : compact ? 25 : 29) / Math.max(1f,fontScale/1.20f));
        heroTitle.setMaxLines(m.bodyHeight >= dp(300) && fontScale <= 1.25f ? 2 : 1);
        heroSubtitle.setTextSize((narrow ? 13 : 14f) / Math.max(1f,fontScale/1.25f));
        heroSubtitle.setMaxLines(shortStage ? 1 : 2);
        LinearLayout.LayoutParams gap = (LinearLayout.LayoutParams)stageActions.getLayoutParams();
        gap.topMargin = dp(shortStage ? 12 : compact ? 15 : 21);
        stageActions.setLayoutParams(gap);
        int buttonH = dp(shortStage || compact ? 48 : 52);
        sizeFolderButton(contentWidth, buttonH);
        ViewGroup.LayoutParams first = primaryButton.getLayoutParams();
        first.height = buttonH;
        first.width = 0;
        primaryButton.setLayoutParams(first);
        primaryButton.setPadding(dp(8), 0, dp(10), 0);
        primaryLabel.setTextSize(narrow ? 14 : 15.5f);
        primaryLabel.setAutoSizeTextTypeUniformWithConfiguration(10, narrow ? 14 : 16, 1,
                android.util.TypedValue.COMPLEX_UNIT_SP);
        statusPillText.setMaxWidth(Math.max(dp(70),contentWidth - dp(64)));
    }

    private void sizeFolderButton(int available, int height) {
        float scale = Math.max(1f, getResources().getConfiguration().fontScale);
        boolean roomy = available >= dp(274 * scale);
        LinearLayout.LayoutParams lp = (LinearLayout.LayoutParams) secondaryButton.getLayoutParams();
        lp.height = height;
        lp.width = roomy ? ViewGroup.LayoutParams.WRAP_CONTENT : Math.max(dp(56), Math.round(available * .39f));
        lp.setMarginStart(dp(roomy ? 11 : 8));
        secondaryButton.setLayoutParams(lp);
        secondaryButton.setPadding(dp(roomy ? 14 : 3), 0, dp(roomy ? 14 : 3), 0);
        secondaryIcon.setVisibility(roomy ? View.VISIBLE : View.GONE);
        LinearLayout.LayoutParams text = (LinearLayout.LayoutParams) secondaryLabel.getLayoutParams();
        text.setMarginStart(dp(roomy ? 7 : 0));
        secondaryLabel.setLayoutParams(text);
        secondaryLabel.setText(available < dp(226 * scale) ? "目录" : "切换目录");
        secondaryLabel.setAutoSizeTextTypeUniformWithConfiguration(10, 14, 1,
                android.util.TypedValue.COMPLEX_UNIT_SP);
    }

    private void sizeDock(StageLayout m) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, m.dockHeight);
        lp.topMargin = m.dockGap;
        tools.setLayoutParams(lp);
        for (int i = 0; i < tools.getChildCount(); i++) {
            LinearLayout item = (LinearLayout) tools.getChildAt(i);
            item.setOrientation(m.stackedTools ? LinearLayout.VERTICAL : LinearLayout.HORIZONTAL);
            TextView caption = (TextView) item.getChildAt(1);
            LinearLayout.LayoutParams text = (LinearLayout.LayoutParams) caption.getLayoutParams();
            text.setMarginStart(m.stackedTools ? 0 : dp(7));
            text.topMargin = m.stackedTools ? dp(2) : 0;
            caption.setLayoutParams(text);
            caption.setTextSize((m.stackedTools ? 12f : 14f)
                    / Math.max(1f, getResources().getConfiguration().fontScale / 1.25f));
        }
    }

    private void updateLibraryPillLabel(int count) {
        libraryPill.setContentDescription("游戏库（" + count + "）");
    }

    @SuppressWarnings("deprecation")
    private Rect readLegacySystemWindowInsets(WindowInsets insets) {
        if (isInMultiWindowMode()) {
            return new Rect(insets.getSystemWindowInsetLeft(), insets.getSystemWindowInsetTop(),
                    insets.getSystemWindowInsetRight(), insets.getSystemWindowInsetBottom());
        }
        Rect limits = new Rect();
        DisplayCutout cutout = insets.getDisplayCutout();
        if (cutout != null) {
            limits.set(cutout.getSafeInsetLeft(), cutout.getSafeInsetTop(),
                    cutout.getSafeInsetRight(), cutout.getSafeInsetBottom());
        }
        if (Build.VERSION.SDK_INT >= 29) {
            android.graphics.Insets mandatory = insets.getMandatorySystemGestureInsets();
            limits.set(Math.max(limits.left, mandatory.left), Math.max(limits.top, mandatory.top),
                    Math.max(limits.right, mandatory.right), Math.max(limits.bottom, mandatory.bottom));
        }
        return limits;
    }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused && theme != null && !isFinishing() && !isDestroyed()) configureWindowBars();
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
                if (!isInMultiWindowMode()) {
                    controller.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                    controller.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                }
            }
        } else {
            int flags = View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION;
            if (!theme.dark) {
                flags |= View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
            }
            if (!isInMultiWindowMode()) {
                flags |= View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY;
            }
            window.getDecorView().setSystemUiVisibility(flags);
        }
    }

    // Keep the live controls, focus, scroll positions and launch actions intact.
    // These bindings read only the current palette, never a document tree.
    private void bindPalette(Runnable update) {
        paletteBindings.add(update);
        update.run();
    }

    private void buildDock() {
        tools = new LinearLayout(this);
        tools.setOrientation(LinearLayout.HORIZONTAL);
        tools.setBaselineAligned(false);
        tools.setMotionEventSplittingEnabled(false);
        tools.setPadding(dp(3), dp(3), dp(3), dp(3));
        tools.setAccessibilityPaneTitle("快捷操作");
        bindPalette(() -> tools.setBackground(theme.toolbarBackground(this, heroArtwork)));

        libraryPill = tool(R.drawable.ic_library, "游戏库", v -> openLibrary(true));
        savePill = tool(R.drawable.ic_save, "存档", v -> onOpenSaveManager());
        settingsBtn = tool(R.drawable.ic_settings, "设置", v -> openSettings());
    }

    private LinearLayout tool(int iconId, String title, View.OnClickListener listener) {
        LinearLayout action = new LinearLayout(this);
        action.setBaselineAligned(false);
        action.setGravity(Gravity.CENTER);
        action.setFocusable(true);
        action.setTooltipText(title);
        action.setContentDescription(title);
        action.setOnClickListener(v -> {
            if (action.isSelected()) collapseCard();
            else listener.onClick(v);
        });
        FrameLayout symbol = new FrameLayout(this);
        symbol.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS);
        ImageView icon = new ImageView(this);
        icon.setScaleType(ImageView.ScaleType.FIT_CENTER);
        symbol.addView(icon, new FrameLayout.LayoutParams(dp(20), dp(20), Gravity.CENTER));
        if (iconId == R.drawable.ic_save) {
            savePillDot = new View(this);
            savePillDot.setVisibility(View.GONE);
            symbol.addView(savePillDot, new FrameLayout.LayoutParams(dp(6), dp(6), Gravity.TOP | Gravity.END));
        }
        action.addView(symbol, new LinearLayout.LayoutParams(dp(26), dp(24)));
        TextView label = new TextView(this);
        label.setText(title);
        label.setSingleLine(true);
        label.setIncludeFontPadding(false);
        label.setGravity(Gravity.CENTER);
        label.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        label.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        action.addView(label, new LinearLayout.LayoutParams(-2, -2));
        bindPalette(() -> {
            action.setBackground(theme.selectableRowBackground(this, 24, action.isSelected()));
            SelenisTheme.attachPressScale(action, theme.effectMode);
            icon.setImageDrawable(theme.tintedIcon(this, iconId, theme.textPrimary, 20));
            label.setTextColor(theme.textPrimary);
        });
        tools.addView(action, new LinearLayout.LayoutParams(0, -1, 1f));
        return action;
    }

    StageBackdrop.HeroStageArtworkView backdrop() {
        return heroArtwork;
    }

    private ScrollView buildReadingStage() {
        intro = new LinearLayout(this);
        intro.setOrientation(LinearLayout.VERTICAL);
        homeCard = new HomeCard(this, intro);
        bindPalette(() -> homeCard.style(theme, heroArtwork));
        heroArtwork.attachLandingPane(homeCard);
        intro.setClipChildren(false);
        intro.setClipToPadding(false);
        LinearLayout caption = new LinearLayout(this);
        caption.setOrientation(LinearLayout.VERTICAL);
        caption.setGravity(landscape ? Gravity.START : Gravity.CENTER_HORIZONTAL);

        statusPill = buildStatusPill();
        caption.addView(statusPill, new LinearLayout.LayoutParams(-2, -2));
        heroTitle = new TextView(this);
        bindPalette(() -> heroTitle.setTextColor(theme.textPrimary));
        heroTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        heroTitle.setAccessibilityHeading(true);
        heroTitle.setLetterSpacing(.012f);
        heroTitle.setTextSize(32);
        heroTitle.setGravity(landscape ? Gravity.START : Gravity.CENTER_HORIZONTAL);
        heroTitle.setBreakStrategy(android.text.Layout.BREAK_STRATEGY_BALANCED);
        heroTitle.setMaxLines(2);
        heroTitle.setEllipsize(TextUtils.TruncateAt.END);
        heroTitle.setIncludeFontPadding(false);
        LinearLayout.LayoutParams titleLp = new LinearLayout.LayoutParams(-1, -2);
        titleLp.topMargin = dp(10);
        LinearLayout title = new LinearLayout(this);
        title.setOrientation(LinearLayout.HORIZONTAL);
        title.setBaselineAligned(false);
        title.setGravity(Gravity.CENTER_VERTICAL);
        previousGame = stepButton(-1, "上一部作品");
        nextGame = stepButton(1, "下一部作品");
        title.addView(previousGame, new LinearLayout.LayoutParams(dp(48), dp(48)));
        title.addView(heroTitle, new LinearLayout.LayoutParams(0, -2, 1));
        title.addView(nextGame, new LinearLayout.LayoutParams(dp(48), dp(48)));
        caption.addView(title, titleLp);

        heroSubtitle = new TextView(this);
        heroSubtitle.setTextColor(theme.textSecondary);
        heroSubtitle.setTextSize(14);
        heroSubtitle.setGravity(landscape ? Gravity.START : Gravity.CENTER_HORIZONTAL);
        heroSubtitle.setLetterSpacing(.01f);
        heroSubtitle.setBreakStrategy(android.text.Layout.BREAK_STRATEGY_BALANCED);
        heroSubtitle.setLineSpacing(0f, 1.10f);
        heroSubtitle.setMaxLines(2);
        heroSubtitle.setEllipsize(TextUtils.TruncateAt.END);
        heroSubtitle.setOnClickListener(v -> {
            if (activeInspection == null) return;
            if (activeInspection.canLaunch && activeInspection.transportState == GameInspection.TransportState.KERNEL_VERIFIED
                    && !activeInspection.hasUiWarning()) onOpenSaveManager();
            else onOpenInspectionReport();
        });
        heroSubtitle.setClickable(false);
        heroSubtitle.setEnabled(false);
        LinearLayout.LayoutParams description = new LinearLayout.LayoutParams(-1, -2);
        description.topMargin = dp(6);
        caption.addView(heroSubtitle,description);
        intro.addView(caption,new LinearLayout.LayoutParams(-1,-2));
        stageActions = new LinearLayout(this);
        stageActions.setOrientation(LinearLayout.HORIZONTAL);
        stageActions.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        stageActions.setClipChildren(false);
        stageActions.setClipToPadding(false);
        primaryButton = buildPrimaryButton();
        secondaryButton = buildSecondaryButton("切换目录");
        secondaryButton.setFocusable(true);
        secondaryButton.setTooltipText("切换目录");
        stageActions.addView(primaryButton, new LinearLayout.LayoutParams(0, dp(52), 1f));
        LinearLayout.LayoutParams second = new LinearLayout.LayoutParams(-2, dp(52));
        second.setMarginStart(dp(12));
        stageActions.addView(secondaryButton,second);
        LinearLayout.LayoutParams actions = new LinearLayout.LayoutParams(-1,-2);
        actions.topMargin = dp(20);
        intro.addView(stageActions, actions);
        // Keep the dock fixed even on a short display with large accessibility text.
        ScrollView viewport = new ScrollView(this);
        viewport.setFillViewport(true);
        viewport.setVerticalScrollBarEnabled(false);
        viewport.setOverScrollMode(View.OVER_SCROLL_IF_CONTENT_SCROLLS);
        viewport.addView(homeCard, new FrameLayout.LayoutParams(-1, -2));
        return viewport;
    }

    private ImageView stepButton(int direction, String label) {
        ImageView button = new ImageView(this);
        button.setRotation(direction < 0 ? 180f : 0f);
        button.setScaleType(ImageView.ScaleType.CENTER);
        button.setFocusable(true);
        button.setContentDescription(label);
        button.setTooltipText(label);
        bindPalette(() -> {
            button.setBackground(theme.selectableRowBackground(this, 24, false));
            button.setImageDrawable(theme.tintedIcon(this, R.drawable.ic_chevron_right, theme.pineAccent, 22));
            SelenisTheme.attachPressScale(button, theme.effectMode);
        });
        button.setOnClickListener(v -> {
            if (panelOpen()) return;
            RecentEntry entry = LibraryNavigation.neighbor(loadRecentEntries(), savedTree(), direction);
            if (entry != null) selectRecent(entry, Target.SELECT, false);
        });
        return button;
    }

    private LinearLayout buildStatusPill() {
        LinearLayout pill = new LinearLayout(this);
        statusPill = pill;
        pill.setOrientation(LinearLayout.HORIZONTAL);
        pill.setPaddingRelative(dp(12), dp(5), dp(10), dp(5));
        pill.setMinimumHeight(dp(48));
        pill.setGravity(Gravity.CENTER_VERTICAL);
        pill.setFocusable(true);
        pill.setOnClickListener(v -> {
            if (activeInspection != null) onOpenInspectionReport();
        });
        bindPalette(() -> SelenisTheme.attachPressScale(pill, theme.effectMode));

        statusDot = new View(this);
        statusDot.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        LinearLayout.LayoutParams dLp = new LinearLayout.LayoutParams(dp(7), dp(7));
        dLp.setMarginEnd(dp(7));
        pill.addView(statusDot, dLp);

        statusPillText = new TextView(this);
        bindPalette(() -> statusPillText.setTextColor(theme.stagePillText));
        statusPillText.setTextSize(12.5f);
        statusPillText.setLetterSpacing(0.015f);
        statusPillText.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        statusPillText.setSingleLine(true);
        statusPillText.setEllipsize(TextUtils.TruncateAt.END);
        pill.addView(statusPillText);

        statusPillChevron = new ImageView(this);
        statusPillChevron.setImageDrawable(theme.tintedIcon(this, R.drawable.ic_chevron_right, theme.textSecondary, 14));
        LinearLayout.LayoutParams chLp = new LinearLayout.LayoutParams(dp(14), dp(14));
        chLp.setMarginStart(dp(4));
        statusPillChevron.setVisibility(View.GONE);
        pill.addView(statusPillChevron, chLp);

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
        statusPill.setFocusable(interactive);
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

    private void styleStatus(StageStatus status, boolean interactive) {
        stageStatus = status;
        int fill, rim, accent;
        switch (status) {
            case READY:
                fill = SelenisTheme.withAlpha(theme.readySoftBg, theme.dark ? 0xB8 : 0x98);
                rim = theme.readyRim;
                accent = theme.readyAccent;
                break;
            case SERICA:
                fill = SelenisTheme.withAlpha(theme.sericaSoftBg, theme.dark ? 0xB8 : 0x98);
                rim = theme.sericaRim;
                accent = theme.sericaAccent;
                break;
            case WARNING:
                fill = SelenisTheme.withAlpha(theme.warnSoftBg, theme.dark ? 0xC2 : 0xEE);
                rim = theme.warnRim;
                accent = theme.warnAccent;
                break;
            case BLOCKED:
                fill = SelenisTheme.withAlpha(theme.dangerSoftBg, theme.dark ? 0xC6 : 0xEE);
                rim = theme.dangerRim;
                accent = theme.dangerAccent;
                break;
            default:
                fill = SelenisTheme.withAlpha(theme.surface, 150);
                rim = theme.strokeStrong;
                accent = theme.textTertiary;
        }
        statusPill.setBackground(theme.interactiveStagePillBackground(this, fill, rim));
        setStatusDot(accent);
        setStatusPillInteractive(interactive, accent);
        heroSubtitle.setTextColor(status == StageStatus.WARNING || status == StageStatus.BLOCKED
                ? accent : theme.textSecondary);
    }

    private LinearLayout buildPrimaryButton() {
        LinearLayout btn = new LinearLayout(this);
        btn.setOrientation(LinearLayout.HORIZONTAL);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(dp(24), 0, dp(26), 0);
        bindPalette(() -> SelenisTheme.attachPressScale(btn, theme.effectMode));

        primaryIcon = new ImageView(this);
        btn.addView(primaryIcon, new LinearLayout.LayoutParams(dp(18), dp(18)));

        primaryLabel = new TextView(this);
        primaryLabel.setTextColor(theme.ctaText);
        primaryLabel.setTextSize(15);
        primaryLabel.setSingleLine(true);
        primaryLabel.setEllipsize(TextUtils.TruncateAt.END);
        primaryLabel.setLetterSpacing(.035f);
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
        btn.setOnClickListener(v -> pick());

        ImageView ic = new ImageView(this);
        secondaryIcon = ic;
        btn.addView(ic, new LinearLayout.LayoutParams(dp(17), dp(17)));

        TextView tv = new TextView(this);
        secondaryLabel = tv;
        btn.setContentDescription(label);
        tv.setText(label);
        bindPalette(() -> {
            btn.setBackground(theme.secondaryGlassButtonBackground(this));
            SelenisTheme.attachPressScale(btn, theme.effectMode);
            ic.setImageDrawable(theme.tintedIcon(this, R.drawable.ic_folder, theme.textPrimary, 17));
            tv.setTextColor(theme.textPrimary);
        });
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
        primaryButton.setFocusable(enabled);
        primaryIcon.setImageDrawable(theme.tintedIcon(this, iconRes, theme.ctaText, 18));
        stylePrimary();
        primaryLabel.setText(label);
        primaryButton.setOnClickListener(enabled ? clickListener : null);
        primaryButton.setClickable(enabled);
    }

    private void stylePrimary() {
        boolean enabled = primaryButton.isEnabled();
        primaryButton.setBackground(theme.primaryButtonBackground(this, enabled));
        int fg = enabled ? theme.ctaText : theme.ctaTextDisabled;
        if (primaryIcon.getDrawable() != null) primaryIcon.getDrawable().setTint(fg);
        primaryLabel.setTextColor(fg);
    }

    private void updateSavePill() {
        String tree = savedTree();
        if (tree == null) {
            savePillDot.setVisibility(View.GONE);
            savePill.setTooltipText("存档位置");
            savePill.setContentDescription("存档位置");
            return;
        }
        savePill.setTooltipText("存档管理");
        savePill.setContentDescription("存档管理");
        int saveMode = currentSaveMode();
        boolean showSaveState = saveMode == SaveManager.MODE_OFFICIAL
                || (gameOfficialSaveSummary != null && gameOfficialSaveSummary.hasAnySaves());
        savePillDot.setVisibility(showSaveState ? View.VISIBLE : View.GONE);
        if (saveMode == SaveManager.MODE_OFFICIAL) {
            boolean granted = SaveManager.hasAllFilesAccess(this);
            savePillDot.setBackground(theme.circleBackground(
                    granted ? theme.sericaAccent : theme.warnAccent, Color.TRANSPARENT, 0));
            savePill.setTooltipText(granted ? "官核存档" : "官核存档待授权");
            savePill.setContentDescription(granted ? "官核存档" : "官核存档待授权");
            return;
        }
        if (gameOfficialSaveSummary != null && gameOfficialSaveSummary.hasAnySaves()) {
            boolean safeImport = !isolatedSaveSummary.hasPendingJournal && !isolatedSaveSummary.manifestCorrupt
                    && gameOfficialSaveSummary.conflictError(isolatedSaveSummary) == null
                    && gameOfficialSaveSummary.conflictsWith(isolatedSaveSummary).isEmpty();
            savePillDot.setBackground(theme.circleBackground(
                    safeImport ? theme.readyAccent : theme.warnAccent, Color.TRANSPARENT, 0));
        }
    }

    private int currentSaveMode() {
        return preferences.getInt(KEY_SAVE_MODE, SaveManager.MODE_ISOLATED);
    }

    private void clearFolderPreview() {
        isolatedSaveSummary = SaveManager.SaveSummary.empty();
        gameOfficialSaveSummary = SaveManager.SaveSummary.empty();
        showingCover = false;
        heroArtwork.setCoverBitmap(null);
        tools.invalidate();
        ambientBackdrop.setCover(false);
    }

    private void refreshStageUi() {
        navigation.clearAction();
        inspectedSelection = null;
        String tree = savedTree();
        List<RecentEntry> recents = loadRecentEntries();
        updateLibraryPillLabel(recents.size());
        boolean browse = LibraryNavigation.neighbor(recents, tree, 1) != null;
        previousGame.setVisibility(browse ? View.VISIBLE : View.GONE);
        nextGame.setVisibility(browse ? View.VISIBLE : View.GONE);
        heroTitle.setGravity(browse || !landscape ? Gravity.CENTER : Gravity.START);

        if (tree == null) {
            probeGeneration.incrementAndGet();
            probeInFlight = false;
            activeInspection = null;
            inspectedTreeUri = null;
            clearFolderPreview();
            updateSavePill();
            styleStatus(StageStatus.NEUTRAL, false);
            statusPill.setVisibility(View.GONE);
            heroTitle.setText("选择一部作品");
            heroSubtitle.setText("打开本机上的 Artemis 游戏目录");
            heroSubtitle.setClickable(false);
            heroSubtitle.setEnabled(false);
            setPrimaryCta(true, R.drawable.ic_folder, "选择文件夹", v -> pick());
            secondaryButton.setVisibility(View.GONE);
            refreshSettingsSummary();
            return;
        }

        String name = preferences.getString(KEY_NAME, tree);
        boolean switchedFolder = !tree.equals(inspectedTreeUri);
        activeInspection = null;
        if (switchedFolder) {
            inspectedTreeUri = tree;
            clearFolderPreview();
        }
        updateSavePill();

        statusPill.setVisibility(View.VISIBLE);
        heroTitle.setText(name);
        heroSubtitle.setText("正在检查游戏文件…");
        heroSubtitle.setClickable(false);
        heroSubtitle.setEnabled(false);
        styleStatus(StageStatus.SERICA, false);
        statusPillText.setText("只读校验中");

        setPrimaryCta(false, R.drawable.ic_play, "检查中", null);
        secondaryButton.setVisibility(View.VISIBLE);

        startStageProbe(tree, false);
    }

    private void startStageProbe(String treeUriString, boolean prepareVolumes) {
        int gen = probeGeneration.incrementAndGet();
        final Selection owner = selection();
        navigation.clearAction();
        inspectedSelection = null;
        probeInFlight = true;
        refreshSettingsSummary();
        io.execute(() -> {
            StageProbe probe = probeStageAndCover(treeUriString, gen, prepareVolumes);
            if (probe == null) return;
            runOnUiThread(() -> {
                boolean latest = gen == probeGeneration.get();
                if (isFinishing() || isDestroyed() || !latest || !owner.matches(selection())) {
                    if (probe.cover != null) probe.cover.recycle();
                    if (probe.preview != null) probe.preview.recycle();
                    if (latest && !isFinishing() && !isDestroyed()) {
                        navigation.clearAction();
                        probeInFlight = false;
                        if (resumed) refreshStageUi();
                    }
                    return;
                }
                probeInFlight = false;
                inspectedSelection = owner;
                applyStageProbe(probe);
                refreshSettingsSummary();
                dispatchLibraryAction(gen);
            });
        });
    }

    private StageProbe probeStageAndCover(String treeUriString, int gen,
                                          boolean prepareVolumes) {
        if (gen != probeGeneration.get()) return null;
        Uri uri = Uri.parse(treeUriString);
        // Game readiness and platform table inspection belong to the kernel.
        GameInspection inspection = SelenisPlayerActivity.inspectDocumentTree(
                this, uri, () -> gen != probeGeneration.get(), prepareVolumes);
        if (gen != probeGeneration.get()) return null;

        // Inspect both stores without writing either.
        File storeDir = SaveManager.isolatedStoreDir(this, treeUriString);
        SaveManager.SaveSummary isolatedSaves = SaveManager.inspectIsolatedStore(storeDir);
        SaveManager.SaveSummary officialSaves = SaveManager.SaveSummary.empty();
        if (inspection.transportState != GameInspection.TransportState.PERMISSION_LOST) {
            officialSaves = SaveManager.scanSafTreeForOfficialSaves(this, uri);
        }
        if (gen != probeGeneration.get()) return null;

        // Only explicitly named artwork can be promoted to a full-screen cover.
        // Never expose a save screenshot as a launcher or library image.
        Bitmap cover = null;
        if (inspection.transportState != GameInspection.TransportState.PERMISSION_LOST) {
            cover = loadCover(uri, gen, officialSaves);
        }
        if (gen != probeGeneration.get()) {
            if (cover != null) cover.recycle();
            return null;
        }
        Bitmap preview = null;
        if (cover != null) {
            try {
                preview = StageBackdrop.libraryPreview(cover);
            } catch (RuntimeException | OutOfMemoryError ignored) {
                // An optional preview must not prevent an otherwise valid game from opening.
                LauncherWarning.COVER_FILE.report(ignored);
            }
        }
        return new StageProbe(treeUriString, inspection, isolatedSaves, officialSaves,
                cover, preview, cover != null);
    }

    static int coverPriority(String filename) {
        if (filename == null) return 0;
        String lower = filename.toLowerCase(Locale.ROOT);
        int dot = lower.lastIndexOf('.');
        if (dot < 1 || !isImageName(lower)) return 0;
        switch (lower.substring(0,dot)) {
            case "cover": return 5;
            case "title": return 4;
            case "banner": return 3;
            case "poster": return 2;
            case "background": case "folder": case "keyvisual": return 1;
            default: return 0;
        }
    }

    private Bitmap loadCover(Uri tree, int generation, SaveManager.SaveSummary official) {
        java.util.Set<String> thumbnails = new java.util.HashSet<>();
        for (SaveManager.DetectedFile slot : official.files) {
            if (slot.kind == SaveManager.FileKind.THUMBNAIL) thumbnails.add(slot.name.toLowerCase(Locale.ROOT));
        }
        // Bound both retained URIs and attempted decodes when a document provider lists many files.
        Uri[] candidates = new Uri[5];
        String[] names = new String[5];
        try {
            String docId = DocumentsContract.getTreeDocumentId(tree);
            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId);
            String[] cols = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME};
            try (Cursor c = getContentResolver().query(children, cols, null, null, null)) {
                while (c != null && c.moveToNext()) {
                    if (generation != probeGeneration.get()) return null;
                    String entry = c.getString(1);
                    int slot = coverPriority(entry) - 1;
                    if (slot < 0 || thumbnails.contains(entry.toLowerCase(Locale.ROOT))) continue;
                    String child = c.getString(0);
                    if (child == null || (names[slot] != null && entry.compareTo(names[slot]) >= 0)) continue;
                    candidates[slot] = DocumentsContract.buildDocumentUriUsingTree(tree, child);
                    names[slot] = entry;
                }
            }
            for (int i = candidates.length - 1; i >= 0 && generation == probeGeneration.get(); --i) {
                if (candidates[i] == null) continue;
                Bitmap image = decodeSampledUri(candidates[i], 2560);
                if (image != null) return image;
            }
        } catch (RuntimeException error) {
            LauncherWarning.COVER_QUERY.report(error);
        }
        return null;
    }

    private void applyStageProbe(StageProbe probe) {
        activeInspection = probe.inspection;
        inspectedTreeUri = probe.treeUri;
        isolatedSaveSummary = probe.isolatedSaves != null ? probe.isolatedSaves : SaveManager.SaveSummary.empty();
        gameOfficialSaveSummary = probe.officialSaves != null ? probe.officialSaves : SaveManager.SaveSummary.empty();
        showingCover = probe.cover != null;

        if (probe.preview == null) libraryCovers.remove(probe.treeUri);
        else libraryCovers.put(probe.treeUri, probe.preview);
        heroArtwork.setCoverBitmap(probe.cover);
        tools.invalidate();
        ambientBackdrop.setCover(showingCover);
        updateSavePill();

        GameInspection info = probe.inspection;
        boolean emote = info.hasEmote && sericaBundled && preferences.getBoolean(KEY_EXTERNAL_SERICA, true);
        statusPillText.setText(GameInspectionDialog.homePillLabel(info, emote));
        int activeSaveMode = currentSaveMode();
        boolean hasIsolatedSaves = activeSaveMode == SaveManager.MODE_ISOLATED
                && isolatedSaveSummary.hasAnySaves();
        String baseSub;
        if (info.canLaunch && info.transportState == GameInspection.TransportState.KERNEL_VERIFIED) {
            if (activeSaveMode == SaveManager.MODE_OFFICIAL) {
                baseSub = gameOfficialSaveSummary.fromSubfolder()
                        ? "官核共享 · 可导入子目录存档" : "官核共享存档";
            } else if (isolatedSaveSummary.manifestCorrupt) {
                baseSub = "隔离存档待核对";
            } else if (isolatedSaveSummary.hasPendingJournal) {
                baseSub = "隔离存档待恢复";
            } else if (gameOfficialSaveSummary.hasAnySaves()) {
                baseSub = hasIsolatedSaves ? "隔离存档 · 另有官核存档" : "隔离存档 · 可导入官核进度";
            } else {
                baseSub = "隔离存档";
            }
            if (info.hasUiWarning() && emote) {
                baseSub += " · E-mote";
            }
        } else {
            baseSub = GameInspectionDialog.conciseStageSubtitle(info, false, probe.coverFromFolder, hasIsolatedSaves);
        }
        heroSubtitle.setText(baseSub);
        heroSubtitle.setClickable(true);
        heroSubtitle.setEnabled(true);

        if (info.transportState == GameInspection.TransportState.LOCAL_VOLUMES_REQUIRED) {
            styleStatus(StageStatus.WARNING, true);
            setPrimaryCta(true, R.drawable.ic_folder, "准备分卷", v ->
                    confirmVolumePreparation(probe.treeUri, info));
            return;
        }
        if (info.transportState == GameInspection.TransportState.PERMISSION_LOST) {
            styleStatus(StageStatus.WARNING, true);
            setPrimaryCta(true, R.drawable.ic_folder, "重新授权目录", v -> pick());
            return;
        }

        if (info.transportState == GameInspection.TransportState.KERNEL_UNAVAILABLE) {
            styleStatus(StageStatus.SERICA, true);
            setPrimaryCta(true, R.drawable.ic_play, "进入游戏", v -> launch());
            return;
        }

        if (!info.canLaunch) {
            styleStatus(StageStatus.BLOCKED, true);
            setPrimaryCta(false, R.drawable.ic_lock, "无法启动", null);
            return;
        }

        if (info.hasUiWarning()) {
            styleStatus(StageStatus.WARNING, true);
            heroSubtitle.setText("菜单可能无法显示  ·  " + baseSub);
        } else {
            styleStatus(StageStatus.READY, true);
        }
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

    static int resolveStoredFrameRate(SharedPreferences prefs) {
        return SelenisPlayerActivity.sanitizeFrameRate(
                prefs.getInt(KEY_FRAME_RATE, SelenisPlayerActivity.FRAME_RATE_AUTO));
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

    private boolean panelOpen() { return libraryCard != null || activeSettings != null; }

    private boolean savesVisible() {
        return activeSettings != null && activeSettings.page == SettingsDialog.SAVES;
    }

    @Override public boolean showingPanel(View panel) { return homeCard.showing(panel); }

    private void openLibrary(boolean animate) {
        if (libraryCard != null) return;
        rememberSettingsTab();
        activeSettings = null;
        libraryCard = LibraryDialog.content(this, theme, this, stageColumn.getLayoutParams().width);
        switchPanel(libraryCard, libraryPill, animate);
    }

    private void rememberSettingsTab() {
        if (activeSettings != null && !savesVisible()) lastSettingsPage = activeSettings.page;
    }

    private void openSettings() { openSettings(true, lastSettingsPage, 0); }

    private void openSettings(boolean animate, int page, int scrollY) {
        if (activeSettings != null && savesVisible() == (page == SettingsDialog.SAVES)) return;
        rememberSettingsTab();
        libraryCard = null;
        activeSettings = new SettingsDialog(this, theme, preferences, sericaBundled,
                this, stageColumn.getLayoutParams().width, page, scrollY);
        switchPanel(activeSettings.card, savesVisible() ? savePill : settingsBtn, animate);
    }

    @Override public void collapseCard() {
        if (!panelOpen()) return;
        rememberSettingsTab();
        libraryCard = null;
        activeSettings = null;
        switchPanel(null, null, true);
    }

    private void switchPanel(LinearLayout panel, View tool, boolean animate) {
        navigation.clearAction();
        cacheOffer++;
        SelenisTheme.finishEntrance(stageFrame);
        SelenisTheme.finishEntrance(wordmark);
        SelenisTheme.finishEntrance(tools);
        boolean fixed = activeSettings != null && (!savesVisible() || savedTree() != null);
        homeCard.show(panel, fixed, animate);
        for (int i = 0; i < tools.getChildCount(); ++i) {
            View item = tools.getChildAt(i);
            boolean selected = item == tool;
            if (selected != item.isSelected()) {
                item.setSelected(selected);
                item.setBackground(theme.selectableRowBackground(this, 24, selected));
            }
        }
        if (panel != null && unregisterBack == null && Build.VERSION.SDK_INT >= 33) {
            unregisterBack = PanelBack.register(this, this::collapseCard);
        } else if (panel == null && unregisterBack != null) {
            unregisterBack.run();
            unregisterBack = null;
        }
    }

    // The platform owns Back at the launcher root. Only the expanded card consumes it.
    @Override @SuppressWarnings("deprecation")
    public void onBackPressed() {
        if (panelOpen()) collapseCard();
        else super.onBackPressed();
    }

    private static final class PanelBack {
        static Runnable register(Activity activity, Runnable close) {
            android.window.OnBackInvokedCallback callback = close::run;
            android.window.OnBackInvokedDispatcher dispatcher = activity.getOnBackInvokedDispatcher();
            dispatcher.registerOnBackInvokedCallback(
                    android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, callback);
            return () -> dispatcher.unregisterOnBackInvokedCallback(callback);
        }
    }

    @Override
    public void onTrackDialog(Dialog dialog) {
        if (dialog == null) return;
        navigation.clearAction();
        cacheOffer++;
        trackedDialogs.add(dialog);
        dialog.setOnDismissListener(d -> {
            trackedDialogs.remove(d);
            if (d == activeInspectionDialog) activeInspectionDialog = null;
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
                    @Override public void onOpenSettings() {
                        // The inspection row links directly to the Serica switch.
                        if (activeSettings != null && !savesVisible()) activeSettings.showPlayback();
                        else openSettings(true, SettingsDialog.PLAYBACK, 0);
                    }
                });
        activeInspectionDialog = dialog;
        onTrackDialog(dialog);
    }

    private void onOpenSaveManager() {
        openSettings(true, SettingsDialog.SAVES, 0);
    }

    @Override public String getActiveName() {
        return savedTree() == null ? "" : preferences.getString(KEY_NAME, "");
    }

    @Override public View createSaveTools() {
        if (probeInFlight || !selection().matches(inspectedSelection)) return null;
        return SaveManagerDialog.tools(this, theme, currentSaveMode(),
                isolatedSaveSummary, gameOfficialSaveSummary,
                new SaveActions(inspectedSelection), this::onTrackDialog);
    }

    @Override public void rescanSaves() {
        if (savesVisible() && !probeInFlight && resumed) refreshStageUi();
    }

    // Confirmations and documents pickers may outlive their original screen. Always use
    // the store that was displayed, never resolve an import destination from newer UI state.
    private final class SaveActions implements SaveManagerDialog.Actions {
        private final Selection owner;
        private final int generation = probeGeneration.get();

        SaveActions(Selection owner) { this.owner = owner; }

        private boolean current() {
            if (!resumed || isFinishing() || isDestroyed()) return false;
            if (savesVisible() && !probeInFlight && owner.matches(selection())
                    && owner.matches(inspectedSelection) && generation == probeGeneration.get()) return true;
            Toast.makeText(LauncherActivity.this, "作品或存档信息已更新，请重新打开存档管理", Toast.LENGTH_SHORT).show();
            return false;
        }

        @Override public void onImportFromGameFolder(SaveManager.SaveSummary source, Set<String> approved) {
            if (current()) importSaves(owner, source, approved);
        }

        @Override public void onPickImportFolder() {
            if (current()) openPicker(PICK_IMPORT_FOLDER);
        }

        @Override public void onPickExportFolder() {
            if (current()) openPicker(PICK_EXPORT_FOLDER);
        }
    }

    private void importSaves(Selection owner, SaveManager.SaveSummary officialSource, Set<String> approved) {
        if (!owner.matches(selection()) || owner.tree == null || officialSource == null
                || !officialSource.hasAnySaves()) return;
        File storeDir = SaveManager.isolatedStoreDir(this, owner.tree);
        Toast.makeText(this, "正在校验并导入隔离库…", Toast.LENGTH_SHORT).show();
        io.execute(() -> {
            try {
                if (!owner.matches(selection())) return;
                SaveManager.TransferResult res = SaveManager.importOfficialSavesToIsolated(
                        this, storeDir, officialSource, approved);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed() || !owner.matches(selection())) return;
                    Toast.makeText(this,
                            (approved.isEmpty() ? "已导入 " : "已覆盖导入 ")
                                    + res.filesCopied + " 个文件（含 " + res.slotCount + " 个槽位）到隔离库",
                            Toast.LENGTH_LONG).show();
                    refreshStageUi();
                });
            } catch (IOException | RuntimeException error) {
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed() || !owner.matches(selection())) return;
                    Toast.makeText(this, "导入失败：" + error.getMessage(), Toast.LENGTH_LONG).show();
                });
            }
        });
    }

    @Override public List<RecentEntry> getRecentEntries() { return loadRecentEntries(); }
    @Override public Bitmap getLibraryCover(String tree) { return libraryCovers.get(tree); }
    @Override public String getActiveTree() { return savedTree(); }
    @Override public GameInspection getActiveInspection() { return activeInspection; }

    private Selection selection() {
        return new Selection(savedTree(), currentSaveMode(), preferences.getLong(KEY_SELECTION, 0));
    }

    private SharedPreferences.Editor editSelection() {
        // A->B->A must not reauthorize a chooser or confirmation issued for the old A.
        navigation.clearAction();
        return preferences.edit().putLong(KEY_SELECTION, preferences.getLong(KEY_SELECTION, 0) + 1);
    }

    private void refreshSettingsSummary() {
        if (activeSettings != null) activeSettings.onInspectionUpdated();
    }

    private boolean isListed(String tree) {
        for (RecentEntry entry : loadRecentEntries()) if (tree.equals(entry.uri)) return true;
        return false;
    }

    @Override
    public void onSelectRecent(RecentEntry entry, Target target) {
        selectRecent(entry, target, true);
    }

    private void selectRecent(RecentEntry entry, Target target, boolean promote) {
        if (launchingPlayer || !resumed || isFinishing() || isDestroyed()) return;
        if (!isListed(entry.uri)) {
            refreshStageUi();
            return;
        }
        if (!entry.uri.equals(savedTree())) {
            editSelection().putString(KEY_TREE, entry.uri).putString(KEY_NAME, entry.name).apply();
            // Browsing must not reorder the list under the next arrow tap.
            // A real launch still promotes the entry to most recently played.
            if (promote) upsertRecentEntry(entry.uri, entry.name);
            refreshStageUi();
        }
        if (target == Target.SAVES) {
            // The storage pane itself displays progress until the matching scan returns.
            onOpenSaveManager();
        } else {
            collapseCard();
            if (target == Target.PLAY) requestLibraryAction(target);
        }
    }

    private void requestLibraryAction(Target target) {
        Selection current = selection();
        if (current.tree == null || launchingPlayer || !resumed) return;
        if (!probeInFlight && !current.matches(inspectedSelection)) refreshStageUi();
        int gen = probeGeneration.get();
        navigation.awaitProbe(target, current, gen);
        if (!probeInFlight) dispatchLibraryAction(gen);
    }

    private void dispatchLibraryAction(int gen) {
        boolean foreground = resumed && !panelOpen() && !launchingPlayer && !isFinishing() && !isDestroyed();
        for (Dialog dialog : trackedDialogs) {
            if (dialog.isShowing()) foreground = false;
        }
        Selection current = selection();
        Target action = navigation.takeAction(current, gen, foreground);
        if (action != Target.PLAY || !current.matches(inspectedSelection)) return;
        if (activeInspection != null && activeInspection.canLaunch
                && activeInspection.transportState == GameInspection.TransportState.KERNEL_VERIFIED
                && !activeInspection.hasUiWarning()) {
            launch();
        }
        // Preparation, warnings and lost permissions stay on the normal home prompt.
    }

    @Override
    public void onRemoveRecent(RecentEntry entry) {
        removeRecentEntry(entry);
        offerCacheRemoval(entry);
    }

    private void offerCacheRemoval(RecentEntry entry) {
        // Removing a library entry never authorizes deleting files. Offer a
        // separate, explicit choice after measuring this directory off the UI.
        int ticket = ++cacheOffer;
        Uri tree = Uri.parse(entry.uri);
        io.execute(() -> {
            try {
                long bytes = SelenisHost.documentCacheBytes(this, tree);
                if (bytes <= 0) return;
                runOnUiThread(() -> {
                    if (!resumed || isFinishing() || isDestroyed() || ticket != cacheOffer
                            || launchingPlayer || isListed(entry.uri)) return;
                    for (Dialog dialog : trackedDialogs) {
                        if (dialog.isShowing()) return;
                    }
                    String size = android.text.format.Formatter.formatFileSize(this, bytes);
                    SaveManagerDialog.showGlassConfirmDialog(this, theme, R.drawable.ic_folder,
                            theme.warnAccent, theme.warnSoftBg, theme.warnRim, "同时清理资源缓存？",
                            "已移出「" + entry.name + "」。这部作品的本地资源缓存占用 " + size
                            + "。清理后再次打开时需重新读取资源。原游戏文件和存档均会保留。",
                            "清理缓存", "保留缓存", () -> {
                                if (resumed && !isListed(entry.uri)) clearMirror(tree);
                            }, null, this::onTrackDialog);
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
                if (isListed(tree.toString())) return;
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

    @Override public int getSelectedTone() { return selectedTone; }

    @Override public void onToneChanged(int tone) {
        int next = SelenisTheme.sanitizeTone(tone);
        if (next == selectedTone || isDestroyed() || isFinishing()) return;
        selectedTone = next;
        preferences.edit().putInt(KEY_TONE, next).apply();
        refreshSettingsPalette();
        requestScene(next);
    }

    @Override public void onEffectModeChanged(int mode) {
        SelenisTheme next = SelenisTheme.resolve(theme.tone, mode);
        if (next.effectMode == theme.effectMode || isDestroyed() || isFinishing()) return;
        preferences.edit().putInt(KEY_EFFECT_MODE, next.effectMode).apply();
        heroArtwork.applyEffects(next);
        applyPalette(next);
    }

    private void refreshSettingsPalette() {
        if (activeSettings != null) {
            activeSettings.updatePalette(theme);
        }
    }

    private void applyPalette(SelenisTheme next) {
        boolean changeBars = theme.dark != next.dark;
        theme = next;
        windowColor.setColor(theme.canvasBottom);
        if (changeBars) configureWindowBars();
        if (next.isMinimalEffects()) {
            SelenisTheme.finishEntrance(wordmark);
            SelenisTheme.finishEntrance(tools);
            SelenisTheme.finishEntrance(stageFrame);
        }
        for (Runnable update : paletteBindings) update.run();
        styleStatus(stageStatus, statusPill.isEnabled());
        stylePrimary();
        updateSavePill();
        refreshSettingsPalette();
        if (libraryCard != null) {
            // A palette load can finish after switching directly from Appearance.
            libraryCard = LibraryDialog.content(this, theme, this, stageColumn.getLayoutParams().width);
            homeCard.show(libraryCard, false, false);
        }
    }

    private void requestScene(int tone) {
        int generation = sceneGeneration.incrementAndGet();
        if (tone == theme.tone && heroArtwork.hasScene()) return;
        sceneIo.execute(() -> {
            if (generation != sceneGeneration.get()) return;
            StageBackdrop.Composition art = sceneStudio.load(getApplicationContext().getResources(),tone,1);
            runOnUiThread(() -> {
                if (generation != sceneGeneration.get() || isDestroyed() || isFinishing()) {
                    // The moon and veil belong to the Activity, not this request.
                    if (art != null) art.sky.recycle();
                    return;
                }
                boolean switching = tone != theme.tone;
                if (switching && art == null) {
                    selectedTone = theme.tone;
                    preferences.edit().putInt(KEY_TONE, selectedTone).apply();
                    refreshSettingsPalette();
                    if (!heroArtwork.hasScene()) requestScene(selectedTone);
                    Toast.makeText(this, "主题插画加载失败，已保留原主题", Toast.LENGTH_SHORT).show();
                    return;
                }
                // Publish the scene and its colors in a single UI turn. Read the
                // effect level now, as it can change while a painting decodes.
                SelenisTheme next = switching ? SelenisTheme.resolve(tone, theme.effectMode) : theme;
                heroArtwork.setScene(next, art, switching && resumed);
                tools.invalidate();
                if (switching) applyPalette(next);
                else refreshSettingsPalette();
            });
        });
    }

    @Override
    public void onSaveModeChanged(int newSaveMode) {
        int clean = (newSaveMode == SaveManager.MODE_OFFICIAL)
                ? SaveManager.MODE_OFFICIAL : SaveManager.MODE_ISOLATED;
        libraryCovers.clear();
        editSelection().putInt(KEY_SAVE_MODE, clean).apply();
        if (clean == SaveManager.MODE_OFFICIAL && !SaveManager.hasAllFilesAccess(this)) {
            // Retire old transfer controls before launching the permission prompt.
            inspectedSelection = null;
            refreshSettingsSummary();
            SaveManagerDialog.showGlassConfirmDialog(
                    this, theme, R.drawable.ic_shield_alert,
                    theme.warnAccent, theme.warnSoftBg, theme.warnRim,
                    "开启官核模式需要所有文件访问权限",
                    "官核模式会直接读写游戏目录中的官核存档（与官核共享），系统要求先授予「所有文件访问权限」。\n\n切换模式不会删除隔离库或游戏目录中的任何存档。",
                    "前往系统设置授权",
                    "稍后授权",
                    this::onRequestAllFilesAccess,
                    this::refreshStageUi,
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
    public void onHideGameMedia() {
        String tree = savedTree();
        if (tree == null || !tree.equals(inspectedTreeUri) || probeInFlight || activeInspection == null
                || !activeInspection.canLaunch || currentSaveMode() != SaveManager.MODE_OFFICIAL) {
            Toast.makeText(this, "请先在官核模式下选择通过校验的游戏目录", Toast.LENGTH_LONG).show();
            return;
        }
        checkGalleryFolder(tree, probeGeneration.get(), null);
    }

    private boolean currentGalleryRequest(String tree, int generation) {
        return generation == probeGeneration.get() && tree.equals(savedTree())
                && currentSaveMode() == SaveManager.MODE_OFFICIAL && !Thread.currentThread().isInterrupted();
    }

    // The first pass is read-only. Resolve permissions and the exact shared
    // directory again after confirmation, on the launcher's serial IO worker.
    private void checkGalleryFolder(String tree, int generation, SaveManager.GalleryFolder confirmed) {
        io.execute(() -> {
            try {
                SaveManager.GalleryFolder target = SaveManager.galleryFolder(this, Uri.parse(tree));
                if (!currentGalleryRequest(tree, generation)) {
                    galleryNotice("游戏目录或存档模式已变更，请重新确认");
                } else if (target == null) {
                    galleryNotice("仅支持已授权、可写的独立游戏目录，不能隐藏公共目录");
                } else if (confirmed == null && !target.hasMarker()) {
                    runOnUiThread(() -> {
                        if (isFinishing() || isDestroyed() || !currentGalleryRequest(tree, generation)
                                || !savesVisible()) return;
                        SaveManagerDialog.showGlassConfirmDialog(
                                this, theme, R.drawable.ic_folder, theme.warnAccent, theme.warnSoftBg, theme.warnRim,
                                "对相册隐藏此游戏目录？",
                                "将在以下目录新建空文件 .nomedia，提示系统跳过整个目录及所有子目录中的图片、视频和音乐。"
                                        + "其中的个人照片也会受影响。\n\n" + target.directory.getPath()
                                        + "\n\n不会删除存档或图片，也不影响游戏内缩略图。已收录的图片可能不会立即消失，部分相册可能忽略此标记。"
                                        + "如需恢复扫描，可在文件管理器里移除本次创建的标记。",
                                "确认隐藏", "取消", () -> checkGalleryFolder(tree, generation, target),
                                null, this::onTrackDialog);
                    });
                } else {
                    boolean created = confirmed != null && confirmed.createMarker(target);
                    if (!currentGalleryRequest(tree, generation)) return;
                    try {
                        // A marker-only scan may leave previously indexed thumbnails visible.
                        // Refresh paired files in this folder only, never delete MediaStore rows.
                        String[] paths = target.refreshPaths();
                        if (!currentGalleryRequest(tree, generation)) return;
                        android.media.MediaScannerConnection.scanFile(getApplicationContext(), paths, null, null);
                        galleryNotice(created ? "已创建 .nomedia 并请求刷新相册" : "已保留 .nomedia，已请求重新扫描存档图");
                    } catch (IOException | RuntimeException unavailable) {
                        android.util.Log.w("Selenis", "GALLERY_REFRESH_UNAVAILABLE");
                        galleryNotice("已保留 .nomedia，系统未能立即刷新相册");
                    }
                }
            } catch (IOException | RuntimeException error) {
                galleryNotice("无法创建 .nomedia，请检查游戏目录和文件访问权限");
            }
        });
    }

    private void galleryNotice(String message) {
        runOnUiThread(() -> {
            if (!isFinishing() && !isDestroyed()) Toast.makeText(this, message, Toast.LENGTH_LONG).show();
        });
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

    private void animateEntrance(View... views) {
        if (theme.isMinimalEffects() || !android.animation.ValueAnimator.areAnimatorsEnabled()) return;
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
            v.setTranslationY(i == 0 ? 0 : dp(5));
            v.animate()
                    .alpha(1f)
                    .translationY(0f)
                    .setStartDelay(i * 28L)
                    .setDuration(430L)
                    .setInterpolator(ease)
                    .start();
        }
    }

    private String savedTree() {
        return preferences.getString(KEY_TREE, null);
    }

    private void pick() {
        openPicker(PICK_TREE);
    }

    private void openPicker(int code) {
        Selection owner = selection();
        if (launchingPlayer || !navigation.startPicker(code, owner)) return;
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        if (code == PICK_TREE) {
            intent.addFlags(Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            if (owner.tree != null) {
                intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, Uri.parse(owner.tree));
            }
        } else if (code == PICK_EXPORT_FOLDER) {
            intent.addFlags(Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        }
        try {
            if (code != PICK_TREE) skipNextResumeRefresh = true;
            startActivityForResult(intent, code);
        } catch (RuntimeException failure) {
            navigation.finishPicker(code, owner);
            skipNextResumeRefresh = false;
            LauncherWarning.PICK_TREE.report(failure);
            Toast.makeText(this, "无法打开系统文件夹选择器", Toast.LENGTH_SHORT).show();
        }
    }

    private static boolean validFolder(Uri uri) {
        if (uri == null || !"content".equals(uri.getScheme()) || TextUtils.isEmpty(uri.getAuthority())) return false;
        try {
            return DocumentsContract.isTreeUri(uri) && !TextUtils.isEmpty(DocumentsContract.getTreeDocumentId(uri));
        } catch (RuntimeException invalid) {
            return false;
        }
    }

    private void selectFolder(Uri tree) {
        try {
            getContentResolver().takePersistableUriPermission(tree, Intent.FLAG_GRANT_READ_URI_PERMISSION);
        } catch (RuntimeException e) {
            LauncherWarning.PICK_TREE.report(e);
            Toast.makeText(this, "无法保留文件夹权限，请重新选择", Toast.LENGTH_LONG).show();
            return;
        }
        String id = DocumentsContract.getTreeDocumentId(tree);
        String leaf = id.substring(Math.max(id.lastIndexOf('/'), id.lastIndexOf(':')) + 1);
        String name = leaf.isEmpty() ? "游戏目录" : leaf;
        String key = tree.toString();
        collapseCard();
        editSelection().putString(KEY_TREE, key).putString(KEY_NAME, name).apply();
        upsertRecentEntry(key, name);
        skipNextResumeRefresh = true;
        refreshStageUi();
        Selection owner = selection();
        // The document provider can be remote. It must not block the Android UI thread.
        io.execute(() -> {
            String title = resolveTreeDisplayName(tree);
            if (TextUtils.isEmpty(title) || title.equals(name)) return;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed() || !owner.matches(selection())) return;
                preferences.edit().putString(KEY_NAME, title).apply();
                upsertRecentEntry(key, title);
                heroTitle.setText(title);
            });
        });
    }

    @Override
    protected void onActivityResult(int code, int result, Intent data) {
        super.onActivityResult(code, result, data);
        if (code == REQ_ALL_FILES_ACCESS) {
            skipNextResumeRefresh = true;
            refreshStageUi();
            return;
        }
        if (code != PICK_TREE && code != PICK_IMPORT_FOLDER && code != PICK_EXPORT_FOLDER) return;
        Selection owner = navigation.finishPicker(code, selection());
        if (result != RESULT_OK) {
            if (owner != null && code != PICK_TREE && !panelOpen()) {
                navigation.rememberPanel(Panel.SAVES, owner);
            }
            restorePanel();
            return;
        }
        if (owner == null) {
            Toast.makeText(this, "作品或存档模式已变化，请重新选择目录", Toast.LENGTH_SHORT).show();
            return;
        }
        Uri pickedUri = data == null ? null : data.getData();
        if (!validFolder(pickedUri)) {
            Toast.makeText(this, "未能读取文件夹，请重新选择", Toast.LENGTH_SHORT).show();
            return;
        }
        if (code == PICK_TREE) {
            selectFolder(pickedUri);
            return;
        }

        if (owner.tree == null) return;
        File storeDir = SaveManager.isolatedStoreDir(this, owner.tree);
        if (code == PICK_IMPORT_FOLDER) {
            Toast.makeText(this, "正在扫描选择的存档或备份目录…", Toast.LENGTH_SHORT).show();
            final int generation = probeGeneration.get();
            io.execute(() -> {
                if (!owner.matches(selection())) return;
                String pickedLabel = resolveTreeDisplayName(pickedUri);
                SaveManager.SaveSummary scanned = SaveManager.scanPickedBackup(this, pickedUri);
                SaveManager.SaveSummary currentIso = SaveManager.inspectIsolatedStore(storeDir);
                runOnUiThread(() -> {
                    if (!resumed || isFinishing() || isDestroyed() || launchingPlayer
                            || !owner.matches(selection()) || generation != probeGeneration.get()) return;
                    if (currentIso.hasPendingJournal) {
                        Toast.makeText(this, "上次存档或导入未完成。请切到隔离模式，启动该游戏一次后再试。", Toast.LENGTH_LONG).show();
                        return;
                    }
                    if (currentIso.manifestCorrupt) {
                        Toast.makeText(this, "隔离库清单异常，已中止导入以保护数据", Toast.LENGTH_LONG).show();
                        return;
                    }
                    String issue = scanned.conflictError(currentIso);
                    if (issue != null) {
                        Toast.makeText(this, issue, Toast.LENGTH_LONG).show();
                        return;
                    }
                    if (!scanned.hasAnySaves()) {
                        Toast.makeText(this, "所选文件夹未检测到官核存档（BOWS/BOWG/BOWX）", Toast.LENGTH_LONG).show();
                        return;
                    }
                    String target = preferences.getString(KEY_NAME, "");
                    SaveManagerDialog.showImportConfirmation(
                            this, theme, (TextUtils.isEmpty(pickedLabel) ? "所选目录" : pickedLabel)
                                    + " → " + target, scanned, currentIso,
                            () -> {
                                if (resumed && generation == probeGeneration.get())
                                    importSaves(owner, scanned, scanned.conflictsWith(currentIso));
                            },
                            this::onTrackDialog);
                });
            });
            return;
        }

        if (code == PICK_EXPORT_FOLDER) {
            Toast.makeText(this, "正在导出隔离存档…", Toast.LENGTH_SHORT).show();
            io.execute(() -> {
                try {
                    if (!owner.matches(selection())) return;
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
        String id = DocumentsContract.getTreeDocumentId(tree);
        String name = null;
        Uri doc = DocumentsContract.buildDocumentUriUsingTree(tree, id);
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
        if (launchingPlayer || !resumed || isFinishing() || isDestroyed()) return;
        Selection request = selection();
        if (!request.matches(inspectedSelection) || probeInFlight) {
            if (!probeInFlight) refreshStageUi();
            Toast.makeText(this, "请在游戏检查完成后重新进入", Toast.LENGTH_SHORT).show();
            return;
        }
        String key = request.tree;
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
        if (!SaveManager.hasGameReadGrant(this, uri)) {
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
                        () -> { if (request.matches(selection())) launchWithSaveMode(SaveManager.MODE_ISOLATED); },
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
                        () -> { if (request.matches(selection())) launchWithSaveMode(SaveManager.MODE_ISOLATED); },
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
                .putExtra(SelenisPlayerActivity.DEBUG_PALETTE, new int[]{
                        theme.surfaceElevated, theme.surfaceRecessed, theme.textPrimary,
                        theme.textSecondary, theme.pineAccent, theme.strokeStrong, theme.divider,
                        theme.dark ? 1 : 0})
                .putExtra(SelenisPlayerActivity.FRAME_RATE, resolveStoredFrameRate(preferences))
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
            offerCacheRemoval(dropped);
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
            SharedPreferences.Editor ed = editSelection();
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
        libraryCovers.remove(uri);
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

    static boolean usableCover(int w, int h) {
        return w >= 960 && h >= 480 && w >= h && w <= 4L*h;
    }

    private Bitmap decodeSampledUri(Uri uri, int maxDim) {
        try {
            BitmapFactory.Options bounds = new BitmapFactory.Options();
            bounds.inJustDecodeBounds = true;
            try (InputStream in = getContentResolver().openInputStream(uri)) {
                if (in == null) return null;
                BitmapFactory.decodeStream(in, null, bounds);
            }
            if (!usableCover(bounds.outWidth,bounds.outHeight)) return null;
            BitmapFactory.Options opts = new BitmapFactory.Options();
            opts.inSampleSize = computeSampleSize(bounds.outWidth, bounds.outHeight, maxDim);
            opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
            try (InputStream in = getContentResolver().openInputStream(uri)) {
                if (in == null) return null;
                Bitmap image = BitmapFactory.decodeStream(in, null, opts);
                if (image != null && (!usableCover(image.getWidth(),image.getHeight())
                        || Math.max(image.getWidth(),image.getHeight()) > maxDim)) {
                    image.recycle();
                    return null;
                }
                return image;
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
        while ((longest + (long) sample - 1) / sample > maxDim) sample *= 2;
        return sample;
    }

    private static boolean isImageName(String lower) {
        return lower.endsWith(".png") || lower.endsWith(".jpg") || lower.endsWith(".jpeg") || lower.endsWith(".webp");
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
