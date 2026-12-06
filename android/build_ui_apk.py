"""Build the Selenis Android APK from local consolidated sources, apk-manifest.json, 9 arm64 libs and 38 notices."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile

HERE = Path(__file__).resolve().parent
MANIFEST_PATH = HERE / "apk-manifest.json"
NOTICE_DIR = HERE / "assets/notices"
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


def resolve_companion_lib_dir(explicit: Path | None) -> Path:
    if explicit is not None:
        return explicit
    val = os.environ.get("SELENIS_ANDROID_COMPANION_LIBS")
    if val:
        return Path(val)
    candidate = resolve_toolchain_root() / "android/arm64-runtime-libs"
    if candidate.is_dir():
        return candidate
    raise FileNotFoundError("Companion arm64 runtime libs directory not found; pass --companion-lib-dir")


def resolve_keystore() -> Path:
    val = os.environ.get("APK_KEYSTORE")
    if val:
        return Path(val)
    tc_ks = resolve_toolchain_root() / "android/keystore/debug.keystore"
    if tc_ks.is_file():
        return tc_ks
    return Path.home() / ".android/debug.keystore"


SDK = resolve_sdk()
JDK = resolve_jdk(SDK)
KEYSTORE = resolve_keystore()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def apk_members(apk_path: Path) -> dict:
    with ZipFile(apk_path) as z:
        return {
            info.filename: sha256_bytes(z.read(info))
            for info in z.infolist()
            if not info.is_dir() and not info.filename.startswith("META-INF/")
        }


def run(args, env, capture=False):
    cmd = [str(x) for x in args]
    if capture:
        return subprocess.check_output(cmd, env=env, text=True, stderr=subprocess.STDOUT)
    subprocess.run(cmd, env=env, check=True)
    return ""


def build_variant(
    package_id: str,
    app_label: str,
    output_apk: Path,
    so_path: Path,
    serica_path: Path,
    companion_lib_dir: Path,
    allow_exported_player: bool = False,
    allow_custom_signer: bool = False,
):
    manifest_doc = json.loads(MANIFEST_PATH.read_text("utf-8"))
    expected_signer_sha = manifest_doc["signer_sha256"].lower()

    android_jar = SDK / "platforms/android-36/android.jar"
    if not android_jar.exists():
        android_jar = SDK / "platforms/android-35/android.jar"
    if not android_jar.exists():
        raise FileNotFoundError(f"Missing android.jar under {SDK / 'platforms'}")
    tools = sorted(
        (p for p in (SDK / "build-tools").iterdir() if p.name.replace(".", "").isdigit()),
        key=lambda p: tuple(map(int, p.name.split("."))),
    )[-1]

    env = dict(
        os.environ,
        ANDROID_HOME=str(SDK),
        JAVA_HOME=str(JDK),
        APK_KEYSTORE_PASSWORD=os.environ.get("APK_KEYSTORE_PASSWORD", "android"),
    )
    env["PATH"] = str(JDK / "bin") + ":" + env["PATH"]

    standalone = HERE / "standalone"
    host_java_dir = HERE / "host/android/engine/src/main/java/com/tyranor/runtime/selenis"
    actual_activity_sha = sha256_file(host_java_dir / "SelenisPlayerActivity.java")

    expected_jni_descriptors = manifest_doc["native_api"]["activity_descriptors"]
    if len(expected_jni_descriptors) != 11:
        raise RuntimeError(f"Expected 11 JNI descriptors in apk-manifest.json, got {len(expected_jni_descriptors)}")
    expected_movie_descriptors = manifest_doc["native_api"]["movie_descriptors"]
    if len(expected_movie_descriptors) != 3:
        raise RuntimeError(f"Expected 3 FullscreenMovie JNI descriptors, got {len(expected_movie_descriptors)}")

    if not so_path.is_file():
        raise FileNotFoundError(f"Missing libselenis_android.so: {so_path}")
    if not serica_path.is_file():
        raise FileNotFoundError(f"Missing libserica.so: {serica_path}")
    selenis_so_bytes = so_path.read_bytes()
    serica_so_bytes = serica_path.read_bytes()

    expected_libs = {
        f"lib/arm64-v8a/{name}": meta["sha256"].lower()
        for name, meta in manifest_doc["companion_libraries"].items()
    }
    expected_libs["lib/arm64-v8a/libselenis_android.so"] = sha256_bytes(selenis_so_bytes)
    expected_libs["lib/arm64-v8a/libserica.so"] = sha256_bytes(serica_so_bytes)
    if len(expected_libs) != 9:
        raise RuntimeError(f"Expected 9 arm64-v8a libraries, got {len(expected_libs)}")

    notice_inv_sha = sha256_file(NOTICE_INVENTORY)
    if notice_inv_sha != manifest_doc["notice_inventory_sha256"].lower():
        raise RuntimeError(f"notice-inventory.json sha256 mismatch: {notice_inv_sha}")
    notice_inv = json.loads(NOTICE_INVENTORY.read_text("utf-8"))
    expected_notices = {
        f"assets/notices/{rel}": meta["sha256"].lower()
        for rel, meta in notice_inv["assets"].items()
    }
    expected_notice_count = int(manifest_doc.get("notice_file_count", 38))
    if len(expected_notices) != expected_notice_count:
        raise RuntimeError(f"Notice count mismatch: {len(expected_notices)} != {expected_notice_count}")

    output_apk.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="selenis-apk-") as td:
        tmp = Path(td)
        classes_dir = tmp / "classes"
        dex_dir = tmp / "dex"
        gen_dir = tmp / "generated"
        classes_dir.mkdir()
        dex_dir.mkdir()
        gen_dir.mkdir()

        manifest_src = (standalone / "src/main/AndroidManifest.xml").read_text("utf-8")
        if package_id != "org.selenis.player":
            manifest_src = manifest_src.replace('package="org.selenis.player"', f'package="{package_id}"', 1)
            manifest_src = manifest_src.replace('android:label="Selenis"', f'android:label="{app_label}"', 1)
        if allow_exported_player:
            manifest_src = manifest_src.replace(
                'android:name="com.tyranor.runtime.selenis.SelenisPlayerActivity" android:exported="false"',
                'android:name="com.tyranor.runtime.selenis.SelenisPlayerActivity" android:exported="true"',
            )
            manifest_src = manifest_src.replace(
                'android:name="com.tyranor.runtime.selenis.SelenisPlayerActivity"\n            android:exported="false"',
                'android:name="com.tyranor.runtime.selenis.SelenisPlayerActivity"\n            android:exported="true"',
            )
        manifest_file = tmp / "AndroidManifest.xml"
        manifest_file.write_text(manifest_src, "utf-8")

        java_stage = tmp / "java_src"
        java_stage.mkdir()
        java_files = []
        for src_file in sorted((standalone / "src/main/java").rglob("*.java")):
            rel = src_file.relative_to(standalone / "src/main/java")
            dest = java_stage / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            content = src_file.read_text("utf-8")
            if package_id != "org.selenis.player":
                content = content.replace(
                    "package org.selenis.player;\n",
                    f"package org.selenis.player;\n\nimport {package_id}.R;\n",
                    1,
                )
            dest.write_text(content, "utf-8")
            java_files.append(dest)

        if not (host_java_dir / "FullscreenMovie.java").is_file():
            raise FileNotFoundError(f"Missing FullscreenMovie.java in {host_java_dir}")
        for src_file in sorted(host_java_dir.glob("*.java")):
            java_files.append(src_file)

        res_zip = tmp / "resources.zip"
        unsigned_apk = tmp / "unsigned.apk"
        aligned_apk = tmp / "aligned.apk"
        signed_apk = tmp / "signed.apk"

        run([tools / "aapt2", "compile", "--dir", standalone / "src/main/res", "-o", res_zip], env)
        run(
            [
                tools / "aapt2",
                "link",
                "-I",
                android_jar,
                "--manifest",
                manifest_file,
                "--java",
                gen_dir,
                "-o",
                unsigned_apk,
                res_zip,
            ],
            env,
        )

        java_files.extend(sorted(gen_dir.rglob("*.java")))
        run(
            [
                JDK / "bin/javac",
                "--release",
                "8",
                "-encoding",
                "UTF-8",
                "-classpath",
                android_jar,
                "-d",
                classes_dir,
                *java_files,
            ],
            env,
        )

        # Enforce exact 10+3 JNI ABI compatibility against apk-manifest.json
        javap_out = run(
            [JDK / "bin/javap", "-p", "-s", "-cp", classes_dir, "com.tyranor.runtime.selenis.SelenisPlayerActivity"],
            env,
            capture=True,
        )
        jp_lines = javap_out.splitlines()
        found_jni = {}
        found_present_dialog = False
        found_native_exit = False
        found_route_serica = False
        for i, line in enumerate(jp_lines):
            m = re.search(r"\bnative\b.*\b(native[A-Za-z0-9_]+)\(", line)
            if m and i + 1 < len(jp_lines):
                dm = re.search(r"descriptor:\s*(\S+)", jp_lines[i + 1])
                if dm:
                    found_jni[m.group(1)] = dm.group(1)
            if "presentDialog(" in line and i + 1 < len(jp_lines) and "(J[B[BZZI)V" in jp_lines[i + 1]:
                found_present_dialog = True
            if "onNativeExitRequested(" in line and i + 1 < len(jp_lines) and "()V" in jp_lines[i + 1]:
                found_native_exit = True
            if "routeDirectNativeSericaPath(" in line and i + 1 < len(jp_lines) and "([B)I" in jp_lines[i + 1]:
                found_route_serica = True
        if found_jni != expected_jni_descriptors:
            raise RuntimeError(f"Activity JNI descriptor mismatch: {found_jni} != {expected_jni_descriptors}")
        if not found_present_dialog:
            raise RuntimeError("Missing JNI callback presentDialog(J[B[BZZI)V")
        if not found_native_exit:
            raise RuntimeError("Missing JNI callback onNativeExitRequested()V")
        if not found_route_serica:
            raise RuntimeError("Missing JNI callback routeDirectNativeSericaPath([B)I")

        movie_out = run(
            [JDK / "bin/javap", "-p", "-s", "-cp", classes_dir, "com.tyranor.runtime.selenis.FullscreenMovie"],
            env,
            capture=True,
        )
        m_lines = movie_out.splitlines()
        found_movie = {}
        for i, line in enumerate(m_lines):
            m = re.search(r"\bnative\b.*\b([A-Za-z0-9_]+)\(", line)
            if m and i + 1 < len(m_lines):
                dm = re.search(r"descriptor:\s*(\S+)", m_lines[i + 1])
                if dm:
                    found_movie[m.group(1)] = dm.group(1)
        if found_movie != expected_movie_descriptors:
            raise RuntimeError(f"FullscreenMovie JNI descriptor mismatch: {found_movie} != {expected_movie_descriptors}")

        classes_jar = tmp / "classes.jar"
        with ZipFile(classes_jar, "w") as jar:
            for cls in sorted(classes_dir.rglob("*.class")):
                jar.write(cls, cls.relative_to(classes_dir).as_posix())

        run([tools / "d8", "--min-api", "28", "--lib", android_jar, "--output", dex_dir, classes_jar], env)

        with ZipFile(unsigned_apk, "a") as out_zip:
            out_zip.write(dex_dir / "classes.dex", "classes.dex", ZIP_DEFLATED)
            for lib_path, expected_digest in sorted(expected_libs.items()):
                lib_name = Path(lib_path).name
                if lib_path == "lib/arm64-v8a/libselenis_android.so":
                    raw = selenis_so_bytes
                elif lib_path == "lib/arm64-v8a/libserica.so":
                    raw = serica_so_bytes
                else:
                    disk_lib = companion_lib_dir / lib_name
                    if not disk_lib.is_file():
                        raise FileNotFoundError(f"Missing companion arm64 lib: {disk_lib}")
                    raw = disk_lib.read_bytes()
                got = sha256_bytes(raw)
                if got != expected_digest:
                    raise RuntimeError(f"Native lib digest mismatch for {lib_path}: {got} != {expected_digest}")
                out_zip.writestr(lib_path, raw, compress_type=ZIP_DEFLATED)
            for notice_path, expected_digest in sorted(expected_notices.items()):
                rel_notice = notice_path.removeprefix("assets/notices/")
                disk_notice = NOTICE_DIR / rel_notice
                if not disk_notice.is_file():
                    raise FileNotFoundError(f"Missing notice file: {disk_notice}")
                raw = disk_notice.read_bytes()
                got = sha256_bytes(raw)
                if got != expected_digest:
                    raise RuntimeError(f"Notice digest mismatch for {notice_path}: {got} != {expected_digest}")
                out_zip.writestr(notice_path, raw, compress_type=ZIP_DEFLATED)

        run([tools / "zipalign", "-P", "16", "-f", "4", unsigned_apk, aligned_apk], env)
        run(
            [
                tools / "apksigner",
                "sign",
                "--ks",
                KEYSTORE,
                "--ks-key-alias",
                os.environ.get("APK_KEY_ALIAS", "androiddebugkey"),
                "--ks-pass",
                "env:APK_KEYSTORE_PASSWORD",
                "--v4-signing-enabled",
                "false",
                "--out",
                signed_apk,
                aligned_apk,
            ],
            env,
        )
        verify_out = run([tools / "apksigner", "verify", "--verbose", "--print-certs", signed_apk], env, capture=True)
        run([tools / "zipalign", "-P", "16", "-c", "4", signed_apk], env)

        cert_match = re.search(r"certificate SHA-256 digest:\s*([0-9a-fA-F]+)", verify_out)
        if not cert_match:
            raise RuntimeError(f"Missing signer SHA-256 in apksigner verify output:\n{verify_out}")
        signer_sha = cert_match.group(1).lower()
        if not allow_custom_signer and signer_sha != expected_signer_sha:
            raise RuntimeError(f"Signer SHA-256 mismatch: {signer_sha} != {expected_signer_sha}")

        members = apk_members(signed_apk)
        for lib_path, expected_digest in expected_libs.items():
            if members.get(lib_path) != expected_digest:
                raise RuntimeError(f"Output APK missing or modified native lib: {lib_path}")
        apk_notice_keys = {k for k in members if k.startswith("assets/notices/")}
        if apk_notice_keys != set(expected_notices.keys()):
            raise RuntimeError(f"Unexpected notice file set in output APK: {len(apk_notice_keys)} != {len(expected_notices)}")
        for notice_path, expected_digest in expected_notices.items():
            if members.get(notice_path) != expected_digest:
                raise RuntimeError(f"Output APK missing or modified notice: {notice_path}")

        stage_out = output_apk.with_suffix(".apk.tmp")
        shutil.copyfile(signed_apk, stage_out)
        stage_out.replace(output_apk)

        badging = run([tools / "aapt2", "dump", "badging", output_apk], env, capture=True)
        pkg_match = re.search(r"^package: name='([^']+)'", badging, re.M)
        if not pkg_match or pkg_match.group(1) != package_id:
            raise RuntimeError(f"Badging package mismatch: {pkg_match}")
        if "launchable-activity: name='org.selenis.player.LauncherActivity'" not in badging:
            raise RuntimeError("Missing LauncherActivity launchable entry")

        manifest_tree = run([tools / "aapt2", "dump", "xmltree", output_apk, "--file", "AndroidManifest.xml"], env, capture=True)
        res_table = run([tools / "aapt2", "dump", "resources", output_apk], env, capture=True)
        icon_ids = [
            re.search(r"@(?:0x)?(7f[0-9a-f]{6})", line, re.I).group(1).lower()
            for line in manifest_tree.splitlines()
            if re.search(r"android:(?:icon|roundIcon)\(", line)
        ]
        if len(icon_ids) != 2 or len(set(icon_ids)) != 1:
            raise RuntimeError(f"icon/roundIcon mismatch: {icon_ids}")
        if not any(icon_ids[0] in line.lower() and "mipmap/selenis_launcher" in line for line in res_table.splitlines()):
            raise RuntimeError("Launcher icon does not resolve to mipmap/selenis_launcher")
        if "drawable/serica_badge" not in res_table:
            raise RuntimeError("Missing drawable/serica_badge resource")
        if "drawable/serica_logo_dark" not in res_table or "drawable/serica_logo_light" not in res_table:
            raise RuntimeError("Missing drawable/serica_logo_dark or drawable/serica_logo_light resource")

        with ZipFile(output_apk) as z:
            names = z.namelist()
            for ver, expect_mono in ((26, False), (33, True)):
                entry = next((n for n in names if f"anydpi-v{ver}" in n and n.endswith("/selenis_launcher.xml")), None)
                if not entry:
                    raise RuntimeError(f"Missing adaptive launcher xml for v{ver}")
                xml_out = run([tools / "aapt2", "dump", "xmltree", output_apk, "--file", entry], env, capture=True)
                if "E: adaptive-icon" not in xml_out or ("E: monochrome" in xml_out) != expect_mono:
                    raise RuntimeError(f"Invalid adaptive-icon structure in {entry}")

        return {
            "package_id": package_id,
            "apk": output_apk.name,
            "sha256": sha256_file(output_apk),
            "bytes": output_apk.stat().st_size,
            "signer_sha256": signer_sha,
            "alignment": "zipalign -P 16 -c 4 passed",
            "native_libraries_verified": len(expected_libs),
            "notices_verified": len(expected_notices),
            "notice_inventory_sha256": notice_inv_sha,
            "activity_source_sha256": actual_activity_sha,
            "jni_descriptors_verified": len(expected_jni_descriptors),
            "movie_jni_descriptors_verified": len(expected_movie_descriptors),
            "libselenis_android_sha256": members["lib/arm64-v8a/libselenis_android.so"],
            "libserica_sha256": members["lib/arm64-v8a/libserica.so"],
            "classes_dex_sha256": members["classes.dex"],
            "resources_arsc_sha256": members["resources.arsc"],
            "manifest_sha256": members["AndroidManifest.xml"],
            "physical_android": "UNEXECUTED_DYNAMIC",
        }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--with-preview", action="store_true", help="Also emit an isolated org.selenis.uipreview APK")
    parser.add_argument("--out-dir", type=Path, required=True, help="Output directory for built APK(s) and identity.json")
    parser.add_argument("--so-path", type=Path, required=True, help="Path to built or pinned libselenis_android.so")
    parser.add_argument("--serica-path", type=Path, required=True, help="Path to built or pinned libserica.so")
    parser.add_argument("--companion-lib-dir", type=Path, default=None, help="Directory holding the 7 companion arm64-v8a runtime libs")
    parser.add_argument("--allow-custom-signer", action="store_true", help="Allow signing with a custom keystore certificate different from apk-manifest.json")
    args = parser.parse_args()

    out_dir = args.out_dir if args.out_dir.is_absolute() else (Path.cwd() / args.out_dir)
    companion_dir = resolve_companion_lib_dir(args.companion_lib_dir)

    manifest_meta = json.loads(MANIFEST_PATH.read_text("utf-8"))
    receipt = {
        "schema_version": 1,
        "manifest": MANIFEST_PATH.name,
        "manifest_sha256": sha256_file(MANIFEST_PATH),
        "notice_inventory_sha256": sha256_file(NOTICE_INVENTORY),
        "so_name": args.so_path.name,
        "so_sha256": sha256_file(args.so_path),
        "serica_name": args.serica_path.name,
        "serica_sha256": sha256_file(args.serica_path),
        "companion_lib_count": len(manifest_meta["companion_libraries"]),
        "packages": {},
    }
    prod = build_variant(
        "org.selenis.player",
        "Selenis",
        out_dir / "Selenis-player-arm64.apk",
        so_path=args.so_path,
        serica_path=args.serica_path,
        companion_lib_dir=companion_dir,
        allow_exported_player=False,
        allow_custom_signer=args.allow_custom_signer,
    )
    receipt["packages"]["Selenis-player-arm64.apk"] = prod
    print("Built production APK:", prod["apk"], prod["sha256"], flush=True)

    if args.with_preview:
        prev = build_variant(
            "org.selenis.uipreview",
            "Selenis UI Preview",
            out_dir / "Selenis-uipreview-arm64.apk",
            so_path=args.so_path,
            serica_path=args.serica_path,
            companion_lib_dir=companion_dir,
            allow_exported_player=True,
            allow_custom_signer=args.allow_custom_signer,
        )
        receipt["packages"]["Selenis-uipreview-arm64.apk"] = prev
        print("Built preview APK:", prev["apk"], prev["sha256"], flush=True)

    receipt_path = out_dir / "identity.json"
    receipt_path.write_text(json.dumps(receipt, ensure_ascii=False, indent=2) + "\n", "utf-8")


if __name__ == "__main__":
    main()
