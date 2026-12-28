// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import static org.selenis.player.SaveManager.*;

import java.io.ByteArrayOutputStream;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.Arrays;
import java.util.Base64;
import java.util.Collections;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.zip.DeflaterOutputStream;

/**
 * JVM + production JNI import contract. Arguments: absolute native library,
 * isolated fixture root. Only the three generated archives in source/ are read.
 * All writes are below a fresh test directory next to source/.
 */
public final class SaveTransferTest {
    private static final String SLOT = "save0001.dat";
    private static final String[] INPUT = {SLOT, "saveg.dat", "system.dat"};
    private static final byte[] PNG = Base64.getDecoder().decode(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=");
    private final Path work;
    private final Path stage;
    private final Path input;
    private final Path store;
    private int checks;

    private SaveTransferTest(Path run) {
        work = run;
        stage = run.resolve("stage");
        input = run.resolve("input");
        store = run.resolve("library");
    }

    private void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
        checks++;
    }

    @FunctionalInterface
    private interface Action {
        void run() throws IOException;
    }

    private void reject(String errorText, Action action) {
        try {
            action.run();
        } catch (IOException expected) {
            if (errorText != null && (expected.getMessage() == null
                    || !expected.getMessage().contains(errorText))) {
                throw new AssertionError("Unexpected rejection", expected);
            }
            checks++;
            return;
        }
        throw new AssertionError("Expected an IOException: " + errorText);
    }

    private static Map<String, String> snapshot(Path root) throws IOException {
        Map<String, String> contents = new TreeMap<>();
        Files.walkFileTree(root, new SimpleFileVisitor<Path>() {
            @Override public FileVisitResult preVisitDirectory(Path dir, BasicFileAttributes attr) {
                contents.put(root.relativize(dir).toString(), "directory");
                return FileVisitResult.CONTINUE;
            }
            @Override public FileVisitResult visitFile(Path file, BasicFileAttributes attr) throws IOException {
                if (!attr.isRegularFile()) throw new IOException("Unexpected test file: " + file);
                byte[] hash = SaveBackup.digest().digest(Files.readAllBytes(file));
                contents.put(root.relativize(file).toString(), Base64.getEncoder().encodeToString(hash));
                return FileVisitResult.CONTINUE;
            }
        });
        return contents;
    }

    private void unchangedAfterFailure(String errorText, Action action) throws IOException {
        Map<String, String> before = snapshot(store);
        reject(errorText, action);
        check(before.equals(snapshot(store)), "Failed import changed the destination");
        check(snapshot(stage).size() == 1, "Failed import left a staging batch");
    }

    private SaveSummary scan(Path dir) {
        SaveSummary summary = scanLocalFolderForOfficialSaves(dir.toFile());
        check(summary.issue == null && summary.hasAnySaves(), "Scan failed: " + summary.issue);
        return summary;
    }

    private SaveSummary inspect(Path dir) {
        SaveSummary summary = inspectIsolatedStore(dir.toFile());
        check(!summary.hasPendingJournal && !summary.manifestCorrupt, "Incomplete store " + dir);
        return summary;
    }

    private TransferResult commit(Path dest, SaveSummary source, Set<String> approved) throws IOException {
        return importOfficialSavesToIsolatedCore(dest.toFile(), stage.toFile(), source, approved,
                file -> new FileInputStream(file.localFile));
    }

    private void ordinaryImport() throws IOException {
        SaveSummary source = scan(input);
        check(!source.isBackup() && source.slotCount == 1 && source.systemCount == 2
                && source.totalFiles() == INPUT.length, "Ordinary source classification");
        TransferResult result = commit(store, source, Collections.emptySet());
        check(result.filesCopied == 3 && result.slotCount == 1 && result.totalBytes == source.totalBytes,
                "Initial transfer totals");
        SaveSummary target = inspect(store);
        check(target.totalFiles() == 3 && target.totalBytes == source.totalBytes, "Imported bytes");
        for (String name : INPUT) {
            check(Arrays.equals(Files.readAllBytes(input.resolve(name)),
                    Files.readAllBytes(store.resolve("save").resolve(name))), "Changed " + name);
        }
        check(snapshot(stage).size() == 1, "Successful import left a staging batch");
        Set<String> conflicts = source.conflictsWith(target);
        check(conflicts.equals(new HashSet<>(Arrays.asList(INPUT))), "Conflict names");
        unchangedAfterFailure("确认", () -> commit(store, source, Collections.emptySet()));
        unchangedAfterFailure("interrupted-source", () ->
                importOfficialSavesToIsolatedCore(store.toFile(), stage.toFile(), source, conflicts, file -> {
                    if ("system.dat".equals(file.name)) throw new IOException("interrupted-source");
                    return new FileInputStream(file.localFile);
                }));
        commit(store, source, conflicts);
        check(inspect(store).slotCount == 1, "Could not retry after aborted staging");
    }

    private void collisionChecks() throws IOException {
        Path folder = Files.createDirectory(work.resolve("case-source"));
        Files.copy(input.resolve(SLOT), folder.resolve("Save0001.dat"));
        SaveSummary upper = scan(folder);
        SaveSummary lower = inspect(store);
        check(upper.conflictError(lower) != null, "ASCII case collision was not detected");
        unchangedAfterFailure("大小写", () -> commit(store, upper, upper.conflictsWith(lower)));

        // Two aliases of the same name are tested in memory even on mounts
        // that cannot physically hold both names side by side.
        DetectedFile a = upper.files.get(0);
        DetectedFile b = new DetectedFile(SLOT, a.kind, a.size, null, a.localFile,
                Arrays.copyOf(Files.readAllBytes(a.localFile.toPath()), 16));
        SaveSummary duplicate = new SaveSummary(2, 0, 0, 0, 0, a.size * 2, false, false,
                "", Arrays.asList(a, b));
        check(duplicate.conflictError(null) != null, "Batch case collision accepted");
        Set<String> paths = new HashSet<>(Arrays.asList("save/" + SLOT, "save/Save0001.dat"));
        reject(null, () -> encodeIsolatedManifest(Collections.singleton("save"), paths));
    }

    private void thumbnailChecks() throws IOException {
        Path folder = Files.createDirectory(work.resolve("pictures"));
        Files.copy(input.resolve(SLOT), folder.resolve(SLOT));
        Files.copy(input.resolve(SLOT), folder.resolve("save0001_l.dat"));
        Files.write(folder.resolve("save0001.PNG"), PNG);
        Files.write(folder.resolve("save0001_l.png"), PNG);
        SaveSummary withPictures = scan(folder);
        check(withPictures.slotCount == 2 && withPictures.thumbnailCount == 2
                && withPictures.totalFiles() == 4, "Shared picture counted twice");
        check(withPictures.totalBytes == 2 * (Files.size(input.resolve(SLOT)) + PNG.length),
                "Duplicate thumbnail byte charge");
        commit(store, withPictures, withPictures.conflictsWith(inspect(store)));
        SaveSummary plain = scan(input);
        SaveSummary existing = inspect(store);
        Set<String> stale = plain.stalePictures(existing);
        check(stale.equals(Collections.singleton("save0001.PNG")), "Stale thumbnail set " + stale);
        Set<String> approved = plain.conflictsWith(existing);
        Set<String> partial = new HashSet<>(approved);
        partial.removeAll(stale);
        unchangedAfterFailure("确认", () -> commit(store, plain, partial));
        commit(store, plain, approved);
        check(!Files.exists(store.resolve("save/save0001.PNG")), "Old screenshot survived overwrite");
        check(Arrays.equals(PNG, Files.readAllBytes(store.resolve("save/save0001_l.png"))),
                "The second slot lost its main thumbnail");
        check(inspect(store).slotCount == 2, "Unselected slot removed");
    }

    // Correct length and zlib wrapper, but no root frame. Header-only
    // checks would let this replace an otherwise usable global bank.
    private static byte[] badArchive(String magic) throws IOException {
        ByteArrayOutputStream stream = new ByteArrayOutputStream();
        stream.write(magic.getBytes(java.nio.charset.StandardCharsets.US_ASCII));
        stream.write(ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putInt(1003).putInt(8).array());
        try (DeflaterOutputStream compressed = new DeflaterOutputStream(stream)) {
            compressed.write(new byte[8]);
        }
        return stream.toByteArray();
    }

    private void invalidArchiveChecks() throws IOException {
        String[] magics = {"BOWS", "BOWG", "BOWX"};
        for (int i = 0; i < INPUT.length; ++i) {
            Path dir = Files.createDirectory(work.resolve("bad-" + magics[i]));
            String name = INPUT[i];
            Files.write(dir.resolve(name), badArchive(magics[i]));
            SaveSummary candidate = scan(dir);
            Set<String> approved = candidate.conflictsWith(inspect(store));
            unchangedAfterFailure(name, () -> commit(store, candidate, approved));
        }
    }

    // { [true] = permanent(false) } uses an opaque game-owned binding.
    // It is valid inside an indexed backup but never inferred as a plain table.
    private static byte[] permanentTable() {
        ByteBuffer wire = ByteBuffer.allocate(76).order(ByteOrder.LITTLE_ENDIAN);
        for (int n : new int[]{
                1, 1, 5, 0, 0, 0,
                1, 2, 1, 1,
                1, 3, 101, 1, 4, 1, 0,
                0, 0
        }) wire.putInt(n);
        return wire.array();
    }

    private void addPrivateFiles() throws IOException {
        Map<String, byte[]> custom = new TreeMap<>();
        byte[] progress = new byte[49];
        Arrays.fill(progress, (byte) 31);
        custom.put("save/routes/白/flags.dat", new byte[]{9, 2, 6});
        custom.put("save/progress.bin", progress);
        custom.put("save/empty.dat", new byte[0]);
        custom.put("save/callbacks.dat", permanentTable());
        custom.put("save/selenis-member-0.bin", new byte[]{1});
        custom.put("save/" + SaveBackup.INDEX, new byte[]{2});
        Path marker = store.resolve(OWNER_FILE);
        IsolatedManifest owner = readIsolatedManifest(marker.toFile());
        for (Map.Entry<String, byte[]> item : custom.entrySet()) {
            Path target = store.resolve(item.getKey());
            Files.createDirectories(target.getParent());
            Files.write(target, item.getValue());
            owner.files.add(item.getKey());
        }
        Files.write(marker, encodeIsolatedManifest(owner.directories, owner.files));
        check(inspect(store).plutoCount == 1, "Backed-up script table classification");
        Path plain = Files.createDirectory(work.resolve("plain-callback"));
        Files.copy(input.resolve(SLOT), plain.resolve(SLOT));
        Files.write(plain.resolve("callbacks.dat"), permanentTable());
        SaveSummary candidate = scan(plain);
        Set<String> approved = candidate.conflictsWith(inspect(store));
        unchangedAfterFailure("callbacks.dat", () -> commit(store, candidate, approved));
    }

    private void backupChecks() throws IOException {
        Path backup = work.resolve("backup");
        SaveSummary current = inspect(store);
        TransferResult result = exportIsolatedSavesToLocalDir(store.toFile(), backup.toFile());
        check(result.filesCopied == current.totalFiles() && result.totalBytes == current.totalBytes,
                "Backup does not cover the complete manifest");
        SaveSummary batch = scan(backup);
        check(batch.isBackup() && batch.totalFiles() == current.totalFiles() && batch.otherCount >= 4,
                "Private backup was interpreted as an ordinary directory");
        Path restored = work.resolve("restored");
        commit(restored, batch, Collections.emptySet());
        check(inspect(restored).totalFiles() == current.totalFiles(), "Restored file count");
        check(snapshot(restored).equals(snapshot(store)), "Round trip changed owner, paths or bytes");

        // Keep both the size and the entire scanned prefix, so the rejection
        // must come from the backup digest rather than the cheap header check.
        Path progress = backup.resolve("progress.bin");
        byte[] changed = Files.readAllBytes(progress);
        changed[changed.length - 1] ^= 1;
        Files.write(progress, changed);
        Set<String> approved = batch.conflictsWith(current);
        unchangedAfterFailure("progress.bin", () -> commit(store, batch, approved));

        Path interrupted = Files.createDirectory(work.resolve("interrupted"));
        Files.createFile(interrupted.resolve(SaveBackup.INDEX));
        Files.copy(input.resolve(SLOT), interrupted.resolve(SLOT));
        SaveSummary incomplete = scanLocalFolderForOfficialSaves(interrupted.toFile());
        check(incomplete.issue != null && !incomplete.hasAnySaves(),
                "An interrupted backup was offered as a single ordinary slot");

        Path collision = Files.createDirectory(work.resolve("prior-backup"));
        Files.write(collision.resolve(SLOT), new byte[]{97});
        Map<String, String> before = snapshot(collision);
        reject(null, () -> exportIsolatedSavesToLocalDir(store.toFile(), collision.toFile()));
        check(before.equals(snapshot(collision)), "Failed export damaged a previous backup");
    }

    private static void removeRun(Path parent, Path run) throws IOException {
        if (!parent.equals(run.getParent()) || !run.getFileName().toString().startsWith("transfer-jvm-")
                || !Files.isDirectory(run, LinkOption.NOFOLLOW_LINKS) || !run.equals(run.toRealPath())) {
            throw new IOException("Refusing to clean an unrecognized run directory");
        }
        Files.walkFileTree(run, new SimpleFileVisitor<Path>() {
            @Override public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) throws IOException {
                Files.delete(file);
                return FileVisitResult.CONTINUE;
            }
            @Override public FileVisitResult postVisitDirectory(Path dir, IOException error) throws IOException {
                if (error != null) throw error;
                Files.delete(dir);
                return FileVisitResult.CONTINUE;
            }
        });
    }

    public static void main(String[] args) throws IOException {
        if (args.length != 2 || !Paths.get(args[0]).isAbsolute()) {
            throw new IllegalArgumentException("Expected absolute JNI library path and isolated fixture root");
        }
        Path parent = Paths.get(args[1]).toRealPath();
        Path source = parent.resolve("source");
        if (!Files.isDirectory(source, LinkOption.NOFOLLOW_LINKS)) throw new IOException("Missing fixtures");
        System.load(args[0]);
        Path run = Files.createTempDirectory(parent, "transfer-jvm-");
        SaveTransferTest test = new SaveTransferTest(run);
        try {
            Files.createDirectory(test.input);
            for (String name : INPUT) {
                Path archive = source.resolve(name);
                if (!Files.isRegularFile(archive, LinkOption.NOFOLLOW_LINKS)) throw new IOException(name);
                Files.copy(archive, test.input.resolve(name));
            }
            test.ordinaryImport();
            test.collisionChecks();
            test.thumbnailChecks();
            test.invalidArchiveChecks();
            test.addPrivateFiles();
            test.backupChecks();
            for (String name : INPUT) {
                test.check(Arrays.equals(Files.readAllBytes(source.resolve(name)),
                        Files.readAllBytes(test.input.resolve(name))), "Source changed: " + name);
            }
        } finally {
            removeRun(parent, run);
        }
        System.out.println("SaveTransferTest PASS assertions=" + test.checks);
    }
}
