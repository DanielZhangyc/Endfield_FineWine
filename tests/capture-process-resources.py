#!/usr/bin/env python3
"""Read macOS process CPU/memory/I/O and system GPU metrics once per second.

Usage: capture-process-resources.py PID_OR_self SECONDS OUTPUT.json
The initial sample plus SECONDS intervals produce SECONDS + 1 samples. This
does not sample stacks, signal processes, or launch/stop Wine or games.
Process CPU includes only the selected PID, not its children. AGX counters
are system-wide; GPU memory and process footprint must not be added.
"""

import argparse
import ctypes
import datetime
import json
import os
from pathlib import Path
import plistlib
import statistics
import subprocess
import sys
import time


# Xcode macOS SDK sys/resource.h:236, RUSAGE_INFO_V2. Do not use the changing
# RUSAGE_INFO_CURRENT value with this fixed-size buffer.
class RUsageInfoV2(ctypes.Structure):
    _fields_ = [("ri_uuid", ctypes.c_uint8 * 16)] + [
        (name, ctypes.c_uint64) for name in (
            "ri_user_time", "ri_system_time", "ri_pkg_idle_wkups",
            "ri_interrupt_wkups", "ri_pageins", "ri_wired_size",
            "ri_resident_size", "ri_phys_footprint", "ri_proc_start_abstime",
            "ri_proc_exit_abstime", "ri_child_user_time", "ri_child_system_time",
            "ri_child_pkg_idle_wkups", "ri_child_interrupt_wkups", "ri_child_pageins",
            "ri_child_elapsed_abstime", "ri_diskio_bytesread", "ri_diskio_byteswritten")]


class MachTimebaseInfo(ctypes.Structure):
    _fields_ = [("numer", ctypes.c_uint32), ("denom", ctypes.c_uint32)]


# Xcode macOS SDK sys/sysctl.h:539, struct xsw_usage; boolean_t is int.
class SwapUsage(ctypes.Structure):
    _fields_ = [("total", ctypes.c_uint64), ("available", ctypes.c_uint64),
                ("used", ctypes.c_uint64), ("page_size", ctypes.c_uint32),
                ("encrypted", ctypes.c_int32)]


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="microseconds")


def describe_range(values):
    return {"min": min(values), "max": max(values), "mean": statistics.fmean(values)}


class NativeReader:
    def __init__(self):
        if sys.platform != "darwin":
            raise RuntimeError("This collector requires macOS")
        expected = {"ri_user_time": 16, "ri_system_time": 24,
                    "ri_phys_footprint": 72, "ri_proc_start_abstime": 80,
                    "ri_diskio_bytesread": 144, "ri_diskio_byteswritten": 152}
        if ctypes.sizeof(RUsageInfoV2) != 160 or any(
                getattr(RUsageInfoV2, field).offset != offset for field, offset in expected.items()):
            raise RuntimeError("Unexpected ctypes rusage_info_v2 ABI layout")
        if ctypes.sizeof(SwapUsage) != 32:
            raise RuntimeError("Unexpected ctypes xsw_usage ABI layout")
        self.libproc = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True)
        self.system = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)
        self.libproc.proc_pid_rusage.argtypes = [ctypes.c_int, ctypes.c_int,
                                               ctypes.POINTER(ctypes.c_void_p)]
        self.libproc.proc_pid_rusage.restype = ctypes.c_int
        self.system.mach_timebase_info.argtypes = [ctypes.POINTER(MachTimebaseInfo)]
        self.system.mach_timebase_info.restype = ctypes.c_int
        self.system.sysctlbyname.argtypes = [ctypes.c_char_p, ctypes.c_void_p,
                                            ctypes.POINTER(ctypes.c_size_t),
                                            ctypes.c_void_p, ctypes.c_size_t]
        self.system.sysctlbyname.restype = ctypes.c_int
        self.timebase = MachTimebaseInfo()
        result = self.system.mach_timebase_info(ctypes.byref(self.timebase))
        if result != 0 or self.timebase.denom == 0:
            raise RuntimeError(f"mach_timebase_info failed: {result}")

    def nanoseconds(self, ticks):
        # XNU fill_task_rusage() copies task_power_info's Mach-time counters.
        # On Apple Silicon the timebase is not necessarily one nanosecond.
        return ticks * self.timebase.numer // self.timebase.denom

    def process(self, pid):
        usage = RUsageInfoV2()
        started = time.monotonic_ns()
        result = self.libproc.proc_pid_rusage(
            pid, 2, ctypes.cast(ctypes.byref(usage), ctypes.POINTER(ctypes.c_void_p)))
        ended = time.monotonic_ns()
        if result != 0:
            error = ctypes.get_errno()
            raise OSError(error, os.strerror(error), f"proc_pid_rusage({pid})")
        if usage.ri_proc_exit_abstime:
            raise RuntimeError(f"Target PID {pid} has exited")
        return {"utc": utc_now(), "monotonic_ns": (started + ended) // 2,
                "read_duration_ns": ended - started,
                "process_start_mach_ticks": usage.ri_proc_start_abstime,
                "cpu_user_mach_ticks": usage.ri_user_time,
                "cpu_system_mach_ticks": usage.ri_system_time,
                "cpu_user_ns": self.nanoseconds(usage.ri_user_time),
                "cpu_system_ns": self.nanoseconds(usage.ri_system_time),
                "physical_footprint_bytes": usage.ri_phys_footprint,
                "resident_size_bytes": usage.ri_resident_size,
                "wired_size_bytes": usage.ri_wired_size,
                "pageins": usage.ri_pageins,
                "disk_read_bytes": usage.ri_diskio_bytesread,
                "disk_written_bytes": usage.ri_diskio_byteswritten}

    def swap(self):
        usage = SwapUsage()
        size = ctypes.c_size_t(ctypes.sizeof(usage))
        if self.system.sysctlbyname(b"vm.swapusage", ctypes.byref(usage),
                                    ctypes.byref(size), None, 0) != 0:
            error = ctypes.get_errno()
            raise OSError(error, os.strerror(error), "sysctlbyname(vm.swapusage)")
        if size.value != ctypes.sizeof(usage):
            raise RuntimeError("sysctl vm.swapusage returned an unexpected buffer size")
        return {"utc": utc_now(), "monotonic_ns": time.monotonic_ns(),
                "total_bytes": usage.total, "available_bytes": usage.available,
                "used_bytes": usage.used, "page_size_bytes": usage.page_size,
                "encrypted": bool(usage.encrypted)}


def read_gpu():
    started = time.monotonic_ns()
    raw = subprocess.check_output(["/usr/sbin/ioreg", "-a", "-r", "-d1", "-c", "AGXAccelerator"],
                                  timeout=10)
    entries = plistlib.loads(raw)
    devices = []
    for entry in entries:
        stats = entry["PerformanceStatistics"]
        if "Device Utilization %" not in stats or "In use system memory" not in stats:
            raise RuntimeError("AGXAccelerator lacks required utilization/memory counters")
        devices.append({"name": entry["IORegistryEntryName"],
                        "registry_id": entry["IORegistryEntryID"],
                        "performance_statistics": stats})
    if not devices:
        raise RuntimeError("No AGXAccelerator system GPU counters were returned")
    return {"utc": utc_now(), "monotonic_start_ns": started,
            "monotonic_end_ns": time.monotonic_ns(), "devices": devices}


def add_cpu_delta(previous, current):
    if previous["process_start_mach_ticks"] != current["process_start_mach_ticks"]:
        raise RuntimeError("Target PID was reused during collection")
    wall = current["monotonic_ns"] - previous["monotonic_ns"]
    user = current["cpu_user_ns"] - previous["cpu_user_ns"]
    system = current["cpu_system_ns"] - previous["cpu_system_ns"]
    if wall <= 0 or user < 0 or system < 0:
        raise RuntimeError("Non-monotonic process CPU counters or sampling clock")
    current.update(wall_delta_ns=wall, cpu_user_delta_ns=user, cpu_system_delta_ns=system,
                   cpu_percent=100 * (user + system) / wall)
    for field in ("pageins", "disk_read_bytes", "disk_written_bytes"):
        delta = current[field] - previous[field]
        if delta < 0:
            raise RuntimeError(f"Non-monotonic process {field} counter")
        current[field + "_delta"] = delta


def summarize(samples):
    first, last = samples[0]["process"], samples[-1]["process"]
    duration = last["monotonic_ns"] - first["monotonic_ns"]
    user = last["cpu_user_ns"] - first["cpu_user_ns"]
    system = last["cpu_system_ns"] - first["cpu_system_ns"]
    gpu = {}
    for sample in samples:
        for device in sample["system_gpu"]["devices"]:
            key = str(device["registry_id"])
            group = gpu.setdefault(key, {"name": device["name"], "values": {}})
            for field, value in device["performance_statistics"].items():
                if isinstance(value, (int, float)):
                    group["values"].setdefault(field, []).append(value)
    return {"duration_seconds": duration / 1e9, "cpu_user_delta_ns": user,
            "cpu_system_delta_ns": system, "cpu_percent_time_weighted": 100 * (user + system) / duration,
            "cpu_percent_intervals": describe_range([s["process"]["cpu_percent"] for s in samples[1:]]),
            "physical_footprint_bytes": describe_range([s["process"]["physical_footprint_bytes"] for s in samples]),
            "resident_size_bytes": describe_range([s["process"]["resident_size_bytes"] for s in samples]),
            "io_deltas": {field: last[field] - first[field]
                          for field in ("pageins", "disk_read_bytes", "disk_written_bytes")},
            "system_gpu": {key: {"name": group["name"], "counters": {
                field: describe_range(values) for field, values in group["values"].items()}}
                for key, group in gpu.items()}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pid", help="macOS PID, or self for this collector")
    parser.add_argument("seconds", type=int, help="positive number of one-second intervals")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    pid = os.getpid() if args.pid == "self" else int(args.pid)
    if pid <= 0 or args.seconds <= 0:
        parser.error("PID and seconds must be positive")
    if args.output.exists():
        parser.error("output already exists; choose a new capture path")
    native = NativeReader()
    swap_before = native.swap()
    samples = []
    scheduled = time.monotonic_ns()
    for index in range(args.seconds + 1):
        delay = scheduled - time.monotonic_ns()
        if delay > 0:
            time.sleep(delay / 1e9)
        process = native.process(pid)
        if samples:
            add_cpu_delta(samples[-1]["process"], process)
        else:
            process["cpu_percent"] = None
        samples.append({"index": index, "scheduled_monotonic_ns": scheduled,
                        "process": process, "system_gpu": read_gpu()})
        # If the GPU read overruns, do not issue a burst of catch-up samples.
        scheduled = max(scheduled + 1_000_000_000, time.monotonic_ns())
    swap_after = native.swap()
    result = {"schema": 2, "pid": pid, "collector_pid": os.getpid(),
              "requested_seconds": args.seconds, "sample_count": len(samples),
              "cpu_percent_definition": "100 percent = one CPU core; delta process CPU nanoseconds / monotonic wall nanoseconds",
              "cpu_time_source": "proc_pid_rusage RUSAGE_INFO_V2 Mach ticks converted with mach_timebase_info",
              "mach_timebase": {"numer": native.timebase.numer, "denom": native.timebase.denom},
              "rusage_info_v2_size": ctypes.sizeof(RUsageInfoV2),
              "rusage_layout_reference": "macOS SDK sys/resource.h rusage_info_v2: size=160, user=16, system=24, footprint=72, start=80, disk_read=144, disk_written=152",
              "sample_interval_seconds": 1,
              "gpu_scope": "System-wide AGXAccelerator counters, not attributed to the target process",
              "gpu_summary_definition": "Min/max and arithmetic mean of sampled driver counters; not per-process utilization",
              "memory_scope": "Process footprint and system GPU memory can overlap in unified memory; do not add them",
              "io_scope": "Kernel-accounted disk bytes and page-ins for this PID only; cached reads, child processes, and Wine or compiler services are not a complete scene-loading I/O trace",
              "sampling_scope": "No stacks, signals, process mutation, or game launch; ioreg child overhead is not charged to target CPU",
              "swap_before": swap_before, "swap_after": swap_after,
              "swap_used_delta_bytes": swap_after["used_bytes"] - swap_before["used_bytes"],
              "samples": samples, "summary": summarize(samples)}
    with args.output.open("x") as stream:
        json.dump(result, stream, indent=2)
        stream.write("\n")
    print(json.dumps({"output": str(args.output), "pid": pid, "summary": result["summary"]}, indent=2))


if __name__ == "__main__":
    main()
