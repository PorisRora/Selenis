// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.system.Os;
import java.io.File;
import java.io.IOException;
import java.io.InterruptedIOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.Collections;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import static com.tyranor.runtime.selenis.HostRound2Tests.*;

final class AndroidStabilityTests {
    static void run(File root) throws Exception {
        Files.createDirectories(root.toPath());
        try {
            volumes(root);
            launchWithoutInspect(root);
            unknownAndCancelled(root);
            cacheIsolation(root);
            surfaceLifecycle();
            int warnings = android.util.Log.warnings;
            for (int i = 0; i < 300; ++i)
                HostWarning.MOVIE_POSITION.report(new IllegalStateException("private input"));
            eq(android.util.Log.warnings, warnings + 1, "throttle repeated diagnostics");
            eq(android.util.Log.last, "MOVIE_POSITION java.lang.IllegalStateException",
                    "never log private inputs or provider messages");
            HostWarning.RELEASE_DELAYED.report(null);
            eq(android.util.Log.warnings, warnings + 2, "different recovery reasons stay independent");
        } finally {
            Os.resetTestHooks();
        }
        System.out.println("ANDROID_STABILITY_PASS mixed_stream short_read unknown_size cancel surface_ownership cache_isolation");
    }

    private static final Uri TREE = Uri.parse("content://fake/tree/root");
    private static void volumes(File root) throws Exception {
        FakeSaf provider = new FakeSaf(new File(root, "private"));
        File direct = new File(root, "root.pfs");
        File pipe = new File(root, "root.pfs.001");
        Files.write(direct.toPath(), "pf8required".getBytes(StandardCharsets.UTF_8));
        byte[] content = "pf8secondary".getBytes(StandardCharsets.UTF_8);
        Files.write(pipe.toPath(), content);
        provider.packFile("root.pfs", direct);
        provider.packFile("root.pfs.001", pipe);
        provider.pipes.add("root.pfs.001");
        provider.dir("root","movie");
        try (GameDocuments probe = GameDocuments.forInspect(provider.context(), TREE, () -> false)) {
            GameInspection result = probe.pendingInspection();
            check(result != null && !result.canLaunch && result.packCount == 2,
                    "missing volume cannot masquerade as complete mount");
            check(result.transportState == GameInspection.TransportState.LOCAL_VOLUMES_REQUIRED,
                    "distinguish stream from missing file");
            check(provider.openedStreams.isEmpty(), "no archive body on quick probe");
        }
        for (ParcelFileDescriptor f : provider.openedPfs) check(f.closed, "early verdict closes direct FD");
        try (GameDocuments staged = GameDocuments.forInspect(provider.context(), TREE, () -> false,true)) {
            eq(staged.packs.size(), 2, "both volumes ready after consent");
            check(!staged.hasLooseFiles() && staged.pendingInspection() == null, "pack-only still uses native pack mode");
            eq(provider.openedStreams, Collections.singleton("root.pfs.001"), "only unreadable volume copied");
            eq(new String(staged.names.get(1),StandardCharsets.UTF_8),"root.pfs.001","retain volume name");
        }
        provider.openedStreams.clear();
        try (GameDocuments probe = GameDocuments.forInspect(provider.context(), TREE, () -> false);
             GameDocuments launch = new GameDocuments(provider.context(), TREE, () -> false)) {
            eq(probe.packs.size(), 2, "probe reuses current content");
            eq(launch.packs.size(), 2, "launch opens the prepared pack");
            check(!new File(launch.directory, "root.pfs.001").exists(), "no duplicate launch body");
            check(provider.openedStreams.isEmpty(), "no redundant streaming");
        }
        provider.removeChild("root",pipe.getName());
        provider.packFile(pipe.getName(),pipe, pipe.length(), 2000L);
        try (GameDocuments probe = GameDocuments.forInspect(provider.context(),TREE,()->false)) {
            check(probe.pendingInspection()!=null, "new source timestamp invalidates prepared copy");
        }
        Files.write(pipe.toPath(),Arrays.copyOf(content,content.length-1));
        try (GameDocuments ignored = GameDocuments.forInspect(provider.context(),TREE,()->false,true)) {
            throw new AssertionError("truncated volume accepted " + ignored.names.size());
        } catch (IOException expected) {
            check(expected.getMessage().contains("长度"), "reject unexpected EOF");
        }
        for (ParcelFileDescriptor f : provider.openedPfs) check(f.closed, "all mixed FDs closed after failure");
    }
    private static void launchWithoutInspect(File root) throws Exception {
        FakeSaf provider = new FakeSaf(new File(root,"launch-only"));
        File input = new File(root,"main.pfs");
        Files.write(input.toPath(), new byte[4096]);
        provider.packFile("other.pfs", input, (4L << 30) + 1L, 1000L);
        provider.packFile("root.pfs.old.pfs", input, (4L << 30) + 1L, 1000L);
        provider.packFile("ROOT.PFS", input);
        provider.packFile("RoOt.pfs.02", input);
        provider.pipes.addAll(Arrays.asList("other.pfs","root.pfs.old.pfs","ROOT.PFS","RoOt.pfs.02"));
        try (GameDocuments a = GameDocuments.forInspect(provider.context(),TREE,()->false)) {
            check(a.pendingInspection().packCount == 2 && provider.openedStreams.isEmpty(),
                    "unrelated family must not trigger a copy");
        }
        try (GameDocuments b = new GameDocuments(provider.context(),TREE,()->false)) {
            eq(b.packs.size(),2,"direct launch opens both named local descriptors");
            check(provider.openedStreams.size()==2 && provider.openedStreams.contains("ROOT.PFS")
                    && provider.openedStreams.contains("RoOt.pfs.02"),"ignore unselected family independent of order");
            check(!new File(b.directory,"ROOT.PFS").exists(),"no unbounded copy to the loose resource directory");
        }
        provider.openedStreams.clear();
        try (GameDocuments a = GameDocuments.forInspect(provider.context(),TREE,()->false)) {
            check(a.pendingInspection()==null && a.packs.size()==2 && provider.openedStreams.isEmpty(),
                    "direct launch and inspection share the same generation");
        }
        provider.removeChild("root","RoOt.pfs.02");
        provider.removeChild("root","ROOT.PFS");
        provider.removeChild("root","root.pfs.old.pfs");
        try (GameDocuments b = new GameDocuments(provider.context(),TREE,()->false)) {
            throw new AssertionError("direct launch bypassed the file limit " + b.packs.size());
        } catch (IOException expected) {
            check(expected.getMessage().contains("4 GiB") && provider.openedStreams.isEmpty(),
                    "reject oversized selected volume before streaming");
        }
        Os.resetTestHooks();
    }

    private static void unknownAndCancelled(File root) throws Exception {
        FakeSaf provider = new FakeSaf(new File(root,"unknown"));
        File file = new File(root,"stream-source");
        Files.write(file.toPath(),new byte[280000]);
        provider.packFile("root.pfs",file,null,null);
        provider.pipes.add("root.pfs");
        try (GameDocuments probe = GameDocuments.forInspect(provider.context(),TREE,()->false)) {
            check(probe.pendingInspection().detail.contains("未知"), "unknown metadata is disclosed");
            eq(probe.packs.size(),0,"never copied silently");
        }
        File folder = new File(new File(provider.noBackupDir,"game-volumes"),GameDocuments.id(TREE.toString()));
        AtomicInteger polls = new AtomicInteger();
        try (GameDocuments ignored = GameDocuments.forInspect(provider.context(),TREE,
                ()-> !provider.openedStreams.isEmpty() && polls.incrementAndGet() >= 2,true)) {
            throw new AssertionError("cancel ignored " + ignored.names.size());
        } catch (InterruptedIOException expected) {
            check(folder.list()!=null && folder.list().length==0, "cancel removes partial file");
        }
        try (GameDocuments probe = GameDocuments.forInspect(provider.context(),TREE,()->false,true)) {
            check(probe.pendingInspection()==null && probe.packs.size()==1, "one-shot volume");
        }
        check(folder.list().length==0, "unknown source must not become a retained cache");
        try (GameDocuments probe = GameDocuments.forInspect(provider.context(),TREE,()->false)) {
            check(probe.pendingInspection()!=null, "unknown metadata requires a new check");
        }
    }
    private static void cacheIsolation(File root) throws Exception {
        FakeSaf provider = new FakeSaf(new File(root, "mirror-owner"));
        File input = new File(root, "original.pfs");
        Files.write(input.toPath(), new byte[1024]);
        provider.packFile("root.pfs", input);
        provider.pipes.add("root.pfs");
        provider.dir("root", "movie");
        provider.file("movie", "movie.ogv", new byte[65536], 65536L, 5L);
        String id = GameDocuments.id(TREE.toString());
        File store = new File(provider.context().getFilesDir(), "selenis/" + id);
        File save = new File(store, "save0001.dat");
        Files.createDirectories(store.toPath());
        Files.write(save.toPath(), new byte[]{1,2,3});
        File video;
        try (GameDocuments a = GameDocuments.forInspect(provider.context(), TREE, () -> false, true);
             GameDocuments b = new GameDocuments(provider.context(), TREE, () -> false)) {
            video = new File(b.directory, "movie/movie.ogv");
            check(a.packs.size() == 1 && video.length() == 65536, "prepare fixture mirrors");
        }
        File other = new File(provider.noBackupDir, "game-volumes/" + GameDocuments.id("other") + "/x");
        Files.createDirectories(other.toPath().getParent());
        Files.write(other.toPath(), new byte[]{7});
        File unknown = new File(video.getParentFile(), "untracked");
        Files.write(unknown.toPath(), new byte[]{8});
        File volumes = new File(provider.noBackupDir, "game-volumes/" + id);
        File partial = File.createTempFile(".volume-", ".partial", volumes);
        Files.write(partial.toPath(), new byte[17]);
        File unrelated = new File(volumes, ".volume-backup.partial");
        Files.write(unrelated.toPath(), new byte[23]);
        eq(SelenisHost.documentCacheBytes(provider.context(), TREE), 66577L, "include abandoned temp copy only");
        for (boolean playing : new boolean[]{true, false}) {
            SelenisPlayerActivity.StoreLease lease = SelenisPlayerActivity.reserveStore(store, playing, () -> false, 0);
            try {
                SelenisHost.clearDocumentCache(provider.context(), TREE);
                throw new AssertionError("active game/transfer allowed cleanup");
            } catch (IOException expected) {
                check(video.exists(), "protected game was touched");
            } finally { lease.close(); }
        }
        eq(SelenisHost.clearDocumentCache(provider.context(), TREE), 66577L, "explicit cache release");
        check(!partial.exists() && unrelated.exists(), "unexpected partial cache cleanup");
        check(!video.exists() && unknown.exists() && other.exists() && input.length() == 1024
                && save.length() == 3, "unrelated files must survive");
        eq(SelenisHost.documentCacheBytes(provider.context(), TREE), 0L, "released size");
        try (GameDocuments a = GameDocuments.forInspect(provider.context(), TREE, () -> false)) {
            check(a.pendingInspection() != null, "deleted volume should require reinspection");
        }
        try (GameDocuments a = GameDocuments.forInspect(provider.context(), TREE, () -> false, true);
             GameDocuments b = new GameDocuments(provider.context(), TREE, () -> false)) {
            check(a.packs.size() == 1 && b.packs.size() == 1 && video.length() == 65536,
                    "stale index skipped resource rebuild");
        }
        Files.delete(video.toPath());
        Files.createSymbolicLink(video.toPath(), save.toPath().toAbsolutePath());
        try {
            SelenisHost.clearDocumentCache(provider.context(), TREE);
            throw new AssertionError("cache alias accepted");
        } catch (IOException expected) {
            check(save.length() == 3 && Files.isSymbolicLink(video.toPath()), "cleanup followed alias");
        } finally { Files.delete(video.toPath()); }
    }

    private static void surfaceLifecycle() throws Exception {
        CountDownLatch provider = new CountDownLatch(1);
        SelenisPlayerActivity.SurfaceRequest old = new SelenisPlayerActivity.SurfaceRequest(null);
        AtomicBoolean attached = new AtomicBoolean();
        Thread owner = new Thread(()->{
            try { provider.await(); attached.set(old.claim()); }
            catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        });
        owner.start();
        boolean cancelled = old.claim();
        provider.countDown(); owner.join(2000L);
        check(cancelled && !owner.isAlive() && !attached.get(),"queued surface cancelled while provider blocked");
        SelenisPlayerActivity.SurfaceRequest next = new SelenisPlayerActivity.SurfaceRequest(null);
        check(next.claim() && !next.claim(), "claimed replacement needs the actual detach fence");
        for (int n=0;n<32;++n) {
            SelenisPlayerActivity.SurfaceRequest racing = new SelenisPlayerActivity.SurfaceRequest(null);
            Thread other = new Thread(() -> attached.set(racing.claim()));
            other.start(); boolean ui = racing.claim(); other.join(2000);
            check(!other.isAlive() && (ui != attached.get()), "exactly one side owns the callback");
        }
    }
}
