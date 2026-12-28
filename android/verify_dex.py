# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify implemented JNI methods in the final DEX, not string-table mentions."""
from __future__ import annotations

import struct


def check_bridge(data, package, api):
    if data[:4] != b"dex\n" or data[7] or len(data) != struct.unpack_from("<I", data, 32)[0]:
        raise ValueError("Not a standalone DEX")

    def u32(p):
        return struct.unpack_from("<I", data, p)[0]

    def table(p, width):
        count, start = u32(p), u32(p + 4)
        if start + width * count > len(data):
            raise ValueError("Truncated DEX table")
        return range(start, start + width * count, width)

    def leb(p):
        value = 0
        for shift in range(0, 35, 7):
            b = data[p]
            p += 1
            value |= (b & 127) << shift
            if b < 128:
                return value, p
        raise ValueError("Oversize DEX integer")

    def string(off):
        _, start = leb(u32(off))
        # Only ASCII identifiers and descriptors participate in the comparison.
        return data[start:data.index(b"\0", start)].decode("ascii", "replace")

    strings = [string(i) for i in table(56, 4)]
    types = [strings[u32(i)] for i in table(64, 4)]
    protos = []
    for pos in table(72, 12):
        params = u32(pos + 8)
        args = ""
        if params:
            for i in range(u32(params)):
                args += types[struct.unpack_from("<H", data, params + 4 + 2*i)[0]]
        protos.append("(" + args + ")" + types[u32(pos + 4)])
    methods = [struct.unpack_from("<HHI", data, p) for p in table(88, 8)]
    classes = {"L" + package.replace(".", "/") + "/" + c + ";": c for c in api}
    found = {k: {"native": {}, "callbacks": {}} for k in api}
    for pos in table(96, 32):
        owner = u32(pos)
        cls = classes.get(types[owner])
        if not cls:
            continue
        p = u32(pos + 24)
        if not p:
            raise ValueError("No definitions for " + cls)
        static, p = leb(p)
        instance, p = leb(p)
        direct, p = leb(p)
        virtual, p = leb(p)
        for _ in range(static + instance):
            _, p = leb(p)
            _, p = leb(p)
        for count in (direct, virtual):
            idx = 0
            for _ in range(count):
                delta, p = leb(p)
                flags, p = leb(p)
                code, p = leb(p)
                idx += delta
                dest, proto, s = methods[idx]
                name = strings[s]
                native = bool(flags & 0x100)
                if not native and name not in api[cls]["callbacks"]:
                    continue
                group = found[cls]["native" if native else "callbacks"]
                static_method = cls in {"FullscreenMovie", "SaveManager"} or name in {
                    "nativeInspect", "nativeSetSericaPath", "routeDirectNativeSericaPath"
                }
                if (name in group or dest != owner or bool(flags & 8) != static_method
                        or bool(code) == native or (flags & 0x400)):
                    raise ValueError("Invalid JNI method definition: " + cls + "." + name)
                group[name] = protos[proto]
    if found != api:
        raise ValueError(f"Incompatible JNI bridge in final DEX: {found}")
    return {kind: sum(len(v[kind]) for v in found.values()) for kind in ("native", "callbacks")}
