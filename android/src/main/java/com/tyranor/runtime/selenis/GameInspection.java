// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashSet;
import java.util.List;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Immutable host representation of the Selenis C++ kernel's nativeInspect JSON verdict.
 * The APK host performs zero archive/script compatibility parsing; it only deserializes
 * and renders what the kernel reports (plus clean transport-level states such as
 * UnsatisfiedLinkError against pre-inspect .so builds).
 */
public final class GameInspection {
    public static final int SUPPORTED_SCHEMA_VERSION = 1;

    public enum TransportState {
        /** Kernel nativeInspect executed and returned a valid schema_version=1 verdict. */
        KERNEL_VERIFIED,
        /** Current libselenis_android.so does not yet export nativeInspect (pre-drop compatibility). */
        KERNEL_UNAVAILABLE,
        /** SAF read permission for this folder was revoked or expired. */
        PERMISSION_LOST,
        /** Host SAF I/O or native invocation failed before receiving a valid kernel verdict. */
        HOST_IO_ERROR,
        /** Kernel returned empty, malformed, or unsupported-schema JSON. */
        KERNEL_PROTOCOL_ERROR,
        /** A complete inspection needs a user-approved local copy of stream-only volumes. */
        LOCAL_VOLUMES_REQUIRED
    }

    public final TransportState transportState;
    public final int schemaVersion;
    public final boolean canLaunch;
    public final String status;
    public final String framework;
    public final String scriptOsMode;
    public final String entry;
    public final int packCount;
    public final boolean hasEmote;
    public final List<String> languages;
    public final List<String> windowsTables;
    public final List<String> androidTables;
    public final List<String> otherPlatformTables;
    public final List<String> missingTables;
    public final List<String> missingRequiredTables;
    public final List<String> missingLanguageTables;
    public final String reasonCode;
    public final String detail;
    public final String rawJson;
    /** Optional schema-1 advisory. It never overrides canLaunch or the selected platform. */
    public final String missingUiRoot;

    private GameInspection(
            TransportState transportState,
            int schemaVersion,
            boolean canLaunch,
            String status,
            String framework,
            String scriptOsMode,
            String entry,
            int packCount,
            boolean hasEmote,
            List<String> languages,
            List<String> windowsTables,
            List<String> androidTables,
            List<String> otherPlatformTables,
            List<String> missingTables,
            List<String> missingRequiredTables,
            List<String> missingLanguageTables,
            String reasonCode,
            String detail,
            String rawJson,
            String missingUiRoot) {
        this.transportState = transportState;
        this.schemaVersion = schemaVersion;
        this.canLaunch = canLaunch;
        this.status = status;
        this.framework = framework;
        this.scriptOsMode = scriptOsMode;
        this.entry = entry;
        this.packCount = packCount;
        this.hasEmote = hasEmote;
        this.languages = Collections.unmodifiableList(languages);
        this.windowsTables = Collections.unmodifiableList(windowsTables);
        this.androidTables = Collections.unmodifiableList(androidTables);
        this.otherPlatformTables = Collections.unmodifiableList(otherPlatformTables);
        this.missingTables = Collections.unmodifiableList(missingTables);
        this.missingRequiredTables = Collections.unmodifiableList(missingRequiredTables);
        this.missingLanguageTables = Collections.unmodifiableList(missingLanguageTables);
        this.reasonCode = reasonCode;
        this.detail = detail;
        this.rawJson = rawJson;
        this.missingUiRoot = missingUiRoot;
    }

    public boolean hasUiWarning() {
        return isKernelVerified() && canLaunch && missingUiRoot != null;
    }

    public boolean isKernelVerified() {
        return transportState == TransportState.KERNEL_VERIFIED;
    }

    public boolean hasStructuredMissingTables() {
        return !missingRequiredTables.isEmpty() || !missingLanguageTables.isEmpty();
    }

    public boolean hasAnyMissingTables() {
        return !missingTables.isEmpty() || !missingRequiredTables.isEmpty() || !missingLanguageTables.isEmpty();
    }

    public List<String> allMissingTables() {
        if (!hasStructuredMissingTables()) {
            return missingTables;
        }
        LinkedHashSet<String> merged = new LinkedHashSet<>();
        merged.addAll(missingRequiredTables);
        merged.addAll(missingLanguageTables);
        merged.addAll(missingTables);
        return Collections.unmodifiableList(new ArrayList<>(merged));
    }

    public static GameInspection parseKernelJson(byte[] payload) {
        if (payload == null || payload.length == 0) {
            return protocolError("内核 nativeInspect 返回空结果", null);
        }
        String raw = new String(payload, StandardCharsets.UTF_8).trim();
        if (raw.isEmpty()) {
            return protocolError("内核 nativeInspect 返回空白内容", raw);
        }
        try {
            JSONObject obj = new JSONObject(raw);
            Integer schemaObj = strictInteger(obj, "schema_version");
            if (schemaObj == null || schemaObj.intValue() != SUPPORTED_SCHEMA_VERSION) {
                return protocolError("不支持的内核校验协议版本: " + obj.opt("schema_version"), raw);
            }
            int schema = schemaObj.intValue();
            Object canLaunchObj = obj.opt("can_launch");
            if (!(canLaunchObj instanceof Boolean)) {
                return protocolError("内核校验响应缺少布尔字段 can_launch", raw);
            }
            boolean canLaunch = ((Boolean) canLaunchObj).booleanValue();
            String status = nullableString(obj, "status");
            if (status == null || status.isEmpty()) {
                return protocolError("内核校验响应缺少 status 字段", raw);
            }
            String framework = nonEmptyOr(nullableString(obj, "framework"), "unknown");
            String osMode = nonEmptyOr(nullableString(obj, "script_os_mode"), "none");
            String entry = nullableString(obj, "entry");
            Integer packCountObj = strictInteger(obj, "pack_count");
            int packCount = packCountObj != null ? Math.max(0, packCountObj.intValue()) : 0;
            boolean hasEmote = Boolean.TRUE.equals(obj.opt("has_emote"));
            List<String> languages = readStringList(obj.optJSONArray("languages"));

            JSONObject tables = obj.optJSONObject("tables");
            List<String> winTables = tables != null ? readStringList(tables.optJSONArray("windows")) : Collections.emptyList();
            List<String> andTables = tables != null ? readStringList(tables.optJSONArray("android")) : Collections.emptyList();
            List<String> otherTables = tables != null ? readStringList(tables.optJSONArray("other_platforms")) : Collections.emptyList();
            List<String> missingRequiredTables = tables != null
                    ? readStringList(tables.optJSONArray("missing_required")) : Collections.emptyList();
            List<String> missingLanguageTables = tables != null
                    ? readStringList(tables.optJSONArray("missing_languages")) : Collections.emptyList();
            JSONArray missingArr = tables != null ? tables.optJSONArray("missing") : null;
            List<String> parsedMissing = missingArr != null ? readStringList(missingArr) : Collections.emptyList();
            boolean explicitEmptyMissing = missingArr != null && missingArr.length() == 0;
            List<String> missingTables;
            if (!parsedMissing.isEmpty() || explicitEmptyMissing) {
                missingTables = parsedMissing;
            } else if (!missingRequiredTables.isEmpty() || !missingLanguageTables.isEmpty()) {
                LinkedHashSet<String> merged = new LinkedHashSet<>();
                merged.addAll(missingRequiredTables);
                merged.addAll(missingLanguageTables);
                missingTables = new ArrayList<>(merged);
            } else {
                missingTables = Collections.emptyList();
            }

            String reasonCode = nullableString(obj, "reason_code");
            String detail = nullableString(obj, "detail");

            return new GameInspection(
                    TransportState.KERNEL_VERIFIED,
                    schema,
                    canLaunch,
                    status,
                    framework,
                    osMode,
                    entry,
                    packCount,
                    hasEmote,
                    languages,
                    winTables,
                    andTables,
                    otherTables,
                    missingTables,
                    missingRequiredTables,
                    missingLanguageTables,
                    reasonCode,
                    detail,
                    raw,
                    nullableString(obj, "missing_ui_root"));
        } catch (JSONException error) {
            return protocolError("无法解析内核校验 JSON: " + error.getMessage(), raw);
        }
    }

    public static GameInspection unavailable(String detail) {
        return new GameInspection(
                TransportState.KERNEL_UNAVAILABLE,
                0,
                true,
                "kernel_inspect_unavailable",
                "unknown",
                "none",
                null,
                0,
                false,
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                "NATIVE_INSPECT_UNAVAILABLE",
                detail,
                null, null);
    }

    public static GameInspection permissionLost() {
        return new GameInspection(
                TransportState.PERMISSION_LOST,
                0,
                false,
                "host_permission_lost",
                "unknown",
                "none",
                null,
                0,
                false,
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                "SAF_PERMISSION_LOST",
                "系统目录只读权限已过期或被撤销，请重新授权文件夹。",
                null, null);
    }

    static GameInspection needsLocalVolumes(int total, int pending, long bytes, boolean unknownLength) {
        String size = unknownLength ? "部分分卷大小未知" :
                "需要约 " + ((bytes + 1048575L) / 1048576L) + " MiB 本机空间";
        return new GameInspection(TransportState.LOCAL_VOLUMES_REQUIRED, 0, false,
                "pending_local_volumes", "unknown", "none", null, total, false,
                Collections.emptyList(), Collections.emptyList(), Collections.emptyList(),
                Collections.emptyList(), Collections.emptyList(), Collections.emptyList(),
                Collections.emptyList(), "LOCAL_VOLUMES_REQUIRED",
                pending + " 个分卷只能顺序读取，" + size + "。", null, null);
    }

    public static GameInspection hostIoError(String detail) {
        return new GameInspection(
                TransportState.HOST_IO_ERROR,
                0,
                false,
                "blocked_invalid_mount",
                "unknown",
                "none",
                null,
                0,
                false,
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                "HOST_IO_ERROR",
                detail != null && !detail.isEmpty() ? detail : "无法读取所选游戏目录。",
                null, null);
    }

    public static GameInspection protocolError(String detail, String rawJson) {
        return new GameInspection(
                TransportState.KERNEL_PROTOCOL_ERROR,
                0,
                false,
                "blocked_invalid_mount",
                "unknown",
                "none",
                null,
                0,
                false,
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptyList(),
                "KERNEL_PROTOCOL_ERROR",
                detail,
                rawJson, null);
    }

    private static Integer strictInteger(JSONObject obj, String key) {
        if (obj == null || !obj.has(key) || obj.isNull(key)) return null;
        Object raw = obj.opt(key);
        if (!(raw instanceof Number)) return null;
        if (raw instanceof Integer || raw instanceof Long || raw instanceof Short || raw instanceof Byte) {
            long lv = ((Number) raw).longValue();
            if (lv < Integer.MIN_VALUE || lv > Integer.MAX_VALUE) return null;
            return Integer.valueOf((int) lv);
        }
        double dv = ((Number) raw).doubleValue();
        if (!Double.isFinite(dv) || Math.floor(dv) != dv || dv < Integer.MIN_VALUE || dv > Integer.MAX_VALUE) {
            return null;
        }
        return Integer.valueOf((int) dv);
    }

    private static String nullableString(JSONObject obj, String key) {
        if (obj == null || !obj.has(key) || obj.isNull(key)) return null;
        Object raw = obj.opt(key);
        if (!(raw instanceof String)) return null;
        String value = ((String) raw).trim();
        return value.isEmpty() ? null : value;
    }

    private static String nonEmptyOr(String value, String fallback) {
        return (value != null && !value.isEmpty()) ? value : fallback;
    }

    private static List<String> readStringList(JSONArray array) {
        if (array == null || array.length() == 0) return Collections.emptyList();
        LinkedHashSet<String> unique = new LinkedHashSet<>(array.length());
        for (int i = 0; i < array.length(); i++) {
            if (array.isNull(i)) continue;
            Object raw = array.opt(i);
            if (!(raw instanceof String)) continue;
            String item = ((String) raw).trim();
            if (!item.isEmpty()) unique.add(item);
        }
        return unique.isEmpty() ? Collections.emptyList() : new ArrayList<>(unique);
    }
}
