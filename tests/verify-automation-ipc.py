#!/usr/bin/env python3
"""End-to-end verification (T1-T6 + runtime-smoke) for winemac.drv automation IPC (patch 0013)."""

import argparse
import json
import os
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parent


class ProbeProc:
    def __init__(self, wine, wineserver, prefix, exe_path, env_extra=None, args=None, rt_lib=None):
        env = os.environ.copy()
        env["WINEPREFIX"] = str(prefix)
        env["WINESERVER"] = str(wineserver)
        env["WINEMSYNC"] = "1"
        env["WINEDEBUG"] = "-all"
        if rt_lib is not None:
            env["DYLD_FALLBACK_LIBRARY_PATH"] = str(rt_lib)
        env.pop("FINEWINE_AUTOMATION_DIR", None)
        env.pop("FINEWINE_AUTOMATION_EXES", None)
        if env_extra:
            env.update(env_extra)
        cmd = [str(wine), str(exe_path)] + (args or [])
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            text=True,
            bufsize=1,
        )
        self.events = []
        self.lock = threading.Lock()
        self.cond = threading.Condition(self.lock)
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def _read_loop(self):
        for line in self.proc.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                ev = json.loads(line)
            except Exception:
                ev = {"event": "raw_line", "text": line}
            with self.cond:
                self.events.append(ev)
                self.cond.notify_all()

    def wait_for(self, pred, timeout=15.0, start_idx=0):
        deadline = time.monotonic() + timeout
        with self.cond:
            idx = start_idx
            while True:
                while idx < len(self.events):
                    ev = self.events[idx]
                    idx += 1
                    if pred(ev):
                        return ev, idx
                rem = deadline - time.monotonic()
                if rem <= 0:
                    raise TimeoutError(
                        f"Timed out waiting for event (seen {len(self.events)} events: {self.events[-10:]})"
                    )
                self.cond.wait(timeout=rem)

    def event_count(self):
        with self.lock:
            return len(self.events)

    def send_cmd(self, cmd):
        self.proc.stdin.write(cmd + "\n")
        self.proc.stdin.flush()

    def query_state(self):
        idx = self.event_count()
        self.send_cmd("QUERY")
        ev, _ = self.wait_for(lambda e: e.get("event") == "state", start_idx=idx)
        return ev

    def quit(self):
        try:
            self.send_cmd("QUIT")
        except Exception:
            pass
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()


class UdsClient:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(5.0)
        self.sock.connect(str(path))
        self.f = self.sock.makefile("r", encoding="utf-8")

    def req(self, obj):
        self.sock.sendall((json.dumps(obj) + "\n").encode("utf-8"))
        line = self.f.readline()
        if not line:
            raise RuntimeError("EOF from UDS")
        return json.loads(line)

    def send_only(self, obj):
        self.sock.sendall((json.dumps(obj) + "\n").encode("utf-8"))

    def read_resp(self):
        line = self.f.readline()
        if not line:
            raise RuntimeError("EOF from UDS")
        return json.loads(line)

    def close(self):
        try:
            self.f.close()
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass


def run_wine_simple(wine, wineserver, prefix, args, env_extra=None, rt_lib=None):
    env = os.environ.copy()
    env["WINEPREFIX"] = str(prefix)
    env["WINESERVER"] = str(wineserver)
    env["WINEMSYNC"] = "1"
    env["WINEDEBUG"] = "-all"
    if rt_lib is not None:
        env["DYLD_FALLBACK_LIBRARY_PATH"] = str(rt_lib)
    env.pop("FINEWINE_AUTOMATION_DIR", None)
    env.pop("FINEWINE_AUTOMATION_EXES", None)
    if env_extra:
        env.update(env_extra)
    return subprocess.run([str(wine)] + args, env=env, capture_output=True, text=True, timeout=60)


def compile_helper(work_dir):
    src = work_dir / "macos_helper.m"
    out_bin = work_dir / "macos_helper"
    src.write_text(r'''
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc >= 2 && strcmp(argv[1], "cursor") == 0) {
            CGEventRef ev = CGEventCreate(NULL);
            CGPoint p = CGEventGetLocation(ev);
            CFRelease(ev);
            printf("%.1f,%.1f\n", p.x, p.y);
            return 0;
        }
        if (argc >= 2 && strcmp(argv[1], "frontmost") == 0) {
            NSRunningApplication *app = [[NSWorkspace sharedWorkspace] frontmostApplication];
            printf("%d|%s\n", (int)app.processIdentifier, [app.localizedName UTF8String] ?: "");
            return 0;
        }
        if (argc >= 5 && strcmp(argv[1], "post_phys") == 0) {
            pid_t pid = (pid_t)atoi(argv[2]);
            double x = atof(argv[3]);
            double y = atof(argv[4]);
            CGEventRef e1 = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseDown, CGPointMake(x, y), kCGMouseButtonLeft);
            CGEventRef e2 = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseUp, CGPointMake(x, y), kCGMouseButtonLeft);
            CGEventRef k1 = CGEventCreateKeyboardEvent(NULL, 13, true);  // 'w'
            CGEventRef k2 = CGEventCreateKeyboardEvent(NULL, 13, false);
            CGEventPostToPid(pid, e1);
            usleep(20000);
            CGEventPostToPid(pid, e2);
            CGEventPostToPid(pid, k1);
            usleep(20000);
            CGEventPostToPid(pid, k2);
            CFRelease(e1); CFRelease(e2); CFRelease(k1); CFRelease(k2);
            return 0;
        }
    }
    return 1;
}
''')
    subprocess.run(
        ["clang", "-fobjc-arc", str(src), "-framework", "Cocoa", "-framework", "ApplicationServices", "-o", str(out_bin)],
        check=True,
    )
    return out_bin


def compile_occluder(work_dir):
    src = work_dir / "occluder.m"
    out_bin = work_dir / "occluder_app"
    src.write_text(r'''
#import <Cocoa/Cocoa.h>
#include <stdio.h>
#include <unistd.h>

@interface OccluderDelegate : NSObject <NSApplicationDelegate>
@property (strong) NSWindow *win;
@end

@implementation OccluderDelegate
- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    self.win = [[NSWindow alloc] initWithContentRect:NSMakeRect(50, 50, 1600, 1200)
                                           styleMask:NSWindowStyleMaskTitled
                                             backing:NSBackingStoreBuffered
                                               defer:NO];
    [self.win setTitle:@"Occluder"];
    [self.win makeKeyAndOrderFront:nil];
    [[NSRunningApplication currentApplication]
        activateWithOptions:(NSApplicationActivateAllWindows | NSApplicationActivateIgnoringOtherApps)];
    [NSApp activateIgnoringOtherApps:YES];
    printf("OCCLUDER_READY %d\n", (int)getpid());
    fflush(stdout);
}
@end

int main(int argc, const char **argv) {
    (void)argc;
    (void)argv;
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        OccluderDelegate *delegate = [[OccluderDelegate alloc] init];
        [NSApp setDelegate:delegate];
        [NSApp run];
    }
    return 0;
}
''')
    subprocess.run(["clang", "-fobjc-arc", str(src), "-framework", "Cocoa", "-o", str(out_bin)], check=True)
    return out_bin


def get_mac_cursor_pos(helper_bin):
    out = subprocess.check_output([str(helper_bin), "cursor"], text=True).strip()
    x, y = out.split(",")
    return float(x), float(y)


def wait_sock(sock_dir, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        socks = list(sock_dir.glob("winemac-*.sock"))
        if socks:
            return socks
        time.sleep(0.05)
    return []


def run_suite(rt: Path, scratch_root: Path):
    wine = rt / "bin/wine"
    wineserver = rt / "bin/wineserver"
    rt_lib = rt / "lib"

    work_dir = Path(tempfile.mkdtemp(prefix="fw_auto_test_", dir=scratch_root))
    prefix = work_dir / "prefix"
    prefix.mkdir(mode=0o700)
    # Keep socket directory path short (<104 byte sun_path limit on macOS).
    sock_dir = Path(tempfile.mkdtemp(prefix="fw_s_", dir=scratch_root))
    os.chmod(sock_dir, 0o700)
    if len(str(sock_dir)) + 25 >= 104:
        shutil.rmtree(sock_dir, ignore_errors=True)
        shutil.rmtree(work_dir, ignore_errors=True)
        raise ValueError(
            f"sock_dir path too long for macOS sockaddr_un.sun_path (<104 bytes): "
            f"{sock_dir} (len={len(str(sock_dir))}, need len + 25 < 104)"
        )

    probe_exe = work_dir / "automation-window-probe.exe"
    smoke_exe = work_dir / "runtime-smoke.exe"
    vk_inc = REPO_ROOT / "build/vulkan-headers-src/include"

    subprocess.run(
        [
            "x86_64-w64-mingw32-gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-municode",
            str(TESTS_DIR / "automation-window-probe.c"), "-o", str(probe_exe), "-luser32", "-lgdi32",
        ],
        check=True,
    )
    subprocess.run(
        [
            "x86_64-w64-mingw32-gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-municode",
            f"-I{vk_inc}", str(TESTS_DIR / "runtime-smoke.c"), "-o", str(smoke_exe),
            "-lwinhttp", "-ld3d11", "-ldxgi", "-lole32", "-luuid", "-lmfplat", "-lmfreadwrite", "-lmfuuid",
        ],
        check=True,
    )

    occluder_bin = compile_occluder(work_dir)
    helper_bin = compile_helper(work_dir)

    probe_target_1 = work_dir / "probe_target.exe"
    probe_target_2 = work_dir / "probe_target_2.exe"
    other_app = work_dir / "other_app.exe"
    for dst in (probe_target_1, probe_target_2, other_app):
        shutil.copy2(probe_exe, dst)

    try:
        print("=== T1: Normal mode regression (env unset) ===")
        for sub in ("d3d11", "vulkan", "tls", "audio"):
            r = run_wine_simple(wine, wineserver, prefix, [str(smoke_exe), sub], rt_lib=rt_lib)
            assert r.returncode == 0 and f"PASS {sub}" in r.stdout, f"runtime-smoke {sub} failed: {r.stdout}\n{r.stderr}"
            print(f"  runtime-smoke {sub}: PASS")

        p = ProbeProc(wine, wineserver, prefix, probe_exe, env_extra=None, rt_lib=rt_lib)
        ev, _ = p.wait_for(lambda e: e.get("event") == "ready")
        assert ev["client_w"] == 1280 and ev["client_h"] == 720, ev
        assert not list(sock_dir.glob("winemac-*.sock")), "Unexpected socket in normal mode"
        p.send_cmd("SETCURSOR 320 320")
        p.wait_for(lambda e: e.get("event") == "setcursor" and e["ok"] == 1)
        st = p.query_state()
        assert st["client_w"] == 1280 and st["client_h"] == 720
        p.quit()
        subprocess.run([str(wineserver), "-w"], env={**os.environ, "WINEPREFIX": str(prefix)}, check=True)
        print("  T1 PASS")

        print("=== T2: _EXES allowlist & lazy socket ===")
        env_t2 = {
            "FINEWINE_AUTOMATION_DIR": str(sock_dir),
            "FINEWINE_AUTOMATION_EXES": "probe_target.exe,probe_target_2.exe",
        }
        r = run_wine_simple(wine, wineserver, prefix, ["cmd.exe", "/c", "echo", "ok"], env_extra=env_t2, rt_lib=rt_lib)
        assert r.returncode == 0, r.stderr
        assert not list(sock_dir.glob("winemac-*.sock")), "cmd.exe should not create socket"

        p_other = ProbeProc(wine, wineserver, prefix, other_app, env_extra=env_t2, rt_lib=rt_lib)
        p_other.wait_for(lambda e: e.get("event") == "ready")
        time.sleep(0.2)
        assert not list(sock_dir.glob("winemac-*.sock")), "Unlisted other_app.exe created a socket!"
        p_other.quit()

        p1 = ProbeProc(wine, wineserver, prefix, probe_target_1, env_extra=env_t2, rt_lib=rt_lib)
        p1.wait_for(lambda e: e.get("event") == "ready")
        socks = wait_sock(sock_dir)
        assert len(socks) == 1, f"Expected 1 socket, got {socks}"
        sock1_path = socks[0]
        mode = stat.S_IMODE(sock1_path.stat().st_mode)
        assert mode == 0o600, f"Socket mode {oct(mode)} != 0600"
        print(f"  T2 PASS: socket {sock1_path.name} mode={oct(mode)}")

        print("=== T3: ping & list_windows geometry ===")
        cli1 = UdsClient(sock1_path)
        pong = cli1.req({"cmd": "ping"})
        assert pong["ok"] is True and pong["process_name"] == "probe_target.exe" and pong["pid"] > 0, pong
        lw = cli1.req({"cmd": "list_windows"})
        assert lw["ok"] is True and len(lw["windows"]) >= 1, lw
        win_info = next(w for w in lw["windows"] if w["title"] == "FineWine Automation Probe")
        expected_keys = {
            "wid", "cg_wid", "title", "process_name", "pid",
            "frame_x", "frame_y", "frame_w", "frame_h",
            "client_x", "client_y", "client_w", "client_h",
            "backing_scale", "retina_on", "visible", "focused",
        }
        assert expected_keys.issubset(win_info.keys()), f"Missing keys: {expected_keys - set(win_info.keys())}"
        assert win_info["cg_wid"] > 0, win_info
        assert win_info["client_h"] < win_info["frame_h"], win_info
        assert win_info["visible"] is True, win_info
        scale = 2 if win_info["retina_on"] else 1
        assert round(win_info["client_w"] * scale) == 1280, win_info
        assert round(win_info["client_h"] * scale) == 720, win_info
        wid1 = win_info["wid"]
        print(f"  T3 PASS: wid={wid1} cg_wid={win_info['cg_wid']} client={win_info['client_w']}x{win_info['client_h']} retina={win_info['retina_on']} scale={win_info['backing_scale']}")

        print("=== T4: Occluded virtual focus, virtual cursor, warp/clip suppression, physical block ===")
        occ = subprocess.Popen([str(occluder_bin)], stdout=subprocess.PIPE, text=True)
        try:
            occ_line = occ.stdout.readline().strip()
            assert occ_line.startswith("OCCLUDER_READY"), occ_line

            occ_deadline = time.monotonic() + 2.0
            front_before = ""
            while time.monotonic() < occ_deadline:
                front_before = subprocess.check_output([str(helper_bin), "frontmost"], text=True).strip()
                if front_before.split("|", 1)[0] == str(occ.pid):
                    break
                time.sleep(0.05)
            assert front_before.split("|", 1)[0] == str(occ.pid), (
                f"Occluder failed to become frontmost within 2.0s (occ_pid={occ.pid}, frontmost={front_before})"
            )

            lw_bg = cli1.req({"cmd": "list_windows"})
            win_bg = next(w for w in lw_bg["windows"] if w["wid"] == wid1)
            assert win_bg["visible"] is True, f"Occluded window should still be visible: {win_bg}"
            assert win_bg["focused"] is False, f"Occluded window should report macOS focused=False: {win_bg}"

            att = cli1.req({"cmd": "attach", "wid": wid1, "virtual_focus": True, "virtual_cursor": True, "block_physical_input": True})
            assert att["ok"] is True, att
            time.sleep(0.1)

            st = p1.query_state()
            assert st["fg"] == 1, f"Expected virtual foreground fg==1 while occluded, got {st}"

            mac_pid = int(sock1_path.stem.split("-")[1])
            front_app = subprocess.check_output([str(helper_bin), "frontmost"], text=True).strip()
            assert str(mac_pid) not in front_app, f"Wine stole macOS focus! mac_pid={mac_pid} frontmost={front_app}"
            lw_after = cli1.req({"cmd": "list_windows"})
            win_after = next(w for w in lw_after["windows"] if w["wid"] == wid1)
            assert win_after["focused"] is False, f"Wine window reported macOS focused=True after attach: {win_after}"

            assert cli1.req({"cmd": "mouse_move", "x": 400, "y": 300})["ok"]
            time.sleep(0.05)
            st1 = p1.query_state()
            phys_after = get_mac_cursor_pos(helper_bin)
            target_sx = win_info["client_x"] + 400.0 / scale
            target_sy = win_info["client_y"] + 300.0 / scale
            assert abs(st1["cursor_x"] - 400) <= 2 and abs(st1["cursor_y"] - 300) <= 2, st1
            assert abs(phys_after[0] - target_sx) > 5.0 or abs(phys_after[1] - target_sy) > 5.0, (phys_after, target_sx, target_sy)

            time.sleep(0.25)
            st2 = p1.query_state()
            assert abs(st2["cursor_x"] - 400) <= 2 and abs(st2["cursor_y"] - 300) <= 2, f"Virtual cursor overwritten! {st2}"

            warp_x, warp_y = (50, 50) if phys_after[0] > 300 else (800, 600)
            p1.send_cmd(f"SETCURSOR {warp_x} {warp_y}")
            p1.wait_for(lambda e: e.get("event") == "setcursor")
            p1.send_cmd("CLIP_CLIENT")
            p1.wait_for(lambda e: e.get("event") == "clip")
            phys_after_warp = get_mac_cursor_pos(helper_bin)
            assert abs(phys_after_warp[0] - warp_x) > 50.0 or abs(phys_after_warp[1] - warp_y) > 50.0, (warp_x, warp_y, phys_after_warp)
            p1.send_cmd("UNCLIP")
            p1.wait_for(lambda e: e.get("event") == "unclip")

            idx_phys = p1.event_count()
            cx = win_info["client_x"] + win_info["client_w"] * 0.5
            cy = win_info["client_y"] + win_info["client_h"] * 0.5
            subprocess.run([str(helper_bin), "post_phys", str(mac_pid), str(cx), str(cy)], check=True)
            time.sleep(0.15)
            with p1.lock:
                leaked = [e for e in p1.events[idx_phys:] if e.get("event") in ("mouse", "key")]
            assert not leaked, f"Physical input leaked while block_physical_input=True: {leaked}"
        finally:
            occ.terminate()
            try:
                occ.wait(timeout=5)
            except subprocess.TimeoutExpired:
                occ.kill()
                occ.wait()
        print("  T4 PASS")

        print("=== T5: Input injection, mouse_move_rel, VK normalization ===")
        idx = p1.event_count()
        assert cli1.req({"cmd": "mouse_move", "x": 200, "y": 150})["ok"]
        ev, idx = p1.wait_for(lambda e: e.get("event") == "mouse" and e.get("msg") == "WM_MOUSEMOVE", start_idx=idx)
        assert abs(ev["x"] - 200) <= 1 and abs(ev["y"] - 150) <= 1, ev

        assert cli1.req({"cmd": "mouse_down", "button": 0, "x": 200, "y": 150})["ok"]
        ev, idx = p1.wait_for(lambda e: e.get("event") == "mouse" and e.get("msg") == "WM_LBUTTONDOWN", start_idx=idx)
        assert abs(ev["x"] - 200) <= 1 and abs(ev["y"] - 150) <= 1, ev

        assert cli1.req({"cmd": "mouse_move", "x": 350, "y": 250})["ok"]
        ev, idx = p1.wait_for(lambda e: e.get("event") == "mouse" and e.get("msg") == "WM_MOUSEMOVE", start_idx=idx)
        assert abs(ev["x"] - 350) <= 1 and abs(ev["y"] - 250) <= 1 and (ev["wparam"] & 1), ev

        assert cli1.req({"cmd": "mouse_up", "button": 0, "x": 350, "y": 250})["ok"]
        ev, idx = p1.wait_for(lambda e: e.get("event") == "mouse" and e.get("msg") == "WM_LBUTTONUP", start_idx=idx)

        assert cli1.req({"cmd": "mouse_scroll", "dx": 0, "dy": 120, "x": 350, "y": 250})["ok"]
        ev, idx = p1.wait_for(lambda e: e.get("event") == "wheel" and e.get("msg") == "WM_MOUSEWHEEL", start_idx=idx)
        assert ev["delta"] == 120, ev

        idx = p1.event_count()
        for _ in range(10):
            cli1.send_only({"cmd": "mouse_move", "x": 500, "y": 350})
            cli1.send_only({"cmd": "mouse_move_rel", "dx": 15, "dy": -7})
        for _ in range(20):
            cli1.read_resp()
        rel_hits = 0
        for _ in range(10):
            ev, idx = p1.wait_for(
                lambda e: e.get("event") == "raw_mouse" and e.get("dx") == 15 and e.get("dy") == -7,
                start_idx=idx,
            )
            rel_hits += 1
        assert rel_hits == 10, f"Expected 10 unmerged relative moves, got {rel_hits}"

        test_keys = [
            (0x10, "vk_lshift", False),
            (0x11, "vk_lctrl", False),
            (0x12, "vk_lmenu", False),
            (0xA3, "vk_rctrl", True),
            (0x25, "vk_left", True),
            (ord('W'), "vk_w", False),
            (0x1B, "vk_esc", False),
        ]
        for vk, field, expect_ext in test_keys:
            idx = p1.event_count()
            assert cli1.req({"cmd": "key_down", "vk": vk})["ok"]
            kev, _ = p1.wait_for(
                lambda e: e.get("event") == "key" and e.get("msg") in ("WM_KEYDOWN", "WM_SYSKEYDOWN"),
                start_idx=idx,
            )
            assert kev["scan"] > 0, f"Zero scan code for vk={hex(vk)}: {kev}"
            if expect_ext:
                assert kev["ext"] == 1, f"Expected extended flag for vk={hex(vk)}: {kev}"
            st = p1.query_state()
            assert st[field] == 1, f"Expected {field}==1 for vk={hex(vk)}: {st}"
            assert cli1.req({"cmd": "key_up", "vk": vk})["ok"]
            st = p1.query_state()
            assert st[field] == 0, f"Expected {field}==0 after key_up for vk={hex(vk)}: {st}"
        print("  T5 PASS")

        print("=== T6: Multi-process isolation + EOF disconnect auto-release & cleanup ===")
        p2 = ProbeProc(wine, wineserver, prefix, probe_target_2, env_extra=env_t2, rt_lib=rt_lib)
        p2.wait_for(lambda e: e.get("event") == "ready")
        time.sleep(0.2)
        socks = sorted(sock_dir.glob("winemac-*.sock"))
        assert len(socks) == 2, f"Expected 2 sockets, got {socks}"
        sock2_path = [s for s in socks if s != sock1_path][0]
        cli2 = UdsClient(sock2_path)
        pong2 = cli2.req({"cmd": "ping"})
        assert pong2["ok"] is True and pong2["process_name"] == "probe_target_2.exe", pong2
        lw2 = cli2.req({"cmd": "list_windows"})
        wid2 = lw2["windows"][0]["wid"]
        assert cli2.req({"cmd": "attach", "wid": wid2, "virtual_focus": True, "virtual_cursor": True, "block_physical_input": True})["ok"]
        time.sleep(0.1)

        idx = p1.event_count()
        assert cli1.req({"cmd": "mouse_down", "button": 0, "x": 300, "y": 300})["ok"]
        p1.wait_for(lambda e: e.get("event") == "mouse" and e.get("msg") == "WM_LBUTTONDOWN", start_idx=idx)
        assert cli1.req({"cmd": "key_down", "vk": ord('W')})["ok"]
        assert cli1.req({"cmd": "key_down", "vk": 0x10})["ok"]
        p1.wait_for(lambda e: e.get("event") == "key" and e.get("msg") == "WM_KEYDOWN" and e.get("vk") == 0x10, start_idx=idx)
        st = p1.query_state()
        assert st["vk_w"] == 1 and st["vk_lshift"] == 1 and st["lbutton"] == 1, st

        idx = p1.event_count()
        cli1.close()
        p1.wait_for(lambda e: e.get("event") == "key" and e.get("msg") == "WM_KEYUP" and e.get("vk") == ord('W'), start_idx=idx)
        p1.wait_for(lambda e: e.get("event") == "key" and e.get("msg") == "WM_KEYUP" and e.get("vk") == 0x10, start_idx=idx)
        p1.wait_for(lambda e: e.get("event") == "mouse" and e.get("msg") == "WM_LBUTTONUP", start_idx=idx)
        st_after = p1.query_state()
        assert st_after["vk_w"] == 0 and st_after["vk_lshift"] == 0 and st_after["lbutton"] == 0, st_after

        assert cli2.req({"cmd": "mouse_move", "x": 120, "y": 140})["ok"]
        st_p2 = p2.query_state()
        assert abs(st_p2["cursor_x"] - 120) <= 2 and abs(st_p2["cursor_y"] - 140) <= 2, st_p2
        cli2.close()

        p1.quit()
        p2.quit()
        subprocess.run([str(wineserver), "-w"], env={**os.environ, "WINEPREFIX": str(prefix)}, check=True)
        rem_socks = list(sock_dir.glob("winemac-*.sock"))
        assert not rem_socks, f"Sockets not unlinked on exit: {rem_socks}"
        print("  T6 PASS")
        print("ALL T1-T6 TESTS PASSED!")
    finally:
        subprocess.run([str(wineserver), "-k"], env={**os.environ, "WINEPREFIX": str(prefix)}, check=False)
        shutil.rmtree(sock_dir, ignore_errors=True)
        shutil.rmtree(work_dir, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runtime", type=Path, help="Path to FineWine runtime directory")
    parser.add_argument("--scratch-root", type=Path, default=Path(tempfile.gettempdir()),
                        help="Parent directory for isolated WINEPREFIX and short UDS socket dir")
    args = parser.parse_args()
    args.scratch_root.mkdir(parents=True, exist_ok=True)
    run_suite(args.runtime.resolve(), args.scratch_root.resolve())


if __name__ == "__main__":
    main()
