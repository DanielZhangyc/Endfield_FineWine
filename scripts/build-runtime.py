#!/usr/bin/env python3
"""Build the complete, relocatable Gryph Wine runtime from pinned OSS sources."""

import argparse
import contextlib
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request

REPO = Path(__file__).resolve().parent.parent
WORK = REPO / "build/standalone-runtime"
SOURCE_URL = "https://media.codeweavers.com/pub/crossover/source/crossover-sources-26.3.0.tar.gz"
SOURCE_SHA256 = "ac99c8ca4b3848f3e81784135f023df266b61c2345726ea55a50b3e030dd6872"
SOURCE = WORK / "source/sources/wine"
BUILD = WORK / "wine-build"
DEPS = WORK / "dependencies/runtime"
STAGES = WORK / "stage"


def run(args, *, cwd=None, env=None):
    print("+", " ".join(map(str, args)), flush=True)
    subprocess.run(list(map(str, args)), cwd=cwd, env=env, check=True)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def patches():
    return [path for group in ("stage2-dwproton/em-backports", "stage2-dwproton/misc",
                               "stage2-dwproton/ace-core", "stage1-macos", "standalone")
            for path in sorted((REPO / "patches" / group).glob("*.patch"))]


def prepare_source():
    archive = WORK / "cache/crossover-sources-26.3.0.tar.gz"
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        partial = archive.with_suffix(".partial")
        urllib.request.urlretrieve(SOURCE_URL, partial)
        if digest(partial) != SOURCE_SHA256:
            raise RuntimeError("Wine source checksum mismatch")
        partial.rename(archive)
    if digest(archive) != SOURCE_SHA256:
        raise RuntimeError("Wine source checksum mismatch")
    if not SOURCE.exists():
        with tarfile.open(archive) as package:
            members = [item for item in package.getmembers()
                       if item.name == "sources/wine" or item.name.startswith("sources/wine/")]
            package.extractall(WORK / "source", members=members, filter="data")
    patch_state = WORK / "source-patches.json"
    expected = {str(path.relative_to(REPO)): digest(path) for path in patches()}
    applied = json.loads(patch_state.read_text()) if patch_state.exists() else {}
    if applied:
        if any(expected.get(name) != checksum for name, checksum in applied.items()):
            raise RuntimeError("Patch inputs changed; use a new build directory")
    for patch in patches():
        if str(patch.relative_to(REPO)) in applied:
            continue
        run(["git", "apply", "--check", patch], cwd=SOURCE)
        run(["git", "apply", patch], cwd=SOURCE)
    patch_state.write_text(json.dumps(expected, indent=2) + "\n")


def build_environment():
    configuration = WORK / "dependencies/build-env.json"
    overrides = json.loads(configuration.read_text())
    if not isinstance(overrides, dict) or any(not isinstance(v, str) for v in overrides.values()):
        raise RuntimeError("Dependency build-env.json must map names to strings")
    environment = os.environ.copy()
    environment.update(overrides)
    environment.update({
        "CC": "clang -arch x86_64", "CXX": "clang++ -arch x86_64",
        "OBJC": "clang -arch x86_64", "MACOSX_DEPLOYMENT_TARGET": "14.0",
        "PATH": "/opt/homebrew/opt/bison/bin:" + environment["PATH"],
        "PKG_CONFIG_LIBDIR": str(WORK / "empty-pkgconfig"),
    })
    environment["LDFLAGS"] = "-L" + str(DEPS / "lib") + " " + environment.get("LDFLAGS", "")
    environment["CPPFLAGS"] = "-I" + str(REPO / "build/vulkan-headers-src/include") + " " + environment.get("CPPFLAGS", "")
    return environment


def configure():
    prepare_source()
    BUILD.mkdir(parents=True, exist_ok=True)
    run([SOURCE / "configure", "--prefix=/opt/gryph-wine",
         "--build=x86_64-apple-darwin", "--host=x86_64-apple-darwin",
         "--enable-archs=x86_64", "--disable-tests", "--with-mingw",
         "--with-coreaudio", "--with-freetype", "--with-gnutls", "--with-gstreamer",
         "--with-sdl", "--with-vulkan", "--with-usb", "--without-x", "--without-fontconfig",
         "--without-alsa", "--without-capi", "--without-cups", "--without-dbus",
         "--without-gphoto", "--without-krb5", "--without-netapi", "--without-oss",
         "--without-pulse", "--without-sane", "--without-udev",
         "--without-v4l2"], cwd=BUILD, env=build_environment())


def build(jobs):
    run(["make", f"-j{jobs}"], cwd=BUILD, env=build_environment())


def validate_id(runtime_id):
    if (not isinstance(runtime_id, str) or len(runtime_id) > 128 or
            not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", runtime_id) or runtime_id == "current"):
        raise ValueError("Runtime ID must be a distinct version name using letters, digits, '.', '_' or '-'")
    return runtime_id


def stage(runtime_id):
    validate_id(runtime_id)
    target = STAGES / runtime_id
    with installation_lock(STAGES):
        if os.path.lexists(target):
            raise RuntimeError(f"Stage already exists: {target}; select a new runtime ID")
        with tempfile.TemporaryDirectory(prefix="stage-", dir=WORK) as directory:
            assemble_stage(Path(directory), target, runtime_id)


def assemble_stage(dest, target, runtime_id):
    run(["make", "install-lib", f"DESTDIR={dest}"], cwd=BUILD, env=build_environment())
    payload = dest / "opt/gryph-wine"
    shutil.copytree(DEPS, payload, dirs_exist_ok=True, symlinks=True)
    moltenvk = REPO / "dist/finewine-1.2.4/endfield-wine-modules/libMoltenVK.dylib"
    if digest(moltenvk) != "24bdfa42d71776c8c6aa5cfce5827d3e51a59cb60af3b81190eea4efeb5df5cf":
        raise RuntimeError("Unexpected patched MoltenVK payload")
    shutil.copy2(moltenvk, payload / "lib/libMoltenVK.dylib")
    # GStreamer and Wine share the patched Vulkan driver. The SDK's older copy
    # has the same ABI; keep one loaded driver even when VideoToolbox is used.
    for name, old in (
        ("lib/gstreamer-deps/libgstvulkan-1.0.0.dylib", "@loader_path/libMoltenVK.dylib"),
        ("lib/gstreamer-1.0/libgstapplemedia.dylib", "@loader_path/../gstreamer-deps/libMoltenVK.dylib"),
    ):
        run(["install_name_tool", "-change", old, "@loader_path/../libMoltenVK.dylib", payload / name])
    (payload / "lib/gstreamer-deps/libMoltenVK.dylib").unlink()
    # Wine searches its installed builtins before WINEDLLPATH. Install DXMT
    # at that actual lookup location so D3D11 cannot silently select WineD3D.
    for name in ("d3d10core.dll", "d3d11.dll", "dxgi.dll", "winemetal.dll"):
        shutil.copy2(payload / "lib/dxmt/x86_64-windows" / name,
                     payload / "lib/wine/x86_64-windows" / name)
    shutil.copy2(payload / "lib/dxmt/x86_64-unix/winemetal.so",
                 payload / "lib/wine/x86_64-unix/winemetal.so")
    licenses = payload / "share/licenses/wine"
    licenses.mkdir(parents=True)
    shutil.copy2(SOURCE / "COPYING.LIB", licenses / "COPYING.LIB")
    shutil.copytree(REPO / "patches", licenses / "patches")
    (licenses / "source.json").write_text(json.dumps({
        "url": SOURCE_URL, "sha256": SOURCE_SHA256,
        "patches": json.loads((WORK / "source-patches.json").read_text()),
    }, indent=2) + "\n")
    relocate(payload)
    required = ["bin/wine", "bin/wineserver", "libexec/gst-plugin-scanner", "lib/wine/x86_64-unix/wine", "lib/wine/x86_64-unix/ntdll.so",
                "lib/wine/x86_64-unix/winemac.so", "lib/wine/x86_64-unix/winevulkan.so",
                "lib/wine/x86_64-windows/ntdll.dll", "lib/wine/x86_64-windows/kernel32.dll",
                "lib/wine/x86_64-windows/ntoskrnl.exe",
                "lib/wine/x86_64-windows/lsass.exe", "lib/wine/x86_64-windows/wineboot.exe",
                "lib/wine/x86_64-windows/wineusb.sys", "lib/wine/x86_64-unix/wineusb.so",
                "lib/wine/x86_64-windows/reg.exe", "lib/wine/x86_64-windows/cmd.exe",
                "lib/wine/x86_64-windows/winevulkan.dll", "lib/wine/x86_64-windows/winemetal.dll",
                "lib/libMoltenVK.dylib", "lib/wine/x86_64-windows/d3d11.dll",
                "lib/wine/x86_64-windows/d3d10core.dll",
                "lib/wine/x86_64-windows/dxgi.dll", "lib/wine/x86_64-unix/winemetal.so"]
    for name in required:
        if not (payload / name).is_file():
            raise RuntimeError(f"Missing runtime component: {name}")
    manifest = {"schema": 1, "id": runtime_id, "wineSource": SOURCE_URL,
                "architecture": "x86_64", "backends": ["dxmt", "vulkan"],
                "files": {name: digest(payload / name) for name in required}}
    (payload / "runtime.json").write_text(json.dumps(manifest, indent=2) + "\n")
    verify_runtime(payload, runtime_id)
    run([payload / "bin/wine", "--version"])
    target.parent.mkdir(parents=True, exist_ok=True)
    if os.path.lexists(target):
        raise RuntimeError(f"Stage already exists: {target}")
    payload.rename(target)
    print(target)


def relocate(root):
    libraries = {}
    for item in root.rglob("*"):
        if item.is_file() and not item.is_symlink():
            libraries.setdefault(item.name, []).append(item)
    for path in root.rglob("*"):
        if not path.is_file() or path.is_symlink():
            continue
        kind = subprocess.check_output(["file", "-b", str(path)], text=True)
        if "Mach-O" not in kind:
            continue
        run(["lipo", "-verify_arch", "x86_64", path])
        if "dynamically linked shared library" in kind:
            run(["install_name_tool", "-id", "@rpath/" + path.name, path])
        dependencies = subprocess.check_output(["otool", "-L", str(path)], text=True)
        directories = set()
        for line in dependencies.splitlines()[1:]:
            dependency = line.strip().split(" (", 1)[0]
            if dependency == "@rpath/" + path.name:
                continue  # LC_ID_DYLIB is not an imported library.
            if dependency.startswith(("/usr/lib/", "/System/Library/", "@loader_path/", "@executable_path/")):
                continue
            name = Path(dependency).name
            matches = libraries.get(name, [])
            adjacent = path.parent / name
            if adjacent in matches:
                matches = [adjacent]
            if len(matches) != 1:
                raise RuntimeError(f"Unresolved or ambiguous dependency: {path}: {dependency}: {matches}")
            directories.add(matches[0].parent)
            if not dependency.startswith("@rpath/"):
                run(["install_name_tool", "-change", dependency, "@rpath/" + name, path])
        # Only add paths used by this image. Some release dylibs have very
        # little Mach-O header padding, and system-only images need none.
        rpaths = ["@loader_path/" + os.path.relpath(directory, path.parent)
                  for directory in sorted(directories)]
        commands = subprocess.check_output(["otool", "-l", str(path)], text=True)
        in_rpath = False
        for line in commands.splitlines():
            if line.strip() == "cmd LC_RPATH":
                in_rpath = True
            elif in_rpath and line.strip().startswith("path "):
                existing = line.strip()[5:].split(" (offset", 1)[0]
                if existing.startswith("/") and not existing.startswith(("/usr/lib", "/System/Library")):
                    run(["install_name_tool", "-delete_rpath", existing, path])
                in_rpath = False
        for rpath in rpaths:
            if f"path {rpath} (" not in commands:
                run(["install_name_tool", "-add_rpath", rpath, path])
        run(["codesign", "--force", "--sign", "-", path])


def verify_runtime(root, runtime_id):
    validate_id(runtime_id)
    manifest = json.loads((root / "runtime.json").read_text())
    if (manifest["schema"] != 1 or manifest["id"] != runtime_id or
            manifest["architecture"] != "x86_64" or
            not {"dxmt", "vulkan"}.issubset(manifest["backends"]) or not manifest["files"]):
        raise RuntimeError(f"Invalid runtime manifest: {root}")
    for name, expected in manifest["files"].items():
        path = Path(name)
        if path.is_absolute() or name == "." or ".." in path.parts or "\\" in name:
            raise RuntimeError(f"Invalid runtime file path: {name}")
        if digest(root / name) != expected:
            raise RuntimeError(f"Runtime file differs from manifest: {name}")


@contextlib.contextmanager
def installation_lock(base):
    base.mkdir(parents=True, exist_ok=True)
    with (base / ".install.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


def installation_root():
    return Path.home() / "Library/Application Support/Gryph Launcher/Runtime"


def install(runtime_id, base=None):
    validate_id(runtime_id)
    source = STAGES / runtime_id
    verify_runtime(source, runtime_id)
    base = installation_root() if base is None else base
    target = base / runtime_id
    with installation_lock(base):
        if os.path.lexists(target):
            raise RuntimeError(f"Runtime already installed: {target}; installed versions are immutable")
        with tempfile.TemporaryDirectory(prefix=".install-", dir=base) as directory:
            payload = Path(directory) / "runtime"
            shutil.copytree(source, payload, symlinks=True)
            verify_runtime(payload, runtime_id)
            payload.rename(target)
    print(target)


def activate(runtime_id, base=None):
    validate_id(runtime_id)
    base = installation_root() if base is None else base
    with installation_lock(base):
        verify_runtime(base / runtime_id, runtime_id)
        current = base / "current"
        if os.path.lexists(current) and not current.is_symlink():
            raise RuntimeError(f"Current runtime pointer is not a symlink: {current}")
        with tempfile.TemporaryDirectory(prefix=".activate-", dir=base) as directory:
            pending = Path(directory) / "current"
            pending.symlink_to(runtime_id)
            pending.replace(current)
    print(current)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("step", choices=["source", "configure", "build", "stage", "install", "activate"])
    parser.add_argument("--runtime-id", help="Unique immutable version, required for stage/install/activate")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 1, 12))
    args = parser.parse_args()
    if args.step in ("stage", "install", "activate"):
        if args.runtime_id is None:
            parser.error("--runtime-id is required for stage/install/activate")
        {"stage": stage, "install": install, "activate": activate}[args.step](validate_id(args.runtime_id))
        return
    if args.step == "build":
        build(args.jobs)
    else:
        {"source": prepare_source, "configure": configure}[args.step]()


if __name__ == "__main__":
    main()
