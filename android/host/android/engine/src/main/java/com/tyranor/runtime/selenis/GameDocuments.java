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
    private static final int INSPECT_MAX_DEPTH = 6;

    final File directory;
    final List<byte[]> names = new ArrayList<>();
    final List<ParcelFileDescriptor> packs = new ArrayList<>();
    private final Set<String> seen = new HashSet<>();
    private final Set<String> visited = new HashSet<>();
    private final ContentResolver resolver;
    private final Uri tree;
    private final boolean inspectOnly;
    private final AtomicFile index;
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
        this(context, tree, cancelled, false);
    }

    /** Lightweight read-only SAF mount for kernel nativeInspect (isolated under
     * game-inspect/<id>, never touching game-mounts/<id>): opens root .pfs*
     * read-only descriptors, mirrors debug/lua/index.lua and small startup/script/table
     * files under system/ (bounded depth, <= 2 MiB), and creates 0-byte placeholders
     * for loose .psb models under image/fg/ without copying model bodies or movie/.
     * Caller must close immediately after nativeInspect returns. */
    static GameDocuments forInspect(Context context, Uri tree, BooleanSupplier cancelled) throws IOException {
        return new GameDocuments(context, tree, cancelled, true);
    }

    private GameDocuments(Context context, Uri tree, BooleanSupplier cancelled, boolean inspectOnly) throws IOException {
        this.tree = tree;
        this.cancelled = cancelled != null ? cancelled : () -> false;
        this.inspectOnly = inspectOnly;
        resolver = context.getContentResolver();
        String mountBucket = inspectOnly ? "game-inspect" : "game-mounts";
        directory = new File(new File(context.getNoBackupFilesDir(), mountBucket), id(tree.toString()));
        if (!inspectOnly) {
            if (!directory.mkdirs() && !directory.isDirectory()) throw new IOException("无法建立资源目录");
        }
        index = new AtomicFile(new File(directory, ".documents"));
        if (directory.isDirectory()) {
            try {
                old = new JSONObject(new String(index.readFully(), StandardCharsets.UTF_8));
            } catch (IOException | org.json.JSONException noIndex) { old = new JSONObject(); }
        } else {
            old = new JSONObject();
        }
        try {
            scan(DocumentsContract.getTreeDocumentId(tree), "", 0);
            if (!inspectOnly || directory.isDirectory()) {
                // The provider may remove a loose file or start serving a former streamed
                // archive as a descriptor. Remove only files in this dedicated resource mirror.
                prune(directory, "");
                if (inspectOnly && next.length() == 0) {
                    index.delete();
                    File[] leftovers = directory.listFiles();
                    if (leftovers != null && leftovers.length == 0) {
                        directory.delete();
                    }
                } else {
                    if (!directory.isDirectory() && !directory.mkdirs() && !directory.isDirectory()) {
                        throw new IOException("无法建立资源目录");
                    }
                    FileOutputStream out = index.startWrite();
                    try { out.write(next.toString().getBytes(StandardCharsets.UTF_8)); index.finishWrite(out); }
                    catch (IOException e) { index.failWrite(out); throw e; }
                }
            }
        } catch (Exception e) {
            close();
            if (e instanceof IOException) throw (IOException)e;
            throw new IOException("无法读取所选游戏目录", e);
        }
    }

    boolean hasLooseFiles() {
        return next.length() > 0;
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
            if (depth >= INSPECT_MAX_DEPTH) return false;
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
        if (depth > INSPECT_MAX_DEPTH) return false;
        if (path.equals("debug/lua/index.lua")) return true;
        if (path.startsWith("system/")) {
            return isSmallStartupExt(lower);
        }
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
        if (depth > 64 || !visited.add(doc)) throw new IOException("游戏资源目录存在循环或过深");
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, doc);
        String[] columns = {COLUMN_DOCUMENT_ID, COLUMN_DISPLAY_NAME, COLUMN_MIME_TYPE, COLUMN_SIZE, COLUMN_LAST_MODIFIED};
        try (Cursor c = resolver.query(children, columns, null, null, null)) {
            if (c == null) throw new IOException("所选文件夹暂时无法读取");
            while (c.moveToNext()) {
                check();
                String name = c.getString(1), child = c.getString(0);
                if (child == null || child.isEmpty() || name == null || name.isEmpty()
                    || name.equals(".") || name.equals("..")
                    || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0)
                    throw new IOException("游戏资源文件名无效");
                String path = prefix + name;
                boolean folder = MIME_TYPE_DIR.equals(c.getString(2));
                boolean include = inspectOnly ? mountInspect(path, folder) : mountFull(path, folder);
                if (!include) continue;
                if (folder) { scan(child, path + "/", depth + 1); continue; }
                Uri uri = DocumentsContract.buildDocumentUriUsingTree(tree, child);
                if (!seen.add(path) || seen.size() > 150000) throw new IOException("游戏资源目录项目重复或过多");
                long size = c.isNull(3) ? -1 : c.getLong(3);
                long modified = c.isNull(4) ? 0L : c.getLong(4);
                boolean rootPack = depth == 0 && pack(name.toLowerCase(Locale.ROOT));
                if (rootPack) {
                    if (openPack(name, uri)) continue;
                    // During quick inspection, never stream-copy unseekable multi-GB archives.
                    if (inspectOnly) continue;
                }
                boolean placeholder = inspectOnly && isInspectPlaceholder(path);
                if (inspectOnly && !placeholder && size > INSPECT_MAX_FILE_BYTES) continue;
                File dest = new File(directory, path);
                String signature = placeholder
                        ? ("placeholder\n" + child + "\n" + size + "\n" + modified)
                        : (child + "\n" + size + "\n" + modified);
                if (placeholder) {
                    if (!(dest.isFile() && dest.length() == 0L && signature.equals(old.optString(path, "")))) {
                        writeEmptyPlaceholder(dest);
                    }
                } else {
                    if (!(size >= 0 && modified > 0 && dest.isFile() && dest.length() == size
                          && signature.equals(old.optString(path, "")))) {
                        if (!copy(uri, dest, size, inspectOnly ? INSPECT_MAX_FILE_BYTES : -1L)) continue;
                    }
                }
                next.put(path, signature);
            }
        }
    }

    private boolean openPack(String name, Uri uri) throws IOException {
        if (packs.size() >= 128) throw new IOException("游戏分卷过多");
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
                try { p.close(); } catch (IOException ignored) {}
            }
        }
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
                    return false;
                }
            }
        } catch (ErrnoException | InterruptedIOException | RuntimeException unavailable) {
            return false;
        }
    }

    private boolean copy(Uri uri, File dest, long expected, long maxBytes) throws IOException {
        File parent = dest.getParentFile();
        ensureParentDirectory(parent);
        File temp = File.createTempFile(".import-", ".partial", parent);
        try {
            long total = 0L;
            try (InputStream in = resolver.openInputStream(uri); OutputStream out = new FileOutputStream(temp)) {
                if (in == null) throw new IOException("无法读取 " + dest.getName());
                int count;
                while ((count = in.read(buffer)) != -1) {
                    check();
                    total += count;
                    if (maxBytes >= 0L && total > maxBytes) {
                        return false;
                    }
                    out.write(buffer, 0, count);
                }
            }
            if (expected >= 0 && temp.length() != expected) throw new IOException("资源长度有变化，请重新打开");
            atomicReplace(temp, dest);
            return true;
        } finally { if (temp.exists()) temp.delete(); }
    }

    private void writeEmptyPlaceholder(File dest) throws IOException {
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
            String key = prefix + entry.getName();
            if (prefix.isEmpty() && entry.getName().startsWith(".documents")) continue;
            if (entry.isDirectory()) {
                prune(entry, key + "/");
                String[] list = entry.list();
                if (list != null && list.length == 0 && !entry.delete()) throw new IOException("无法更新目录 " + key);
            } else if (!next.has(key) && !entry.delete()) throw new IOException("无法更新资源 " + key);
        }
    }

    int[] descriptors() {
        int[] result = new int[packs.size()];
        for (int i = 0; i < result.length; i++) result[i] = packs.get(i).getFd();
        return result;
    }

    @Override public void close() {
        for (ParcelFileDescriptor fd : packs) try { fd.close(); } catch (IOException ignored) {}
        packs.clear();
    }
}
