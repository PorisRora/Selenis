#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build an upgrade candidate and standalone Android host kit. No install or upload."""
import os
from pathlib import Path
import tempfile
from zipfile import ZipFile, ZIP_STORED

import build_qa_apk as base
from verify_dex import check_bridge

VERSION = base.RELEASE_VERSION
CERT_SHA256 = "9de19a4356f8c9d7526f9c6200883ef851dedfb28d602454fadf4ed9e0f89cef"


def sign(tools, aligned):
    key = Path(os.environ["APK_KEYSTORE"]).expanduser().resolve(strict=True)
    alias = os.environ["APK_KEY_ALIAS"]
    base.require(key.is_file() and not key.is_relative_to(base.ROOT), "Use an external keystore")
    signed = tools.tmp / "Selenis-player-arm64.apk"
    tools.run(tools.tools / "apksigner", "sign", "--ks", key, "--ks-key-alias", alias,
              "--ks-pass", "env:SELENIS_QA_PASS", "--v4-signing-enabled", "false",
              "--out", signed, aligned, secret=os.environ["APK_KEYSTORE_PASSWORD"])
    return signed


def sdk_files(libs, notices):
    root = "java/" + base.JAVA_PACKAGE.replace(".", "/")
    kit = {"jniLibs/" + k[4:]: data for k, data in libs.items()}
    kit.update(notices)
    for name in base.JAVA[base.JAVA_PACKAGE].split():
        rel = root + "/" + name + ".java"
        kit[rel] = (base.MAIN / rel).read_bytes()
    for name in ("consumer-rules.pro", "jni.json", "HOST.md"):
        kit[name] = (base.HERE / name).read_bytes()
    kit["LICENSE"] = (base.ROOT / "LICENSE").read_bytes()
    kit["AndroidManifest.xml"] = (base.HERE / "host-manifest.xml").read_bytes()
    kit["res/drawable/selenis_foreground.xml"] = (base.MAIN / "res/drawable/selenis_foreground.xml").read_bytes()
    kit["SHA256SUMS"] = "".join(f"{base.digest(v)}  {k}\n" for k, v in sorted(kit.items())).encode()
    return kit


def check_r8(tools, kit):
    """Compile a separate caller using only the SDK Java files and the platform."""
    root = tools.tmp / "sdk"
    raw, out = root / "classes", root / "dex"
    for d in (raw, out):
        d.mkdir(parents=True)
    files = []
    for k, v in kit.items():
        if k.endswith(".java"):
            source = root / k
            source.parent.mkdir(parents=True, exist_ok=True)
            source.write_bytes(v)
            files.append(source)
    caller = root / "Reader.java"
    caller.write_text("""package test.reader;
import com.tyranor.runtime.selenis.SelenisHost;
public final class Reader extends android.app.Activity {
    @Override public void onCreate(android.os.Bundle state) {
        super.onCreate(state);
        if (getIntent().getData() != null) {
            startActivity(SelenisHost.launchIntent(this,
                new SelenisHost.LaunchConfig().documentTree(getIntent().getData())));
        }
    }
}
""", encoding="utf8")
    tools.run(tools.java / "javac", "--release", "8", "-classpath", tools.jar,
              "-encoding", "UTF-8", "-d", raw, *files, caller)
    base.verify_java_bridge(tools, raw)
    jar = root / "caller.jar"
    with ZipFile(jar, "w") as z:
        for cls in sorted(raw.rglob("*.class")):
            base.put(z, cls.relative_to(raw).as_posix(), cls.read_bytes(), ZIP_STORED)
    rules = root / "rules.pro"
    rules.write_bytes(kit["consumer-rules.pro"] + b"\n-keep class test.reader.Reader { *; }\n")
    tools.run(tools.java / "java", "-XX:ActiveProcessorCount=2", "-Xmx896m", "-cp",
              tools.tools / "lib/d8.jar", "com.android.tools.r8.R8", "--release", "--min-api", "28",
              "--lib", tools.jar, "--pg-conf", rules, "--output", out, jar)
    base.require(len(list(out.glob("*.dex"))) == 1, "Unexpected R8 output")
    dex = (out / "classes.dex").read_bytes()
    return {"dex_sha256": base.digest(dex),
            **check_bridge(dex, base.JAVA_PACKAGE, base.API)}


def verify_inputs(facts, paths, notices):
    base.require(set(facts) == base.FFMPEG | {base.PLAYER, base.PROVIDER},
                 "Unexpected release dependency set")
    base.require(len(notices) == 74 and "assets/notices/sources.json" in notices
                 and "assets/notices/rust/zlib-rs-0.6.10/NOTICE.txt" in notices,
                 "Release notice inventory needs review")
    for k, content in {**paths, **notices}.items():
        if any(t in content for t in (b"/mnt/d/", b"/mnt/c/", b"/home/", b"C:\\Users\\", b"D:\\Users\\")):
            raise ValueError(f"Local path in {k}")


def main():
    args = base.tool_args(release=True)
    base.require(base.source_manifest() == VERSION + "-rust-qa", "Unexpected QA manifest")
    for project in (base.ROOT, base.ROOT.parent / "Serica-Rust"):
        for f in [project / "Cargo.toml", *project.glob("crates/*/Cargo.toml")]:
            base.require(f'version = "{VERSION}"' in f.read_text("utf8").splitlines(),
                         f"Unexpected package version: {f.name}")
    out = base.BUILD / "release" / VERSION
    base.require(out.resolve() == out and not out.exists(), "Choose a fresh release build")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".candidate-", dir=out.parent) as tmp:
        work = Path(tmp)
        tools = base.Tools(args, work)
        paths, facts = base.libraries(args, tools)
        notices = base.notices(args.notices, facts)
        verify_inputs(facts, paths, notices)
        inputs = {**paths, **notices}
        aligned = base.assemble(tools, inputs, None)
        dex = check_bridge(inputs["classes.dex"], base.JAVA_PACKAGE, base.API)
        kit = sdk_files(paths, notices)
        r8 = check_r8(tools, kit)
        apk = sign(tools, aligned)
        cert, members = base.verify_apk(tools, apk, inputs, None)
        base.require(cert == CERT_SHA256, "APK signer differs from v0.1.3")
        final = work / "output"
        final.mkdir()
        sdk = final / f"selenis-v{VERSION}-android-arm64-jniLibs.zip"
        with ZipFile(sdk, "w") as z:
            for k, v in sorted(kit.items()):
                base.put(z, k, v)
        with ZipFile(sdk) as z:
            base.require(len(z.namelist()) == len(kit) and all(z.read(k) == v for k, v in kit.items()),
                         "Host kit content changed during packaging")
        apk = apk.replace(final / apk.name)
        info = {
            "schema": 1, "purpose": "signed local release candidate", "package": base.LAUNCHER_PACKAGE,
            "version": VERSION, "version_code": base.RELEASE_CODE, "signer_sha256": cert,
            "abi": base.ABI, "serica_entry": "serica_rust_v1", "native_libraries": facts,
            "apk": apk.name, "sha256": base.digest(apk.read_bytes()), "bytes": apk.stat().st_size,
            "host_kit": {"name": sdk.name, "sha256": base.digest(sdk.read_bytes()), "entries": len(kit)},
            "build_tools": tools.tools.name, "android_platform": tools.jar.parent.name,
            "notice_files": len(notices), "apk_dex": dex, "host_r8": r8, "members_sha256": members,
        }
        (final / "identity.json").write_bytes(base.json_bytes(info))
        (final / "SHA256SUMS.txt").write_text("".join(
            f"{base.digest(f.read_bytes())}  {f.name}\n" for f in sorted(final.iterdir())), encoding="utf8")
        final.rename(out)
        print(f"{out / apk.name}  {info['sha256']}")


if __name__ == "__main__":
    main()
