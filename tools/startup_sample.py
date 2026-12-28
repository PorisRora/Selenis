#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""One offline Lua/engine startup per input. Memory saves, no screenshots."""
import argparse
import hashlib
import json
import re
import subprocess
import time
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[1]
FIELD = re.compile(r"[A-Za-z0-9_-]{1,64}")


def digest(file):
    with file.open("rb") as src:
        h = hashlib.sha256()
        for b in iter(lambda: src.read(1 << 20), b""):
            h.update(b)
        return h.hexdigest()


def probe(cmd, folder, frames):
    args = [cmd[0], folder, "--preflight", *cmd[1:]]
    stream = "".join(json.dumps({"frames": n, "until_dialog": True}) + "\n" for n in frames)
    try:
        child = subprocess.run(args, input=stream.encode(), capture_output=True, timeout=120)
    except subprocess.TimeoutExpired:
        return {"result": "timeout"}
    result = {"exit": child.returncode, "result": "incomplete", "checkpoints": []}
    for payload in child.stdout.splitlines():
        data = json.loads(payload)
        if "inspection" in data:
            status = data["inspection"]
            result["inspection"] = {k: status.get(k) for k in (
                "status", "script_os_mode", "has_emote", "can_launch", "pack_count")}
            if "run" in data:
                result["session_started"] = True
            continue
        if "frame" in data:
            current = {k: data[k] for k in ("state", "block", "diagnostics", "images_decoded")}
            current["wait"] = data["execution"]["wait"]
            current["dialog"] = bool(data["dialog"])
            current["logical_frame"] = data["frame"]["number"]
            current["layers"] = data["frame"]["layers"]
            result["checkpoints"].append(current)
    if child.returncode:
        result["result"] = "error"
        # Do not publish absolute paths, script contents or traceback text.
        result["diagnostic_sha256"] = hashlib.sha256(child.stderr).hexdigest()
    elif result.get("inspection", {}).get("can_launch") is False:
        result["result"] = "blocked"
    elif result.get("session_started") and len(result["checkpoints"]) == len(frames):
        last = result["checkpoints"][-1]
        if last["state"] == "Quit":
            result["result"] = "quit"
        elif last["dialog"]:
            result["result"] = "awaiting_dialog"
        elif last["logical_frame"] >= sum(frames):
            result["result"] = "stepped"
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("games", nargs="+", help="label=/absolute/path")
    parser.add_argument("--provider", type=Path)
    parser.add_argument("--font", type=Path)
    parser.add_argument("--release", action="store_true")
    options = parser.parse_args()
    games = {}
    for spec in options.games:
        name, sep, path = spec.partition("=")
        if not sep or not FIELD.fullmatch(name) or name in games or not Path(path).is_absolute():
            parser.error("Use unique ASCII labels and absolute game directories")
        games[name] = Path(path).resolve(strict=True)
    mode = "release" if options.release else "debug"
    replay = PROJECT / "build" / "target" / mode / "examples" / "replay"
    args = [str(replay)]
    plan = [10, 140, 450, 1200]
    record = {"environment": "Linux headless with Android script profile", "saves": "memory",
              "scope": "Virtual steps only. No user input, GPU, real-time audio or performance claims.",
              "step_requests": plan, "replay_sha256": digest(replay), "games": {}}
    for flag, file in [("provider", options.provider), ("font", options.font)]:
        if file:
            resolved = file.resolve(strict=True)
            args.extend(["--" + flag, str(resolved)])
            record[flag + "_sha256"] = digest(resolved)
    target = PROJECT / "build" / "qa" / ("start-" + str(time.time_ns()) + ".json")
    target.parent.mkdir(parents=True, exist_ok=True)
    for name, folder in games.items():
        obs = probe(args, folder, plan)
        record["games"][name] = obs
        print(name, obs["result"], obs.get("inspection", {}).get("status"), flush=True)
    with target.open("x", encoding="utf8") as out:
        json.dump(record, out, ensure_ascii=False, indent=2)
        out.write("\n")
    print(target.relative_to(PROJECT))
    return int(any(g["result"] in {"error", "timeout", "incomplete"} for g in record["games"].values()))


if __name__ == "__main__":
    raise SystemExit(main())
