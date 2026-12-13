"""Decoupled verification suite for Selenis Android host & UI (apk-manifest.json).

Verifies:
1. Strict javac compilation (-Xlint:all -Werror with zero warnings across ALL APK sources).
2. APK/DEX/9-native-lib/38-notice/alignment/signature/11+3 JNI-symbol integrity
   against apk-manifest.json (zero dependency on historical preview APKs).
3. Full JVM regression suite executing the REAL compiled production classes
   (GameDocuments, GameInspection, SelenisPlayerActivity, GameInspectionDialog, SaveManager, SelenisTheme)
   against real Linux POSIX FDs, AtomicFile, and org.json.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
MANIFEST_PATH = HERE / "apk-manifest.json"
NOTICE_INVENTORY = HERE / "notice-inventory.json"


def resolve_toolchain_root() -> Path:
    val = os.environ.get("SELENIS_TOOLCHAIN")
    if val:
        return Path(val)
    return Path.home() / ".local/selenis-toolchain"


def resolve_sdk() -> Path:
    for var in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        val = os.environ.get(var)
        if val:
            return Path(val)
    tc = resolve_toolchain_root()
    for candidate in (tc / "android/sdk", Path.home() / "Android/Sdk"):
        if candidate.is_dir():
            return candidate
    raise FileNotFoundError("Android SDK not found; set ANDROID_HOME, ANDROID_SDK_ROOT, or SELENIS_TOOLCHAIN")


def resolve_jdk(sdk: Path) -> Path:
    val = os.environ.get("JAVA_HOME")
    if val:
        return Path(val)
    tc = resolve_toolchain_root()
    for candidate in (tc / "android/jdk-17", *sorted(sdk.parent.glob("jdk-*"), reverse=True)):
        if (candidate / "bin/javac").is_file():
            return candidate
    javac = shutil.which("javac")
    if javac:
        return Path(javac).resolve().parent.parent
    raise FileNotFoundError("JDK 17 not found; set JAVA_HOME or SELENIS_TOOLCHAIN")


def resolve_json_jar() -> Path:
    val = os.environ.get("ORG_JSON_JAR")
    if val:
        return Path(val)
    tc_jar = resolve_toolchain_root() / "android/jars/json-20240303.jar"
    if tc_jar.is_file():
        return tc_jar
    gradle_root = Path.home() / ".gradle/caches/modules-2/files-2.1/org.json/json"
    if gradle_root.is_dir():
        hits = sorted(gradle_root.rglob("json-*.jar"), reverse=True)
        for hit in hits:
            if not hit.name.endswith(("-sources.jar", "-javadoc.jar")):
                return hit
    raise FileNotFoundError("org.json jar not found; set ORG_JSON_JAR or SELENIS_TOOLCHAIN")


SDK = resolve_sdk()
JDK = resolve_jdk(SDK)
JSON_JAR = resolve_json_jar()

EXPECTED_JNI_SIGNATURES = {
    "nativeSetSericaPath": "([B)Z",
    "nativeInspect": "([B[[B[I)[B",
    "nativeCreate": "([B[BZ[[B[I)J",
    "nativeSurface": "(JLandroid/view/Surface;)V",
    "nativeForeground": "(JZ)V",
    "nativeFrame": "(J)Z",
    "nativeDebugInfo": "(J)[B",
    "nativeTouch": "(JIIFF)V",
    "nativeKey": "(JIZ)V",
    "nativeDialog": "(JJZ[B)V",
    "nativeDestroy": "(J)V",
}
EXPECTED_MOVIE_JNI_SIGNATURES = {
    "sourceSize": "(J)J",
    "sourceRead": "(JJ[BII)I",
    "nativeEvent": "(JIIIZJJ)V",
}

STUBS = {
    "android/net/Uri.java": r"""
package android.net;
import java.util.Objects;
public final class Uri {
    private final String value;
    private Uri(String value) { this.value = value; }
    public static Uri parse(String s) { return new Uri(s); }
    @Override public String toString() { return value; }
    @Override public boolean equals(Object o) { return (o instanceof Uri) && Objects.equals(value, ((Uri) o).value); }
    @Override public int hashCode() { return Objects.hashCode(value); }
}
""",
    "android/provider/DocumentsContract.java": r"""
package android.provider;
import android.net.Uri;
public final class DocumentsContract {
    public static String getDocumentId(Uri uri) {
        String s = uri.toString();
        return s.substring(s.lastIndexOf("/doc:") + 5);
    }
    public static Uri createDocument(android.content.ContentResolver resolver, Uri parent, String mime, String name)
            throws java.io.FileNotFoundException {
        return resolver.createDocument(parent, mime, name);
    }
    public static boolean deleteDocument(android.content.ContentResolver resolver, Uri uri)
            throws java.io.FileNotFoundException {
        return resolver.deleteDocument(uri);
    }
    public static final class Document {
        public static final String COLUMN_DOCUMENT_ID = "document_id";
        public static final String COLUMN_DISPLAY_NAME = "_display_name";
        public static final String COLUMN_MIME_TYPE = "mime_type";
        public static final String COLUMN_SIZE = "_size";
        public static final String COLUMN_LAST_MODIFIED = "last_modified";
        public static final String MIME_TYPE_DIR = "vnd.android.document/directory";
    }
    public static String getTreeDocumentId(Uri tree) {
        String s = tree.toString();
        int idx = s.indexOf("tree/");
        return idx >= 0 ? s.substring(idx + 5) : s;
    }
    public static Uri buildChildDocumentsUriUsingTree(Uri tree, String parentDocId) {
        return Uri.parse(tree.toString() + "/children:" + parentDocId);
    }
    public static Uri buildDocumentUriUsingTree(Uri tree, String docId) {
        return Uri.parse(tree.toString() + "/doc:" + docId);
    }
}
""",
    "android/database/Cursor.java": r"""
package android.database;
import java.io.Closeable;
public interface Cursor extends Closeable {
    boolean moveToNext();
    String getString(int columnIndex);
    boolean isNull(int columnIndex);
    long getLong(int columnIndex);
    @Override void close();
}
""",
    "android/os/ParcelFileDescriptor.java": r"""
package android.os;
import android.system.Os;
import java.io.Closeable;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.lang.reflect.Field;
public final class ParcelFileDescriptor implements Closeable {
    public static final int MODE_READ_ONLY = 0x10000000;
    public static ParcelFileDescriptor open(File file, int mode) throws IOException {
        if (mode != MODE_READ_ONLY) throw new AssertionError("mirror must be read only");
        return new ParcelFileDescriptor(file);
    }
    private final RandomAccessFile raf;
    private final FileDescriptor fileDescriptor;
    private final int fd;
    public boolean closed;
    public ParcelFileDescriptor(File file) throws IOException {
        this.raf = new RandomAccessFile(file, "r");
        try {
            this.fileDescriptor = raf.getFD();
            Field f = FileDescriptor.class.getDeclaredField("fd");
            f.setAccessible(true);
            this.fd = f.getInt(fileDescriptor);
            Os.register(fileDescriptor, raf);
        } catch (ReflectiveOperationException e) {
            raf.close();
            throw new IOException(e);
        }
    }
    public int getFd() { return fd; }
    public FileDescriptor getFileDescriptor() { return fileDescriptor; }
    public long getFilePointerForTest() throws IOException { return raf.getFilePointer(); }
    @Override public void close() throws IOException {
        closed = true;
        Os.unregister(fileDescriptor);
        raf.close();
    }
}
""",
    "android/system/ErrnoException.java": r"""
package android.system;
public final class ErrnoException extends Exception {
    public final int errno;
    public ErrnoException(String functionName, int errno) {
        super(functionName + " failed: errno=" + errno);
        this.errno = errno;
    }
}
""",
    "android/system/OsConstants.java": r"""
package android.system;
public final class OsConstants {
    public static final int EINTR = 4;
    public static final int ESPIPE = 29;
    public static final int EBADF = 9;
    public static final int S_IFMT = 0170000;
    public static final int S_IFREG = 0100000;
    public static final int S_IFIFO = 0010000;
    public static boolean S_ISREG(int mode) { return (mode & S_IFMT) == S_IFREG; }
}
""",
    "android/system/StructStat.java": r"""
package android.system;
public final class StructStat {
    public final int st_mode;
    public final long st_size;
    public StructStat(int st_mode, long st_size) {
        this.st_mode = st_mode;
        this.st_size = st_size;
    }
}
""",
    "android/system/Os.java": r"""
package android.system;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.InterruptedIOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.util.IdentityHashMap;
import java.util.Map;
public final class Os {
    private static final Map<FileDescriptor, RandomAccessFile> FILES = new IdentityHashMap<>();
    public static volatile int forceModeOverride = -1;
    public static volatile int forcePreadErrno = 0;
    public static volatile int injectEintrCount = 0;
    public static volatile int fstatCalls = 0;
    public static volatile int preadCalls = 0;

    public static synchronized void register(FileDescriptor fd, RandomAccessFile raf) {
        FILES.put(fd, raf);
    }
    public static synchronized void unregister(FileDescriptor fd) {
        FILES.remove(fd);
    }
    public static synchronized void resetTestHooks() {
        forceModeOverride = -1;
        forcePreadErrno = 0;
        injectEintrCount = 0;
        fstatCalls = 0;
        preadCalls = 0;
    }
    public static synchronized StructStat fstat(FileDescriptor fd) throws ErrnoException {
        fstatCalls++;
        RandomAccessFile raf = FILES.get(fd);
        if (raf == null || !fd.valid()) throw new ErrnoException("fstat", OsConstants.EBADF);
        try {
            int mode = forceModeOverride >= 0 ? forceModeOverride : (OsConstants.S_IFREG | 0644);
            return new StructStat(mode, raf.length());
        } catch (IOException e) {
            throw new ErrnoException("fstat", OsConstants.EBADF);
        }
    }
    public static synchronized int pread(FileDescriptor fd, byte[] bytes, int byteOffset, int byteCount, long offset)
            throws ErrnoException, InterruptedIOException {
        preadCalls++;
        if (injectEintrCount > 0) {
            injectEintrCount--;
            throw new ErrnoException("pread", OsConstants.EINTR);
        }
        if (forcePreadErrno != 0) {
            throw new ErrnoException("pread", forcePreadErrno);
        }
        RandomAccessFile raf = FILES.get(fd);
        if (raf == null || !fd.valid()) throw new ErrnoException("pread", OsConstants.EBADF);
        try {
            FileChannel ch = raf.getChannel();
            ByteBuffer buf = ByteBuffer.wrap(bytes, byteOffset, byteCount);
            int n = ch.read(buf, offset);
            return Math.max(0, n);
        } catch (IOException e) {
            throw new ErrnoException("pread", OsConstants.ESPIPE);
        }
    }
}
""",
    "android/content/ContentResolver.java": r"""
package android.content;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import java.io.FileNotFoundException;
import java.io.InputStream;
import java.util.Collections;
import java.util.List;
public abstract class ContentResolver {
    public java.io.OutputStream openOutputStream(Uri uri, String mode) throws FileNotFoundException { throw new FileNotFoundException(); }
    public Uri createDocument(Uri parent, String mime, String name) throws FileNotFoundException { throw new FileNotFoundException(); }
    public boolean deleteDocument(Uri uri) throws FileNotFoundException { throw new FileNotFoundException(); }
    public abstract Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder);
    public abstract ParcelFileDescriptor openFileDescriptor(Uri uri, String mode) throws FileNotFoundException;
    public abstract InputStream openInputStream(Uri uri) throws FileNotFoundException;
    public List<UriPermission> getPersistedUriPermissions() { return Collections.emptyList(); }
}
""",
    "android/content/Context.java": r"""
package android.content;
import java.io.File;
public abstract class Context {
    public File getFilesDir() { return new File(getNoBackupFilesDir(), "privateFiles"); }
    public abstract ContentResolver getContentResolver();
    public abstract File getNoBackupFilesDir();
}
""",
    "android/util/Log.java": r"""
package android.util;
public final class Log {
    public static int warnings;
    public static String last;
    public static int w(String tag, String message) {
        warnings++;
        last = message;
        return 0;
    }
}
""",
    "android/util/AtomicFile.java": r"""
package android.util;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
public final class AtomicFile {
    private final File base;
    private final File tmp;
    public AtomicFile(File baseName) {
        this.base = baseName;
        this.tmp = new File(baseName.getPath() + ".new");
    }
    public byte[] readFully() throws IOException {
        if (!base.isFile()) throw new FileNotFoundException(base.getPath());
        return Files.readAllBytes(base.toPath());
    }
    public FileOutputStream startWrite() throws IOException {
        File parent = base.getParentFile();
        if (parent != null && !parent.isDirectory()) parent.mkdirs();
        return new FileOutputStream(tmp);
    }
    public void finishWrite(FileOutputStream str) {
        if (str != null) {
            try { str.getFD().sync(); } catch (IOException ignored) {}
            try { str.close(); } catch (IOException ignored) {}
        }
        try {
            Files.move(tmp.toPath(), base.toPath(), StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException e) {
            throw new RuntimeException(e);
        }
    }
    public void failWrite(FileOutputStream str) {
        if (str != null) {
            try { str.close(); } catch (IOException ignored) {}
        }
        tmp.delete();
    }
    public void delete() {
        base.delete();
        tmp.delete();
        new File(base.getPath() + ".bak").delete();
    }
}
""",
}

TEST_HOST_JAVA = r"""
package com.tyranor.runtime.selenis;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import org.json.JSONObject;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.*;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public final class HostRound2Tests {
    public static int assertions = 0;

    static void check(boolean cond, String msg) {
        assertions++;
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    static void eq(Object actual, Object expected, String msg) {
        assertions++;
        if (!Objects.equals(actual, expected)) {
            throw new AssertionError("FAIL " + msg + ": expected=<" + expected + "> actual=<" + actual + ">");
        }
    }

    static final class Node {
        final String id;
        final String name;
        final boolean dir;
        final Long reportedSize;
        final Long lastModified;
        final byte[] data;
        final File backingPackFile;
        final List<Node> children = new ArrayList<>();

        Node(String id, String name, boolean dir, Long reportedSize, Long lastModified, byte[] data, File backingPackFile) {
            this.id = id;
            this.name = name;
            this.dir = dir;
            this.reportedSize = reportedSize;
            this.lastModified = lastModified;
            this.data = data;
            this.backingPackFile = backingPackFile;
        }
    }

    static final class FakeSaf {
        final Map<String, Node> byId = new LinkedHashMap<>();
        final Set<String> openedStreams = new LinkedHashSet<>();
        final List<ParcelFileDescriptor> openedPfs = new ArrayList<>();
        final Set<String> pipes = new HashSet<>();
        final File noBackupDir;

        FakeSaf(File noBackupDir) {
            this.noBackupDir = noBackupDir;
            byId.put("root", new Node("root", "root", true, null, 1000L, null, null));
        }

        Node dir(String parentId, String name) {
            String id = parentId.equals("root") ? name : (parentId + "/" + name);
            Node existing = byId.get(id);
            if (existing != null) return existing;
            Node n = new Node(id, name, true, null, 1000L, null, null);
            byId.put(id, n);
            byId.get(parentId).children.add(n);
            return n;
        }

        Node file(String parentId, String name, byte[] content, Long reportedSize, Long modified) {
            String id = parentId.equals("root") ? name : (parentId + "/" + name);
            Node n = new Node(id, name, false, reportedSize, modified, content, null);
            byId.put(id, n);
            byId.get(parentId).children.add(n);
            return n;
        }

        Node packFile(String name, File realFile) {
            return packFile(name, realFile, realFile.length(), 1000L);
        }
        Node packFile(String name, File realFile, Long size, Long modified) {
            Node n = new Node(name, name, false, size, modified, null, realFile);
            byId.put(name, n);
            byId.get("root").children.add(n);
            return n;
        }

        void removeChild(String parentId, String name) {
            String id = parentId.equals("root") ? name : (parentId + "/" + name);
            Node parent = byId.get(parentId);
            if (parent != null) {
                parent.children.removeIf(c -> c.id.equals(id));
            }
            byId.remove(id);
        }

        Context context() {
            ContentResolver cr = new ContentResolver() {
                @Override
                public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
                    String s = uri.toString();
                    int idx = s.indexOf("/children:");
                    String parentId = idx >= 0 ? s.substring(idx + "/children:".length()) : "root";
                    Node parent = byId.get(parentId);
                    List<Node> list = parent != null ? new ArrayList<>(parent.children) : Collections.emptyList();
                    return new Cursor() {
                        int pos = -1;
                        @Override public boolean moveToNext() { pos++; return pos < list.size(); }
                        @Override public String getString(int col) {
                            Node n = list.get(pos);
                            if (col == 0) return n.id;
                            if (col == 1) return n.name;
                            if (col == 2) return n.dir ? DocumentsContract.Document.MIME_TYPE_DIR : "application/octet-stream";
                            return null;
                        }
                        @Override public boolean isNull(int col) {
                            Node n = list.get(pos);
                            if (col == 3) return n.reportedSize == null;
                            if (col == 4) return n.lastModified == null;
                            return false;
                        }
                        @Override public long getLong(int col) {
                            Node n = list.get(pos);
                            if (col == 3) return n.reportedSize != null ? n.reportedSize : 0L;
                            if (col == 4) return n.lastModified != null ? n.lastModified : 0L;
                            return 0L;
                        }
                        @Override public void close() {}
                    };
                }

                @Override
                public ParcelFileDescriptor openFileDescriptor(Uri uri, String mode) throws FileNotFoundException {
                    String s = uri.toString();
                    String id = s.substring(s.indexOf("/doc:") + 5);
                    Node n = byId.get(id);
                    if (n == null || n.backingPackFile == null) throw new FileNotFoundException(id);
                    if (!pipes.isEmpty()) android.system.Os.forcePreadErrno = pipes.contains(id)
                            ? android.system.OsConstants.ESPIPE : 0;
                    try {
                        ParcelFileDescriptor pfd = new ParcelFileDescriptor(n.backingPackFile);
                        openedPfs.add(pfd);
                        return pfd;
                    } catch (IOException e) {
                        throw new FileNotFoundException(e.getMessage());
                    }
                }

                @Override
                public InputStream openInputStream(Uri uri) throws FileNotFoundException {
                    String s = uri.toString();
                    String id = s.substring(s.indexOf("/doc:") + 5);
                    openedStreams.add(id);
                    Node n = byId.get(id);
                    if (n != null && n.backingPackFile != null)
                        return new java.io.FileInputStream(n.backingPackFile);
                    if (n == null || n.data == null) throw new FileNotFoundException("unexpected stream read: " + id);
                    return new ByteArrayInputStream(n.data);
                }
            };
            return new Context() {
                @Override public ContentResolver getContentResolver() { return cr; }
                @Override public File getNoBackupFilesDir() { return noBackupDir; }
            };
        }
    }

    public static Context saveTree(File root, byte[] slot, byte[] system, int level) {
        FakeSaf saf = new FakeSaf(root);
        saf.file("root", "system.dat", system, (long)system.length, 1000L);
        saf.dir("root", "save");
        saf.dir("root", "savedata");
        if (level >= 1) saf.file("savedata", "save0003.dat", slot, null, 1000L);
        if (level >= 2) saf.file("save", "save0002.dat", slot, (long)slot.length, 1000L);
        if (level >= 3) saf.file("root", "save0001.dat", slot, (long)slot.length, 1000L);
        return saf.context();
    }

    public static void runAll(File tempRoot) throws Exception {
        testStoreExclusion(tempRoot);
        testMountInspectFilterMatrix();
        testForInspectPackOnlyAndNullArg(new File(tempRoot, "case-pack-only"));
        testForInspectParityAndPlaceholdersAndPrune(new File(tempRoot, "case-parity"));
        testForInspectOnlyPsbPlaceholderHasLooseFiles(new File(tempRoot, "case-psb-only"));
        testForInspectFileDirTypeSwapSelfHealing(new File(tempRoot, "case-type-swap"));
        testLaunchMountDebugParityAndIsolation(new File(tempRoot, "case-launch-parity"));
        testForInspectSizeCapsAndUnseekableAndCancellation(new File(tempRoot, "case-caps"));
        testOpenPackDirectFdNoProcReopen(new File(tempRoot, "case-direct-fd"));
        AndroidStabilityTests.run(new File(tempRoot, "case-host-stability"));
        testInspectDocumentTreeHostGuards(new File(tempRoot, "case-guards"));
        testHostLifecycleAndAdaptiveHudMatrix();
        testDialogInputTouchTrackerAndBackPolicy();
        testGameInspectionParsingMatrix();
        testHostLibraryPathConfigurationAndLaunchConfig(new File(tempRoot, "case-lib-paths"));
    }

    private static void testStoreExclusion(File dir) throws Exception {
        File game = new File(dir, "shared-store");
        File other = new File(dir, "other-store");
        try (SelenisPlayerActivity.StoreLease session =
                SelenisPlayerActivity.reserveStore(game, true, () -> false, 0L)) {
            eq(session.directory(), game.getCanonicalFile(), "canonical path");
            check(!SelenisPlayerActivity.awaitSessionClosed(5L), "active launch observed");
            boolean blocked = false;
            try {
                SelenisPlayerActivity.reserveStore(new File(game, "."), false, () -> false, 5L).close();
            } catch (IOException expected) { blocked = true; }
            check(blocked, "timed out transfer cannot start");
            try (SelenisPlayerActivity.StoreLease independent = SelenisPlayerActivity.reserveSaveTransfer(other)) {
                eq(independent.directory(), other.getCanonicalFile(), "independent stores are not serialized");
            }
            Thread.currentThread().interrupt();
            blocked = false;
            try { SelenisPlayerActivity.reserveSaveTransfer(game).close(); }
            catch (IOException expected) { blocked = true; }
            check(Thread.interrupted() && blocked, "transfer aborts and preserves interruption");
        }
        SelenisPlayerActivity.StoreLease transfer = SelenisPlayerActivity.reserveSaveTransfer(game);
        try {
            boolean blocked = false;
            try { SelenisPlayerActivity.reserveStore(game, true, () -> false, 5L).close(); }
            catch (IOException expected) { blocked = true; }
            check(blocked, "new launch blocked during transfer");
        } finally { transfer.close(); }
        boolean cancelled = false;
        try { SelenisPlayerActivity.reserveStore(game, true, () -> true, 0L).close(); }
        catch (IOException expected) { cancelled = true; }
        check(cancelled, "cancelled launch never claims access");
        try (SelenisPlayerActivity.StoreLease replacement =
                SelenisPlayerActivity.reserveStore(game, true, () -> false, 0L)) {
            transfer.close();
            eq(replacement.directory(), game.getCanonicalFile(), "lease reused after cancellation");
            check(!SelenisPlayerActivity.awaitSessionClosed(0L), "double close leaves new owner intact");
        }
        check(SelenisPlayerActivity.awaitSessionClosed(0L), "released session observed");
    }

    private static void testHostLibraryPathConfigurationAndLaunchConfig(File dir) throws Exception {
        dir.mkdirs();
        File dirA = new File(dir, "core-a");
        File dirB = new File(dir, "core-b");
        dirA.mkdirs();
        dirB.mkdirs();

        // 1. NATIVE_LIBRARY_LOAD_ORDER is unmodifiable and exposed via SelenisHost
        eq(SelenisHost.nativeLibraryLoadOrder(), SelenisPlayerActivity.NATIVE_LIBRARY_LOAD_ORDER,
                "SelenisHost exposes canonical load order");
        eq(SelenisPlayerActivity.NATIVE_LIBRARY_LOAD_ORDER.size(), 8, "8 native libraries in topological order");
        eq(SelenisPlayerActivity.NATIVE_LIBRARY_LOAD_ORDER.get(7), "libselenis_android.so",
                "main engine loads last");
        boolean orderImmutable = false;
        try {
            SelenisPlayerActivity.NATIVE_LIBRARY_LOAD_ORDER.set(0, "evil.so");
        } catch (UnsupportedOperationException e) {
            orderImmutable = true;
        }
        check(orderImmutable, "NATIVE_LIBRARY_LOAD_ORDER list cannot be mutated by host");

        // 2. Directory mode respects strict topological load order and skips missing optional libs
        File fCxx = new File(dirA, "libc++_shared.so");
        File fAvutil = new File(dirA, "libavutil.so");
        File fAvcodec = new File(dirA, "libavcodec.so");
        File fAvformat = new File(dirA, "libavformat.so");
        File fMain = new File(dirA, "libselenis_android.so");
        File fSerica = new File(dirA, "libserica.so");
        for (File f : new File[]{fAvformat, fMain, fCxx, fAvcodec, fAvutil, fSerica}) {
            Files.write(f.toPath(), new byte[]{0x7f, 'E', 'L', 'F'});
        }
        File fMainB = new File(dirB, "libselenis_android.so");
        Files.write(fMainB.toPath(), new byte[]{0x7f, 'E', 'L', 'F'});

        Map<String, String> dirPlan = SelenisPlayerActivity.resolveNativeLoadPlan(dirA, null);
        eq(new ArrayList<>(dirPlan.values()), Arrays.asList(
                fCxx.getCanonicalPath(),
                fAvutil.getCanonicalPath(),
                fAvcodec.getCanonicalPath(),
                fAvformat.getCanonicalPath(),
                fMain.getCanonicalPath()), "directory load plan follows topological order and skips absent libs");
        check(dirPlan.containsKey("libselenis_android.so"), "directory plan identifies main lib by SONAME");

        // 3. Partial per-library override lets host supply only selected .so paths (including renamed file)
        File customMain = new File(dirA, "custom/selenis-renamed-v011.so");
        File customIconv = new File(dirA, "custom/libiconv.so");
        Map<String, File> overrides = new LinkedHashMap<>();
        overrides.put("libselenis_android.so", customMain);
        overrides.put("libiconv.so", customIconv);
        Map<String, String> partialPlan = SelenisPlayerActivity.resolveNativeLoadPlan(null, overrides);
        eq(new ArrayList<>(partialPlan.values()), Arrays.asList(
                customIconv.getCanonicalPath(), customMain.getCanonicalPath()),
                "partial override sorts libiconv before libselenis_android regardless of map order");
        check(partialPlan.containsKey("libselenis_android.so"), "renamed main library still tracked by SONAME");

        boolean badSoname = false;
        try {
            SelenisHost.configureLibraryPaths(Collections.singletonMap("libunknown.so", customMain), null);
        } catch (IllegalArgumentException e) {
            badSoname = true;
        }
        check(badSoname, "unknown SONAME key in configureLibraryPaths rejected");

        // 4. P0 #1: Inspect-before-launch freezes default config; conflicting NATIVE_LIBRARY_DIR throws
        List<String> logInspectFirst = new ArrayList<>();
        SelenisPlayerActivity.NativeLoaderState inspectFirst = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) { logInspectFirst.add("path:" + p); }
                    @Override public void loadLibrary(String n) { logInspectFirst.add("lib:" + n); }
                },
                payload -> true);
        inspectFirst.ensureLoaded();
        eq(logInspectFirst, Collections.singletonList("lib:selenis_android"),
                "inspect without prior dir loads default linker namespace");
        boolean inspectConflict = false;
        try {
            inspectFirst.prepareForLaunch(true, dirB.getPath(), false, null, true);
        } catch (IllegalStateException e) {
            inspectConflict = true;
        }
        check(inspectConflict, "launch with NATIVE_LIBRARY_DIR after default inspect throws IllegalStateException");

        // 5. P0 #1 + P1 #1: Configure dirA -> inspect -> launch dirA is idempotent, dirB throws,
        //    and directory mode does NOT promote sibling libserica.so into explicit path.
        List<String> logDirA = new ArrayList<>();
        AtomicInteger dirASericaCalls = new AtomicInteger();
        SelenisPlayerActivity.NativeLoaderState dirAState = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) { logDirA.add(p); }
                    @Override public void loadLibrary(String n) { logDirA.add("lib:" + n); }
                },
                payload -> { dirASericaCalls.incrementAndGet(); return true; });
        dirAState.setNativeLibraryDir(dirA);
        dirAState.ensureLoaded();
        eq(dirASericaCalls.get(), 0,
                "directory mode leaves native Serica in automatic discovery instead of promoting sibling to explicit");
        eq(logDirA, Arrays.asList(
                fCxx.getCanonicalPath(), fAvutil.getCanonicalPath(), fAvcodec.getCanonicalPath(),
                fAvformat.getCanonicalPath(), fMain.getCanonicalPath()),
                "dirA loaded in strict topological order");
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation dirARes =
                dirAState.prepareForLaunch(true, dirA.getPath(), false, null, true);
        check(dirARes.allowSerica, "repeating identical NATIVE_LIBRARY_DIR after inspect/load succeeds");
        dirAState.releaseLaunchReservation(dirARes);
        eq(dirAState.activeReservationCount(), 0, "dirA reservation released cleanly");
        boolean secondDirConflict = false;
        try {
            dirAState.prepareForLaunch(true, dirB.getPath(), false, null, true);
        } catch (IllegalStateException e) {
            secondDirConflict = true;
        }
        check(secondDirConflict, "switching to different NATIVE_LIBRARY_DIR in same process throws");

        // 6. P0 #1: Intent NATIVE_LIBRARY_DIR before first load must not wipe pre-configured per-library overrides
        SelenisPlayerActivity.NativeLoaderState ovState = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) {}
                    @Override public void loadLibrary(String n) {}
                },
                payload -> true);
        ovState.setNativeLibraryPaths(overrides, null);
        boolean ovConflict = false;
        try {
            ovState.prepareForLaunch(true, dirB.getPath(), false, null, true);
        } catch (IllegalStateException e) {
            ovConflict = true;
        }
        check(ovConflict, "Intent NATIVE_LIBRARY_DIR conflicting with pre-configured overrides throws");

        // 7. P1 #2: Partial System.load failure freezes plan, records failed SONAME, blocks config switch, allows same-plan retry
        List<String> partialLoads = new ArrayList<>();
        AtomicBoolean failAvutil = new AtomicBoolean(true);
        SelenisPlayerActivity.NativeLoaderState partialState = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) {
                        if (failAvutil.get() && p.endsWith("libavutil.so")) {
                            throw new UnsatisfiedLinkError("simulated broken avutil");
                        }
                        partialLoads.add(p);
                    }
                    @Override public void loadLibrary(String n) { partialLoads.add("lib:" + n); }
                },
                payload -> true);
        partialState.setNativeLibraryDir(dirA);
        boolean partialFailed = false;
        try {
            partialState.ensureLoaded();
        } catch (UnsatisfiedLinkError e) {
            partialFailed = e.getMessage() != null && e.getMessage().contains("libavutil.so");
        }
        check(partialFailed, "partial load failure identifies failing SONAME");
        check(partialState.isFrozen() && !partialState.isLoaded(),
                "partial load freezes plan while loaded remains false");
        eq(partialState.lastLoadFailureLibrary(), "libavutil.so", "lastLoadFailureLibrary recorded");
        boolean switchAfterPartial = false;
        try {
            partialState.setNativeLibraryDir(dirB);
        } catch (IllegalStateException e) {
            switchAfterPartial = e.getMessage() != null && e.getMessage().contains("libavutil.so");
        }
        check(switchAfterPartial, "switching native dir after partial load failure rejected");
        partialState.setNativeLibraryDir(dirA); // same plan allowed
        failAvutil.set(false);
        partialState.ensureLoaded();
        check(partialState.isLoaded() && partialState.lastLoadFailureLibrary() == null,
                "retrying identical frozen plan completes load cleanly");
        eq(partialLoads, Arrays.asList(
                fCxx.getCanonicalPath(), fAvutil.getCanonicalPath(), fAvcodec.getCanonicalPath(),
                fAvformat.getCanonicalPath(), fMain.getCanonicalPath()),
                "already-loaded libc++_shared.so is not loaded twice on retry");

        // 8. P0 #2: Serica native synchronization, null reset, and already-loaded session disable / switch rejection
        final String[] nativeMode = {"automatic"};
        final String[] nativeLoadedSericaPath = {null};
        SelenisPlayerActivity.NativeLoaderState sericaState = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) {}
                    @Override public void loadLibrary(String n) {}
                },
                payload -> {
                    if (nativeLoadedSericaPath[0] != null) {
                        if (payload == null) return "automatic".equals(nativeMode[0]);
                        if (payload.length == 0) return false;
                        String req = new String(payload, java.nio.charset.StandardCharsets.UTF_8);
                        return nativeLoadedSericaPath[0].equals(req);
                    }
                    if (payload == null) {
                        nativeMode[0] = "automatic";
                        return true;
                    }
                    if (payload.length == 0) {
                        nativeMode[0] = "disabled";
                        return true;
                    }
                    nativeMode[0] = "explicit:" + new String(payload, java.nio.charset.StandardCharsets.UTF_8);
                    return true;
                });
        sericaState.ensureLoaded();
        check(sericaState.setSericaLibraryPath(""), "disable before Serica load succeeds");
        eq(nativeMode[0], "disabled", "native receives empty byte[] disable command");
        check(sericaState.setSericaLibraryPath(null), "null reset reaches loaded native core before Serica loads");
        eq(nativeMode[0], "automatic", "native resets back to automatic discovery on null");
        check(!sericaState.isSericaExplicit() && sericaState.configuredSericaPath() == null,
                "Java state cleared after native accepts null reset");

        // Simulate Game A loading Serica at /opt/a/libserica.so
        check(sericaState.setSericaLibraryPath("/opt/a/libserica.so"), "explicit path accepted before Serica dlopen");
        nativeLoadedSericaPath[0] = "/opt/a/libserica.so";
        check(!sericaState.setSericaLibraryPath(""), "global disable returns false after Serica already loaded");
        eq(sericaState.configuredSericaPath(), "/opt/a/libserica.so",
                "rejected native change does not corrupt Java configuredSericaPath");
        check(!sericaState.setSericaLibraryPath("/opt/b/libserica.so"), "global switch returns false after load");
        eq(sericaState.configuredSericaPath(), "/opt/a/libserica.so",
                "rejected switch preserves previous Java Serica path");

        // Game B passes sericaLibraryPath("") while keeping default allowSerica=true -> forced false per-session!
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation gameBRes =
                sericaState.prepareForLaunch(false, null, true, "", true);
        check(!gameBRes.allowSerica, "Game B sericaLibraryPath(\"\") enforces allowSerica=false even after Game A loaded Serica");
        sericaState.releaseLaunchReservation(gameBRes);
        eq(sericaState.configuredSericaPath(), "/opt/a/libserica.so",
                "Game B per-session disable preserves Game A native binding record");

        // Warm process follow-up with default LaunchConfig still gets allowSerica=true
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation gameBAfterRes =
                sericaState.prepareForLaunch(false, null, false, null, true);
        check(gameBAfterRes.allowSerica, "Warm process default launch after per-session sericaLibraryPath(\"\") returns true");
        sericaState.releaseLaunchReservation(gameBAfterRes);

        // Game C passes same path -> allowed
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation gameCRes =
                sericaState.prepareForLaunch(false, null, true, "/opt/a/libserica.so", true);
        check(gameCRes.allowSerica, "re-asserting identical loaded Serica path succeeds");
        sericaState.verifySessionSericaBeforeCreate(gameCRes);
        sericaState.releaseLaunchReservation(gameCRes);

        // Game D passes different Serica path -> throws IllegalStateException
        boolean switchSericaThrew = false;
        try {
            sericaState.prepareForLaunch(false, null, true, "/opt/b/libserica.so", true);
        } catch (IllegalStateException e) {
            switchSericaThrew = true;
        }
        check(switchSericaThrew, "switching Serica path in Intent after load throws IllegalStateException");
        eq(sericaState.activeReservationCount(), 0, "all reservations released on sericaState");

        // 8b. Round-2 P0: Cold process sericaLibraryPath("") is strictly per-session (false -> true),
        //     never mutating process-wide Serica state; process-wide disable stays false -> false.
        final String[] coldNativeMode = {"automatic"};
        AtomicInteger coldSericaCalls = new AtomicInteger();
        SelenisPlayerActivity.NativeLoaderState coldSessionState = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) {}
                    @Override public void loadLibrary(String n) {}
                },
                payload -> {
                    coldSericaCalls.incrementAndGet();
                    if (payload == null) { coldNativeMode[0] = "automatic"; return true; }
                    if (payload.length == 0) { coldNativeMode[0] = "disabled"; return true; }
                    coldNativeMode[0] = "explicit:" + new String(payload, java.nio.charset.StandardCharsets.UTF_8);
                    return true;
                });
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation coldGame1 =
                coldSessionState.prepareForLaunch(false, null, true, "", true);
        check(!coldGame1.allowSerica, "Cold process Game 1 sericaLibraryPath(\"\") disables Serica for Game 1");
        eq(coldSericaCalls.get(), 0, "Cold process per-session sericaLibraryPath(\"\") never calls nativeSetSericaPath(\"\")");
        eq(coldNativeMode[0], "automatic", "Cold process native Serica remains in automatic mode");
        check(!coldSessionState.isSericaExplicit() && coldSessionState.configuredSericaPath() == null,
                "Cold process per-session sericaLibraryPath(\"\") does not mutate Java process-wide config");
        coldSessionState.releaseLaunchReservation(coldGame1);

        SelenisPlayerActivity.NativeLoaderState.LaunchReservation coldGame2 =
                coldSessionState.prepareForLaunch(false, null, false, null, true);
        check(coldGame2.allowSerica, "Cold process Game 2 default launch recovers allowSerica=true (false -> true)");
        coldSessionState.verifySessionSericaBeforeCreate(coldGame2);
        coldSessionState.releaseLaunchReservation(coldGame2);

        // Control: explicit process-wide configureSericaPath("") keeps subsequent default sessions disabled (false -> false)
        check(coldSessionState.setSericaLibraryPath(""), "Process-wide setSericaLibraryPath(\"\") succeeds before load");
        eq(coldNativeMode[0], "disabled", "Process-wide disable reaches native core");
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation globalDisabled1 =
                coldSessionState.prepareForLaunch(false, null, false, null, true);
        check(!globalDisabled1.allowSerica, "Process-wide disable makes Game 1 allowSerica=false");
        coldSessionState.releaseLaunchReservation(globalDisabled1);
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation globalDisabled2 =
                coldSessionState.prepareForLaunch(false, null, false, null, true);
        check(!globalDisabled2.allowSerica, "Process-wide disable makes Game 2 allowSerica=false (false -> false)");
        coldSessionState.releaseLaunchReservation(globalDisabled2);

        // 8c. Round-2 P1: Concurrent launch reservation prevents Session B from overwriting Session A's
        //     Serica path while Session A is still mounting SAF resources before nativeCreate().
        final String[] raceNativeMode = {"automatic"};
        SelenisPlayerActivity.NativeLoaderState raceState = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) {}
                    @Override public void loadLibrary(String n) {}
                },
                payload -> {
                    if (payload == null) { raceNativeMode[0] = "automatic"; return true; }
                    if (payload.length == 0) { raceNativeMode[0] = "disabled"; return true; }
                    raceNativeMode[0] = "explicit:" + new String(payload, java.nio.charset.StandardCharsets.UTF_8);
                    return true;
                });
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation resA =
                raceState.prepareForLaunch(false, null, true, "/opt/a/libserica.so", true);
        check(resA.allowSerica, "Session A reserves /opt/a/libserica.so");
        eq(raceNativeMode[0], "explicit:/opt/a/libserica.so", "native configured to Session A path");

        // While Session A is still preparing SAF, Session B tries to switch to /opt/b/libserica.so -> REJECTED!
        boolean concurrentPathBThrew = false;
        try {
            raceState.prepareForLaunch(false, null, true, "/opt/b/libserica.so", true);
        } catch (IllegalStateException e) {
            concurrentPathBThrew = true;
        }
        check(concurrentPathBThrew, "Concurrent Session B with different Serica path B throws while Session A is active");
        eq(raceNativeMode[0], "explicit:/opt/a/libserica.so", "Failed Session B never mutates native Serica binding");
        check(!raceState.setSericaLibraryPath("/opt/b/libserica.so"), "Global path switch rejected while Session A reserved");
        check(!raceState.setSericaLibraryPath(""), "Global disable rejected while Session A reserved");
        check(!raceState.setSericaLibraryPath(null), "Global auto reset rejected while Session A reserved");
        eq(raceNativeMode[0], "explicit:/opt/a/libserica.so", "Rejected global setters preserve Session A native binding");

        // Concurrent per-session disable or identical path does NOT conflict with Session A
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation resDisable =
                raceState.prepareForLaunch(false, null, true, "", true);
        check(!resDisable.allowSerica, "Concurrent per-session disable allowed alongside Session A");
        raceState.releaseLaunchReservation(resDisable);
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation resSameA =
                raceState.prepareForLaunch(false, null, true, "/opt/a/libserica.so", true);
        check(resSameA.allowSerica, "Concurrent launch with identical Serica path A allowed");
        raceState.releaseLaunchReservation(resSameA);

        // Session A reaches nativeCreate(): verification confirms binding is still /opt/a/libserica.so
        raceState.verifySessionSericaBeforeCreate(resA);
        raceState.releaseLaunchReservation(resA);
        eq(raceState.activeReservationCount(), 0, "Session A reservation released cleanly");

        // Verification of null or released reservation (even allowSerica=false) must fail loudly
        boolean verifyNullThrew = false;
        try {
            raceState.verifySessionSericaBeforeCreate(null);
        } catch (IllegalStateException e) {
            verifyNullThrew = true;
        }
        check(verifyNullThrew, "verifySessionSericaBeforeCreate rejects null reservation");
        boolean verifyReleasedThrew = false;
        try {
            raceState.verifySessionSericaBeforeCreate(resA);
        } catch (IllegalStateException e) {
            verifyReleasedThrew = true;
        }
        check(verifyReleasedThrew, "verifySessionSericaBeforeCreate rejects released reservation");
        boolean verifyReleasedDisableThrew = false;
        try {
            raceState.verifySessionSericaBeforeCreate(resDisable);
        } catch (IllegalStateException e) {
            verifyReleasedDisableThrew = true;
        }
        check(verifyReleasedDisableThrew, "verifySessionSericaBeforeCreate rejects released disabled reservation");

        // Once Session A finishes without loading Serica (e.g. pure 2D), Session B with /opt/b/libserica.so succeeds
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation resB =
                raceState.prepareForLaunch(false, null, true, "/opt/b/libserica.so", true);
        check(resB.allowSerica, "After Session A releases (unloaded), Session B can bind /opt/b/libserica.so");
        eq(raceNativeMode[0], "explicit:/opt/b/libserica.so", "native updated to Session B after Session A released");
        raceState.releaseLaunchReservation(resB);

        // Active automatic-discovery session blocks concurrent explicit path override until released
        check(raceState.setSericaLibraryPath(null), "reset to automatic when no active reservation");
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation resAuto =
                raceState.prepareForLaunch(false, null, false, null, true);
        boolean autoVsExplicitThrew = false;
        try {
            raceState.prepareForLaunch(false, null, true, "/opt/c/libserica.so", true);
        } catch (IllegalStateException e) {
            autoVsExplicitThrew = true;
        }
        check(autoVsExplicitThrew, "Active automatic session rejects concurrent explicit Serica path");
        raceState.verifySessionSericaBeforeCreate(resAuto);
        raceState.releaseLaunchReservation(resAuto);
        eq(raceState.activeReservationCount(), 0, "all raceState reservations released");

        // 8d. Round-3 Blocker #1: Direct public nativeSetSericaPath(byte[]) routes through
        //     routeDirectNativeSericaPath and obeys identical active-session reservation checks.
        final String[] jniNativeMode = {"automatic"};
        final SelenisPlayerActivity.NativeLoaderState[] jniStateHolder = new SelenisPlayerActivity.NativeLoaderState[1];
        SelenisPlayerActivity.SericaNativeBridge simulatedPublicJni = payload -> {
            int action = jniStateHolder[0].routeDirectNativeSericaPath(payload);
            if (action == 1) return true;
            if (action != 2) return false;
            if (payload == null) { jniNativeMode[0] = "automatic"; return true; }
            if (payload.length == 0) { jniNativeMode[0] = "disabled"; return true; }
            jniNativeMode[0] = "explicit:" + new String(payload, java.nio.charset.StandardCharsets.UTF_8);
            return true;
        };
        jniStateHolder[0] = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) {}
                    @Override public void loadLibrary(String n) {}
                },
                simulatedPublicJni);
        SelenisPlayerActivity.NativeLoaderState.LaunchReservation jniResA =
                jniStateHolder[0].prepareForLaunch(false, null, true, "/opt/a/libserica.so", true);
        eq(jniNativeMode[0], "explicit:/opt/a/libserica.so", "JNI joint fixture configured to A");
        // Direct public nativeSetSericaPath(B / "" / null) MUST return false and NOT mutate native state!
        check(!simulatedPublicJni.setSericaPath("/opt/b/libserica.so".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "direct public nativeSetSericaPath(B) rejected while Session A holds A");
        check(!simulatedPublicJni.setSericaPath(new byte[0]),
                "direct public nativeSetSericaPath(\"\") rejected while Session A holds A");
        check(!simulatedPublicJni.setSericaPath(null),
                "direct public nativeSetSericaPath(null) rejected while Session A holds A");
        eq(jniNativeMode[0], "explicit:/opt/a/libserica.so", "rejected direct JNI calls preserve native binding A");
        eq(jniStateHolder[0].configuredSericaPath(), "/opt/a/libserica.so", "rejected direct JNI calls preserve Java binding A");
        // Re-asserting identical A via direct public JNI succeeds idempotently
        check(simulatedPublicJni.setSericaPath("/opt/a/libserica.so".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "direct public nativeSetSericaPath(A) idempotent while Session A holds A");
        jniStateHolder[0].verifySessionSericaBeforeCreate(jniResA);
        jniStateHolder[0].releaseLaunchReservation(jniResA);
        // Once Session A releases, direct public nativeSetSericaPath(B) succeeds and syncs Java state too!
        check(simulatedPublicJni.setSericaPath("/opt/b/libserica.so".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "direct public nativeSetSericaPath(B) succeeds after Session A releases");
        eq(jniNativeMode[0], "explicit:/opt/b/libserica.so", "native updated to B after release");
        eq(jniStateHolder[0].configuredSericaPath(), "/opt/b/libserica.so", "Java state synced with direct JNI update B");
        // Direct public JNI rejects invalid relative / NUL / oversized paths
        check(!simulatedPublicJni.setSericaPath("relative.so".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "direct public JNI rejects relative path");
        check(!simulatedPublicJni.setSericaPath("/opt/a\0b.so".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "direct public JNI rejects embedded NUL");
        byte[] hugeBytes = new byte[4097];
        Arrays.fill(hugeBytes, (byte) 'x');
        hugeBytes[0] = (byte) '/';
        check(!simulatedPublicJni.setSericaPath(hugeBytes), "direct public JNI rejects >4096-byte path");
        // Round-4 P1: Strict UTF-8 rejection (never stores U+FFFD in Java while C++ stores raw bytes)
        check(!simulatedPublicJni.setSericaPath(new byte[]{'/', (byte) 0xFF, (byte) 0xFE, 'a'}),
                "direct public JNI rejects invalid UTF-8 bytes 0xFF 0xFE");
        check(!simulatedPublicJni.setSericaPath(new byte[]{'/', (byte) 0xC0, (byte) 0xAF, 'a'}),
                "direct public JNI rejects overlong UTF-8 sequence");
        check(!simulatedPublicJni.setSericaPath(new byte[]{'/', (byte) 0xE2, (byte) 0x82}),
                "direct public JNI rejects truncated multi-byte UTF-8 sequence");
        eq(jniNativeMode[0], "explicit:/opt/b/libserica.so", "invalid UTF-8 leaves native binding untouched");
        eq(jniStateHolder[0].configuredSericaPath(), "/opt/b/libserica.so", "invalid UTF-8 leaves Java binding untouched");
        // Round-4 P1: Private snapshot prevents caller buffer reuse / concurrent mutation from diverging Java vs C++
        final byte[] mutableBuf = "/fixture/one".getBytes(java.nio.charset.StandardCharsets.UTF_8);
        final byte[][] receivedNativePayload = {null};
        final SelenisPlayerActivity.NativeLoaderState[] snapHolder = new SelenisPlayerActivity.NativeLoaderState[1];
        SelenisPlayerActivity.SericaNativeBridge snapBridge = payload -> {
            int action = snapHolder[0].routeDirectNativeSericaPath(payload);
            if (action == 1) return true;
            if (action != 2) return false;
            // Mutate caller's original buffer in-place before native reads payload:
            // because routeDirectNativeSericaPath made a private snapshot, payload must still be "/fixture/one".
            byte[] two = "/fixture/two".getBytes(java.nio.charset.StandardCharsets.UTF_8);
            System.arraycopy(two, 0, mutableBuf, 0, two.length);
            receivedNativePayload[0] = payload;
            return true;
        };
        snapHolder[0] = new SelenisPlayerActivity.NativeLoaderState(
                new SelenisPlayerActivity.NativeLibraryLoader() {
                    @Override public void loadPath(String p) {}
                    @Override public void loadLibrary(String n) {}
                },
                snapBridge);
        check(snapBridge.setSericaPath(mutableBuf), "snapshot direct JNI call succeeds");
        check(receivedNativePayload[0] != mutableBuf, "native receives defensive copy, not caller mutable buffer");
        eq(new String(receivedNativePayload[0], java.nio.charset.StandardCharsets.UTF_8), "/fixture/one",
                "native observes original /fixture/one despite caller mutating buffer to /fixture/two");
        eq(snapHolder[0].configuredSericaPath(), "/fixture/one",
                "Java and native record identical /fixture/one snapshot");

        // 9. P1 #5: Exported Activity refuses NATIVE_LIBRARY_DIR / SERICA_LIBRARY_PATH Intent extras
        SelenisPlayerActivity.validateIntentNativeOverridesAllowed(false, true, true);
        SelenisPlayerActivity.validateIntentNativeOverridesAllowed(true, false, false);
        boolean exportedDirBlocked = false;
        try { SelenisPlayerActivity.validateIntentNativeOverridesAllowed(true, true, false); }
        catch (SecurityException e) { exportedDirBlocked = true; }
        check(exportedDirBlocked, "exported Activity rejects NATIVE_LIBRARY_DIR extra");
        boolean exportedSericaBlocked = false;
        try { SelenisPlayerActivity.validateIntentNativeOverridesAllowed(true, false, true); }
        catch (SecurityException e) { exportedSericaBlocked = true; }
        check(exportedSericaBlocked, "exported Activity rejects SERICA_LIBRARY_PATH extra");

        // 10. P1 #3 + SelenisHost configuration & LaunchConfig validation
        SelenisHost.configureLibraryDir(dirA);
        check(SelenisHost.configureSericaPath(""), "empty serica path accepted before native load");
        check(SelenisHost.configureSericaPath(null), "null restores default serica resolution");
        SelenisHost.configureLibraryDir(null);
        boolean badNul = false;
        try { SelenisHost.configureSericaPath("/tmp/a\0b.so"); } catch (IllegalArgumentException e) { badNul = true; }
        check(badNul, "NUL in serica path rejected");
        boolean badRelative = false;
        try { SelenisHost.configureSericaPath("relative/libserica.so"); } catch (IllegalArgumentException e) { badRelative = true; }
        check(badRelative, "relative serica path rejected");
        StringBuilder huge = new StringBuilder("/");
        for (int i = 0; i < 4200; i++) huge.append('a');
        boolean badHuge = false;
        try { SelenisHost.configureSericaPath(huge.toString()); } catch (IllegalArgumentException e) { badHuge = true; }
        check(badHuge, "overlong (>4096 bytes) serica path rejected");

        boolean badEmptyCfg = false;
        try { new SelenisHost.LaunchConfig().validate(); } catch (IllegalArgumentException e) { badEmptyCfg = true; }
        check(badEmptyCfg, "LaunchConfig without gamePath or documentTree rejected");
        boolean badRelCfg = false;
        try {
            new SelenisHost.LaunchConfig().gamePath("/games/demo").sericaLibraryPath("libserica.so").validate();
        } catch (IllegalArgumentException e) {
            badRelCfg = true;
        }
        check(badRelCfg, "LaunchConfig rejects relative sericaLibraryPath");

        SelenisHost.LaunchConfig okCfg = new SelenisHost.LaunchConfig()
                .gamePath("/games/demo")
                .saveDataPath("/saves/demo")
                .nativeLibraryDir(dirA)
                .sericaLibraryPath(fSerica.getCanonicalPath())
                .allowSerica(true)
                .backAction(SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM)
                .pcTouchCompat(SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO)
                .debugHud(false);
        okCfg.validate();
        check(okCfg.sericaPathConfigured && fSerica.getCanonicalPath().equals(okCfg.sericaLibraryPath),
                "LaunchConfig preserves explicit serica path");
    }

    private static void testDialogInputTouchTrackerAndBackPolicy() {
        // 1. Dialog input sanitizer: C0/DEL/C1 stripped, Unicode scalar truncation (never splits surrogate pairs)
        eq(SelenisPlayerActivity.sanitizeDialogInput("义大", 0), "义大", "default name preserved");
        eq(SelenisPlayerActivity.sanitizeDialogInput("义大\r\n\t\u0000\u001F\u007F\u0080\u009F!", 0), "义大!", "C0/DEL/C1 stripped");
        eq(SelenisPlayerActivity.sanitizeDialogInput("A B~", 0), "A B~", "printable ASCII preserved");
        String emojiName = "义\uD83D\uDE00大\uD83D\uDE01"; // 4 Unicode code points, 6 UTF-16 chars
        eq(SelenisPlayerActivity.sanitizeDialogInput(emojiName, 2), "义\uD83D\uDE00", "2 code points keeps full surrogate pair");
        eq(SelenisPlayerActivity.sanitizeDialogInput(emojiName, 3), "义\uD83D\uDE00大", "3 code points keeps 3rd char");
        eq(SelenisPlayerActivity.sanitizeDialogInput(null, 8), "", "null input -> empty");
        check(SelenisPlayerActivity.isDisallowedDialogControl('\n'), "LF disallowed");
        check(SelenisPlayerActivity.isDisallowedDialogControl(0x7F), "DEL disallowed");
        check(SelenisPlayerActivity.isDisallowedDialogControl(0x85), "C1 NEL disallowed");
        check(!SelenisPlayerActivity.isDisallowedDialogControl(' '), "space allowed");
        check(!SelenisPlayerActivity.isDisallowedDialogControl(0xA0), "NBSP allowed");

        // 2. Back action resolution & PC touch compat sanitization
        eq(SelenisPlayerActivity.BACK_ACTION, "org.selenis.player.BACK_ACTION", "BACK_ACTION extra key");
        eq(SelenisPlayerActivity.PC_TOUCH_COMPAT, "org.selenis.player.PC_TOUCH_COMPAT", "PC_TOUCH_COMPAT extra key");
        eq(SelenisPlayerActivity.resolveBackActionExtra(true, SelenisPlayerActivity.BACK_ACTION_GAME_KEY, true),
           SelenisPlayerActivity.BACK_ACTION_GAME_KEY, "explicit GAME_KEY");
        eq(SelenisPlayerActivity.resolveBackActionExtra(true, SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM, false),
           SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM, "explicit EXIT_CONFIRM");
        eq(SelenisPlayerActivity.resolveBackActionExtra(true, SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT, true),
           SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT, "explicit EXIT_DIRECT");
        eq(SelenisPlayerActivity.resolveBackActionExtra(true, 99, true),
           SelenisPlayerActivity.BACK_ACTION_GAME_KEY, "unknown BACK_ACTION falls back to GAME_KEY");
        eq(SelenisPlayerActivity.resolveBackActionExtra(false, 0, true),
           SelenisPlayerActivity.BACK_ACTION_EXIT_CONFIRM, "legacy BACK_CONFIRM=true -> EXIT_CONFIRM");
        eq(SelenisPlayerActivity.resolveBackActionExtra(false, 0, false),
           SelenisPlayerActivity.BACK_ACTION_EXIT_DIRECT, "legacy BACK_CONFIRM=false -> EXIT_DIRECT");
        eq(SelenisPlayerActivity.sanitizePcTouchCompat("auto"), "auto", "compat auto");
        eq(SelenisPlayerActivity.sanitizePcTouchCompat("on"), "on", "compat on");
        eq(SelenisPlayerActivity.sanitizePcTouchCompat("off"), "off", "compat off");
        eq(SelenisPlayerActivity.sanitizePcTouchCompat(null), "auto", "compat null -> auto");
        eq(SelenisPlayerActivity.sanitizePcTouchCompat("bogus"), "auto", "compat unknown -> auto");

        // 3. TouchTracker prevents duplicate live touch ID & unknown touch ID release after focus loss
        SelenisPlayerActivity.TouchTracker tracker = new SelenisPlayerActivity.TouchTracker();
        check(!tracker.onPrimaryDown(0), "fresh primary down needs no cancel");
        check(tracker.isLive(0), "pointer 0 live");
        check(!tracker.onPointerDown(1), "second finger needs no cancel");
        eq(tracker.size(), 2, "two live pointers");
        check(tracker.onPointerUp(1), "pointer 1 release forwarded");
        check(!tracker.onPointerUp(1), "duplicate pointer 1 release suppressed");
        // Simulate swallowed ACTION_UP followed by new ACTION_DOWN with same id 0
        check(tracker.onPrimaryDown(0), "stale pointer triggers cancel before new primary down");
        eq(tracker.size(), 1, "only new primary pointer live");
        // Simulate duplicate secondary pointer down
        check(tracker.onPointerDown(0), "duplicate pointer down triggers cancel");
        eq(tracker.size(), 1, "re-seeded single pointer live");
        // Simulate window focus loss cancelling live pointers, followed by trailing MOVE / UP
        check(tracker.cancelAll(), "cancelAll returns true when pointers active");
        check(!tracker.cancelAll(), "second cancelAll is a no-op");
        check(!tracker.isLive(0), "trailing MOVE suppressed after focus-loss cancel");
        check(!tracker.onPointerUp(0), "trailing UP suppressed after focus-loss cancel");
    }

    private static void testHostLifecycleAndAdaptiveHudMatrix() throws Exception {
        eq(SelenisPlayerActivity.SAVE_DATA_PATH, "SaveDataPath", "SaveDataPath intent extra matches native C++");
        check(SelenisPlayerActivity.awaitSessionClosed(50L), "awaitSessionClosed returns true when idle");
        // Verify explicit exit callback exists and unsafe status==15 polling helper is absent
        java.lang.reflect.Method exitCb = SelenisPlayerActivity.class.getDeclaredMethod("onNativeExitRequested");
        eq(exitCb.getReturnType(), void.class, "onNativeExitRequested returns void");
        boolean hasLegacyPoll = false;
        for (java.lang.reflect.Method m : SelenisPlayerActivity.class.getDeclaredMethods()) {
            if ("parseDebugScriptStatus".equals(m.getName())) hasLegacyPoll = true;
        }
        check(!hasLegacyPoll, "legacy status==15 polling helper must be removed");
        // Verify PlayerDiagnostics phone vs tablet adaptive scaling & formatting helpers
        check(PlayerDiagnostics.isCompactPhone(2400, 1080, 3.0f), "1080p phone landscape (360dp short) is compact");
        check(PlayerDiagnostics.isCompactPhone(3200, 1440, 3.5f), "Xiaomi 15U landscape (~411dp short) is compact");
        check(!PlayerDiagnostics.isCompactPhone(2560, 1440, 2.25f), "MuMu tablet 1440p@360dpi (640dp short) is non-compact");
        eq(PlayerDiagnostics.formatCollapsedBadge(60.0, 1.8), "60.0 FPS · 1.8 ms", "collapsed badge format");
        String condensed = PlayerDiagnostics.condenseNativeDetails("Selenis 0.80.0   GLES 3\n1280x720   PFS 2   frame 420");
        eq(condensed, "Selenis 0.80.0 · GLES 3\n1280x720 · PFS 2 · frame 420", "condensed native details");
        String compactBody = PlayerDiagnostics.formatExpandedMetrics(true, 60.0, 1.8, 3.2, 42.0, "Selenis 0.80.0   GLES 3");
        check(compactBody.startsWith("60.0 FPS · P95 1.8ms · max 3.2ms · 42M\n"), "compact expanded metrics header");
        check(compactBody.contains("Selenis 0.80.0 · GLES 3"), "compact expanded details condensed");
        String tabletBody = PlayerDiagnostics.formatExpandedMetrics(false, 60.0, 1.8, 3.2, 42.0, "Selenis 0.80.0   GLES 3");
        check(tabletBody.contains("60.0 FPS（提交）"), "tablet expanded header preserved");
        // Verify game-viewport aspect-fit inset calculation & canvas dimension parser
        int[] sz1 = PlayerDiagnostics.parseCanvasSize("Selenis 0.1.0\n1280×720   PFS 2   frame 437");
        check(sz1 != null && sz1[0] == 1280 && sz1[1] == 720, "parse unicode multiplication 1280x720");
        int[] sz2 = PlayerDiagnostics.parseCanvasSize("800x600   PFS 1");
        check(sz2 != null && sz2[0] == 800 && sz2[1] == 600, "parse ascii x 800x600");
        check(PlayerDiagnostics.parseCanvasSize("no size here") == null, "absent size returns null");
        // 20:9 phone (2400x1080) showing 16:9 (1280x720) -> 1920x1080 centered -> 240px pillarbox left/right
        int[] vpPhone = PlayerDiagnostics.computeViewportInsets(2400, 1080, 1280, 720);
        eq(vpPhone[0], 240, "20:9 phone 16:9 left pillarbox");
        eq(vpPhone[1], 0, "20:9 phone 16:9 top inset");
        eq(vpPhone[2], 240, "20:9 phone 16:9 right pillarbox");
        eq(vpPhone[3], 0, "20:9 phone 16:9 bottom inset");
        // 16:9 tablet (2560x1440) showing 16:9 (1280x720) -> 0 insets
        int[] vpExact = PlayerDiagnostics.computeViewportInsets(2560, 1440, 1280, 720);
        eq(vpExact[0], 0, "16:9 exact left inset");
        eq(vpExact[2], 0, "16:9 exact right inset");
        // 4:3 tablet (2000x1500) showing 16:9 (1280x720) -> 2000x1125 centered -> letterbox top/bottom
        int[] vpLetter = PlayerDiagnostics.computeViewportInsets(2000, 1500, 1280, 720);
        eq(vpLetter[0], 0, "4:3 letterbox left inset");
        eq(vpLetter[1], 187, "4:3 letterbox top inset");
        eq(vpLetter[3], 188, "4:3 letterbox bottom inset");
    }

    private static void checkInspectSubsetOfLaunch(String path, boolean folder, boolean expectedInspect, String msg) {
        boolean actualInspect = GameDocuments.mountInspect(path, folder);
        eq(actualInspect, expectedInspect, msg + " (mountInspect)");
        if (actualInspect) {
            check(GameDocuments.mountFull(path, folder), msg + " (mountInspect MUST be a subset of mountFull)");
        }
    }

    private static void testMountInspectFilterMatrix() {
        checkInspectSubsetOfLaunch(null, false, false, "null file");
        checkInspectSubsetOfLaunch("", false, false, "empty file");
        checkInspectSubsetOfLaunch("", true, false, "empty folder");

        // Root files & packs (exact lowercase mount roots matching mountFull & Android ext4 packaged_game.cpp;
        // case-insensitive .pfs* pack detection)
        checkInspectSubsetOfLaunch("system.ini", false, true, "system.ini");
        checkInspectSubsetOfLaunch("SYSTEM.INI", false, false, "uppercase SYSTEM.INI rejected for ext4/launch parity");
        checkInspectSubsetOfLaunch("tag.ini", false, true, "tag.ini");
        checkInspectSubsetOfLaunch("macro.iet", false, true, "macro.iet");
        checkInspectSubsetOfLaunch("root.pfs", false, true, "root.pfs");
        checkInspectSubsetOfLaunch("SAMPLE.PFS.060", false, true, "SAMPLE.PFS.060");
        checkInspectSubsetOfLaunch("readme.txt", false, false, "readme.txt");
        checkInspectSubsetOfLaunch("cover.png", false, false, "cover.png");
        checkInspectSubsetOfLaunch("root.pfs.1234", false, false, "root.pfs.1234 invalid suffix");

        // debug/lua/index.lua strict allowlist (exact lowercase for ext4 & launch parity)
        checkInspectSubsetOfLaunch("debug", true, true, "debug dir");
        checkInspectSubsetOfLaunch("debug/lua", true, true, "debug/lua dir");
        checkInspectSubsetOfLaunch("debug/lua/index.lua", false, true, "debug/lua/index.lua");
        checkInspectSubsetOfLaunch("DEBUG", true, false, "uppercase DEBUG dir rejected");
        checkInspectSubsetOfLaunch("DEBUG/LUA", true, false, "uppercase DEBUG/LUA dir rejected");
        checkInspectSubsetOfLaunch("DEBUG/LUA/INDEX.LUA", false, false, "uppercase DEBUG/LUA/INDEX.LUA rejected");
        checkInspectSubsetOfLaunch("debug/other", true, false, "debug/other dir rejected");
        checkInspectSubsetOfLaunch("debug/lua/sub", true, false, "debug/lua/sub dir rejected");
        checkInspectSubsetOfLaunch("debug/lua/other.lua", false, false, "debug/lua/other.lua rejected");
        checkInspectSubsetOfLaunch("debug/index.lua", false, false, "debug/index.lua rejected");

        // system/** recursive bounded depth 6 (exact lowercase system/ root, case-insensitive extensions & nested names)
        checkInspectSubsetOfLaunch("system", true, true, "system dir");
        checkInspectSubsetOfLaunch("System", true, false, "uppercase System dir rejected for ext4/launch parity");
        checkInspectSubsetOfLaunch("System/table/list_android.tbl", false, false, "uppercase System/ file rejected");
        checkInspectSubsetOfLaunch("system/custom", true, true, "system/custom dir");
        checkInspectSubsetOfLaunch("system/SubDir", true, true, "system mixed-case subdir allowed");
        checkInspectSubsetOfLaunch("system/SubDir/List_Android.TBL", false, true, "system mixed-case file/ext allowed");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e", true, true, "system depth 5 dir allowed");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e/f", true, false, "system depth 6 dir blocked");
        checkInspectSubsetOfLaunch("system/first.iet", false, true, "system/first.iet");
        checkInspectSubsetOfLaunch("system/table/list_android.tbl", false, true, "system/table/list_android.tbl");
        checkInspectSubsetOfLaunch("system/any/nested/dir/boot.lua", false, true, "nested system lua");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e/d6.iet", false, true, "depth 6 .iet");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e/d6.ini", false, true, "depth 6 .ini");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e/d6.lua", false, true, "depth 6 .lua");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e/d6.tbl", false, true, "depth 6 .tbl");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e/d6.csv", false, true, "depth 6 .csv");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e/d6.asb", false, true, "depth 6 .asb");
        checkInspectSubsetOfLaunch("system/a/b/c/d/e/f/d7.lua", false, false, "depth 7 lua blocked");
        checkInspectSubsetOfLaunch("system/image/bg.png", false, false, "system png blocked");
        checkInspectSubsetOfLaunch("system/voice.ogg", false, false, "system ogg blocked");
        checkInspectSubsetOfLaunch("system/font.ttf", false, false, "system ttf blocked");
        checkInspectSubsetOfLaunch("system/.lua", false, false, "dotfile system/.lua blocked");
        checkInspectSubsetOfLaunch("system/table/.tbl", false, false, "dotfile system/table/.tbl blocked");
        checkInspectSubsetOfLaunch("system_extra", true, false, "system_extra dir blocked");
        checkInspectSubsetOfLaunch("system_extra/a.lua", false, false, "system_extra file blocked");

        // image/fg/**/*.psb placeholders (exact lowercase image/fg/ root, case-insensitive .psb extension)
        checkInspectSubsetOfLaunch("image", true, true, "image dir");
        checkInspectSubsetOfLaunch("image/fg", true, true, "image/fg dir");
        checkInspectSubsetOfLaunch("IMAGE", true, false, "uppercase IMAGE dir rejected");
        checkInspectSubsetOfLaunch("IMAGE/FG", true, false, "uppercase IMAGE/FG dir rejected");
        checkInspectSubsetOfLaunch("IMAGE/FG/hero.psb", false, false, "uppercase IMAGE/FG/ file rejected");
        checkInspectSubsetOfLaunch("image/fg/sub", true, true, "image/fg/sub dir");
        checkInspectSubsetOfLaunch("image/fg/a/b/c/d", true, true, "image/fg depth 5 dir");
        checkInspectSubsetOfLaunch("image/fg/a/b/c/d/e", true, false, "image/fg depth 6 dir blocked");
        checkInspectSubsetOfLaunch("image/fg/hero.psb", false, true, "image/fg/hero.psb");
        checkInspectSubsetOfLaunch("image/fg/sub/Hero.PSB", false, true, "image/fg/sub/Hero.PSB");
        checkInspectSubsetOfLaunch("image/fg/a/b/c/d/d6.psb", false, true, "image/fg depth 6 psb");
        checkInspectSubsetOfLaunch("image/fg/a/b/c/d/e/d7.psb", false, false, "image/fg depth 7 psb blocked");
        checkInspectSubsetOfLaunch("image/fg/tex.png", false, false, "image/fg/tex.png blocked");
        checkInspectSubsetOfLaunch("image/fg/.psb", false, false, "dotfile image/fg/.psb blocked");
        check(!GameDocuments.isInspectPlaceholder("image/fg/.psb"), "dotfile image/fg/.psb not placeholder");
        checkInspectSubsetOfLaunch("image/bg", true, false, "image/bg dir blocked");
        checkInspectSubsetOfLaunch("image/bg/hero.psb", false, false, "image/bg/hero.psb blocked");
        checkInspectSubsetOfLaunch("image/hero.psb", false, false, "image/hero.psb blocked");
        checkInspectSubsetOfLaunch("image/fg_extra", true, false, "image/fg_extra dir blocked");
        checkInspectSubsetOfLaunch("image/fg_extra/hero.psb", false, false, "image/fg_extra/hero.psb blocked");

        // movie/** strictly blocked in inspect (allowed in launch mountFull)
        checkInspectSubsetOfLaunch("movie", true, false, "movie dir blocked");
        checkInspectSubsetOfLaunch("movie/op.ogv", false, false, "movie file blocked");
        check(GameDocuments.mountFull("movie", true), "movie dir allowed in mountFull");
        check(GameDocuments.mountFull("movie/op.ogv", false), "movie file allowed in mountFull");

        // isInspectPlaceholder
        check(GameDocuments.isInspectPlaceholder("image/fg/hero.psb"), "placeholder root fg");
        check(GameDocuments.isInspectPlaceholder("image/fg/sub/Model.PSB"), "placeholder nested fg uppercase ext");
        check(!GameDocuments.isInspectPlaceholder("IMAGE/FG/sub/Model.PSB"), "uppercase IMAGE/FG not placeholder");
        check(!GameDocuments.isInspectPlaceholder("image/bg/hero.psb"), "non-fg psb not placeholder");
        check(!GameDocuments.isInspectPlaceholder("image/fg/tex.png"), "fg png not placeholder");
        check(!GameDocuments.isInspectPlaceholder("system/foo.psb"), "system psb not placeholder");
        check(!GameDocuments.isInspectPlaceholder(null), "null not placeholder");
    }

    private static void testForInspectPackOnlyAndNullArg(File dir) throws Exception {
        dir.mkdirs();
        File noBackup = new File(dir, "nobackup");
        noBackup.mkdirs();
        File pack0 = new File(dir, "root.pfs");
        Files.write(pack0.toPath(), "pf8dummycontent1234".getBytes(StandardCharsets.UTF_8));
        File pack1 = new File(dir, "root.pfs.000");
        Files.write(pack1.toPath(), "pf8patchcontent5678".getBytes(StandardCharsets.UTF_8));

        FakeSaf saf = new FakeSaf(noBackup);
        saf.packFile("root.pfs", pack0);
        saf.packFile("root.pfs.000", pack1);
        saf.dir("root", "movie");
        saf.file("movie", "op.ogv", null, 50_000_000L, 1000L);
        // Non-lowercase mount roots ignored by launch mountFull & ext4 packaged_game.cpp
        // must also be ignored by forInspect so pack-only game==null stays intact.
        saf.file("root", "SYSTEM.INI", null, 64L, 1000L);
        saf.dir("root", "System");
        saf.file("System", "init.lua", null, 64L, 1000L);
        saf.dir("root", "DEBUG");
        saf.dir("DEBUG", "LUA");
        saf.file("DEBUG/LUA", "INDEX.LUA", null, 64L, 1000L);
        saf.dir("root", "IMAGE");
        saf.dir("IMAGE", "FG");
        saf.file("IMAGE/FG", "hero.psb", null, 64L, 1000L);

        Uri tree = Uri.parse("content://fake/tree/root");
        try (GameDocuments mount = GameDocuments.forInspect(saf.context(), tree, () -> false)) {
            eq(mount.packs.size(), 2, "pack-only 2 fds");
            eq(mount.names.size(), 2, "pack-only 2 names");
            check(!mount.hasLooseFiles(), "pack-only hasLooseFiles == false");
            check(!mount.directory.exists(), "pack-only does not create game-inspect dir");
            eq(mount.directory.getParentFile().getName(), "game-inspect", "isolated under game-inspect bucket");
            byte[] gameArg = SelenisPlayerActivity.inspectGameArgument(mount);
            check(gameArg == null, "pack-only inspectGameArgument MUST be null (not empty byte[])");
        }
        check(saf.openedStreams.isEmpty(), "pack-only never opens InputStream");
        eq(saf.openedPfs.size(), 2, "2 PFDs opened");
        for (ParcelFileDescriptor pfd : saf.openedPfs) {
            check(pfd.closed, "PFD closed after try-with-resources");
        }
        check(SelenisPlayerActivity.inspectGameArgument(null) == null, "null mount -> null game arg");
    }

    private static void testForInspectParityAndPlaceholdersAndPrune(File dir) throws Exception {
        dir.mkdirs();
        File noBackup = new File(dir, "nobackup");
        noBackup.mkdirs();
        Uri tree = Uri.parse("content://fake/tree/root");
        String treeId = GameDocuments.id(tree.toString());

        // Pre-populate sibling game-mounts/<id> with sentinel data that must NEVER be touched
        File launchMountDir = new File(new File(noBackup, "game-mounts"), treeId);
        File launchSentinel = new File(launchMountDir, "image/fg/hero.psb");
        launchSentinel.getParentFile().mkdirs();
        byte[] sentinelBody = "REAL_LAUNCH_MODEL_BYTES_UNTOUCHED".getBytes(StandardCharsets.UTF_8);
        Files.write(launchSentinel.toPath(), sentinelBody);

        File pack0 = new File(dir, "root.pfs");
        Files.write(pack0.toPath(), "pf8rootvolume12345".getBytes(StandardCharsets.UTF_8));

        FakeSaf saf = new FakeSaf(noBackup);
        saf.packFile("root.pfs", pack0);
        // Root config files
        byte[] iniBytes = "[ANDROID]\nBoot=system/first.iet\n".getBytes(StandardCharsets.UTF_8);
        saf.file("root", "system.ini", iniBytes, (long) iniBytes.length, 1500L);
        // debug/lua/index.lua + rejected sibling
        saf.dir("root", "debug");
        saf.dir("debug", "lua");
        byte[] dbgBytes = "-- debug override\nreturn 1\n".getBytes(StandardCharsets.UTF_8);
        saf.file("debug/lua", "index.lua", dbgBytes, (long) dbgBytes.length, 2000L);
        saf.file("debug/lua", "ignored.lua", null, 100L, 2000L);

        // system nested up to depth 6 + depth 7 rejected + media rejected
        saf.dir("root", "system");
        saf.dir("system", "custom");
        saf.dir("system/custom", "tbls");
        byte[] tblBytes = "android_table_ok".getBytes(StandardCharsets.UTF_8);
        saf.file("system/custom/tbls", "list_android.tbl", tblBytes, (long) tblBytes.length, 2001L);
        saf.dir("system", "a");
        saf.dir("system/a", "b");
        saf.dir("system/a/b", "c");
        saf.dir("system/a/b/c", "d");
        saf.dir("system/a/b/c/d", "e");
        byte[] d6Bytes = "boot_d6".getBytes(StandardCharsets.UTF_8);
        saf.file("system/a/b/c/d/e", "boot.lua", d6Bytes, (long) d6Bytes.length, 2002L);
        saf.dir("system/a/b/c/d/e", "f");
        saf.file("system/a/b/c/d/e/f", "too_deep.lua", null, 10L, 2002L);
        saf.file("system", "voice.ogg", null, 5000L, 2002L);

        // image/fg/**/*.psb multi-MB models (data == null proves openInputStream is NEVER called)
        saf.dir("root", "image");
        saf.dir("image", "fg");
        saf.file("image/fg", "hero.psb", null, 55_000_000L, 3000L);
        saf.dir("image/fg", "sub");
        saf.file("image/fg/sub", "Boss.PSB", null, 120_000_000L, 3001L);
        saf.file("image/fg/sub", "unknown_size.psb", null, null, null);
        saf.file("image/fg", "texture.png", null, 4096L, 3002L);
        saf.dir("image", "bg");
        saf.file("image/bg", "wrong.psb", null, 1024L, 3002L);

        File inspectDir;
        try (GameDocuments mount = GameDocuments.forInspect(saf.context(), tree, () -> false)) {
            inspectDir = mount.directory;
            check(mount.hasLooseFiles(), "parity hasLooseFiles == true");
            byte[] gameArg = SelenisPlayerActivity.inspectGameArgument(mount);
            check(gameArg != null, "parity gameArg non-null");
            eq(new String(gameArg, StandardCharsets.UTF_8), inspectDir.getPath(), "gameArg points to game-inspect/<id>");
            check(inspectDir.getPath().contains("game-inspect"), "in game-inspect bucket");

            eq(new String(Files.readAllBytes(new File(inspectDir, "system.ini").toPath()), StandardCharsets.UTF_8),
               "[ANDROID]\nBoot=system/first.iet\n", "root system.ini mirrored");
            eq(new String(Files.readAllBytes(new File(inspectDir, "debug/lua/index.lua").toPath()), StandardCharsets.UTF_8),
               "-- debug override\nreturn 1\n", "debug/lua/index.lua mirrored");
            check(!new File(inspectDir, "debug/lua/ignored.lua").exists(), "debug/lua/ignored.lua skipped");
            eq(new String(Files.readAllBytes(new File(inspectDir, "system/custom/tbls/list_android.tbl").toPath()), StandardCharsets.UTF_8),
               "android_table_ok", "nested system tbl mirrored");
            eq(new String(Files.readAllBytes(new File(inspectDir, "system/a/b/c/d/e/boot.lua").toPath()), StandardCharsets.UTF_8),
               "boot_d6", "depth 6 system lua mirrored");
            check(!new File(inspectDir, "system/a/b/c/d/e/f/too_deep.lua").exists(), "depth 7 lua skipped");
            check(!new File(inspectDir, "system/voice.ogg").exists(), "system ogg skipped");

            // Check 0-byte PSB placeholders
            File ph1 = new File(inspectDir, "image/fg/hero.psb");
            File ph2 = new File(inspectDir, "image/fg/sub/Boss.PSB");
            File ph3 = new File(inspectDir, "image/fg/sub/unknown_size.psb");
            check(ph1.isFile() && ph1.length() == 0L, "hero.psb is 0-byte placeholder");
            check(ph2.isFile() && ph2.length() == 0L, "sub/Boss.PSB is 0-byte placeholder");
            check(ph3.isFile() && ph3.length() == 0L, "sub/unknown_size.psb is 0-byte placeholder");
            check(!new File(inspectDir, "image/fg/texture.png").exists(), "image/fg/texture.png skipped");
            check(!new File(inspectDir, "image/bg/wrong.psb").exists(), "image/bg/wrong.psb skipped");

            JSONObject docs = new JSONObject(new String(Files.readAllBytes(new File(inspectDir, ".documents").toPath()), StandardCharsets.UTF_8));
            check(docs.getString("image/fg/hero.psb").startsWith("placeholder\n"), ".documents records placeholder signature");
            check(docs.has("image/fg/sub/Boss.PSB"), ".documents records nested Boss.PSB");
            check(docs.has("debug/lua/index.lua"), ".documents records debug/lua/index.lua");
            check(docs.has("system/a/b/c/d/e/boot.lua"), ".documents records depth-6 boot.lua");
        }

        check(!saf.openedStreams.contains("image/fg/hero.psb"), "never streamed hero.psb");
        check(!saf.openedStreams.contains("image/fg/sub/Boss.PSB"), "never streamed Boss.PSB");
        check(!saf.openedStreams.contains("image/fg/sub/unknown_size.psb"), "never streamed unknown_size.psb");

        // Second run: unchanged -> cached (no stream reads!) + corrupted placeholder restored to 0 bytes
        saf.openedStreams.clear();
        File ph1 = new File(inspectDir, "image/fg/hero.psb");
        Files.write(ph1.toPath(), "CORRUPTED".getBytes(StandardCharsets.UTF_8));
        try (GameDocuments mount = GameDocuments.forInspect(saf.context(), tree, () -> false)) {
            check(mount.hasLooseFiles(), "2nd run still hasLooseFiles");
            check(ph1.isFile() && ph1.length() == 0L, "corrupted placeholder restored to 0 bytes");
        }
        check(saf.openedStreams.isEmpty(), "2nd run reused cached scripts without re-streaming");

        // Third run: remove all PSB placeholders and debug/lua/index.lua -> prune removes them + empty dirs
        saf.removeChild("image/fg", "hero.psb");
        saf.removeChild("image/fg/sub", "Boss.PSB");
        saf.removeChild("image/fg/sub", "unknown_size.psb");
        saf.removeChild("debug/lua", "index.lua");
        try (GameDocuments mount = GameDocuments.forInspect(saf.context(), tree, () -> false)) {
            check(mount.hasLooseFiles(), "still has remaining loose files");
            check(!new File(inspectDir, "image/fg/hero.psb").exists(), "pruned hero.psb");
            check(!new File(inspectDir, "image/fg/sub/Boss.PSB").exists(), "pruned Boss.PSB");
            check(!new File(inspectDir, "image").exists(), "pruned empty image/ dir tree");
            check(!new File(inspectDir, "debug").exists(), "pruned empty debug/ dir tree");
            check(new File(inspectDir, "system/custom/tbls/list_android.tbl").isFile(), "retained remaining system tbl");
        }

        // Fourth run: remove remaining loose files -> prune removes .documents & empty game-inspect/<id> -> gameArg == null
        saf.removeChild("root", "system.ini");
        saf.removeChild("system/custom/tbls", "list_android.tbl");
        saf.removeChild("system/a/b/c/d/e", "boot.lua");
        try (GameDocuments mount = GameDocuments.forInspect(saf.context(), tree, () -> false)) {
            check(!mount.hasLooseFiles(), "after removing all loose files, hasLooseFiles == false");
            check(SelenisPlayerActivity.inspectGameArgument(mount) == null, "after pruning all loose files, gameArg == null");
            check(!new File(inspectDir, "system").exists(), "pruned empty system/ dir tree");
            check(!new File(inspectDir, ".documents").exists(), "cleaned up .documents when pack-only");
            check(!inspectDir.exists(), "cleaned up empty game-inspect/<id> dir when pack-only");
        }

        // Verify sibling game-mounts/<id> sentinel was NEVER touched
        check(launchSentinel.isFile(), "game-mounts/<id> sentinel still exists");
        check(Arrays.equals(Files.readAllBytes(launchSentinel.toPath()), sentinelBody),
              "game-mounts/<id> sentinel bytes 100% untouched");
    }

    private static void testForInspectFileDirTypeSwapSelfHealing(File dir) throws Exception {
        dir.mkdirs();
        File noBackup = new File(dir, "nobackup");
        noBackup.mkdirs();
        Uri tree = Uri.parse("content://fake/swap/tree/root");

        // Run 1: image/fg/morph.psb is a DIRECTORY containing child.psb; system/morph.lua is a FILE
        FakeSaf saf1 = new FakeSaf(noBackup);
        saf1.dir("root", "image");
        saf1.dir("image", "fg");
        saf1.dir("image/fg", "morph.psb");
        saf1.file("image/fg/morph.psb", "child.psb", null, 10_000_000L, 1000L);
        saf1.dir("root", "system");
        byte[] oldLua = "return 1".getBytes(StandardCharsets.UTF_8);
        saf1.file("system", "morph.lua", oldLua, (long) oldLua.length, 1000L);
        File inspectDir;
        try (GameDocuments m1 = GameDocuments.forInspect(saf1.context(), tree, () -> false)) {
            inspectDir = m1.directory;
            check(new File(inspectDir, "image/fg/morph.psb/child.psb").isFile(), "run1 nested psb dir");
            check(new File(inspectDir, "system/morph.lua").isFile(), "run1 system/morph.lua file");
        }

        // Run 2: swap BOTH types! image/fg/morph.psb becomes a FILE; system/morph.lua becomes a DIRECTORY
        FakeSaf saf2 = new FakeSaf(noBackup);
        saf2.dir("root", "image");
        saf2.dir("image", "fg");
        saf2.file("image/fg", "morph.psb", null, 20_000_000L, 2000L);
        saf2.dir("root", "system");
        saf2.dir("system", "morph.lua");
        byte[] nestedLua = "return 2".getBytes(StandardCharsets.UTF_8);
        saf2.file("system/morph.lua", "inner.lua", nestedLua, (long) nestedLua.length, 2000L);
        try (GameDocuments m2 = GameDocuments.forInspect(saf2.context(), tree, () -> false)) {
            check(m2.hasLooseFiles(), "run2 after type swap succeeds");
            File psbFile = new File(inspectDir, "image/fg/morph.psb");
            check(psbFile.isFile() && psbFile.length() == 0L, "dir replaced cleanly by 0-byte psb placeholder");
            File inner = new File(inspectDir, "system/morph.lua/inner.lua");
            eq(new String(Files.readAllBytes(inner.toPath()), StandardCharsets.UTF_8), "return 2",
               "file replaced cleanly by directory containing inner.lua");
        }

        // Run 3: swap back (system/morph.lua directory -> regular file)
        FakeSaf saf3 = new FakeSaf(noBackup);
        saf3.dir("root", "system");
        byte[] backLua = "return 3".getBytes(StandardCharsets.UTF_8);
        saf3.file("system", "morph.lua", backLua, (long) backLua.length, 3000L);
        try (GameDocuments m3 = GameDocuments.forInspect(saf3.context(), tree, () -> false)) {
            check(m3.hasLooseFiles(), "run3 swap-back succeeds");
            File restored = new File(inspectDir, "system/morph.lua");
            check(restored.isFile(), "directory replaced cleanly by regular file");
            eq(new String(Files.readAllBytes(restored.toPath()), StandardCharsets.UTF_8), "return 3", "restored file content");
            check(!new File(inspectDir, "image").exists(), "old image dir pruned");
        }

        // Null/empty SAF child document ID is rejected cleanly as IOException
        FakeSaf safNullId = new FakeSaf(noBackup);
        safNullId.byId.get("root").children.add(new Node(null, "system.ini", false, 1L, 1000L, new byte[]{'x'}, null));
        boolean threwNullId = false;
        try (GameDocuments mBad = GameDocuments.forInspect(safNullId.context(), Uri.parse("content://fake/nullid/tree/root"), () -> false)) {
            check(false, "expected IOException on null child id, got loose=" + mBad.hasLooseFiles());
        } catch (IOException expected) {
            threwNullId = true;
        }
        check(threwNullId, "null SAF child doc id throws IOException");
    }

    private static void testLaunchMountDebugParityAndIsolation(File dir) throws Exception {
        dir.mkdirs();
        File noBackup = new File(dir, "nobackup");
        noBackup.mkdirs();
        Uri tree = Uri.parse("content://fake/launch-parity/tree/root");
        String treeId = GameDocuments.id(tree.toString());

        // Pre-create inspect sentinel to prove launch mount never touches game-inspect/<id>
        File inspectDir = new File(new File(noBackup, "game-inspect"), treeId);
        File inspectSentinel = new File(inspectDir, "image/fg/hero.psb");
        inspectSentinel.getParentFile().mkdirs();
        Files.write(inspectSentinel.toPath(), new byte[0]);

        FakeSaf saf = new FakeSaf(noBackup);
        saf.dir("root", "debug");
        saf.dir("debug", "lua");
        byte[] dbg = "-- launch debug override\n".getBytes(StandardCharsets.UTF_8);
        saf.file("debug/lua", "index.lua", dbg, (long) dbg.length, 4000L);
        saf.file("debug/lua", "other.lua", null, 100L, 4000L);

        try (GameDocuments launch = new GameDocuments(saf.context(), tree, () -> false)) {
            eq(launch.directory.getParentFile().getName(), "game-mounts", "launch uses game-mounts bucket");
            File mirrored = new File(launch.directory, "debug/lua/index.lua");
            check(mirrored.isFile(), "launch mirrors debug/lua/index.lua");
            eq(new String(Files.readAllBytes(mirrored.toPath()), StandardCharsets.UTF_8),
               "-- launch debug override\n", "launch debug/lua/index.lua bytes match");
            check(!new File(launch.directory, "debug/lua/other.lua").exists(), "launch skips debug/lua/other.lua");
        }
        check(inspectSentinel.isFile() && inspectSentinel.length() == 0L, "launch never touched game-inspect/<id>");
    }

    private static void testForInspectOnlyPsbPlaceholderHasLooseFiles(File dir) throws Exception {
        dir.mkdirs();
        File noBackup = new File(dir, "nobackup");
        noBackup.mkdirs();
        File pack0 = new File(dir, "root.pfs");
        Files.write(pack0.toPath(), "pf8rootvolume12345".getBytes(StandardCharsets.UTF_8));
        FakeSaf saf = new FakeSaf(noBackup);
        saf.packFile("root.pfs", pack0);
        saf.dir("root", "image");
        saf.dir("image", "fg");
        saf.file("image/fg", "solo.psb", null, 80_000_000L, 4000L);
        Uri tree = Uri.parse("content://fake/tree/root");
        try (GameDocuments mount = GameDocuments.forInspect(saf.context(), tree, () -> false)) {
            check(mount.hasLooseFiles(), "PSB-only loose file sets hasLooseFiles == true");
            byte[] arg = SelenisPlayerActivity.inspectGameArgument(mount);
            check(arg != null && new File(new String(arg, StandardCharsets.UTF_8), "image/fg/solo.psb").length() == 0L,
                  "PSB-only passes game-inspect/<id> containing 0-byte solo.psb");
        }
    }

    private static void testForInspectSizeCapsAndUnseekableAndCancellation(File dir) throws Exception {
        dir.mkdirs();
        File noBackup = new File(dir, "nobackup");
        noBackup.mkdirs();
        File tinyBadPack = new File(dir, "bad.pfs");
        Files.write(tinyBadPack.toPath(), "12345".getBytes(StandardCharsets.UTF_8)); // < 7 bytes -> openPack returns false

        FakeSaf saf = new FakeSaf(noBackup);
        saf.packFile("bad.pfs", tinyBadPack);
        saf.dir("root", "system");
        byte[] exact2MiB = new byte[2 * 1024 * 1024];
        Arrays.fill(exact2MiB, (byte) 'A');
        byte[] over2MiB = new byte[2 * 1024 * 1024 + 1];
        Arrays.fill(over2MiB, (byte) 'B');
        saf.file("system", "reported_big.lua", null, (long) over2MiB.length, 5000L);
        saf.file("system", "stream_big.lua", over2MiB, null, 5001L);
        saf.file("system", "exact.lua", exact2MiB, (long) exact2MiB.length, 5002L);
        saf.dir("root", "debug");
        saf.dir("debug", "lua");
        saf.file("debug/lua", "index.lua", null, (long) over2MiB.length, 5003L);

        Uri tree = Uri.parse("content://fake/tree/root");
        try (GameDocuments mount = GameDocuments.forInspect(saf.context(), tree, () -> false)) {
            eq(mount.packs.size(), 0, "tiny unseekable pack rejected in openPack");
            check(!new File(mount.directory, "bad.pfs").exists(), "unseekable pack never stream-copied in inspectOnly");
            check(mount.hasLooseFiles(), "exact 2 MiB kept");
            check(new File(mount.directory, "system/exact.lua").length() == 2L * 1024L * 1024L, "exact 2 MiB file exists");
            check(!new File(mount.directory, "system/reported_big.lua").exists(), "reported >2MiB skipped");
            check(!new File(mount.directory, "system/stream_big.lua").exists(), "stream >2MiB rejected");
            check(!new File(mount.directory, "debug/lua/index.lua").exists(), "debug/lua/index.lua >2MiB skipped");
            check(!saf.openedStreams.contains("system/reported_big.lua"), "reported >2MiB never opened stream");
        }
        eq(saf.openedPfs.size(), 1, "rejected pack PFD opened once");
        check(saf.openedPfs.get(0).closed, "rejected pack PFD closed cleanly");

        // Mid-scan cancellation closes previously opened pack PFDs
        File goodPack = new File(dir, "good.pfs");
        Files.write(goodPack.toPath(), "pf8validpackcontent".getBytes(StandardCharsets.UTF_8));
        FakeSaf safCancel = new FakeSaf(noBackup);
        safCancel.packFile("good.pfs", goodPack);
        safCancel.file("root", "system.ini", "x".getBytes(StandardCharsets.UTF_8), 1L, 1000L);
        AtomicInteger checks = new AtomicInteger(0);
        boolean threw = false;
        try (GameDocuments m = GameDocuments.forInspect(safCancel.context(), tree, () -> checks.incrementAndGet() >= 3)) {
            check(false, "expected mid-scan InterruptedIOException, got loose=" + m.hasLooseFiles());
        } catch (InterruptedIOException expected) {
            threw = true;
        }
        check(threw, "mid-scan cancellation throws InterruptedIOException");
        for (ParcelFileDescriptor pfd : safCancel.openedPfs) {
            check(pfd.closed, "mid-scan cancellation closed opened PFD");
        }

        // Pre-cancelled throws immediately
        AtomicBoolean cancel = new AtomicBoolean(true);
        boolean threwPre = false;
        try (GameDocuments m = GameDocuments.forInspect(saf.context(), tree, cancel::get)) {
            check(false, "expected pre-cancel exception, got loose=" + m.hasLooseFiles());
        } catch (InterruptedIOException expected) {
            threwPre = true;
        }
        check(threwPre, "pre-cancelled forInspect throws InterruptedIOException");
    }

    private static void testOpenPackDirectFdNoProcReopen(File dir) throws Exception {
        dir.mkdirs();
        File noBackup = new File(dir, "nobackup");
        noBackup.mkdirs();
        File pack = new File(dir, "root.pfs");
        Files.write(pack.toPath(), "pf8_direct_fd_seekable_archive_body".getBytes(StandardCharsets.UTF_8));
        Uri tree = Uri.parse("content://fake/direct-fd/tree/root");

        // 1. Normal regular seekable fd + EINTR retry on pread: succeeds without moving file offset
        android.system.Os.resetTestHooks();
        android.system.Os.injectEintrCount = 2;
        try {
            FakeSaf saf = new FakeSaf(noBackup);
            saf.packFile("root.pfs", pack);
            try (GameDocuments mount = GameDocuments.forInspect(saf.context(), tree, () -> false)) {
                eq(mount.packs.size(), 1, "direct fd openPack accepted after EINTR retries");
                check(android.system.Os.fstatCalls == 1, "Os.fstat called once");
                check(android.system.Os.preadCalls == 3, "Os.pread retried twice on EINTR then succeeded");
                eq(mount.packs.get(0).getFilePointerForTest(), 0L, "positional pread preserved fd offset == 0");
            }
            check(saf.openedPfs.get(0).closed, "accepted PFD closed on mount.close()");

            // 2. Non-regular fd (S_IFIFO): rejected cleanly and closed
            android.system.Os.resetTestHooks();
            android.system.Os.forceModeOverride = android.system.OsConstants.S_IFIFO | 0600;
            FakeSaf safFifo = new FakeSaf(noBackup);
            safFifo.packFile("root.pfs", pack);
            try (GameDocuments mount = GameDocuments.forInspect(safFifo.context(), tree, () -> false)) {
                eq(mount.packs.size(), 0, "non-regular S_IFIFO pack rejected");
            }
            check(safFifo.openedPfs.get(0).closed, "non-regular rejected PFD closed");

            // 3. Unseekable fd (ESPIPE from pread): rejected cleanly and closed
            android.system.Os.resetTestHooks();
            android.system.Os.forcePreadErrno = android.system.OsConstants.ESPIPE;
            FakeSaf safPipe = new FakeSaf(noBackup);
            safPipe.packFile("root.pfs", pack);
            try (GameDocuments mount = GameDocuments.forInspect(safPipe.context(), tree, () -> false)) {
                eq(mount.packs.size(), 0, "unseekable ESPIPE pack rejected");
            }
            check(safPipe.openedPfs.get(0).closed, "unseekable rejected PFD closed");
        } finally {
            android.system.Os.resetTestHooks();
        }
    }

    private static void testInspectDocumentTreeHostGuards(File dir) {
        dir.mkdirs();
        FakeSaf saf = new FakeSaf(dir);
        Uri tree = Uri.parse("content://fake/tree/root");
        GameInspection rNull = SelenisPlayerActivity.inspectDocumentTree(null, tree, null);
        eq(rNull.transportState, GameInspection.TransportState.HOST_IO_ERROR, "null context -> HOST_IO_ERROR");
        check(!rNull.canLaunch, "null context blocks launch");

        GameInspection rCancel = SelenisPlayerActivity.inspectDocumentTree(saf.context(), tree, () -> true);
        eq(rCancel.transportState, GameInspection.TransportState.HOST_IO_ERROR, "cancelled -> HOST_IO_ERROR");
        check(!rCancel.canLaunch, "cancelled blocks launch");

        GameInspection rPerm = SelenisPlayerActivity.inspectDocumentTree(saf.context(), tree, () -> false);
        eq(rPerm.transportState, GameInspection.TransportState.PERMISSION_LOST, "missing persisted perm -> PERMISSION_LOST");
        check(!rPerm.canLaunch, "missing perm blocks launch");
    }

    private static GameInspection parse(String json) {
        return GameInspection.parseKernelJson(json.getBytes(StandardCharsets.UTF_8));
    }

    private static void testGameInspectionParsingMatrix() {
        // 1. All three: missing + missing_required + missing_languages (SAMPLE)
        GameInspection sample = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"framework\":\"imel_table\",\"script_os_mode\":\"dynamic\",\"entry\":\"system/first.iet\","
            + "\"pack_count\":9,\"has_emote\":false,\"languages\":[\"cn\",\"en\",\"ja\",\"tw\"],"
            + "\"tables\":{\"windows\":[\"list_windows.tbl\",\"list_windows_cn.tbl\"],\"android\":[],"
            + "\"other_platforms\":[],"
            + "\"missing\":[\"system/table/list_android.tbl\",\"system/table/list_android_cn.tbl\",\"system/table/list_android_en.tbl\",\"system/table/list_android_ja.tbl\",\"system/table/list_android_tw.tbl\"],"
            + "\"missing_required\":[\"system/table/list_android.tbl\"],"
            + "\"missing_languages\":[\"system/table/list_android_cn.tbl\",\"system/table/list_android_en.tbl\",\"system/table/list_android_ja.tbl\",\"system/table/list_android_tw.tbl\"]},"
            + "\"reason_code\":\"MISSING_ANDROID_TABLES\",\"detail\":\"missing android tables\"}");
        check(sample.isKernelVerified(), "sample verified");
        check(!sample.canLaunch, "sample blocked");
        eq(sample.missingTables.size(), 5, "sample missing 5");
        eq(sample.missingRequiredTables, Collections.singletonList("system/table/list_android.tbl"), "sample missing_required");
        eq(sample.missingLanguageTables.size(), 4, "sample missing_languages 4");
        check(sample.hasStructuredMissingTables(), "sample structured");
        check(sample.hasAnyMissingTables(), "sample hasAnyMissing");
        eq(sample.allMissingTables().size(), 5, "sample allMissingTables deduplicated == 5");

        // Immutability check on new lists
        boolean immutableReq = false;
        try { sample.missingRequiredTables.add("x"); } catch (UnsupportedOperationException e) { immutableReq = true; }
        check(immutableReq, "missingRequiredTables unmodifiable");
        boolean immutableLang = false;
        try { sample.missingLanguageTables.add("x"); } catch (UnsupportedOperationException e) { immutableLang = true; }
        check(immutableLang, "missingLanguageTables unmodifiable");

        // 2. Only missing_required + missing_languages (no missing key)
        GameInspection structOnly = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing_required\":[\"system/table/list_android.tbl\"],"
            + "\"missing_languages\":[\"system/table/list_android_ja.tbl\"]}}");
        check(structOnly.isKernelVerified(), "structOnly verified");
        eq(structOnly.missingRequiredTables, Collections.singletonList("system/table/list_android.tbl"), "structOnly req");
        eq(structOnly.missingLanguageTables, Collections.singletonList("system/table/list_android_ja.tbl"), "structOnly lang");
        eq(structOnly.missingTables, Arrays.asList("system/table/list_android.tbl", "system/table/list_android_ja.tbl"),
           "structOnly synthesizes missingTables union when missing omitted");
        eq(structOnly.allMissingTables().size(), 2, "structOnly allMissing == 2");

        // 3. Only legacy missing (no missing_required / missing_languages)
        GameInspection legacyOnly = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing\":[\"system/table/list_android.tbl\",\"system/table/list_android_ja.tbl\"]}}");
        check(!legacyOnly.hasStructuredMissingTables(), "legacyOnly not structured");
        check(legacyOnly.hasAnyMissingTables(), "legacyOnly hasAnyMissing");
        eq(legacyOnly.missingTables.size(), 2, "legacyOnly missing 2");
        check(legacyOnly.missingRequiredTables.isEmpty(), "legacyOnly req empty");
        check(legacyOnly.missingLanguageTables.isEmpty(), "legacyOnly lang empty");
        eq(legacyOnly.allMissingTables().size(), 2, "legacyOnly allMissing 2");

        // 4. Non-blocking optional language variant missing (can_launch=true, missing=[], missing_languages=[...])
        GameInspection partialReady = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_android_tables\","
            + "\"framework\":\"imel_table\",\"script_os_mode\":\"dynamic\",\"pack_count\":2,"
            + "\"tables\":{\"android\":[\"list_android.tbl\",\"list_android_ja.tbl\"],\"missing\":[],"
            + "\"missing_required\":[],\"missing_languages\":[\"system/table/list_android_cn.tbl\"]}}");
        check(partialReady.canLaunch, "partialReady canLaunch");
        check(partialReady.missingTables.isEmpty(), "partialReady explicit empty missing preserved");
        check(partialReady.missingRequiredTables.isEmpty(), "partialReady req empty");
        eq(partialReady.missingLanguageTables, Collections.singletonList("system/table/list_android_cn.tbl"), "partialReady lang");
        check(partialReady.hasStructuredMissingTables(), "partialReady structured");
        check(partialReady.hasAnyMissingTables(), "partialReady hasAnyMissing");
        eq(partialReady.allMissingTables(), Collections.singletonList("system/table/list_android_cn.tbl"), "partialReady allMissing");

        // 5. Extra uncategorized item in missing alongside structured fields
        GameInspection extraCase = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_windows_tables\","
            + "\"tables\":{\"missing\":[\"system/table/list_windows.tbl\",\"system/table/list_extra.tbl\"],"
            + "\"missing_required\":[\"system/table/list_windows.tbl\"],"
            + "\"missing_languages\":[\"system/table/list_windows_en.tbl\"]}}");
        eq(extraCase.allMissingTables(),
           Arrays.asList("system/table/list_windows.tbl", "system/table/list_windows_en.tbl", "system/table/list_extra.tbl"),
           "extraCase union preserves order without duplicates");

        // 6. Malformed or blank-only missing gracefully falls back to structured fields; duplicates deduplicated
        GameInspection malformedMissing = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing\":\"not_an_array\",\"missing_required\":[\"system/table/list_android.tbl\",\"system/table/list_android.tbl\"]}}");
        eq(malformedMissing.missingTables, Collections.singletonList("system/table/list_android.tbl"),
           "malformed missing falls back to deduplicated missing_required");
        eq(malformedMissing.missingRequiredTables, Collections.singletonList("system/table/list_android.tbl"),
           "missing_required deduplicated");

        GameInspection blankMissing = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing\":[null,\"  \"],\"missing_required\":[\"system/table/list_android.tbl\"]}}");
        eq(blankMissing.missingTables, Collections.singletonList("system/table/list_android.tbl"),
           "blank-only missing falls back to structured fields");

        GameInspection dupLegacy = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing\":[\"a.tbl\",\"b.tbl\",\"a.tbl\"]}}");
        eq(dupLegacy.missingTables, Arrays.asList("a.tbl", "b.tbl"), "legacy missing deduplicated preserving order");
        eq(dupLegacy.allMissingTables(), Arrays.asList("a.tbl", "b.tbl"), "legacy allMissingTables deduplicated");

        // 7. Protocol error edge cases
        eq(GameInspection.parseKernelJson(null).transportState, GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "null payload");
        eq(GameInspection.parseKernelJson(new byte[0]).transportState, GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "empty payload");
        eq(parse("   ").transportState, GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "whitespace payload");
        eq(parse("{bad").transportState, GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "invalid json");
        eq(parse("{\"schema_version\":2,\"can_launch\":true,\"status\":\"ready_custom_script\"}").transportState,
           GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "unsupported schema 2");
        eq(parse("{\"schema_version\":1.5,\"can_launch\":true,\"status\":\"ready_custom_script\"}").transportState,
           GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "fractional schema");
        eq(parse("{\"schema_version\":\"1\",\"can_launch\":true,\"status\":\"ready_custom_script\"}").transportState,
           GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "string schema");
        eq(parse("{\"schema_version\":1,\"can_launch\":\"true\",\"status\":\"ready_custom_script\"}").transportState,
           GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "string can_launch");
        eq(parse("{\"schema_version\":1,\"can_launch\":true,\"status\":\"\"}").transportState,
           GameInspection.TransportState.KERNEL_PROTOCOL_ERROR, "empty status");

        // 8. Negative pack_count clamped + whitespace trimmed + null array entries filtered
        GameInspection messy = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\" ready_custom_script \","
            + "\"pack_count\":-5,\"languages\":[null,\" ja \",123,\"\"],"
            + "\"tables\":{\"missing_required\":[null,\"  \"],\"missing_languages\":[\" list_android_en.tbl \"]}}");
        eq(messy.status, "ready_custom_script", "trimmed status");
        eq(messy.packCount, 0, "negative pack_count clamped to 0");
        eq(messy.languages, Collections.singletonList("ja"), "filtered/trimmed languages");
        check(messy.missingRequiredTables.isEmpty(), "blank/null entries filtered");
        eq(messy.missingLanguageTables, Collections.singletonList("list_android_en.tbl"), "trimmed missing_languages");

        // 9. Transport factories
        check(GameInspection.unavailable("x").canLaunch, "unavailable fail-open canLaunch");
        check(!GameInspection.permissionLost().canLaunch, "permissionLost blocked");
        check(!GameInspection.hostIoError("e").canLaunch, "hostIoError blocked");
        check(!GameInspection.protocolError("p", "{}").canLaunch, "protocolError blocked");
    }
}
"""

TEST_UI_JAVA = r"""
package org.selenis.player;

import com.tyranor.runtime.selenis.GameInspection;
import com.tyranor.runtime.selenis.HostRound2Tests;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Objects;
import java.util.Set;

public final class UiRound2Tests {
    static void check(boolean cond, String msg) {
        HostRound2Tests.assertions++;
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    static void eq(Object actual, Object expected, String msg) {
        HostRound2Tests.assertions++;
        if (!Objects.equals(actual, expected)) {
            throw new AssertionError("FAIL " + msg + ": expected=<" + expected + "> actual=<" + actual + ">");
        }
    }

    private static GameInspection parse(String json) {
        return GameInspection.parseKernelJson(json.getBytes(StandardCharsets.UTF_8));
    }

    public static void main(String[] args) throws Exception {
        File tmpDir = new File(args[0]);
        HostRound2Tests.runAll(tmpDir);
        testHonestUiLabelsAndMissingBreakdown();
        testThemesAndEffectModes();
        testLandscapeStageGeometry();
        int warningCount = android.util.Log.warnings;
        for (int i = 0; i < 3; ++i)
            LauncherWarning.ANIMATION_SCALE.report(new IllegalStateException("private path"));
        eq(android.util.Log.warnings, warningCount + 1, "launcher warnings are bounded");
        eq(android.util.Log.last, "ANIMATION_SCALE java.lang.IllegalStateException", "launcher log privacy");
        testSaveManagerMatrix(new File(tmpDir, "save-manager"));
        System.out.println("ALL_ROUND2_JVM_TESTS_PASSED assertions=" + HostRound2Tests.assertions);
    }

    private static void testLandscapeStageGeometry() {
        // 1. 20:9 landscape phone @ 480dpi (2400x1080 = 800x360dp) with punch-hole left cutout + status/gesture bars
        LauncherActivity.LandscapeStageMetrics p20x9 = LauncherActivity.computeLandscapeMetrics(
                2400, 1080, 108, 84, 0, 60, 3.0f);
        check(p20x9.compactHeight, "20:9 phone 360dp height enters compactHeight mode");
        check(!p20x9.compactTopBarPills, "20:9 phone 360dp has wide card -> full TopBar pill labels visible");
        check(p20x9.topBarHeight + p20x9.topBarGap + p20x9.cardH <= p20x9.availH,
              "20:9 phone card + TopBar NEVER overflows availH above gesture bar");
        check(p20x9.cardW <= p20x9.availW && p20x9.cardW >= 1800,
              "20:9 phone card expands wide (>=600dp) so TopBar and dock never crowd: " + p20x9.cardW);
        check(p20x9.cardH >= 660, "20:9 phone card keeps generous vertical stage height (>=220dp): " + p20x9.cardH);

        // 2. Xiaomi 20:9 phone @ 440dpi (2400x1080 = 873x393dp)
        LauncherActivity.LandscapeStageMetrics xiaomi = LauncherActivity.computeLandscapeMetrics(
                2400, 1080, 104, 82, 0, 55, 2.75f);
        check(xiaomi.compactHeight && !xiaomi.compactTopBarPills, "Xiaomi 440dpi 20:9 compact wide mode");
        check(xiaomi.topBarHeight + xiaomi.topBarGap + xiaomi.cardH <= xiaomi.availH,
              "Xiaomi 440dpi zero vertical overflow");
        check(xiaomi.cardW <= xiaomi.availW && xiaomi.cardW >= Math.round(700 * 2.75f),
              "Xiaomi 440dpi cardW >= 700dp: " + xiaomi.cardW);

        // 3. 16:9 small phone @ 480dpi (1920x1080 = 640x360dp)
        LauncherActivity.LandscapeStageMetrics smallPhone = LauncherActivity.computeLandscapeMetrics(
                1920, 1080, 0, 72, 0, 48, 3.0f);
        check(smallPhone.compactHeight && !smallPhone.compactTopBarPills, "16:9 phone 640x360dp fits full TopBar");
        check(smallPhone.topBarHeight + smallPhone.topBarGap + smallPhone.cardH <= smallPhone.availH,
              "16:9 phone zero vertical overflow");
        check(smallPhone.cardW <= smallPhone.availW, "16:9 phone cardW <= availW");

        // 4. Narrow landscape split-screen pane (440x320dp @ 3.0x)
        LauncherActivity.LandscapeStageMetrics split = LauncherActivity.computeLandscapeMetrics(
                1320, 960, 0, 72, 0, 48, 3.0f);
        check(split.compactHeight && split.compactTopBarPills,
              "narrow landscape split-screen collapses TopBar pills to avoid collision");
        check(split.topBarHeight + split.topBarGap + split.cardH <= split.availH,
              "split-screen zero vertical overflow");
        check(split.cardW <= split.availW, "split-screen cardW <= availW");

        // 5. Spacious landscape tablet (2560x1440 @ 360dpi = 1138x640dp) preserves classic 16:9
        LauncherActivity.LandscapeStageMetrics tab = LauncherActivity.computeLandscapeMetrics(
                2560, 1440, 0, 54, 0, 54, 2.25f);
        check(!tab.compactHeight && !tab.compactTopBarPills, "tablet 640dp uses spacious landscape");
        check(tab.topBarHeight + tab.topBarGap + tab.cardH <= tab.availH, "tablet zero vertical overflow");
        double tabRatio = tab.cardW / (double) tab.cardH;
        check(Math.abs(tabRatio - (16.0 / 9.0)) < 0.02, "tablet keeps classic 16:9 ratio: " + tabRatio);

        // 6. Large tablet (2560x1600 @ 320dpi = 1280x800dp) hits 920x518dp 16:9
        LauncherActivity.LandscapeStageMetrics bigTab = LauncherActivity.computeLandscapeMetrics(
                2560, 1600, 0, 48, 0, 48, 2.0f);
        check(!bigTab.compactHeight && !bigTab.compactTopBarPills, "large tablet spacious landscape");
        eq(bigTab.cardW, 1840, "large tablet caps width at 920dp (1840px)");
        eq(bigTab.cardH, 1035, "large tablet keeps 16:9 height (517.5dp -> 1035px)");
    }

    private static void testThemesAndEffectModes() {
        SelenisTheme light = SelenisTheme.resolve(SelenisTheme.TONE_MOON_IVORY, SelenisTheme.EFFECT_FULL);
        check(!light.dark, "TONE_MOON_IVORY is light theme (dark == false)");
        eq(light.tone, SelenisTheme.TONE_MOON_IVORY, "light tone preserved");
        check(light.isFullEffects() && light.allowWindowBlur() && light.allowAmbientCoverBlur() && light.allowMicroAnimations(),
              "full effects enables blur and animations");
        eq(light.particleColors.length, 3, "light theme has 3 particle colors");

        SelenisTheme pineReduced = SelenisTheme.resolve(SelenisTheme.TONE_PINE_NIGHT, SelenisTheme.EFFECT_REDUCED);
        check(pineReduced.dark, "TONE_PINE_NIGHT is dark");
        check(pineReduced.isReducedEffects() && !pineReduced.allowWindowBlur() && !pineReduced.allowAmbientCoverBlur(),
              "reduced effects disables window & cover blur for low-end devices");
        check(pineReduced.allowMicroAnimations(), "reduced effects retains light fade micro-animations");

        SelenisTheme indigoMinimal = SelenisTheme.resolve(SelenisTheme.TONE_INDIGO_MIST, SelenisTheme.EFFECT_MINIMAL);
        check(indigoMinimal.dark, "TONE_INDIGO_MIST is dark");
        check(indigoMinimal.isMinimalEffects() && !indigoMinimal.allowWindowBlur()
              && !indigoMinimal.allowAmbientCoverBlur() && !indigoMinimal.allowMicroAnimations(),
              "minimal effects disables blur, particles, and micro-animations");

        SelenisTheme obsidian = SelenisTheme.resolve(SelenisTheme.TONE_OBSIDIAN, 999);
        check(obsidian.dark && obsidian.isFullEffects(), "invalid effect mode falls back to EFFECT_FULL");

        SelenisTheme fallback = SelenisTheme.resolve(-1, SelenisTheme.EFFECT_FULL);
        eq(fallback.tone, SelenisTheme.TONE_PINE_NIGHT, "invalid tone falls back to TONE_PINE_NIGHT");
    }

    private static byte[] concat(byte[] a, byte[] b) {
        byte[] out = new byte[a.length + b.length];
        System.arraycopy(a, 0, out, 0, a.length);
        System.arraycopy(b, 0, out, a.length, b.length);
        return out;
    }

    static byte[] bow(String magic, int marker) throws IOException {
        java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
        byte[] body = java.nio.ByteBuffer.allocate(28).order(java.nio.ByteOrder.LITTLE_ENDIAN)
                .putInt(marker).putInt(1).putInt(0).putInt(1).putInt(1).putInt(0).putInt(4).array();
        bytes.write(java.nio.ByteBuffer.allocate(12).order(java.nio.ByteOrder.LITTLE_ENDIAN)
                .put(magic.getBytes(StandardCharsets.US_ASCII)).putInt(1003).putInt(body.length).array());
        try (java.util.zip.DeflaterOutputStream zip = new java.util.zip.DeflaterOutputStream(bytes)) {
            zip.write(body);
        }
        return bytes.toByteArray();
    }

    interface Transfer { void run() throws IOException; }
    static void rejected(Transfer transfer, String label) {
        try { transfer.run(); } catch (IOException expected) { check(true, label); return; }
        throw new AssertionError("Unexpected transfer success: " + label);
    }

    private static void testSaveManagerMatrix(File root) throws Exception {
        root.mkdirs();

        // 1. Key admissibility parity with C++ IsolatedFileStore::key()
        check(SaveManager.isValidIsolatedKey("save"), "save valid");
        check(SaveManager.isValidIsolatedKey("save/SampleStory0001.dat"), "slot key valid");
        check(SaveManager.isValidIsolatedKey("save/存档01.dat"), "UTF-8 CJK key valid");
        check(!SaveManager.isValidIsolatedKey(null), "null key rejected");
        check(!SaveManager.isValidIsolatedKey(""), "empty key rejected");
        check(!SaveManager.isValidIsolatedKey("/save/a.dat"), "leading slash rejected");
        check(!SaveManager.isValidIsolatedKey("save/a.dat/"), "trailing slash rejected");
        check(!SaveManager.isValidIsolatedKey("save/../a.dat"), "parent traversal rejected");
        check(!SaveManager.isValidIsolatedKey("save\\a.dat"), "backslash rejected");
        check(!SaveManager.isValidIsolatedKey("C:save.dat"), "colon rejected");
        check(!SaveManager.isValidIsolatedKey("save/.selenis-isolated-owner"), "reserved metadata prefix rejected");
        check(!SaveManager.isValidIsolatedKey("save/.SELENIS-ISOLATED-lock"), "case-insensitive metadata prefix rejected");
        check(!SaveManager.isValidIsolatedKey("save/CON.dat"), "Windows reserved CON rejected");
        check(!SaveManager.isValidIsolatedKey("save/com1.dat"), "Windows reserved COM1 rejected");
        check(!SaveManager.isValidIsolatedKey("save/lpt9.dat"), "Windows reserved LPT9 rejected");
        check(!SaveManager.isValidIsolatedKey("save/bad?.dat"), "wildcard rejected");
        check(!SaveManager.isValidIsolatedKey("save/trailing."), "trailing dot rejected");
        check(!SaveManager.isValidIsolatedKey("save/trailing "), "trailing space rejected");

        // 2. Binary manifest encode/decode exact parity + corruption rejection
        Set<String> dirs = new HashSet<>(Collections.singletonList("save"));
        Set<String> files = new HashSet<>(Arrays.asList("save/system.dat", "save/A0001.dat", "save/saveg.dat"));
        byte[] encoded = SaveManager.encodeIsolatedManifest(dirs, files);
        String header = new String(encoded, 0, SaveManager.OWNER_HEADER.length, StandardCharsets.UTF_8);
        eq(header, "Selenis isolated store\n1\n", "exact C++ owner header");
        SaveManager.IsolatedManifest decoded = SaveManager.parseIsolatedManifestBytes(encoded);
        eq(decoded.directories.size(), 1, "decoded 1 dir");
        eq(decoded.files.size(), 3, "decoded 3 files");
        eq(decoded.files.first(), "save/A0001.dat", "UTF-8 byte order puts uppercase A before lowercase s");
        eq(decoded.files.last(), "save/system.dat", "last file is save/system.dat");

        boolean rejectedShort = false;
        try { SaveManager.parseIsolatedManifestBytes(new byte[]{1, 2, 3}); } catch (IOException e) { rejectedShort = true; }
        check(rejectedShort, "truncated manifest rejected");

        boolean rejectedTrailing = false;
        try { SaveManager.parseIsolatedManifestBytes(concat(encoded, new byte[]{0})); } catch (IOException e) { rejectedTrailing = true; }
        check(rejectedTrailing, "manifest with trailing bytes rejected");

        // 3. Official save detection (BOWS + BOWG + BOWX + Pluto 64/32 + paired PNG/JPG, ignoring unrelated files)
        File officialDir = new File(root, "official-game");
        officialDir.mkdirs();
        byte[] bowsBody = bow("BOWS", 0);
        byte[] bowgBody = bow("BOWG", 0);
        byte[] bowxBody = bow("BOWX", 0);
        byte[] pluto64 = concat(new byte[]{1, 0, 0, 0, 1, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0}, new byte[32]);
        byte[] pluto32 = concat(new byte[]{1, 0, 0, 0, 1, 0, 0, 0, 5, 0, 0, 0}, new byte[28]);
        byte[] pngBody = concat(new byte[]{(byte) 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'}, new byte[64]);
        byte[] jpgBody = concat(new byte[]{(byte) 0xFF, (byte) 0xD8, (byte) 0xFF, (byte) 0xE0}, new byte[40]);

        Files.write(new File(officialDir, "SampleStory0001.dat").toPath(), bowsBody);
        Files.write(new File(officialDir, "SampleStory0001.png").toPath(), pngBody);
        Files.write(new File(officialDir, "SampleStory0001_l.png").toPath(), pngBody);
        Files.write(new File(officialDir, "suspend.dat").toPath(), bowsBody);
        Files.write(new File(officialDir, "suspend.jpg").toPath(), jpgBody);
        Files.write(new File(officialDir, "saveg.dat").toPath(), bowgBody);
        Files.write(new File(officialDir, "system.dat").toPath(), bowxBody);
        Files.write(new File(officialDir, "conf.dat").toPath(), pluto64);
        Files.write(new File(officialDir, "global.dat").toPath(), pluto32);
        // Unrelated files that MUST be ignored:
        Files.write(new File(officialDir, "root.pfs").toPath(), "pf8dummy".getBytes(StandardCharsets.UTF_8));
        Files.write(new File(officialDir, "system.ini").toPath(), "[ANDROID]\n".getBytes(StandardCharsets.UTF_8));
        Files.write(new File(officialDir, "orphan.png").toPath(), pngBody);
        Files.write(new File(officialDir, "random.dat").toPath(), "not_a_save_file_00000000000000000000".getBytes(StandardCharsets.UTF_8));

        SaveManager.SaveSummary scanned = SaveManager.scanLocalFolderForOfficialSaves(officialDir);
        eq(scanned.slotCount, 2, "detected 2 BOWS slots (0001 + suspend)");
        eq(scanned.systemCount, 2, "detected saveg.dat + system.dat");
        eq(scanned.plutoCount, 2, "detected conf.dat + global.dat Pluto tables");
        eq(scanned.thumbnailCount, 3, "detected 3 paired thumbnails (.png, _l.png, .jpg)");
        eq(scanned.totalFiles(), 9, "total 9 official save files (ignored root.pfs, system.ini, orphan.png, random.dat)");

        // 4. Safe import into empty isolated store -> creates lock + manifest + save/ files cleanly
        File storeDir = new File(root, "isolated-store");
        File stageDir = new File(root, "stage-outside-store");
        SaveManager.TransferResult safeRes = SaveManager.importOfficialSavesToIsolatedCore(
                storeDir, stageDir, scanned, Collections.emptySet(), f -> new FileInputStream(f.localFile));
        eq(safeRes.filesCopied, 9, "safe import copied 9 files");
        eq(safeRes.slotCount, 2, "safe import counted 2 slots");
        File lockFile = new File(storeDir, SaveManager.LOCK_FILE);
        File ownerFile = new File(storeDir, SaveManager.OWNER_FILE);
        check(lockFile.isFile() && lockFile.length() == 0L, "0-byte .selenis-isolated-lock created");
        check(ownerFile.isFile(), ".selenis-isolated-owner created");
        SaveManager.IsolatedManifest m1 = SaveManager.readIsolatedManifest(ownerFile);
        eq(m1.directories.size(), 1, "manifest lists 1 directory (save)");
        eq(m1.files.size(), 9, "manifest lists all 9 imported files");
        // Verify ZERO stray files inside storeDir root
        String[] storeRootEntries = storeDir.list();
        eq(storeRootEntries != null ? storeRootEntries.length : 0, 3, "storeDir contains ONLY owner, lock, and save/");

        // 5. Importing again WITHOUT overwrite confirmation MUST be blocked because store now has 2 slots
        boolean blockedWithoutConfirm = false;
        try {
            SaveManager.importOfficialSavesToIsolatedCore(
                    storeDir, stageDir, scanned, Collections.emptySet(), f -> new FileInputStream(f.localFile));
        } catch (IOException expected) {
            blockedWithoutConfirm = true;
        }
        check(blockedWithoutConfirm, "import into non-empty isolated store blocked without overwrite confirmation");

        // 6. Add an existing unrelated file (screenshots/cap.png) to manifest & disk, then test overwrite import preserves it!
        File ssDir = new File(storeDir, "screenshots");
        ssDir.mkdirs();
        Files.write(new File(ssDir, "cap.png").toPath(), pngBody);
        m1.directories.add("screenshots");
        m1.files.add("screenshots/cap.png");
        Files.write(ownerFile.toPath(), SaveManager.encodeIsolatedManifest(m1.directories, m1.files));

        Set<String> approved = scanned.conflictsWith(SaveManager.inspectIsolatedStore(storeDir));
        eq(approved.size(), 9, "all matching save files shown");
        SaveManager.TransferResult overwriteRes = SaveManager.importOfficialSavesToIsolatedCore(
                storeDir, stageDir, scanned, approved, f -> new FileInputStream(f.localFile));
        eq(overwriteRes.filesCopied, 9, "confirmed overwrite import copied 9 files");
        SaveManager.IsolatedManifest m2 = SaveManager.readIsolatedManifest(ownerFile);
        check(m2.files.contains("screenshots/cap.png"), "overwrite import preserved existing screenshots/cap.png in manifest");
        check(new File(ssDir, "cap.png").isFile(), "overwrite import preserved screenshots/cap.png on disk");
        eq(m2.files.size(), 10, "manifest now tracks 9 save files + 1 screenshot");

        // 7. Even with no story slot, a collision needs explicit approval.
        File sysOnlyStore = new File(root, "sys-only-store");
        sysOnlyStore.mkdirs();
        new File(sysOnlyStore, SaveManager.LOCK_FILE).createNewFile();
        File sysSaveDir = new File(sysOnlyStore, "save");
        sysSaveDir.mkdirs();
        Files.write(new File(sysSaveDir, "system.dat").toPath(), bowxBody);
        Files.write(new File(sysOnlyStore, SaveManager.OWNER_FILE).toPath(),
                SaveManager.encodeIsolatedManifest(
                        new HashSet<>(Collections.singletonList("save")),
                        new HashSet<>(Collections.singletonList("save/system.dat"))));
        SaveManager.SaveSummary sysIso = SaveManager.inspectIsolatedStore(sysOnlyStore);
        eq(sysIso.slotCount, 0, "system-only store has 0 slot saves");
        eq(sysIso.systemCount, 1, "system-only store has 1 system file");
        eq(scanned.conflictsWith(sysIso), Collections.singleton("system.dat"), "system-only conflict");
        rejected(() -> SaveManager.importOfficialSavesToIsolatedCore(
                sysOnlyStore, stageDir, scanned, Collections.emptySet(), f -> new FileInputStream(f.localFile)),
                "system-only overwrite without approval");
        SaveManager.TransferResult confirmed = SaveManager.importOfficialSavesToIsolatedCore(
                sysOnlyStore, stageDir, scanned, scanned.conflictsWith(sysIso), f -> new FileInputStream(f.localFile));
        eq(confirmed.filesCopied, 9, "system-only conflict approved");
        rejected(() -> SaveManager.importOfficialSavesToIsolatedCore(
                sysOnlyStore, stageDir, scanned, scanned.conflictsWith(sysIso), f -> new FileInputStream(f.localFile)),
                "stale approval cannot overwrite new conflicts");
        SaveTransferTests.run(root, stageDir, storeDir, scanned);

        // 8. Export isolated saves to a fresh directory (never leaks .selenis-isolated-* metadata!)
        File exportDir = new File(root, "exported-saves");
        SaveManager.TransferResult expRes = SaveManager.exportIsolatedSavesToLocalDir(storeDir, exportDir);
        eq(expRes.filesCopied, 9, "export copied 9 save files");
        eq(expRes.slotCount, 2, "export counted 2 slots");
        check(!new File(exportDir, SaveManager.OWNER_FILE).exists(), "export never leaks .selenis-isolated-owner");
        check(!new File(exportDir, SaveManager.LOCK_FILE).exists(), "export never leaks .selenis-isolated-lock");
        SaveManager.SaveSummary reScanned = SaveManager.scanLocalFolderForOfficialSaves(exportDir);
        eq(reScanned.totalFiles(), 9, "exported folder round-trips cleanly through official save detector");

        // 9. Pending journal guard blocks import safely
        Files.write(new File(storeDir, ".selenis-isolated-slot-journal").toPath(), new byte[]{1});
        boolean blockedByJournal = false;
        try {
            SaveManager.importOfficialSavesToIsolatedCore(
                    storeDir, stageDir, scanned, approved, f -> new FileInputStream(f.localFile));
        } catch (IOException expected) {
            blockedByJournal = true;
        }
        check(blockedByJournal, "pending slot journal blocks import safely");

        // 10. resolveExternalDocumentId canonical, traversal, invalid root key & length checks
        File fakePrimary = new File(root, "fake-storage-0");
        File fakeGame = new File(fakePrimary, "galgame/SampleStory");
        fakeGame.mkdirs();
        File fakeReserved = new File(fakePrimary, "galgame/CON");
        fakeReserved.mkdirs();
        File fakeDot = new File(fakePrimary, "galgame/trailing.");
        fakeDot.mkdirs();
        File fakeMeta = new File(fakePrimary, "galgame/.selenis-isolated-x");
        fakeMeta.mkdirs();
        File resolved = SaveManager.resolveExternalDocumentId("primary:galgame/SampleStory", fakePrimary);
        check(resolved != null && resolved.equals(fakeGame.getCanonicalFile()), "primary:galgame/SampleStory resolves cleanly");
        check(SaveManager.resolveExternalDocumentId("primary:", fakePrimary) == null, "whole volume root rejected");
        check(SaveManager.resolveExternalDocumentId("primary:../escape", fakePrimary) == null, "path traversal rejected");
        check(SaveManager.resolveExternalDocumentId("primary:galgame/CON", fakePrimary) == null, "Windows reserved dir name rejected for C++ key() parity");
        check(SaveManager.resolveExternalDocumentId("primary:galgame/trailing.", fakePrimary) == null, "trailing dot dir name rejected for C++ key() parity");
        check(SaveManager.resolveExternalDocumentId("primary:galgame/.selenis-isolated-x", fakePrimary) == null, "reserved metadata prefix dir rejected");

        // 10b. Transactional rollback on mid-commit failure (fresh store + existing store)
        File rollbackFreshStore = new File(root, "rollback-fresh-store");
        boolean freshFailed = false;
        try {
            SaveManager.importOfficialSavesToIsolatedCore(
                    rollbackFreshStore, stageDir, scanned, Collections.emptySet(), f -> new FileInputStream(f.localFile), 2);
        } catch (IOException expected) {
            freshFailed = true;
        }
        check(freshFailed, "simulated mid-commit failure threw on fresh store");
        check(!rollbackFreshStore.exists(), "fresh store rolled back completely (zero stray dir/lock/files)");

        File rollbackPopStore = new File(root, "rollback-populated-store");
        SaveManager.importOfficialSavesToIsolatedCore(
                rollbackPopStore, stageDir, scanned, Collections.emptySet(), f -> new FileInputStream(f.localFile));
        byte[] origOwnerBytes = Files.readAllBytes(new File(rollbackPopStore, SaveManager.OWNER_FILE).toPath());
        byte[] origSlotBytes = Files.readAllBytes(new File(rollbackPopStore, "save/SampleStory0001.dat").toPath());
        File officialDir2 = new File(root, "official-game-v2");
        officialDir2.mkdirs();
        byte[] mutatedBows = bow("BOWS", 123);
        Files.write(new File(officialDir2, "SampleStory0001.dat").toPath(), mutatedBows);
        Files.write(new File(officialDir2, "SampleStory0099.dat").toPath(), mutatedBows);
        Files.write(new File(officialDir2, "saveg.dat").toPath(), bowgBody);
        SaveManager.SaveSummary scanned2 = SaveManager.scanLocalFolderForOfficialSaves(officialDir2);
        boolean overwriteFailedMid = false;
        try {
            SaveManager.importOfficialSavesToIsolatedCore(
                    rollbackPopStore, stageDir, scanned2, scanned2.conflictsWith(SaveManager.inspectIsolatedStore(rollbackPopStore)),
                    f -> new FileInputStream(f.localFile), 2);
        } catch (IOException expected) {
            overwriteFailedMid = true;
        }
        check(overwriteFailedMid, "simulated mid-commit overwrite failure threw");
        check(Arrays.equals(Files.readAllBytes(new File(rollbackPopStore, SaveManager.OWNER_FILE).toPath()), origOwnerBytes),
              "rollback preserved original .selenis-isolated-owner byte-for-byte");
        check(Arrays.equals(Files.readAllBytes(new File(rollbackPopStore, "save/SampleStory0001.dat").toPath()), origSlotBytes),
              "rollback restored overwritten slot byte-for-byte");
        check(!new File(rollbackPopStore, "save/SampleStory0099.dat").exists(),
              "rollback deleted newly moved untracked slot file");

        // 10c. Truncated <32-byte Pluto candidate rejected even beside valid BOWS
        File shortPlutoDir = new File(root, "short-pluto-dir");
        shortPlutoDir.mkdirs();
        Files.write(new File(shortPlutoDir, "SampleStory0001.dat").toPath(), bowsBody);
        Files.write(new File(shortPlutoDir, "short.dat").toPath(), new byte[]{1, 0, 0, 0, 1, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0});
        SaveManager.SaveSummary shortPlutoScan = SaveManager.scanLocalFolderForOfficialSaves(shortPlutoDir);
        eq(shortPlutoScan.slotCount, 1, "shortPlutoDir found BOWS slot");
        eq(shortPlutoScan.plutoCount, 0, "16-byte short.dat rejected by >=32-byte Pluto check");

        // 11. Optional read-only check against an external official Android save sample via system property
        String sampleProp = System.getProperty("selenis.official.save.sample", "");
        if (!sampleProp.isEmpty()) {
            File realSample = new File(sampleProp);
            if (realSample.isDirectory()) {
                SaveManager.SaveSummary realScan = SaveManager.scanLocalFolderForOfficialSaves(realSample);
                check(realScan.slotCount > 0 && realScan.systemCount > 0, "external official save sample parsed cleanly");
            }
        }
    }

    private static void testHonestUiLabelsAndMissingBreakdown() {
        // 1. ready_android_tables + dynamic (SampleWork 2 / SampleB Kanojo) -> 原生安卓
        GameInspection samplework2 = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_android_tables\","
            + "\"framework\":\"imel_table\",\"script_os_mode\":\"dynamic\",\"entry\":\"system/first.iet\","
            + "\"pack_count\":9,\"has_emote\":false,\"languages\":[\"cn\",\"en\",\"ja\",\"tw\"]}");
        eq(GameInspectionDialog.concisePillLabel(samplework2), "原生安卓 · 9 卷", "samplework2 pill");
        String n2Sub = GameInspectionDialog.conciseStageSubtitle(samplework2, true, false, true);
        check(n2Sub.contains("原生安卓") && n2Sub.contains("CN/EN/JA/TW") && n2Sub.contains("已载入存档封面"),
              "samplework2 subtitle: " + n2Sub);
        String n2Head = GameInspectionDialog.verdictHeadline(samplework2);
        check(n2Head.contains("原生安卓") && !n2Head.contains("锁定包"), "samplework2 headline: " + n2Head);

        // 2. ready_android_tables + forced_android (ATRI) -> 安卓锁定包
        GameInspection atri = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_android_tables\","
            + "\"framework\":\"imel_table\",\"script_os_mode\":\"forced_android\",\"entry\":\"system/first.iet\","
            + "\"pack_count\":1,\"has_emote\":false,\"languages\":[\"cn\",\"en\",\"ja\",\"tw\"]}");
        eq(GameInspectionDialog.concisePillLabel(atri), "安卓锁定包 · 1 卷", "atri pill");
        String atriSub = GameInspectionDialog.conciseStageSubtitle(atri, false, false, false);
        check(atriSub.contains("安卓锁定包") && !atriSub.contains("原生安卓"), "atri subtitle: " + atriSub);
        String atriHead = GameInspectionDialog.verdictHeadline(atri);
        check(atriHead.contains("安卓锁定包") && !atriHead.contains("原生安卓"), "atri headline: " + atriHead);
        eq(GameInspectionDialog.formatOsMode("forced_android"), "脚本锁定 Android (forced_android)", "forced_android os label");

        // 3. ready_android_tables + partial missing_languages -> honest warning, never claims 完整
        GameInspection partialAnd = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_android_tables\","
            + "\"framework\":\"imel_table\",\"script_os_mode\":\"dynamic\",\"pack_count\":2,"
            + "\"tables\":{\"missing\":[],\"missing_required\":[],\"missing_languages\":[\"system/table/list_android_cn.tbl\"]}}");
        String partHead = GameInspectionDialog.verdictHeadline(partialAnd);
        check(partHead.contains("原生安卓") && partHead.contains("部分语言表缺失") && !partHead.contains("完整"),
              "partial headline honest: " + partHead);
        String partSub = GameInspectionDialog.conciseStageSubtitle(partialAnd, false, false, false);
        check(partSub.contains("缺 1 项语言表"), "partial subtitle mentions missing lang: " + partSub);
        eq(GameInspectionDialog.missingSectionTitle(partialAnd), "对应语言表缺失（1）", "partial missing section title");
        check(GameInspectionDialog.missingCardNote(partialAnd) != null && GameInspectionDialog.missingCardNote(partialAnd).contains("必需主表已就绪"),
              "partial missing note");

        // 4. ready_script_windows (SampleNovel 3 / SampleRoute / SampleC no Toki) -> PC 表模式 / 脚本锁定
        GameInspection samplenovel = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_script_windows\","
            + "\"framework\":\"imel_table\",\"script_os_mode\":\"forced_windows\",\"entry\":\"system/first.iet\","
            + "\"pack_count\":5,\"has_emote\":true,\"languages\":[\"cn\",\"ja\"]}");
        eq(GameInspectionDialog.concisePillLabel(samplenovel), "PC 表模式 · 5 卷", "samplenovel pill");
        String a3Sub = GameInspectionDialog.conciseStageSubtitle(samplenovel, false, true, false);
        check(a3Sub.contains("PC 表模式") && a3Sub.contains("脚本锁定") && a3Sub.contains("含 E-mote 演出"),
              "samplenovel subtitle: " + a3Sub);
        String a3Head = GameInspectionDialog.verdictHeadline(samplenovel);
        check(a3Head.contains("PC 表模式") && a3Head.contains("脚本锁定"), "samplenovel headline: " + a3Head);
        eq(GameInspectionDialog.formatOsMode("forced_windows"), "脚本锁定 Windows (forced_windows)", "forced_windows os label");

        // 5. ready_legacy_android (SampleStory)
        GameInspection samplestory = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_legacy_android\","
            + "\"framework\":\"legacy_dual_init\",\"script_os_mode\":\"none\",\"pack_count\":2}");
        eq(GameInspectionDialog.concisePillLabel(samplestory), "经典安卓 · 2 卷", "samplestory pill");
        check(GameInspectionDialog.verdictHeadline(samplestory).contains("经典 Android 双入口"), "samplestory headline");

        // 6. ready_custom_script (SamplePort) -> honestly states 静态体检未发现已知阻碍
        GameInspection sampleport = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_custom_script\","
            + "\"framework\":\"custom\",\"script_os_mode\":\"none\",\"entry\":\"system/first.iet\",\"pack_count\":3}");
        String kikoPill = GameInspectionDialog.concisePillLabel(sampleport);
        eq(kikoPill, "自定义脚本 · 3 卷", "sampleport pill");
        check(!kikoPill.contains("就绪"), "sampleport pill does not overclaim 就绪");
        String kikoSub = GameInspectionDialog.conciseStageSubtitle(sampleport, false, false, false);
        check(kikoSub.contains("静态体检未发现已知阻碍"), "sampleport subtitle honest: " + kikoSub);
        check(!kikoSub.contains("校验通过"), "sampleport subtitle does not overclaim 校验通过");
        String kikoHead = GameInspectionDialog.verdictHeadline(sampleport);
        check(kikoHead.contains("静态体检未发现已知阻碍"), "sampleport headline honest: " + kikoHead);

        // 7. blocked_missing_android_tables with BOTH missing_required + missing_languages (SAMPLE)
        GameInspection sample = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"framework\":\"imel_table\",\"script_os_mode\":\"dynamic\",\"pack_count\":9,"
            + "\"tables\":{\"missing\":[\"system/table/list_android.tbl\",\"system/table/list_android_cn.tbl\",\"system/table/list_android_en.tbl\",\"system/table/list_android_ja.tbl\",\"system/table/list_android_tw.tbl\"],"
            + "\"missing_required\":[\"system/table/list_android.tbl\"],"
            + "\"missing_languages\":[\"system/table/list_android_cn.tbl\",\"system/table/list_android_en.tbl\",\"system/table/list_android_ja.tbl\",\"system/table/list_android_tw.tbl\"]}}");
        eq(GameInspectionDialog.concisePillLabel(sample), "缺少 5 项 Android 列表", "sample pill");
        String hSub = GameInspectionDialog.conciseStageSubtitle(sample, false, false, false);
        check(hSub.contains("必需主表（1）") && hSub.contains("对应语言表（4）"), "sample subtitle distinguishes req vs lang: " + hSub);
        eq(GameInspectionDialog.verdictHeadline(sample), "已拦截 · 缺少 Android 必需主表及对应语言表", "sample headline");
        eq(GameInspectionDialog.missingSectionTitle(sample), "缺失平台列表（必需主表 1 · 语言表 4）", "sample missing section title");
        check(GameInspectionDialog.computeExtraMissing(sample).isEmpty(), "sample zero extra missing");

        // 8. blocked_missing_android_tables with ONLY missing_required
        GameInspection reqOnly = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing_required\":[\"system/table/list_android.tbl\"]}}");
        eq(GameInspectionDialog.concisePillLabel(reqOnly), "缺 Android 必需主表", "reqOnly pill");
        eq(GameInspectionDialog.verdictHeadline(reqOnly), "已拦截 · 缺少 Android 必需主表", "reqOnly headline");
        eq(GameInspectionDialog.missingSectionTitle(reqOnly), "必需主表缺失（1）", "reqOnly section title");
        check(GameInspectionDialog.conciseStageSubtitle(reqOnly, false, false, false).contains("必需主表"), "reqOnly subtitle");

        // 9. blocked_missing_windows_tables with ONLY missing_languages
        GameInspection winLangOnly = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_windows_tables\","
            + "\"tables\":{\"missing_languages\":[\"system/table/list_windows_ja.tbl\",\"system/table/list_windows_cn.tbl\"]}}");
        eq(GameInspectionDialog.concisePillLabel(winLangOnly), "缺 2 项 Windows 语言表", "winLangOnly pill");
        eq(GameInspectionDialog.verdictHeadline(winLangOnly), "已拦截 · 缺少 Windows 对应语言表", "winLangOnly headline");
        eq(GameInspectionDialog.missingSectionTitle(winLangOnly), "对应语言表缺失（2）", "winLangOnly section title");
        check(GameInspectionDialog.missingCardNote(winLangOnly).contains("Windows（PC）"), "winLangOnly note");

        // 10. Legacy missing-only payload (no missing_required / missing_languages)
        GameInspection legacyBlocked = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing\":[\"system/table/list_android.tbl\",\"system/table/list_android_ja.tbl\"]}}");
        eq(GameInspectionDialog.concisePillLabel(legacyBlocked), "缺少 2 项 Android 列表", "legacyBlocked pill");
        eq(GameInspectionDialog.missingSectionTitle(legacyBlocked), "缺失平台列表（2）", "legacyBlocked section title");
        eq(GameInspectionDialog.verdictHeadline(legacyBlocked), "已拦截 · 缺少 Android 平台列表", "legacyBlocked headline");

        // 11. Extra missing item in missing alongside structured (both req+lang+extra and req+extra)
        GameInspection withExtra = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing\":[\"a\",\"b\",\"c\"],\"missing_required\":[\"a\"],\"missing_languages\":[\"b\"]}}");
        eq(GameInspectionDialog.computeExtraMissing(withExtra), Collections.singletonList("c"), "extra missing item preserved");
        eq(GameInspectionDialog.missingSectionTitle(withExtra), "缺失平台列表（必需主表 1 · 语言表 1 · 其他 1）", "extra section title");
        eq(GameInspectionDialog.concisePillLabel(withExtra), "缺少 3 项 Android 列表", "withExtra pill counts all 3");
        check(GameInspectionDialog.conciseStageSubtitle(withExtra, false, false, false).contains("其他列表（1）"), "withExtra subtitle mentions extra");

        GameInspection reqPlusExtra = parse("{"
            + "\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_android_tables\","
            + "\"tables\":{\"missing\":[\"system/table/list_android.tbl\",\"system/table/extra.tbl\"],\"missing_required\":[\"system/table/list_android.tbl\"]}}");
        eq(GameInspectionDialog.concisePillLabel(reqPlusExtra), "缺少 2 项 Android 列表", "reqPlusExtra pill does not hide extra item");
        check(GameInspectionDialog.conciseStageSubtitle(reqPlusExtra, false, false, false).contains("其他列表（1）"),
              "reqPlusExtra subtitle mentions extra item");

        // 11b. ready_android_tables fallback script_os_mode + non-blocking legacy missingTables
        GameInspection fallbackMode = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_android_tables\","
            + "\"script_os_mode\":\"none\",\"languages\":[\"ja\"],\"pack_count\":1}");
        eq(GameInspectionDialog.concisePillLabel(fallbackMode), "安卓表模式 · 1 卷", "fallback mode pill");
        check(GameInspectionDialog.conciseStageSubtitle(fallbackMode, false, false, false).contains("Android 表模式"),
              "fallback mode subtitle includes Android 表模式");

        GameInspection legacyPartial = parse("{"
            + "\"schema_version\":1,\"can_launch\":true,\"status\":\"ready_android_tables\","
            + "\"script_os_mode\":\"dynamic\",\"pack_count\":2,"
            + "\"tables\":{\"missing\":[\"system/table/list_android_cn.tbl\"]}}");
        String lpHead = GameInspectionDialog.verdictHeadline(legacyPartial);
        check(!lpHead.contains("完整") && lpHead.contains("部分可选列表缺失"), "legacyPartial headline honest: " + lpHead);
        check(GameInspectionDialog.conciseStageSubtitle(legacyPartial, false, false, false).contains("缺 1 项可选表"),
              "legacyPartial subtitle mentions missing optional table");
        check(GameInspectionDialog.missingCardNote(legacyPartial) != null
              && GameInspectionDialog.missingCardNote(legacyPartial).contains("可选平台列表"), "legacyPartial note non-null");

        // 12. Transport states, blocked_missing_entry, blocked_invalid_mount, unknown, null
        eq(GameInspectionDialog.concisePillLabel(null), "正在校验…", "null pill");
        eq(GameInspectionDialog.concisePillLabel(GameInspection.unavailable("x")), "待内核校验", "unavailable pill");
        eq(GameInspectionDialog.concisePillLabel(GameInspection.permissionLost()), "授权已失效", "permissionLost pill");
        eq(GameInspectionDialog.concisePillLabel(GameInspection.hostIoError("x")), "目录读取失败", "hostIoError pill");
        eq(GameInspectionDialog.concisePillLabel(GameInspection.protocolError("x", null)), "校验结果异常", "protocolError pill");
        GameInspection missingEntry = parse("{\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_missing_entry\"}");
        eq(GameInspectionDialog.concisePillLabel(missingEntry), "未检出启动入口", "missingEntry pill");
        eq(GameInspectionDialog.verdictHeadline(missingEntry), "已拦截 · 未检出启动入口", "missingEntry headline");
        GameInspection invalidMount = parse("{\"schema_version\":1,\"can_launch\":false,\"status\":\"blocked_invalid_mount\"}");
        eq(GameInspectionDialog.concisePillLabel(invalidMount), "目录挂载无效", "invalidMount pill");
        eq(GameInspectionDialog.verdictHeadline(invalidMount), "已拦截 · 目录挂载无效", "invalidMount headline");
        eq(GameInspectionDialog.formatFramework("imel_table"), "IMEL 列表框架 (imel_table)", "framework imel_table");
        eq(GameInspectionDialog.formatFramework("legacy_dual_init"), "经典双初始化 (legacy_dual_init)", "framework legacy");
        eq(GameInspectionDialog.formatFramework("custom"), "自定义脚本 (custom)", "framework custom");
        eq(GameInspectionDialog.formatOsMode("dynamic"), "动态按系统判断 (dynamic)", "os dynamic");
        eq(GameInspectionDialog.formatOsMode("none"), "无 OS 分支 (none)", "os none");
    }
}
"""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def resolve_locked_native_digests(lock_manifest: Path | None, lock_profile: str,
                                  expected_so: str | None, expected_serica: str | None) -> tuple[str | None, str | None]:
    so_sha = expected_so.lower() if expected_so else None
    serica_sha = expected_serica.lower() if expected_serica else None
    if lock_manifest is not None:
        doc = json.loads(lock_manifest.read_text("utf-8"))
        if lock_profile == "sealed" and "sealed_reference_native" in doc:
            sec = doc["sealed_reference_native"]
            so_sha = so_sha or sec["libselenis_android.so"]["sha256"].lower()
            serica_sha = serica_sha or sec["libserica.so"]["sha256"].lower()
        elif lock_profile == "baseline" and "baseline_reference_native" in doc:
            sec = doc["baseline_reference_native"]
            so_sha = so_sha or sec["libselenis_android.so"]["sha256"].lower()
            serica_sha = serica_sha or sec["libserica.so"]["sha256"].lower()
        elif "libselenis_android.so" in doc and "libserica.so" in doc:
            s1 = doc["libselenis_android.so"]
            s2 = doc["libserica.so"]
            so_sha = so_sha or (s1["sha256"] if isinstance(s1, dict) else s1).lower()
            serica_sha = serica_sha or (s2["sha256"] if isinstance(s2, dict) else s2).lower()
        else:
            raise ValueError(f"Unsupported lock manifest structure for profile={lock_profile}: {lock_manifest}")
    return so_sha, serica_sha


def parse_elf64_aarch64(data: bytes, label: str) -> dict:
    assert len(data) >= 64 and data[:4] == b"\x7fELF", f"{label}: not an ELF binary"
    assert data[4] == 2 and data[5] == 1, f"{label}: expected ELF64 little-endian"
    e_machine = struct.unpack_from("<H", data, 18)[0]
    assert e_machine == 183, f"{label}: expected EM_AARCH64 (183), got {e_machine}"
    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from("<HHHH", data, 54)

    pt_load_aligns = []
    for idx in range(e_phnum):
        off = e_phoff + idx * e_phentsize
        p_type, _p_flags, _p_off, _p_vaddr, _p_paddr, _p_fsz, _p_msz, p_align = struct.unpack_from("<IIQQQQQQ", data, off)
        if p_type == 1:  # PT_LOAD
            pt_load_aligns.append(p_align)
    assert pt_load_aligns, f"{label}: no PT_LOAD segments"
    assert all(a == 0x4000 for a in pt_load_aligns), f"{label}: PT_LOAD p_align not 16 KiB: {[hex(a) for a in pt_load_aligns]}"

    sections = []
    for idx in range(e_shnum):
        off = e_shoff + idx * e_shentsize
        sections.append(struct.unpack_from("<IIQQQQIIQQ", data, off))

    def read_cstr(blob: bytes, offset: int) -> str:
        end = blob.find(b"\x00", offset)
        return blob[offset:end if end >= 0 else len(blob)].decode("utf-8", errors="replace")

    defined_funcs = set()
    runpaths = []
    dt_flags = 0
    for sec in sections:
        _sh_name, sh_type, _sh_flags, _sh_addr, sh_offset, sh_size, sh_link, _sh_info, _sh_align, sh_entsize = sec
        if sh_type == 11 and sh_entsize >= 24:  # SHT_DYNSYM
            str_sec = sections[sh_link]
            dynstr = data[str_sec[4]:str_sec[4] + str_sec[5]]
            for sym_off in range(sh_offset, sh_offset + sh_size, sh_entsize):
                st_name, st_info, st_other, st_shndx, _st_val, _st_sz = struct.unpack_from("<IBBHQQ", data, sym_off)
                bind = st_info >> 4
                stype = st_info & 0xF
                visibility = st_other & 0x3
                # Only count defined GLOBAL/WEAK functions with dynamic visibility STV_DEFAULT(0) or STV_PROTECTED(3).
                if st_shndx != 0 and bind in (1, 2) and stype == 2 and visibility in (0, 3):
                    defined_funcs.add(read_cstr(dynstr, st_name))
        elif sh_type == 6 and sh_entsize >= 16:  # SHT_DYNAMIC
            str_sec = sections[sh_link]
            dynstr = data[str_sec[4]:str_sec[4] + str_sec[5]]
            for dyn_off in range(sh_offset, sh_offset + sh_size, sh_entsize):
                d_tag, d_val = struct.unpack_from("<qQ", data, dyn_off)
                if d_tag == 0:
                    break
                if d_tag == 29:  # DT_RUNPATH
                    runpaths.append(read_cstr(dynstr, d_val))
                elif d_tag == 30:  # DT_FLAGS
                    dt_flags |= d_val
    return {"defined_funcs": defined_funcs, "runpaths": runpaths, "dt_flags": dt_flags}


def verify_elf_hidden_visibility_rejection(so_bytes: bytes, target_symbol: str):
    """Negative self-test: patching a JNI export's st_other to STV_HIDDEN (2) must exclude it."""
    mutated = bytearray(so_bytes)
    _e_phoff, e_shoff = struct.unpack_from("<QQ", mutated, 32)
    _e_phentsize, _e_phnum, e_shentsize, e_shnum = struct.unpack_from("<HHHH", mutated, 54)
    sections = [
        struct.unpack_from("<IIQQQQIIQQ", mutated, e_shoff + idx * e_shentsize)
        for idx in range(e_shnum)
    ]
    patched = False
    for sec in sections:
        _sh_name, sh_type, _sh_flags, _sh_addr, sh_offset, sh_size, sh_link, _sh_info, _sh_align, sh_entsize = sec
        if sh_type == 11 and sh_entsize >= 24:  # SHT_DYNSYM
            str_sec = sections[sh_link]
            dynstr = bytes(mutated[str_sec[4]:str_sec[4] + str_sec[5]])
            for sym_off in range(sh_offset, sh_offset + sh_size, sh_entsize):
                st_name = struct.unpack_from("<I", mutated, sym_off)[0]
                end = dynstr.find(b"\x00", st_name)
                name = dynstr[st_name:end if end >= 0 else len(dynstr)].decode("utf-8", errors="replace")
                if name == target_symbol:
                    mutated[sym_off + 5] = (mutated[sym_off + 5] & ~0x3) | 2  # STV_HIDDEN
                    patched = True
                    break
        if patched:
            break
    assert patched, f"ELF visibility self-test failed to locate {target_symbol} in SHT_DYNSYM"
    parsed = parse_elf64_aarch64(bytes(mutated), "self-test-hidden")
    assert target_symbol not in parsed["defined_funcs"], (
        f"parse_elf64_aarch64 failed to reject STV_HIDDEN symbol {target_symbol}"
    )


def verify_apk_native_elfs(apk_name: str, z: ZipFile, expected_libs: dict[str, str], expected_jni_exports: list[str]):
    for lib_path in sorted(expected_libs.keys()):
        raw_so = z.read(lib_path)
        elf = parse_elf64_aarch64(raw_so, f"{apk_name}:{lib_path}")
        if lib_path == "lib/arm64-v8a/libselenis_android.so":
            java_exports = {name for name in elf["defined_funcs"] if name.startswith("Java_")}
            expected_set = set(expected_jni_exports)
            assert java_exports == expected_set, (
                f"{apk_name}: ELF JNI export drift!\n"
                f"Missing:    {sorted(expected_set - java_exports)}\n"
                f"Unexpected: {sorted(java_exports - expected_set)}"
            )
            has_origin_runpath = any("$ORIGIN" in rp.split(":") for rp in elf["runpaths"])
            assert has_origin_runpath, f"{apk_name}: libselenis_android.so missing $ORIGIN in DT_RUNPATH ({elf['runpaths']})"
            assert (elf["dt_flags"] & 0x1) != 0, f"{apk_name}: libselenis_android.so missing DF_ORIGIN in DT_FLAGS"
            verify_elf_hidden_visibility_rejection(
                raw_so, "Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeSetSericaPath"
            )
        elif lib_path == "lib/arm64-v8a/libserica.so":
            assert "serica_query_runtime_api" in elf["defined_funcs"], (
                f"{apk_name}: libserica.so missing exported serica_query_runtime_api"
            )
    print(f"ELF_BINARY_GATE_PASS {apk_name}: libs={len(expected_libs)} aarch64_16k=OK jni_exports={len(expected_jni_exports)} visibility_check=OK runpath=$ORIGIN")


def verify_apks(
    tools: Path,
    out_dir: Path,
    locked_so_sha: str | None = None,
    locked_serica_sha: str | None = None,
    allow_custom_signer: bool = False,
):
    manifest_doc = json.loads(MANIFEST_PATH.read_text("utf-8"))
    notice_inv = json.loads(NOTICE_INVENTORY.read_text("utf-8"))
    identity_raw = (out_dir / "identity.json").read_text("utf-8")
    identity = json.loads(identity_raw)
    assert "/mnt/" not in identity_raw and "/home/" not in identity_raw, (
        "identity.json must not contain host-local /mnt/ or /home/ build paths"
    )
    for forbidden_key in ("so_path", "serica_path", "companion_lib_dir"):
        assert forbidden_key not in identity, f"identity.json must not embed host path key '{forbidden_key}'"
    assert sha256_file(NOTICE_INVENTORY) == manifest_doc["notice_inventory_sha256"].lower(), "notice-inventory.json digest mismatch"

    rules_path = HERE / "host/android/engine/consumer-rules.pro"
    assert rules_path.is_file(), f"Missing R8 keep rules: {rules_path}"
    rules_text = rules_path.read_text("utf-8")
    for required_rule in (
        "SelenisPlayerActivity",
        "presentDialog",
        "onNativeExitRequested",
        "routeDirectNativeSericaPath",
        "FullscreenMovie",
        "update(",
    ):
        assert required_rule in rules_text, f"consumer-rules.pro missing keep rule for {required_rule}"

    expected_libs = {
        f"lib/arm64-v8a/{name}": meta["sha256"].lower()
        for name, meta in manifest_doc["companion_libraries"].items()
    }
    so_sha = locked_so_sha or identity["so_sha256"].lower()
    serica_sha = locked_serica_sha or identity["serica_sha256"].lower()
    if locked_so_sha:
        assert identity["so_sha256"].lower() == locked_so_sha, (
            f"identity.json so_sha256 ({identity['so_sha256']}) != independent lock ({locked_so_sha})"
        )
    if locked_serica_sha:
        assert identity["serica_sha256"].lower() == locked_serica_sha, (
            f"identity.json serica_sha256 ({identity['serica_sha256']}) != independent lock ({locked_serica_sha})"
        )
    expected_libs["lib/arm64-v8a/libselenis_android.so"] = so_sha
    expected_libs["lib/arm64-v8a/libserica.so"] = serica_sha
    assert len(expected_libs) == 9, f"Expected 9 native libs, got {len(expected_libs)}"

    host_dir = HERE / "host/android/engine/src/main/java/com/tyranor/runtime/selenis"
    act_path = host_dir / "SelenisPlayerActivity.java"
    assert act_path.is_file(), f"Missing {act_path}"
    assert (host_dir / "FullscreenMovie.java").is_file(), f"Missing FullscreenMovie.java in {host_dir}"
    apk_names = [k for k in ("Selenis-player-arm64.apk", "Selenis-uipreview-arm64.apk") if k in identity["packages"]]
    assert "Selenis-player-arm64.apk" in apk_names, "Missing Selenis-player-arm64.apk in identity.json"
    for apk_name in apk_names:
        assert identity["packages"][apk_name]["activity_source_sha256"] == sha256_file(act_path), f"identity activity sha mismatch for {apk_name}"
        assert identity["packages"][apk_name]["jni_descriptors_verified"] == 11, f"expected 11 JNI descriptors verified in {apk_name}"
    docs_path = host_dir / "GameDocuments.java"
    assert "/proc/self/fd" not in docs_path.read_text("utf-8"), "GameDocuments.java must never reopen /proc/self/fd"

    expected_notices = {
        f"assets/notices/{rel}": meta["sha256"].lower()
        for rel, meta in notice_inv["assets"].items()
    }
    assert len(expected_notices) == 38, f"Expected 38 clean notices, got {len(expected_notices)}"
    expected_signer_sha = manifest_doc["signer_sha256"].lower()

    for apk_name in apk_names:
        apk_path = out_dir / apk_name
        assert apk_path.is_file(), f"Missing output APK: {apk_path}"
        rec = identity["packages"][apk_name]
        assert sha256_file(apk_path) == rec["sha256"], f"APK sha256 mismatch vs identity.json for {apk_name}"
        subprocess.run([str(tools / "zipalign"), "-P", "16", "-c", "4", str(apk_path)], check=True)
        vout = subprocess.check_output(
            [str(tools / "apksigner"), "verify", "--verbose", "--print-certs", str(apk_path)],
            text=True,
            stderr=subprocess.STDOUT,
        )
        m = re.search(r"certificate SHA-256 digest:\s*([0-9a-fA-F]+)", vout)
        assert m, f"Missing signer certificate SHA-256 in {apk_name}"
        if allow_custom_signer:
            assert m.group(1).lower() == rec["signer_sha256"].lower(), f"Signer mismatch vs identity.json in {apk_name}"
        else:
            assert m.group(1).lower() == expected_signer_sha, f"Signer mismatch in {apk_name}"
        with ZipFile(apk_path) as z:
            members = {
                info.filename: sha256_bytes(z.read(info))
                for info in z.infolist()
                if not info.is_dir() and not info.filename.startswith("META-INF/")
            }
            verify_apk_native_elfs(apk_name, z, expected_libs, manifest_doc["native_api"]["jni_exports"])
        assert members["classes.dex"] == rec["classes_dex_sha256"], f"DEX digest mismatch for {apk_name}"
        for lib_path, digest in expected_libs.items():
            assert members.get(lib_path) == digest, f"Native lib mismatch in {apk_name}: {lib_path}"
        apk_notice_keys = {k for k in members if k.startswith("assets/notices/")}
        assert apk_notice_keys == set(expected_notices.keys()), f"Notice set mismatch in {apk_name}"
        for notice_path, digest in expected_notices.items():
            assert members.get(notice_path) == digest, f"Notice mismatch in {apk_name}: {notice_path}"
        print(
            f"APK_INTEGRITY_PASS {apk_name}: sha256={rec['sha256']} "
            f"jni={rec['libselenis_android_sha256'][:12]} serica={rec['libserica_sha256'][:12]} "
            f"dex={rec['classes_dex_sha256'][:12]} libs=9 notices=38"
        )


def verify_jni_signatures(prod_cls: Path):
    out = subprocess.check_output(
        [str(JDK / "bin/javap"), "-p", "-s", "-cp", str(prod_cls), "com.tyranor.runtime.selenis.SelenisPlayerActivity"],
        text=True,
    )
    lines = out.splitlines()
    found = {}
    found_present_dialog = False
    found_native_exit = False
    found_route_serica = False
    for i, line in enumerate(lines):
        m = re.search(r"\bnative\b.*\b(native[A-Za-z0-9_]+)\(", line)
        if m and i + 1 < len(lines):
            dm = re.search(r"descriptor:\s*(\S+)", lines[i + 1])
            if dm:
                found[m.group(1)] = dm.group(1)
        if "presentDialog(" in line and i + 1 < len(lines) and "(J[B[BZZI)V" in lines[i + 1]:
            found_present_dialog = True
        if "onNativeExitRequested(" in line and i + 1 < len(lines) and "()V" in lines[i + 1]:
            found_native_exit = True
        if "routeDirectNativeSericaPath(" in line and i + 1 < len(lines) and "([B)I" in lines[i + 1]:
            found_route_serica = True
    assert found == EXPECTED_JNI_SIGNATURES, f"JNI signature drift!\nExpected: {EXPECTED_JNI_SIGNATURES}\nFound:    {found}"
    assert found_present_dialog, "Missing JNI callback presentDialog(J[B[BZZI)V!"
    assert found_native_exit, "Missing JNI callback onNativeExitRequested()V!"
    assert found_route_serica, "Missing JNI callback routeDirectNativeSericaPath([B)I!"
    assert "parseDebugScriptStatus" not in out and "EXIT_STATUS_TERMINAL" not in out, "Unsafe status==15 polling must remain removed!"

    movie_out = subprocess.check_output(
        [str(JDK / "bin/javap"), "-p", "-s", "-cp", str(prod_cls), "com.tyranor.runtime.selenis.FullscreenMovie"],
        text=True,
    )
    movie_lines = movie_out.splitlines()
    found_movie = {}
    for i, line in enumerate(movie_lines):
        m = re.search(r"\bnative\b.*\b([A-Za-z0-9_]+)\(", line)
        if m and i + 1 < len(movie_lines):
            dm = re.search(r"descriptor:\s*(\S+)", movie_lines[i + 1])
            if dm:
                found_movie[m.group(1)] = dm.group(1)
    assert found_movie == EXPECTED_MOVIE_JNI_SIGNATURES, (
        f"FullscreenMovie JNI drift!\nExpected: {EXPECTED_MOVIE_JNI_SIGNATURES}\nFound:    {found_movie}"
    )
    print(
        f"JNI_SIGNATURES_PASS activity={len(found)} movie={len(found_movie)} "
        f"presentDialog=OK onNativeExitRequested=OK routeDirectNativeSericaPath=OK"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out-dir", type=Path, required=True, help="APK output directory to verify")
    parser.add_argument("--lock-manifest", type=Path, default=None, help="Independent manifest locking expected libselenis_android.so and libserica.so SHA-256")
    parser.add_argument("--lock-profile", choices=("baseline", "sealed"), default="baseline", help="Which section to read from --lock-manifest (default: sealed)")
    parser.add_argument("--expected-so-sha256", type=str, default=None, help="Independent expected SHA-256 for libselenis_android.so")
    parser.add_argument("--expected-serica-sha256", type=str, default=None, help="Independent expected SHA-256 for libserica.so")
    parser.add_argument("--allow-custom-signer", action="store_true", help="Accept a custom signing certificate matching identity.json instead of the pinned release signer_sha256")
    args = parser.parse_args()
    out_dir = args.out_dir if args.out_dir.is_absolute() else (Path.cwd() / args.out_dir)
    locked_so, locked_serica = resolve_locked_native_digests(
        args.lock_manifest, args.lock_profile, args.expected_so_sha256, args.expected_serica_sha256
    )

    ajar = SDK / "platforms/android-36/android.jar"
    if not ajar.exists():
        ajar = SDK / "platforms/android-35/android.jar"
    tools = sorted(
        (p for p in (SDK / "build-tools").iterdir() if p.name.replace(".", "").isdigit()),
        key=lambda p: tuple(map(int, p.name.split("."))),
    )[-1]

    verify_apks(
        tools,
        out_dir,
        locked_so_sha=locked_so,
        locked_serica_sha=locked_serica,
        allow_custom_signer=args.allow_custom_signer,
    )
    if locked_so or locked_serica:
        print(f"INDEPENDENT_NATIVE_LOCK_PASS so={(locked_so or '-')[:12]} serica={(locked_serica or '-')[:12]}")

    manifest_doc = json.loads(MANIFEST_PATH.read_text("utf-8"))
    identity = json.loads((out_dir / "identity.json").read_text("utf-8"))
    assert manifest_doc["native_api"]["activity_descriptors"] == EXPECTED_JNI_SIGNATURES, "JNI descriptors drifted vs apk-manifest.json"
    assert manifest_doc["native_api"]["movie_descriptors"] == EXPECTED_MOVIE_JNI_SIGNATURES, "Movie JNI descriptors drifted vs apk-manifest.json"
    assert len(manifest_doc["native_api"]["jni_exports"]) == 14, "Expected 14 JNI exports in apk-manifest.json"
    prod_rec = identity["packages"]["Selenis-player-arm64.apk"]
    print(
        f"APK_MANIFEST_PASS out_jni={prod_rec['libselenis_android_sha256'][:12]} "
        f"serica={prod_rec['libserica_sha256'][:12]} prod_apk={prod_rec['sha256'][:12]}"
    )

    verify_host_contracts(ajar, tools)


def verify_host_contracts(ajar: Path, tools: Path):
    with tempfile.TemporaryDirectory(prefix="selenis-apk-verify-") as td:
        tmp = Path(td)
        gen = tmp / "gen"
        prod_cls = tmp / "prod_cls"
        stub_src = tmp / "stub_src"
        stub_cls = tmp / "stub_cls"
        test_src = tmp / "test_src"
        test_cls = tmp / "test_cls"
        run_tmp = tmp / "run_tmp"
        for d in (gen, prod_cls, stub_src, stub_cls, test_src, test_cls, run_tmp):
            d.mkdir()

        subprocess.run([str(tools / "aapt2"), "compile", "--dir", str(HERE / "standalone/src/main/res"), "-o", str(tmp / "res.zip")], check=True)
        subprocess.run(
            [str(tools / "aapt2"), "link", "-I", str(ajar), "--manifest", str(HERE / "standalone/src/main/AndroidManifest.xml"),
             "--java", str(gen), "-o", str(tmp / "u.apk"), str(tmp / "res.zip")],
            check=True,
        )

        host_java = sorted((HERE / "host/android/engine/src/main/java/com/tyranor/runtime/selenis").glob("*.java"))
        prod_java = (
            sorted((HERE / "standalone/src/main/java").rglob("*.java"))
            + host_java
            + sorted(gen.rglob("*.java"))
        )
        subprocess.run(
            [str(JDK / "bin/javac"), "--release", "8", "-encoding", "UTF-8", "-Xlint:all", "-Werror",
             "-classpath", str(ajar), "-d", str(prod_cls), *[str(p) for p in prod_java]],
            check=True,
        )
        print(f"JAVAC_FULL_XLINT_ALL_WERROR_PASS files={len(prod_java)}")

        verify_jni_signatures(prod_cls)

        stub_files = []
        for rel, code in STUBS.items():
            p = stub_src / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(code, "utf-8")
            stub_files.append(str(p))
        subprocess.run(
            [str(JDK / "bin/javac"), "--release", "8", "-encoding", "UTF-8",
             "-classpath", str(ajar), "-d", str(stub_cls), *stub_files],
            check=True,
        )

        t1 = test_src / "com/tyranor/runtime/selenis/HostRound2Tests.java"
        t1.parent.mkdir(parents=True, exist_ok=True)
        t1.write_text(TEST_HOST_JAVA, "utf-8")
        t2 = test_src / "org/selenis/player/UiRound2Tests.java"
        t2.parent.mkdir(parents=True, exist_ok=True)
        t2.write_text(TEST_UI_JAVA, "utf-8")
        subprocess.run(
            [str(JDK / "bin/javac"), "--release", "8", "-encoding", "UTF-8", "-Xlint:all", "-Werror",
             "-classpath", f"{stub_cls}:{prod_cls}:{JSON_JAR}:{ajar}", "-d", str(test_cls), str(t1), str(t2),
             str(HERE.parent / "tests/android_host_contracts/SaveTransferTests.java"),
             str(HERE.parent / "tests/android_host_contracts/AndroidStabilityTests.java")],
            check=True,
        )

        sample_dir = os.environ.get("SELENIS_OFFICIAL_SAVE_SAMPLE_DIR", "")
        java_cmd = [str(JDK / "bin/java"), "--add-opens", "java.base/java.io=ALL-UNNAMED"]
        if sample_dir:
            java_cmd.append(f"-Dselenis.official.save.sample={sample_dir}")
        java_cmd.extend([
            "-cp", f"{test_cls}:{stub_cls}:{prod_cls}:{JSON_JAR}:{ajar}",
            "org.selenis.player.UiRound2Tests", str(run_tmp),
        ])
        subprocess.run(java_cmd, check=True)


if __name__ == "__main__":
    main()
