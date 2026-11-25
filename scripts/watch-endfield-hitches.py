#!/usr/bin/env python3
"""Attach-only, bounded Endfield hitch capture on macOS.

Run with build/launcher-research/venv/bin/python scripts/watch-endfield-hitches.py
run --output build/endfield-hitches. Stop with the same command's stop subcommand
and --output directory, or create OUTPUT/.stop. Remove .stop before rearming.
Stop never signals a stored PID.

Requires ijson, Xcode's xctrace/metalperftrace, and the compiled foreground helper
(scripts/hitch-foreground.m). No game launch, runtime changes, system per-frame
logging settings, or launchd jobs are performed. Time Profiler samples CPU time
and waiting stacks; it does not establish complete scheduler causality. Foreground
and startup gates do not identify every in-game loading/scene transition.

Trace timestamps can be rebased by xctrace. Use trigger.json wall-clock windows
and trace metadata when aligning captures; do not assume an absolute trace axis.
"""

import argparse
from collections import deque
import ctypes
from datetime import datetime
import fcntl
import json
import math
import os
from pathlib import Path
import plistlib
import selectors
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import uuid

import ijson


ROOT = Path(__file__).resolve().parents[1]
OPTIONS = {
    "Time Profiler": {
        "contextSwitchSampling": False,
        "highFrequencySampling": False,
        "recordKernelStacks": False,
        "recordWaitingThreads": True,
    },
    "Points of Interest": {"excludeOSLogs": True},
}
OWNER = "watch-endfield-hitches-v1"


def write_json(path, value):
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n")
    temporary.replace(path)


def identity(pid):
    result = subprocess.run(
        ["ps", "-p", str(pid), "-o", "lstart=", "-o", "comm="],
        capture_output=True, text=True, check=True,
    )
    return result.stdout.strip()


def targets():
    result = subprocess.run(
        ["ps", "-axo", "pid=,comm="], capture_output=True, text=True, check=True
    )
    found = []
    for line in result.stdout.splitlines():
        parts = line.strip().split(None, 1)
        if len(parts) == 2 and parts[1].replace("\\", "/").rsplit("/", 1)[-1] == "Endfield.exe":
            found.append(int(parts[0]))
    return found


def date_seconds(value):
    return datetime.fromisoformat(value.replace("Z", "+00:00")).timestamp()


def trace_clock(trace):
    """Read the observed Xcode 27 clock fields without inventing an epoch."""
    template = trace / "form.template"
    if not template.is_file():
        return {"status": "unavailable", "reason": "form.template missing"}
    with template.open("rb") as source:
        archive = plistlib.load(source)
    candidates = [entry for entry in archive.get("$objects", [])
                  if isinstance(entry, dict) and "_rawWindowStartTime" in entry and "_rawDuration" in entry]
    if len(candidates) != 1:
        return {"status": "unavailable", "reason": "clock dictionary is missing or ambiguous",
                "matching_dictionaries": len(candidates)}
    fields = ("_rawWindowStartTime", "_rawDuration", "_rawStartTime", "_rawEndTime")
    selected = {key: candidates[0][key] for key in fields if key in candidates[0]}
    if len(selected) != len(fields) or any(
            not isinstance(value, (int, float)) or not math.isfinite(value) for value in selected.values()):
        return {"status": "unavailable", "reason": "clock fields missing or not finite numbers"}
    return {"status": "available", "source": "form.template/$objects (Xcode 27 internal fields)", **selected}


class TracingNotification:
    """Darwin notification is independent of xctrace's localized log text."""

    def __init__(self):
        self.library = ctypes.CDLL("/usr/lib/libSystem.B.dylib")
        self.token = ctypes.c_int()
        self.name = "org.endfield.hitch-capture." + str(uuid.uuid4())
        for name in ("notify_register_check", "notify_check", "notify_cancel"):
            getattr(self.library, name).restype = ctypes.c_uint32
        self.library.notify_register_check.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_int)]
        self.library.notify_check.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
        self.library.notify_cancel.argtypes = [ctypes.c_int]
        result = self.library.notify_register_check(self.name.encode(), ctypes.byref(self.token))
        if result:
            raise RuntimeError(f"notify_register_check failed: {result}")
        self.changed()  # Registration itself can have a pending initial notification.

    def changed(self):
        changed = ctypes.c_int()
        result = self.library.notify_check(self.token, ctypes.byref(changed))
        if result:
            raise RuntimeError(f"notify_check failed: {result}")
        return bool(changed.value)

    def close(self):
        result = self.library.notify_cancel(self.token)
        if result:
            raise RuntimeError(f"notify_cancel failed: {result}")


class Watcher:
    def __init__(self, args):
        self.args = args
        self.output = args.output.resolve()
        self.output.mkdir(parents=True, exist_ok=True)
        self.lock = (self.output / ".lock").open("a+")
        try:
            fcntl.flock(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise RuntimeError(f"Another watcher owns {self.output}") from None
        self.session = Path(tempfile.mkdtemp(prefix="session-", dir=self.output))
        (self.session / ".owner").write_text(OWNER)
        self.event_file = (self.output / "events.jsonl").open("a", buffering=1)
        self.selector = selectors.DefaultSelector()
        self.children = []
        self.streams = {}
        self.frames = deque()
        self.foreground = deque()
        self.stopping = False
        self.reason = None
        self.pid = None
        self.target_identity = None
        self.recorder = None
        self.recorder_notification = None
        self.recorder_ready = None
        self.recorder_directory = None
        self.recording_started = None
        self.trigger = None
        self.capture_count = 0
        self.round_count = 0
        self.last_capture = -math.inf
        self.started = time.monotonic()
        self.attached = None
        self.last_target_check = 0
        self.last_status = 0
        self.last_size_check = 0
        self.size_bytes = 0
        self.state = "waiting_for_target"
        self.error = None
        self.latest_frame = None

    def event(self, kind, **details):
        value = {"timestamp": time.time(), "event": kind, "session": str(self.session), **details}
        self.event_file.write(json.dumps(value, ensure_ascii=False) + "\n")
        print(json.dumps(value, ensure_ascii=False), flush=True)

    def status(self):
        write_json(self.output / "status.json", {
            "owner": OWNER, "watcher_pid": os.getpid(), "target_pid": self.pid,
            "target_identity": self.target_identity, "state": self.state,
            "session": str(self.session), "timestamp": time.time(),
            "captures": self.capture_count, "max_captures": self.args.max_captures,
            "recording_ready": self.recorder_ready is not None,
            "owned_bytes": self.size_bytes, "latest_frame": self.latest_frame,
            "stop_reason": self.reason, "error": self.error,
        })

    def spawn(self, command, log, stream=None):
        handle = log.open("ab")
        try:
            process = subprocess.Popen(
                command, stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE if stream else handle, stderr=handle,
                start_new_session=True,
            )
        finally:
            handle.close()
        self.children.append(process)
        if stream:
            values = ijson.sendable_list()
            parser = ijson.items_coro(values, "", multiple_values=True, use_float=True)
            os.set_blocking(process.stdout.fileno(), False)
            self.selector.register(process.stdout, selectors.EVENT_READ, stream)
            self.streams[stream] = (process, parser, values)
        return process

    def stop_child(self, process):
        if process.poll() is not None:
            return process.returncode, False
        process.send_signal(signal.SIGINT)
        try:
            return process.wait(timeout=30), False
        except subprocess.TimeoutExpired:
            process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)
        return process.returncode, True

    def target_alive(self):
        result = subprocess.run(
            ["ps", "-p", str(self.pid), "-o", "lstart=", "-o", "comm="],
            capture_output=True, text=True,
        )
        if result.returncode not in (0, 1):
            raise RuntimeError(f"ps failed: {result.stderr.strip()}")
        return result.returncode == 0 and result.stdout.strip() == self.target_identity

    def attach(self, pid):
        self.target_identity = identity(pid)
        if not self.target_identity:
            raise RuntimeError(f"Target PID {pid} has exited")
        self.pid = pid
        self.attached = time.monotonic()
        write_json(self.session / "target.json", {"pid": pid, "identity": self.target_identity})
        self.event("target_attached", pid=pid, identity=self.target_identity,
                   startup_gate_seconds=self.args.warmup_seconds)
        if not self.args.include_background:
            helper = self.args.foreground_helper.resolve()
            if not helper.is_file() or not os.access(helper, os.X_OK):
                raise RuntimeError(f"Foreground helper is missing or not executable: {helper}")
            self.spawn([str(helper)], self.session / "foreground.log", "foreground")
        self.spawn(
            ["xcrun", "metalperftrace", "listen", "--json", "--pid", str(pid), "--interval", "1"],
            self.session / "metalperftrace-listen.log", "metrics",
        )
        self.state = "warming_up"

    def start_recorder(self):
        if not self.target_alive():
            raise RuntimeError("Target exited or changed identity before recorder attachment")
        self.round_count += 1
        self.recorder_directory = self.session / f"recording-{self.round_count:03d}"
        self.recorder_directory.mkdir()
        options = self.recorder_directory / "recording-options.json"
        write_json(options, OPTIONS)
        self.recorder_notification = TracingNotification()
        remaining = max(1, math.ceil(self.args.session_seconds - (time.monotonic() - self.attached)))
        command = [
            "xcrun", "xctrace", "record", "--template", "Time Profiler",
            "--recording-options", str(options), "--attach", str(self.pid),
            "--window", f"{self.args.window_seconds:g}s", "--time-limit", f"{remaining}s",
            "--notify-tracing-started", self.recorder_notification.name,
            "--output", str(self.recorder_directory / "capture.trace"),
        ]
        write_json(self.recorder_directory / "command.json", command)
        self.recorder = self.spawn(command, self.recorder_directory / "xctrace.log")
        self.recording_started = time.monotonic()
        self.recorder_ready = None
        self.state = "starting_recorder"
        self.event("recorder_starting", directory=str(self.recorder_directory), command=command)

    def end_recorder(self, preserve):
        if self.recorder is None:
            return
        code, forced = self.stop_child(self.recorder)
        self.recorder = None
        self.recorder_ready = None
        if self.recorder_notification is not None:
            self.recorder_notification.close()
            self.recorder_notification = None
        write_json(self.recorder_directory / "recorder-result.json", {"returncode": code, "forced": forced})
        trace = self.recorder_directory / "capture.trace"
        trace_present = trace.is_dir() and any(trace.iterdir())
        self.event("recorder_stopped", returncode=code, forced=forced,
                   trace_present=trace_present, preserved=preserve)
        # A generated directory alone is not proof that usable samples exist.
        if forced or code != 0:
            raise RuntimeError(f"xctrace failed (exit {code}, forced={forced}); retained {self.recorder_directory}")
        if preserve and not trace_present:
            raise RuntimeError(f"xctrace produced no nonempty trace: {trace}")
        if not preserve and trace.exists():
            shutil.rmtree(trace)

    def foreground_allows(self, start, end):
        if self.args.include_background:
            return True, "background_allowed_for_test"
        now = time.time()
        if not self.foreground or now - self.foreground[-1]["timestamp"] > 2.5:
            return False, "foreground_stale"
        boundary = min(start, now - 2)
        before = [entry for entry in self.foreground if entry["timestamp"] <= boundary]
        if not before or boundary - before[-1]["timestamp"] > 1.5:
            return False, "foreground_history_incomplete"
        history = [before[-1]] + [entry for entry in self.foreground if entry["timestamp"] > boundary]
        if history[-1]["timestamp"] < end - 1.5:
            return False, "foreground_history_incomplete"
        if any(entry["pid"] != self.pid for entry in history):
            return False, "background_or_recent_app_switch"
        if any(right["timestamp"] - left["timestamp"] > 2.5 for left, right in zip(history, history[1:])):
            return False, "foreground_history_gap"
        return True, "foreground_stable"

    def on_foreground(self, value):
        stamp = float(value["timestamp"])
        pid = int(value["pid"])
        if self.foreground and stamp < self.foreground[-1]["timestamp"]:
            raise RuntimeError("Foreground helper timestamps moved backwards")
        if not self.foreground or pid != self.foreground[-1]["pid"]:
            self.event("foreground_changed", foreground_pid=pid, target_is_foreground=pid == self.pid,
                       bundle_id=value.get("bundle_id"))
        self.foreground.append({"timestamp": stamp, "pid": pid, "bundle_id": value.get("bundle_id")})
        while self.foreground and self.foreground[0]["timestamp"] < stamp - 30:
            self.foreground.popleft()

    def on_metrics(self, value):
        if value.get("PID") != self.pid:
            self.event("metric_ignored", reason="different_pid", observed_pid=value.get("PID"))
            return
        candidates = []
        for index, layer in enumerate(value.get("Layers", [])):
            stats = layer.get("Performance Stats", {})
            intervals = stats.get("Frame-On-Glass Interval Stats", {})
            count = intervals.get("Count", 0)
            if count <= 0 or "Start Date" not in stats or "End Date" not in stats:
                continue
            config = layer.get("Configuration", {})
            area = config.get("Width (pixels)", 0) * config.get("Height (pixels)", 0)
            candidates.append((area, count, index, stats, intervals))
        if not candidates:
            self.latest_frame = {"received": time.time(), "reason": "no_presented_interval_with_dates"}
            return
        area, count, index, stats, intervals = max(candidates, key=lambda item: item[:2])
        start, end = date_seconds(stats["Start Date"]), date_seconds(stats["End Date"])
        maximum = float(intervals["Max (ms)"])
        if not all(math.isfinite(item) for item in (start, end, maximum)) or end < start:
            raise RuntimeError("Invalid Metal interval dates or maximum")
        allowed, reason = self.foreground_allows(start, end)
        now = time.monotonic()
        if self.trigger is not None:
            reason = "capture_in_progress"
        elif now - self.attached < self.args.warmup_seconds:
            reason = "startup_warmup"
        elif now - self.last_capture < self.args.cooldown_seconds:
            reason = "capture_cooldown"
        elif self.recorder_ready is None:
            reason = "recorder_not_ready"
        elif now - self.recorder_ready < self.args.window_seconds:
            reason = "rolling_window_not_filled"
        elif start < time.time() - (now - self.recorder_ready):
            reason = "sample_predates_recorder"
        elif time.time() - end > 5 or end > time.time() + 2:
            reason = "metric_window_stale_or_future"
        elif maximum < self.args.threshold_ms:
            reason = "below_threshold"
        elif allowed:
            reason = "trigger"
        summary = {
            "received": time.time(), "start": start, "end": end, "max_ms": maximum,
            "average_ms": intervals.get("Average (ms)"), "count": count,
            "layer_index": index, "layer_area_pixels": area, "reason": reason,
        }
        self.latest_frame = summary
        self.frames.append(summary)
        while self.frames and self.frames[0]["received"] < time.time() - 20:
            self.frames.popleft()
        if maximum >= self.args.threshold_ms:
            self.event("hitch_candidate", **summary)
        if reason == "trigger":
            self.trigger = {"detected_at": time.time(), "sample": summary,
                            "post_deadline_monotonic": now + self.args.post_seconds}
            self.state = "capturing_post_window"
            self.event("hitch_triggered", **summary)
            write_json(self.recorder_directory / "trigger.json", self.trigger_metadata())

    def trigger_metadata(self):
        return {
            **self.trigger, "target_pid": self.pid, "target_identity": self.target_identity,
            "threshold_ms": self.args.threshold_ms, "rolling_window_seconds": self.args.window_seconds,
            "collect_start": self.trigger["sample"]["end"] - self.args.window_seconds,
            "collect_end": self.trigger["sample"]["end"] + self.args.post_seconds,
            "include_background": self.args.include_background,
            "trace_clock": {"status": "unavailable", "reason": "recorder not finalized"},
            "limitations": ["CPU time and waiting stack samples; not full scheduling causality",
                            "Trace axis may be rebased; align using trace metadata",
                            "Startup and foreground gates do not exclude every loading or scene transition"],
        }

    def finish_capture(self):
        metadata = self.trigger_metadata()
        write_json(self.recorder_directory / "recent-frames.json", list(self.frames))
        write_json(self.recorder_directory / "recent-foreground.json", list(self.foreground))
        self.end_recorder(preserve=True)
        metadata["trace_clock"] = trace_clock(self.recorder_directory / "capture.trace")
        metadata["artifact_status"] = "recorded_pending_metal_collection"
        write_json(self.recorder_directory / "trigger.json", metadata)
        collection = self.recorder_directory / "metal-metrics"
        command = ["xcrun", "metalperftrace", "collect", "--json",
                   "--start", f"@{metadata['collect_start']:.6f}",
                   "--end", f"@{metadata['collect_end']:.6f}", str(collection)]
        collector = self.spawn(command, self.recorder_directory / "metalperftrace-collect.log")
        try:
            code = collector.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.stop_child(collector)
            raise RuntimeError("metalperftrace collect timed out; capture material retained") from None
        write_json(self.recorder_directory / "collector-result.json", {"returncode": code})
        if code != 0 or not collection.is_dir() or not any(collection.iterdir()):
            raise RuntimeError(f"metalperftrace collect failed or produced no files (exit {code})")
        metadata["artifact_status"] = "recorded_pending_sample_validation"
        metadata["collection_finished_at"] = time.time()
        write_json(self.recorder_directory / "trigger.json", metadata)
        self.capture_count += 1
        self.last_capture = time.monotonic()
        self.trigger = None
        self.state = "cooldown"
        self.event("capture_saved_pending_validation", directory=str(self.recorder_directory),
                   captures=self.capture_count)

    def owned_size(self):
        total = 0
        for name in ("status.json", "events.jsonl", "watcher.json"):
            try:
                total += (self.output / name).stat().st_size
            except FileNotFoundError:
                # status.json is replaced atomically while size accounting runs.
                pass
        for directory in self.output.glob("session-*"):
            marker = directory / ".owner"
            if directory.is_symlink() or not marker.is_file() or marker.read_text() != OWNER:
                continue
            for base, directories, files in os.walk(directory, followlinks=False):
                directories[:] = [name for name in directories if not (Path(base) / name).is_symlink()]
                for name in files:
                    path = Path(base) / name
                    if not path.is_symlink():
                        try:
                            total += path.stat().st_size
                        except FileNotFoundError:
                            # xctrace may rename/remove its own live temporary files.
                            pass
        return total

    def read_streams(self):
        for key, _ in self.selector.select(timeout=0.25):
            stream = key.data
            process, parser, values = self.streams[stream]
            data = os.read(key.fileobj.fileno(), 65536)
            if not data:
                self.selector.unregister(key.fileobj)
                parser.close()
                if not self.stopping:
                    raise RuntimeError(f"{stream} stream ended unexpectedly (exit {process.poll()}); see logs")
                continue
            parser.send(data)
            for value in values:
                if stream == "foreground":
                    self.on_foreground(value)
                else:
                    self.on_metrics(value)
            del values[:]

    def run(self):
        try:
            self.event("watcher_started", options=vars(self.args) | {
                "output": str(self.args.output), "foreground_helper": str(self.args.foreground_helper)})
            write_json(self.output / "watcher.json", {"pid": os.getpid(), "session": str(self.session),
                                                      "stop_file": str(self.output / ".stop")})
            if (self.output / ".stop").exists():
                raise RuntimeError("Existing .stop request: remove it before rearming")
            while not self.stopping:
                now = time.monotonic()
                if (self.output / ".stop").exists():
                    self.reason = "stop_file"
                    break
                if self.pid is None:
                    if now - self.started >= self.args.wait_seconds:
                        self.reason = "target_wait_limit"
                        break
                    if now - self.last_target_check >= 1:
                        self.last_target_check = now
                        found = [self.args.pid] if self.args.pid else targets()
                        if len(found) > 1:
                            raise RuntimeError(f"Multiple Endfield.exe processes: {found}; select --pid explicitly")
                        if found:
                            self.attach(found[0])
                else:
                    if now - self.last_target_check >= 1:
                        self.last_target_check = now
                        if not self.target_alive():
                            self.reason = "target_exited_or_identity_changed"
                            self.event("target_exited", pid=self.pid)
                            break
                    if now - self.attached >= self.args.session_seconds:
                        self.reason = "attached_session_limit"
                        break
                    if self.capture_count >= self.args.max_captures:
                        self.reason = "capture_count_limit"
                        break
                    if self.recorder is None and now - self.last_capture >= self.args.cooldown_seconds:
                        self.start_recorder()
                    if self.recorder is not None:
                        if self.recorder.poll() is not None:
                            if not self.target_alive():
                                self.reason = "target_exited_or_identity_changed"
                                self.event("target_exited", pid=self.pid)
                                break
                            raise RuntimeError(f"xctrace exited unexpectedly ({self.recorder.returncode}); see xctrace.log")
                        if self.recorder_ready is None:
                            if self.recorder_notification.changed():
                                self.recorder_ready = time.monotonic()
                                self.state = "warming_up" if now - self.attached < self.args.warmup_seconds else "filling_window"
                                self.event("recorder_ready", window_seconds=self.args.window_seconds)
                            elif now - self.recording_started > self.args.start_timeout_seconds:
                                raise RuntimeError("xctrace did not notify tracing started before timeout")
                        elif now - self.recorder_ready >= self.args.window_seconds and now - self.attached >= self.args.warmup_seconds and self.trigger is None:
                            self.state = "armed"
                    self.read_streams()
                    if self.trigger and time.monotonic() >= self.trigger["post_deadline_monotonic"]:
                        self.finish_capture()
                if now - self.last_size_check >= 2:
                    self.last_size_check = now
                    self.size_bytes = self.owned_size()
                    if self.size_bytes >= self.args.max_bytes:
                        self.reason = "owned_artifact_size_limit"
                        self.event("artifact_size_limit", bytes=self.size_bytes, limit=self.args.max_bytes)
                        break
                if now - self.last_status >= 1:
                    self.last_status = now
                    self.status()
                if self.pid is None:
                    time.sleep(0.25)
            self.reason = self.reason or "signal"
        except Exception as error:
            self.error = str(error)
            self.reason = "error"
            self.event("error", message=self.error)
        finally:
            self.stopping = True
            # Interrupted trigger traces are retained and explicitly marked incomplete.
            try:
                if self.trigger is not None:
                    metadata = self.trigger_metadata()
                    metadata["artifact_status"] = "interrupted_incomplete"
                    write_json(self.recorder_directory / "trigger.json", metadata)
                    write_json(self.recorder_directory / "recent-frames.json", list(self.frames))
                    write_json(self.recorder_directory / "recent-foreground.json", list(self.foreground))
                if self.recorder is not None:
                    self.end_recorder(preserve=self.error is not None or self.trigger is not None)
                if self.trigger is not None:
                    metadata["trace_clock"] = trace_clock(self.recorder_directory / "capture.trace")
                    write_json(self.recorder_directory / "trigger.json", metadata)
            except Exception as error:
                self.error = f"{self.error + '; ' if self.error else ''}{error}"
                self.event("cleanup_error", message=str(error))
            for process in self.children:
                if process.poll() is None:
                    code, forced = self.stop_child(process)
                    if forced or code not in (0, -signal.SIGINT):
                        self.error = f"{self.error + '; ' if self.error else ''}child cleanup failed: {process.args!r} (exit {code}, forced={forced})"
                        self.event("child_cleanup_error", command=process.args, returncode=code, forced=forced)
            self.selector.close()
            self.state = "failed" if self.error else "stopped"
            self.size_bytes = self.owned_size()
            self.status()
            self.event("watcher_stopped", reason=self.reason, error=self.error,
                       captures=self.capture_count, owned_bytes=self.size_bytes)
            self.event_file.close()
            self.lock.close()
        return 1 if self.error else 0


def positive(value):
    number = float(value)
    if not math.isfinite(number) or number <= 0:
        raise argparse.ArgumentTypeError("must be a finite positive number")
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("run", "stop"), nargs="?", default="run")
    parser.add_argument("--output", type=Path, default=ROOT / "build/endfield-hitches")
    parser.add_argument("--pid", type=int, help="attach to this existing PID (also permits a real validation probe)")
    parser.add_argument("--foreground-helper", type=Path, default=ROOT / "build/hitch-capture-validation/hitch-foreground")
    parser.add_argument("--include-background", action="store_true", help="TEST ONLY: bypass foreground gating")
    parser.add_argument("--threshold-ms", type=positive, default=80)
    parser.add_argument("--warmup-seconds", type=positive, default=90)
    parser.add_argument("--wait-seconds", type=positive, default=7200)
    parser.add_argument("--session-seconds", type=positive, default=1800)
    parser.add_argument("--window-seconds", type=positive, default=12)
    parser.add_argument("--post-seconds", type=positive, default=2)
    parser.add_argument("--cooldown-seconds", type=positive, default=90)
    parser.add_argument("--start-timeout-seconds", type=positive, default=45)
    parser.add_argument("--max-captures", type=int, choices=range(1, 4), default=3)
    parser.add_argument("--max-bytes", type=int, default=1024 ** 3)
    args = parser.parse_args()
    if args.command == "stop":
        if not args.output.is_dir():
            parser.error("output directory does not exist")
        (args.output / ".stop").touch()
        print(f"Stop requested via {args.output.resolve() / '.stop'}; no PID was signalled.")
        return 0
    if args.pid is not None and args.pid <= 0:
        parser.error("--pid must be positive")
    if args.wait_seconds > 7200 or args.session_seconds > 1800 or args.max_bytes > 1024 ** 3 or args.max_bytes <= 0:
        parser.error("limits: wait <= 7200s, session <= 1800s, 0 < max-bytes <= 1GiB")
    watcher = Watcher(args)

    def stop(signum, _frame):
        watcher.stopping = True
        watcher.reason = f"signal_{signum}"

    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGTERM, stop)
    return watcher.run()


if __name__ == "__main__":
    sys.exit(main())
