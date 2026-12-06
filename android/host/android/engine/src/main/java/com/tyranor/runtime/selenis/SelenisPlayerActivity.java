package com.tyranor.runtime.selenis;

import android.animation.ObjectAnimator;
import android.animation.ValueAnimator;
import android.app.Activity;
import android.app.Dialog;
import android.content.Context;
import android.content.UriPermission;
import android.content.res.ColorStateList;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.LinearGradient;
import android.graphics.Outline;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.RadialGradient;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.provider.Settings;
import android.text.InputFilter;
import android.text.Spanned;
import android.text.TextUtils;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.animation.AccelerateDecelerateInterpolator;
import android.view.inputmethod.EditorInfo;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.BooleanSupplier;

/** Surface and input owner for the independent Selenis runtime. */
public final class SelenisPlayerActivity extends Activity implements SurfaceHolder.Callback {
    public static final String GAME_PATH = "gamePath";
    public static final String DOCUMENT_TREE = "org.selenis.player.DOCUMENT_TREE";
    public static final String EXTERNAL_SERICA = "org.selenis.player.EXTERNAL_SERICA";
    public static final String DEBUG_HUD = "org.selenis.player.DEBUG_HUD";
    public static final String GAME_TITLE = "org.selenis.player.GAME_TITLE";
    /** Native SaveDataPath intent extra consumed by libselenis_android.so (production-android-player.cpp). */
    public static final String SAVE_DATA_PATH = "SaveDataPath";
    public static final String BACK_CONFIRM = "org.selenis.player.BACK_CONFIRM";
    public static final String BACK_ACTION = "org.selenis.player.BACK_ACTION";
    public static final int BACK_ACTION_GAME_KEY = 0;
    public static final int BACK_ACTION_EXIT_CONFIRM = 1;
    public static final int BACK_ACTION_EXIT_DIRECT = 2;
    /** Explicit PC-table touchscreen compatibility mode read by nativeCreate via Activity Intent. */
    public static final String PC_TOUCH_COMPAT = "org.selenis.player.PC_TOUCH_COMPAT";
    public static final String PC_TOUCH_COMPAT_AUTO = "auto";
    public static final String PC_TOUCH_COMPAT_ON = "on";
    public static final String PC_TOUCH_COMPAT_OFF = "off";
    public static final String REDUCED_EFFECTS = "org.selenis.player.REDUCED_EFFECTS";
    private static final int NATIVE_KEY_BACK = 8;
    private static final long SESSION_WAIT_TIMEOUT_MS = 2500L;
    private static final ConcurrentHashMap<String, Object> INSPECT_LOCKS = new ConcurrentHashMap<>();
    private static final Object SESSION_MONITOR = new Object();
    private static int activeNativeSessions;
    private static volatile boolean nativeLoaded;
    private static volatile boolean nativeInspectMissing;

    private PlayerDiagnostics diagnostics;
    private View loading;
    private ObjectAnimator loadingPulse;
    private HandlerThread thread;
    private Handler render;
    private Choreographer choreographer;
    private long player;
    private boolean sessionTracked;
    private boolean visible;
    private boolean surfaceReady;
    private boolean running;
    private int backAction = BACK_ACTION_GAME_KEY;
    private boolean reducedEffects;
    private Object backInvokedCallback;
    private Dialog overlay;
    private long lastDialogToken = Long.MIN_VALUE;
    private final TouchTracker touchTracker = new TouchTracker();
    private volatile boolean closing;
    private final Choreographer.FrameCallback draw = time -> drawFrame();

    /** Wait until any active or closing native player session has released its IsolatedFileStore lease. */
    public static void awaitSessionClosed() {
        awaitSessionClosed(SESSION_WAIT_TIMEOUT_MS);
    }

    static boolean awaitSessionClosed(long timeoutMs) {
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(Math.max(0L, timeoutMs));
        synchronized (SESSION_MONITOR) {
            while (activeNativeSessions > 0) {
                long remainingNs = deadline - System.nanoTime();
                if (remainingNs <= 0L) return false;
                long waitMs = remainingNs / 1_000_000L;
                int waitNanos = (int) (remainingNs % 1_000_000L);
                try {
                    SESSION_MONITOR.wait(waitMs, waitNanos);
                } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                    return activeNativeSessions == 0;
                }
            }
            return true;
        }
    }

    private static synchronized void ensureNativeLoaded() {
        if (!nativeLoaded) {
            System.loadLibrary("selenis_android");
            nativeLoaded = true;
        }
    }

    /**
     * Read-only host pass-through for launcher inspection. Opens lightweight SAF handles
     * (root .pfs* fds, debug/lua/index.lua, bounded system/ startup/script/table files, and
     * 0-byte .psb placeholders under image/fg/ inside isolated game-inspect/<id>), invokes kernel
     * nativeInspect (passing game == null for explicit pack-only mode when no loose files
     * are mirrored), closes all descriptors immediately, and returns the kernel verdict verbatim.
     */
    public static GameInspection inspectDocumentTree(Context context, Uri tree, BooleanSupplier cancelled) {
        if (context == null || tree == null) {
            return GameInspection.hostIoError("未指定游戏目录");
        }
        BooleanSupplier guard = cancelled != null ? cancelled : () -> false;
        if (guard.getAsBoolean()) {
            return GameInspection.hostIoError("校验已取消");
        }
        boolean granted = false;
        try {
            for (UriPermission permission : context.getContentResolver().getPersistedUriPermissions()) {
                if (permission.isReadPermission() && tree.equals(permission.getUri())) {
                    granted = true;
                    break;
                }
            }
        } catch (RuntimeException error) {
            return GameInspection.hostIoError(error.getMessage());
        }
        if (!granted) {
            return GameInspection.permissionLost();
        }
        if (nativeInspectMissing) {
            return GameInspection.unavailable("当前 libselenis_android.so 尚未导出 nativeInspect 接口");
        }
        try {
            ensureNativeLoaded();
        } catch (LinkageError error) {
            String msg = error.getMessage();
            return GameInspection.hostIoError(
                    "无法加载内核运行库 libselenis_android.so" + (msg != null && !msg.isEmpty() ? (": " + msg) : ""));
        }
        String lockKey = GameDocuments.id(tree.toString());
        Object lock = INSPECT_LOCKS.computeIfAbsent(lockKey, k -> new Object());
        synchronized (lock) {
            if (guard.getAsBoolean()) {
                return GameInspection.hostIoError("校验已取消");
            }
            if (nativeInspectMissing) {
                return GameInspection.unavailable("当前 libselenis_android.so 尚未导出 nativeInspect 接口");
            }
            try (GameDocuments mount = GameDocuments.forInspect(context, tree, guard)) {
                if (guard.getAsBoolean()) {
                    return GameInspection.hostIoError("校验已取消");
                }
                byte[] gameArg = inspectGameArgument(mount);
                byte[][] namesArg = mount.names.toArray(new byte[0][]);
                int[] fdsArg = mount.descriptors();
                byte[] response = nativeInspect(gameArg, namesArg, fdsArg);
                return GameInspection.parseKernelJson(response);
            } catch (UnsatisfiedLinkError missingSymbol) {
                nativeInspectMissing = true;
                return GameInspection.unavailable("当前 libselenis_android.so 尚未导出 nativeInspect 接口");
            } catch (LinkageError linkageError) {
                return GameInspection.hostIoError(linkageError.getMessage());
            } catch (IOException | RuntimeException error) {
                return GameInspection.hostIoError(error.getMessage());
            }
        }
    }

    static byte[] inspectGameArgument(GameDocuments mount) {
        return (mount != null && mount.hasLooseFiles()) ? bytes(mount.directory.getPath()) : null;
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        try {
            ensureNativeLoaded();
            String path = getIntent().getStringExtra(GAME_PATH);
            String uri = getIntent().getStringExtra(DOCUMENT_TREE);
            if (uri == null && (path == null || path.isEmpty())) throw new IOException("未选择游戏目录");
            File game = uri == null ? new File(path).getCanonicalFile() : null;
            boolean allowSerica = getIntent().getBooleanExtra(EXTERNAL_SERICA, true);
            File root = new File(getFilesDir(), "selenis");
            if (!root.isDirectory() && !root.mkdirs() && !root.isDirectory()) {
                throw new IOException("Cannot create Selenis storage");
            }
            File store = new File(root, GameDocuments.id(uri == null ? game.getPath() : uri));
            int orientation = getIntent().getIntExtra("orientation", 6);
            backAction = resolveBackActionExtra(
                    getIntent().hasExtra(BACK_ACTION),
                    getIntent().getIntExtra(BACK_ACTION, BACK_ACTION_GAME_KEY),
                    getIntent().getBooleanExtra(BACK_CONFIRM, true));
            reducedEffects = getIntent().getBooleanExtra(REDUCED_EFFECTS, false);
            setRequestedOrientation(orientation);
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            if (Build.VERSION.SDK_INT >= 28) {
                WindowManager.LayoutParams lp = getWindow().getAttributes();
                lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
                getWindow().setAttributes(lp);
            }
            setVolumeControlStream(android.media.AudioManager.STREAM_MUSIC);
            if (Build.VERSION.SDK_INT >= 33) {
                backInvokedCallback = Api33BackHelper.register(this, this::handleBackAction);
            }
            thread = new HandlerThread("Selenis");
            thread.start();
            render = new Handler(thread.getLooper());

            SurfaceView view = new SurfaceView(this);
            view.getHolder().addCallback(this);
            view.setOnTouchListener((target, event) -> dispatchTouch(event));
            FrameLayout contents = new FrameLayout(this);
            contents.setBackgroundColor(0xFF0A1412);
            contents.addView(view);
            if (uri != null) {
                loading = buildLoadingVeil(getIntent().getStringExtra(GAME_TITLE));
                contents.addView(loading, new FrameLayout.LayoutParams(-1, -1));
            }
            if (getIntent().getBooleanExtra(DEBUG_HUD, false))
                diagnostics = new PlayerDiagnostics(this, contents);
            enqueue(() -> {
                choreographer = Choreographer.getInstance();
                if (uri == null) {
                    createPlayerSession(bytes(game.getPath()), bytes(store.getCanonicalPath()), allowSerica, null, null);
                } else {
                    try (GameDocuments mount = new GameDocuments(this, Uri.parse(uri), () -> closing)) {
                        createPlayerSession(bytes(mount.directory.getPath()), bytes(store.getCanonicalPath()),
                                allowSerica, mount.names.toArray(new byte[0][]), mount.descriptors());
                    }
                }
            });
            setContentView(contents);
            applyImmersiveMode();
        } catch (RuntimeException | IOException | LinkageError error) {
            showFailure(error);
        }
    }

    private boolean acquireSessionSlot() {
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(SESSION_WAIT_TIMEOUT_MS);
        synchronized (SESSION_MONITOR) {
            while (activeNativeSessions > 0 && !closing) {
                long remainingNs = deadline - System.nanoTime();
                if (remainingNs <= 0L) break;
                long waitMs = remainingNs / 1_000_000L;
                int waitNanos = (int) (remainingNs % 1_000_000L);
                try {
                    SESSION_MONITOR.wait(waitMs, waitNanos);
                } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            if (closing) return false;
            activeNativeSessions++;
            sessionTracked = true;
            return true;
        }
    }

    private void releaseSessionSlot() {
        synchronized (SESSION_MONITOR) {
            if (sessionTracked) {
                sessionTracked = false;
                if (activeNativeSessions > 0) activeNativeSessions--;
                SESSION_MONITOR.notifyAll();
            }
        }
    }

    private void createPlayerSession(byte[] gameArg, byte[] storeArg, boolean allowSerica,
                                     byte[][] namesArg, int[] fdsArg) {
        if (!acquireSessionSlot()) return;
        boolean kept = false;
        try {
            long handle = nativeCreate(gameArg, storeArg, allowSerica, namesArg, fdsArg);
            if (closing) {
                if (handle != 0) {
                    try { nativeDestroy(handle); } catch (RuntimeException ignored) {}
                }
            } else if (handle != 0) {
                player = handle;
                kept = true;
            }
        } finally {
            if (!kept) releaseSessionSlot();
        }
    }

    private void applyImmersiveMode() {
        Window window = getWindow();
        if (window == null) return;
        if (Build.VERSION.SDK_INT >= 30) {
            android.view.WindowInsetsController insets = window.getInsetsController();
            if (insets != null) {
                insets.hide(WindowInsets.Type.systemBars());
                insets.setSystemBarsBehavior(
                        android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            applyLegacyImmersiveMode();
        }
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveMode();
        } else {
            enqueue(() -> {
                if (touchTracker.cancelAll() && player != 0 && running) {
                    nativeTouch(player, 3, 0, 0, 0);
                }
            });
        }
    }

    @SuppressWarnings("deprecation")
    private void applyLegacyImmersiveMode() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
    }

    private View buildLoadingVeil(String gameTitle) {
        FrameLayout container = new FrameLayout(this);
        container.setBackground(new NocturnalVeilDrawable());
        container.setClickable(true);
        container.setFocusable(true);

        LinearLayout veil = new LinearLayout(this);
        veil.setOrientation(LinearLayout.VERTICAL);
        veil.setGravity(Gravity.CENTER);
        int pad = dp(32);
        veil.setPadding(pad, pad, pad, pad);

        int crescentId = getResources().getIdentifier("selenis_foreground", "drawable", getPackageName());
        if (crescentId != 0) {
            ImageView mark = new ImageView(this);
            mark.setImageResource(crescentId);
            LinearLayout.LayoutParams markLp = new LinearLayout.LayoutParams(dp(66), dp(66));
            markLp.bottomMargin = dp(16);
            veil.addView(mark, markLp);

            float animScale = Settings.Global.getFloat(
                    getContentResolver(), Settings.Global.ANIMATOR_DURATION_SCALE, 1f);
            if (!reducedEffects && animScale > 0f) {
                loadingPulse = ObjectAnimator.ofFloat(mark, View.ALPHA, 0.78f, 1.0f);
                loadingPulse.setDuration(1450L);
                loadingPulse.setRepeatMode(ValueAnimator.REVERSE);
                loadingPulse.setRepeatCount(ValueAnimator.INFINITE);
                loadingPulse.setInterpolator(new AccelerateDecelerateInterpolator());
                loadingPulse.start();
            }
        }

        if (gameTitle != null && !gameTitle.isEmpty()) {
            TextView title = new TextView(this);
            title.setText(gameTitle);
            title.setTextColor(0xFFF5EFE0);
            title.setTextSize(19);
            title.setLetterSpacing(0.01f);
            title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            title.setGravity(Gravity.CENTER);
            title.setMaxLines(2);
            title.setEllipsize(TextUtils.TruncateAt.END);
            LinearLayout.LayoutParams tLp = new LinearLayout.LayoutParams(-2, -2);
            tLp.bottomMargin = dp(14);
            veil.addView(title, tLp);
        }

        View hairline = new View(this);
        GradientDrawable rule = new GradientDrawable(
                GradientDrawable.Orientation.LEFT_RIGHT,
                new int[]{0x00F2E9D1, 0x4DF2E9D1, 0x00F2E9D1});
        hairline.setBackground(rule);
        LinearLayout.LayoutParams hlLp = new LinearLayout.LayoutParams(dp(44), Math.max(1, dp(1)));
        hlLp.bottomMargin = dp(14);
        veil.addView(hairline, hlLp);

        LinearLayout statusRow = new LinearLayout(this);
        statusRow.setOrientation(LinearLayout.HORIZONTAL);
        statusRow.setGravity(Gravity.CENTER_VERTICAL);

        ProgressBar spinner = new ProgressBar(this, null, android.R.attr.progressBarStyleSmall);
        spinner.setIndeterminateTintList(ColorStateList.valueOf(0xFFEAE0C6));
        LinearLayout.LayoutParams spLp = new LinearLayout.LayoutParams(dp(16), dp(16));
        spLp.setMarginEnd(dp(10));
        statusRow.addView(spinner, spLp);

        TextView msg = new TextView(this);
        msg.setText("正在准备游戏资源…");
        msg.setTextColor(0xFFA2B8AE);
        msg.setTextSize(13.5f);
        msg.setLetterSpacing(0.03f);
        statusRow.addView(msg);

        veil.addView(statusRow, new LinearLayout.LayoutParams(-2, -2));
        container.addView(veil, new FrameLayout.LayoutParams(-1, -1));
        return container;
    }

    @Override protected void onResume() {
        super.onResume();
        applyImmersiveMode();
        enqueue(() -> {
            visible = true;
            schedule();
        });
    }

    @Override protected void onPause() {
        if (isFinishing()) {
            // Release the native player & IsolatedFileStore lease before the caller resumes,
            // preventing rapid-relaunch or immediate save-management EAGAIN races.
            teardownPlayerSession(false);
        } else {
            enqueue(() -> {
                visible = false;
                schedule();
            });
        }
        super.onPause();
    }

    @SuppressWarnings("deprecation")
    @Override public void onBackPressed() {
        handleBackAction();
    }

    private void handleBackAction() {
        if (closing || isFinishing() || isDestroyed()) return;
        if (overlay != null && overlay.isShowing()) return;
        if (backAction == BACK_ACTION_GAME_KEY) {
            boolean loadingActive = loading != null && loading.getVisibility() == View.VISIBLE;
            if (!loadingActive) {
                enqueue(() -> {
                    if (player != 0 && running) {
                        nativeKey(player, NATIVE_KEY_BACK, true);
                        nativeKey(player, NATIVE_KEY_BACK, false);
                    }
                });
                return;
            }
        } else if (backAction == BACK_ACTION_EXIT_DIRECT) {
            finish();
            return;
        }
        Dialog dialog = buildPineDialog(
                "退出当前游戏？",
                "将返回 Selenis 启动台，未保存的进度可能会丢失。",
                null,
                null,
                true,
                "退出游戏",
                () -> {
                    overlay = null;
                    finish();
                },
                "继续游玩",
                () -> {
                    overlay = null;
                    applyImmersiveMode();
                });
        dialog.setOnCancelListener(d -> {
            overlay = null;
            applyImmersiveMode();
        });
        overlay = dialog;
        dialog.show();
    }

    @Override protected void onDestroy() {
        if (Build.VERSION.SDK_INT >= 33 && backInvokedCallback != null) {
            Api33BackHelper.unregister(this, backInvokedCallback);
            backInvokedCallback = null;
        }
        teardownPlayerSession(true);
        super.onDestroy();
    }

    private void teardownPlayerSession(boolean quitWorker) {
        closing = true;
        lastDialogToken = Long.MIN_VALUE;
        synchronized (SESSION_MONITOR) {
            SESSION_MONITOR.notifyAll();
        }
        if (loadingPulse != null) {
            loadingPulse.cancel();
            loadingPulse = null;
        }
        if (overlay != null) {
            try { overlay.dismiss(); } catch (RuntimeException ignored) {}
            overlay = null;
        }
        Handler owner = render;
        HandlerThread worker = thread;
        if (owner != null) {
            CountDownLatch released = new CountDownLatch(1);
            boolean posted = owner.post(() -> {
                try {
                    if (choreographer != null) choreographer.removeFrameCallback(draw);
                    running = false;
                    visible = false;
                    touchTracker.cancelAll();
                    long dead = player;
                    player = 0;
                    if (dead != 0) nativeDestroy(dead);
                } finally {
                    releaseSessionSlot();
                    if (quitWorker && worker != null) worker.quitSafely();
                    released.countDown();
                }
            });
            if (posted) {
                try {
                    released.await(1500L, TimeUnit.MILLISECONDS);
                } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                }
            } else {
                releaseSessionSlot();
                if (quitWorker && worker != null) worker.quitSafely();
            }
        } else {
            releaseSessionSlot();
        }
    }

    @Override public void surfaceCreated(SurfaceHolder holder) {
        Surface surface = holder.getSurface();
        enqueue(() -> {
            if (player == 0 || !surface.isValid()) return;
            nativeSurface(player, surface);
            surfaceReady = true;
            schedule();
        });
    }

    @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}

    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        if (render == null) return;
        // SurfaceHolder requires rendering to stop before this callback returns.
        // The renderer never waits on UI, including when presenting a dialog.
        java.util.concurrent.CountDownLatch detached = new java.util.concurrent.CountDownLatch(1);
        Handler owner = render;
        if (!owner.post(() -> {
            try {
                surfaceReady = false;
                schedule();
                if (player != 0) nativeSurface(player, null);
            } catch (RuntimeException error) {
                showFailure(error);
            } finally {
                detached.countDown();
            }
        })) return;
        boolean interrupted = false;
        for (;;) {
            try {
                detached.await();
                break;
            } catch (InterruptedException error) {
                interrupted = true;
            }
        }
        if (interrupted) Thread.currentThread().interrupt();
    }

    private void schedule() {
        boolean enabled = visible && surfaceReady && player != 0 && !closing;
        if (running == enabled) return;
        running = enabled;
        if (enabled) {
            if (diagnostics != null) diagnostics.reset();
            nativeForeground(player, true);
            choreographer.postFrameCallback(draw);
        } else {
            choreographer.removeFrameCallback(draw);
            touchTracker.cancelAll();
            if (player != 0) nativeForeground(player, false);
        }
    }

    private void drawFrame() {
        if (!running || closing) return;
        try {
            choreographer.postFrameCallback(draw);
            boolean swapped;
            if (diagnostics == null) {
                swapped = nativeFrame(player);
            } else {
                long begin = System.nanoTime();
                swapped = nativeFrame(player);
                long end = System.nanoTime();
                if (!closing && diagnostics.frame(begin, end, swapped)) {
                    byte[] details = diagnostics.needsNativeDetails() ? nativeDebugInfo(player) : null;
                    diagnostics.publish(end, details);
                }
            }
            if (closing) {
                choreographer.removeFrameCallback(draw);
                running = false;
                return;
            }
            if (swapped && loading != null) {
                View ready = loading;
                loading = null;
                boolean fadeOut = !reducedEffects;
                runOnUiThread(() -> {
                    if (loadingPulse != null) {
                        loadingPulse.cancel();
                        loadingPulse = null;
                    }
                    if (fadeOut) {
                        ready.animate()
                                .alpha(0f)
                                .setDuration(70L)
                                .withEndAction(() -> ready.setVisibility(View.GONE))
                                .start();
                    } else {
                        ready.setVisibility(View.GONE);
                    }
                });
            }
        } catch (RuntimeException error) {
            choreographer.removeFrameCallback(draw);
            running = false;
            touchTracker.cancelAll();
            if (player != 0) {
                try { nativeForeground(player, false); } catch (RuntimeException ignored) {}
            }
            showFailure(error);
        }
    }

    @SuppressWarnings("unused") // Called by JNI on explicit in-game [exit] after saves complete.
    private void onNativeExitRequested() {
        closing = true;
        runOnUiThread(() -> {
            if (!isFinishing() && !isDestroyed()) finish();
        });
    }

    private boolean dispatchTouch(MotionEvent event) {
        switch (event.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                touchDown(event, event.getActionIndex(), true);
                break;
            case MotionEvent.ACTION_POINTER_DOWN:
                touchDown(event, event.getActionIndex(), false);
                break;
            case MotionEvent.ACTION_MOVE:
                for (int index = 0; index < event.getPointerCount(); ++index) {
                    int id = event.getPointerId(index);
                    float x = event.getX(index), y = event.getY(index);
                    enqueue(() -> {
                        if (player != 0 && running && touchTracker.isLive(id)) {
                            nativeTouch(player, 1, id, x, y);
                        }
                    });
                }
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int idx = event.getActionIndex();
                int id = event.getPointerId(idx);
                float x = event.getX(idx), y = event.getY(idx);
                enqueue(() -> {
                    if (player != 0 && running && touchTracker.onPointerUp(id)) {
                        nativeTouch(player, 2, id, x, y);
                    }
                });
                break;
            }
            case MotionEvent.ACTION_CANCEL:
                enqueue(() -> {
                    if (touchTracker.cancelAll() && player != 0 && running) {
                        nativeTouch(player, 3, 0, 0, 0);
                    }
                });
                break;
            default:
                return false;
        }
        return true;
    }

    private void touchDown(MotionEvent event, int index, boolean primary) {
        int id = event.getPointerId(index);
        float x = event.getX(index), y = event.getY(index);
        enqueue(() -> {
            if (player == 0 || !running) return;
            boolean needCancel = primary ? touchTracker.onPrimaryDown(id) : touchTracker.onPointerDown(id);
            if (needCancel) nativeTouch(player, 3, 0, 0, 0);
            nativeTouch(player, 0, id, x, y);
        });
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (overlay != null && overlay.isShowing()) {
            return super.dispatchKeyEvent(event);
        }
        int code;
        switch (event.getKeyCode()) {
            case KeyEvent.KEYCODE_CTRL_LEFT:
            case KeyEvent.KEYCODE_CTRL_RIGHT: code = 17; break;
            case KeyEvent.KEYCODE_ENTER:
            case KeyEvent.KEYCODE_BUTTON_A: code = 13; break;
            case KeyEvent.KEYCODE_SPACE: code = 32; break;
            case KeyEvent.KEYCODE_ESCAPE:
            case KeyEvent.KEYCODE_BUTTON_B: code = 27; break;
            default: return super.dispatchKeyEvent(event);
        }
        int action = event.getAction();
        if (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) return true;
        boolean down = action == KeyEvent.ACTION_DOWN;
        if (event.getRepeatCount() == 0) {
            enqueue(() -> { if (player != 0 && running) nativeKey(player, code, down); });
        }
        return true;
    }

    @SuppressWarnings("unused") // Called on the render thread by JNI.
    private void presentDialog(long token, byte[] title, byte[] text, boolean cancel,
                               boolean hasInput, int limit) {
        runOnUiThread(() -> {
            if (closing || isFinishing() || isDestroyed()) return;
            if (overlay != null) {
                try { overlay.dismiss(); } catch (RuntimeException ignored) {}
            }
            AtomicBoolean settled = new AtomicBoolean(false);
            String titleStr = decode(title);
            String textStr = decode(text);
            boolean retrySameToken = hasInput && token == lastDialogToken;
            lastDialogToken = token;
            EditText input = hasInput ? buildStyledInput(textStr, limit) : null;
            // Artemis [dialog textfield=...] uses message as the initial editor text, not static subtitle prose.
            String bodyText = hasInput ? null : textStr;
            String errorText = retrySameToken ? "包含当前游戏编码不支持的字符，请修改后重试。" : null;
            Dialog dialog = buildPineDialog(
                    titleStr,
                    bodyText,
                    input,
                    errorText,
                    cancel,
                    getString(android.R.string.ok),
                    () -> {
                        if (settled.compareAndSet(false, true)) dialogResult(token, true, input, limit);
                    },
                    cancel ? getString(android.R.string.cancel) : null,
                    () -> {
                        if (settled.compareAndSet(false, true)) dialogResult(token, false, input, limit);
                    });
            if (cancel) {
                dialog.setOnCancelListener(d -> {
                    if (settled.compareAndSet(false, true)) dialogResult(token, false, input, limit);
                });
            }
            overlay = dialog;
            dialog.show();
        });
    }

    private void dialogResult(long token, boolean accepted, EditText input, int limit) {
        String raw = input == null ? "" : input.getText().toString();
        byte[] response = bytes(sanitizeDialogInput(raw, limit));
        overlay = null;
        applyImmersiveMode();
        enqueue(() -> {
            touchTracker.cancelAll();
            if (player != 0) nativeDialog(player, token, accepted, response);
        });
    }

    private void showFailure(Throwable error) {
        runOnUiThread(() -> {
            if (closing || isFinishing() || isDestroyed()) return;
            if (overlay != null) {
                try { overlay.dismiss(); } catch (RuntimeException ignored) {}
            }
            String msg = error.getMessage();
            if (msg == null || msg.isEmpty()) msg = error.getClass().getSimpleName();
            Dialog dialog = buildPineDialog(
                    "Selenis",
                    msg,
                    null,
                    null,
                    false,
                    getString(android.R.string.ok),
                    this::finish,
                    null,
                    null);
            overlay = dialog;
            dialog.show();
        });
    }

    private EditText buildStyledInput(String initialText, int limit) {
        EditText input = new EditText(this);
        input.setFilters(new InputFilter[]{new DialogInputFilter(limit)});
        input.setTextColor(0xFFF5EFE0);
        input.setHintTextColor(0xFF6E887E);
        input.setTextSize(15);
        input.setSingleLine(true);
        input.setImeOptions(EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_EXTRACT_UI);
        input.setPadding(dp(14), dp(12), dp(14), dp(12));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xCC0A1613);
        bg.setCornerRadius(dp(12));
        bg.setStroke(Math.max(1, dp(1.1f)), 0xFF34584E);
        input.setBackground(bg);
        String cleanInitial = sanitizeDialogInput(initialText, limit);
        if (!cleanInitial.isEmpty()) {
            input.setText(cleanInitial);
            input.setSelection(cleanInitial.length());
        }
        return input;
    }

    @SuppressWarnings("deprecation")
    private static void configureDialogSoftInput(Window window) {
        window.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE
                | WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE);
    }

    private Dialog buildPineDialog(String titleText, String bodyText, EditText input, String errorText,
                                   boolean cancelable, String okLabel, Runnable onOk,
                                   String cancelLabel, Runnable onCancel) {
        Dialog dialog = new Dialog(this);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        dialog.setCancelable(cancelable);
        dialog.setCanceledOnTouchOutside(cancelable);

        Window window = dialog.getWindow();
        if (window != null) {
            window.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            window.addFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
            window.setDimAmount(0.62f);
            if (input != null) {
                configureDialogSoftInput(window);
            }
            if (!reducedEffects && Build.VERSION.SDK_INT >= 31) {
                try {
                    WindowManager wm = window.getWindowManager();
                    if (wm == null || wm.isCrossWindowBlurEnabled()) {
                        window.addFlags(WindowManager.LayoutParams.FLAG_BLUR_BEHIND);
                        WindowManager.LayoutParams lp = window.getAttributes();
                        lp.setBlurBehindRadius(dp(22));
                        window.setAttributes(lp);
                    }
                } catch (RuntimeException ignored) {
                }
            }
        }

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(new SpecularCardDrawable(
                0xEC162C27, 0xF20D1C18, 0x52F5EFE0, 0x16DCE8E0, dp(22), Math.max(1f, dp(1.05f))));
        int screenH = getResources().getDisplayMetrics().heightPixels;
        boolean compactHeight = screenH < dp(460);
        int pad = dp(compactHeight ? 18 : 24);
        card.setPadding(pad, pad, pad, dp(compactHeight ? 16 : 20));

        if (titleText != null && !titleText.isEmpty()) {
            TextView heading = new TextView(this);
            heading.setText(titleText);
            heading.setTextColor(0xFFF5EFE0);
            heading.setTextSize(compactHeight ? 17 : 18);
            heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            card.addView(heading);
        }

        if (bodyText != null && !bodyText.isEmpty()) {
            TextView body = new TextView(this);
            body.setText(bodyText);
            body.setTextColor(0xFFC2D2CA);
            body.setTextSize(14);
            body.setLineSpacing(0f, 1.35f);
            LinearLayout.LayoutParams bLp = new LinearLayout.LayoutParams(-1, -2);
            bLp.topMargin = dp(10);
            card.addView(body, bLp);
        }

        if (input != null) {
            LinearLayout.LayoutParams inLp = new LinearLayout.LayoutParams(-1, -2);
            inLp.topMargin = dp(compactHeight ? 12 : 14);
            card.addView(input, inLp);
            input.setOnEditorActionListener((v, actionId, keyEvent) -> {
                boolean submit = actionId == EditorInfo.IME_ACTION_DONE
                        || actionId == EditorInfo.IME_ACTION_GO
                        || (keyEvent != null && keyEvent.getAction() == KeyEvent.ACTION_DOWN
                            && keyEvent.getKeyCode() == KeyEvent.KEYCODE_ENTER);
                if (submit) {
                    dialog.dismiss();
                    if (onOk != null) onOk.run();
                    return true;
                }
                return false;
            });
        }

        if (errorText != null && !errorText.isEmpty()) {
            TextView err = new TextView(this);
            err.setText(errorText);
            err.setTextColor(0xFFF09878);
            err.setTextSize(12.5f);
            err.setLineSpacing(0f, 1.25f);
            LinearLayout.LayoutParams eLp = new LinearLayout.LayoutParams(-1, -2);
            eLp.topMargin = dp(8);
            card.addView(err, eLp);
        }

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams btnRowLp = new LinearLayout.LayoutParams(-1, -2);
        btnRowLp.topMargin = dp(compactHeight ? 16 : 22);

        if (cancelLabel != null) {
            TextView cancelBtn = makeDialogButton(cancelLabel, false);
            cancelBtn.setOnClickListener(v -> {
                dialog.dismiss();
                if (onCancel != null) onCancel.run();
            });
            LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(-2, dp(42));
            cLp.setMarginEnd(dp(10));
            buttons.addView(cancelBtn, cLp);
        }

        TextView okBtn = makeDialogButton(okLabel, true);
        okBtn.setOnClickListener(v -> {
            dialog.dismiss();
            if (onOk != null) onOk.run();
        });
        buttons.addView(okBtn, new LinearLayout.LayoutParams(-2, dp(42)));

        card.addView(buttons, btnRowLp);
        card.setElevation(dp(10));
        if (Build.VERSION.SDK_INT >= 28) {
            card.setOutlineSpotShadowColor(0x52000000);
            card.setOutlineAmbientShadowColor(0x28000000);
        }

        FrameLayout frame = new FrameLayout(this);
        frame.setClipChildren(false);
        frame.setClipToPadding(false);
        int marginH = dp(20);
        int marginTop = dp(compactHeight ? 10 : 16);
        int marginBottom = dp(compactHeight ? 12 : 28);
        frame.setPadding(marginH, marginTop, marginH, marginBottom);
        frame.addView(card, new FrameLayout.LayoutParams(-1, -2));

        ScrollView scroll = new ScrollView(this);
        scroll.setVerticalScrollBarEnabled(false);
        scroll.setClipChildren(false);
        scroll.setClipToPadding(false);
        scroll.addView(frame, new FrameLayout.LayoutParams(-1, -2));

        dialog.setContentView(scroll);
        if (window != null) {
            int screenW = getResources().getDisplayMetrics().widthPixels;
            int targetCardW = Math.min(screenW - dp(40), dp(430));
            window.setLayout(targetCardW + marginH * 2, ViewGroup.LayoutParams.WRAP_CONTENT);
        }
        return dialog;
    }

    static int resolveBackActionExtra(boolean hasActionExtra, int actionExtra, boolean legacyConfirm) {
        if (hasActionExtra) {
            if (actionExtra == BACK_ACTION_GAME_KEY
                    || actionExtra == BACK_ACTION_EXIT_CONFIRM
                    || actionExtra == BACK_ACTION_EXIT_DIRECT) {
                return actionExtra;
            }
            return BACK_ACTION_GAME_KEY;
        }
        return legacyConfirm ? BACK_ACTION_EXIT_CONFIRM : BACK_ACTION_EXIT_DIRECT;
    }

    public static String sanitizePcTouchCompat(String raw) {
        if (PC_TOUCH_COMPAT_ON.equals(raw)) return PC_TOUCH_COMPAT_ON;
        if (PC_TOUCH_COMPAT_OFF.equals(raw)) return PC_TOUCH_COMPAT_OFF;
        return PC_TOUCH_COMPAT_AUTO;
    }

    /** Strip C0/DEL/C1 control characters and enforce Unicode scalar length matching dialog_commands.cpp. */
    static String sanitizeDialogInput(String raw, int maxCodePoints) {
        if (raw == null || raw.isEmpty()) return "";
        StringBuilder out = new StringBuilder(raw.length());
        int count = 0;
        for (int i = 0; i < raw.length(); ) {
            int cp = raw.codePointAt(i);
            i += Character.charCount(cp);
            if (isDisallowedDialogControl(cp)) continue;
            if (maxCodePoints > 0 && count >= maxCodePoints) break;
            out.appendCodePoint(cp);
            count++;
        }
        return out.toString();
    }

    static boolean isDisallowedDialogControl(int codePoint) {
        return codePoint < 0x20 || (codePoint >= 0x7F && codePoint <= 0x9F);
    }

    private static final class DialogInputFilter implements InputFilter {
        private final int maxCodePoints;

        DialogInputFilter(int maxCodePoints) {
            this.maxCodePoints = maxCodePoints;
        }

        @Override
        public CharSequence filter(CharSequence source, int start, int end,
                                   Spanned dest, int dstart, int dend) {
            StringBuilder cleaned = new StringBuilder(Math.max(0, end - start));
            boolean modified = false;
            int i = start;
            while (i < end) {
                int cp = Character.codePointAt(source, i);
                int step = Character.charCount(cp);
                if (i + step > end) {
                    modified = true;
                    break;
                }
                i += step;
                if (isDisallowedDialogControl(cp)) {
                    modified = true;
                    continue;
                }
                cleaned.appendCodePoint(cp);
            }
            if (maxCodePoints > 0) {
                int existingBefore = Character.codePointCount(dest, 0, dstart);
                int existingAfter = Character.codePointCount(dest, dend, dest.length());
                int keep = maxCodePoints - existingBefore - existingAfter;
                if (keep <= 0) {
                    return "";
                }
                int srcPoints = Character.codePointCount(cleaned, 0, cleaned.length());
                if (srcPoints > keep) {
                    int cut = Character.offsetByCodePoints(cleaned, 0, keep);
                    cleaned.setLength(cut);
                    modified = true;
                }
            }
            return modified ? cleaned.toString() : null;
        }
    }

    /** Tracks live Android pointer IDs so focus loss or swallowed UP never triggers duplicate/unknown touch IDs. */
    static final class TouchTracker {
        private final Set<Integer> live = new HashSet<>();

        boolean onPrimaryDown(int id) {
            boolean needCancel = !live.isEmpty();
            live.clear();
            live.add(id);
            return needCancel;
        }

        boolean onPointerDown(int id) {
            boolean duplicate = live.contains(id);
            if (duplicate) {
                live.clear();
            }
            live.add(id);
            return duplicate;
        }

        boolean isLive(int id) {
            return live.contains(id);
        }

        boolean onPointerUp(int id) {
            return live.remove(id);
        }

        boolean cancelAll() {
            if (live.isEmpty()) return false;
            live.clear();
            return true;
        }

        int size() {
            return live.size();
        }
    }

    private TextView makeDialogButton(String label, boolean primary) {
        TextView btn = new TextView(this);
        btn.setText(label);
        btn.setTextColor(primary ? 0xFF10241F : 0xFFB8CBC1);
        btn.setTextSize(14);
        btn.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        btn.setGravity(Gravity.CENTER);
        btn.setMinWidth(dp(86));
        btn.setPadding(dp(20), 0, dp(20), 0);

        Drawable content;
        if (primary) {
            content = new SpecularCardDrawable(
                    0xFFF8F1DE, 0xFFE6D9BA, 0x80FFFDF6, 0x1810241F, dp(13), Math.max(1f, dp(0.9f)));
        } else {
            content = new SpecularCardDrawable(
                    0x5C1B332D, 0x44122520, 0x38DCE8E0, 0x12DCE8E0, dp(13), Math.max(1f, dp(1f)));
        }
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(13));
        btn.setBackground(new RippleDrawable(
                ColorStateList.valueOf(primary ? 0x2A10241F : 0x24F2E9D1), content, mask));
        return btn;
    }

    private static final class NocturnalVeilDrawable extends Drawable {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint auraPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Rect lastBounds = new Rect();

        @Override
        public void draw(Canvas canvas) {
            Rect b = getBounds();
            int w = b.width(), h = b.height();
            if (w <= 0 || h <= 0) return;
            if (!b.equals(lastBounds)) {
                lastBounds.set(b);
                paint.setShader(new LinearGradient(
                        b.left, b.top, b.left, b.bottom,
                        new int[]{0xFF112420, 0xFF0B1815, 0xFF07100E},
                        new float[]{0f, 0.55f, 1f},
                        Shader.TileMode.CLAMP));
                float r = Math.min(w, h) * 0.52f;
                auraPaint.setShader(new RadialGradient(
                        b.left + w * 0.5f, b.top + h * 0.44f, r,
                        new int[]{0x28F2E9D1, 0x129FB7A5, Color.TRANSPARENT},
                        new float[]{0f, 0.48f, 1f},
                        Shader.TileMode.CLAMP));
            }
            canvas.drawRect(b, paint);
            canvas.drawRect(b, auraPaint);
        }

        @Override public void setAlpha(int alpha) { paint.setAlpha(alpha); auraPaint.setAlpha(alpha); }
        @Override public void setColorFilter(ColorFilter colorFilter) {
            paint.setColorFilter(colorFilter);
            auraPaint.setColorFilter(colorFilter);
        }
        @SuppressWarnings("deprecation")
        @Override public int getOpacity() { return PixelFormat.OPAQUE; }
    }

    private static final class SpecularCardDrawable extends Drawable {
        private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint rimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private final Rect lastBounds = new Rect();
        private final int topFill, bottomFill, rimStart, rimEnd;
        private final float radius, strokeWidth;

        SpecularCardDrawable(int topFill, int bottomFill, int rimStart, int rimEnd,
                             float radius, float strokeWidth) {
            this.topFill = topFill;
            this.bottomFill = bottomFill;
            this.rimStart = rimStart;
            this.rimEnd = rimEnd;
            this.radius = radius;
            this.strokeWidth = strokeWidth;
            rimPaint.setStyle(Paint.Style.STROKE);
            rimPaint.setStrokeWidth(strokeWidth);
        }

        @Override
        public void draw(Canvas canvas) {
            Rect b = getBounds();
            int w = b.width(), h = b.height();
            if (w <= 0 || h <= 0) return;
            if (!b.equals(lastBounds)) {
                lastBounds.set(b);
                fillPaint.setShader(new LinearGradient(b.left, b.top, b.left, b.bottom, topFill, bottomFill, Shader.TileMode.CLAMP));
                rimPaint.setShader(new LinearGradient(b.left, b.top, b.right, b.bottom, rimStart, rimEnd, Shader.TileMode.CLAMP));
            }
            float r = Math.min(radius, Math.min(w, h) * 0.5f);
            float half = strokeWidth * 0.5f;
            rect.set(b.left + half, b.top + half, b.right - half, b.bottom - half);
            canvas.drawRoundRect(rect, r, r, fillPaint);
            canvas.drawRoundRect(rect, r, r, rimPaint);
        }

        @Override
        public void getOutline(Outline outline) {
            Rect b = getBounds();
            if (b.isEmpty()) return;
            float r = Math.min(radius, Math.min(b.width(), b.height()) * 0.5f);
            outline.setRoundRect(b, r);
            outline.setAlpha(Color.alpha(topFill) / 255f);
        }

        @Override public void setAlpha(int alpha) { fillPaint.setAlpha(alpha); rimPaint.setAlpha(alpha); }
        @Override public void setColorFilter(ColorFilter colorFilter) {
            fillPaint.setColorFilter(colorFilter);
            rimPaint.setColorFilter(colorFilter);
        }
        @SuppressWarnings("deprecation")
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }

    private static final class Api33BackHelper {
        static Object register(Activity activity, Runnable onBack) {
            android.window.OnBackInvokedCallback cb = onBack::run;
            activity.getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, cb);
            return cb;
        }

        static void unregister(Activity activity, Object handle) {
            if (handle instanceof android.window.OnBackInvokedCallback) {
                try {
                    activity.getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(
                            (android.window.OnBackInvokedCallback) handle);
                } catch (RuntimeException ignored) {
                }
            }
        }
    }

    private int dp(float value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private interface OwnerWork { void run() throws IOException; }

    private void enqueue(OwnerWork work) {
        if (render == null || closing) return;
        render.post(() -> {
            if (closing) return;
            try { work.run(); }
            catch (RuntimeException | IOException | LinkageError error) { showFailure(error); }
        });
    }

    private static byte[] bytes(String value) { return value.getBytes(StandardCharsets.UTF_8); }
    private static String decode(byte[] value) { return new String(value, StandardCharsets.UTF_8); }

    public static native byte[] nativeInspect(byte[] game, byte[][] names, int[] descriptors);

    private native long nativeCreate(byte[] game, byte[] store, boolean allowSerica, byte[][] names, int[] descriptors);
    private native void nativeSurface(long session, Surface surface);
    private native void nativeForeground(long session, boolean visible);
    private native boolean nativeFrame(long session);
    private native byte[] nativeDebugInfo(long session);
    private native void nativeTouch(long session, int action, int id, float x, float y);
    private native void nativeKey(long session, int key, boolean down);
    private native void nativeDialog(long session, long token, boolean accepted, byte[] text);
    private native void nativeDestroy(long session);
}
