#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Record synthetic codec inputs where the encoder exists. Replay over stdout.

Use 'python3 -B tools/media_fixtures.py create /path/to/ffmpeg' before
invoking tests with SELENIS_FIXTURE_FFMPEG=$PWD/tools/media_fixtures.py.
The hash covers the complete fixture command, including the stream format.
"""
from pathlib import Path
import hashlib
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
DATA = ROOT / "build/qa/media-input"
SOURCE = ROOT / "crates/selenis-media/tests/codecs.rs"
if not DATA.resolve().is_relative_to(ROOT) or DATA.is_symlink():
    raise SystemExit("Invalid local fixture output")


def fixture(argv):
    digest = hashlib.sha256(b"\0".join(a.encode() for a in argv)).hexdigest()
    return DATA / (digest + ".ogg")


def create(exe):
    DATA.mkdir(parents=True, exist_ok=True)
    code = SOURCE.read_text(encoding="utf-8")
    prefix = ["-nostdin", "-loglevel", "error", "-threads", "1", "-f", "lavfi"]
    calls = re.findall(r"= sample\(&\[(.*?)\]\);", code, flags=re.S)
    if len(calls) != 6:
        raise SystemExit("Update generator for the changed synthetic inputs")
    for call in calls:
        parts = re.findall(r'"([A-Za-z0-9_:=.\-]+)"', call)
        argv = [*prefix, *parts, "pipe:1"]
        if not (parts[0] == "-i" and parts[1].startswith(("sine=", "color=", "testsrc2=")) and parts[-1] == "ogg"):
            raise SystemExit("Expected a synthetic Ogg input")
        packet = subprocess.check_output([exe, *argv], timeout=25)
        if not packet.startswith(b"OggS"):
            raise SystemExit("Invalid fixture")
        path = fixture(argv)
        path.write_bytes(packet)
        print(path.name, len(packet))


if __name__ == "__main__":
    if sys.argv[1:2] == ["create"]:
        create(Path(sys.argv[2]).resolve(strict=True))
    else:
        sys.stdout.buffer.write(fixture(sys.argv[1:]).read_bytes())
