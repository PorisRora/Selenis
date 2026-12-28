// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** JVM contract test. Run with the compiled host classes, without an Activity or a device. */
public final class AndroidInputTest {
    private AndroidInputTest() {}

    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    // No Android services or filesystem access in these JVM tests.
    private static final class Marker extends java.io.File {
        private static final long serialVersionUID = 1L;
        private boolean present;
        Marker() { super(".documents.dirty"); }
        @Override public boolean exists() { return present; }
        @Override public boolean createNewFile() {
            if (present) return false;
            present = true;
            return true;
        }
        @Override public boolean delete() {
            if (!present) return false;
            present = false;
            return true;
        }
    }

    private static void monitorGestures() {
        PlayerDiagnostics.PanelGesture gesture = new PlayerDiagnostics.PanelGesture();
        check(!gesture.release());
        gesture.begin(42, 31);
        check(!gesture.drag(41, 33, 8));
        check(gesture.release());
        check(!gesture.release());
        // An UP displaced from DOWN is still a drag without intervening MOVE.
        gesture.begin(42, 31);
        check(gesture.drag(42, 39, 8));
        check(!gesture.release());
        gesture.begin(42, 31);
        check(gesture.drag(100, 50, 8));
        check(gesture.drag(42, 31, 8));
        check(!gesture.release());
        gesture.begin(42, 31);
        gesture.cancel();
        check(!gesture.drag(100, 50, 8));
        check(!gesture.release());
        gesture.begin(42, 31);
        check(gesture.release());
    }

    private static void monitorDetails() {
        String[] lines = PlayerDiagnostics.detailRows(
                "Selenis Rust 1.0.0   GLES 3\nAdreno (TM) 840\n"
                + "Serica deferred   E-mote off   AAudio on\n1280×720   PFS 2   frame 5528\n"
                + "scenario/main/aiy00010.asb  #247   Waiting\nImages 143 MiB   hits 9269   decode 135");
        check(Arrays.equals(PlayerDiagnostics.platformFields(lines[0], lines[1]),
                new String[]{"Selenis Rust 1.0.0", "GLES 3 · Adreno 840"}));
        check(Arrays.equals(PlayerDiagnostics.serviceFields(lines[2]),
                new String[]{"Serica 按需加载", "E-mote 关", "AAudio 开"}));
        check(Arrays.equals(PlayerDiagnostics.frameFields(lines[3]),
                new String[]{"1280×720", "PFS 2", "帧号 5528"}));
        check(Arrays.equals(PlayerDiagnostics.scriptFields(lines[4]),
                new String[]{"scenario/main/aiy00010.asb", "#247 · 等待"}));
        check(Arrays.equals(PlayerDiagnostics.imageFields(lines[5]),
                new String[]{"图像 143 MiB", "命中 9269", "解码 135"}));

        // A temporarily absent renderer still occupies its own row in the JNI report.
        lines = PlayerDiagnostics.detailRows("Selenis Rust 1.0.0   GLES 3\r\n\r\nSerica custom\r\n"
                + "1920x1080   PFS 4   frame 9\r\nscenario/part  two.asb  #123456   Stopped\r\n");
        check(lines[1].isEmpty() && lines[2].equals("Serica custom") && lines[5].isEmpty());
        check(Arrays.equals(PlayerDiagnostics.platformFields(lines[0], lines[1]),
                new String[]{"Selenis Rust 1.0.0", "GLES 3"}));
        check(Arrays.equals(PlayerDiagnostics.scriptFields(lines[4]),
                new String[]{"scenario/part  two.asb", "#123456 · 停驻"}));
        check(PlayerDiagnostics.scriptFields("#0 · Idle")[1].equals("#0 · 空闲"));
        check(PlayerDiagnostics.detailRows(null)[4].isEmpty());
        check(PlayerDiagnostics.detailRows("only header")[5].isEmpty());

        int[] x = new int[3], y = new int[3];
        int[] sizes = {89, 117, 0};
        check(PlayerDiagnostics.arrangeDetails(214, 8, sizes, 2, x, y) == 1 && x[1] == 97);
        check(PlayerDiagnostics.arrangeDetails(213, 8, sizes, 2, x, y) == 2
                && y[1] == 1 && x[0] == 0 && x[1] == 0);
        check(PlayerDiagnostics.arrangeDetails(214, 8, new int[]{58, 40, 30}, 3, x, y) == 1
                && x[0] == 0 && x[1] == 87 && x[2] == 184);
        for (int available = 48; available <= 360; available++) {
            for (int n = 1; n <= 3; n++) {
                for (int middle : new int[]{19, 46, 92, 128, 256}) {
                    sizes[0] = Math.min(available, 73);
                    sizes[1] = Math.min(available, middle);
                    sizes[2] = Math.min(available, 65);
                    int rows = PlayerDiagnostics.arrangeDetails(available, 8, sizes, n, x, y);
                    check(rows == 1 + y[n - 1] && rows <= n && y[0] == 0);
                    for (int i = 0; i < n; i++) {
                        check(x[i] >= 0 && x[i] + sizes[i] <= available);
                        if (i > 0) check(y[i] == y[i - 1] + 1
                                || (y[i] == y[i - 1] && x[i] >= x[i - 1] + sizes[i - 1] + 8));
                    }
                }
            }
        }
    }

    private static void monitorCadence() {
        for (int hz : new int[]{60, 90, 120, 144}) {
            for (int target : new int[]{0, 30, 60, 90, 120}) {
                FramePacer clock = new FramePacer(target);
                int updates = 0;
                long start = 1_000_000_000_000L;
                for (int i = 0; i < hz * 10; i++) {
                    long t = start + i * 1_000_000_000L / hz;
                    if (clock.shouldUpdate(t)) updates++;
                    check(!clock.shouldUpdate(t));
                }
                check(updates == 10 * (target == 0 ? hz : Math.min(hz, target)));
                clock.reset();
                check(clock.shouldUpdate(start));
                check(clock.shouldUpdate(start + 2_000_000_000L));
            }
        }
        FrameStats stats = new FrameStats();
        check(stats.record(0, 0, false) == null);
        for (int i = 1; i <= 60; i++) {
            long end = i * 1_000_000_000L / 60;
            FrameStats.Sample result = stats.record(end - (i == 3 ? 15 : 2) * 1_000_000L,
                    end, i % 3 != 0);
            if (i < 60) {
                check(result == null);
            } else {
                check(result != null && result.updates == 60 && result.submissions == 40);
                check(result.p95Ms == 2 && result.peakMs == 15);
            }
        }
        stats.reset();
        check(stats.record(0, 0, true) == null);
    }

    public static void main(String[] args) throws java.io.IOException {
        monitorGestures();
        monitorDetails();
        monitorCadence();
        // The HUD owns a color snapshot, not the caller's mutable array.
        int[] roles = {0xeeffffff, 0x76c4cddd, 0xff2b3444, 0xff454f60,
                0xff495b73, 0x87a6b1c2, 0x50979fb0, 0};
        PlayerDiagnostics.Palette light = new PlayerDiagnostics.Palette(roles);
        roles[2] = 0;
        check(!light.dark && light.primary == 0xff2b3444 && light.accent == 0xff495b73);
        check((light.surface >>> 24) == 0xf0 && (light.base >>> 24) == 0xed);
        check(new PlayerDiagnostics.Palette(null).dark);
        check(new PlayerDiagnostics.Palette(new int[7]).dark);
        roles[7] = 9;
        check(new PlayerDiagnostics.Palette(roles).primary != 0xff000000);
        check(PlayerDiagnostics.formatCollapsedBadge(60, 1.25).contains("60.0 FPS"));

        check(PlayerDiagnostics.clampOffset(-1, 15, 1265, 313) == 0);
        check(PlayerDiagnostics.clampOffset(380, 15, 1265, 313) == 380);
        check(PlayerDiagnostics.clampOffset(811, 15, 705, 53) == 637);
        check(PlayerDiagnostics.clampOffset(637, 15, 705, 284) == 406);
        check(PlayerDiagnostics.clampOffset(2, 10, 21, 44) == 0);
        String[] hud = PlayerDiagnostics.detailRows(
                "Selenis   GLES 3\nGPU\nSerica deferred\n1280×720   PFS 2   frame 83\n"
                + "scenario/main.asb  #30   Waiting\nImages 101 MiB   hits 53   decode 77");
        check(hud.length == 6);
        check(hud[4].equals("scenario/main.asb · #30 · Waiting"));
        check(hud[5].equals("Images 101 MiB · hits 53 · decode 77"));

        String japanese = String.join("", java.util.Collections.nCopies(5461, "あ"));
        check(SelenisPlayerActivity.dialogTextFits(japanese + "1"));
        check(!SelenisPlayerActivity.dialogTextFits(japanese + "あ"));
        check(SelenisPlayerActivity.dialogTextFits(String.join("", java.util.Collections.nCopies(16384, "a"))));
        String supplementary = String.join("", java.util.Collections.nCopies(4096, "🌙"));
        check(SelenisPlayerActivity.dialogTextFits(supplementary));
        check(!SelenisPlayerActivity.dialogTextFits(supplementary + "a"));

        SelenisPlayerActivity.TouchTracker touches = new SelenisPlayerActivity.TouchTracker();
        SelenisPlayerActivity.HardwareKeys keys = new SelenisPlayerActivity.HardwareKeys();
        List<Integer> releases = new ArrayList<>();
        check(keys.record(17, 4, 113, true));
        check(!keys.record(17, 4, 114, true));
        check(!keys.record(17, 9, 113, true));
        check(!keys.record(17, 4, 113, false));
        check(!keys.record(17, 4, 114, false));
        check(!keys.record(17, 4, 114, false));
        check(keys.record(17, 9, 113, false));
        check(!keys.record(17, 9, 113, false));
        check(keys.record(13, 4, 66, true));
        check(!keys.record(13, 3, 96, true));
        check(!keys.record(13, 4, 66, false));
        keys.releaseAll(releases::add);
        check(releases.equals(Arrays.asList(13)));
        releases.clear();
        check(GameDocuments.nameOnly("system/table/list_android.tbl", (2L << 20) + 1));
        check(!GameDocuments.nameOnly("system/start.iet", 2L << 20));
        check(GameDocuments.nameOnly("image/fg/test.psb", 250));
        String deep = "system/a/b/c/d/e/f/start.iet";
        check(GameDocuments.mountInspect("system/a/b/c/d/e/f", true));
        check(GameDocuments.mountInspect(deep, false));
        check(GameDocuments.nameOnly(deep, 12));
        check(!GameDocuments.nameOnly("system/a/b/c/d/e/start.iet", 12));
        check(GameDocuments.mountInspect("system/entry", false));
        check(GameDocuments.nameOnly("system/entry", -1));
        check(!GameDocuments.mountInspect("movie", true));
        check(!GameDocuments.mountInspect("movie/a/b/c/d/e/f/start.iet", false));
        check(!GameDocuments.mountInspect("system/" +
                String.join("", java.util.Collections.nCopies(64, "sub/")) + "boot.lua", false));
        Marker marker = new Marker();
        GameDocuments.MirrorUpdate good = new GameDocuments.MirrorUpdate(marker);
        check(good.reusable);
        good.beforeChange();
        good.beforeChange();
        check(marker.exists());
        // Cancellation after replacing a file but before publishing the index.
        GameDocuments.MirrorUpdate interrupted = new GameDocuments.MirrorUpdate(marker);
        check(!interrupted.reusable);
        interrupted.beforeChange();
        interrupted.commit();
        check(!marker.exists() && new GameDocuments.MirrorUpdate(marker).reusable);
        check(GameDocuments.sourceCount(32, false, false, false, true) == 33);
        check(GameDocuments.sourceCount(29, true, true, false, true) == 32);

        // Invalid initial surfaces can become valid on surfaceChanged.
        SelenisPlayerActivity.SurfaceRequest first = new SelenisPlayerActivity.SurfaceRequest(null);
        check(first.claim() && !first.claim());
        check(first.retry() && first.claim());
        check(first.retireNeedsDetach());
        check(!first.retry() && !first.claim() && !first.retireNeedsDetach());
        SelenisPlayerActivity.SurfaceRequest replaced = new SelenisPlayerActivity.SurfaceRequest(null);
        check(replaced.claim() && replaced.retry());
        check(!replaced.retireNeedsDetach() && !replaced.claim());
        SelenisPlayerActivity.SurfaceRequest queued = new SelenisPlayerActivity.SurfaceRequest(null);
        check(!queued.retireNeedsDetach() && !queued.claim());

        // No fingers on screen. The modal opens before the keyboard's UP.
        check(keys.record(17, 1, 17, true));
        check(keys.record(13, 1, 13, true));
        check(keys.record(13, 1, 13, false));
        check(keys.record(32, 1, 32, true));
        check(!touches.cancelAll());
        keys.releaseAll(releases::add);
        keys.releaseAll(releases::add); // onWindowFocusChanged after opening the modal
        check(releases.equals(Arrays.asList(17, 32)));

        // A gesture-only cancel cannot release a keyboard key. A subsequent
        // window focus loss still releases the mapped key exactly once.
        check(!touches.onPrimaryDown(12));
        check(!touches.onPointerDown(7));
        check(keys.record(17, 1, 17, true));
        check(touches.cancelAll());
        check(!keys.record(17, 1, 114, true));
        check(!keys.record(17, 1, 17, false));
        keys.releaseAll(releases::add);
        check(releases.equals(Arrays.asList(17, 32, 17)));
        check(!touches.isLive(12) && !touches.isLive(7));

        // A new primary touch recovers from a missing UP, even with the same ID.
        check(!touches.onPrimaryDown(12));
        check(touches.onPrimaryDown(12));
        check(touches.size() == 1 && touches.onPointerUp(12));
        check(!touches.onPointerUp(12));
    }
}
