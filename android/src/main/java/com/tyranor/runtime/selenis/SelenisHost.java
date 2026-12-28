package com.tyranor.runtime.selenis;

import android.content.Context;
import android.content.Intent;
import android.net.Uri;

import java.io.File;
import java.io.IOException;
import java.util.List;
import java.util.Map;
import java.util.function.BooleanSupplier;

/**
 * Public Android host integration facade for third-party launchers and plugin loaders.
 *
 * Allows an external host to control where libselenis_android.so, libserica.so and companion
 * runtime libraries live, inspect a game tree read-only, and build launch Intents without
 * depending on internal activity details.
 */
public final class SelenisHost {
    private SelenisHost() {}

    /** Unmodifiable topological load order for host-managed companion .so libraries. */
    public static List<String> nativeLibraryLoadOrder() {
        return SelenisPlayerActivity.NATIVE_LIBRARY_LOAD_ORDER;
    }

    /** Configure a host-managed directory containing Selenis and companion arm64-v8a .so files. */
    public static void configureLibraryDir(File dir) {
        SelenisPlayerActivity.setNativeLibraryDir(dir);
    }

    /**
     * Configure explicit per-library file paths (keyed by SONAME) and an optional libserica.so path.
     * Libraries omitted from the map remain resolved from the host's default linker namespace.
     */
    public static void configureLibraryPaths(Map<String, File> libraryFiles, File sericaLibrary) {
        SelenisPlayerActivity.setNativeLibraryPaths(libraryFiles, sericaLibrary);
    }

    /**
     * Configure a process-wide explicit path for runtime-loaded libserica.so, pass "" to disable
     * E-mote loading for the whole process, or pass null to restore automatic discovery.
     * Returns false without modifying state if another session is currently active/starting with a
     * different Serica binding or if libserica.so is already loaded with a different binding.
     */
    public static boolean configureSericaPath(String absolutePath) {
        return SelenisPlayerActivity.setSericaLibraryPath(absolutePath);
    }

    /** Read-only kernel inspection for a SAF document tree URI. */
    public static GameInspection inspect(Context context, Uri tree, BooleanSupplier cancelled) {
        return SelenisPlayerActivity.inspectDocumentTree(context, tree, cancelled);
    }

    /** After explicit consent to copying stream-only PFS volumes, re-run the full kernel check. */
    public static GameInspection prepareAndInspect(Context context, Uri tree, BooleanSupplier cancelled) {
        return SelenisPlayerActivity.inspectDocumentTree(context, tree, cancelled, true);
    }

    /** Logical bytes of disposable resources. Call off the UI thread. */
    public static long documentCacheBytes(Context context, Uri tree) throws IOException {
        return SelenisPlayerActivity.documentCache(context, tree, false);
    }

    /** Clear this tree's mirrors after explicit confirmation, off the UI thread.
     * Does not revoke the tree grant or touch saves. Inspect again before launch. */
    public static long clearDocumentCache(Context context, Uri tree) throws IOException {
        return SelenisPlayerActivity.documentCache(context, tree, true);
    }

    /** Build an Intent that launches SelenisPlayerActivity with the supplied LaunchConfig. */
    public static Intent launchIntent(Context context, LaunchConfig config) {
        if (context == null) throw new IllegalArgumentException("context is required");
        if (config == null) throw new IllegalArgumentException("config is required");
        config.validate();
        Intent intent = new Intent(context, SelenisPlayerActivity.class);
        if (config.gamePath != null && !config.gamePath.isEmpty()) {
            intent.putExtra(SelenisPlayerActivity.GAME_PATH, config.gamePath);
        }
        if (config.documentTree != null) {
            intent.putExtra(SelenisPlayerActivity.DOCUMENT_TREE, config.documentTree.toString());
        }
        if (config.saveDataPath != null && !config.saveDataPath.isEmpty()) {
            intent.putExtra(SelenisPlayerActivity.SAVE_DATA_PATH, config.saveDataPath);
        }
        if (config.title != null && !config.title.isEmpty()) {
            intent.putExtra(SelenisPlayerActivity.GAME_TITLE, config.title);
        }
        if (config.nativeLibraryDir != null && !config.nativeLibraryDir.isEmpty()) {
            intent.putExtra(SelenisPlayerActivity.NATIVE_LIBRARY_DIR, config.nativeLibraryDir);
        }
        if (config.sericaPathConfigured) {
            intent.putExtra(SelenisPlayerActivity.SERICA_LIBRARY_PATH,
                    config.sericaLibraryPath == null ? "" : config.sericaLibraryPath);
        }
        intent.putExtra(SelenisPlayerActivity.EXTERNAL_SERICA, config.allowSerica);
        intent.putExtra(SelenisPlayerActivity.DEBUG_HUD, config.debugHud);
        intent.putExtra(SelenisPlayerActivity.FRAME_RATE, config.frameRate);
        intent.putExtra(SelenisPlayerActivity.BACK_ACTION, config.backAction);
        intent.putExtra(SelenisPlayerActivity.PC_TOUCH_COMPAT, config.pcTouchCompat);
        intent.putExtra(SelenisPlayerActivity.REDUCED_EFFECTS, config.reducedEffects);
        intent.putExtra("orientation", config.orientation);
        return intent;
    }

    /** Fluent launch options for external hosts launching SelenisPlayerActivity. */
    public static final class LaunchConfig {
        String gamePath;
        Uri documentTree;
        String saveDataPath;
        String title;
        String nativeLibraryDir;
        boolean sericaPathConfigured;
        String sericaLibraryPath;
        boolean allowSerica = true;
        boolean debugHud;
        int frameRate = SelenisPlayerActivity.FRAME_RATE_AUTO;
        int backAction = SelenisPlayerActivity.BACK_ACTION_GAME_KEY;
        String pcTouchCompat = SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO;
        boolean reducedEffects;
        int orientation = 6; // ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE

        public LaunchConfig gamePath(String path) {
            this.gamePath = path;
            return this;
        }

        public LaunchConfig documentTree(Uri treeUri) {
            this.documentTree = treeUri;
            return this;
        }

        public LaunchConfig saveDataPath(String path) {
            this.saveDataPath = path;
            return this;
        }

        public LaunchConfig title(String title) {
            this.title = title;
            return this;
        }

        public LaunchConfig nativeLibraryDir(File dir) {
            this.nativeLibraryDir = dir == null ? null : dir.getPath();
            return this;
        }

        public LaunchConfig nativeLibraryDir(String dirPath) {
            this.nativeLibraryDir = dirPath;
            return this;
        }

        /**
         * Override libserica.so for this launch. Passing "" (or null) disables Serica strictly for
         * this session without altering process-wide Serica configuration; use
         * {@link SelenisHost#configureSericaPath(String)} with "" for a process-wide disable.
         */
        public LaunchConfig sericaLibraryPath(String absolutePath) {
            this.sericaPathConfigured = true;
            this.sericaLibraryPath = absolutePath == null ? "" : absolutePath;
            return this;
        }

        public LaunchConfig allowSerica(boolean allow) {
            this.allowSerica = allow;
            return this;
        }

        public LaunchConfig debugHud(boolean enabled) {
            this.debugHud = enabled;
            return this;
        }

        /** Set the update cap in FPS (30, 60, 90 or 120), or 0 to follow display callbacks. */
        public LaunchConfig frameRate(int fps) {
            if (SelenisPlayerActivity.sanitizeFrameRate(fps) != fps) {
                throw new IllegalArgumentException("Unsupported frameRate: " + fps);
            }
            this.frameRate = fps;
            return this;
        }

        public LaunchConfig backAction(int action) {
            if (action != SelenisPlayerActivity.BACK_ACTION_GAME_KEY
                    && action != SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM
                    && action != SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT) {
                throw new IllegalArgumentException("Unsupported backAction: " + action);
            }
            this.backAction = action;
            return this;
        }

        public LaunchConfig pcTouchCompat(String mode) {
            if (!SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO.equals(mode)
                    && !SelenisPlayerActivity.PC_TOUCH_COMPAT_ON.equals(mode)
                    && !SelenisPlayerActivity.PC_TOUCH_COMPAT_OFF.equals(mode)) {
                throw new IllegalArgumentException("Unsupported pcTouchCompat: " + mode);
            }
            this.pcTouchCompat = mode;
            return this;
        }

        public LaunchConfig reducedEffects(boolean reduced) {
            this.reducedEffects = reduced;
            return this;
        }

        public LaunchConfig orientation(int screenOrientation) {
            this.orientation = screenOrientation;
            return this;
        }

        void validate() {
            boolean hasPath = gamePath != null && !gamePath.isEmpty();
            boolean hasTree = documentTree != null;
            if (!hasPath && !hasTree) {
                throw new IllegalArgumentException("Either gamePath or documentTree must be set");
            }
            if (nativeLibraryDir != null && nativeLibraryDir.indexOf('\0') >= 0) {
                throw new IllegalArgumentException("nativeLibraryDir contains a NUL character");
            }
            if (sericaPathConfigured) {
                SelenisPlayerActivity.validateSericaPath(sericaLibraryPath, false);
            }
        }
    }
}
