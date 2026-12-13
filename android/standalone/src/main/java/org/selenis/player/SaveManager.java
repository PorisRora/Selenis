// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.Manifest;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.Settings;
import com.tyranor.runtime.selenis.SelenisPlayerActivity;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.zip.DataFormatException;
import java.util.zip.Inflater;

/**
 * Save-mode coordinator and manual official/isolated save transfer engine.
 *
 * Strictly matches Selenis C++ IsolatedFileStore binary manifest format
 * (".selenis-isolated-owner" + 0-byte ".selenis-isolated-lock") and native save
 * recognition rules (BOWS slots, BOWG saveg.dat, BOWX system.dat, Pluto tables,
 * and paired PNG/JPEG slot thumbnails).
 *
 * Mode switching NEVER deletes saves from either store. All imports and exports
 * under isolated mode are strictly user-initiated and explicitly confirmed.
 */
final class SaveManager {
    static final int MODE_ISOLATED = 0;
    static final int MODE_OFFICIAL = 1;

    static final String OWNER_FILE = ".selenis-isolated-owner";
    static final String LOCK_FILE = ".selenis-isolated-lock";
    static final String METADATA_PREFIX = ".selenis-isolated-";
    static final String SAVE_SUBDIR = "save";
    static final byte[] OWNER_HEADER = "Selenis isolated store\n1\n".getBytes(StandardCharsets.UTF_8);

    static final long MAX_FILE_BYTES = 64L * 1024L * 1024L;
    static final long MAX_TOTAL_BYTES = 64L * 1024L * 1024L;
    static final int MAX_FILES = 4096;

    private static final byte[] MAGIC_BOWS = {'B', 'O', 'W', 'S'};
    private static final byte[] MAGIC_BOWG = {'B', 'O', 'W', 'G'};
    private static final byte[] MAGIC_BOWX = {'B', 'O', 'W', 'X'};
    private static final byte[] MAGIC_PLUTO_PREFIX = {1, 0, 0, 0};
    private static final byte[] MAGIC_PLUTO_TABLE_64 = {5, 0, 0, 0, 0, 0, 0, 0};
    private static final byte[] MAGIC_PLUTO_TABLE_32 = {5, 0, 0, 0};
    private static final byte[] MAGIC_PNG = {(byte) 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    private static final byte[] MAGIC_JPG = {(byte) 0xFF, (byte) 0xD8, (byte) 0xFF};

    private static final Set<String> RESERVED_DEVICE_NAMES = new HashSet<>(Arrays.asList(
            "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "CLOCK$"
    ));

    /** Unsigned UTF-8 byte comparator matching C++ std::set<std::string> lexicographical order. */
    static final Comparator<String> UTF8_BYTE_ORDER = (a, b) -> {
        byte[] ba = a.getBytes(StandardCharsets.UTF_8);
        byte[] bb = b.getBytes(StandardCharsets.UTF_8);
        int len = Math.min(ba.length, bb.length);
        for (int i = 0; i < len; i++) {
            int diff = (ba[i] & 0xFF) - (bb[i] & 0xFF);
            if (diff != 0) return diff;
        }
        return Integer.compare(ba.length, bb.length);
    };

    enum FileKind {
        BOWS_SLOT,
        BOWG_GLOBAL,
        BOWX_SYSTEM,
        PLUTO_TABLE,
        THUMBNAIL,
        OTHER_SAVE
    }

    static final class DetectedFile {
        final String name;
        final FileKind kind;
        final long size;
        final Uri safUri;
        final File localFile;
        private final byte[] prefix;

        DetectedFile(String name, FileKind kind, long size, Uri safUri, File localFile, byte[] prefix) {
            this.name = name;
            this.kind = kind;
            this.size = size;
            this.safUri = safUri;
            this.localFile = localFile;
            this.prefix = prefix.clone();
        }

        DetectedFile(CandidateItem item, FileKind kind, byte[] prefix) {
            this(item.name, kind, item.size, item.safUri, item.localFile, prefix);
        }
    }

    static final class SaveSummary {
        final int slotCount;
        final int systemCount;
        final int plutoCount;
        final int thumbnailCount;
        final int otherCount;
        final long totalBytes;
        final boolean hasPendingJournal;
        final boolean manifestCorrupt;
        final String sourceSubfolder;
        final List<DetectedFile> files;

        SaveSummary(int slotCount, int systemCount, int plutoCount, int thumbnailCount, int otherCount,
                    long totalBytes, boolean hasPendingJournal, boolean manifestCorrupt,
                    String sourceSubfolder, List<DetectedFile> files) {
            this.slotCount = slotCount;
            this.systemCount = systemCount;
            this.plutoCount = plutoCount;
            this.thumbnailCount = thumbnailCount;
            this.otherCount = otherCount;
            this.totalBytes = totalBytes;
            this.hasPendingJournal = hasPendingJournal;
            this.manifestCorrupt = manifestCorrupt;
            this.sourceSubfolder = sourceSubfolder;
            this.files = Collections.unmodifiableList(new ArrayList<>(files));
        }

        static SaveSummary empty() {
            return new SaveSummary(0, 0, 0, 0, 0, 0L, false, false, "", Collections.emptyList());
        }

        int totalFiles() {
            return files.size();
        }

        boolean hasAnySaves() {
            return !files.isEmpty();
        }

        boolean hasSlotSaves() {
            return slotCount > 0;
        }

        boolean fromSubfolder() {
            return hasAnySaves() && sourceSubfolder != null && !sourceSubfolder.isEmpty();
        }

        boolean hasUnknownSizes() {
            for (DetectedFile file : files) if (file.size < 0) return true;
            return false;
        }

        /** A global bank or a saved Lua table can be the only record of progress. */
        Set<String> conflictsWith(SaveSummary existing) {
            if (existing == null || !existing.hasAnySaves()) return Collections.emptySet();
            Set<String> local = new HashSet<>();
            for (DetectedFile file : existing.files) local.add(file.name);
            Set<String> conflicts = new TreeSet<>(UTF8_BYTE_ORDER);
            for (DetectedFile file : files) {
                if (local.contains(file.name)) conflicts.add(file.name);
            }
            return Collections.unmodifiableSet(conflicts);
        }

        String shortBadge() {
            if (slotCount > 0) return slotCount + " 个槽位 · 共 " + files.size() + " 文件";
            if (!files.isEmpty()) return "0 个槽位 · " + files.size() + " 个系统文件";
            return "无存档";
        }
    }

    static final class IsolatedManifest {
        final TreeSet<String> directories = new TreeSet<>(UTF8_BYTE_ORDER);
        final TreeSet<String> files = new TreeSet<>(UTF8_BYTE_ORDER);
    }

    static final class TransferResult {
        final int filesCopied;
        final int slotCount;
        final long totalBytes;
        final String subfolder;

        TransferResult(int filesCopied, int slotCount, long totalBytes) {
            this(filesCopied, slotCount, totalBytes, "");
        }

        TransferResult(int filesCopied, int slotCount, long totalBytes, String subfolder) {
            this.filesCopied = filesCopied;
            this.slotCount = slotCount;
            this.totalBytes = totalBytes;
            this.subfolder = subfolder;
        }
    }

    interface StreamOpener {
        InputStream open(DetectedFile file) throws IOException;
    }

    private SaveManager() {}

    static boolean hasAllFilesAccess(Context context) {
        if (context == null) return false;
        if (Build.VERSION.SDK_INT >= 30) {
            return Environment.isExternalStorageManager();
        }
        return context.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
    }

    static Intent buildAllFilesAccessIntent(Context context) {
        if (Build.VERSION.SDK_INT >= 30) {
            Intent perApp = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
            perApp.setData(Uri.parse("package:" + context.getPackageName()));
            if (perApp.resolveActivity(context.getPackageManager()) != null) {
                return perApp;
            }
            return new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
        }
        Intent details = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS);
        details.setData(Uri.parse("package:" + context.getPackageName()));
        return details;
    }

    /**
     * Resolve a local external-storage SAF tree URI to a canonical real directory path
     * (never a symlinked /sdcard path, because native IsolatedFileStore traverses with O_NOFOLLOW).
     */
    static File resolveLocalDirectory(Uri treeUri) {
        if (treeUri == null) return null;
        if (!"com.android.externalstorage.documents".equals(treeUri.getAuthority())) {
            return null;
        }
        String docId;
        try {
            docId = DocumentsContract.getTreeDocumentId(treeUri);
        } catch (IllegalArgumentException error) {
            LauncherWarning.SAVE_TREE.report(error);
            return null;
        }
        return resolveExternalDocumentId(docId, primaryStorageCanonicalRoot());
    }

    static File primaryStorageCanonicalRoot() {
        try {
            File ext = Environment.getExternalStorageDirectory();
            return ext != null ? ext.getCanonicalFile() : null;
        } catch (IOException | RuntimeException error) {
            LauncherWarning.SAVE_ROOT.report(error);
            return null;
        }
    }

    static File resolveExternalDocumentId(String docId, File primaryRoot) {
        if (docId == null || docId.isEmpty()) return null;
        int colon = docId.indexOf(':');
        if (colon <= 0) return null;
        String volume = docId.substring(0, colon);
        String rel = docId.substring(colon + 1);
        if (rel.isEmpty() || "/".equals(rel)) {
            // SaveDataPath::from_host rejects selecting a whole storage volume root.
            return null;
        }
        String normalizedRel = rel.replace('\\', '/');
        for (String seg : normalizedRel.split("/")) {
            if ("..".equals(seg) || ".".equals(seg)) return null;
        }
        try {
            File base;
            if ("primary".equalsIgnoreCase(volume)) {
                if (primaryRoot == null) return null;
                base = primaryRoot.getCanonicalFile();
            } else {
                if (volume.indexOf('/') >= 0 || volume.indexOf('\\') >= 0 || "..".equals(volume)) return null;
                File candidateBase = new File("/storage", volume);
                if (!candidateBase.isDirectory()) return null;
                base = candidateBase.getCanonicalFile();
            }
            File target = new File(base, normalizedRel).getCanonicalFile();
            String basePath = base.getPath();
            String targetPath = target.getPath();
            if (!targetPath.startsWith(basePath + File.separator)) return null;
            if (targetPath.length() > 1024 || targetPath.getBytes(StandardCharsets.UTF_8).length > 1024) {
                return null;
            }
            if (!isValidIsolatedKey(target.getName())) return null;
            return target.isDirectory() ? target : null;
        } catch (IOException | RuntimeException error) {
            LauncherWarning.SAVE_DIRECTORY.report(error);
            return null;
        }
    }

    static File isolatedStoreDir(Context context, String treeUriString) {
        return new File(new File(context.getFilesDir(), "selenis"), LauncherActivity.sha256Hex(treeUriString));
    }

    /** Exact key admissibility parity with C++ resource_key() + IsolatedFileStore::key(). */
    static boolean isValidIsolatedKey(String path) {
        if (path == null || path.isEmpty()) return false;
        byte[] utf8 = path.getBytes(StandardCharsets.UTF_8);
        if (utf8.length == 0 || utf8.length > 1024) return false;
        for (byte raw : utf8) {
            int ch = raw & 0xFF;
            if (ch < 32 || ch == 127 || ch == ':' || ch == '\\') return false;
        }
        int begin = 0;
        int depth = 0;
        while (begin < path.length()) {
            int slash = path.indexOf('/', begin);
            String part = slash < 0 ? path.substring(begin) : path.substring(begin, slash);
            if (part.isEmpty() || ".".equals(part) || "..".equals(part)) return false;
            if (++depth > 32) return false;
            byte[] partBytes = part.getBytes(StandardCharsets.UTF_8);
            if (partBytes.length > 240) return false;
            if (part.toLowerCase(Locale.ROOT).startsWith(METADATA_PREFIX)) return false;
            char last = part.charAt(part.length() - 1);
            if (last == '.' || last == ' ') return false;
            for (int i = 0; i < part.length(); i++) {
                char c = part.charAt(i);
                if (c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') return false;
            }
            int dot = part.indexOf('.');
            String base = dot >= 0 ? part.substring(0, dot) : part;
            while (!base.isEmpty()) {
                char tail = base.charAt(base.length() - 1);
                if (tail == ' ' || tail == '.') base = base.substring(0, base.length() - 1);
                else break;
            }
            String upper = base.toUpperCase(Locale.ROOT);
            if (RESERVED_DEVICE_NAMES.contains(upper)) return false;
            if (upper.startsWith("COM") || upper.startsWith("LPT")) {
                String suffix = upper.substring(3);
                if (suffix.length() == 1) {
                    char s = suffix.charAt(0);
                    if ((s >= '0' && s <= '9') || s == '\u00B9' || s == '\u00B2' || s == '\u00B3') {
                        return false;
                    }
                }
            }
            if (slash < 0) break;
            begin = slash + 1;
            if (begin == path.length()) return false;
        }
        return true;
    }

    static boolean isPlutoNativeSavedTableHeader(byte[] header, int len, long fileSize) {
        if (header == null || len < 12 || fileSize < 32L) return false;
        if (!matchesPrefix(header, len, 0, MAGIC_PLUTO_PREFIX)) return false;
        if (len >= 16 && matchesPrefix(header, len, 8, MAGIC_PLUTO_TABLE_64)) return true;
        return matchesPrefix(header, len, 8, MAGIC_PLUTO_TABLE_32);
    }

    private static boolean matchesPrefix(byte[] data, int len, int offset, byte[] expected) {
        if (data == null || offset < 0 || len < offset + expected.length) return false;
        for (int i = 0; i < expected.length; i++) {
            if (data[offset + i] != expected[i]) return false;
        }
        return true;
    }

    /** Inspect the app's private isolated save store (<storeDir>/save/). Read-only. */
    static SaveSummary inspectIsolatedStore(File storeDir) {
        if (storeDir == null || !storeDir.isDirectory()) {
            return SaveSummary.empty();
        }
        boolean pendingJournal = hasPendingJournalFiles(storeDir);
        boolean manifestCorrupt = false;
        File ownerFile = new File(storeDir, OWNER_FILE);
        if (ownerFile.isFile()) {
            try {
                readIsolatedManifest(ownerFile);
            } catch (IOException error) {
                manifestCorrupt = true;
            }
        }
        File saveDir = new File(storeDir, SAVE_SUBDIR);
        if (!saveDir.isDirectory()) {
            return new SaveSummary(0, 0, 0, 0, 0, 0L, pendingJournal, manifestCorrupt, "", Collections.emptyList());
        }
        File[] entries = saveDir.listFiles();
        if (entries == null || entries.length == 0) {
            return new SaveSummary(0, 0, 0, 0, 0, 0L, pendingJournal, manifestCorrupt, "", Collections.emptyList());
        }
        Arrays.sort(entries, (a, b) -> UTF8_BYTE_ORDER.compare(a.getName(), b.getName()));
        List<DetectedFile> detected = new ArrayList<>();
        int slots = 0, sys = 0, pluto = 0, thumbs = 0, others = 0;
        long totalBytes = 0L;
        for (File f : entries) {
            if (!f.isFile()) continue;
            String name = f.getName();
            if (name.toLowerCase(Locale.ROOT).startsWith(METADATA_PREFIX)) continue;
            long len = f.length();
            byte[] header = readFileHeader(f, 16);
            FileKind kind = classifyIsolatedFile(name, header, header.length, len);
            switch (kind) {
                case BOWS_SLOT: slots++; break;
                case BOWG_GLOBAL:
                case BOWX_SYSTEM: sys++; break;
                case PLUTO_TABLE: pluto++; break;
                case THUMBNAIL: thumbs++; break;
                default: others++; break;
            }
            totalBytes += len;
            detected.add(new DetectedFile(name, kind, len, null, f, header));
        }
        return new SaveSummary(slots, sys, pluto, thumbs, others, totalBytes,
                pendingJournal, manifestCorrupt, SAVE_SUBDIR, detected);
    }

    private static FileKind classifyIsolatedFile(String name, byte[] header, int hLen, long size) {
        String lower = name.toLowerCase(Locale.ROOT);
        if (lower.endsWith(".dat")) {
            if (matchesPrefix(header, hLen, 0, MAGIC_BOWS)) return FileKind.BOWS_SLOT;
            if ("saveg.dat".equals(name) && matchesPrefix(header, hLen, 0, MAGIC_BOWG)) return FileKind.BOWG_GLOBAL;
            if ("system.dat".equals(name) && matchesPrefix(header, hLen, 0, MAGIC_BOWX)) return FileKind.BOWX_SYSTEM;
            if (isPlutoNativeSavedTableHeader(header, hLen, size)) return FileKind.PLUTO_TABLE;
            return FileKind.OTHER_SAVE;
        }
        if ((lower.endsWith(".png") && matchesPrefix(header, hLen, 0, MAGIC_PNG))
                || ((lower.endsWith(".jpg") || lower.endsWith(".jpeg")) && matchesPrefix(header, hLen, 0, MAGIC_JPG))) {
            return FileKind.THUMBNAIL;
        }
        return FileKind.OTHER_SAVE;
    }

    // Choose one complete import source, never merge banks from different folders.
    // A newly written system.dat at the root must not hide a child folder's slots.
    static SaveSummary scanLocalFolderForOfficialSaves(File folder) {
        if (folder == null || !folder.isDirectory()) return SaveSummary.empty();
        SaveSummary fallback = scanLocalDirExact(folder, "");
        if (fallback.hasSlotSaves()) return fallback;
        for (String sub : new String[]{"save", "savedata"}) {
            File child = new File(folder, sub);
            if (child.isDirectory()) {
                SaveSummary subScan = scanLocalDirExact(child, sub);
                if (subScan.hasSlotSaves()) return subScan;
                if (!fallback.hasAnySaves()) fallback = subScan;
            }
        }
        return fallback;
    }

    private static SaveSummary scanLocalDirExact(File folder, String subLabel) {
        File[] entries = folder.listFiles();
        if (entries == null || entries.length == 0) return SaveSummary.empty();
        List<CandidateItem> candidates = new ArrayList<>();
        for (File f : entries) {
            if (!f.isFile()) continue;
            String name = f.getName();
            if (!isCandidateOfficialName(name)) continue;
            candidates.add(new CandidateItem(name, f.length(), null, f));
        }
        return classifyOfficialCandidates(candidates, subLabel, (item, maxBytes) -> readFileHeader(item.localFile, maxBytes));
    }

    /** Same single-directory priority as the local scanner, independent of the shared write path. */
    static SaveSummary scanSafTreeForOfficialSaves(Context context, Uri treeUri) {
        if (context == null || treeUri == null) return SaveSummary.empty();
        ContentResolver resolver = context.getContentResolver();
        String rootDocId;
        try {
            rootDocId = DocumentsContract.getTreeDocumentId(treeUri);
        } catch (IllegalArgumentException error) {
            LauncherWarning.SAVE_SCAN.report(error);
            return SaveSummary.empty();
        }
        Map<String, String> childDirs = new LinkedHashMap<>();
        SaveSummary fallback = scanSafDirExact(resolver, treeUri, rootDocId, "", childDirs);
        if (fallback.hasSlotSaves()) return fallback;
        for (String sub : new String[]{"save", "savedata"}) {
            String subDocId = childDirs.get(sub);
            if (subDocId != null) {
                SaveSummary subScan = scanSafDirExact(resolver, treeUri, subDocId, sub, null);
                if (subScan.hasSlotSaves()) return subScan;
                if (!fallback.hasAnySaves()) fallback = subScan;
            }
        }
        return fallback;
    }

    private static SaveSummary scanSafDirExact(ContentResolver resolver, Uri treeUri, String parentDocId,
                                               String subLabel, Map<String, String> outChildDirs) {
        Uri childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, parentDocId);
        String[] cols = {
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_MIME_TYPE,
                DocumentsContract.Document.COLUMN_SIZE
        };
        List<CandidateItem> candidates = new ArrayList<>();
        try (Cursor c = resolver.query(childrenUri, cols, null, null, null)) {
            if (c == null) return SaveSummary.empty();
            while (c.moveToNext()) {
                String docId = c.getString(0);
                String name = c.getString(1);
                String mime = c.getString(2);
                long size = c.isNull(3) ? -1L : c.getLong(3);
                if (docId == null || name == null || name.isEmpty()) continue;
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                    if (outChildDirs != null) {
                        String lower = name.toLowerCase(Locale.ROOT);
                        if ("save".equals(lower) || "savedata".equals(lower)) {
                            outChildDirs.putIfAbsent(lower, docId);
                        }
                    }
                    continue;
                }
                if (!isCandidateOfficialName(name)) continue;
                Uri docUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, docId);
                candidates.add(new CandidateItem(name, size, docUri, null));
            }
        } catch (RuntimeException error) {
            LauncherWarning.SAVE_QUERY.report(error);
            return SaveSummary.empty();
        }
        return classifyOfficialCandidates(candidates, subLabel, (item, maxBytes) -> readUriHeader(resolver, item.safUri, maxBytes));
    }

    private static boolean isCandidateOfficialName(String name) {
        if (name == null || name.isEmpty() || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0) return false;
        if (!isValidIsolatedKey(SAVE_SUBDIR + "/" + name)) return false;
        String lower = name.toLowerCase(Locale.ROOT);
        return lower.endsWith(".dat") || lower.endsWith(".png")
                || lower.endsWith(".jpg") || lower.endsWith(".jpeg");
    }

    private static final class CandidateItem {
        final String name;
        final long size;
        final Uri safUri;
        final File localFile;

        CandidateItem(String name, long size, Uri safUri, File localFile) {
            this.name = name;
            this.size = size;
            this.safUri = safUri;
            this.localFile = localFile;
        }
    }

    private interface HeaderReader {
        byte[] readHeader(CandidateItem item, int maxBytes);
    }

    /** Exact parity with C++ IsolatedFileStore::refresh_shared_saves (isolated_file_store.cpp:645-692). */
    private static SaveSummary classifyOfficialCandidates(List<CandidateItem> candidates,
                                                          String subLabel,
                                                          HeaderReader reader) {
        if (candidates.isEmpty()) return SaveSummary.empty();
        Map<String, CandidateItem> byName = new HashMap<>(candidates.size() * 2);
        List<CandidateItem> datCandidates = new ArrayList<>();
        for (CandidateItem item : candidates) {
            byName.put(item.name, item);
            if (item.name.endsWith(".dat")) {
                datCandidates.add(item);
            }
        }
        Collections.sort(datCandidates, (a, b) -> UTF8_BYTE_ORDER.compare(a.name, b.name));

        Map<String, DetectedFile> accepted = new LinkedHashMap<>();
        Set<String> slotStems = new HashSet<>();
        List<CandidateItem> remainingDats = new ArrayList<>();
        int slots = 0, sys = 0, pluto = 0, thumbs = 0;
        long totalBytes = 0L;
        boolean foundBow = false;

        // Pass 1: BOWS slots, BOWG saveg.dat, BOWX system.dat
        for (CandidateItem item : datCandidates) {
            if (item.size > MAX_FILE_BYTES) continue;
            byte[] header = reader.readHeader(item, 16);
            if (matchesPrefix(header, header.length, 0, MAGIC_BOWS)) {
                foundBow = true;
                slots++;
                slotStems.add(item.name.substring(0, item.name.length() - 4));
                long sz = Math.max(0L, item.size);
                totalBytes += sz;
                accepted.put(item.name, new DetectedFile(item, FileKind.BOWS_SLOT, header));
            } else if ("saveg.dat".equals(item.name) && matchesPrefix(header, header.length, 0, MAGIC_BOWG)) {
                foundBow = true;
                sys++;
                long sz = Math.max(0L, item.size);
                totalBytes += sz;
                accepted.put(item.name, new DetectedFile(item, FileKind.BOWG_GLOBAL, header));
            } else if ("system.dat".equals(item.name) && matchesPrefix(header, header.length, 0, MAGIC_BOWX)) {
                foundBow = true;
                sys++;
                long sz = Math.max(0L, item.size);
                totalBytes += sz;
                accepted.put(item.name, new DetectedFile(item, FileKind.BOWX_SYSTEM, header));
            } else {
                remainingDats.add(item);
            }
        }

        // Pass 2: Pluto saved tables beside a recognized BOW archive (e.g. conf.dat, global.dat)
        if (foundBow) {
            for (CandidateItem item : remainingDats) {
                if ("saveg.dat".equals(item.name) || "system.dat".equals(item.name)) continue;
                if (item.size >= 0 && item.size < 32L) continue;
                if (item.size > MAX_FILE_BYTES) continue;
                int probeLen = item.size < 0 ? 32 : 16;
                byte[] header = reader.readHeader(item, probeLen);
                long effectiveSize = item.size >= 0 ? item.size : header.length;
                if (isPlutoNativeSavedTableHeader(header, header.length, effectiveSize)) {
                    pluto++;
                    long sz = Math.max(0L, item.size >= 0 ? item.size : header.length);
                    totalBytes += sz;
                    accepted.put(item.name, new DetectedFile(item, FileKind.PLUTO_TABLE, header));
                }
            }
        }

        // Pass 3: Paired thumbnails for recognized BOWS slots (.png, _l.png, .jpg, .jpeg)
        List<String> sortedStems = new ArrayList<>(slotStems);
        Collections.sort(sortedStems, UTF8_BYTE_ORDER);
        for (String stem : sortedStems) {
            for (String ext : new String[]{".png", "_l.png", ".jpg", ".jpeg"}) {
                String thumbName = stem + ext;
                CandidateItem item = byName.get(thumbName);
                if (item == null || item.size > MAX_FILE_BYTES) continue;
                byte[] header = reader.readHeader(item, 8);
                byte[] expected = (".png".equals(ext) || "_l.png".equals(ext)) ? MAGIC_PNG : MAGIC_JPG;
                if (matchesPrefix(header, header.length, 0, expected)) {
                    thumbs++;
                    long sz = Math.max(0L, item.size);
                    totalBytes += sz;
                    accepted.put(thumbName, new DetectedFile(item, FileKind.THUMBNAIL, header));
                }
            }
        }

        List<DetectedFile> ordered = new ArrayList<>(accepted.values());
        Collections.sort(ordered, (a, b) -> UTF8_BYTE_ORDER.compare(a.name, b.name));
        return new SaveSummary(slots, sys, pluto, thumbs, 0, totalBytes, false, false, subLabel, ordered);
    }

    /** Parse ".selenis-isolated-owner" binary manifest matching C++ ManifestReader (isolated_file_store.cpp:107-166). */
    static IsolatedManifest readIsolatedManifest(File ownerFile) throws IOException {
        byte[] data = Files.readAllBytes(ownerFile.toPath());
        return parseIsolatedManifestBytes(data);
    }

    static IsolatedManifest parseIsolatedManifestBytes(byte[] data) throws IOException {
        if (data == null || data.length < OWNER_HEADER.length + 8) {
            throw new IOException("隔离存档清单已截断或格式无效");
        }
        for (int i = 0; i < OWNER_HEADER.length; i++) {
            if (data[i] != OWNER_HEADER[i]) {
                throw new IOException("隔离存档清单头不匹配");
            }
        }
        int pos = OWNER_HEADER.length;
        long dirCount = readU32LE(data, pos); pos += 4;
        long fileCount = readU32LE(data, pos); pos += 4;
        if (dirCount > MAX_FILES || fileCount > MAX_FILES) {
            throw new IOException("隔离存档清单条目数超出限额");
        }
        IsolatedManifest manifest = new IsolatedManifest();
        String prev = null;
        for (long i = 0; i < dirCount; i++) {
            if (pos + 4 > data.length) throw new IOException("隔离存档清单目录项截断");
            long len = readU32LE(data, pos); pos += 4;
            if (len <= 0 || len > 1024 || pos + len > data.length) {
                throw new IOException("隔离存档清单目录键长度无效");
            }
            String key = new String(data, pos, (int) len, StandardCharsets.UTF_8);
            pos += (int) len;
            if (!isValidIsolatedKey(key)) throw new IOException("隔离存档清单包含非法目录键: " + key);
            if (prev != null && UTF8_BYTE_ORDER.compare(key, prev) <= 0) {
                throw new IOException("隔离存档清单目录键未严格排序");
            }
            int slash = key.lastIndexOf('/');
            if (slash >= 0 && !manifest.directories.contains(key.substring(0, slash))) {
                throw new IOException("隔离存档清单缺少父目录: " + key);
            }
            manifest.directories.add(key);
            prev = key;
        }
        prev = null;
        for (long i = 0; i < fileCount; i++) {
            if (pos + 4 > data.length) throw new IOException("隔离存档清单文件项截断");
            long len = readU32LE(data, pos); pos += 4;
            if (len <= 0 || len > 1024 || pos + len > data.length) {
                throw new IOException("隔离存档清单文件键长度无效");
            }
            String key = new String(data, pos, (int) len, StandardCharsets.UTF_8);
            pos += (int) len;
            if (!isValidIsolatedKey(key) || manifest.directories.contains(key)) {
                throw new IOException("隔离存档清单包含非法文件键: " + key);
            }
            if (prev != null && UTF8_BYTE_ORDER.compare(key, prev) <= 0) {
                throw new IOException("隔离存档清单文件键未严格排序");
            }
            int slash = key.lastIndexOf('/');
            if (slash >= 0 && !manifest.directories.contains(key.substring(0, slash))) {
                throw new IOException("隔离存档清单文件缺少父目录: " + key);
            }
            manifest.files.add(key);
            prev = key;
        }
        if (pos != data.length) {
            throw new IOException("隔离存档清单包含多余尾部字节");
        }
        return manifest;
    }

    /** Encode ".selenis-isolated-owner" binary manifest byte-identically to C++ manifest_bytes(). */
    static byte[] encodeIsolatedManifest(Set<String> dirs, Set<String> files) throws IOException {
        TreeSet<String> sortedDirs = new TreeSet<>(UTF8_BYTE_ORDER);
        TreeSet<String> sortedFiles = new TreeSet<>(UTF8_BYTE_ORDER);
        for (String d : dirs) {
            if (!isValidIsolatedKey(d)) throw new IOException("无效目录键: " + d);
            addDirectoryAndParents(sortedDirs, d);
        }
        for (String f : files) {
            if (!isValidIsolatedKey(f)) throw new IOException("无效文件键: " + f);
            int slash = f.lastIndexOf('/');
            if (slash >= 0) addDirectoryAndParents(sortedDirs, f.substring(0, slash));
            sortedFiles.add(f);
        }
        for (String f : sortedFiles) {
            if (sortedDirs.contains(f)) throw new IOException("文件键与目录键冲突: " + f);
        }
        if (sortedDirs.size() > MAX_FILES || sortedFiles.size() > MAX_FILES) {
            throw new IOException("存档数量超出隔离库上限");
        }
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write(OWNER_HEADER);
        writeU32LE(out, sortedDirs.size());
        writeU32LE(out, sortedFiles.size());
        for (String d : sortedDirs) {
            byte[] kb = d.getBytes(StandardCharsets.UTF_8);
            writeU32LE(out, kb.length);
            out.write(kb);
        }
        for (String f : sortedFiles) {
            byte[] kb = f.getBytes(StandardCharsets.UTF_8);
            writeU32LE(out, kb.length);
            out.write(kb);
        }
        return out.toByteArray();
    }

    private static void addDirectoryAndParents(Set<String> dirs, String dirKey) {
        int start = 0;
        while (true) {
            int slash = dirKey.indexOf('/', start);
            if (slash < 0) {
                dirs.add(dirKey);
                return;
            }
            dirs.add(dirKey.substring(0, slash));
            start = slash + 1;
        }
    }

    /**
     * Manually import official save files into the app's private isolated store (<storeDir>/save/),
     * updating ".selenis-isolated-owner" and 0-byte ".selenis-isolated-lock" atomically with zero
     * stray temp files inside storeDir.
     */
    static TransferResult importOfficialSavesToIsolated(Context context, File storeDir,
                                                        SaveSummary sourceSummary,
                                                        Set<String> approved) throws IOException {
        File stagingRoot = new File(context.getNoBackupFilesDir(), "save-import-stage");
        ContentResolver resolver = context.getContentResolver();
        return importOfficialSavesToIsolatedCore(storeDir, stagingRoot, sourceSummary, approved, file -> {
            if (file.localFile != null) return new FileInputStream(file.localFile);
            if (file.safUri != null) {
                InputStream in = resolver.openInputStream(file.safUri);
                if (in == null) throw new IOException("无法读取源文件: " + file.name);
                return in;
            }
            throw new IOException("无效的存档源: " + file.name);
        });
    }

    /** Pure filesystem + stream core for JVM regression tests and Android production use. */
    static TransferResult importOfficialSavesToIsolatedCore(File storeDir, File stagingRoot,
                                                            SaveSummary sourceSummary,
                                                            Set<String> approved,
                                                            StreamOpener opener) throws IOException {
        return importOfficialSavesToIsolatedCore(storeDir, stagingRoot, sourceSummary, approved, opener, -1);
    }

    // Match the native v1003 envelope and verify the complete zlib stream, including
    // its checksum. Do not allocate the declared output or interpret game variables.
    private static void verifyBow(File file, String name, byte[] header, byte[] buffer) throws IOException {
        if (header.length < 16 || readU32LE(header, 4) != 1003L)
            throw new IOException("存档头不完整或版本不受支持：" + name);
        long expected = readU32LE(header, 8);
        if (expected < 8 || expected > 32L * 1024L * 1024L)
            throw new IOException("存档解压长度无效：" + name);
        Inflater inflater = new Inflater();
        try (java.io.DataInputStream in = new java.io.DataInputStream(new FileInputStream(file))) {
            byte[] compressed = new byte[8192];
            in.readFully(compressed, 0, 12);
            long decoded = 0L;
            while (!inflater.finished()) {
                if (inflater.needsInput()) {
                    int n = in.read(compressed);
                    if (n <= 0) throw new IOException("存档内容不完整：" + name);
                    inflater.setInput(compressed, 0, n);
                }
                int n = inflater.inflate(buffer);
                decoded += n;
                if (decoded > expected || (n == 0 && !inflater.finished() && !inflater.needsInput()))
                    throw new IOException("存档压缩内容异常：" + name);
            }
            if (decoded != expected || inflater.getRemaining() != 0 || in.read() != -1)
                throw new IOException("存档长度与文件头不一致：" + name);
        } catch (DataFormatException invalid) {
            throw new IOException("存档校验失败：" + name, invalid);
        } finally {
            inflater.end();
        }
    }

    private static void verifyStaged(DetectedFile source, File staged, long written, byte[] buffer)
            throws IOException {
        if (written == 0 || written != staged.length() || (source.size >= 0 && written != source.size))
            throw new IOException("存档大小与扫描结果不一致：" + source.name);
        byte[] header = readFileHeader(staged, Math.max(source.prefix.length, 16));
        if (!matchesPrefix(header, header.length, 0, source.prefix)
                || classifyIsolatedFile(source.name, header, header.length, written) != source.kind)
            throw new IOException("存档内容在扫描后发生变化：" + source.name);
        switch (source.kind) {
            case BOWS_SLOT:
            case BOWG_GLOBAL:
            case BOWX_SYSTEM:
                verifyBow(staged, source.name, header, buffer);
                break;
            case PLUTO_TABLE:
            case THUMBNAIL:
                break;
            default:
                throw new IOException("无法识别存档类型：" + source.name);
        }
    }

    /**
     * Transactional import core. {@code failAfterCommitCountForTest >= 0} injects a deterministic
     * mid-commit failure during JVM regression tests to prove zero-corruption rollback.
     */
    static TransferResult importOfficialSavesToIsolatedCore(File storeDir, File stagingRoot,
                                                            SaveSummary sourceSummary,
                                                            Set<String> approved,
                                                            StreamOpener opener,
                                                            int failAfterCommitCountForTest) throws IOException {
        if (storeDir == null || stagingRoot == null) throw new IOException("存档目录无效");
        try (SelenisPlayerActivity.StoreLease lease = SelenisPlayerActivity.reserveSaveTransfer(storeDir)) {
            storeDir = lease.directory();
            if (sourceSummary == null || !sourceSummary.hasAnySaves()) {
                throw new IOException("源目录中未检测到可导入的官核存档文件");
            }
            if (hasPendingJournalFiles(storeDir)) {
                throw new IOException("隔离库存在未完成的上次存盘事务，请先启动一次游戏自动恢复后再导入");
            }

            SaveSummary existing = inspectIsolatedStore(storeDir);
            if (existing.manifestCorrupt) {
                throw new IOException("现有隔离库清单损坏，已中止导入以保护数据");
            }
            Set<String> conflicts = sourceSummary.conflictsWith(existing);
            if (!conflicts.equals(approved))
                throw new IOException("同名存档与确认内容不符，请重新扫描并确认覆盖");
            if (sourceSummary.totalFiles() > MAX_FILES || sourceSummary.totalBytes > MAX_TOTAL_BYTES)
                throw new IOException("导入文件数量或总容量超过限制");

            // Load existing manifest if store already exists; otherwise start fresh.
            IsolatedManifest manifest;
            boolean storeExisted = storeDir.isDirectory();
            File ownerFile = new File(storeDir, OWNER_FILE);
            File lockFile = new File(storeDir, LOCK_FILE);
            if (storeExisted) {
                if (ownerFile.isFile()) {
                    manifest = readIsolatedManifest(ownerFile);
                } else {
                    // Reject unmarked non-empty existing root (matches C++ reopen_existing)
                    String[] children = storeDir.list();
                    if (children != null && children.length > 0) {
                        throw new IOException("目标隔离目录缺少有效清单文件，无法安全写入");
                    }
                    manifest = new IsolatedManifest();
                }
            } else {
                manifest = new IsolatedManifest();
            }

            // Stage all imported files OUTSIDE storeDir first so a read error never leaves stray files inside storeDir.
            if (!stagingRoot.isDirectory() && !stagingRoot.mkdirs() && !stagingRoot.isDirectory()) {
                throw new IOException("无法创建暂存目录");
            }
            File batchStage = Files.createTempDirectory(stagingRoot.toPath(), "batch-").toFile();

            Map<String, File> stagedFiles = new LinkedHashMap<>();
            long stagedBytes = 0L;
            int importedSlots = 0;
            byte[] buf = new byte[64 * 1024];
            boolean retainBackup = false;
            try {
                for (DetectedFile df : sourceSummary.files) {
                    String relKey = SAVE_SUBDIR + "/" + df.name;
                    if (!isValidIsolatedKey(relKey) || !isCandidateOfficialName(df.name)
                            || stagedFiles.containsKey(df.name)) {
                        throw new IOException("存档文件名不合法: " + df.name);
                    }
                    File tmp = new File(batchStage, "f-" + stagedFiles.size() + ".part");
                    long written = 0L;
                    try (InputStream in = opener.open(df); FileOutputStream out = new FileOutputStream(tmp)) {
                        if (in == null) throw new IOException("无法读取源存档：" + df.name);
                        int n;
                        while ((n = in.read(buf)) != -1) {
                            if (n == 0) throw new IOException("读取存档时中断：" + df.name);
                            written += n;
                            if (written > MAX_FILE_BYTES || written > MAX_TOTAL_BYTES - stagedBytes
                                    || (df.size >= 0 && written > df.size))
                                throw new IOException("存档超过预期长度或容量限制：" + df.name);
                            out.write(buf, 0, n);
                        }
                        out.getFD().sync();
                    }
                    verifyStaged(df, tmp, written, buf);
                    if (df.size < 0 && (df.kind == FileKind.THUMBNAIL || df.kind == FileKind.PLUTO_TABLE)) {
                        // No declared length or BOW checksum. Require a second, matching stream.
                        verifyCopy(tmp, opener.open(df), written, buf);
                    }
                    stagedBytes += written;
                    stagedFiles.put(df.name, tmp);
                    if (df.kind == FileKind.BOWS_SLOT) importedSlots++;
                }

                // Compute projected file count & total byte budget including retained non-overwritten files.
                TreeSet<String> nextDirs = new TreeSet<>(UTF8_BYTE_ORDER);
                nextDirs.addAll(manifest.directories);
                nextDirs.add(SAVE_SUBDIR);
                TreeSet<String> nextFiles = new TreeSet<>(UTF8_BYTE_ORDER);
                nextFiles.addAll(manifest.files);
                long retainedBytes = 0L;
                for (String existingKey : manifest.files) {
                    String existingFileName = existingKey.startsWith(SAVE_SUBDIR + "/")
                            ? existingKey.substring(SAVE_SUBDIR.length() + 1) : null;
                    if (existingFileName != null && stagedFiles.containsKey(existingFileName)) {
                        continue; // Will be replaced by staged file
                    }
                    File existingOnDisk = new File(storeDir, existingKey);
                    if (existingOnDisk.isFile()) retainedBytes += existingOnDisk.length();
                }
                for (String name : stagedFiles.keySet()) {
                    nextFiles.add(SAVE_SUBDIR + "/" + name);
                }
                if (nextFiles.size() > MAX_FILES) {
                    throw new IOException("导入后文件总数超过隔离库上限");
                }
                if (retainedBytes + stagedBytes > MAX_TOTAL_BYTES) {
                    throw new IOException("导入后总容量超过隔离库 64 MiB 上限");
                }

                byte[] manifestBytes = encodeIsolatedManifest(nextDirs, nextFiles);
                File stagedOwner = new File(batchStage, "owner.part");
                try (FileOutputStream out = new FileOutputStream(stagedOwner)) {
                    out.write(manifestBytes);
                    out.getFD().sync();
                }

                // Back up any overwritten target files outside storeDir before mutating storeDir,
                // so any mid-commit I/O error rolls back cleanly with zero stray/untracked members.
                File backupDir = new File(batchStage, "backup");
                File saveDir = new File(storeDir, SAVE_SUBDIR);
                Map<File, File> backups = new LinkedHashMap<>();
                if (!conflicts.equals(sourceSummary.conflictsWith(inspectIsolatedStore(storeDir))))
                    throw new IOException("暂存期间目标存档发生变化，请重新确认导入");
                if (saveDir.isDirectory()) {
                    for (String name : stagedFiles.keySet()) {
                        File dest = new File(saveDir, name);
                        if (dest.exists() && (!dest.isFile() || !conflicts.contains(name)))
                            throw new IOException("目标存档发生变化：" + name);
                        if (dest.isFile()) {
                            if (!backupDir.isDirectory() && !backupDir.mkdirs() && !backupDir.isDirectory()) {
                                throw new IOException("无法创建回滚备份目录");
                            }
                            File bak = new File(backupDir, name);
                            copyFileSync(dest, bak, buf);
                            if (bak.length() != dest.length()) throw new IOException("回滚副本不完整：" + name);
                            backups.put(dest, bak);
                        }
                    }
                }

                boolean createdStoreDir = false;
                boolean createdLockFile = false;
                boolean createdSaveDir = false;
                List<File> createdDestFiles = new ArrayList<>();
                List<File> replacedDestFiles = new ArrayList<>();
                boolean ownerCommitted = false;

                try {
                    if (!storeDir.isDirectory()) {
                        if (!storeDir.mkdirs() && !storeDir.isDirectory()) {
                            throw new IOException("无法创建隔离存档目录");
                        }
                        createdStoreDir = true;
                    }
                    if (!lockFile.exists()) {
                        File stagedLock = new File(batchStage, "lock.part");
                        try (FileOutputStream out = new FileOutputStream(stagedLock)) {
                            out.getFD().sync();
                        }
                        atomicMoveReplace(stagedLock, lockFile);
                        createdLockFile = true;
                    } else if (lockFile.length() != 0L) {
                        throw new IOException("隔离库锁文件状态异常");
                    }
                    if (!saveDir.isDirectory()) {
                        if (!saveDir.mkdirs() && !saveDir.isDirectory()) {
                            throw new IOException("无法创建隔离 save 子目录");
                        }
                        createdSaveDir = true;
                    }
                    int movedCount = 0;
                    for (Map.Entry<String, File> entry : stagedFiles.entrySet()) {
                        if (failAfterCommitCountForTest >= 0 && movedCount == failAfterCommitCountForTest) {
                            throw new IOException("simulated mid-commit failure after " + movedCount + " files");
                        }
                        File dest = new File(saveDir, entry.getKey());
                        boolean existedBefore = backups.containsKey(dest);
                        atomicMoveReplace(entry.getValue(), dest);
                        if (existedBefore) replacedDestFiles.add(dest);
                        else createdDestFiles.add(dest);
                        movedCount++;
                    }
                    if (failAfterCommitCountForTest >= 0 && movedCount == failAfterCommitCountForTest) {
                        throw new IOException("simulated pre-owner failure");
                    }
                    atomicMoveReplace(stagedOwner, ownerFile);
                    ownerCommitted = true;
                    return new TransferResult(stagedFiles.size(), importedSlots, stagedBytes);
                } catch (IOException | RuntimeException commitError) {
                    if (!ownerCommitted) {
                        retainBackup = true;
                        if (!rollbackCommit(storeDir, lockFile, saveDir, backups, replacedDestFiles,
                                createdDestFiles, createdSaveDir, createdLockFile, createdStoreDir)) {
                            throw new IOException("导入未完整回滚，已保留恢复目录 " + batchStage.getName()
                                    + "，请勿清除应用数据", commitError);
                        }
                        retainBackup = false;
                    }
                    throw commitError;
                }
            } finally {
                if (!retainBackup) deleteQuietly(batchStage);
            }
        }
    }

    private static void copyFileSync(File src, File dst, byte[] buf) throws IOException {
        try (InputStream in = new FileInputStream(src); FileOutputStream out = new FileOutputStream(dst)) {
            int n;
            while ((n = in.read(buf)) != -1) {
                out.write(buf, 0, n);
            }
            out.getFD().sync();
        }
    }

    private static boolean rollbackCommit(File storeDir, File lockFile, File saveDir,
                                       Map<File, File> backups, List<File> replacedDestFiles,
                                       List<File> createdDestFiles, boolean createdSaveDir,
                                       boolean createdLockFile, boolean createdStoreDir) {
        boolean restored = true;
        for (File dest : createdDestFiles) {
            try { Files.deleteIfExists(dest.toPath()); }
            catch (IOException | RuntimeException failure) {
                LauncherWarning.REMOVE_NEW_SAVE.report(failure);
                restored = false;
            }
        }
        for (File dest : replacedDestFiles) {
            try { atomicMoveReplace(backups.get(dest), dest); }
            catch (IOException | RuntimeException failure) {
                LauncherWarning.RESTORE_OLD_SAVE.report(failure);
                restored = false;
            }
        }
        if (createdSaveDir && !saveDir.delete()) restored = false;
        if (createdLockFile && !lockFile.delete()) restored = false;
        if (createdStoreDir && !storeDir.delete()) restored = false;
        return restored;
    }

    private static SaveSummary exportSource(File directory) throws IOException {
        SaveSummary source = inspectIsolatedStore(directory);
        if (source.hasPendingJournal || source.manifestCorrupt)
            throw new IOException("请先恢复隔离库，再导出存档");
        if (!source.hasAnySaves()) throw new IOException("当前隔离存档库为空，没有可导出的存档文件");
        if (source.totalFiles() > MAX_FILES || source.totalBytes > MAX_TOTAL_BYTES)
            throw new IOException("存档库超过导出限额");
        return source;
    }

    private static void writeCopy(DetectedFile file, OutputStream target, byte[] buffer) throws IOException {
        if (target == null) throw new IOException("无法创建备份：" + file.name);
        try (OutputStream out = target; InputStream in = new FileInputStream(file.localFile)) {
            long remaining = file.size;
            int n;
            while ((n = in.read(buffer)) != -1) {
                if (n == 0 || n > remaining) throw new IOException("源文件已变化：" + file.name);
                out.write(buffer, 0, n);
                remaining -= n;
            }
            if (remaining != 0) throw new IOException("源文件不完整：" + file.name);
        }
    }

    private static void verifyCopy(File original, InputStream copy, long length, byte[] buffer) throws IOException {
        if (copy == null) throw new IOException("无法读回文件：" + original.getName());
        try (InputStream in = copy; java.io.DataInputStream expected =
                new java.io.DataInputStream(new FileInputStream(original))) {
            byte[] other = new byte[buffer.length];
            long remaining = length;
            int n;
            while ((n = in.read(buffer)) != -1) {
                if (n == 0 || n > remaining) throw new IOException("文件长度异常：" + original.getName());
                expected.readFully(other, 0, n);
                for (int i = 0; i < n; ++i) {
                    if (buffer[i] != other[i]) throw new IOException("文件校验失败：" + original.getName());
                }
                remaining -= n;
            }
            if (remaining != 0 || expected.read() != -1)
                throw new IOException("文件内容不完整：" + original.getName());
        }
    }

    private static boolean isEmptySafDirectory(ContentResolver resolver, Uri tree, String id) throws IOException {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        try (Cursor c = resolver.query(children, new String[]{DocumentsContract.Document.COLUMN_DOCUMENT_ID},
                null, null, null)) {
            if (c == null) throw new IOException("无法检查备份目录");
            return !c.moveToNext();
        }
    }

    private static Uri createBackupDocument(ContentResolver resolver, Uri parent, String mime, String name)
            throws IOException {
        Uri created = DocumentsContract.createDocument(resolver, parent, mime, name);
        if (created == null) throw new IOException("无法创建备份：" + name);
        // Reject provider-renamed documents. A renamed file is not a usable native slot.
        try (Cursor c = resolver.query(created, new String[]{DocumentsContract.Document.COLUMN_DISPLAY_NAME},
                null, null, null)) {
            if (c == null || !c.moveToNext() || !name.equals(c.getString(0)))
                throw new IOException("文件提供方未保留存档名称：" + name);
        }
        return created;
    }

    /** Never truncate a previous backup. Write to a fresh folder when the chosen folder isn't empty. */
    static TransferResult exportIsolatedSavesToSaf(Context context, File storeDir, Uri destTreeUri) throws IOException {
        try (SelenisPlayerActivity.StoreLease lease = SelenisPlayerActivity.reserveSaveTransfer(storeDir)) {
            SaveSummary source = exportSource(lease.directory());
            ContentResolver resolver = context.getContentResolver();
            String id = DocumentsContract.getTreeDocumentId(destTreeUri);
            Uri parent = DocumentsContract.buildDocumentUriUsingTree(destTreeUri, id);
            String subfolder = "";
            if (!isEmptySafDirectory(resolver, destTreeUri, id)) {
                subfolder = "Selenis-" + System.currentTimeMillis() + "-" + java.util.UUID.randomUUID().toString().substring(0, 8);
                parent = createBackupDocument(resolver, parent, DocumentsContract.Document.MIME_TYPE_DIR, subfolder);
                String childId = DocumentsContract.getDocumentId(parent);
                if (id.equals(childId) || !isEmptySafDirectory(resolver, destTreeUri, childId))
                    throw new IOException("无法建立独立备份目录");
            }
            byte[] buf = new byte[64 * 1024];
            List<Uri> created = new ArrayList<>();
            try {
                for (DetectedFile df : source.files) {
                    Uri item = createBackupDocument(resolver, parent, mimeTypeFor(df.name), df.name);
                    created.add(item);
                    writeCopy(df, resolver.openOutputStream(item, "w"), buf);
                    verifyCopy(df.localFile, resolver.openInputStream(item), df.size, buf);
                }
            } catch (IOException | RuntimeException error) {
                // Only documents created by this attempt are eligible for cleanup.
                for (Uri item : created) {
                    try { DocumentsContract.deleteDocument(resolver, item); }
                    catch (IOException | RuntimeException cleanup) { error.addSuppressed(cleanup); }
                }
                throw error;
            }
            return new TransferResult(source.totalFiles(), source.slotCount, source.totalBytes, subfolder);
        }
    }

    static TransferResult exportIsolatedSavesToLocalDir(File storeDir, File destDir) throws IOException {
        try (SelenisPlayerActivity.StoreLease lease = SelenisPlayerActivity.reserveSaveTransfer(storeDir)) {
            SaveSummary source = exportSource(lease.directory());
            Files.createDirectories(destDir.toPath());
            byte[] buf = new byte[64 * 1024];
            List<File> created = new ArrayList<>();
            try {
                for (DetectedFile file : source.files) {
                    File target = new File(destDir, file.name);
                    OutputStream out = Files.newOutputStream(target.toPath(), StandardOpenOption.CREATE_NEW);
                    created.add(target);
                    writeCopy(file, out, buf);
                    verifyCopy(file.localFile, new FileInputStream(target), file.size, buf);
                }
            } catch (IOException | RuntimeException error) {
                for (File target : created) {
                    try { Files.deleteIfExists(target.toPath()); }
                    catch (IOException | RuntimeException cleanup) { error.addSuppressed(cleanup); }
                }
                throw error;
            }
            return new TransferResult(source.totalFiles(), source.slotCount, source.totalBytes);
        }
    }
    static String formatBytes(long bytes) {
        if (bytes < 1024L) return bytes + " B";
        if (bytes < 1024L * 1024L) return String.format(Locale.ROOT, "%.1f KiB", bytes / 1024.0);
        return String.format(Locale.ROOT, "%.2f MiB", bytes / (1024.0 * 1024.0));
    }

    private static String mimeTypeFor(String name) {
        String lower = name.toLowerCase(Locale.ROOT);
        if (lower.endsWith(".png")) return "image/png";
        if (lower.endsWith(".jpg") || lower.endsWith(".jpeg")) return "image/jpeg";
        return "application/octet-stream";
    }

    private static boolean hasPendingJournalFiles(File storeDir) {
        if (storeDir == null || !storeDir.isDirectory()) return false;
        String[] names = storeDir.list();
        if (names == null) return false;
        for (String name : names) {
            if (name.startsWith(METADATA_PREFIX) && !OWNER_FILE.equals(name) && !LOCK_FILE.equals(name)) {
                return true;
            }
        }
        return false;
    }

    private static byte[] readFileHeader(File file, int maxBytes) {
        if (file == null || !file.isFile()) return new byte[0];
        byte[] buf = new byte[maxBytes];
        try (InputStream in = new FileInputStream(file)) {
            int offset = 0;
            while (offset < maxBytes) {
                int n = in.read(buf, offset, maxBytes - offset);
                if (n <= 0) break;
                offset += n;
            }
            return offset == maxBytes ? buf : Arrays.copyOf(buf, offset);
        } catch (IOException error) {
            LauncherWarning.SAVE_HEADER.report(error);
            return new byte[0];
        }
    }

    private static byte[] readUriHeader(ContentResolver resolver, Uri uri, int maxBytes) {
        if (resolver == null || uri == null) return new byte[0];
        byte[] buf = new byte[maxBytes];
        try (InputStream in = resolver.openInputStream(uri)) {
            if (in == null) return new byte[0];
            int offset = 0;
            while (offset < maxBytes) {
                int n = in.read(buf, offset, maxBytes - offset);
                if (n <= 0) break;
                offset += n;
            }
            return offset == maxBytes ? buf : Arrays.copyOf(buf, offset);
        } catch (IOException | RuntimeException error) {
            LauncherWarning.SAVE_DOCUMENT_HEADER.report(error);
            return new byte[0];
        }
    }

    private static long readU32LE(byte[] data, int offset) {
        return (data[offset] & 0xFFL)
                | ((data[offset + 1] & 0xFFL) << 8)
                | ((data[offset + 2] & 0xFFL) << 16)
                | ((data[offset + 3] & 0xFFL) << 24);
    }

    private static void writeU32LE(OutputStream out, int value) throws IOException {
        out.write(value & 0xFF);
        out.write((value >>> 8) & 0xFF);
        out.write((value >>> 16) & 0xFF);
        out.write((value >>> 24) & 0xFF);
    }

    private static void atomicMoveReplace(File src, File dst) throws IOException {
        try {
            Files.move(src.toPath(), dst.toPath(),
                    StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        } catch (AtomicMoveNotSupportedException fallback) {
            Files.move(src.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
    }

    private static void deleteQuietly(File target) {
        if (target == null || !target.exists()) return;
        if (target.isDirectory()) {
            File[] children = target.listFiles();
            if (children != null) {
                for (File child : children) deleteQuietly(child);
            }
        }
        target.delete();
    }
}
