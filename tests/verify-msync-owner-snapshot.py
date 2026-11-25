#!/usr/bin/env python3
"""Verify owner TRACE snapshots against real holder reports in a probe log."""

import argparse
from pathlib import Path
import re


def verify(path, trace):
    content = path.read_text()
    expected = re.compile(r"EXPECT snapshot phase=(\w+) owner_tid=(\d+) count=(\d+) type=(\d+) "
                          r"query_pid=(\d+) query_tid=(\d+)")
    observed = re.compile(r"msync_query_mutex_obj snapshot obj=(\d+) owner_tid=(\d+) "
                          r"owner_tid_hex=([0-9a-f]{8}) count=(-?\d+) type=(\d+) "
                          r"fields_atomic_together=no basic_query_same_snapshot=no")
    holder = re.search(r"HOLDER snapshot owner_pid=(\d+) owner_tid=(\d+) controller_pid=(\d+)", content)
    if not holder or holder[1] == holder[3]:
        raise ValueError("Missing real cross-process holder identity")
    if "FAIL " in content or "PASS snapshot cross_process_mutex phases=10 basic_queries_read_only=yes" not in content:
        raise ValueError("The Windows API checks did not finish successfully")
    matches = list(expected.finditer(content))
    phases = [match[1] for match in matches]
    required = ["unowned", "held", "held_repeat", "recursive", "released_once", "released_all",
                "before_owner_exit", "owner_exited", "new_owner", "final_unowned"]
    if phases != required:
        raise ValueError(f"Unexpected query phases: {phases}")
    if not trace and "msync_query_mutex_obj snapshot " in content:
        raise ValueError("TRACE disabled but an owner snapshot was emitted")
    indices = set()
    for match in matches:
        end = content.find(f"PASS snapshot phase={match[1]} ", match.end())
        if end < 0:
            raise ValueError(f"Missing BasicInformation validation for {match[1]}")
        rows = list(observed.finditer(content, match.end(), end))
        if len(rows) != int(trace):
            raise ValueError(f"Phase {match[1]} has {len(rows)} owner TRACE snapshots")
        if match[1] in {"held", "held_repeat", "recursive", "released_once", "before_owner_exit"}:
            if match[2] != holder[2]:
                raise ValueError("Expected owner differs from the real child's reported TID")
        if trace:
            row = rows[0]
            if (int(row[2]), int(row[3], 16), int(row[4]), int(row[5])) != (
                    int(match[2]), int(match[2]), int(match[3]), int(match[4])):
                raise ValueError(f"Owner/count/type mismatch for {match[1]}")
            indices.add(row[1])
    if trace and len(indices) != 1:
        raise ValueError("The named test mutex changed shared-object identity during the test")
    print(f"PASS snapshot trace={'on' if trace else 'off'} phases=10 "
          f"holder_windows_pid={holder[1]} holder_windows_tid={holder[2]} "
          f"atomic_snapshot=no log={path}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--trace", choices=("on", "off"), required=True)
    args = parser.parse_args()
    verify(args.log, args.trace == "on")


if __name__ == "__main__":
    main()
