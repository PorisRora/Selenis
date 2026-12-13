// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.util.Log;
import java.util.concurrent.atomic.AtomicBoolean;

/** One warning per failure site per process. Provider messages can contain private data. */
enum LauncherWarning {
    LAUNCHER_DISMISS, WINDOW_BOUNDS, COVER_QUERY, COVER_FILE, COVER_DOCUMENT,
    CACHE_SIZE, CACHE_CLEAR, PICK_TREE, TREE_LABEL, TREE_RELEASE, LIBRARY_READ, LIBRARY_WRITE,
    SAVE_TREE, SAVE_ROOT, SAVE_DIRECTORY, SAVE_SCAN, SAVE_QUERY, SAVE_HEADER, SAVE_DOCUMENT_HEADER,
    RESTORE_OLD_SAVE, REMOVE_NEW_SAVE, NOTICES, WINDOW_BLUR, ANIMATION_SCALE, INSPECTION_JSON;

    private final AtomicBoolean reported = new AtomicBoolean();

    void report(Throwable error) {
        if (reported.compareAndSet(false, true))
            Log.w("Selenis", name() + " " + error.getClass().getName());
    }
}
