#!/usr/bin/env python3
"""Real quiet-r1 holder / diag1 query test; creates only a new temporary prefix."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
LAUNCHER = ROOT.parent / "gryph-launcher"
STAGES = ROOT / "build/standalone-runtime/stage"
R1 = STAGES / "finewine-26.3-1.2.5-r1"
DIAG = STAGES / "finewine-26.3-1.2.5-diag1"
HOLDER = ROOT / "build/standalone-runtime/probes/display-lock-owner-holder.exe"
PROBE = Path("/tmp/gryph-display-lock-probe.exe")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def checkpoint(prefix):
    names = ("gryph-prefix.json", ".update-timestamp", "system.reg", "user.reg", "userdef.reg")
    return {
        name: {"sha256": digest(prefix / name), "mtime_ns": (prefix / name).stat().st_mtime_ns}
        for name in names
    }


def environment(prefix, runtime, debug):
    families = ("CX_", "WINE", "DYLD_", "GST_", "DXVK_", "DXMT_", "VK_", "MVK_",
                "D3DMETAL_", "METAL_", "MTL_", "MESA_", "PROTON_", "ROSETTA_", "__GL_")
    result = {key: value for key, value in os.environ.items() if not key.startswith(families)}
    result.update({
        "WINEPREFIX": str(prefix), "WINEARCH": "win64",
        "WINELOADER": str(runtime / "bin/wine"), "WINESERVER": str(R1 / "bin/wineserver"),
        "WINEDLLPATH": str(runtime / "lib/wine"),
        "DYLD_FALLBACK_LIBRARY_PATH": f"{runtime}/lib:{runtime}/lib/wine/x86_64-unix:/usr/lib",
        "WINEMSYNC": "1", "ROSETTA_ADVERTISE_AVX": "1", "WINEDEBUG": debug,
    })
    return result


def observer(prefix, capture, debug, label):
    with (capture / f"{label}.stdout").open("w") as out, (capture / f"{label}.trace").open("w") as err:
        subprocess.run([str(DIAG / "bin/wine"), str(PROBE)], env=environment(prefix, DIAG, debug),
                       stdout=out, stderr=err, timeout=20, check=True)
    return ((capture / f"{label}.stdout").read_text(), (capture / f"{label}.trace").read_text())


def main():
    capture = Path(tempfile.mkdtemp(prefix="gryph-diag1-attach-"))
    prefix = capture / "prefix"
    print(f"capture={capture}", flush=True)
    assert digest(R1 / "bin/wineserver") == digest(DIAG / "bin/wineserver"), "matching server binary"
    # This is the only Prepare call: r1, new prefix. Never Prepare with diag1.
    with (capture / "holder.log").open("w") as holder_log:
        process = subprocess.Popen([
            "direnv", "exec", ".", "go", "run", "./internal/wine/probe",
            "-prefix", str(prefix), "-backend", "vulkan", "-runtime", str(R1),
            "-wine-debug=-all", str(HOLDER), "--hold",
        ], cwd=LAUNCHER, stdout=holder_log, stderr=subprocess.STDOUT)
        holder_pid = None
        try:
            deadline = time.monotonic() + 180
            while time.monotonic() < deadline:
                text = (capture / "holder.log").read_text()
                ready = re.search(r"READY snapshot holder_pid=(\d+) holder_tid=(\d+) session=(\d+) wine_debug=-all", text)
                if ready:
                    holder_pid, holder_tid, session = map(int, ready.groups())
                    break
                assert process.poll() is None, "holder exited before ready; inspect holder.log"
                time.sleep(0.05)
            else:
                raise TimeoutError("holder readiness deadline; fixture has its own finite wait")
            print(f"ready holder_pid={holder_pid} holder_tid={holder_tid}", flush=True)
            before = checkpoint(prefix)
            profile = json.loads((prefix / "gryph-prefix.json").read_text())
            assert profile["runtimeId"] == R1.name and profile["ready"] and not profile.get("pendingRuntimeId")
            out, trace = observer(prefix, capture, "+timestamp,+pid,+tid,trace+sync", "probe-on")
            assert f"thread pid={holder_pid} tid={holder_tid}" in out, "inventory maps real holder IDs"
            assert f"mutant session={session} name=display_device_init present=yes current_count=0 owned_by_probe=0 abandoned=0" in out
            snapshots = re.findall(r"msync_query_mutex_obj snapshot obj=(\d+) owner_tid=(\d+) owner_tid_hex=([0-9a-f]+) count=(-?\d+) type=(\d+) fields_atomic_together=no basic_query_same_snapshot=no", trace)
            assert len(snapshots) == 1, f"one target snapshot, found {len(snapshots)}"
            obj, tid, tid_hex, count, mutex_type = snapshots[0]
            assert (int(tid), int(tid_hex, 16), int(count), int(mutex_type)) == (holder_tid, holder_tid, 1, 4)
            after_on = checkpoint(prefix)
            off_out, off_trace = observer(prefix, capture, "-all", "probe-off")
            assert f"thread pid={holder_pid} tid={holder_tid}" in off_out
            assert "current_count=0 owned_by_probe=0 abandoned=0" in off_out
            assert "msync_query_mutex_obj snapshot " not in off_trace
            after_off = checkpoint(prefix)
            assert before == after_on == after_off, "marker, update timestamp and persisted registry unchanged"
            (capture / "checkpoints.json").write_text(json.dumps({"before": before, "after_on": after_on, "after_off": after_off}, indent=2) + "\n")
            print(f"PASS snapshot obj={obj} owner_tid={tid} owner_pid={holder_pid}; probe-only TRACE; prefix checkpoints unchanged", flush=True)
        finally:
            if holder_pid is not None:
                with (capture / "release.log").open("w") as release_log:
                    subprocess.run([str(R1 / "bin/wine"), str(HOLDER), "--release", str(holder_pid)],
                                   env=environment(prefix, R1, "-all"), stdout=release_log,
                                   stderr=subprocess.STDOUT, timeout=20, check=True)
            process.wait(timeout=120)
        assert process.returncode == 0, "holder and isolated server exit naturally"
        log = (capture / "holder.log").read_text()
        assert "PASS holder released and exiting naturally" in log
        assert "msync_query_mutex_obj snapshot " not in log
        print("PASS holder TRACE disabled; release and natural server exit; no production prefix or activation", flush=True)
    print(f"evidence={capture}", flush=True)


if __name__ == "__main__":
    main()
