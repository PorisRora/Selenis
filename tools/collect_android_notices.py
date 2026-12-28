#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Assemble arm64 Android license texts from the two locked target trees."""
from __future__ import annotations

import argparse
from collections import defaultdict
from dataclasses import dataclass, field
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parent.parent
SERICA = ROOT.parent / "Serica-Rust"
TARGET = "aarch64-linux-android"
QA = ROOT / "build/qa"
GENERATOR = "selenis-android-notices/v1"
LICENSE_FILE = re.compile(r"^(?:licen[cs]es?|unlicense|copying|notice|copyright|authors|patents)(?:$|[-_. ].*)", re.I)
STANDARD = re.compile(r"^(?:licen[cs]es?|unlicense|copying)(?:$|[-_. ].*)", re.I)
IDENTITY = re.compile(r"^([a-zA-Z0-9_-]+) v([0-9a-zA-Z.+-]+)(?: .*)?$")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def encode(data) -> bytes:
    return (json.dumps(data, ensure_ascii=False, indent=2, sort_keys=True) + "\n").encode("utf8")


def cargo(project: Path, *args) -> str:
    cmd = ["bash", "tools/cargo.sh", *args, "--locked", "--offline", "--color", "never"]
    return subprocess.check_output(cmd, cwd=project, text=True, encoding="utf8")


def tree(project, package, features, edges):
    text = cargo(project, "tree", "--package", package, "--target", TARGET, "--edges", edges,
                 "--prefix", "none", "--format", "{p}|{f}", *features)
    result = defaultdict(set)
    for line in text.splitlines():
        if not line.strip() or line.startswith("["):
            continue
        desc, _, flags = line.partition("|")
        package_id = IDENTITY.fullmatch(desc.strip())
        require(package_id, f"Unrecognized Cargo tree entry: {desc}")
        flags = flags.removesuffix(" (*)").strip()
        result[package_id.groups()].update(f for f in flags.split(",") if f)
    return result


def checksums(project):
    # Cargo.lock v3/v4 registry entries use simple double-quoted scalar fields.
    # No path or machine-specific source URI is included in the output.
    text = (project / "Cargo.lock").read_text("utf8")
    result = {}
    for chunk in text.split("[[package]]")[1:]:
        item = dict(re.findall(r'(?m)^(name|version|source|checksum) = "([^"]*)"$', chunk))
        if "checksum" in item and item.get("source", "").startswith("registry+"):
            result[item["name"], item["version"]] = item["checksum"]
    return result


@dataclass
class Package:
    name: str
    version: str
    checksum: str
    license: str
    repository: str
    files: dict[str, bytes] = field(default_factory=dict)
    revision: str = ""
    origins: set[str] = field(default_factory=set)
    features: set[str] = field(default_factory=set)
    declaration: str = ""
    lua_header: bytes = b""

    @property
    def key(self):
        return f"{self.name}-{self.version}"

    @property
    def url(self):
        return f"https://crates.io/api/v1/crates/{self.name}/{self.version}/download"

    @classmethod
    def from_cache(cls, project, package, checksum):
        p = cls(package["name"], package["version"], checksum, package.get("license") or "",
                package.get("repository") or package.get("homepage") or "")
        if not p.repository.startswith(("https://", "http://")):
            p.repository = ""
        archive = next((f for f in sorted((project / "build/cargo/registry/cache").glob(f"*/{p.key}.crate"))
                        if sha(f.read_bytes()) == checksum), None)
        require(archive, f"{p.key} has no cached crate matching Cargo.lock")
        extra = package.get("license_file")
        explicit = Path(extra).name if extra else None
        with tarfile.open(archive, "r:gz") as crate:
            for member in crate:
                path = PurePosixPath(member.name)
                require(not path.is_absolute() and ".." not in path.parts and path.parts[0] == p.key,
                        f"Unexpected registry member in {p.key}")
                if not member.isfile():
                    continue
                rel = path.relative_to(p.key).as_posix()
                standalone = len(path.parts) == 2 and (LICENSE_FILE.match(path.name) or path.name == explicit)
                nested = len(path.parts) == 3 and path.parts[1].lower() in {"license", "licenses"} and (
                    LICENSE_FILE.match(path.name) or path.suffix.lower() in {".txt", ".md"})
                if not (standalone or nested or rel in {".cargo_vcs_info.json", "src/lib.rs"} or
                        p.name == "lua-src" and rel == "lua-5.1.5/lua.h"):
                    continue
                require(member.size <= 8 << 20, f"Oversized metadata in {p.key}")
                data = crate.extractfile(member).read()
                if rel == ".cargo_vcs_info.json":
                    p.revision = json.loads(data).get("git", {}).get("sha1", "")
                elif rel == "src/lib.rs":
                    # Preserve only leading copyright and permission comments
                    # where the package omitted a standalone license.
                    comment = re.match(rb"\s*(/\*.*?\*/|(?://(?![!/])[^\n]*\n)+)", data, re.S)
                    if comment and b"copyright" in comment.group(1).lower():
                        p.declaration = comment.group(1).decode("utf8").strip()
                elif rel == "lua-5.1.5/lua.h":
                    p.lua_header = data
                else:
                    require(b"\0" not in data, f"Binary notice in {p.key}")
                    data.decode("utf8")
                    if data.strip():
                        p.files[rel] = data
        return p


def collect(project, name, feature_names, packages, local):
    features = ["--features", feature_names] if feature_names else []
    linked = tree(project, name, features, "normal,no-proc-macro")
    hashes = checksums(project)
    metadata = json.loads(cargo(project, "metadata", "--format-version", "1", "--filter-platform", TARGET,
                                *features))
    rows = {(p["name"], p["version"]): p for p in metadata["packages"]}
    for key, flags in linked.items():
        require(key in rows, f"Cargo metadata omits target package {key}")
        row = rows[key]
        if row["source"] is None:
            path = Path(row["manifest_path"]).resolve()
            require(path.is_relative_to(ROOT) or path.is_relative_to(SERICA), f"Unknown local package {key}")
            local[key].add(name)
            continue
        require(row["source"].startswith("registry+") and key in hashes, f"Unsupported package source {key}")
        if key not in packages:
            packages[key] = Package.from_cache(project, row, hashes[key])
        pkg = packages[key]
        require(pkg.checksum == hashes[key], f"Two crates share a name but have different contents: {key}")
        pkg.origins.add(name)
        pkg.features.update(flags)
    if name != "selenis":
        return None
    # lua-src is a build-time provider. Bundle only the embedded Lua release
    # selected by the linked mlua-sys features, not LuaJIT or every Lua version.
    bindings = [flags for (n, _), flags in linked.items() if n == "mlua-sys"]
    require(len(bindings) == 1 and {"lua51", "vendored"}.issubset(bindings[0]),
            "Expected exactly one vendored Lua 5.1 binding")
    all_packages = tree(project, name, features, "normal,build")
    providers = [key for key in all_packages if key[0] == "lua-src"]
    require(len(providers) == 1, "Unable to identify the active embedded Lua source")
    provider = providers[0]
    return Package.from_cache(project, rows[provider], hashes[provider])


def lua_notice(provider: Package):
    header = provider.lua_header
    require(re.search(rb'#define\s+LUA_RELEASE\s+"Lua 5\.1\.5"', header), "Unexpected embedded Lua release")
    comment = header[header.rfind(b"/*"):]
    end = comment.find(b"*/")
    require(end > 0 and b"Copyright (C) 1994-2012 Lua.org, PUC-Rio." in comment[:end] and
            b"Permission is hereby granted" in comment[:end], "Missing Lua 5.1.5 permission text")
    return comment[:end + 2] + b"\n"


def notices(packages):
    assets = {}
    rows = []
    missing = []
    apache = next(((p, rel, data) for _, p in sorted(packages.items()) for rel, data in sorted(p.files.items())
                   if "APACHE" in rel.upper() and b"Version 2.0, January 2004" in data), None)
    for _, p in sorted(packages.items()):
        files = dict(p.files)
        supplemental = []
        if not any(STANDARD.match(Path(rel).name) for rel in files):
            record = {"crate": p.key, "declared_license": p.license, "reason": "no standalone license in .crate"}
            if p.declaration:
                files["src/lib.rs (leading notice)"] = p.declaration.encode()
                supplemental.append("Source file permission and copyright header included.")
            if p.name == "mlua-sys" and p.revision:
                sibling = next((v for v in packages.values() if v.name == "mlua" and
                                v.repository == p.repository and p.repository and v.revision == p.revision and
                                v.license == p.license and "LICENSE" in v.files), None)
                if sibling:
                    files[f"{sibling.key}/LICENSE"] = sibling.files["LICENSE"]
                    supplemental.append(f"Repository license from {sibling.key} at the identical upstream revision.")
            if "Apache-2.0" in p.license and apache:
                owner, name, text = apache
                assets["rust/shared/Apache-2.0.txt"] = text
                supplemental.append(f"Apache 2.0 text in rust/shared/Apache-2.0.txt from {owner.key}/{name}.")
            record["evidence"] = supplemental
            record["needs_manual_review"] = not supplemental or (
                not p.declaration and not any(n.endswith("/LICENSE") for n in files))
            missing.append(record)
        path = f"rust/{p.key}/NOTICE.txt"
        parts = [p.key, f"Declared license: {p.license or 'See package notice'}", p.url]
        parts.extend(supplemental)
        seen = set()
        for name, data in sorted(files.items()):
            if sha(data) in seen:
                continue
            seen.add(sha(data))
            parts.extend(["", "----- " + name + " -----", data.decode("utf8")])
        assets[path] = ("\n".join(parts) + "\n").encode()
        rows.append({
            "name": p.name, "version": p.version, "sha256": p.checksum, "registry_url": p.url,
            "repository": p.repository, "revision": p.revision, "license": p.license,
            "features": sorted(p.features), "used_by": sorted(p.origins), "notice": path,
            "upstream_notice_files": sorted(p.files),
        })
    return assets, rows, missing


def publish(assets):
    QA.mkdir(parents=True, exist_ok=True)
    output = QA / "notices"
    require(QA.resolve().is_relative_to(ROOT) and not output.is_symlink(), "Invalid notice output directory")
    with tempfile.TemporaryDirectory(prefix="notices-stage-", dir=QA) as tmp:
        stage = Path(tmp) / "next"
        old = Path(tmp) / "old"
        for rel, data in sorted(assets.items()):
            path = stage / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        if output.exists():
            files = [p for p in output.rglob("*") if not p.is_dir()]
            if files:
                require(not any(p.is_symlink() for p in output.rglob("*")), "Linked notice tree")
                doc = json.loads((output / "sources.json").read_bytes())
                inventory = {p.relative_to(output).as_posix(): sha(p.read_bytes())
                             for p in files if p != output / "sources.json"}
                require(doc.get("generator") == GENERATOR and doc.get("file_sha256") == inventory,
                        "Previous notice tree contains unowned edits")
            output.rename(old)
        try:
            stage.rename(output)
        except BaseException:
            if old.exists():
                old.rename(output)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--selenis-features", default="gles")
    parser.add_argument("--serica-features", default="gles")
    args = parser.parse_args()
    packages = {}
    local = defaultdict(set)
    provider = collect(ROOT, "selenis", args.selenis_features, packages, local)
    collect(SERICA, "serica", args.serica_features, packages, local)
    assets, crates, missing = notices(packages)
    assets["project/Selenis-GPL-3.0.txt"] = (ROOT / "LICENSE").read_bytes()
    assets["project/Serica-GPL-3.0.txt"] = (SERICA / "LICENSE").read_bytes()
    assets["embedded/Lua-5.1.5.txt"] = lua_notice(provider)
    assets["rust/missing-license-files.json"] = encode(missing)
    summary = [
        "Selenis Rust and Serica Rust (GPL-3.0-or-later). See the license texts in project/.",
        "Target: aarch64-linux-android. Source inventory: sources.json.",
        "Embedded Lua 5.1.5 uses the MIT license in embedded/Lua-5.1.5.txt.",
        "The runtime Rust package notices are grouped by exact crate version in rust/.",
        "See rust/missing-license-files.json for packages without a separate license file.",
        "The APK assembly adds platform and shared-library notices according to its actual native inputs.",
        "",
    ]
    assets["THIRD-PARTY.txt"] = "\n".join(summary).encode()
    assets["sources.json"] = encode({
        "generator": GENERATOR, "target": TARGET, "cargo_edges": "normal,no-proc-macro",
        "requested_features": {"selenis": args.selenis_features, "serica": args.serica_features},
        "projects": [{"name": n, "version": v, "license": "GPL-3.0-or-later", "used_by": sorted(roots)}
                     for (n, v), roots in sorted(local.items())],
        "lock_sha256": {n: sha((p / "Cargo.lock").read_bytes()) for n, p in (("selenis",ROOT),("serica",SERICA))},
        "rust_packages": crates, "missing_license_files": missing,
        "embedded_lua": {"version": "5.1.5", "license": "MIT", "provider": provider.key,
            "provider_sha256": provider.checksum, "provider_url": provider.url,
            "source_file": "lua-5.1.5/lua.h", "notice": "embedded/Lua-5.1.5.txt"},
        "file_sha256": {key: sha(data) for key,data in assets.items()},
    })
    publish(assets)
    print(f"{len(crates)} target Rust packages, {len(missing)} without standalone license files")
    for item in missing:
        print(f"{item['crate']} ({item['declared_license']}), manual review: {item['needs_manual_review']}")


if __name__ == "__main__":
    main()
