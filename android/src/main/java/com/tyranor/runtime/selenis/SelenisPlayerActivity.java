package com.tyranor.runtime.selenis;

import android.animation.ObjectAnimator;
import android.animation.ValueAnimator;
import android.app.Activity;
import android.app.Dialog;
import android.content.Context;
import android.content.Intent;
import android.content.UriPermission;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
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
import android.graphics.drawable.StateListDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.provider.Settings;
import android.text.Editable;
import android.text.InputFilter;
import android.text.TextWatcher;
import android.text.Spanned;
import android.text.TextUtils;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.Display;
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
import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.BooleanSupplier;

/** Surface and input owner for the independent Selenis runtime. */
public final class SelenisPlayerActivity extends Activity implements SurfaceHolder.Callback {
    public static final String GAME_PATH = "gamePath";
    public static final String DOCUMENT_TREE = "org.selenis.player.DOCUMENT_TREE";
    public static final String EXTERNAL_SERICA = "org.selenis.player.EXTERNAL_SERICA";
    public static final String DEBUG_HUD = "org.selenis.player.DEBUG_HUD";
    /** Optional launcher palette for player controls. Never tints the game surface. */
    public static final String DEBUG_PALETTE = "org.selenis.player.DEBUG_PALETTE";
    public static final String FRAME_RATE = "org.selenis.player.FRAME_RATE";
    public static final int FRAME_RATE_AUTO = 0;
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
    /** Optional directory containing host-managed libselenis_android.so and companion .so libraries. */
    public static final String NATIVE_LIBRARY_DIR = "org.selenis.player.NATIVE_LIBRARY_DIR";
    /** Optional explicit path for runtime-loaded libserica.so (empty string explicitly disables Serica). */
    public static final String SERICA_LIBRARY_PATH = "org.selenis.player.SERICA_LIBRARY_PATH";
    private static final String[] NATIVE_LIBRARY_LOAD_ORDER_ARRAY = {
            "libc++_shared.so",
            "libiconv.so",
            "libavutil.so",
            "libswresample.so",
            "libswscale.so",
            "libavcodec.so",
            "libavformat.so",
            "libselenis_android.so"
    };
    /** Order of supported external overrides. Only present files are preloaded. The APK itself uses DT_NEEDED. */
    public static final List<String> NATIVE_LIBRARY_LOAD_ORDER =
            Collections.unmodifiableList(Arrays.asList(NATIVE_LIBRARY_LOAD_ORDER_ARRAY));
    public static final String SERICA_LIBRARY_NAME = "libserica.so";
    private static final int MAX_SERICA_PATH_BYTES = 4096;
    private static final int NATIVE_KEY_BACK = 8;
    private static final long SESSION_WAIT_TIMEOUT_MS = 2500L;
    private static final ConcurrentHashMap<String, Object> INSPECT_LOCKS = new ConcurrentHashMap<>();
    private static final Object SESSION_MONITOR = new Object();
    private static final Set<File> PLAYING_STORES = new HashSet<>();
    private static final Set<File> TRANSFERRING_STORES = new HashSet<>();
    private static volatile boolean nativeInspectMissing;
    private static final NativeLoaderState NATIVE_STATE = new NativeLoaderState(
            new NativeLibraryLoader() {
                @Override public void loadPath(String absolutePath) { System.load(absolutePath); }
                @Override public void loadLibrary(String shortName) { System.loadLibrary(shortName); }
            },
            SelenisPlayerActivity::nativeSetSericaPath);

    private PlayerDiagnostics diagnostics;
    private PlayerDiagnostics.Palette colors = new PlayerDiagnostics.Palette(null);
    // Only the UI thread accesses the veil. The render owner signals its first swap once.
    private View loading;
    private ObjectAnimator loadingPulse;
    private boolean awaitingFirstSwap;
    private HandlerThread thread;
    private Handler render;
    private Choreographer choreographer;
    private long player;
    private final AtomicReference<NativeLoaderState.LaunchReservation> launchReservation = new AtomicReference<>();
    private StoreLease sessionLease;
    private boolean visible;
    private Surface activeSurface;
    private FramePacer framePacer;
    private volatile boolean sessionPublished;
    private volatile SurfaceRequest surfaceRequest;
    private boolean running;
    private int backAction = BACK_ACTION_GAME_KEY;
    private boolean reducedEffects;
    private Object backInvokedCallback;
    private Dialog overlay;
    private long lastDialogToken = Long.MIN_VALUE;
    private final TouchTracker touchTracker = new TouchTracker();
    private final HardwareKeys hardwareKeys = new HardwareKeys();
    private volatile boolean closing;
    private volatile boolean failed;
    private final Choreographer.FrameCallback draw = this::drawFrame;

    // SurfaceHolder may reuse the same Surface object after destruction.
    // Each creation has its own claim, independent of object identity.
    static final class SurfaceRequest {
        final Surface surface;
        private enum State { READY, HELD, RETIRED }
        private final AtomicReference<State> state = new AtomicReference<>(State.READY);
        SurfaceRequest(Surface surface) { this.surface = surface; }
        boolean claim() { return state.compareAndSet(State.READY, State.HELD); }

        // The owner can release a failed claim only if the UI has not already
        // retired this generation. A retired holder can reuse its Surface object.
        boolean retry() { return state.compareAndSet(State.HELD, State.READY); }
        boolean retireNeedsDetach() { return state.getAndSet(State.RETIRED) == State.HELD; }

        // A failed pause must not skip releasing the native window or mask the first error.
        static void stopAndDetach(Runnable stop, Runnable detach) {
            Throwable primary = null;
            try {
                stop.run();
            } catch (RuntimeException | LinkageError error) {
                primary = error;
                throw error;
            } finally {
                try {
                    detach.run();
                } catch (RuntimeException | LinkageError error) {
                    if (primary == null) throw error;
                    if (primary != error) primary.addSuppressed(error);
                }
            }
        }
    }

    /** Observation only. Use reserveSaveTransfer for file operations that must exclude new launches. */
    public static void awaitSessionClosed() {
        if (!awaitSessionClosed(SESSION_WAIT_TIMEOUT_MS))
            throw new IllegalStateException("上次游戏还未关闭，请稍后重试");
    }

    static boolean awaitSessionClosed(long timeoutMs) {
        synchronized (SESSION_MONITOR) {
            return waitForStores(PLAYING_STORES::isEmpty, timeoutMs);
        }
    }

    private static boolean waitForStores(BooleanSupplier ready, long timeoutMs) {
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(Math.max(0L, timeoutMs));
        while (!ready.getAsBoolean()) {
            long remainingNs = deadline - System.nanoTime();
            if (remainingNs <= 0L) return false;
            try {
                TimeUnit.NANOSECONDS.timedWait(SESSION_MONITOR, remainingNs);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
                return false;
            }
        }
        return !Thread.currentThread().isInterrupted();
    }

    /** Process-local exclusion between managed games and manual backup or import. */
    public static final class StoreLease implements AutoCloseable {
        private final File directory;
        private final Set<File> owners;
        private boolean released;

        private StoreLease(File directory, Set<File> owners) {
            this.directory = directory;
            this.owners = owners;
        }

        public File directory() { return directory; }

        @Override public void close() {
            synchronized (SESSION_MONITOR) {
                if (released) return;
                released = true;
                owners.remove(directory);
                SESSION_MONITOR.notifyAll();
            }
        }
    }

    public static StoreLease reserveSaveTransfer(File store) throws IOException {
        return reserveStore(store, false, () -> false, SESSION_WAIT_TIMEOUT_MS);
    }

    static StoreLease reserveStore(File store, boolean playing, BooleanSupplier cancelled, long timeoutMs)
            throws IOException {
        File directory = store.getCanonicalFile();
        synchronized (SESSION_MONITOR) {
            boolean available = waitForStores(() -> cancelled.getAsBoolean()
                    || (!PLAYING_STORES.contains(directory) && !TRANSFERRING_STORES.contains(directory)),
                    timeoutMs);
            if (!available || cancelled.getAsBoolean()) {
                throw new IOException("存档库正在使用或操作已取消，请稍后重试");
            }
            Set<File> owners = playing ? PLAYING_STORES : TRANSFERRING_STORES;
            StoreLease lease = new StoreLease(directory, owners);
            owners.add(directory);
            return lease;
        }
    }

    interface NativeLibraryLoader {
        void loadPath(String absolutePath);
        void loadLibrary(String shortName);
    }

    interface SericaNativeBridge {
        boolean setSericaPath(byte[] path);
    }

    private static File normalizeFile(File file) {
        if (file == null) return null;
        try {
            return file.getCanonicalFile();
        } catch (IOException error) {
            HostWarning.PATH_NORMALIZATION.report(error);
            return file.getAbsoluteFile();
        }
    }

    static void validateSericaPath(String path, boolean allowNull) {
        if (path == null) {
            if (!allowNull) throw new IllegalArgumentException("Serica library path must not be null");
            return;
        }
        if (path.indexOf('\0') >= 0) {
            throw new IllegalArgumentException("Serica library path contains a NUL character");
        }
        if (path.isEmpty()) return;
        if (!path.startsWith("/")) {
            throw new IllegalArgumentException("Non-empty Serica library path must be an absolute path: " + path);
        }
        if (bytes(path).length > MAX_SERICA_PATH_BYTES) {
            throw new IllegalArgumentException("Serica library path exceeds " + MAX_SERICA_PATH_BYTES + " UTF-8 bytes");
        }
    }

    static void validateIntentNativeOverridesAllowed(
            boolean activityExported, boolean hasNativeDirExtra, boolean hasSericaPathExtra) {
        if (activityExported && (hasNativeDirExtra || hasSericaPathExtra)) {
            throw new SecurityException(
                    "Refusing NATIVE_LIBRARY_DIR / SERICA_LIBRARY_PATH Intent extras on an exported Activity.");
        }
    }

    private static boolean isKnownLibrarySoname(String soname) {
        if (SERICA_LIBRARY_NAME.equals(soname)) return true;
        for (String known : NATIVE_LIBRARY_LOAD_ORDER_ARRAY) {
            if (known.equals(soname)) return true;
        }
        return false;
    }

    static Map<String, String> resolveNativeLoadPlan(File dir, Map<String, File> overrides) {
        Map<String, File> map = overrides == null ? Collections.emptyMap() : overrides;
        Map<String, String> plan = new LinkedHashMap<>();
        for (String soname : NATIVE_LIBRARY_LOAD_ORDER_ARRAY) {
            File explicit = map.get(soname);
            if (explicit != null) {
                plan.put(soname, normalizeFile(explicit).getPath());
            } else if (dir != null) {
                File candidate = new File(dir, soname);
                if (candidate.isFile()) {
                    plan.put(soname, normalizeFile(candidate).getPath());
                }
            }
        }
        return plan;
    }

    /**
     * Process-wide native loader state machine. Serializes configuration comparison, application,
     * first load, partial-load retry, and Serica path synchronization under a single monitor.
     */
    static final class NativeLoaderState {
        static final class LaunchReservation {
            final long id;
            final boolean allowSerica;
            final boolean expectedSericaExplicit;
            final String expectedSericaPath;

            LaunchReservation(long id, boolean allowSerica, boolean expectedSericaExplicit, String expectedSericaPath) {
                this.id = id;
                this.allowSerica = allowSerica;
                this.expectedSericaExplicit = expectedSericaExplicit;
                this.expectedSericaPath = expectedSericaPath;
            }
        }

        private final NativeLibraryLoader loader;
        private final SericaNativeBridge sericaBridge;
        private boolean frozen;
        private boolean loaded;
        private File configuredDir;
        private Map<String, File> configuredOverrides = Collections.emptyMap();
        private Map<String, String> frozenPlan;
        private final Set<String> loadedLibraries = new HashSet<>();
        private String lastLoadFailureLibrary;
        private boolean configuredSericaExplicit;
        private String configuredSericaPath;
        private long nextReservationId;
        private final Map<Long, LaunchReservation> activeReservations = new LinkedHashMap<>();
        private volatile Thread nativeApplyThread;

        NativeLoaderState(NativeLibraryLoader loader, SericaNativeBridge sericaBridge) {
            this.loader = loader;
            this.sericaBridge = sericaBridge;
        }

        synchronized boolean isFrozen() { return frozen; }
        synchronized boolean isLoaded() { return loaded; }
        synchronized String lastLoadFailureLibrary() { return lastLoadFailureLibrary; }
        synchronized boolean isSericaExplicit() { return configuredSericaExplicit; }
        synchronized String configuredSericaPath() { return configuredSericaPath; }
        synchronized int activeReservationCount() { return activeReservations.size(); }

        private static boolean sameSericaBinding(
                boolean expA, String pathA, boolean expB, String pathB) {
            if (expA != expB) return false;
            if (!expA) return true;
            if (Objects.equals(pathA, pathB)) return true;
            if (pathA == null || pathB == null || pathA.isEmpty() || pathB.isEmpty()) return false;
            return normalizeFile(new File(pathA)).equals(normalizeFile(new File(pathB)));
        }

        private boolean hasConflictingActiveReservationLocked(boolean nextExplicit, String nextPath) {
            for (LaunchReservation reservation : activeReservations.values()) {
                if (reservation.allowSerica && !sameSericaBinding(
                        reservation.expectedSericaExplicit, reservation.expectedSericaPath,
                        nextExplicit, nextPath)) {
                    return true;
                }
            }
            return false;
        }

        private boolean matchesFrozenDir(File normDir) {
            if (configuredOverrides.isEmpty() && Objects.equals(configuredDir, normDir)) {
                return true;
            }
            if (normDir == null) {
                return frozenPlan != null && frozenPlan.isEmpty()
                        && configuredDir == null && configuredOverrides.isEmpty();
            }
            Map<String, String> candidate = resolveNativeLoadPlan(normDir, Collections.emptyMap());
            return !candidate.isEmpty() && candidate.equals(frozenPlan);
        }

        private boolean matchesFrozenOverrides(Map<String, File> normOverrides) {
            Map<String, String> candidate = resolveNativeLoadPlan(null, normOverrides);
            if (candidate.isEmpty()) {
                return frozenPlan != null && frozenPlan.isEmpty()
                        && configuredDir == null && configuredOverrides.isEmpty();
            }
            return candidate.equals(frozenPlan);
        }

        private String buildFrozenConflictMessage(String subject, String requested) {
            StringBuilder sb = new StringBuilder();
            sb.append("Cannot change ").append(subject);
            if (requested != null) {
                sb.append(" to '").append(requested).append('\'');
            }
            if (loaded) {
                sb.append(" because native libraries are already loaded in this process");
            } else {
                sb.append(" because native loading is frozen after partially mapping libraries");
                if (lastLoadFailureLibrary != null) {
                    sb.append(" (last failure: ").append(lastLoadFailureLibrary).append(')');
                }
            }
            sb.append("; start a new process to use a different native library set.");
            return sb.toString();
        }

        synchronized void setNativeLibraryDir(File dir) {
            if (dir != null) {
                if (dir.getPath().isEmpty()) {
                    throw new IllegalArgumentException("Native library directory path must not be empty");
                }
                if (dir.getPath().indexOf('\0') >= 0) {
                    throw new IllegalArgumentException("Native library directory path contains a NUL character");
                }
            }
            File normDir = normalizeFile(dir);
            if (frozen) {
                if (matchesFrozenDir(normDir)) {
                    return;
                }
                throw new IllegalStateException(buildFrozenConflictMessage(
                        "native library directory", normDir == null ? "<default>" : normDir.getPath()));
            }
            configuredDir = normDir;
            configuredOverrides = Collections.emptyMap();
        }

        synchronized void setNativeLibraryPaths(Map<String, File> libraryFiles, File sericaLibrary) {
            Map<String, File> copy = new LinkedHashMap<>();
            boolean nextSericaExplicit = false;
            String nextSericaPath = null;
            if (libraryFiles != null) {
                for (Map.Entry<String, File> entry : libraryFiles.entrySet()) {
                    String key = entry.getKey();
                    File value = entry.getValue();
                    if (key == null || key.isEmpty() || value == null || value.getPath().isEmpty()) {
                        throw new IllegalArgumentException("Library map entries must have non-empty SONAME and non-empty File");
                    }
                    if (value.getPath().indexOf('\0') >= 0) {
                        throw new IllegalArgumentException("Library path contains a NUL character: " + key);
                    }
                    if (!isKnownLibrarySoname(key)) {
                        throw new IllegalArgumentException("Unsupported library SONAME: " + key);
                    }
                    File normVal = normalizeFile(value);
                    if (SERICA_LIBRARY_NAME.equals(key)) {
                        nextSericaExplicit = true;
                        nextSericaPath = normVal.getPath();
                    } else {
                        copy.put(key, normVal);
                    }
                }
            }
            if (sericaLibrary != null) {
                if (sericaLibrary.getPath().isEmpty()) {
                    throw new IllegalArgumentException("Serica library path must not be empty");
                }
                if (sericaLibrary.getPath().indexOf('\0') >= 0) {
                    throw new IllegalArgumentException("Serica library path contains a NUL character");
                }
                nextSericaExplicit = true;
                nextSericaPath = normalizeFile(sericaLibrary).getPath();
            }
            if (nextSericaExplicit) {
                validateSericaPath(nextSericaPath, false);
            }
            Map<String, File> immutableCopy = copy.isEmpty() ? Collections.emptyMap() : Collections.unmodifiableMap(copy);
            if (frozen) {
                if (!matchesFrozenOverrides(immutableCopy)) {
                    throw new IllegalStateException(buildFrozenConflictMessage("native library paths", null));
                }
                if (nextSericaExplicit) {
                    if (!setSericaLibraryPath(nextSericaPath)) {
                        throw new IllegalStateException(
                                "Cannot switch libserica.so to '" + nextSericaPath
                                        + "' after Serica has already been loaded; start a new process.");
                    }
                } else if (configuredSericaExplicit) {
                    if (!setSericaLibraryPath(null)) {
                        throw new IllegalStateException(
                                "Cannot reset libserica.so to automatic discovery after Serica has already been loaded; start a new process.");
                    }
                }
                return;
            }
            if (hasConflictingActiveReservationLocked(nextSericaExplicit, nextSericaPath)) {
                throw new IllegalStateException(
                        "Cannot change libserica.so binding while another Selenis session is active or starting.");
            }
            configuredDir = null;
            configuredOverrides = immutableCopy;
            configuredSericaExplicit = nextSericaExplicit;
            configuredSericaPath = nextSericaPath;
        }

        synchronized boolean setSericaLibraryPath(String absolutePath) {
            validateSericaPath(absolutePath, true);
            boolean nextExplicit = (absolutePath != null);
            if (hasConflictingActiveReservationLocked(nextExplicit, absolutePath)) {
                return false;
            }
            if (loaded) {
                // Only update Java state if the already-loaded native core accepts the new setting.
                if (!applySericaToNativeLocked(nextExplicit, absolutePath)) {
                    return false;
                }
            }
            configuredSericaExplicit = nextExplicit;
            configuredSericaPath = absolutePath;
            return true;
        }

        private boolean applySericaToNativeLocked(boolean explicit, String path) {
            byte[] payload;
            if (!explicit) {
                payload = null;
            } else if (path == null || path.isEmpty()) {
                payload = new byte[0];
            } else {
                payload = bytes(path);
            }
            return invokeSericaBridgeLocked(payload);
        }

        private boolean invokeSericaBridgeLocked(byte[] payload) {
            Thread previous = nativeApplyThread;
            nativeApplyThread = Thread.currentThread();
            try {
                return sericaBridge.setSericaPath(payload);
            } catch (UnsatisfiedLinkError error) {
                HostWarning.SERICA_BRIDGE.report(error);
                return false;
            } finally {
                nativeApplyThread = previous;
            }
        }

        /**
         * JNI entry guard invoked by nativeSetSericaPath(byte[]) so direct public JNI calls
         * obey the same active-session reservation checks and keep Java/native state in sync.
         * Returns 2 if the current thread is already inside NativeLoaderState (proceed to C++),
         * 1 if accepted and synchronized, or 0 if rejected.
         */
        int routeDirectNativeSericaPath(byte[] payload) {
            if (Thread.currentThread() == nativeApplyThread) {
                return 2;
            }
            byte[] snapshot;
            String decoded;
            if (payload == null) {
                snapshot = null;
                decoded = null;
            } else {
                if (payload.length > MAX_SERICA_PATH_BYTES) {
                    return 0;
                }
                snapshot = Arrays.copyOf(payload, payload.length);
                for (byte b : snapshot) {
                    if (b == 0) return 0;
                }
                if (snapshot.length == 0) {
                    decoded = "";
                } else {
                    if (snapshot[0] != (byte) '/') return 0;
                    try {
                        decoded = StandardCharsets.UTF_8.newDecoder()
                                .onMalformedInput(CodingErrorAction.REPORT)
                                .onUnmappableCharacter(CodingErrorAction.REPORT)
                                .decode(ByteBuffer.wrap(snapshot))
                                .toString();
                    } catch (CharacterCodingException invalidUtf8) {
                        return 0;
                    }
                }
            }
            return setSericaLibraryPathFromDirectJni(snapshot, decoded) ? 1 : 0;
        }

        private synchronized boolean setSericaLibraryPathFromDirectJni(byte[] snapshotPayload, String decodedPath) {
            boolean nextExplicit = (decodedPath != null);
            if (hasConflictingActiveReservationLocked(nextExplicit, decodedPath)) {
                return false;
            }
            if (!invokeSericaBridgeLocked(snapshotPayload)) {
                return false;
            }
            configuredSericaExplicit = nextExplicit;
            configuredSericaPath = decodedPath;
            return true;
        }

        synchronized void ensureLoaded() {
            if (loaded) return;
            Map<String, String> plan = frozen
                    ? frozenPlan
                    : resolveNativeLoadPlan(configuredDir, configuredOverrides);
            for (Map.Entry<String, String> entry : plan.entrySet()) {
                String soname = entry.getKey();
                String libPath = entry.getValue();
                if (loadedLibraries.contains(soname)) continue;
                try {
                    loader.loadPath(libPath);
                } catch (LinkageError error) {
                    lastLoadFailureLibrary = soname;
                    UnsatisfiedLinkError wrapped = new UnsatisfiedLinkError(
                            "Failed to load " + soname + " from " + libPath
                                    + (error.getMessage() != null ? (": " + error.getMessage()) : ""));
                    wrapped.initCause(error);
                    throw wrapped;
                } catch (RuntimeException error) {
                    lastLoadFailureLibrary = soname;
                    throw error;
                }
                if (!frozen) {
                    frozen = true;
                    frozenPlan = Collections.unmodifiableMap(new LinkedHashMap<>(plan));
                }
                loadedLibraries.add(soname);
            }
            if (!plan.containsKey("libselenis_android.so") && !loadedLibraries.contains("libselenis_android.so")) {
                try {
                    loader.loadLibrary("selenis_android");
                } catch (LinkageError error) {
                    lastLoadFailureLibrary = "libselenis_android.so";
                    UnsatisfiedLinkError wrapped = new UnsatisfiedLinkError(
                            "Failed to load libselenis_android.so from default linker namespace"
                                    + (error.getMessage() != null ? (": " + error.getMessage()) : ""));
                    wrapped.initCause(error);
                    throw wrapped;
                } catch (RuntimeException error) {
                    lastLoadFailureLibrary = "libselenis_android.so";
                    throw error;
                }
                if (!frozen) {
                    frozen = true;
                    frozenPlan = Collections.unmodifiableMap(new LinkedHashMap<>(plan));
                }
                loadedLibraries.add("libselenis_android.so");
            }
            loaded = true;
            lastLoadFailureLibrary = null;
            // Only forward explicit host Serica overrides; directory mode stays in native automatic
            // discovery so sibling -> default linker namespace fallback works uniformly.
            if (configuredSericaExplicit) {
                String requestedPath = configuredSericaPath;
                if (!applySericaToNativeLocked(true, requestedPath)) {
                    configuredSericaExplicit = false;
                    configuredSericaPath = null;
                    if (requestedPath != null && !requestedPath.isEmpty()) {
                        throw new IllegalStateException(
                                "Loaded native runtime rejected explicit libserica.so path '" + requestedPath + "'.");
                    }
                }
            }
        }

        /**
         * Atomically validates Intent native/Serica overrides against process-level state and
         * active/starting sessions, loads native libraries if needed, and reserves this launch's
         * Serica binding until the session is created and torn down.
         *
         * Passing an empty string in SERICA_LIBRARY_PATH disables Serica strictly for this session
         * without mutating process-wide Serica configuration; use setSericaLibraryPath("") for a
         * process-wide disable.
         */
        synchronized LaunchReservation prepareForLaunch(
                boolean hasNativeDirExtra,
                String intentNativeDir,
                boolean hasSericaPathExtra,
                String intentSericaPath,
                boolean requestedAllowSerica) {
            if (hasNativeDirExtra) {
                if (intentNativeDir == null || intentNativeDir.isEmpty()) {
                    throw new IllegalArgumentException("NATIVE_LIBRARY_DIR extra must not be empty");
                }
                if (intentNativeDir.indexOf('\0') >= 0) {
                    throw new IllegalArgumentException("NATIVE_LIBRARY_DIR extra contains a NUL character");
                }
            }
            String normalizedSericaExtra = null;
            if (hasSericaPathExtra) {
                normalizedSericaExtra = intentSericaPath == null ? "" : intentSericaPath;
                validateSericaPath(normalizedSericaExtra, false);
            }

            boolean perSessionDisable = hasSericaPathExtra && normalizedSericaExtra.isEmpty();
            boolean effectiveAllowSerica = requestedAllowSerica && !perSessionDisable;
            if (!hasSericaPathExtra && configuredSericaExplicit && "".equals(configuredSericaPath)) {
                effectiveAllowSerica = false;
            }
            boolean applyExplicitSerica = effectiveAllowSerica && hasSericaPathExtra && !normalizedSericaExtra.isEmpty();

            File prevDir = configuredDir;
            boolean prevSericaExplicit = configuredSericaExplicit;
            String prevSericaPath = configuredSericaPath;
            boolean wasFrozen = frozen;

            if (hasNativeDirExtra) {
                File normDir = normalizeFile(new File(intentNativeDir));
                if (frozen) {
                    if (!matchesFrozenDir(normDir)) {
                        throw new IllegalStateException(buildFrozenConflictMessage("NATIVE_LIBRARY_DIR", normDir.getPath()));
                    }
                } else {
                    if (!configuredOverrides.isEmpty()) {
                        Map<String, String> dirPlan = resolveNativeLoadPlan(normDir, Collections.emptyMap());
                        Map<String, String> ovPlan = resolveNativeLoadPlan(null, configuredOverrides);
                        if (dirPlan.isEmpty() || !dirPlan.equals(ovPlan)) {
                            throw new IllegalStateException(
                                    "Intent NATIVE_LIBRARY_DIR ('" + normDir.getPath()
                                            + "') conflicts with pre-configured per-library overrides.");
                        }
                    } else if (configuredDir != null && !configuredDir.equals(normDir)) {
                        throw new IllegalStateException(
                                "Intent NATIVE_LIBRARY_DIR ('" + normDir.getPath()
                                        + "') conflicts with pre-configured native library directory ('"
                                        + configuredDir.getPath() + "').");
                    } else {
                        configuredDir = normDir;
                    }
                }
            }

            if (applyExplicitSerica && hasConflictingActiveReservationLocked(true, normalizedSericaExtra)) {
                if (!wasFrozen && !frozen) {
                    configuredDir = prevDir;
                }
                throw new IllegalStateException(
                        "Cannot switch libserica.so to '" + normalizedSericaExtra
                                + "' while another Selenis session is active or starting with a different Serica binding.");
            }

            if (!loaded) {
                if (applyExplicitSerica) {
                    configuredSericaExplicit = true;
                    configuredSericaPath = normalizedSericaExtra;
                }
                try {
                    ensureLoaded();
                } catch (LinkageError | RuntimeException error) {
                    if (!wasFrozen && !frozen) {
                        configuredDir = prevDir;
                        configuredSericaExplicit = prevSericaExplicit;
                        configuredSericaPath = prevSericaPath;
                    }
                    throw error;
                }
            } else if (applyExplicitSerica) {
                if (!setSericaLibraryPath(normalizedSericaExtra)) {
                    throw new IllegalStateException(
                            "Cannot switch libserica.so to '" + normalizedSericaExtra
                                    + "' after Serica has already been loaded in this process; start a new process.");
                }
            }

            long resId = ++nextReservationId;
            LaunchReservation reservation = new LaunchReservation(
                    resId,
                    effectiveAllowSerica,
                    effectiveAllowSerica && configuredSericaExplicit,
                    effectiveAllowSerica ? configuredSericaPath : null);
            activeReservations.put(resId, reservation);
            return reservation;
        }

        synchronized void verifySessionSericaBeforeCreate(LaunchReservation reservation) {
            if (reservation == null) {
                throw new IllegalStateException(
                        "Selenis launch reservation is missing before native session creation.");
            }
            if (!activeReservations.containsKey(reservation.id)) {
                throw new IllegalStateException(
                        "Selenis launch reservation was released before native session creation.");
            }
            if (!reservation.allowSerica) return;
            if (!sameSericaBinding(
                    reservation.expectedSericaExplicit, reservation.expectedSericaPath,
                    configuredSericaExplicit, configuredSericaPath)) {
                throw new IllegalStateException(
                        "Active libserica.so binding changed before native session creation.");
            }
            if (loaded && !applySericaToNativeLocked(
                    reservation.expectedSericaExplicit, reservation.expectedSericaPath)) {
                throw new IllegalStateException(
                        "Native runtime rejected reserved libserica.so binding before session creation.");
            }
        }

        synchronized void releaseLaunchReservation(LaunchReservation reservation) {
            if (reservation != null) {
                activeReservations.remove(reservation.id);
            }
        }
    }

    /**
     * Configure a host-managed directory holding libselenis_android.so and optional companion
     * .so libraries (loaded in strict dependency order). Passing null restores default
     * System.loadLibrary("selenis_android") resolution. Once native loading is frozen in this
     * process, repeating an identical configuration succeeds and a conflicting one throws.
     */
    public static void setNativeLibraryDir(File dir) {
        NATIVE_STATE.setNativeLibraryDir(dir);
    }

    /**
     * Configure explicit per-library file paths (keyed by SONAME such as "libselenis_android.so",
     * "libavcodec.so", "libc++_shared.so") and an optional explicit libserica.so file.
     * Libraries omitted from the map are resolved from the host's default linker namespace.
     */
    public static void setNativeLibraryPaths(Map<String, File> libraryFiles, File sericaLibrary) {
        NATIVE_STATE.setNativeLibraryPaths(libraryFiles, sericaLibrary);
    }

    /**
     * Configure an explicit absolute path for runtime-loaded libserica.so. Pass an empty string
     * to explicitly disable Serica loading, or null to restore automatic discovery (same directory
     * as libselenis_android.so, then default linker namespace). Returns false without modifying
     * state if libserica.so is already loaded with a different binding.
     */
    public static boolean setSericaLibraryPath(String absolutePath) {
        return NATIVE_STATE.setSericaLibraryPath(absolutePath);
    }

    @SuppressWarnings("unused") // Called by JNI nativeSetSericaPath to unify binding constraints.
    private static int routeDirectNativeSericaPath(byte[] path) {
        return NATIVE_STATE.routeDirectNativeSericaPath(path);
    }

    /** Do not publish a partially enumerated SAF folder or prune the last good mirror. */
    public static void requireCompleteDocuments(android.database.Cursor cursor) throws IOException {
        if (cursor == null) throw new IOException("无法读取目录，请稍后重试");
        android.os.Bundle extras = cursor.getExtras();
        if (extras == null) return;
        if (extras.getBoolean(android.provider.DocumentsContract.EXTRA_LOADING, false))
            throw new IOException("文件提供方仍在加载目录，请稍后刷新");
        if (extras.getCharSequence(android.provider.DocumentsContract.EXTRA_ERROR) != null)
            throw new IOException("文件提供方未能完整列出目录，请稍后重试");
    }

    public static void ensureNativeLoaded() {
        NATIVE_STATE.ensureLoaded();
    }

    /**
     * Read-only host pass-through for launcher inspection. Opens lightweight SAF handles
     * (root .pfs* fds, debug/lua/index.lua, bounded system/ startup/script/table files, and
     * 0-byte .psb placeholders under image/fg/ inside isolated game-inspect/<id>), invokes kernel
     * nativeInspect (passing game == null for explicit pack-only mode when no loose files
     * are mirrored), closes all descriptors immediately, and returns the kernel verdict verbatim.
     */
    public static GameInspection inspectDocumentTree(Context context, Uri tree, BooleanSupplier cancelled) {
        return inspectDocumentTree(context, tree, cancelled, false);
    }

    /** Only request volume preparation after explaining the local storage cost. */
    public static GameInspection inspectDocumentTree(Context context, Uri tree, BooleanSupplier cancelled,
                                                      boolean prepareVolumes) {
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
        } catch (LinkageError | RuntimeException error) {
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
            try (GameDocuments mount = GameDocuments.forInspect(context, tree, guard, prepareVolumes)) {
                if (guard.getAsBoolean()) {
                    return GameInspection.hostIoError("校验已取消");
                }
                GameInspection incomplete = mount.pendingInspection();
                if (incomplete != null) return incomplete;
                byte[] gameArg = inspectGameArgument(mount);
                byte[][] namesArg = mount.names.toArray(new byte[0][]);
                int[] fdsArg = mount.descriptors();
                byte[] response = nativeInspect(gameArg, namesArg, fdsArg);
                return mount.checkMountBudget(GameInspection.parseKernelJson(response));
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

    static long documentCache(Context context, Uri tree, boolean remove) throws IOException {
        if (context == null || tree == null) throw new IOException("未指定游戏目录");
        String key = GameDocuments.id(tree.toString());
        File store = new File(new File(context.getFilesDir(), "selenis"), key);
        synchronized (INSPECT_LOCKS.computeIfAbsent(key, k -> new Object())) {
            StoreLease lease = reserveStore(store, false, () -> false, 0);
            try { return GameDocuments.resourceCache(context, key, remove); }
            finally { lease.close(); }
        }
    }

    private boolean isActivityExported() {
        try {
            ActivityInfo info = getPackageManager().getActivityInfo(getComponentName(), 0);
            return info != null && info.exported;
        } catch (PackageManager.NameNotFoundException | RuntimeException error) {
            HostWarning.ACTIVITY_INFO.report(error);
            return true;
        }
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        try {
            Intent intent = getIntent();
            boolean hasNativeDirExtra = intent != null && intent.hasExtra(NATIVE_LIBRARY_DIR);
            String intentNativeDir = hasNativeDirExtra ? intent.getStringExtra(NATIVE_LIBRARY_DIR) : null;
            boolean hasSericaPathExtra = intent != null && intent.hasExtra(SERICA_LIBRARY_PATH);
            String intentSericaPath = hasSericaPathExtra ? intent.getStringExtra(SERICA_LIBRARY_PATH) : null;
            validateIntentNativeOverridesAllowed(isActivityExported(), hasNativeDirExtra, hasSericaPathExtra);
            boolean requestedAllowSerica = intent == null || intent.getBooleanExtra(EXTERNAL_SERICA, true);
            NativeLoaderState.LaunchReservation reservation = NATIVE_STATE.prepareForLaunch(
                    hasNativeDirExtra, intentNativeDir,
                    hasSericaPathExtra, intentSericaPath,
                    requestedAllowSerica);
            launchReservation.set(reservation);
            String path = intent != null ? intent.getStringExtra(GAME_PATH) : null;
            String uri = intent != null ? intent.getStringExtra(DOCUMENT_TREE) : null;
            if (uri == null && (path == null || path.isEmpty())) throw new IOException("未选择游戏目录");
            File game = uri == null ? new File(path).getCanonicalFile() : null;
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
            colors = new PlayerDiagnostics.Palette(getIntent().getIntArrayExtra(DEBUG_PALETTE));
            framePacer = new FramePacer(sanitizeFrameRate(getIntent().getIntExtra(FRAME_RATE, FRAME_RATE_AUTO)));
            setRequestedOrientation(orientation);
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            if (Build.VERSION.SDK_INT >= 28) {
                WindowManager.LayoutParams lp = getWindow().getAttributes();
                lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
                if (Build.VERSION.SDK_INT < 30 && framePacer.target != FRAME_RATE_AUTO) {
                    lp.preferredRefreshRate = displayHint();
                }
                getWindow().setAttributes(lp);
            }
            setVolumeControlStream(android.media.AudioManager.STREAM_MUSIC);
            if (Build.VERSION.SDK_INT >= 33) {
                backInvokedCallback = Api33BackHelper.register(this, this::handleBackAction);
            }
            SurfaceView view = new SurfaceView(this);
            view.setOnTouchListener((target, event) -> dispatchTouch(event));
            boolean showDiagnostics = getIntent().getBooleanExtra(DEBUG_HUD, false);
            FrameLayout contents = showDiagnostics ? createMonitorRoot() : new FrameLayout(this);
            contents.setBackgroundColor(0xFF0A1030);
            contents.addView(view);
            if (uri != null) {
                loading = buildLoadingVeil(getIntent().getStringExtra(GAME_TITLE));
                contents.addView(loading, new FrameLayout.LayoutParams(-1, -1));
            }
            if (showDiagnostics)
                diagnostics = new PlayerDiagnostics(this, contents, framePacer.target,
                        getIntent().getIntArrayExtra(DEBUG_PALETTE));
            setContentView(contents);
            applyImmersiveMode();
            thread = new HandlerThread("Selenis");
            thread.start();
            render = new Handler(thread.getLooper());
            view.getHolder().addCallback(this);
            enqueue(() -> {
                try {
                    awaitingFirstSwap = uri != null;
                    choreographer = Choreographer.getInstance();
                    sessionLease = reserveStore(store, true, () -> closing, SESSION_WAIT_TIMEOUT_MS);
                    if (uri == null) {
                        createPlayerSession(reservation, bytes(game.getPath()), bytes(sessionLease.directory().getPath()), null, null);
                    } else {
                        synchronized (INSPECT_LOCKS.computeIfAbsent(GameDocuments.id(uri), k -> new Object())) {
                            try (GameDocuments mount = new GameDocuments(this, Uri.parse(uri), () -> closing)) {
                                createPlayerSession(reservation, bytes(mount.directory.getPath()), bytes(sessionLease.directory().getPath()),
                                        mount.names.toArray(new byte[0][]), mount.descriptors());
                                if (!closing && player != 0) mount.retireSupersededVolumes();
                            }
                        }
                    }
                    // SAF cleanup and descriptor close may block. Finish them
                    // before acquiring the Surface or starting the first frame.
                    if (player != 0 && !closing) {
                        sessionPublished = true;
                        attachSurface(surfaceRequest);
                    }
                } finally {
                    if (player == 0) {
                        releaseSessionSlot();
                        releaseLaunchReservation();
                    }
                }
            });
        } catch (RuntimeException | IOException | LinkageError error) {
            failed = true;
            HandlerThread failedWorker = thread;
            thread = null;
            render = null;
            if (failedWorker != null) failedWorker.quitSafely();
            releaseLaunchReservation();
            showFailure(error);
        }
    }

    private void releaseSessionSlot() {
        if (sessionLease != null) sessionLease.close();
        sessionLease = null;
    }

    private void releaseLaunchReservation() {
        NativeLoaderState.LaunchReservation reservation = launchReservation.getAndSet(null);
        NATIVE_STATE.releaseLaunchReservation(reservation);
    }

    private void createPlayerSession(NativeLoaderState.LaunchReservation reservation,
                                     byte[] gameArg, byte[] storeArg,
                                     byte[][] namesArg, int[] fdsArg) {
        if (closing) return;
        NATIVE_STATE.verifySessionSericaBeforeCreate(reservation);
        long handle = nativeCreate(gameArg, storeArg, reservation.allowSerica, namesArg, fdsArg);
        if (closing && handle != 0) {
            nativeDestroy(handle);
        } else {
            player = handle;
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
            releaseWindowInput();
        }
    }

    private void forgetWindowInput() {
        touchTracker.cancelAll();
        hardwareKeys.clear();
    }

    // Window focus can change without onPause, especially for our own dialog.
    // Only release keys forwarded by dispatchKeyEvent. Back is a separate pulse.
    private void releaseWindowInput() {
        enqueue(() -> {
            boolean cancel = touchTracker.cancelAll();
            if (player == 0 || !running) {
                hardwareKeys.clear();
            } else {
                if (cancel) nativeTouch(player, 3, 0, 0, 0);
                hardwareKeys.releaseAll(code -> nativeKey(player, code, false));
            }
        });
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
        container.setBackground(new LaunchVeilDrawable(colors));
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
            mark.setImageTintList(ColorStateList.valueOf(colors.accent));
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
            title.setTextColor(colors.primary);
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
                new int[]{colors.tint(0), colors.tint(126), colors.tint(0)});
        hairline.setBackground(rule);
        LinearLayout.LayoutParams hlLp = new LinearLayout.LayoutParams(dp(44), Math.max(1, dp(1)));
        hlLp.bottomMargin = dp(14);
        veil.addView(hairline, hlLp);

        LinearLayout statusRow = new LinearLayout(this);
        statusRow.setOrientation(LinearLayout.HORIZONTAL);
        statusRow.setGravity(Gravity.CENTER_VERTICAL);

        ProgressBar spinner = new ProgressBar(this, null, android.R.attr.progressBarStyleSmall);
        spinner.setIndeterminateTintList(ColorStateList.valueOf(colors.accent));
        LinearLayout.LayoutParams spLp = new LinearLayout.LayoutParams(dp(16), dp(16));
        spLp.setMarginEnd(dp(10));
        statusRow.addView(spinner, spLp);

        TextView msg = new TextView(this);
        msg.setText("正在准备游戏资源…");
        msg.setTextColor(colors.secondary);
        msg.setTextSize(13.5f);
        msg.setLetterSpacing(0.03f);
        statusRow.addView(msg);

        veil.addView(statusRow, new LinearLayout.LayoutParams(-2, -2));
        container.addView(veil, new FrameLayout.LayoutParams(-1, -1));
        return container;
    }

    private void stopLoadingPulse() {
        if (loadingPulse != null) {
            loadingPulse.cancel();
            loadingPulse = null;
        }
    }

    private void hideLoadingVeil() {
        View ready = loading;
        if (ready == null || closing || failed || isFinishing() || isDestroyed()) return;
        stopLoadingPulse();
        Runnable hide = () -> {
            ready.setVisibility(View.GONE);
            loading = null;
        };
        if (reducedEffects || !hasWindowFocus()) hide.run();
        else ready.animate().alpha(0f).setDuration(70L).withEndAction(hide).start();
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
            // The store stays reserved until the owner actually finishes teardown.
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
        if (closing || failed || isFinishing() || isDestroyed()) return;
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
        releaseWindowInput();
        Dialog dialog = buildPlayerDialog(
                "退出当前游戏？",
                "将返回 Selenis 启动台，未保存的进度可能会丢失。",
                null, 0,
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
        stopLoadingPulse();
        if (loading != null) {
            loading.animate().cancel();
            loading = null;
        }
        if (overlay != null) {
            dismissOverlay();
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
                    activeSurface = null;
                    forgetWindowInput();
                    long dead = player;
                    player = 0;
                    if (dead != 0) nativeDestroy(dead);
                } finally {
                    sessionPublished = false;
                    releaseSessionSlot();
                    releaseLaunchReservation();
                    if (quitWorker && worker != null) worker.quitSafely();
                    released.countDown();
                }
            });
            if (!posted) {
                releaseSessionSlot();
                releaseLaunchReservation();
                if (quitWorker && worker != null) worker.quitSafely();
            } else if (sessionPublished) {
                // Do not wait on a provider still preparing a game with no
                // published player. Its queued finally still owns both leases.
                try {
                    if (!released.await(1500L, TimeUnit.MILLISECONDS))
                        HostWarning.RELEASE_DELAYED.report(null);
                } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                }
            }
        } else {
            releaseSessionSlot();
            releaseLaunchReservation();
        }
    }

    @Override public void surfaceCreated(SurfaceHolder holder) {
        SurfaceRequest request = new SurfaceRequest(holder.getSurface());
        surfaceRequest = request;
        enqueue(() -> attachSurface(request));
    }

    private void attachSurface(SurfaceRequest request) {
        // Render thread only. Do not even query a Surface after its generation
        // was cancelled, including when the same Java object is reused.
        if (closing || player == 0 || request == null || request != surfaceRequest || !request.claim()) return;
        if (!request.surface.isValid()) {
            request.retry();
            return;
        }
        try {
            nativeSurface(player, request.surface);
        } catch (IllegalStateException e) {
            if (request == surfaceRequest && request.surface.isValid()) throw e;
            request.retry();
            HostWarning.SURFACE_REPLACED.report(e);
            return;
        }
        // A concurrent destroy has already queued a synchronous detach.
        if (request != surfaceRequest || closing) return;
        activeSurface = request.surface;
        schedule();
    }

    @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        SurfaceRequest request = surfaceRequest;
        if (request != null && width > 0 && height > 0) enqueue(() -> {
            if (request == surfaceRequest && activeSurface == null) attachSurface(request);
        });
    }

    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        SurfaceRequest request = surfaceRequest;
        surfaceRequest = null;
        // A pending or failed attachment owns no native window. A claimed
        // one must finish its detach, even if creation is still in flight.
        if (request == null || !request.retireNeedsDetach() || render == null) return;
        // SurfaceHolder requires rendering to stop before this callback returns.
        // The renderer never waits on UI, including when presenting a dialog.
        java.util.concurrent.CountDownLatch detached = new java.util.concurrent.CountDownLatch(1);
        Handler owner = render;
        // Run before queued input and subsequent VSYNC work. Never return
        // while native rendering still owns this generation of the Surface.
        if (!owner.postAtFrontOfQueue(() -> {
            try {
                activeSurface = null;
                SurfaceRequest.stopAndDetach(this::schedule, () -> {
                    if (player != 0) nativeSurface(player, null);
                });
            } catch (RuntimeException | LinkageError error) {
                failOnOwner(error, running);
            } finally {
                detached.countDown();
            }
        })) return;
        boolean interrupted = false;
        for (;;) {
            try {
                if (detached.await(500, TimeUnit.MILLISECONDS)) break;
                HostWarning.SURFACE_DETACH_DELAYED.report(null);
            } catch (InterruptedException error) {
                interrupted = true;
            }
        }
        if (interrupted) Thread.currentThread().interrupt();
    }

    @SuppressWarnings("deprecation")
    private float displayHint() {
        int cap = framePacer.target;
        if (cap == FRAME_RATE_AUTO) return 0;
        try {
            Display display = Build.VERSION.SDK_INT >= 30 ? getDisplay() : getWindowManager().getDefaultDisplay();
            if (display == null) return cap;
            Display.Mode active = display.getMode();
            Display.Mode[] modes = display.getSupportedModes();
            float[] rates = new float[modes.length];
            for (int i = 0; i < modes.length; ++i) {
                Display.Mode mode = modes[i];
                if (mode.getPhysicalWidth() == active.getPhysicalWidth()
                        && mode.getPhysicalHeight() == active.getPhysicalHeight()) rates[i] = mode.getRefreshRate();
            }
            return FramePacer.chooseHint(cap, rates);
        } catch (RuntimeException unavailable) {
            HostWarning.FRAME_RATE_REQUEST.report(unavailable);
            return cap;
        }
    }

    private void schedule() {
        boolean enabled = visible && activeSurface != null && player != 0 && !closing && !failed;
        if (running == enabled) return;
        if (Build.VERSION.SDK_INT >= 30 && activeSurface != null && framePacer.target != FRAME_RATE_AUTO) {
            try {
                // This is a hint to Android. A rejected request never disables local pacing.
                activeSurface.setFrameRate(enabled ? displayHint() : 0f, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
            } catch (RuntimeException error) {
                HostWarning.FRAME_RATE_REQUEST.report(error);
            }
        }
        if (enabled) {
            framePacer.reset();
            if (diagnostics != null) diagnostics.stats.reset();
            try {
                nativeForeground(player, true);
                choreographer.postFrameCallback(draw);
                running = true;
            } catch (RuntimeException | LinkageError error) {
                // Foreground setup can partially succeed before reporting an error.
                failOnOwner(error, true);
            }
        } else {
            running = false;
            choreographer.removeFrameCallback(draw);
            forgetWindowInput();
            if (player != 0) nativeForeground(player, false);
        }
    }

    private void drawFrame(long frameTimeNanos) {
        if (!running || closing || surfaceRequest == null) return;
        try {
            choreographer.postFrameCallback(draw);
            if (!framePacer.shouldUpdate(frameTimeNanos)) return;
            boolean swapped;
            if (diagnostics == null) {
                swapped = nativeFrame(player);
            } else {
                long begin = System.nanoTime();
                swapped = nativeFrame(player);
                long end = System.nanoTime();
                FrameStats.Sample sample = diagnostics.stats.record(begin, end, swapped);
                if (!closing && sample != null) {
                    byte[] details = diagnostics.needsNativeDetails() ? nativeDebugInfo(player) : null;
                    diagnostics.publish(sample, details);
                }
            }
            if (closing) {
                choreographer.removeFrameCallback(draw);
                running = false;
                return;
            }
            if (swapped && awaitingFirstSwap) {
                awaitingFirstSwap = false;
                runOnUiThread(this::hideLoadingVeil);
            }
        } catch (RuntimeException | LinkageError error) {
            failOnOwner(error, running);
        }
    }

    // Terminal for ordinary work, but Surface destruction and teardown still own their releases.
    private void failOnOwner(Throwable error, boolean pause) {
        if (failed) return;
        failed = true;
        running = false;
        if (choreographer != null) choreographer.removeFrameCallback(draw);
        forgetWindowInput();
        if (pause && player != 0) {
            try { nativeForeground(player, false); }
            catch (RuntimeException | LinkageError secondary) {
                HostWarning.PAUSE_AFTER_FRAME_FAILURE.report(secondary);
            }
        }
        showFailure(error);
    }

    @SuppressWarnings("unused") // Called by JNI on explicit in-game [exit] after saves complete.
    private void onNativeExitRequested() {
        closing = true;
        runOnUiThread(() -> {
            if (!isFinishing() && !isDestroyed()) finish();
        });
    }

    private FrameLayout createMonitorRoot() {
        FrameLayout root = new FrameLayout(this) {
            @Override public boolean onInterceptTouchEvent(MotionEvent event) {
                if (event.getActionMasked() == MotionEvent.ACTION_POINTER_DOWN && diagnostics != null) {
                    int index = event.getActionIndex();
                    // A second finger on the monitor cancels the existing gesture.
                    // Android dispatches CANCEL to its previous owner.
                    if (diagnostics.contains(event.getX(index), event.getY(index))) return true;
                }
                return super.onInterceptTouchEvent(event);
            }
        };
        // A drag starting in the monitor must not start a new game gesture
        // when a second finger lands outside it. Pure game gestures stay intact.
        root.setMotionEventSplittingEnabled(false);
        return root;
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
            if (!primary && touchTracker.size() == 0) return;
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
        if (!down || event.getRepeatCount() == 0) {
            int device = event.getDeviceId();
            int physical = event.getKeyCode();
            enqueue(() -> {
                if (player != 0 && running && hardwareKeys.record(code, device, physical, down)) {
                    nativeKey(player, code, down);
                }
            });
        }
        return true;
    }

    private void dismissOverlay() {
        try { overlay.dismiss(); }
        catch (RuntimeException error) { HostWarning.DIALOG_DISMISS.report(error); }
    }

    @SuppressWarnings("unused") // Called on the render thread by JNI.
    private void presentDialog(long token, byte[] title, byte[] text, boolean cancel,
                               boolean hasInput, int limit) {
        // Opening a script dialog already cancelled the runtime input state.
        forgetWindowInput();
        runOnUiThread(() -> {
            if (closing || failed || isFinishing() || isDestroyed()) return;
            if (overlay != null) {
                dismissOverlay();
            }
            AtomicBoolean settled = new AtomicBoolean(false);
            String titleStr = decode(title);
            String textStr = decode(text);
            boolean retrySameToken = hasInput && token == lastDialogToken;
            lastDialogToken = token;
            EditText input = hasInput ? buildStyledInput(textStr, limit) : null;
            // Artemis [dialog textfield=...] uses message as the initial editor text, not static subtitle prose.
            String bodyText = hasInput ? null : textStr;
            String errorText = retrySameToken
                    ? (dialogTextFits(textStr) ? "包含当前游戏编码不支持的字符，请修改后重试。" : INPUT_TOO_LONG)
                    : null;
            Dialog dialog = buildPlayerDialog(
                    titleStr,
                    bodyText,
                    input, limit,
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
        byte[] response = accepted && input != null
                ? bytes(sanitizeDialogInput(input.getText().toString(), limit)) : new byte[0];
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
            stopLoadingPulse();
            if (overlay != null) {
                dismissOverlay();
            }
            String msg = error.getMessage();
            if (msg == null || msg.isEmpty()) msg = error.getClass().getSimpleName();
            Dialog dialog = buildPlayerDialog(
                    "Selenis",
                    msg,
                    null, 0,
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

    /** Same unit as the script limit, including surrogate pairs and IME replacements. */
    private static final class WatchLength implements TextWatcher {
        private final TextView counter;
        private final int limit;
        private int last = -1;
        WatchLength(TextView counter, int limit) {
            this.counter = counter;
            this.limit = limit;
        }
        @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
        @Override public void onTextChanged(CharSequence s, int start, int before, int count) {}
        @Override public void afterTextChanged(Editable s) {
            int count = Character.codePointCount(s,0,s.length());
            if (count != last) {
                counter.setText(count + " / " + limit);
                last = count;
            }
        }
    }

    private EditText buildStyledInput(String initialText, int limit) {
        EditText input = new EditText(this);
        input.setId(View.generateViewId());
        input.setTextColor(colors.primary);
        input.setHintTextColor(colors.secondary);
        input.setHighlightColor(colors.tint(colors.dark ? 95 : 52));
        input.setTextSize(16);
        input.setMinHeight(dp(50));
        input.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        if (Build.VERSION.SDK_INT >= 29) {
            GradientDrawable caret = new GradientDrawable();
            caret.setColor(colors.accent);
            caret.setSize(dp(2), -1);
            caret.setCornerRadius(dp(1));
            input.setTextCursorDrawable(caret);
        }
        input.setSingleLine(true);
        input.setImeOptions(EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_EXTRACT_UI);
        // Single-line mode may install a platform length filter. Apply the
        // script limit afterwards so a valid long draft is not truncated.
        input.setFilters(new InputFilter[]{new DialogInputFilter(limit)});
        StateListDrawable field = new StateListDrawable();
        float line = Math.max(1f, getResources().getDisplayMetrics().density);
        int fill = colors.dark ? 0x6a020813 : 0xdaffffff;
        field.addState(new int[]{android.R.attr.state_focused}, new SpecularCardDrawable(
                fill, fill, colors.accent, colors.tint(144), dp(14), line*1.45f));
        field.addState(new int[0], new SpecularCardDrawable(
                fill, fill, colors.edge, colors.divider, dp(14), line));
        input.setBackground(field);
        input.setPadding(dp(15), dp(11), dp(15), dp(11));
        String cleanInitial = sanitizeDialogInput(initialText, limit);
        if (!cleanInitial.isEmpty()) {
            input.setText(cleanInitial);
            input.setSelection(input.length());
        }
        return input;
    }

    @SuppressWarnings("deprecation")
    private static void configureDialogSoftInput(Window window) {
        window.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE
                | WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE);
    }

    private Dialog buildPlayerDialog(String titleText, String bodyText, EditText input, int inputLimit, String errorText,
                                   boolean cancelable, String okLabel, Runnable onOk,
                                   String cancelLabel, Runnable onCancel) {
        Dialog dialog = new Dialog(this);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        dialog.setCancelable(cancelable);
        dialog.setCanceledOnTouchOutside(cancelable);

        Window window = dialog.getWindow();
        boolean frosted = false;
        if (window != null) {
            window.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            window.addFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
            window.setDimAmount(colors.dark ? .43f : .27f);
            if (input != null) {
                configureDialogSoftInput(window);
            }
            if (!reducedEffects && Build.VERSION.SDK_INT >= 31) {
                try {
                    WindowManager wm = window.getWindowManager();
                    if (wm != null && wm.isCrossWindowBlurEnabled()) {
                        window.addFlags(WindowManager.LayoutParams.FLAG_BLUR_BEHIND);
                        WindowManager.LayoutParams lp = window.getAttributes();
                        lp.setBlurBehindRadius(dp(24));
                        window.setAttributes(lp);
                        frosted = true;
                    }
                } catch (RuntimeException error) {
                    HostWarning.WINDOW_BLUR.report(error);
                }
            }
        }

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        int opacity = frosted ? (colors.dark ? 206 : 213) : 246;
        int top = PlayerDiagnostics.Palette.blend(colors.surface, 0xffffffff, colors.dark ? .055f : .35f);
        card.setBackground(new SpecularCardDrawable(
                (opacity << 24) | top, (opacity << 24) | (colors.base & 0x00ffffff),
                colors.dark ? 0x83ffffff : 0xffffffff, colors.edge, dp(24),
                Math.max(1f, getResources().getDisplayMetrics().density * .88f)));
        int screenH = getResources().getDisplayMetrics().heightPixels;
        boolean compactHeight = screenH < dp(460);
        int pad = dp(compactHeight ? 16 : 22);
        card.setPadding(pad, pad, pad, dp(compactHeight ? 16 : 20));

        if (!TextUtils.isEmpty(titleText) || input != null) {
            LinearLayout header = new LinearLayout(this);
            header.setGravity(Gravity.CENTER_VERTICAL);
            TextView heading = new TextView(this);
            heading.setText(titleText);
            heading.setTextColor(colors.primary);
            heading.setTextSize(compactHeight ? 17 : 19);
            heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            heading.setLetterSpacing(.012f);
            header.addView(heading, new LinearLayout.LayoutParams(0,-2,1));
            if (input != null) {
                heading.setLabelFor(input.getId());
                if (inputLimit > 0) {
                    TextView counter = new TextView(this);
                    counter.setTextColor(colors.secondary);
                    counter.setTextSize(12);
                    counter.setTextDirection(View.TEXT_DIRECTION_LTR);
                    counter.setFontFeatureSettings("tnum");
                    counter.setPadding(dp(8),dp(3),dp(8),dp(3));
                    GradientDrawable note = new GradientDrawable();
                    note.setCornerRadius(dp(14));
                    note.setColor(colors.tint(22));
                    counter.setBackground(note);
                    header.addView(counter);
                    WatchLength watcher = new WatchLength(counter,inputLimit);
                    input.addTextChangedListener(watcher);
                    watcher.afterTextChanged(input.getText());
                }
            }
            card.addView(header,new LinearLayout.LayoutParams(-1,-2));
        }

        if (bodyText != null && !bodyText.isEmpty()) {
            TextView body = new TextView(this);
            body.setText(bodyText);
            body.setTextColor(colors.secondary);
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
                    acceptDialog(dialog, input, onOk);
                    return true;
                }
                return false;
            });
        }

        if (errorText != null && !errorText.isEmpty()) {
            TextView err = new TextView(this);
            err.setText(errorText);
            err.setTextColor(colors.dark ? 0xffffbf9e : 0xffa33623);
            err.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
            err.setTextSize(12.5f);
            err.setLineSpacing(0f, 1.25f);
            LinearLayout.LayoutParams eLp = new LinearLayout.LayoutParams(-1, -2);
            eLp.topMargin = dp(8);
            card.addView(err, eLp);
        }

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        boolean dual = cancelLabel != null;
        LinearLayout.LayoutParams btnRowLp = new LinearLayout.LayoutParams(-1, -2);
        btnRowLp.topMargin = dp(compactHeight ? 16 : 22);

        if (cancelLabel != null) {
            TextView cancelBtn = makeDialogButton(cancelLabel, false);
            cancelBtn.setOnClickListener(v -> {
                dialog.dismiss();
                if (onCancel != null) onCancel.run();
            });
            LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(0, -2, 1);
            cLp.setMarginEnd(dp(10));
            buttons.addView(cancelBtn, cLp);
        }

        TextView okBtn = makeDialogButton(okLabel, true);
        okBtn.setOnClickListener(v -> acceptDialog(dialog, input, onOk));
        buttons.addView(okBtn, new LinearLayout.LayoutParams(dual ? 0 : -1, -2, dual ? 1 : 0));

        card.addView(buttons, btnRowLp);
        card.setElevation(dp(7));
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
        if (input != null) input.requestFocus();
        if (!reducedEffects && ValueAnimator.areAnimatorsEnabled()) {
            card.setTranslationY(dp(7));
            card.setAlpha(.88f);
            card.animate().alpha(1f).translationY(0f).setDuration(155)
                    .setInterpolator(new android.view.animation.DecelerateInterpolator(1.6f)).start();
        }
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

    public static int sanitizeFrameRate(int raw) {
        switch (raw) {
            case 30: case 60: case 90: case 120: return raw;
            default: return FRAME_RATE_AUTO;
        }
    }

    public static String sanitizePcTouchCompat(String raw) {
        if (PC_TOUCH_COMPAT_ON.equals(raw)) return PC_TOUCH_COMPAT_ON;
        if (PC_TOUCH_COMPAT_OFF.equals(raw)) return PC_TOUCH_COMPAT_OFF;
        return PC_TOUCH_COMPAT_AUTO;
    }

    // Keep in sync with selenis_runtime::Dialog::MAX_INPUT_BYTES.
    private static final int MAX_DIALOG_BYTES = 16 * 1024;
    private static final String INPUT_TOO_LONG = "输入内容过长，请缩短后重试。";

    static boolean dialogTextFits(CharSequence text) {
        // Even large pastes need at most one bounded UTF-8 conversion.
        return text.length() <= MAX_DIALOG_BYTES / 3
                || (text.length() <= MAX_DIALOG_BYTES && bytes(text.toString()).length <= MAX_DIALOG_BYTES);
    }

    private static void acceptDialog(Dialog dialog, EditText input, Runnable onOk) {
        if (input != null && !dialogTextFits(input.getText())) {
            input.requestFocus();
            input.setError(INPUT_TOO_LONG);
            return;
        }
        dialog.dismiss();
        if (onOk != null) onOk.run();
    }

    /** Strip C0/DEL/C1 controls and enforce the script's Unicode scalar limit. */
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

    /** A mapped key remains down until the last physical source releases it. */
    static final class HardwareKeys {
        private final java.util.LinkedHashMap<Integer, Set<Long>> held = new java.util.LinkedHashMap<>();

        boolean record(int code, int device, int physical, boolean down) {
            long id = ((long) device << 32) | (physical & 0xffff_ffffL);
            if (down) {
                Set<Long> sources = held.computeIfAbsent(code, key -> new HashSet<>());
                return sources.add(id) && sources.size() == 1;
            }
            Set<Long> sources = held.get(code);
            if (sources == null || !sources.remove(id) || !sources.isEmpty()) return false;
            held.remove(code);
            return true;
        }

        void clear() { held.clear(); }

        void releaseAll(java.util.function.IntConsumer up) {
            for (int code : held.keySet()) up.accept(code);
            clear();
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
        btn.setTextColor(primary ? colors.actionText() : colors.primary);
        btn.setTextSize(14);
        btn.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        btn.setGravity(Gravity.CENTER);
        btn.setMinHeight(dp(48));
        btn.setPadding(dp(10),dp(9),dp(10),dp(9));
        btn.setFocusable(true);
        btn.setAccessibilityDelegate(new View.AccessibilityDelegate() {
            @Override public void onInitializeAccessibilityNodeInfo(
                    View view, android.view.accessibility.AccessibilityNodeInfo info) {
                super.onInitializeAccessibilityNodeInfo(view, info);
                info.setClassName(android.widget.Button.class.getName());
            }
        });
        int top = primary ? (0xff000000 | PlayerDiagnostics.Palette.blend(colors.accent,0xffffffff,.085f))
                : colors.tint(23);
        int lower = primary ? colors.accent : colors.tint(12);
        Drawable content = new SpecularCardDrawable(top, lower,
                primary ? 0x6fffffff : colors.edge, colors.tint(64), dp(13),
                Math.max(1f,getResources().getDisplayMetrics().density*.85f));
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(13));
        btn.setBackground(new RippleDrawable(
                ColorStateList.valueOf(primary == colors.dark ? 0x29142248 : 0x38ffffff), content, mask));
        return btn;
    }

    private static final class LaunchVeilDrawable extends Drawable {
        private final PlayerDiagnostics.Palette colors;

        LaunchVeilDrawable(PlayerDiagnostics.Palette colors) {
            this.colors = colors;
        }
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
                        new int[]{0xff000000 | colors.surface, 0xff000000 | colors.base,
                                0xff000000 | PlayerDiagnostics.Palette.blend(colors.base,colors.accent,.075f)},
                        new float[]{0f, 0.55f, 1f},
                        Shader.TileMode.CLAMP));
                float r = Math.min(w, h) * 0.52f;
                auraPaint.setShader(new RadialGradient(
                        b.left + w * 0.5f, b.top + h * 0.44f, r,
                        new int[]{colors.tint(32), colors.tint(15), colors.tint(0)},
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

    static final class SpecularCardDrawable extends Drawable {
        private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint rimPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private final Rect lastBounds = new Rect();
        private final int topFill, bottomFill, rimStart, rimEnd;
        private final float radius, strokeWidth, outlineAlpha;

        SpecularCardDrawable(int topFill, int bottomFill, int rimStart, int rimEnd,
                             float radius, float strokeWidth) {
            this(topFill, bottomFill, rimStart, rimEnd, radius, strokeWidth, Color.alpha(topFill) / 255f);
        }
        SpecularCardDrawable(int topFill, int bottomFill, int rimStart, int rimEnd,
                             float radius, float strokeWidth, float outlineAlpha) {
            this.outlineAlpha = outlineAlpha;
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
            outline.setAlpha(outlineAlpha);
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
                } catch (RuntimeException error) {
                    HostWarning.BACK_CALLBACK.report(error);
                }
            }
        }
    }

    private int dp(float value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private interface OwnerWork { void run() throws IOException; }

    private void enqueue(OwnerWork work) {
        if (render == null || closing || failed) return;
        render.post(() -> {
            if (closing || failed) return;
            try { work.run(); }
            catch (RuntimeException | IOException | LinkageError error) { failOnOwner(error, running); }
        });
    }

    private static byte[] bytes(String value) { return value.getBytes(StandardCharsets.UTF_8); }
    private static String decode(byte[] value) { return new String(value, StandardCharsets.UTF_8); }

    public static native boolean nativeSetSericaPath(byte[] path);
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
