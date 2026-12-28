// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import android.util.Log;
import java.util.concurrent.TimeUnit;

/** Recoverable host failures. Never print URIs, user input, or provider messages. */
enum HostWarning {
    PATH_NORMALIZATION, SERICA_BRIDGE, ACTIVITY_INFO, DIALOG_DISMISS,
    PAUSE_AFTER_FRAME_FAILURE, RELEASE_DELAYED, SURFACE_DETACH_DELAYED, SURFACE_REPLACED, BACK_CALLBACK, WINDOW_BLUR, FRAME_RATE_REQUEST,
    INVALID_MIRROR_INDEX, DOCUMENT_CLOSE, TEMP_VOLUME_DELETE, DOCUMENT_PROBE,
    MOVIE_CREATE, MOVIE_POSITION, MOVIE_RELEASE;

    private static final long INTERVAL = TimeUnit.SECONDS.toNanos(30);
    private long last;
    private boolean reported;

    synchronized void report(Throwable error) {
        long now = System.nanoTime();
        if (reported && now - last < INTERVAL) return;
        last = now;
        reported = true;
        Log.w("Selenis", name() + (error == null ? "" : " " + error.getClass().getName()));
    }
}
