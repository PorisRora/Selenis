// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import android.Manifest;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.UriPermission;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.MediaStore;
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
import java.nio.file.DirectoryIteratorException;
import java.nio.file.DirectoryStream;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.BasicFileAttributes;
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
import java.util.Objects;
import java.util.Set;
import java.util.TreeSet;

/**
 * Save-mode coordinator and manual official/isolated save transfer engine.
 *
 * Reads and writes the shared Selenis v1 store manifest format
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
    static final int MAX_FILES = 131072;
    static final int MAX_MANIFEST_BYTES = 16 << 20;

    static String folded(String name) {
        char[] chars = name.toCharArray();
        for (int i = 0; i < chars.length; i++) {
            if (chars[i] >= 'A' && chars[i] <= 'Z') chars[i] += 'a' - 'A';
        }
        return new String(chars);
    }

    private static final byte[] MAGIC_BOWS = {'B', 'O', 'W', 'S'};
    private static final byte[] MAGIC_BOWG = {'B', 'O', 'W', 'G'};
    private static final byte[] MAGIC_BOWX = {'B', 'O', 'W', 'X'};
    private static final byte[] MAGIC_PLUTO_PREFIX = {1, 0, 0, 0};
    private static final byte[] MAGIC_PLUTO_TABLE_64 = {5, 0, 0, 0, 0, 0, 0, 0};
    private static final byte[] MAGIC_PLUTO_TABLE_32 = {5, 0, 0, 0};
    private static final byte[] MAGIC_PNG = {(byte) 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    private static final byte[] MAGIC_JPG = {(byte) 0xFF, (byte) 0xD8, (byte) 0xFF};
    private static final String[] SLOT_THUMBNAIL_SUFFIXES = {".png", "_l.png", ".PNG", "_l.PNG", ".jpg", ".jpeg"};

    private static final Set<String> RESERVED_DEVICE_NAMES = new HashSet<>(Arrays.asList(
            "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "CLOCK$"
    ));

    /** Owner entries are sorted by their UTF-8 bytes. */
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
        final byte[] digest;

        DetectedFile(String name, FileKind kind, long size, Uri safUri, File localFile, byte[] prefix) {
            this(name, kind, size, safUri, localFile, prefix, null);
        }

        DetectedFile(String name, FileKind kind, long size, Uri safUri, File localFile, byte[] prefix, byte[] digest) {
            this.digest = digest == null ? null : digest.clone();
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
        final String issue;

        SaveSummary(int slotCount, int systemCount, int plutoCount, int thumbnailCount, int otherCount,
                    long totalBytes, boolean hasPendingJournal, boolean manifestCorrupt,
                    String sourceSubfolder, List<DetectedFile> files) {
            this(slotCount, systemCount, plutoCount, thumbnailCount, otherCount, totalBytes,
                    hasPendingJournal, manifestCorrupt, sourceSubfolder, files, null);
        }

        private SaveSummary(int slotCount, int systemCount, int plutoCount, int thumbnailCount, int otherCount,
                            long totalBytes, boolean hasPendingJournal, boolean manifestCorrupt,
                            String sourceSubfolder, List<DetectedFile> files, String issue) {
            this.issue = issue;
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

        static SaveSummary incomplete(String why) {
            return new SaveSummary(0, 0, 0, 0, 0, 0, false, false, "", Collections.emptyList(),
                    why == null ? "文件列表不完整，请重新选择" : why);
        }

        boolean isBackup() { return !files.isEmpty() && files.get(0).digest != null; }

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

        Set<String> stalePictures(SaveSummary existing) {
            if (existing == null || !existing.hasAnySaves()) return Collections.emptySet();
            Set<String> possible = new HashSet<>();
            for (DetectedFile f : files) {
                if (f.kind == FileKind.BOWS_SLOT && f.name.endsWith(".dat")) {
                    String stem = f.name.substring(0, f.name.length() - 4);
                    for (String suffix : SLOT_THUMBNAIL_SUFFIXES) possible.add(stem + suffix);
                }
            }
            Set<String> updated = new HashSet<>();
            for (DetectedFile file : files) {
                possible.remove(file.name);
                updated.add(file.name);
            }
            for (DetectedFile old : existing.files) {
                if (old.name.endsWith(".dat") && !updated.contains(old.name)) {
                    String stem = old.name.substring(0, old.name.length() - 4);
                    for (String suffix : SLOT_THUMBNAIL_SUFFIXES) possible.remove(stem + suffix);
                }
            }
            Set<String> stale = new TreeSet<>(UTF8_BYTE_ORDER);
            for (DetectedFile f : existing.files) {
                if (possible.contains(f.name) && f.kind == FileKind.THUMBNAIL) stale.add(f.name);
            }
            return stale;
        }

        Set<String> conflictsWith(SaveSummary existing) {
            if (existing == null || !existing.hasAnySaves()) return Collections.emptySet();
            Set<String> local = new HashSet<>();
            for (DetectedFile f : existing.files) local.add(folded(f.name));
            Set<String> conflicts = new TreeSet<>(UTF8_BYTE_ORDER);
            for (DetectedFile f : files) {
                if (local.contains(folded(f.name))) conflicts.add(f.name);
            }
            conflicts.addAll(stalePictures(existing));
            return Collections.unmodifiableSet(conflicts);
        }

        String conflictError(SaveSummary existing) {
            if (issue != null) return issue;
            Map<String, String> names = new HashMap<>();
            if (existing != null) for (DetectedFile f : existing.files) names.put(folded(f.name), f.name);
            Set<String> incoming = new HashSet<>();
            for (DetectedFile f : files) {
                String key = folded(f.name);
                String before = names.get(key);
                if (!incoming.add(key) || (before != null && !before.equals(f.name))) {
                    return "有两份存档同名或仅大小写不同，请先核对：" + f.name;
                }
            }
            return null;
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

    static boolean hasGameReadGrant(Context context, Uri tree) {
        for (UriPermission permission : context.getContentResolver().getPersistedUriPermissions()) {
            if (permission.isReadPermission() && tree.equals(permission.getUri())) return true;
        }
        return false;
    }

    // The game picker retains read access only. Use the same write permission and
    // physical game directory as official mode, never a SAF import/export target.
    static GalleryFolder galleryFolder(Context context, Uri tree) throws IOException {
        if (!hasAllFilesAccess(context) || !hasGameReadGrant(context, tree)
                || !"com.android.externalstorage.documents".equals(tree.getAuthority())) return null;
        return galleryFolder(DocumentsContract.getTreeDocumentId(tree), primaryStorageCanonicalRoot());
    }

    private static final Set<String> PUBLIC_FOLDERS = new HashSet<>(Arrays.asList(
            "android", "dcim", "camera", "pictures", "photos", "screenshots", "download", "downloads",
            "documents", "movies", "videos", "music", "podcasts", "audiobooks", "recordings",
            "alarms", "notifications", "ringtones", "bluetooth"));

    static GalleryFolder galleryFolder(String docId, File primaryRoot) throws IOException {
        File directory = resolveExternalDocumentId(docId, primaryRoot);
        if (directory == null || !directory.canRead() || !directory.canWrite()) return null;
        int colon = docId.indexOf(':');
        String volume = docId.substring(0, colon);
        String relative = docId.substring(colon + 1);
        if (!isValidIsolatedKey(relative) || PUBLIC_FOLDERS.contains(directory.getName().toLowerCase(Locale.ROOT)))
            return null;
        String first = relative.split("/", 2)[0].toLowerCase(Locale.ROOT);
        if ("android".equals(first) || "dcim".equals(first) || "pictures".equals(first)) return null;

        File base;
        if ("primary".equalsIgnoreCase(volume)) base = primaryRoot.getCanonicalFile();
        else if (volume.matches("[0-9a-fA-F]{4}-[0-9a-fA-F]{4}")) base = new File("/storage", volume);
        else return null;
        // A link selected through an alias must never hide another directory.
        if (!new File(base, relative).equals(directory)) return null;
        BasicFileAttributes attrs = Files.readAttributes(directory.toPath(),
                BasicFileAttributes.class, LinkOption.NOFOLLOW_LINKS);
        return attrs.isDirectory() ? new GalleryFolder(directory, attrs.fileKey()) : null;
    }

    static final class GalleryFolder {
        final File directory;
        private final Object fileKey;
        private final File marker;
        private BasicFileAttributes seenMarker;

        private GalleryFolder(File directory, Object fileKey) {
            this.directory = directory;
            this.fileKey = fileKey;
            this.marker = new File(directory, MediaStore.MEDIA_IGNORE_FILENAME);
        }

        String markerPath() { return marker.getAbsolutePath(); }

        boolean hasMarker() throws IOException {
            if (Files.notExists(marker.toPath(), LinkOption.NOFOLLOW_LINKS)) return false;
            BasicFileAttributes current = attributes(marker.toPath());
            if (!current.isRegularFile()) throw new IOException("无法确认 .nomedia 文件状态");
            if (seenMarker != null) requireSameFile(seenMarker, current);
            seenMarker = current;
            return true;
        }

        private static BasicFileAttributes attributes(Path path) throws IOException {
            return Files.readAttributes(path, BasicFileAttributes.class, LinkOption.NOFOLLOW_LINKS);
        }

        private BasicFileAttributes requireGameDirectory() throws IOException {
            BasicFileAttributes current = attributes(directory.toPath());
            if (!current.isDirectory() || fileKey == null || !fileKey.equals(current.fileKey())
                    || !directory.equals(directory.getCanonicalFile()))
                throw new IOException("游戏目录已变更");
            return current;
        }

        private static void requireSameFile(BasicFileAttributes before, BasicFileAttributes after) throws IOException {
            if (!after.isRegularFile() || before.fileKey() == null || !before.fileKey().equals(after.fileKey())
                    || before.size() != after.size() || !before.lastModifiedTime().equals(after.lastModifiedTime()))
                throw new IOException("相册刷新文件已变更");
        }

        private boolean matchesHeader(Path path, byte[] magic, Map<Path, BasicFileAttributes> checked)
                throws IOException {
            requireGameDirectory();
            BasicFileAttributes before = attributes(path);
            if (!before.isRegularFile() || before.size() < magic.length || before.size() > MAX_FILE_BYTES)
                return false;
            byte[] prefix = new byte[magic.length];
            try (InputStream input = Files.newInputStream(path, StandardOpenOption.READ, LinkOption.NOFOLLOW_LINKS)) {
                for (int n = 0; n < prefix.length;) {
                    int read = input.read(prefix, n, prefix.length - n);
                    if (read <= 0) throw new IOException("无法完整读取存档文件头");
                    n += read;
                }
            }
            if (!Arrays.equals(prefix, magic)) return false;
            BasicFileAttributes prior = checked.putIfAbsent(path, before);
            if (prior != null) requireSameFile(prior, before);
            return true;
        }

        /** Only for an explicit gallery action on the IO worker. MediaScanner needs
         * the paths of previously indexed thumbnails as well as the marker itself. */
        String[] refreshPaths() throws IOException {
            BasicFileAttributes root = requireGameDirectory();
            if (!hasMarker()) throw new IOException("缺少 .nomedia 标记");
            Map<Path, BasicFileAttributes> checked = new HashMap<>();
            checked.put(marker.toPath(), seenMarker);
            Map<String, Path> names = new HashMap<>();
            try (DirectoryStream<Path> entries = Files.newDirectoryStream(directory.toPath())) {
                int visited = 0;
                for (Path entry : entries) {
                    if (++visited > MAX_FILES) throw new IOException("游戏目录中的项目过多，无法刷新相册");
                    String name = entry.getFileName().toString();
                    if (!isCandidateOfficialName(name)) continue;
                    if (!directory.toPath().resolve(name).equals(entry) || names.put(name, entry) != null)
                        throw new IOException("无法确认存档文件路径");
                }
            } catch (DirectoryIteratorException error) {
                throw error.getCause();
            }

            // Match the official classifier's exact stem, extension and header rules.
            // Do not probe unrelated pictures or use the importer's subfolder fallback.
            TreeSet<String> thumbnails = new TreeSet<>(UTF8_BYTE_ORDER);
            for (Map.Entry<String, Path> entry : names.entrySet()) {
                String name = entry.getKey();
                if (!name.endsWith(".dat")) continue;
                String stem = name.substring(0, name.length() - 4);
                boolean slot = false;
                for (String suffix : SLOT_THUMBNAIL_SUFFIXES) {
                    Path image = names.get(stem + suffix);
                    if (image == null) continue;
                    if (!slot && !matchesHeader(entry.getValue(), MAGIC_BOWS, checked)) break;
                    slot = true;
                    if (matchesHeader(image, suffix.endsWith(".png") ? MAGIC_PNG : MAGIC_JPG, checked))
                        thumbnails.add(image.getFileName().toString());
                }
            }
            requireGameDirectory();
            for (Map.Entry<Path, BasicFileAttributes> entry : checked.entrySet())
                requireSameFile(entry.getValue(), attributes(entry.getKey()));
            if (!root.lastModifiedTime().equals(requireGameDirectory().lastModifiedTime()))
                throw new IOException("游戏目录已变更");
            String[] result = new String[1 + thumbnails.size()];
            result[0] = markerPath();
            int index = 1;
            for (String name : thumbnails) result[index++] = names.get(name).toString();
            return result;
        }

        boolean createMarker(GalleryFolder current) throws IOException {
            if (current == null || !directory.equals(current.directory) || !Objects.equals(fileKey, current.fileKey))
                throw new IOException("游戏目录已变更");
            requireGameDirectory();
            boolean created;
            try {
                Files.createFile(marker.toPath());
                created = true;
            } catch (FileAlreadyExistsException error) {
                created = false;
            }
            if (!hasMarker()) throw new IOException("无法确认 .nomedia 文件状态");
            current.seenMarker = seenMarker;
            return created;
        }
    }

    static File isolatedStoreDir(Context context, String treeUriString) {
        return new File(new File(context.getFilesDir(), "selenis"), LauncherActivity.sha256Hex(treeUriString));
    }

    /** Native save_key also validates the complete scoped path before commit. */
    static boolean isValidIsolatedKey(String path) {
        if (path == null || path.isEmpty()) return false;
        byte[] utf8 = path.getBytes(StandardCharsets.UTF_8);
        if (utf8.length == 0 || utf8.length > 1024 || !path.equals(new String(utf8, StandardCharsets.UTF_8)))
            return false;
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
            if (folded(part).startsWith(METADATA_PREFIX)) return false;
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
        boolean pending = hasPendingJournalFiles(storeDir);
        File owner = new File(storeDir, OWNER_FILE);
        try {
            if (!owner.isFile()) {
                String[] children = storeDir.list();
                if (children != null && (children.length == 0 || (children.length == 1 && LOCK_FILE.equals(children[0]))))
                    return SaveSummary.empty();
                throw new IOException("存档库缺少清单");
            }
            IsolatedManifest manifest = readIsolatedManifest(owner);
            List<DetectedFile> detected = new ArrayList<>();
            long total = 0;
            int[] counts = new int[FileKind.values().length];
            File root = storeDir.getCanonicalFile();
            for (String key : manifest.files) {
                if (!key.startsWith(SAVE_SUBDIR + "/")) throw new IOException("存在不属于当前隔离库的文件");
                String name = key.substring(SAVE_SUBDIR.length() + 1);
                File f = new File(root, key);
                if (!f.isFile() || !f.getCanonicalFile().equals(f)) throw new IOException("缺少存档文件：" + name);
                long size = f.length();
                if (size > MAX_TOTAL_BYTES - total) throw new IOException("隔离库容量异常");
                byte[] prefix = readFileHeader(f, 16);
                if (prefix.length != Math.min(size, 16L)) throw new IOException("无法完整读取：" + name);
                FileKind kind = classifyIsolatedFile(name, prefix, prefix.length, size);
                detected.add(new DetectedFile(name, kind, size, null, f, prefix));
                counts[kind.ordinal()]++;
                total += size;
            }
            return new SaveSummary(counts[0], counts[1] + counts[2], counts[3], counts[4], counts[5],
                    total, pending, false, SAVE_SUBDIR, detected);
        } catch (IOException | RuntimeException error) {
            LauncherWarning.SAVE_HEADER.report(error);
            return new SaveSummary(0, 0, 0, 0, 0, 0, pending, true, "", Collections.emptyList());
        }
    }

    static FileKind classifyIsolatedFile(String name, byte[] header, int hLen, long size) {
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
        try {
            SaveSummary fallback = scanLocalDirExact(folder, "");
            if (fallback.hasSlotSaves() || fallback.isBackup()) return fallback;
            for (String sub : new String[]{"save", "savedata"}) {
                File child = new File(folder, sub);
                if (child.isDirectory()) {
                    SaveSummary scan = scanLocalDirExact(child, sub);
                    if (scan.hasSlotSaves() || scan.isBackup()) return scan;
                    if (!fallback.hasAnySaves()) fallback = scan;
                }
            }
            return fallback;
        } catch (IOException | RuntimeException error) {
            return SaveSummary.incomplete(error.getMessage());
        }
    }

    private static SaveSummary scanLocalDirExact(File folder, String label) throws IOException {
        File[] entries = folder.listFiles();
        if (entries == null) throw new IOException("存档目录暂时无法读取");
        boolean backup = new File(folder, SaveBackup.INDEX).isFile();
        List<CandidateItem> candidates = new ArrayList<>();
        CandidateItem index = null;
        for (File f : entries) {
            if (!Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS)) continue;
            String name = f.getName();
            if (!backup && !isCandidateOfficialName(name)) continue;
            CandidateItem file = new CandidateItem(name, f.length(), null, f);
            if (name.equals(SaveBackup.INDEX)) index = file;
            else candidates.add(file);
            if (candidates.size() > MAX_FILES) throw new IOException("存档目录文件过多");
        }
        if (backup && index == null) throw new IOException("无法读取备份索引");
        if (index != null) return SaveBackup.scan(null,index,candidates,label);
        return classifyOfficialCandidates(candidates, label, (item, max) -> {
            try (InputStream in = new FileInputStream(item.localFile)) {
                return readHeader(in, item, max);
            }
        });
    }

    static SaveSummary scanSafTreeForOfficialSaves(Context context, Uri tree) {
        return scanSaf(context, tree, false);
    }

    static SaveSummary scanPickedBackup(Context context, Uri tree) {
        return scanSaf(context, tree, true);
    }

    private static SaveSummary scanSaf(Context context, Uri tree, boolean allowBackup) {
        if (context == null || tree == null) return SaveSummary.empty();
        try {
            ContentResolver resolver = context.getContentResolver();
            String root = DocumentsContract.getTreeDocumentId(tree);
            Map<String, String> dirs = new LinkedHashMap<>();
            SaveSummary fallback = scanSafDirExact(resolver, tree, root, "", dirs, allowBackup);
            if (fallback.hasSlotSaves() || fallback.isBackup()) return fallback;
            for (String sub : new String[]{"save", "savedata"}) {
                String subId = dirs.get(sub);
                if (subId == null) continue;
                SaveSummary scan = scanSafDirExact(resolver, tree, subId, sub, null, allowBackup);
                if (scan.hasSlotSaves() || scan.isBackup()) return scan;
                if (!fallback.hasAnySaves()) fallback = scan;
            }
            return fallback;
        } catch (IOException | RuntimeException error) {
            LauncherWarning.SAVE_QUERY.report(error);
            return SaveSummary.incomplete(error.getMessage());
        }
    }

    private static SaveSummary scanSafDirExact(ContentResolver resolver, Uri tree, String parent, String sub,
                                               Map<String,String> dirs, boolean allowBackup) throws IOException {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parent);
        String[] cols = {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE,
                DocumentsContract.Document.COLUMN_SIZE};
        List<CandidateItem> files = new ArrayList<>();
        CandidateItem index = null;
        try (Cursor c = resolver.query(children, cols, null, null, null)) {
            SelenisPlayerActivity.requireCompleteDocuments(c);
            while (c.moveToNext()) {
                String id = c.getString(0), name = c.getString(1);
                if (name == null || name.isEmpty() || id == null || id.isEmpty())
                    throw new IOException("文件提供方返回了不完整的存档列表");
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(c.getString(2))) {
                    String key = folded(name);
                    if (dirs != null && ("save".equals(key) || "savedata".equals(key))
                            && dirs.putIfAbsent(key, id) != null) throw new IOException("存在同名存档目录：" + name);
                    continue;
                }
                if (!allowBackup && !isCandidateOfficialName(name)) continue;
                CandidateItem file = new CandidateItem(name, c.isNull(3) ? -1L : c.getLong(3),
                        DocumentsContract.buildDocumentUriUsingTree(tree,id), null);
                if (allowBackup && name.equals(SaveBackup.INDEX)) {
                    if (index != null) throw new IOException("存在同名备份索引");
                    index = file;
                } else {
                    files.add(file);
                    if (files.size() > MAX_FILES) throw new IOException("存档目录文件过多");
                }
            }
            SelenisPlayerActivity.requireCompleteDocuments(c);
        }
        if (index != null) return SaveBackup.scan(resolver, index, files, sub);
        if (allowBackup) files.removeIf(file -> !isCandidateOfficialName(file.name));
        return classifyOfficialCandidates(files, sub, (item, max) -> {
            try (InputStream in = resolver.openInputStream(item.safUri)) {
                return readHeader(in, item, max);
            }
        });
    }

    private static byte[] readHeader(InputStream in, CandidateItem item, int max) throws IOException {
        if (in == null) throw new IOException("无法读取存档：" + item.name);
        byte[] data = new byte[max];
        int offset = 0;
        while (offset < max) {
            int n = in.read(data, offset, max - offset);
            if (n < 0) break;
            if (n == 0) throw new IOException("读取中断：" + item.name);
            offset += n;
        }
        if (item.size >= 0 && offset != Math.min(max, item.size)) throw new IOException("存档大小已变化：" + item.name);
        return Arrays.copyOf(data, offset);
    }

    private static boolean isCandidateOfficialName(String name) {
        if (name == null || name.isEmpty() || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0) return false;
        if (!isValidIsolatedKey(SAVE_SUBDIR + "/" + name)) return false;
        String lower = name.toLowerCase(Locale.ROOT);
        return lower.endsWith(".dat") || lower.endsWith(".png")
                || lower.endsWith(".jpg") || lower.endsWith(".jpeg");
    }

    static final class CandidateItem {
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
        byte[] readHeader(CandidateItem item, int maxBytes) throws IOException;
    }

    /** Ordinary game directories contribute recognized native files only. */
    private static SaveSummary classifyOfficialCandidates(List<CandidateItem> candidates,
                                                          String subLabel,
                                                          HeaderReader reader) throws IOException {
        if (candidates.isEmpty()) return SaveSummary.empty();
        Map<String, CandidateItem> byName = new HashMap<>(candidates.size() * 2);
        List<CandidateItem> datCandidates = new ArrayList<>();
        for (CandidateItem item : candidates) {
            if (byName.put(item.name, item) != null)
                throw new IOException("文件提供方返回了同名存档：" + item.name);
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
            byte[] header = reader.readHeader(item, 16);
            if (item.size > MAX_FILE_BYTES) {
                if (matchesPrefix(header, header.length, 0, MAGIC_BOWS) || item.name.equals("saveg.dat")
                        || item.name.equals("system.dat")) throw new IOException("单个存档超过 64 MiB：" + item.name);
                continue;
            }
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
            for (String ext : SLOT_THUMBNAIL_SUFFIXES) {
                String thumbName = stem + ext;
                CandidateItem item = byName.get(thumbName);
                if (item == null || item.size > MAX_FILE_BYTES || accepted.containsKey(thumbName)) continue;
                byte[] header = reader.readHeader(item, 8);
                byte[] expected = folded(ext).endsWith(".png") ? MAGIC_PNG : MAGIC_JPG;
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
        SaveSummary result = new SaveSummary(slots, sys, pluto, thumbs, 0, totalBytes, false, false, subLabel, ordered);
        String issue = result.conflictError(null);
        if (issue != null) throw new IOException(issue);
        return result;
    }

    /** Parse ".selenis-isolated-owner" binary manifest matching C++ ManifestReader (isolated_file_store.cpp:107-166). */
    static IsolatedManifest readIsolatedManifest(File ownerFile) throws IOException {
        if (!Files.isRegularFile(ownerFile.toPath(), LinkOption.NOFOLLOW_LINKS)
                || ownerFile.length() > MAX_MANIFEST_BYTES) throw new IOException("隔离清单不可读或超过 16 MiB");
        byte[] data = Files.readAllBytes(ownerFile.toPath());
        return parseIsolatedManifestBytes(data);
    }

    static IsolatedManifest parseIsolatedManifestBytes(byte[] data) throws IOException {
        if (data == null || data.length > MAX_MANIFEST_BYTES || data.length < OWNER_HEADER.length + 8) {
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
        Set<String> seen = new HashSet<>();
        String prev = null;
        for (long i = 0; i < dirCount; i++) {
            if (pos + 4 > data.length) throw new IOException("隔离存档清单目录项截断");
            long len = readU32LE(data, pos); pos += 4;
            if (len <= 0 || len > 1024 || pos + len > data.length) {
                throw new IOException("隔离存档清单目录键长度无效");
            }
            String key = StandardCharsets.UTF_8.newDecoder()
                    .decode(java.nio.ByteBuffer.wrap(data, pos, (int) len)).toString();
            if (!seen.add(folded(key))) throw new IOException("存档路径大小写冲突：" + key);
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
            String key = StandardCharsets.UTF_8.newDecoder()
                    .decode(java.nio.ByteBuffer.wrap(data, pos, (int) len)).toString();
            if (!seen.add(folded(key))) throw new IOException("存档路径大小写冲突：" + key);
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

    /** Encode the shared v1 owner format for interoperability checks. */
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
        Set<String> seen = new HashSet<>();
        long bytes = OWNER_HEADER.length + 8;
        for (Set<String> group : Arrays.asList(sortedDirs, sortedFiles)) {
            for (String key : group) {
                if (!seen.add(folded(key))) throw new IOException("存档路径大小写冲突：" + key);
                bytes += 4 + key.getBytes(StandardCharsets.UTF_8).length;
                if (bytes > MAX_MANIFEST_BYTES) throw new IOException("隔离清单超过 16 MiB");
            }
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
        try { SelenisPlayerActivity.ensureNativeLoaded(); }
        catch (LinkageError e) { throw new IOException("无法加载存档内核", e); }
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

    /** Only the standalone launcher needs this bridge. The Rust owner validates
     * the batch under its existing store lock, including typed BOW and Pluto reads. */
    private static native void nativeCommitImport(byte[] store, byte[] staging, byte[] plan) throws IOException;

    private static int kindOf(DetectedFile f) throws IOException {
        switch (f.kind) {
            case BOWS_SLOT: return 1;
            case BOWG_GLOBAL: return 2;
            case BOWX_SYSTEM: return 3;
            case PLUTO_TABLE: return f.digest == null ? 4 : 7;
            case THUMBNAIL: return 5;
            default:
                if (f.digest != null) return 0;
                throw new IOException("普通存档导入不接受此文件：" + f.name);
        }
    }

    private static void member(ByteArrayOutputStream plan, String name, int type, boolean replace)
            throws IOException {
        if (!isValidIsolatedKey(SAVE_SUBDIR + "/" + name)) throw new IOException("存档路径无效：" + name);
        byte[] key = name.getBytes(StandardCharsets.UTF_8);
        if (plan.size() + 5 + key.length > 2 * MAX_MANIFEST_BYTES) throw new IOException("导入计划过大");
        plan.write(type | (replace ? 128 : 0));
        writeU32LE(plan, key.length);
        plan.write(key);
    }

    private static long stageOne(DetectedFile f, File tmp, StreamOpener opener, byte[] buf, long remaining)
            throws IOException {
        java.security.MessageDigest digest = SaveBackup.digest();
        long written = 0;
        try (InputStream in = opener.open(f); FileOutputStream out = new FileOutputStream(tmp)) {
            if (in == null) throw new IOException("无法读取源存档：" + f.name);
            int n;
            while ((n = in.read(buf)) != -1) {
                if (n == 0) throw new IOException("读取存档时中断：" + f.name);
                written += n;
                if (written > remaining || (f.size >= 0 && written > f.size))
                    throw new IOException("存档超过预期长度或容量限制：" + f.name);
                if (f.digest != null) digest.update(buf, 0, n);
                out.write(buf, 0, n);
            }
            out.getFD().sync();
        }
        if (written != tmp.length() || (f.size >= 0 && written != f.size)
                || (f.digest != null && !Arrays.equals(digest.digest(), f.digest)))
            throw new IOException("存档不完整或备份内容发生变化：" + f.name);
        byte[] header = readFileHeader(tmp, Math.max(f.prefix.length, 16));
        if (header.length != Math.min(written, Math.max(f.prefix.length, 16))
                || !matchesPrefix(header, header.length, 0, f.prefix)
                || classifyIsolatedFile(f.name, header, header.length, written) != f.kind)
            throw new IOException("存档内容在扫描后发生变化：" + f.name);
        if (f.size < 0 && (f.kind == FileKind.THUMBNAIL || f.kind == FileKind.PLUTO_TABLE))
            verifyCopy(tmp, opener.open(f), written, buf);
        return written;
    }

    static TransferResult importOfficialSavesToIsolatedCore(File storeDir, File stagingRoot, SaveSummary source,
                                                            Set<String> approved, StreamOpener opener) throws IOException {
        if (storeDir == null || stagingRoot == null || source == null || !source.hasAnySaves())
            throw new IOException("请选择有效的存档目录");
        try (SelenisPlayerActivity.StoreLease lease = SelenisPlayerActivity.reserveSaveTransfer(storeDir)) {
            File destination = lease.directory();
            SaveSummary existing = inspectIsolatedStore(destination);
            if (existing.hasPendingJournal || existing.manifestCorrupt)
                throw new IOException("请切到隔离模式，启动该游戏一次以恢复存档后再导入");
            String error = source.conflictError(existing);
            if (error != null) throw new IOException(error);
            Set<String> conflicts = source.conflictsWith(existing);
            if (!conflicts.equals(approved)) throw new IOException("存档有变化，请重新确认覆盖范围");
            if (source.totalFiles() > MAX_FILES || source.totalBytes > MAX_TOTAL_BYTES)
                throw new IOException("导入文件数量或容量超过限制");
            Set<String> stale = source.stalePictures(existing);
            ByteArrayOutputStream plan = new ByteArrayOutputStream();
            writeU32LE(plan, source.totalFiles() + stale.size());
            for (DetectedFile file : source.files) {
                if (file.digest == null && !isCandidateOfficialName(file.name))
                    throw new IOException("无效的官核存档文件名：" + file.name);
                member(plan, file.name, kindOf(file), conflicts.contains(file.name));
            }
            for (String thumbnail : stale) member(plan,thumbnail,6,true);

            Files.createDirectories(stagingRoot.toPath());
            File batch = Files.createTempDirectory(stagingRoot.toPath(), "batch-").toFile();
            try {
                byte[] buffer = new byte[64 * 1024];
                long total = 0;
                for (int i = 0; i < source.totalFiles(); i++) {
                    File file = new File(batch, "f-" + i + ".part");
                    total += stageOne(source.files.get(i), file, opener, buffer, MAX_TOTAL_BYTES - total);
                }
                SaveSummary current = inspectIsolatedStore(destination);
                if (current.hasPendingJournal || current.manifestCorrupt || source.conflictError(current) != null
                        || !conflicts.equals(source.conflictsWith(current)))
                    throw new IOException("导入期间存档有变化，请重新确认");
                try {
                    nativeCommitImport(destination.getPath().getBytes(StandardCharsets.UTF_8),
                            batch.getCanonicalPath().getBytes(StandardCharsets.UTF_8), plan.toByteArray());
                } catch (LinkageError errorLoading) {
                    throw new IOException("当前内核不支持完整的存档导入，请更新播放器", errorLoading);
                }
                return new TransferResult(source.totalFiles(), source.slotCount, total);
            } finally {
                deleteQuietly(batch);
            }
        }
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

    private static byte[] verifyCopy(File original, InputStream copy, long length, byte[] buffer) throws IOException {
        java.security.MessageDigest digest = SaveBackup.digest();
        if (copy == null) throw new IOException("无法读回文件：" + original.getName());
        try (InputStream in = copy; java.io.DataInputStream expected =
                new java.io.DataInputStream(new FileInputStream(original))) {
            byte[] other = new byte[buffer.length];
            long remaining = length;
            int n;
            while ((n = in.read(buffer)) != -1) {
                if (n == 0 || n > remaining) throw new IOException("文件长度异常：" + original.getName());
                expected.readFully(other, 0, n);
                digest.update(buffer, 0, n);
                for (int i = 0; i < n; ++i) {
                    if (buffer[i] != other[i]) throw new IOException("文件校验失败：" + original.getName());
                }
                remaining -= n;
            }
            if (remaining != 0 || expected.read() != -1)
                throw new IOException("文件内容不完整：" + original.getName());
        }
        return digest.digest();
    }

    private static boolean isEmptySafDirectory(ContentResolver resolver, Uri tree, String id) throws IOException {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        try (Cursor c = resolver.query(children, new String[]{DocumentsContract.Document.COLUMN_DOCUMENT_ID},
                null, null, null)) {
            SelenisPlayerActivity.requireCompleteDocuments(c);
            boolean empty = !c.moveToNext();
            SelenisPlayerActivity.requireCompleteDocuments(c);
            return empty;
        }
    }

    private static final class OutputBatch {
        final Uri tree;
        final ContentResolver resolver;
        final List<Uri> created = new ArrayList<>();
        final Set<String> ids = new HashSet<>();
        Uri parent;
        Uri folder;
        String subfolder = "";

        OutputBatch(ContentResolver resolver, Uri tree) {
            this.tree = tree;
            this.resolver = resolver;
            String id = DocumentsContract.getTreeDocumentId(tree);
            ids.add(id);
            parent = DocumentsContract.buildDocumentUriUsingTree(tree, id);
        }

        void begin() throws IOException {
            if (isEmptySafDirectory(resolver, tree, DocumentsContract.getDocumentId(parent))) return;
            subfolder = "Selenis-" + System.currentTimeMillis() + "-" + java.util.UUID.randomUUID().toString().substring(0,8);
            parent = create(subfolder, true);
            if (!isEmptySafDirectory(resolver, tree, DocumentsContract.getDocumentId(parent)))
                throw new IOException("无法建立独立备份目录");
        }

        Uri create(String name, boolean directory) throws IOException {
            String mime = directory ? DocumentsContract.Document.MIME_TYPE_DIR : mimeTypeFor(name);
            Uri item = DocumentsContract.createDocument(resolver, parent, mime, name);
            if (item == null) throw new IOException("无法创建备份：" + name);
            String id = DocumentsContract.getDocumentId(item);
            if (id == null || !Objects.equals(item.getAuthority(), tree.getAuthority()) || !ids.add(id))
                throw new IOException("文件提供方返回了重复或无效的文档");
            // Register the new item before querying the name: providers may rename
            // it, or fail the very next query even after a successful create.
            if (directory) folder = item;
            else created.add(item);
            try (Cursor c = resolver.query(item, new String[]{DocumentsContract.Document.COLUMN_DISPLAY_NAME},
                    null, null, null)) {
                SelenisPlayerActivity.requireCompleteDocuments(c);
                if (!c.moveToNext() || !name.equals(c.getString(0)))
                    throw new IOException("文件提供方未保留存档名称：" + name);
            }
            return item;
        }

        private void discard(Uri item) throws IOException {
            if (!DocumentsContract.deleteDocument(resolver, item)) throw new IOException("备份暂存项未移除");
        }

        void cancel(Throwable cause) {
            for (int i = created.size() - 1; i >= 0; --i) {
                try { discard(created.get(i)); }
                catch (IOException | RuntimeException failure) { cause.addSuppressed(failure); }
            }
            if (folder != null) {
                try {
                    if (isEmptySafDirectory(resolver, tree, DocumentsContract.getDocumentId(folder))) discard(folder);
                } catch (IOException | RuntimeException failure) { cause.addSuppressed(failure); }
            }
        }

        void finish(Uri marker, byte[] index) throws IOException {
            try (OutputStream out = resolver.openOutputStream(marker,"w")) {
                if (out == null) throw new IOException("无法写入备份索引");
                out.write(index);
            }
            try (InputStream check = resolver.openInputStream(marker)) {
                if (check == null) throw new IOException("无法校验备份索引");
                byte[] chunk = new byte[65536];
                int at = 0, n;
                while ((n = check.read(chunk)) != -1) {
                    if (n == 0 || n > index.length - at) throw new IOException("备份索引长度异常");
                    for (int j = 0; j < n; ++j) {
                        if (index[at++] != chunk[j]) throw new IOException("备份索引写入不完整");
                    }
                }
                if (at != index.length) throw new IOException("备份索引被截断");
            }
        }
    }

    static TransferResult exportIsolatedSavesToSaf(Context context, File storeDir, Uri tree) throws IOException {
        try (SelenisPlayerActivity.StoreLease lease = SelenisPlayerActivity.reserveSaveTransfer(storeDir)) {
            SaveSummary source = exportSource(lease.directory());
            ContentResolver resolver = context.getContentResolver();
            OutputBatch batch = new OutputBatch(resolver, tree);
            byte[] buf = new byte[64 * 1024];
            List<byte[]> hashes = new ArrayList<>();
            try {
                batch.begin();
                // An unfilled index marks an interrupted export. Never offer a
                // subset of those files as an ordinary official save folder.
                Uri marker = batch.create(SaveBackup.INDEX, false);
                for (DetectedFile file : source.files) {
                    Uri target = batch.create(SaveBackup.physical(file.name,hashes.size()), false);
                    writeCopy(file, resolver.openOutputStream(target,"w"), buf);
                    hashes.add(verifyCopy(file.localFile, resolver.openInputStream(target), file.size, buf));
                }
                batch.finish(marker, SaveBackup.index(source,hashes));
            } catch (IOException | RuntimeException error) {
                batch.cancel(error);
                throw error;
            }
            return new TransferResult(source.totalFiles(),source.slotCount,source.totalBytes,batch.subfolder);
        }
    }

    static TransferResult exportIsolatedSavesToLocalDir(File storeDir, File destDir) throws IOException {
        try (SelenisPlayerActivity.StoreLease lease = SelenisPlayerActivity.reserveSaveTransfer(storeDir)) {
            SaveSummary source = exportSource(lease.directory());
            Files.createDirectories(destDir.toPath());
            byte[] buf = new byte[64 * 1024];
            List<byte[]> hashes = new ArrayList<>();
            List<File> created = new ArrayList<>();
            try {
                File index = new File(destDir, SaveBackup.INDEX);
                Files.createFile(index.toPath());
                created.add(index);
                for (DetectedFile file : source.files) {
                    File target = new File(destDir, SaveBackup.physical(file.name,hashes.size()));
                    OutputStream out = Files.newOutputStream(target.toPath(), StandardOpenOption.CREATE_NEW);
                    created.add(target);
                    writeCopy(file, out, buf);
                    hashes.add(verifyCopy(file.localFile, new FileInputStream(target), file.size, buf));
                }
                try (OutputStream out = Files.newOutputStream(index.toPath(),StandardOpenOption.WRITE)) {
                    out.write(SaveBackup.index(source,hashes));
                }
            } catch (IOException | RuntimeException error) {
                for (File target : created) {
                    try { Files.deleteIfExists(target.toPath()); }
                    catch (IOException | RuntimeException cleanup) { error.addSuppressed(cleanup); }
                }
                throw error;
            }
            return new TransferResult(source.totalFiles(),source.slotCount,source.totalBytes);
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
