#!/usr/bin/env python3
"""Supervise the real GUI experiment in an explicitly selected temporary prefix."""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, help="explicit candidate stage; defaults to installed current")
    parser.add_argument("--executable", type=Path, help="compiled window-contract probe; defaults to original reentry probe")
    parser.add_argument("--sizing-monitor-query", action="store_true",
                        help="ask the window-contract probe to query monitor information in WM_SIZING")
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[1]
    prefix = args.prefix.resolve(strict=True)
    prefix.relative_to(Path(tempfile.gettempdir()).resolve())
    runtime = (args.runtime or Path.home() / "Library/Application Support/Gryph Launcher/Runtime/current").resolve(strict=True)
    manifest = json.loads((runtime / "runtime.json").read_text())
    marker = json.loads((prefix / "gryph-prefix.json").read_text())
    if marker.get("ready") is not True or marker.get("backend") != "vulkan":
        raise ValueError("Select an already prepared temporary Vulkan prefix")
    probes = repo / "build/standalone-runtime/probes"
    guard = probes / "display-query-native-guard"
    executable = (args.executable or probes / "display-query-reentry.exe").resolve(strict=True)
    for path in (guard, executable):
        if not path.is_file():
            raise FileNotFoundError(path)
    with executable.open("rb") as probe_file:
        executable_sha256 = hashlib.file_digest(probe_file, "sha256").hexdigest()
    capture = Path(tempfile.mkdtemp(prefix="gryph-query-reentry-"))
    baseline = capture / "native-baseline.json"
    windows_log = "Z:" + str(capture / "gui.log").replace("/", "\\")
    command = ["direnv", "exec", ".", "go", "run", "./internal/wine/probe",
               "-prefix", str(prefix), "-backend", "vulkan", "-runtime", str(runtime),
               "-wine-debug", "-all,+timestamp,+pid,+tid,trace+macdrv,trace+display,trace+event,trace+system",
               str(executable), windows_log]
    if args.sizing_monitor_query:
        command.append("--sizing-monitor-query")
    with (prefix / ".gryph-query-experiment.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        subprocess.run([guard, "capture", baseline], check=True)
        print(f"CAPTURE={capture}\nPREFIX={prefix}\nRUNTIME={runtime}\nRUNTIME_ID={manifest['id']}", flush=True)
        print("BOUNDARY=120 seconds including GUI startup and operator input", flush=True)
        environment = os.environ.copy()
        environment["WINEPREFIX"] = str(prefix)
        with (capture / "wine.log").open("wb") as log:
            process = subprocess.Popen(command, cwd=repo.parent / "gryph-launcher", stdout=log, stderr=log)
            timed_out = False
            try:
                result = process.wait(timeout=120)
            except subprocess.TimeoutExpired:
                timed_out = True
                print("TIMEOUT: stopping only the selected temporary prefix", flush=True)
                subprocess.run([runtime / "bin/wineserver", "-k"], env=environment,
                               stdout=log, stderr=log, timeout=10, check=True)
                result = process.wait(timeout=20)
            # Independently require server exit, including preparation-error paths.
            subprocess.run([runtime / "bin/wineserver", "-w"], env=environment,
                           stdout=log, stderr=log, timeout=10, check=True)
            compared = subprocess.run([guard, "compare", baseline], check=False)
            if compared.returncode == 2:
                subprocess.run([guard, "restore", baseline], check=True)
            elif compared.returncode:
                raise subprocess.CalledProcessError(compared.returncode, compared.args)
        outcome = {"timed_out": timed_out, "probe_exit": result, "capture": str(capture),
                   "runtime_id": manifest["id"], "executable": str(executable),
                   "executable_sha256": executable_sha256,
                   "sizing_monitor_query": args.sizing_monitor_query}
        (capture / "result.json").write_text(json.dumps(outcome, indent=2) + "\n")
        print(json.dumps(outcome), flush=True)
        if timed_out or result:
            raise SystemExit(1)


if __name__ == "__main__":
    main()
