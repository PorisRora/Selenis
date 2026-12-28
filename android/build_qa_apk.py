#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Local arm64 QA assembly from built Rust libraries. No install or upload."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import subprocess
import tempfile
from xml.etree import ElementTree
from zipfile import ZIP_DEFLATED, ZIP_STORED, ZipFile, ZipInfo

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
MAIN = HERE / "src/main"
BUILD = ROOT / "build"
OUT = BUILD / "qa/android"
LAUNCHER_PACKAGE = "org.selenis.player"
LOCAL_APPS = {
    "qa": ("org.selenis.rustqa", "Selenis Rust QA"),
    "trial": ("org.selenis.rusttrial", "Selenis Rust Trial"),
    "baseline": ("org.selenis.rustbaseline", "Selenis Rust Baseline"),
    "diagnostic": ("org.selenis.rustdiagnostic", "Selenis Rust Diagnostics"),
}
RELEASE_VERSION = "1.0.0"
RELEASE_CODE = 8
RELEASE_LABEL = "Selenis"
PROVIDER = "libserica.so"
PLAYER = "libselenis_android.so"
ABI = "arm64-v8a"
TARGET = "aarch64-linux-android"
FFMPEG = {"libavformat.so", "libavcodec.so", "libavutil.so", "libswscale.so", "libswresample.so"}
OPTIONAL = {"libiconv.so", "libc++_shared.so"}
SYS = {
    "libc.so", "libm.so", "libdl.so", "liblog.so", "libz.so", "libandroid.so",
    "libGLESv1_CM.so", "libGLESv2.so", "libGLESv3.so", "libEGL.so", "libOpenSLES.so",
    "libaaudio.so", "libmediandk.so", "libjnigraphics.so", "libnativewindow.so", "libvulkan.so",
}
JAVA_PACKAGE = "com.tyranor.runtime.selenis"
ANDROID = "{http://schemas.android.com/apk/res/android}"
API = json.loads((HERE / "jni.json").read_text("utf8"))
LAUNCHER_API = {"SaveManager": {"native": {"nativeCommitImport": "([B[B[B)V"}, "callbacks": {}}}
JAVA = {
    LAUNCHER_PACKAGE: ("CelestialStage GameInspectionDialog HomeCard LauncherActivity LauncherWarning LibraryDialog LibraryNavigation "
              "NoticesDialog PineSwitch SaveBackup SaveManager SaveManagerDialog SelenisTheme SettingsDialog StageBackdrop StageLayout"),
    JAVA_PACKAGE: ("FramePacer FrameStats FullscreenMovie GameDocuments GameInspection HostWarning "
                   "PlayerDiagnostics SelenisHost SelenisPlayerActivity"),
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def json_bytes(data) -> bytes:
    return (json.dumps(data, indent=2, ensure_ascii=False, sort_keys=True) + "\n").encode("utf8")


def java_sources():
    for package, names in JAVA.items():
        folder = MAIN / "java" / package.replace(".", "/")
        for name in names.split():
            path = folder / (name + ".java")
            require(path.is_file() and not path.is_symlink(), f"Missing Java source {path}")
            yield path


def source_manifest():
    manifest = ElementTree.parse(MAIN / "AndroidManifest.xml").getroot()
    require(manifest.get("package") == LOCAL_APPS["qa"][0], "Unexpected application id")
    app = manifest.find("application")
    require(app is not None and app.get(ANDROID + "allowBackup") == "false", "Invalid application declaration")
    require(app.get(ANDROID + "debuggable", "false") == "false", "QA uses a non-debuggable player")
    activities = {a.get(ANDROID + "name"): a.get(ANDROID + "exported") for a in app.findall("activity")}
    require(activities == {LAUNCHER_PACKAGE + ".LauncherActivity": "true", JAVA_PACKAGE + ".SelenisPlayerActivity": "false"},
            "Only LauncherActivity may be exported")
    require(app.get(ANDROID + "icon") == app.get(ANDROID + "roundIcon") == "@mipmap/selenis_launcher",
            "Unexpected application icon")
    return manifest.get(ANDROID + "versionName")


def tool_args(*, release=False):
    android = Path(os.environ.get("SELENIS_TOOLCHAIN", Path.home() / ".local/selenis-toolchain")) / "android"
    sdk = Path(os.environ.get("ANDROID_HOME", os.environ.get("ANDROID_SDK_ROOT", android / "sdk")))
    jdk = Path(os.environ.get("JAVA_HOME", android / "jdk-17"))
    if not (jdk / "bin/javac").is_file() and shutil.which("javac"):
        jdk = Path(shutil.which("javac")).resolve().parent.parent
    target = "build/target/aarch64-linux-android/release"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, default=sdk)
    parser.add_argument("--jdk", type=Path, default=jdk)
    parser.add_argument("--ndk", type=Path, default=os.environ.get("ANDROID_NDK_HOME"))
    parser.add_argument("--player", type=Path, default=ROOT / target / PLAYER)
    parser.add_argument("--serica", type=Path, default=ROOT.parent / "Serica-Rust" / target / PROVIDER)
    parser.add_argument("--companion-lib-dir", type=Path,
                        default=os.environ.get("SELENIS_ANDROID_COMPANION_LIBS", android / "arm64-runtime-libs"))
    parser.add_argument("--notices", type=Path, default=BUILD / "qa/notices")
    if not release:
        parser.add_argument("--variant", choices=tuple(LOCAL_APPS), default="qa")
        parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.ndk is None:
        args.ndk = args.sdk / "ndk/28.0.13004108"
    for k, v in vars(args).items():
        if isinstance(v, Path):
            setattr(args, k, v.resolve())
    return args


class Tools:
    def __init__(self, args, tmp):
        self.tmp = tmp
        self.java = args.jdk / "bin"
        self.elf = args.ndk / "toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
        self.jar = next((args.sdk / f"platforms/android-{v}/android.jar" for v in (36, 35)
                         if (args.sdk / f"platforms/android-{v}/android.jar").is_file()), None)
        candidates = [p for p in (args.sdk / "build-tools").iterdir()
                      if p.is_dir() and re.fullmatch(r"\d+(\.\d+)*", p.name)]
        require(self.jar and candidates and self.elf.is_file(), "Missing API 35/36, Android build-tools or LLVM tools")
        self.tools = max(candidates, key=lambda p: tuple(map(int, p.name.split("."))))
        home = tmp / "home"
        cache = tmp / "cache"
        home.mkdir()
        cache.mkdir()
        # Resolve all inputs above, before redirecting the child tools' homes.
        env = {k: v for k, v in os.environ.items() if not k.startswith(("APK_", "ANDROID_", "JAVA_", "JDK_", "_JAVA"))}
        env.update({
            "ANDROID_HOME": str(args.sdk), "ANDROID_SDK_ROOT": str(args.sdk),
            "ANDROID_USER_HOME": str(home / ".android"), "ANDROID_SDK_HOME": str(home),
            "JAVA_HOME": str(args.jdk), "PATH": str(self.java) + os.pathsep + env["PATH"],
            "HOME": str(home), "TMPDIR": str(tmp), "TMP": str(tmp), "TEMP": str(tmp),
            "XDG_CACHE_HOME": str(cache), "XDG_CONFIG_HOME": str(home / ".config"),
            "JAVA_TOOL_OPTIONS": f'-Djava.io.tmpdir="{tmp}" -Duser.home="{home}" -Dfile.encoding=UTF-8',
            "LC_ALL": "C.UTF-8",
        })
        self.env = env

    def run(self, *cmd, secret=None):
        env = self.env if secret is None else {**self.env, "SELENIS_QA_PASS": secret}
        proc = subprocess.run(list(map(str, cmd)), cwd=self.tmp, env=env, stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf8", errors="replace")
        if proc.returncode:
            raise RuntimeError(f"{Path(cmd[0]).name} failed ({proc.returncode})\n{proc.stdout}\n{proc.stderr}")
        return proc.stdout


def inspect_library(tools, path):
    require(path.is_file(), f"Missing native input {path}")
    payload = path.read_bytes()
    require(payload[:6] == b"\x7fELF\x02\x01" and payload[16:20] == b"\x03\0\xb7\0",
            f"{path.name} must be a little-endian arm64 shared object")
    report = tools.run(tools.elf, "-W", "-l", "-d", "--dyn-syms", path)
    needed = set(re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", report))
    sonames = set(re.findall(r"\(SONAME\).*?\[([^\]]+)\]", report))
    require(not sonames or sonames == {path.name}, f"Unexpected SONAME for {path.name}: {sonames}")
    alignments = [int(line.split()[-1], 0) for line in report.splitlines() if line.lstrip().startswith("LOAD ")]
    require(alignments and min(alignments) >= 16384, f"{path.name} lacks 16 KiB LOAD segment alignment")
    exports = set()
    for line in report.splitlines():
        fields = line.split()
        if len(fields) >= 8 and fields[0].endswith(":") and fields[3] == "FUNC" and fields[6] != "UND":
            if fields[4] in ("GLOBAL", "WEAK") and fields[5] in ("DEFAULT", "PROTECTED"):
                exports.add(fields[7].split("@")[0])
    if path.name == PLAYER:
        expected = {"Java_" + JAVA_PACKAGE.replace(".", "_") + "_" + cls + "_" + name
                    for cls, api in API.items() for name in api["native"]}
        actual = {name for name in exports if name.startswith("Java_")}
        private = {"Java_org_selenis_player_SaveManager_nativeCommitImport"}
        require(len(expected) == 14 and (expected | private) == actual,
                f"JNI exports differ: {sorted((expected | private) ^ actual)}")
    elif path.name == PROVIDER:
        require("serica_rust_v1" in exports, "Serica public Rust v1 entry is missing")
    return payload, {"bytes": len(payload), "sha256": digest(payload), "needed": sorted(needed),
                     "minimum_load_alignment": min(alignments)}


def libraries(args, tools):
    candidates = {PLAYER: args.player, PROVIDER: args.serica}
    pending = [PLAYER, PROVIDER]
    outputs = {}
    facts = {}
    while pending:
        name = pending.pop()
        if name in facts:
            continue
        path = candidates.get(name, args.companion_lib_dir / name)
        require(path.name == name, f"Expected native input named {name}")
        payload, meta = inspect_library(tools, path)
        outputs[f"lib/{ABI}/{name}"] = payload
        facts[name] = meta
        for linked in meta["needed"]:
            if linked in SYS:
                continue
            require(linked in FFMPEG | OPTIONAL | {PLAYER, PROVIDER},
                    f"Unapproved DT_NEEDED dependency {linked} from {name}")
            pending.append(linked)
    require(FFMPEG.issubset(facts), "Build the Android player with SELENIS_FFMPEG_PREFIX (5 FFmpeg DSOs required)")
    require(PROVIDER not in facts[PLAYER]["needed"], "Serica must remain a runtime-loaded provider")
    return outputs, facts


def notices(root, facts):
    inventory = {}
    def add(name, data):
        require(data and b"\x00" not in data and len(data) <= 8 << 20, f"Invalid notice {name}")
        data.decode("utf-8")
        entry = "assets/notices/" + name
        require(entry not in inventory, f"Duplicate notice {entry}")
        inventory[entry] = data

    require(root.is_dir(), f"Missing Rust notice directory {root}")
    generated = root / "sources.json"
    index = json.loads(generated.read_bytes()) if generated.is_file() else {}
    pinned = index.get("file_sha256") if index.get("generator") == "selenis-android-notices/v1" else None
    if pinned is not None:
        require(index.get("target") == TARGET, "Wrong Rust dependency target")
        for package, project in (("selenis", ROOT), ("serica", ROOT.parent / "Serica-Rust")):
            require(index["lock_sha256"][package] == digest((project / "Cargo.lock").read_bytes()),
                    "Cargo.lock changed after collecting notices")
    names = []
    for path in sorted(root.rglob("*")):
        require(not path.is_symlink(), "Linked notice inputs are not allowed")
        if path.is_dir():
            continue
        rel = path.relative_to(root).as_posix()
        require(path.suffix.lower() in (".txt", ".md", ".json") or path.name in ("COPYING", "LICENSE", "NOTICE"),
                f"Unexpected non-notice input {path.name}")
        names.append(rel)
        add(rel, path.read_bytes())
    require(any(name.startswith("rust/") for name in names) and any(not name.startswith("rust/") for name in names),
            "Project and Rust notices are both required")

    if pinned is not None:
        actual = {rel: digest(inventory["assets/notices/" + rel]) for rel in names if rel != "sources.json"}
        require(actual == pinned, "Rust notices changed after collection")
    sources = json.loads((HERE / "native-sources.json").read_text("utf8"))
    if "libiconv.so" not in facts:
        sources.pop("GNU libiconv")
    for spec in sources.values():
        for name in spec["notices"]:
            path = HERE / "notices" / name
            require(path.resolve().is_relative_to((HERE / "notices").resolve()), "Invalid notice path")
            add(name, path.read_bytes())
    for name, info in facts.items():
        if name in FFMPEG | OPTIONAL:
            sources.setdefault("packaged_shared_libraries", {})[name] = info["sha256"]
    add("native-sources.json", json_bytes(sources))
    summary = [
        "Selenis Rust for Android",
        "FFmpeg 6.1.1 shared libraries, LGPL-2.1-or-later.",
        "This software is based in part on the work of the Independent JPEG Group.",
        "FFmpeg notices and source references are in ffmpeg/ and native-sources.json.",
        "Android NDK r28 compiler and runtime notices are in android/.",
    ]
    if "libiconv.so" in facts:
        summary.append("GNU libiconv 1.17 shared library, LGPL-2.1-or-later. See libiconv/.")
    if "libc++_shared.so" in facts:
        summary.append("Android NDK r28 libc++ shared runtime. See android/.")
    add("native-components.txt", ("\n".join(summary) + "\n").encode())
    return inventory


def verify_java_bridge(tools, classes):
    native_count = callback_count = 0
    for cls, methods in API.items():
        lines = tools.run(tools.java / "javap", "-p", "-s", "-cp", classes, JAVA_PACKAGE + "." + cls).splitlines()
        native, callbacks = {}, {}
        for decl, sig in zip(lines, lines[1:]):
            name = re.search(r"\b([A-Za-z0-9_]+)\(", decl)
            desc = re.search(r"descriptor:\s*(\S+)", sig)
            if not name or not desc:
                continue
            name, desc = name.group(1), desc.group(1)
            if re.search(r"\bnative\b", decl):
                require(name not in native, f"Duplicate JNI method {name}")
                native[name] = desc
            elif name in methods["callbacks"]:
                callbacks[name] = desc
            else:
                continue
            static = cls == "FullscreenMovie" or name in {"nativeInspect", "nativeSetSericaPath", "routeDirectNativeSericaPath"}
            require(static == ("static" in decl.split()), f"JNI receiver kind changed for {name}")
        require(native == methods["native"], f"Invalid native descriptors in {cls}: {native}")
        require(callbacks == methods["callbacks"], f"Invalid Java callback descriptors in {cls}: {callbacks}")
        native_count += len(native)
        callback_count += len(callbacks)
    require((native_count, callback_count) == (14, 5), "Unexpected JNI API inventory")


def put(z, name, payload, method=ZIP_DEFLATED):
    member = ZipInfo(name, (2000, 1, 1, 0, 0, 0))
    member.compress_type = method
    member.external_attr = 0o100644 << 16
    z.writestr(member, payload)


def assemble(tools, inputs, variant):
    tmp = tools.tmp
    generated, classes, dex = tmp / "generated", tmp / "classes", tmp / "dex"
    for d in (generated, classes, dex):
        d.mkdir()
    for path in (MAIN / "res").rglob("*"):
        require(not path.is_symlink() and (path.is_dir() or path.suffix in {".png", ".webp", ".xml"}),
                f"Unexpected Android resource {path.name}")
    zipped, unsigned = tmp / "resources.zip", tmp / "unsigned.apk"
    tools.run(tools.tools / "aapt2", "compile", "--dir", MAIN / "res", "-o", zipped)
    # Keep launcher/JNI names stable while isolating Android data and grants.
    package, label = (LAUNCHER_PACKAGE, RELEASE_LABEL) if variant is None else LOCAL_APPS[variant]
    require((package == LAUNCHER_PACKAGE) == (variant is None), "Unexpected application id")
    manifest = ElementTree.parse(MAIN / "AndroidManifest.xml")
    manifest.getroot().set("package", package)
    if variant is None:
        manifest.getroot().set(ANDROID + "versionCode", str(RELEASE_CODE))
        manifest.getroot().set(ANDROID + "versionName", RELEASE_VERSION)
    manifest.find("application").set(ANDROID + "label", label)
    ElementTree.register_namespace("android", ANDROID[1:-1])
    local = tmp / "AndroidManifest.xml"
    manifest.write(local, encoding="utf-8", xml_declaration=True)
    tools.run(tools.tools / "aapt2", "link", "-I", tools.jar, "--manifest", local,
              "--custom-package", LAUNCHER_PACKAGE, "--java", generated, "-o", unsigned, zipped)
    tools.run(tools.java / "javac", "--release", "8", "-encoding", "UTF-8", "-classpath", tools.jar,
              "-d", classes, *java_sources(), *sorted(generated.rglob("*.java")))
    verify_java_bridge(tools, classes)
    launcher = tools.run(tools.java / "javap", "-p", "-s", "-cp", classes, LAUNCHER_PACKAGE + ".SaveManager")
    require(re.search(r"private static native void nativeCommitImport\(.*?\).*?;\s+descriptor: \(\[B\[B\[B\)V", launcher),
            "Missing launcher save bridge")
    jar = tmp / "classes.jar"
    with ZipFile(jar, "w") as out:
        for cls in sorted(classes.rglob("*.class")):
            put(out, cls.relative_to(classes).as_posix(), cls.read_bytes(), ZIP_STORED)
    tools.run(tools.tools / "d8", "--min-api", "28", "--lib", tools.jar, "--output", dex, jar)
    require(sorted(p.name for p in dex.glob("*.dex")) == ["classes.dex"], "Unexpected DEX output")
    inputs["classes.dex"] = (dex / "classes.dex").read_bytes()
    from verify_dex import check_bridge
    check_bridge(inputs["classes.dex"], LAUNCHER_PACKAGE, LAUNCHER_API)
    with ZipFile(unsigned, "a") as out:
        for name, payload in sorted(inputs.items()):
            put(out, name, payload)
    aligned = tmp / "aligned.apk"
    tools.run(tools.tools / "zipalign", "-P", "16", "-f", "4", unsigned, aligned)
    return aligned


def sign_local(tools, aligned):
    # Never discover, open or modify a user keystore. This alias exists for
    # this invocation only and the whole temporary directory is project-local.
    alias = "selenis-ephemeral-qa"
    key = tools.tmp / "local-qa.p12"
    signed = tools.tmp / "Selenis-Rust-qa.apk"
    secret = secrets.token_urlsafe(32)
    tools.run(tools.java / "keytool", "-genkeypair", "-noprompt", "-storetype", "PKCS12",
              "-keystore", key, "-alias", alias, "-keyalg", "RSA", "-keysize", "2048", "-validity", "30",
              "-dname", "CN=Selenis Rust local QA", "-storepass:env", "SELENIS_QA_PASS",
              "-keypass:env", "SELENIS_QA_PASS", secret=secret)
    tools.run(tools.tools / "apksigner", "sign", "--ks", key, "--ks-key-alias", alias,
              "--ks-pass", "env:SELENIS_QA_PASS", "--key-pass", "env:SELENIS_QA_PASS",
              "--v4-signing-enabled", "false", "--out", signed, aligned, secret=secret)
    key.unlink()
    return signed


def verify_apk(tools, apk, expected, variant):
    report = tools.run(tools.tools / "apksigner", "verify", "--verbose", "--print-certs", apk)
    cert = re.search(r"certificate SHA-256 digest:\s*([0-9a-fA-F]{64})", report)
    require(cert, "Could not read local signing identity")
    tools.run(tools.tools / "zipalign", "-P", "16", "-c", "4", apk)
    badge = tools.run(tools.tools / "aapt2", "dump", "badging", apk)
    package, label = (LAUNCHER_PACKAGE, RELEASE_LABEL) if variant is None else LOCAL_APPS[variant]
    require(f"package: name='{package}'" in badge and
            f"launchable-activity: name='{LAUNCHER_PACKAGE}.LauncherActivity'" in badge,
            "Wrong launcher package")
    require(label in badge, "Wrong launcher label")
    if variant is None:
        require(f"versionCode='{RELEASE_CODE}'" in badge
                and f"versionName='{RELEASE_VERSION}'" in badge, "Unexpected APK version")
    # Older aapt2 labels the minimum as sdkVersion. Build Tools 37 uses minSdkVersion.
    minimum = re.findall(r"^(?:minSdkVersion|sdkVersion):'([0-9]+)'$", badge, re.M)
    target = re.findall(r"^targetSdkVersion:'([0-9]+)'$", badge, re.M)
    require(minimum == ["28"] and target == ["35"], f"Unexpected SDK levels {minimum}, {target}")
    table = tools.run(tools.tools / "aapt2", "dump", "resources", apk)
    for name in ("mipmap/selenis_launcher", "drawable/serica_badge", "drawable/serica_logo_dark",
                 "drawable/serica_logo_light", "drawable/scene_sky_blue"):
        require(name in table, f"Missing launcher resource {name}")
    with ZipFile(apk) as z:
        names = z.namelist()
        require(len(names) == len(set(names)), "Duplicate APK entries")
        managed = {n for n in names if n.startswith(("lib/", "assets/")) or n.endswith(".dex")}
        require(managed == set(expected), "APK native, asset or dex inventory differs")
        for name, payload in expected.items():
            require(z.read(name) == payload, f"APK payload differs for {name}")
        for version in (26, 33):
            xml = next((name for name in names if f"anydpi-v{version}" in name
                        and name.endswith("/selenis_launcher.xml")), None)
            require(xml, f"Adaptive icon v{version} is missing")
            tree = tools.run(tools.tools / "aapt2", "dump", "xmltree", apk, "--file", xml)
            require("E: adaptive-icon" in tree and ("E: monochrome" in tree) == (version == 33),
                    f"Unexpected adaptive icon v{version}")
        members = {n: digest(z.read(n)) for n in sorted(names) if not n.startswith("META-INF/")}
    return cert.group(1).lower(), members


def main():
    args = tool_args()
    version = source_manifest()
    out = args.output or (OUT if args.variant == "qa" else OUT / args.variant)
    require(out.resolve().is_relative_to(BUILD) and not BUILD.is_symlink() and out.resolve() == out,
            "QA output must be inside the project build directory")
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="stage-", dir=out) as raw:
        work = Path(raw)
        tools = Tools(args, work)
        paths, facts = libraries(args, tools)
        text = notices(args.notices, facts)
        inputs = {**paths, **text}
        aligned = assemble(tools, inputs, args.variant)
        apk = sign_local(tools, aligned)
        fingerprint, members = verify_apk(tools, apk, inputs, args.variant)
        receipt = {
            "schema": 1, "purpose": "local QA only", "package": LOCAL_APPS[args.variant][0],
            "variant": args.variant, "launcher": LAUNCHER_PACKAGE + ".LauncherActivity", "version": version, "abi": ABI,
            "apk": apk.name, "bytes": apk.stat().st_size, "sha256": digest(apk.read_bytes()),
            "ephemeral_signer_sha256": fingerprint, "native_libraries": facts, "native_methods": 14,
            "java_callbacks": 5, "java_sources": len(list(java_sources())), "notice_files": len(text),
            "build_tools": tools.tools.name, "android_platform": tools.jar.parent.name,
            "members_sha256": members, "installed": False,
        }
        identity = work / "identity.json"
        identity.write_bytes(json_bytes(receipt))
        apk.replace(out / apk.name)
        identity.replace(out / identity.name)
        print(f"{out / apk.name}  {receipt['sha256']}")
        print(f"{len(facts)} arm64 libraries, {len(text)} notices. Local QA only.")


if __name__ == "__main__":
    main()
