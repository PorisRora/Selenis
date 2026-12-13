// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import android.app.Activity;
import android.media.AudioAttributes;
import android.media.MediaDataSource;
import android.media.MediaPlayer;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import java.io.IOException;
import java.util.WeakHashMap;

/** A system decoder renders into an overlay above the game's existing EGL surface. */
public final class FullscreenMovie implements SurfaceHolder.Callback {
    private static final WeakHashMap<Activity, FullscreenMovie> active = new WeakHashMap<>();
    private static native long sourceSize(long token);
    private static native int sourceRead(long token, long position, byte[] out, int offset, int size) throws IOException;
    private static native void nativeEvent(long token, int event, int width, int height,
                                          boolean audio, long duration, long position);

    private static final class Source extends MediaDataSource {
        private final long token;
        Source(long token) { this.token = token; }
        @Override public long getSize() throws IOException {
            long size = sourceSize(token);
            if (size < 0) throw new IOException("Movie source is closed");
            return size;
        }
        @Override public int readAt(long pos, byte[] dst, int offset, int size) throws IOException {
            return sourceRead(token, pos, dst, offset, size);
        }
        @Override public void close() { /* Native playback owns the mounted resource. */ }
    }
    public static void update(Activity owner, long token, int gain, boolean stretch,
                              boolean foreground) {
        owner.runOnUiThread(() -> {
            FullscreenMovie view = active.get(owner);
            if (view != null && view.token != token) {
                view.close();
                active.remove(owner);
                view = null;
            }
            if (token == 0 || owner.isDestroyed() || owner.isFinishing()) return;
            try {
                if (view == null) {
                    view = new FullscreenMovie(owner, token, gain, stretch);
                    active.put(owner, view);
                    view.attach();
                }
                view.foreground = foreground;
                view.updatePlayback();
            } catch (RuntimeException error) {
                if (view != null) view.fail("system decoder " + error.getClass().getName());
                else {
                    HostWarning.MOVIE_CREATE.report(error);
                    nativeEvent(token, 3, 0, 0, false, -1, -1);
                }
            }
        });
    }
    private final long token;
    private final float gain;
    private final boolean stretch;
    private final ViewGroup root;
    private final FrameLayout overlay;
    private final SurfaceView surface;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private MediaPlayer player;
    private boolean foreground, prepared, surfaceReady, terminal, closed, hasAudio;
    private int width, height, lastPosition, duration;
    private final Runnable timeout = () -> fail("system decoder prepare timeout");
    private final Runnable position = new Runnable() {
        @Override public void run() {
            if (!foreground || !prepared || !surfaceReady || terminal || closed) return;
            nativeEvent(token, 0, 0, 0, false, -1, samplePosition());
            handler.postDelayed(this, 250);
        }
    };
    private FullscreenMovie(Activity owner, long token, int gain, boolean stretch) {
        this.token = token;
        this.gain = Math.max(0f, Math.min(1f, gain / 1000f));
        this.stretch = stretch;
        root = owner.findViewById(android.R.id.content);
        if (root == null || root.getChildCount() == 0) throw new IllegalStateException("Missing game surface");
        View game = root.getChildAt(0);
        overlay = new FrameLayout(owner);
        overlay.setBackgroundColor(0xff000000);
        overlay.setOnTouchListener((v, e) -> game.dispatchTouchEvent(e));
        overlay.addOnLayoutChangeListener((v,l,t,r,b,ol,ot,or,ob) -> fit());
        surface = new SurfaceView(owner);
        surface.setZOrderMediaOverlay(true);
        surface.getHolder().addCallback(this);
    }
    private void attach() {
        overlay.addView(surface, new FrameLayout.LayoutParams(-1, -1, Gravity.CENTER));
        root.addView(overlay, new ViewGroup.LayoutParams(-1, -1));
    }
    private void fit() {
        if (stretch || width <= 0 || height <= 0) return;
        int availW = overlay.getWidth(), availH = overlay.getHeight();
        if (availW <= 0 || availH <= 0) return;
        int w = availW, h = availH;
        if ((long)availW * height > (long)availH * width) w = (int)((long)availH * width / height);
        else h = (int)((long)availW * height / width);
        ViewGroup.LayoutParams previous = surface.getLayoutParams();
        if (previous.width != w || previous.height != h)
            surface.setLayoutParams(new FrameLayout.LayoutParams(w, h, Gravity.CENTER));
    }
    @Override public void surfaceCreated(SurfaceHolder holder) {
        surfaceReady = true;
        if (closed || terminal) return;
        try {
            if (player != null) {
                player.setDisplay(holder);
                updatePlayback();
                return;
            }
            player = new MediaPlayer();
            player.setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build());
            player.setDisplay(holder);
            player.setOnPreparedListener(p -> {
                if (p != player || closed || terminal) return;
                try {
                    prepared = true;
                    width = p.getVideoWidth();
                    height = p.getVideoHeight();
                    boolean video = false;
                    for (MediaPlayer.TrackInfo track : p.getTrackInfo()) {
                        if (track.getTrackType() == MediaPlayer.TrackInfo.MEDIA_TRACK_TYPE_AUDIO) hasAudio = true;
                        if (track.getTrackType() == MediaPlayer.TrackInfo.MEDIA_TRACK_TYPE_VIDEO) video = true;
                    }
                    if (!video) { fail("system source has no video track"); return; }
                    duration = p.getDuration();
                    p.setVolume(gain, gain);
                    if (width > 0 && height > 0) nativeEvent(token, 1, width, height, hasAudio, duration, 0);
                    fit();
                    updatePlayback();
                } catch (RuntimeException error) { fail("system decoder " + error.getClass().getName()); }
            });
            player.setOnVideoSizeChangedListener((p,w,h) -> {
                if (p == player && w > 0 && h > 0) {
                    width = w; height = h;
                    if (prepared) nativeEvent(token, 1, w, h, hasAudio, duration, -1);
                    fit();
                }
            });
            player.setOnCompletionListener(p -> {
                if (p != player || terminal || closed) return;
                terminal = true;
                nativeEvent(token, 2, 0, 0, false, -1, samplePosition());
            });
            player.setOnErrorListener((p,what,extra) -> {
                if (p == player) fail("system decoder error " + what + "/" + extra);
                return true;
            });
            player.setDataSource(new Source(token));
            player.prepareAsync();
            updatePlayback();
        } catch (Exception error) { fail("system decoder " + error.getClass().getName()); }
    }
    @Override public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) {}
    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        if (player == null || closed || terminal) return;
        try { updatePlayback(); if (player != null) player.setDisplay(null); }
        catch (RuntimeException error) { fail("system decoder " + error.getClass().getName()); }
    }
    private int samplePosition() {
        if (player != null && prepared) {
            try { lastPosition = Math.max(lastPosition, player.getCurrentPosition()); }
            catch (IllegalStateException error) {
                // Keep the last good position for a failed decoder.
                HostWarning.MOVIE_POSITION.report(error);
            }
        }
        return lastPosition;
    }
    private void updatePlayback() {
        handler.removeCallbacks(timeout);
        handler.removeCallbacks(position);
        if (closed || terminal) return;
        if (!prepared) {
            if (foreground) handler.postDelayed(timeout, 15000);
            return;
        }
        if (foreground && surfaceReady) {
            if (!player.isPlaying()) {
                player.start();
                nativeEvent(token, 5, 0, 0, false, -1, samplePosition());
            }
            handler.post(position);
        } else if (player.isPlaying()) {
            player.pause();
            nativeEvent(token, 4, 0, 0, false, -1, samplePosition());
        }
    }
    private void fail(String message) {
        if (closed || terminal) return;
        terminal = true;
        Log.w("SelenisMovie", message);
        nativeEvent(token, 3, 0, 0, false, -1, samplePosition());
        close();
    }
    private void close() {
        if (closed) return;
        closed = true;
        handler.removeCallbacks(timeout);
        handler.removeCallbacks(position);
        surface.getHolder().removeCallback(this);
        MediaPlayer old = player;
        player = null;
        if (old != null) {
            try { old.release(); }
            catch (RuntimeException error) { HostWarning.MOVIE_RELEASE.report(error); }
        }
        root.removeView(overlay);
    }
}
