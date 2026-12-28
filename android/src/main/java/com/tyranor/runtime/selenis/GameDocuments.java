// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import static android.provider.DocumentsContract.Document.*;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.AtomicFile;

import org.json.JSONObject;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.util.*;
import java.util.function.BooleanSupplier;

/** Read-only SAF mount. Seekable PFS volumes are reopened by the native owner
 * before returning from nativeCreate (or borrowed during nativeInspect). Loose
 * resources for the filename-based backends are mirrored into a private,
 * replaceable directory, separate from saves. */
final class GameDocuments implements AutoCloseable {
    private static final long INSPECT_MAX_FILE_BYTES = 2L * 1024L * 1024L;
    private static final int INSPECT_CONTENT_DEPTH = 6;
    private static final int MAX_DEPTH = 64;
    private static final int MAX_ENTRIES = 150000;

    final File directory;
    final List<byte[]> names = new ArrayList<>();
    final List<ParcelFileDescriptor> packs = new ArrayList<>();
    private final Set<String> seen = new HashSet<>();
    private final Set<String> visited = new HashSet<>();
    private final ContentResolver resolver;
    private final Uri tree;
    private final boolean inspectOnly;
    private final boolean prepareVolumes;
    private final File volumeDirectory;
    private final Set<String> selectedVolumes = new HashSet<>();
    private String movieDocument;
    private boolean hasSystem, hasModels, hasStartup, deferredIni;
    private final List<File> transientVolumes = new ArrayList<>();
    private final List<Volume> volumes = new ArrayList<>();
    private int pendingVolumes;
    private long pendingBytes;
    private boolean unknownVolumeLength;
    private static final long MAX_VOLUME_BYTES = 4L << 30;
    private static final long SPACE_MARGIN = 16L << 20;
    private final AtomicFile index;
    private final MirrorUpdate mirror;
    private JSONObject old, next = new JSONObject();
    private final BooleanSupplier cancelled;
    private final byte[] buffer = new byte[128 * 1024];

    static String id(String key) {
        try {
            byte[] bytes = MessageDigest.getInstance("SHA-256").digest(key.getBytes(StandardCharsets.UTF_8));
            StringBuilder result = new StringBuilder(64);
            for (byte b : bytes) result.append(Character.forDigit((b & 255) >> 4, 16)).append(Character.forDigit(b & 15, 16));
            return result.toString();
        } catch (java.security.NoSuchAlgorithmException e) { throw new AssertionError(e); }
    }

    GameDocuments(Context context, Uri tree, BooleanSupplier cancelled) throws IOException {
        this(context, tree, cancelled, false, false);
    }

    // The index is committed last. A cancelled scan may already have changed
    // some local files, so the next scan must not trust the old signatures.
    static final class MirrorUpdate {
        private final File marker;
        final boolean reusable;
        private boolean pending;

        MirrorUpdate(File marker) {
            this.marker = marker;
            pending = marker.exists();
            reusable = !pending;
        }

        void beforeChange() throws IOException {
            if (pending) return;
            if (!marker.createNewFile()) throw new IOException("无法标记资源更新");
            pending = true;
        }

        void commit() throws IOException {
            if (pending && !marker.delete()) throw new IOException("无法完成资源更新");
            pending = false;
        }
    }

    /** Lightweight read-only SAF mount for kernel nativeInspect (isolated under
     * game-inspect/<id>, never touching game-mounts/<id>): opens root .pfs*
     * read-only descriptors, mirrors debug/lua/index.lua and small startup/script/table
     * files under system/ (six levels, <= 2 MiB). Deeper entries, large files
     * and loose .psb models are name-only. Never copy model bodies or movie/.
     * Caller must close immediately after nativeInspect returns. */
    static GameDocuments forInspect(Context context, Uri tree, BooleanSupplier cancelled) throws IOException {
        return forInspect(context, tree, cancelled, false);
    }

    static GameDocuments forInspect(Context context, Uri tree, BooleanSupplier cancelled,
                                    boolean prepareVolumes) throws IOException {
        return new GameDocuments(context, tree, cancelled, true, prepareVolumes);
    }

    private GameDocuments(Context context, Uri tree, BooleanSupplier cancelled, boolean inspectOnly,
                          boolean prepareVolumes) throws IOException {
        this.tree = tree;
        this.cancelled = cancelled != null ? cancelled : () -> false;
        this.inspectOnly = inspectOnly;
        this.prepareVolumes = prepareVolumes;
        volumeDirectory = new File(new File(context.getNoBackupFilesDir(), "game-volumes"), id(tree.toString()));
        resolver = context.getContentResolver();
        String mountBucket = inspectOnly ? "game-inspect" : "game-mounts";
        directory = new File(new File(context.getNoBackupFilesDir(), mountBucket), id(tree.toString()));
        if (!inspectOnly) {
            if (!directory.mkdirs() && !directory.isDirectory()) throw new IOException("无法建立资源目录");
        }
        index = new AtomicFile(new File(directory, ".documents"));
        mirror = new MirrorUpdate(new File(directory, ".documents.dirty"));
        if (mirror.reusable && directory.isDirectory()) {
            try {
                old = new JSONObject(new String(index.readFully(), StandardCharsets.UTF_8));
            } catch (IOException | org.json.JSONException noIndex) {
                // A missing index on the first mount is expected. A damaged one
                // means we must rebuild and should make that cost diagnosable.
                if (new File(directory, ".documents").exists()
                        || new File(directory, ".documents.bak").exists())
                    HostWarning.INVALID_MIRROR_INDEX.report(noIndex);
                old = new JSONObject();
            }
        } else {
            old = new JSONObject();
        }
        try {
            scan(DocumentsContract.getTreeDocumentId(tree), "", 0);
            openVolumes();
            check();
            if (!inspectOnly || directory.isDirectory()) {
                // The provider may remove a loose file or start serving a former streamed
                // archive as a descriptor. Remove only files in this dedicated resource mirror.
                prune(directory, "");
                check();
                if (inspectOnly && next.length() == 0) {
                    index.delete();
                    mirror.commit();
                    File[] leftovers = directory.listFiles();
                    if (leftovers != null && leftovers.length == 0) {
                        directory.delete();
                    }
                } else {
                    if (!directory.isDirectory() && !directory.mkdirs() && !directory.isDirectory()) {
                        throw new IOException("无法建立资源目录");
                    }
                    byte[] encoded = next.toString().getBytes(StandardCharsets.UTF_8);
                    FileOutputStream out = index.startWrite();
                    try { out.write(encoded); index.finishWrite(out); }
                    catch (IOException e) { index.failWrite(out); throw e; }
                    // AtomicFile.finishWrite may log an unsuccessful rename
                    // instead of throwing. Never acknowledge a stale manifest.
                    if (mirror.pending) {
                        verifyIndex(encoded);
                        mirror.commit();
                    }
                }
            }
        } catch (Exception e) {
            close();
            if (e instanceof IOException) throw (IOException)e;
            throw new IOException("无法读取所选游戏目录", e);
        }
    }

    private void beforeMirrorChange() throws IOException {
        if (mirror.pending) return;
        if (!directory.isDirectory() && !directory.mkdirs() && !directory.isDirectory())
            throw new IOException("无法建立资源目录");
        mirror.beforeChange();
    }

    private void verifyIndex(byte[] expected) throws IOException {
        try (FileInputStream in = index.openRead()) {
            int offset = 0;
            while (offset < expected.length) {
                check();
                int n = in.read(buffer, 0, Math.min(buffer.length, expected.length - offset));
                if (n <= 0) throw new IOException("资源索引写入不完整");
                for (int i = 0; i < n; i++) {
                    if (buffer[i] != expected[offset++]) throw new IOException("资源索引尚未更新");
                }
            }
            if (in.read() != -1) throw new IOException("资源索引长度不符");
        }
    }

    boolean hasLooseFiles() {
        return next.length() > 0;
    }

    GameInspection pendingInspection() {
        if (pendingVolumes == 0) {
            if (deferredIni) return GameInspection.unavailable(
                    "散装 system.ini 超过 2 MiB，无法做轻量体检，启动时将由内核读取完整配置。");
            return null;
        }
        return GameInspection.needsLocalVolumes(packs.size() + pendingVolumes, pendingVolumes,
                                               pendingBytes, unknownVolumeLength);
    }

    private static boolean pack(String key) {
        int at = key.lastIndexOf(".pfs");
        if (at < 0) return false;
        String suffix = key.substring(at + 4);
        return suffix.isEmpty() || suffix.matches("\\.[0-9]{1,3}");
    }

    static boolean mountFull(String path, boolean folder) {
        if (path == null || path.isEmpty()) return false;
        if (path.startsWith("system/") || path.startsWith("movie/") || path.startsWith("image/fg/")) return true;
        if (folder) {
            return path.equals("system") || path.equals("movie")
                || path.equals("image") || path.equals("image/fg")
                || path.equals("debug") || path.equals("debug/lua");
        }
        return path.equals("macro.iet") || path.equals("system.ini") || path.equals("tag.ini")
            || path.equals("debug/lua/index.lua")
            || (path.indexOf('/') < 0 && pack(path.toLowerCase(Locale.ROOT)));
    }

    static boolean mountInspect(String path, boolean folder) {
        if (path == null || path.isEmpty()) return false;
        int depth = countSlashes(path);
        if (folder) {
            if (depth >= MAX_DEPTH) return false;
            if (path.equals("system") || path.startsWith("system/")) return true;
            if (path.equals("debug") || path.equals("debug/lua")) return true;
            if (path.equals("image") || path.equals("image/fg") || path.startsWith("image/fg/")) return true;
            return false;
        }
        String lower = path.toLowerCase(Locale.ROOT);
        if (depth == 0) {
            return path.equals("macro.iet") || path.equals("system.ini") || path.equals("tag.ini")
                || pack(lower);
        }
        if (depth > MAX_DEPTH) return false;
        if (path.equals("debug/lua/index.lua")) return true;
        // BOOT can name an exact file before the engine tries the .iet
        // suffix. Do not decide here which script extension a game needs.
        if (path.startsWith("system/")) return true;
        if (path.startsWith("image/fg/")) {
            return hasExtension(lower, ".psb");
        }
        return false;
    }

    static boolean isInspectPlaceholder(String path) {
        if (path == null) return false;
        return path.startsWith("image/fg/") && hasExtension(path.toLowerCase(Locale.ROOT), ".psb");
    }

    private static int countSlashes(String path) {
        int count = 0;
        for (int i = 0; i < path.length(); i++) {
            if (path.charAt(i) == '/') count++;
        }
        return count;
    }

    private static boolean hasExtension(String lower, String ext) {
        if (!lower.endsWith(ext)) return false;
        int nameStart = lower.lastIndexOf('/') + 1;
        return lower.length() - nameStart > ext.length();
    }

    private static boolean isSmallStartupExt(String lower) {
        return hasExtension(lower, ".iet") || hasExtension(lower, ".ini") || hasExtension(lower, ".lua")
            || hasExtension(lower, ".tbl") || hasExtension(lower, ".csv") || hasExtension(lower, ".asb");
    }

    private void check() throws IOException {
        if (cancelled.getAsBoolean()) throw new InterruptedIOException("已取消读取");
    }

    private void scan(String doc, String prefix, int depth) throws Exception {
        check();
        if (depth > MAX_DEPTH || visited.size() >= MAX_ENTRIES || !visited.add(doc))
            throw new IOException("游戏资源目录存在循环、过深或项目过多");
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, doc);
        String[] columns = {COLUMN_DOCUMENT_ID, COLUMN_DISPLAY_NAME, COLUMN_MIME_TYPE, COLUMN_SIZE, COLUMN_LAST_MODIFIED};
        try (Cursor c = resolver.query(children, columns, null, null, null)) {
            SelenisPlayerActivity.requireCompleteDocuments(c);
            while (c.moveToNext()) {
                check();
                String name = c.getString(1), child = c.getString(0);
                if (child == null || child.isEmpty() || name == null || name.isEmpty()
                    || name.equals(".") || name.equals("..")
                    || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0)
                    throw new IOException("游戏资源文件名无效");
                String path = prefix + name;
                boolean folder = MIME_TYPE_DIR.equals(c.getString(2));
                if (inspectOnly && folder && path.equals("movie")) {
                    if (movieDocument != null) throw new IOException("游戏目录中存在同名 movie 文件夹");
                    movieDocument = child;
                }
                if (inspectOnly && !folder && path.startsWith("system/")) hasSystem = true;
                boolean include = inspectOnly ? mountInspect(path, folder) : mountFull(path, folder);
                if (!include) continue;
                if (folder) { scan(child, path + "/", depth + 1); continue; }
                Uri uri = DocumentsContract.buildDocumentUriUsingTree(tree, child);
                if (!seen.add(path) || seen.size() > MAX_ENTRIES) throw new IOException("游戏资源目录项目重复或过多");
                long size = c.isNull(3) ? -1 : c.getLong(3);
                long modified = c.isNull(4) ? 0L : c.getLong(4);
                boolean rootPack = depth == 0 && pack(name.toLowerCase(Locale.ROOT));
                if (rootPack) {
                    if (volumes.size() >= 128) throw new IOException("游戏分卷过多");
                    volumes.add(new Volume(name, child, uri, size, modified));
                    continue;
                }
                if (inspectOnly) {
                    if (isInspectPlaceholder(path)) hasModels = true;
                    else if (!path.startsWith("system/")) hasStartup = true;
                }
                boolean placeholder = inspectOnly && nameOnly(path, size);
                File dest = new File(directory, path);
                String signature = child + "\n" + size + "\n" + modified;
                if (!placeholder && !(size >= 0 && modified > 0 && dest.isFile() && dest.length() == size
                        && signature.equals(old.optString(path, "")))) {
                    placeholder = !copy(uri, dest, size, inspectOnly ? INSPECT_MAX_FILE_BYTES : -1L);
                }
                if (placeholder) {
                    // A winning loose file must hide the older packed copy even
                    // when its text exceeds the inspection budget. Never publish
                    // these name-only entries into the real playback directory.
                    if (path.equals("system.ini")) deferredIni = true;
                    signature = "name-only\n" + signature;
                    if (!(dest.isFile() && dest.length() == 0L && signature.equals(old.optString(path, ""))))
                        writeEmptyPlaceholder(dest);
                }
                next.put(path, signature);
            }
            SelenisPlayerActivity.requireCompleteDocuments(c);
        }
    }

    static boolean nameOnly(String path, long size) {
        return isInspectPlaceholder(path) || size > INSPECT_MAX_FILE_BYTES
                || countSlashes(path) > INSPECT_CONTENT_DEPTH
                || (path.startsWith("system/") && !isSmallStartupExt(path.toLowerCase(Locale.ROOT)));
    }

    static int sourceCount(int family, boolean startup, boolean system, boolean models, boolean movie) {
        return family + (startup ? 1 : 0) + (system ? 1 : 0) + (models ? 1 : 0) + (movie ? 1 : 0);
    }

    GameInspection checkMountBudget(GameInspection result) throws IOException {
        if (!inspectOnly || !result.canLaunch) return result;
        int count = sourceCount(result.packCount, hasStartup, hasSystem, hasModels, false);
        if (count > 32 || (count == 32 && movieDocument != null && hasMovieFile(movieDocument, 1)))
            return GameInspection.hostIoError("分卷和散装资源合计超过 32 个挂载源，请检查目录和分卷。");
        return result;
    }

    // Only the last available mount needs a check. Never open the video data.
    private boolean hasMovieFile(String doc, int depth) throws IOException {
        if (depth > MAX_DEPTH || visited.size() >= MAX_ENTRIES || !visited.add(doc)) throw new IOException("影片目录过深或重复");
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, doc);
        String[] columns = {COLUMN_DOCUMENT_ID, COLUMN_MIME_TYPE};
        try (Cursor cursor = resolver.query(children, columns, null, null, null)) {
            SelenisPlayerActivity.requireCompleteDocuments(cursor);
            while (cursor.moveToNext()) {
                check();
                if (!MIME_TYPE_DIR.equals(cursor.getString(1)) || hasMovieFile(cursor.getString(0),depth + 1)) return true;
            }
            SelenisPlayerActivity.requireCompleteDocuments(cursor);
            return false;
        }
    }

    private static final class Volume {
        final String name, child, key;
        final Uri uri;
        final long size, modified;
        Volume(String name, String child, Uri uri, long size, long modified) {
            this.name = name;
            this.child = child;
            // Match packaged_game.cpp's ASCII-only folding.
            char[] folded = name.toCharArray();
            for (int i = 0; i < folded.length; ++i) {
                if (folded[i] >= 'A' && folded[i] <= 'Z') folded[i] += 'a' - 'A';
            }
            key = new String(folded);
            this.uri = uri;
            this.size = size;
            this.modified = modified;
        }
    }

    // Do not offer to copy an unrelated archive when root.pfs wins.
    // Only this unambiguous prefix is filtered here. Native mount still
    // decides all other families, numeric precedence and duplicate ordinals.
    private void openVolumes() throws IOException {
        if (volumes.isEmpty()) return;
        Set<String> namesSeen = new HashSet<>();
        boolean unique = true;
        for (Volume v : volumes) {
            if (!namesSeen.add(v.key)) unique = false;
        }
        // Leave ambiguous names intact so the kernel can reject them.
        boolean rootOnly = unique && namesSeen.contains("root.pfs");
        for (Volume v : volumes) {
            check();
            if (rootOnly && !(v.key.startsWith("root.pfs") && v.key.lastIndexOf(".pfs") == 4)) continue;
            if (!openPack(v.name, v.uri)) openLocalVolume(v.name, v.child, v.uri, v.size, v.modified);
        }
    }

    private boolean openPack(String name, Uri uri) throws IOException {
        ParcelFileDescriptor p = resolver.openFileDescriptor(uri, "r");
        if (p == null) throw new IOException("无法打开 " + name);
        boolean kept = false;
        try {
            if (!isSeekableRegularPack(p.getFileDescriptor())) return false;
            packs.add(p);
            names.add(name.getBytes(StandardCharsets.UTF_8));
            kept = true;
            return true;
        } finally {
            if (!kept) {
                closePack(p);
            }
        }
    }

    // A stream-only provider needs a local seekable file. A quick inspection
    // never starts a large copy. Only cache whole volumes with a stable identity;
    // stale or unknown metadata must not pin a different generation on launch.
    private void openLocalVolume(String name, String child, Uri uri, long size, long modified)
            throws IOException {
        final boolean reusable = size >= 7 && modified > 0;
        final File file = reusable ? new File(volumeDirectory,
                id(child.length() + ":" + child + name.length() + ":" + name + ":" + size + ":" + modified)) : null;
        if (file != null && file.isFile() && file.length() == size) {
            keepVolume(name, file);
            return;
        }
        // Direct launches must respect the same space and length limits as
        // preparation. The native mount duplicates the descriptor before close.
        if (size > MAX_VOLUME_BYTES) throw new IOException("单个分卷超过 4 GiB 限制");
        if (inspectOnly && !prepareVolumes) {
            ++pendingVolumes;
            if (size < 0) unknownVolumeLength = true;
            else pendingBytes += size;
            return;
        }
        check();
        if (!volumeDirectory.mkdirs() && !volumeDirectory.isDirectory())
            throw new IOException("无法建立分卷缓存目录");
        long limit = Math.min(MAX_VOLUME_BYTES, volumeDirectory.getUsableSpace() - SPACE_MARGIN);
        if (limit < 7 || size > limit) throw new IOException("本机空间不足，无法准备分卷");
        File temp = File.createTempFile(".volume-", ".partial", volumeDirectory);
        try {
            if (!streamTo(uri, temp, size, limit))
                throw new IOException("分卷超出可用空间或大小上限");
            if (temp.length() < 7) throw new IOException("游戏分卷不完整");
            check();
            if (file != null) {
                atomicReplace(temp, file);
                keepVolume(name, file);
            } else {
                keepVolume(name, temp);
                transientVolumes.add(temp);
            }
        } finally {
            if (!transientVolumes.contains(temp)) discardVolume(temp);
        }
    }

    private void keepVolume(String name, File file) throws IOException {
        byte[] key = name.getBytes(StandardCharsets.UTF_8);
        ParcelFileDescriptor pack = ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
        packs.add(pack);
        names.add(key);
        selectedVolumes.add(file.getName());
    }

    /**
     * Probe seekability directly on the SAF-granted FileDescriptor via fstat + pread,
     * matching native FilePackResources::Impl (fcntl + fstat64 + pread64). Never reopen
     * procfs fd paths, which fail with EACCES under Android scoped storage / FUSE.
     */
    private static boolean isSeekableRegularPack(FileDescriptor fd) {
        if (fd == null || !fd.valid()) return false;
        try {
            StructStat st = Os.fstat(fd);
            if (st == null || !OsConstants.S_ISREG(st.st_mode) || st.st_size < 7L) {
                return false;
            }
            byte[] tail = new byte[1];
            while (true) {
                try {
                    return Os.pread(fd, tail, 0, 1, st.st_size - 1L) == 1;
                } catch (ErrnoException e) {
                    if (e.errno == OsConstants.EINTR) continue;
                    if (e.errno != OsConstants.ESPIPE) HostWarning.DOCUMENT_PROBE.report(e);
                    return false;
                }
            }
        } catch (ErrnoException | InterruptedIOException | RuntimeException unavailable) {
            HostWarning.DOCUMENT_PROBE.report(unavailable);
            return false;
        }
    }

    private boolean copy(Uri uri, File dest, long expected, long maxBytes) throws IOException {
        beforeMirrorChange();
        File parent = dest.getParentFile();
        ensureParentDirectory(parent);
        File temp = File.createTempFile(".import-", ".partial", parent);
        try {
            if (!streamTo(uri, temp, expected, maxBytes)) return false;
            atomicReplace(temp, dest);
            return true;
        } finally { if (temp.exists()) temp.delete(); }
    }

    private boolean streamTo(Uri uri, File temp, long expected, long maxBytes) throws IOException {
        check();
        long total = 0L;
        try (InputStream in = resolver.openInputStream(uri); OutputStream out = new FileOutputStream(temp)) {
            if (in == null) throw new IOException("无法读取游戏资源");
            for (;;) {
                check();
                int count = in.read(buffer);
                if (count < 0) break;
                if (count == 0) throw new IOException("文件提供方未返回数据");
                if (expected >= 0 && count > expected - total)
                    throw new IOException("资源长度有变化，请重新打开");
                if (maxBytes >= 0 && count > maxBytes - total) return false;
                out.write(buffer, 0, count);
                total += count;
            }
        }
        check();
        if (expected >= 0 && temp.length() != expected) throw new IOException("资源长度有变化，请重新打开");
        return true;
    }

    private void writeEmptyPlaceholder(File dest) throws IOException {
        beforeMirrorChange();
        File parent = dest.getParentFile();
        ensureParentDirectory(parent);
        File temp = File.createTempFile(".placeholder-", ".partial", parent);
        try {
            atomicReplace(temp, dest);
        } finally {
            if (temp.exists()) temp.delete();
        }
    }

    private void ensureParentDirectory(File parent) throws IOException {
        if (parent == null) throw new IOException("无法建立资源目录");
        List<File> chain = new ArrayList<>();
        File cur = parent;
        while (cur != null && !cur.equals(directory)) {
            chain.add(cur);
            cur = cur.getParentFile();
        }
        if (cur == null) throw new IOException("无法建立资源目录");
        for (int i = chain.size() - 1; i >= 0; i--) {
            File node = chain.get(i);
            if (node.exists() && !node.isDirectory() && !node.delete()) {
                throw new IOException("无法建立资源目录");
            }
        }
        if (!parent.mkdirs() && !parent.isDirectory()) throw new IOException("无法建立资源目录");
    }

    private static void atomicReplace(File temp, File dest) throws IOException {
        if (dest.isDirectory()) {
            deleteTree(dest);
        }
        try {
            Files.move(temp.toPath(), dest.toPath(),
                    StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        } catch (java.nio.file.AtomicMoveNotSupportedException fallback) {
            Files.move(temp.toPath(), dest.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
    }

    private static void deleteTree(File target) throws IOException {
        if (target.isDirectory()) {
            File[] children = target.listFiles();
            if (children == null) throw new IOException("无法更新资源目录");
            for (File child : children) {
                deleteTree(child);
            }
        }
        if (target.exists() && !target.delete()) {
            throw new IOException("无法更新资源 " + target.getName());
        }
    }

    private void prune(File dir, String prefix) throws IOException {
        File[] entries = dir.listFiles();
        if (entries == null) throw new IOException("无法核对资源目录");
        for (File entry : entries) {
            check();
            String key = prefix + entry.getName();
            if (prefix.isEmpty() && entry.getName().startsWith(".documents")) continue;
            if (entry.isDirectory()) {
                prune(entry, key + "/");
                String[] list = entry.list();
                if (list != null && list.length == 0) {
                    beforeMirrorChange();
                    if (!entry.delete()) throw new IOException("无法更新目录 " + key);
                }
            } else if (!next.has(key)) {
                beforeMirrorChange();
                if (!entry.delete()) throw new IOException("无法更新资源 " + key);
            }
        }
    }

    int[] descriptors() {
        int[] result = new int[packs.size()];
        for (int i = 0; i < result.length; i++) result[i] = packs.get(i).getFd();
        return result;
    }

    // Called only after a full mount was accepted, with both the per-tree
    // inspection lock and the active game lease. Unknown files stay untouched.
    void retireSupersededVolumes() {
        if (inspectOnly || !volumeDirectory.isDirectory()) return;
        try {
            pruneVolumeCopies(volumeDirectory, selectedVolumes);
        } catch (IOException | RuntimeException error) {
            HostWarning.TEMP_VOLUME_DELETE.report(error);
        }
    }

    static void pruneVolumeCopies(File dir, Set<String> keep) throws IOException {
        if (!dir.getAbsoluteFile().equals(dir.getCanonicalFile())) throw new IOException("分卷缓存路径异常");
        File[] entries = dir.listFiles();
        if (entries == null) throw new IOException("无法核对分卷缓存");
        for (File f : entries) {
            String name = f.getName();
            if (!keep.contains(name) && name.matches("[a-f0-9]{64}|[.]volume-[0-9]{1,20}[.]partial"))
                cachedFile(dir, f, true);
        }
    }

    private static void closePack(ParcelFileDescriptor fd) {
        try { fd.close(); }
        catch (IOException error) { HostWarning.DOCUMENT_CLOSE.report(error); }
    }

    private static void discardVolume(File file) {
        if (file.exists() && !file.delete()) HostWarning.TEMP_VOLUME_DELETE.report(null);
    }

    // Only the disposable resource files under this tree's no-backup
    // directories. Never enumerate files/selenis, an external tree, or a
    // directory passed by the caller. An entry outside the mirror index is
    // left alone, including any unexpected files in a managed directory.
    static long resourceCache(Context context, String key, boolean remove) throws IOException {
        if (!key.matches("[a-f0-9]{64}")) throw new IOException("无效的资源目录标识");
        File root = context.getNoBackupFilesDir().getCanonicalFile();
        long bytes = 0;
        for (String bucket : new String[]{"game-volumes", "game-inspect", "game-mounts"}) {
            File folder = new File(new File(root, bucket), key);
            if (!folder.isDirectory()) continue;
            if (!folder.equals(folder.getCanonicalFile())) throw new IOException("资源缓存目录指向了其他位置");
            if (bucket.equals("game-volumes")) {
                File[] files = folder.listFiles();
                if (files == null) throw new IOException("无法读取分卷缓存");
                for (File file : files) {
                    // Hard process termination can strand a createTempFile
                    // copy before the mount gets a chance to run its finally.
                    if (file.getName().matches("[a-f0-9]{64}|[.]volume-[0-9]{1,20}[.]partial"))
                        bytes += cachedFile(folder, file, remove);
                }
                continue;
            }
            File manifest = new File(folder, ".documents");
            if (!Files.isRegularFile(manifest.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
            if (manifest.length() > (16L << 20)) throw new IOException("资源索引过大，已保留缓存");
            try {
                JSONObject entries = new JSONObject(new String(Files.readAllBytes(manifest.toPath()), StandardCharsets.UTF_8));
                for (Iterator<String> it = entries.keys(); it.hasNext();) {
                    String path = it.next();
                    if (!mountFull(path, false) && !mountInspect(path, false)) continue;
                    bytes += cachedFile(folder, new File(folder, path), remove);
                }
            } catch (org.json.JSONException error) {
                throw new IOException("资源索引损坏，无法核对缓存", error);
            }
        }
        return bytes;
    }

    private static long cachedFile(File parent, File file, boolean remove) throws IOException {
        if (Thread.currentThread().isInterrupted()) throw new InterruptedIOException("清理已取消");
        if (!file.toPath().startsWith(parent.toPath()) || !file.equals(file.getCanonicalFile()))
            throw new IOException("资源缓存路径异常");
        if (!Files.isRegularFile(file.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS)) return 0;
        long length = file.length();
        if (remove) Files.delete(file.toPath());
        return length;
    }

    @Override public void close() {
        for (ParcelFileDescriptor fd : packs) closePack(fd);
        for (File file : transientVolumes) discardVolume(file);
        transientVolumes.clear();
        packs.clear();
    }
}
