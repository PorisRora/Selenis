// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import static org.selenis.player.SaveManager.*;
import android.content.ContentResolver;
import java.io.*;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.*;

/** Backup index for private script files. Keep official filenames directly readable.
 * Nested files get flat names so SAF never interprets an untrusted path as a document. */
final class SaveBackup {
    static final String INDEX = "Selenis-backup-v1.index";
    private static final byte[] MAGIC = "Selenis backup\n1\n".getBytes(StandardCharsets.US_ASCII);
    private static final String MAPPED = "selenis-member-";
    private static final int LIMIT = MAX_MANIFEST_BYTES + MAX_FILES * 40;
    private SaveBackup() {}

    static String physical(String key, int i) {
        if (key.indexOf('/') >= 0 || key.equalsIgnoreCase(INDEX) || folded(key).startsWith(MAPPED))
            return MAPPED + i + ".bin";
        return key;
    }

    static MessageDigest digest() {
        try { return MessageDigest.getInstance("SHA-256"); }
        catch (NoSuchAlgorithmException err) { throw new AssertionError(err); }
    }

    static byte[] index(SaveSummary source, List<byte[]> hashes) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(b);
        out.write(MAGIC);
        out.writeInt(source.totalFiles());
        for (int i = 0; i < source.totalFiles(); ++i) {
            DetectedFile f = source.files.get(i);
            byte[] name = f.name.getBytes(StandardCharsets.UTF_8);
            out.writeShort(name.length);
            out.write(name);
            out.writeInt((int) f.size);
            out.write(hashes.get(i));
            if (b.size() > LIMIT) throw new IOException("备份索引超出限制");
        }
        out.flush();
        return b.toByteArray();
    }

    private static InputStream open(ContentResolver resolver, CandidateItem file) throws IOException {
        InputStream in = file.localFile != null ? new FileInputStream(file.localFile)
                : resolver.openInputStream(file.safUri);
        if (in == null) throw new IOException("无法读取备份：" + file.name);
        return in;
    }

    static SaveSummary scan(ContentResolver resolver, CandidateItem index, List<CandidateItem> files,
                            String folder) throws IOException {
        if (index.size > LIMIT) throw new IOException("备份索引超出限制");
        Map<String,CandidateItem> physical = new HashMap<>();
        for (CandidateItem member : files) {
            if (physical.put(member.name, member) != null)
                throw new IOException("备份目录中有同名文件：" + member.name);
        }
        List<DetectedFile> members = new ArrayList<>();
        Set<String> seen = new HashSet<>();
        int[] counts = new int[FileKind.values().length];
        long total = 0;
        try (DataInputStream in = new DataInputStream(new BufferedInputStream(open(resolver,index)))) {
            byte[] magic = new byte[MAGIC.length];
            in.readFully(magic);
            int n = in.readInt();
            if (!Arrays.equals(magic, MAGIC) || n < 1 || n > MAX_FILES)
                throw new IOException("不支持此备份索引");
            int budget = LIMIT - MAGIC.length - 4;
            for (int i=0;i<n;i++) {
                int len = in.readUnsignedShort();
                budget -= 38 + len;
                if (len < 1 || len > 1024 || budget < 0) throw new IOException("备份路径长度异常");
                byte[] encoded = new byte[len];
                in.readFully(encoded);
                String name = StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(encoded)).toString();
                if (!isValidIsolatedKey(SAVE_SUBDIR+"/"+name) || !seen.add(folded(name)))
                    throw new IOException("备份路径重复或不可用：" + name);
                int size = in.readInt();
                byte[] hash = new byte[32];
                in.readFully(hash);
                total += size;
                CandidateItem entry = physical.remove(physical(name,i));
                if (entry == null || size < 0 || total > MAX_TOTAL_BYTES || (entry.size >= 0 && entry.size != size))
                    throw new IOException("缺少备份文件或大小有变：" + name);
                byte[] prefix = new byte[Math.min(16, size)];
                try (DataInputStream member = new DataInputStream(open(resolver,entry))) {
                    member.readFully(prefix);
                }
                FileKind kind = classifyIsolatedFile(name, prefix, prefix.length, size);
                counts[kind.ordinal()]++;
                members.add(new DetectedFile(name,kind,size,entry.safUri,entry.localFile,prefix,hash));
            }
            if (in.read() != -1) throw new IOException("备份索引尾部包含额外数据");
        } catch (EOFException e) {
            throw new IOException("备份索引或文件不完整", e);
        }
        return new SaveSummary(counts[0], counts[1]+counts[2], counts[3], counts[4], counts[5],
                total, false, false, folder, members);
    }
}
