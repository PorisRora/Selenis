// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import com.tyranor.runtime.selenis.SelenisPlayerActivity;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.Set;

import static org.selenis.player.UiRound2Tests.*;

/** JVM-only save transfer tests. Document contents live in memory, never in a real game tree. */
final class SaveTransferTests {
    private SaveTransferTests() {}

    static void run(File root, File stage, File populated, SaveManager.SaveSummary batch) throws Exception {
        testDirectorySelection(root);
        File input = new File(root, "only-global");
        File store = new File(root, "global-target");
        File global = new File(input, "saveg.dat");
        File dest = new File(store, "save/saveg.dat");
        File owner = new File(store, SaveManager.OWNER_FILE);
        Files.createDirectories(input.toPath());
        byte[] original = bow("BOWG", 0);
        Files.write(global.toPath(), original);
        SaveManager.importOfficialSavesToIsolatedCore(store, stage,
                SaveManager.scanLocalFolderForOfficialSaves(input), Collections.emptySet(),
                f -> new FileInputStream(f.localFile));
        byte[] ownerBefore = Files.readAllBytes(owner.toPath());
        byte[] next = bow("BOWG", 1);
        Files.write(global.toPath(), next);
        SaveManager.SaveSummary source = SaveManager.scanLocalFolderForOfficialSaves(input);
        Set<String> names = source.conflictsWith(SaveManager.inspectIsolatedStore(store));
        eq(names, Collections.singleton("saveg.dat"), "global-only conflict");
        rejected(() -> SaveManager.importOfficialSavesToIsolatedCore(store, stage, source,
                Collections.emptySet(), f -> new FileInputStream(f.localFile)), "unapproved global overwrite");
        byte[] badZlib = next.clone();
        badZlib[badZlib.length - 1] ^= 1;
        byte[] badKind = next.clone();
        badKind[3] = 'S';
        for (byte[] changed : new byte[][] {new byte[0], Arrays.copyOf(next, 7),
                Arrays.copyOf(next, next.length - 1), Arrays.copyOf(next, next.length + 1), badKind, badZlib}) {
            rejected(() -> SaveManager.importOfficialSavesToIsolatedCore(store, stage, source, names,
                    f -> new ByteArrayInputStream(changed)), "short, oversized or corrupt replacement");
            check(Arrays.equals(original, Files.readAllBytes(dest.toPath())), "global bank unchanged");
            check(Arrays.equals(ownerBefore, Files.readAllBytes(owner.toPath())), "owner unchanged");
        }
        SaveManager.SaveSummary unknown = unknownLength(source);
        check(unknown.hasUnknownSizes() && !source.hasUnknownSizes(), "unknown length is not zero");
        rejected(() -> SaveManager.importOfficialSavesToIsolatedCore(store, stage, unknown, names,
                f -> new ByteArrayInputStream(Arrays.copyOf(next, next.length - 1))), "unknown-length truncated BOW");
        SaveManager.importOfficialSavesToIsolatedCore(store, stage, unknown, names,
                f -> new ByteArrayInputStream(next));
        check(Arrays.equals(next, Files.readAllBytes(dest.toPath())), "valid unknown-length compressed bank");
        rejected(() -> SaveManager.importOfficialSavesToIsolatedCore(store, stage, source, names,
                f -> new ByteArrayInputStream(next) {
                    @Override public int read(byte[] buffer, int offset, int length) { return 0; }
                }), "zero progress stream");
        check(Arrays.equals(next, Files.readAllBytes(dest.toPath())), "zero progress kept prior bank");
        Set<String> overlap = batch.conflictsWith(SaveManager.inspectIsolatedStore(store));
        String last = batch.files.get(batch.files.size() - 1).name;
        rejected(() -> SaveManager.importOfficialSavesToIsolatedCore(store, stage, batch, overlap,
                f -> f.name.equals(last) ? new ByteArrayInputStream(new byte[7]) : new FileInputStream(f.localFile)),
                "truncated last file aborts entire batch");
        eq(SaveManager.inspectIsolatedStore(store).totalFiles(), 1, "no earlier file was published");
        check(Arrays.equals(next, Files.readAllBytes(dest.toPath())), "batch did not overwrite old bank");
        check(Arrays.equals(ownerBefore, Files.readAllBytes(owner.toPath())), "owner still intact");
        testExport(root, populated);
        try (SelenisPlayerActivity.StoreLease active = SelenisPlayerActivity.reserveSaveTransfer(store)) {
            eq(active.directory(), store.getCanonicalFile(), "held lease");
            rejected(() -> SaveManager.importOfficialSavesToIsolatedCore(store, stage, source, names,
                    f -> { throw new AssertionError("opened while busy"); }), "no import after timeout");
        }
        SaveManager.importOfficialSavesToIsolatedCore(store, stage, source, names, f -> new FileInputStream(f.localFile));
        System.out.println("SAVE_TRANSFER_PASS short_read corrupt_zlib collision batch_abort export_failure busy_retry");
    }

    private static void testDirectorySelection(File root) throws Exception {
        File game = new File(root, "multiple-sources");
        Files.createDirectories(new File(game, "save").toPath());
        Files.createDirectories(new File(game, "savedata").toPath());
        byte[] system = bow("BOWX", 0);
        byte[] slot = bow("BOWS", 0);
        Files.write(new File(game, "system.dat").toPath(), system);
        String[] targets = {"", "savedata", "save", ""};
        String[] slots = {"", "savedata/save0003.dat", "save/save0002.dat", "save0001.dat"};
        for (int i = 0; i < targets.length; ++i) {
            if (i > 0) Files.write(new File(game, slots[i]).toPath(), slot);
            Context provider = com.tyranor.runtime.selenis.HostRound2Tests.saveTree(root, slot, system, i);
            SaveManager.SaveSummary saf = SaveManager.scanSafTreeForOfficialSaves(provider, Uri.parse("tree/root"));
            SaveManager.SaveSummary local = SaveManager.scanLocalFolderForOfficialSaves(game);
            for (SaveManager.SaveSummary summary : new SaveManager.SaveSummary[]{local, saf}) {
                eq(summary.sourceSubfolder, targets[i], "select one save folder");
                eq(summary.fromSubfolder(), i == 1 || i == 2, "shared-root label");
                eq(summary.slotCount, i == 0 ? 0 : 1, "slot count");
                eq(summary.systemCount, summary.fromSubfolder() ? 0 : 1, "never mix root and nested banks");
            }
            if (i == 1) {
                File target = new File(root, "unknown-length-saf");
                check(saf.hasUnknownSizes(), "null size from SAF survives scanning");
                SaveManager.importOfficialSavesToIsolated(provider, target, saf, Collections.emptySet());
                check(Arrays.equals(slot, Files.readAllBytes(new File(target, "save/save0003.dat").toPath())),
                        "unreported length accepted with intact compressed data");
            }
        }
    }

    private static SaveManager.SaveSummary unknownLength(SaveManager.SaveSummary source) throws IOException {
        SaveManager.DetectedFile f = source.files.get(0);
        byte[] prefix = Arrays.copyOf(Files.readAllBytes(f.localFile.toPath()), 16);
        return new SaveManager.SaveSummary(0, 1, 0, 0, 0, 0L, false, false, "",
                Collections.singletonList(new SaveManager.DetectedFile(f.name, f.kind, -1L, null, f.localFile, prefix)));
    }

    private static void testExport(File root, File store) throws Exception {
        File local = new File(root, "backup");
        Files.createDirectories(local.toPath());
        File previous = new File(local, "saveg.dat");
        byte[] keep = bow("BOWG", 777);
        Files.write(previous.toPath(), keep);
        rejected(() -> SaveManager.exportIsolatedSavesToLocalDir(store, local), "no local overwrite");
        check(Arrays.equals(keep, Files.readAllBytes(previous.toPath())), "local backup unchanged");
        check(Arrays.equals(local.list(), new String[]{"saveg.dat"}), "failed local export left no partial files");
        BackupProvider resolver = new BackupProvider();
        Context ctx = new Context() {
            @Override public File getNoBackupFilesDir() { return root; }
            @Override public ContentResolver getContentResolver() { return resolver; }
        };
        resolver.files.put("root/saveg.dat", keep.clone());
        for (String error : new String[]{"full", "silent", "close", "readback", "query"}) {
            resolver.error = error;
            rejected(() -> SaveManager.exportIsolatedSavesToSaf(ctx, store, resolver.tree), error);
            check(Arrays.equals(keep, resolver.files.get("root/saveg.dat")), "previous backup preserved: " + error);
            eq(resolver.files.size(), 1, "only old documents left after " + error);
        }
        resolver.error = "";
        SaveManager.TransferResult saved = SaveManager.exportIsolatedSavesToSaf(ctx, store, resolver.tree);
        check(!saved.subfolder.isEmpty(), "non-empty destination isolated");
        eq(saved.filesCopied, 9, "full SAF export");
        check(Arrays.equals(keep, resolver.files.get("root/saveg.dat")), "successful export preserved earlier bank");
        for (SaveManager.DetectedFile file : SaveManager.inspectIsolatedStore(store).files) {
            check(Arrays.equals(resolver.files.get("root/" + saved.subfolder + "/" + file.name),
                    Files.readAllBytes(file.localFile.toPath())), "byte-exact export " + file.name);
        }
        resolver.files.clear();
        eq(SaveManager.exportIsolatedSavesToSaf(ctx, store, resolver.tree).subfolder, "", "empty folder direct export");
        eq(resolver.files.size(), 9, "no duplicate or skipped documents");
    }

    private static final class BackupProvider extends ContentResolver {
        final Uri tree = Uri.parse("tree/root");
        final Map<String, byte[]> files = new LinkedHashMap<>();
        String error = "";

        @Override public Cursor query(Uri uri, String[] projection, String where, String[] args, String order) {
            if ("query".equals(error)) return null;
            String path = uri.toString();
            boolean children = path.contains("/children:");
            String id = children ? path.substring(path.indexOf("/children:") + 10) : DocumentsContract.getDocumentId(uri);
            return new Cursor() {
                boolean present = !children || files.keySet().stream().anyMatch(f -> f.startsWith(id + "/"));
                @Override public boolean moveToNext() { boolean result = present; present = false; return result; }
                @Override public String getString(int index) { return id.substring(id.lastIndexOf('/') + 1); }
                @Override public boolean isNull(int index) { return false; }
                @Override public long getLong(int index) { return 0; }
                @Override public void close() {}
            };
        }
        @Override public Uri createDocument(Uri parent, String mime, String name) {
            String id = DocumentsContract.getDocumentId(parent) + "/" + name;
            if (files.containsKey(id)) throw new AssertionError("created over old file");
            return DocumentsContract.buildDocumentUriUsingTree(tree, id);
        }
        @Override public boolean deleteDocument(Uri uri) {
            return files.remove(DocumentsContract.getDocumentId(uri)) != null;
        }
        @Override public InputStream openInputStream(Uri uri) {
            byte[] data = files.get(DocumentsContract.getDocumentId(uri));
            return new ByteArrayInputStream("readback".equals(error) ? Arrays.copyOf(data, 3) : data);
        }
        @Override public OutputStream openOutputStream(Uri uri, String mode) {
            String id = DocumentsContract.getDocumentId(uri);
            if (files.containsKey(id)) throw new AssertionError("opened previous backup");
            return new OutputStream() {
                final ByteArrayOutputStream written = new ByteArrayOutputStream();
                @Override public void write(int b) throws IOException {
                    if (written.size() == 5 && "full".equals(error)) throw new IOException("disk full");
                    if (written.size() == 5 && "silent".equals(error)) return;
                    written.write(b);
                }
                @Override public void close() throws IOException {
                    files.put(id, written.toByteArray());
                    if ("close".equals(error)) throw new IOException("close failed");
                }
            };
        }
        @Override public ParcelFileDescriptor openFileDescriptor(Uri uri, String mode) {
            throw new UnsupportedOperationException();
        }
    }
}
