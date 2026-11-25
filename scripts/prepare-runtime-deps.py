#!/usr/bin/env python3
"""Prepare x86_64 open-source dependencies without installing another Wine.

Run on macOS: python3 scripts/prepare-runtime-deps.py [--base-only | --addons-only]
The base-only stage prepares FreeType, GnuTLS, SDL2, libusb, fonts and DXMT without
GStreamer. Only the complete stage writes build-env.json. Archives remain in
build/standalone-runtime/cache/deps; installer scripts are never executed.
The addons-only stage adds Wine's pinned Mono/Gecko MSI packages and licenses
without replacing existing runtime libraries or running the installers.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shlex
import shutil
import subprocess
import tarfile
import tempfile


REPO = Path(__file__).resolve().parents[1]
CACHE = REPO / "build/standalone-runtime/cache/deps"
DEST = REPO / "build/standalone-runtime/dependencies"
RUNTIME = DEST / "runtime"
SOURCES = {
    "wine-mono-10.4.1-x86.msi": (
        "https://dl.winehq.org/wine/wine-mono/10.4.1/wine-mono-10.4.1-x86.msi",
        "071f4b2887e1c97a11d791ff3d65be9429eed6dec4c2708888bfd546ba358e23",
    ),
    "wine-gecko-2.47.4-x86_64.msi": (
        "https://dl.winehq.org/wine/wine-gecko/2.47.4/wine-gecko-2.47.4-x86_64.msi",
        "e590b7d988a32d6aa4cf1d8aa3aa3d33766fdd4cf4c89c2dcc2095ecb28d066f",
    ),
    "wine-mono-10.4.1-COPYING": (
        "https://raw.githubusercontent.com/wine-mono/wine-mono/wine-mono-10.4.1/COPYING",
        "0265443ffc97c9450dbcf402c2430bf9fe87d7a6c92d5d7684fcecfe749bf75d",
    ),
    "wine-gecko-2.47.4-LICENSE": (
        "https://gitlab.winehq.org/wine/wine-gecko/-/raw/wine-gecko-2.47.4/LICENSE",
        "a799adf18bfb1911f16086dc0e2a6d1cd0e31272f47e7ee6841b465b74d249de",
    ),
    "wine-gecko-2.47.4-LEGAL": (
        "https://gitlab.winehq.org/wine/wine-gecko/-/raw/wine-gecko-2.47.4/LEGAL",
        "edee64f02180f26a410199b3012ef77a05d124e88904ff90a6c6beb59efe9409",
    ),
    "wine-gecko-2.47.4-license.html": (
        "https://gitlab.winehq.org/wine/wine-gecko/-/raw/wine-gecko-2.47.4/toolkit/content/license.html",
        "18412e6665fd12c854c85aef601a564bda44363845828b158e7e93e0c2d8f177",
    ),
    "libusb-1.0.29.tar.bz2": (
        "https://github.com/libusb/libusb/releases/download/v1.0.29/libusb-1.0.29.tar.bz2",
        "5977fc950f8d1395ccea9bd48c06b3f808fd3c2c961b44b0c2e6e29fc3a70a85",
    ),
    "wine-staging-11.16-osx64.tar.xz": (
        "https://github.com/Gcenx/macOS_Wine_builds/releases/download/11.16/wine-staging-11.16-osx64.tar.xz",
        "cd68f230c773a761b8a0423a08c51fbe49e89b6e52246f3866898d259a4988c6",
    ),
    "dxmt-v0.80-builtin.tar.gz": (
        "https://github.com/3Shain/dxmt/releases/download/v0.80/dxmt-v0.80-builtin.tar.gz",
        "8f260e36b5739e68f3bad613381441385c4dc7b85b78ba8de653d5a6a264529d",
    ),
    "DXMT-LICENSE": (
        "https://raw.githubusercontent.com/3Shain/dxmt/v0.80/LICENSE",
        "6b928413c6308c106f3e0080bd94b6427b56d587d400fd40e6cbfbab7d9c4ae1",
    ),
    "gstreamer-1.0-1.28.7-universal.pkg": (
        "https://github.com/gauthierpiarrette/highball-engine/releases/download/inputs-gstreamer-1.28.7/gstreamer-1.0-1.28.7-universal.pkg",
        "529fdf4a4027d942e59b5b3564f6400adaa008f63ce5f3fed4ffe35d73911994",
    ),
    "gstreamer-1.0-devel-1.28.7-universal.pkg": (
        "https://github.com/gauthierpiarrette/highball-engine/releases/download/inputs-gstreamer-1.28.7/gstreamer-1.0-devel-1.28.7-universal.pkg",
        "72a44870cf02472cbf6e9a84bcc25ee6807dd1c26659a112066373544d365e7a",
    ),
}


ADDONS = {
    "mono": {
        "version": "10.4.1", "package": "wine-mono-10.4.1-x86.msi",
        "licenses": {"COPYING": "wine-mono-10.4.1-COPYING"},
    },
    "gecko": {
        "version": "2.47.4", "package": "wine-gecko-2.47.4-x86_64.msi",
        "licenses": {"LICENSE": "wine-gecko-2.47.4-LICENSE",
                     "LEGAL": "wine-gecko-2.47.4-LEGAL",
                     "license.html": "wine-gecko-2.47.4-license.html"},
    },
}


LICENSE_FILES = [
    {
        "component": "SDL2",
        "url": "https://raw.githubusercontent.com/libsdl-org/SDL/release-2.32.10/LICENSE.txt",
        "path": "SDL2/LICENSE.txt",
        "sha256": "97f35b302b361680ec1e891e95d2d52097bb95abff361434916d99dc1305f127"
    },
    {
        "component": "gnutls",
        "url": "https://raw.githubusercontent.com/gnutls/gnutls/3.8.13/COPYING",
        "path": "gnutls/COPYING",
        "sha256": "3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986"
    },
    {
        "component": "gnutls",
        "url": "https://raw.githubusercontent.com/gnutls/gnutls/3.8.13/COPYING.LESSERv2",
        "path": "gnutls/COPYING.LESSERv2",
        "sha256": "20e50fe7aae3e56378ebf0417d9de904f55a0e61e4df315333e632a4d3555d95"
    },
    {
        "component": "nettle",
        "url": "https://raw.githubusercontent.com/gnutls/nettle/nettle_3.10.2_release_20250626/COPYING.LESSERv3",
        "path": "nettle/COPYING.LESSERv3",
        "sha256": "a853c2ffec17057872340eee242ae4d96cbf2b520ae27d903e1b2fef1a5f9d1c"
    },
    {
        "component": "nettle",
        "url": "https://raw.githubusercontent.com/gnutls/nettle/nettle_3.10.2_release_20250626/COPYINGv2",
        "path": "nettle/COPYINGv2",
        "sha256": "8177f97513213526df2cf6184d8ff986c675afb514d4e68a404010521b880643"
    },
    {
        "component": "nettle",
        "url": "https://raw.githubusercontent.com/gnutls/nettle/nettle_3.10.2_release_20250626/COPYINGv3",
        "path": "nettle/COPYINGv3",
        "sha256": "e6037104443f9a7829b2aa7c5370d0789a7bda3ca65a0b904cdc0c2e285d9195"
    },
    {
        "component": "iconv",
        "url": "https://raw.githubusercontent.com/arthenica/libiconv/v1.18/COPYING",
        "path": "iconv/COPYING",
        "sha256": "8ceb4b9ee5adedde47b31e975c1d90c73ad27b6b165a1dcd80c7c545eb65b903"
    },
    {
        "component": "iconv",
        "url": "https://raw.githubusercontent.com/arthenica/libiconv/v1.18/COPYING.LIB",
        "path": "iconv/COPYING.LIB",
        "sha256": "20e50fe7aae3e56378ebf0417d9de904f55a0e61e4df315333e632a4d3555d95"
    },
    {
        "component": "idn2",
        "url": "https://raw.githubusercontent.com/libidn/libidn2/v2.3.8/COPYING",
        "path": "idn2/COPYING",
        "sha256": "3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986"
    },
    {
        "component": "idn2",
        "url": "https://raw.githubusercontent.com/libidn/libidn2/v2.3.8/COPYING.LESSERv3",
        "path": "idn2/COPYING.LESSERv3",
        "sha256": "e3a994d82e644b03a792a930f574002658412f62407f5fee083f2555c5f23118"
    },
    {
        "component": "idn2",
        "url": "https://raw.githubusercontent.com/libidn/libidn2/v2.3.8/COPYING.unicode",
        "path": "idn2/COPYING.unicode",
        "sha256": "01d621eef165cf4d3d3dbb737aa0699178d94c6f18cf87e9dde6db3ca7790f46"
    },
    {
        "component": "idn2",
        "url": "https://raw.githubusercontent.com/libidn/libidn2/v2.3.8/COPYINGv2",
        "path": "idn2/COPYINGv2",
        "sha256": "edaef632cbb643e4e7a221717a6c441a4c1a7c918e6e4d56debc3d8739b233f6"
    },
    {
        "component": "p11-kit",
        "url": "https://raw.githubusercontent.com/p11-glue/p11-kit/0.25.10/COPYING",
        "path": "p11-kit/COPYING",
        "sha256": "2e1ba993904df807a10c3eda1e5c272338edc35674b679773a8b3ad460731054"
    },
    {
        "component": "brotli",
        "url": "https://raw.githubusercontent.com/google/brotli/v1.1.0/LICENSE",
        "path": "brotli/LICENSE",
        "sha256": "3d180008e36922a4e8daec11c34c7af264fed5962d07924aea928c38e8663c94"
    },
    {
        "component": "zstd",
        "url": "https://raw.githubusercontent.com/facebook/zstd/v1.5.7/COPYING",
        "path": "zstd/COPYING",
        "sha256": "f9c375a1be4a41f7b70301dd83c91cb89e41567478859b77eef375a52d782505"
    },
    {
        "component": "zstd",
        "url": "https://raw.githubusercontent.com/facebook/zstd/v1.5.7/LICENSE",
        "path": "zstd/LICENSE",
        "sha256": "7055266497633c9025b777c78eb7235af13922117480ed5c674677adc381c9d8"
    },
    {
        "component": "MacPortsLegacySupport",
        "url": "https://raw.githubusercontent.com/macports/macports-legacy-support/v1.5.0/LICENSE",
        "path": "MacPortsLegacySupport/LICENSE",
        "sha256": "327758c118a3c9be158e788a8397035cfa62738a977618cdc44ba09aaa0bad3d"
    },
    {
        "component": "wine-fonts",
        "url": "https://raw.githubusercontent.com/wine-mirror/wine/wine-11.16/COPYING.LIB",
        "path": "wine-fonts/COPYING.LIB",
        "sha256": "e237fa56668030e928551ddd60f05df5fe957f75eab874bbd017e085ed722e7c"
    },
    {
        "component": "wine-fonts",
        "url": "https://raw.githubusercontent.com/wine-mirror/wine/wine-11.16/LICENSE",
        "path": "wine-fonts/LICENSE",
        "sha256": "ae025f125a5d639f0f7abe5146efa1e3d7453cc10b744b2910806fa3f46626ef"
    },
    {
        "component": "wine-fonts",
        "url": "https://raw.githubusercontent.com/wine-mirror/wine/wine-11.16/NOTICES.md",
        "path": "wine-fonts/NOTICES.md",
        "sha256": "10d1e74a0cf62c3d74e9c30b182b698766254ac9dd43b59987f3caa1a73546cb"
    },
    {
        "component": "gettext",
        "url": "https://raw.githubusercontent.com/autotools-mirror/gettext/v0.26/gettext-runtime/intl/COPYING.LIB",
        "path": "gettext-intl-COPYING.LIB",
        "sha256": "20e50fe7aae3e56378ebf0417d9de904f55a0e61e4df315333e632a4d3555d95"
    },
    {
        "component": "gmp",
        "url": "https://ftp.gnu.org/gnu/gmp/gmp-6.3.0.tar.xz",
        "path": "gmp/COPYING",
        "sha256": "8ceb4b9ee5adedde47b31e975c1d90c73ad27b6b165a1dcd80c7c545eb65b903"
    },
    {
        "component": "gmp",
        "url": "https://ftp.gnu.org/gnu/gmp/gmp-6.3.0.tar.xz",
        "path": "gmp/COPYING.LESSERv3",
        "sha256": "a853c2ffec17057872340eee242ae4d96cbf2b520ae27d903e1b2fef1a5f9d1c"
    },
    {
        "component": "gmp",
        "url": "https://ftp.gnu.org/gnu/gmp/gmp-6.3.0.tar.xz",
        "path": "gmp/COPYINGv2",
        "sha256": "8177f97513213526df2cf6184d8ff986c675afb514d4e68a404010521b880643"
    },
    {
        "component": "gmp",
        "url": "https://ftp.gnu.org/gnu/gmp/gmp-6.3.0.tar.xz",
        "path": "gmp/COPYINGv3",
        "sha256": "e6037104443f9a7829b2aa7c5370d0789a7bda3ca65a0b904cdc0c2e285d9195"
    },
    {
        "component": "gmp",
        "url": "https://ftp.gnu.org/gnu/gmp/gmp-6.3.0.tar.xz",
        "path": "gmp/AUTHORS",
        "sha256": "da5870e2f0482c5dc15b4cfed8bbfb51ce1279c8f8fc52bdb8c13c7cee949c32"
    },
    {
        "component": "unistring",
        "url": "https://ftp.gnu.org/gnu/libunistring/libunistring-1.3.tar.xz",
        "path": "unistring/COPYING",
        "sha256": "8ceb4b9ee5adedde47b31e975c1d90c73ad27b6b165a1dcd80c7c545eb65b903"
    },
    {
        "component": "unistring",
        "url": "https://ftp.gnu.org/gnu/libunistring/libunistring-1.3.tar.xz",
        "path": "unistring/COPYING.LIB",
        "sha256": "a853c2ffec17057872340eee242ae4d96cbf2b520ae27d903e1b2fef1a5f9d1c"
    },
    {
        "component": "unistring",
        "url": "https://ftp.gnu.org/gnu/libunistring/libunistring-1.3.tar.xz",
        "path": "unistring/AUTHORS",
        "sha256": "9877ee5d24b5fa059fcc3ff2f4af36918f7c5676de000b9cb5ec11efa6aac149"
    },
    {
        "component": "tasn1",
        "url": "https://ftp.gnu.org/gnu/libtasn1/libtasn1-4.20.0.tar.gz",
        "path": "tasn1/COPYING",
        "sha256": "3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986"
    },
    {
        "component": "tasn1",
        "url": "https://ftp.gnu.org/gnu/libtasn1/libtasn1-4.20.0.tar.gz",
        "path": "tasn1/COPYING.LESSERv2",
        "sha256": "20e50fe7aae3e56378ebf0417d9de904f55a0e61e4df315333e632a4d3555d95"
    },
    {
        "component": "tasn1",
        "url": "https://ftp.gnu.org/gnu/libtasn1/libtasn1-4.20.0.tar.gz",
        "path": "tasn1/AUTHORS",
        "sha256": "cd4895d09bb91e7164ac3515c607367e3f06acd0a60abb0e16766c59bc24460f"
    }
]
LICENSE_ARCHIVES = {
    "https://ftp.gnu.org/gnu/gmp/gmp-6.3.0.tar.xz": {
        "cache": "gmp.tar.xz",
        "prefix": "gmp-6.3.0/",
        "sha256": "a3c2b80201b89e68616f4ad30bc66aee4927c3ce50e33929ca819d5c43538898"
    },
    "https://ftp.gnu.org/gnu/libunistring/libunistring-1.3.tar.xz": {
        "cache": "unistring.tar.xz",
        "prefix": "libunistring-1.3/",
        "sha256": "f245786c831d25150f3dfb4317cda1acc5e3f79a5da4ad073ddca58886569527"
    },
    "https://ftp.gnu.org/gnu/libtasn1/libtasn1-4.20.0.tar.gz": {
        "cache": "tasn1.tar.gz",
        "prefix": "libtasn1-4.20.0/",
        "sha256": "92e0e3bd4c02d4aeee76036b2ddd83f0c732ba4cda5cb71d583272b23587a76c"
    }
}


def run(*args):
    return subprocess.run([str(a) for a in args], check=True, text=True,
                          stdout=subprocess.PIPE).stdout


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def download(name):
    url, digest = SOURCES[name]
    return download_source(name, url, digest)


def download_source(name, url, digest):
    target = CACHE / name
    target.parent.mkdir(parents=True, exist_ok=True)
    if not target.exists():
        temporary = target.with_name(target.name + ".part")
        print(f"Downloading {name}", flush=True)
        subprocess.run(["curl", "--fail", "--location", "--retry", "3",
                        "--output", str(temporary), url], check=True)
        if sha256(temporary) != digest:
            raise RuntimeError(f"SHA256 mismatch: {temporary}")
        temporary.rename(target)
    if sha256(target) != digest:
        raise RuntimeError(f"SHA256 mismatch: {target}; remove the invalid cache explicitly")
    return target


def prepare_addons():
    """Supply the exact local MSI names appwiz.cpl looks up before offering a download.

    Versions, architecture names and package hashes match CrossOver 26.3's
    sources/wine/dlls/appwiz.cpl/addons.c. Its MONO_ARCH is x86 for both x86 and
    x86_64 Wine; Gecko uses the x86_64 MSI for this runtime.
    """
    records = {}
    for component, addon in ADDONS.items():
        name = addon["package"]
        cached = download(name)
        target = RUNTIME / "share/wine" / component / name
        target.parent.mkdir(parents=True, exist_ok=True)
        temporary = target.with_name(target.name + ".new")
        shutil.copy2(cached, temporary)
        if sha256(temporary) != SOURCES[name][1]:
            raise RuntimeError(f"Copied addon SHA256 mismatch: {temporary}")
        temporary.replace(target)
        licenses = {}
        for filename, source_name in addon["licenses"].items():
            source = download(source_name)
            destination = RUNTIME / "share/licenses/addons" / component / filename
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
            licenses[filename] = {"url": SOURCES[source_name][0], "sha256": sha256(destination)}
        records[component] = {
            "version": addon["version"], "file": str(target.relative_to(RUNTIME)),
            "url": SOURCES[name][0], "sha256": sha256(target), "size": target.stat().st_size,
            "licenses": licenses,
        }
        print(f"Verified offline {component} package: {target}", flush=True)
    manifest = RUNTIME / "share/licenses/addons/manifest.json"
    manifest.write_text(json.dumps({
        "expected_by": "CrossOver 26.3.0 sources/wine/dlls/appwiz.cpl/addons.c",
        "lookup": "WINEDATADIR/{mono,gecko}/<package filename>",
        "validation": "Official MSI SHA256 and copied bytes verified; installers have not been run",
        "addons": records,
    }, indent=2) + "\n")


def prepare_licenses():
    """Preserve pinned upstream texts missing from the binary dependency bundle."""
    destination = RUNTIME / "share/licenses/dependencies"
    for record in LICENSE_FILES:
        relative = record["path"]
        if record["url"] in LICENSE_ARCHIVES:
            source = LICENSE_ARCHIVES[record["url"]]
            archive = download_source("license-sources/" + source["cache"], record["url"], source["sha256"])
            name = source["prefix"] + PurePosixPath(relative).name
            cached = CACHE / "license-sources" / relative
            cached.parent.mkdir(parents=True, exist_ok=True)
            with tarfile.open(archive) as package:
                member = package.getmember(name)
                if not member.isfile():
                    raise RuntimeError(f"License archive member is not a file: {name}")
                with package.extractfile(member) as stream, cached.open("wb") as output:
                    shutil.copyfileobj(stream, output)
            if sha256(cached) != record["sha256"]:
                raise RuntimeError(f"License SHA256 mismatch: {name}")
        else:
            cached = download_source("license-sources/" + relative, record["url"], record["sha256"])
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(cached, target)
    manifest = {"files": LICENSE_FILES, "archives": LICENSE_ARCHIVES,
                "binary_source": SOURCES["wine-staging-11.16-osx64.tar.xz"],
                "binary_source_recipes": "https://github.com/Gcenx/macports-wine",
                "notes": "Pinned upstream license texts; GStreamer component texts are preserved separately from its SDK."}
    (destination / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"Preserved {len(LICENSE_FILES)} additional upstream license texts: {destination}")


def extract_selected(archive, prefix, destination, accept):
    """Use tarfile for archive parsing and copy only explicitly selected members."""
    with tarfile.open(archive) as package:
        for member in package:
            if not member.name.startswith(prefix):
                continue
            relative = PurePosixPath(member.name[len(prefix):])
            if relative.is_absolute() or ".." in relative.parts or not accept(relative):
                continue
            target = destination.joinpath(*relative.parts)
            if member.isdir():
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            if member.issym():
                link = PurePosixPath(member.linkname)
                if link.is_absolute() or ".." in link.parts:
                    raise RuntimeError(f"Unexpected archive symlink: {member.name}")
                if target.is_symlink():
                    target.unlink()
                target.symlink_to(member.linkname)
            elif member.isfile():
                if target.is_symlink():
                    target.unlink()
                with package.extractfile(member) as source, target.open("wb") as output:
                    shutil.copyfileobj(source, output)
                target.chmod(member.mode & 0o777)
            else:
                raise RuntimeError(f"Unsupported archive member: {member.name}")


def linked_libraries(path):
    # otool is the system Mach-O parser; preserve spaces in framework paths.
    return [line.strip().split(" (compatibility version", 1)[0]
            for line in run("otool", "-arch", "x86_64", "-L", path).splitlines()[1:]]


def macho(path):
    return "Mach-O" in run("file", "-b", path)


def system_library(name):
    return name.startswith(("/System/Library/", "/usr/lib/"))


def collect_closure(source, roots, destination):
    pending = list(roots)
    copied = set()
    while pending:
        name = pending.pop()
        path = source / name
        if not path.exists():
            raise RuntimeError(f"Missing dependency: {path}")
        resolved = path.resolve()
        if resolved.name in copied:
            continue
        copied.add(resolved.name)
        destination.mkdir(parents=True, exist_ok=True)
        shutil.copy2(resolved, destination / resolved.name)
        for alias in source.glob("*.dylib"):
            if alias.resolve() == resolved and alias.name != resolved.name:
                target = destination / alias.name
                if target.is_symlink():
                    target.unlink()
                target.symlink_to(resolved.name)
        for dependency in linked_libraries(resolved):
            if not system_library(dependency):
                child = Path(dependency).name
                if child != resolved.name:
                    pending.append(child)


def relocate(paths, library_dir):
    """Make each image resolve its dependency closure beside this runtime."""
    records = []
    for path in sorted(set(paths)):
        if path.is_symlink() or not path.is_file() or not macho(path):
            continue
        architectures = run("lipo", "-archs", path).strip().split()
        if "x86_64" not in architectures:
            raise RuntimeError(f"No x86_64 slice: {path}: {architectures}")
        if architectures != ["x86_64"]:
            temporary = path.with_name(path.name + ".x86_64")
            run("lipo", path, "-thin", "x86_64", "-output", temporary)
            temporary.replace(path)
        changes = []
        for dependency in linked_libraries(path):
            if system_library(dependency):
                continue
            if path.suffix == ".dylib" and Path(dependency).name == path.name:
                continue  # otool -L includes a dylib's own LC_ID_DYLIB.
            target = library_dir / Path(dependency).name
            if not target.exists():
                raise RuntimeError(f"Unresolved {path}: {dependency}")
            relative = os.path.relpath(target, path.parent)
            changes.extend(["-change", dependency, "@loader_path/" + relative])
        if path.suffix == ".dylib":
            changes.extend(["-id", "@rpath/" + path.name])
        if changes:
            run("install_name_tool", *changes, path)
        run("codesign", "--force", "--sign", "-", path)
        records.append({"path": str(path.relative_to(DEST)), "sha256": sha256(path),
                        "architectures": ["x86_64"], "dependencies": linked_libraries(path)})
    return records


def base_dependencies():
    source = DEST / ".work/gcenx"
    extract_selected(download("wine-staging-11.16-osx64.tar.xz"),
                     "Wine Staging.app/Contents/Resources/wine/", source,
                     lambda p: (len(p.parts) == 2 and p.parts[0] == "lib"
                                and p.suffix == ".dylib")
                     or p.parts[:3] == ("share", "wine", "fonts"))
    collect_closure(source / "lib", ["libfreetype.6.dylib", "libgnutls.30.dylib",
                                     "libSDL2-2.0.0.dylib"], RUNTIME / "lib")
    shutil.copytree(source / "share/wine/fonts", RUNTIME / "share/wine/fonts", dirs_exist_ok=True)
    extract_selected(download("dxmt-v0.80-builtin.tar.gz"), "v0.80/", RUNTIME / "lib/dxmt",
                     lambda p: bool(p.parts) and p.parts[0] in ("x86_64-unix", "x86_64-windows"))
    licenses = RUNTIME / "share/licenses"
    licenses.mkdir(parents=True, exist_ok=True)
    shutil.copy2(download("DXMT-LICENSE"), licenses / "DXMT-MIT.txt")
    records = relocate((RUNTIME / "lib").glob("*.dylib"), RUNTIME / "lib")
    # These two Wine ABI imports are supplied by our freshly built core.
    for path in (RUNTIME / "lib/dxmt/x86_64-unix").iterdir():
        if "x86_64" not in run("lipo", "-archs", path).split():
            raise RuntimeError(f"DXMT has no x86_64 slice: {path}")
        external = [d for d in linked_libraries(path) if not system_library(d)
                    and d not in ("@rpath/winemetal.so", "@rpath/winemac.so", "@rpath/ntdll.so")]
        if external:
            raise RuntimeError(f"Unexpected DXMT dependency: {path}: {external}")
    return records


def usb_build_environment():
    return {
        "USB_CFLAGS": f"-I{shlex.quote(str(DEST / 'sdk/include/libusb-1.0'))}",
        "USB_LIBS": f"-L{shlex.quote(str(RUNTIME / 'lib'))} -lusb-1.0",
    }


def prepare_usb():
    """Build the pinned official release as x86_64; no Homebrew libraries are linked."""
    archive_name = "libusb-1.0.29.tar.bz2"
    archive = download(archive_name)
    source = DEST / ".work/libusb-source"
    build = DEST / ".work/libusb-build"
    installed = DEST / ".work/libusb-install"
    extract_selected(archive, "libusb-1.0.29/", source, lambda p: True)
    build.mkdir(parents=True, exist_ok=True)
    environment = {key: value for key, value in os.environ.items()
                   if key not in {"CC", "CXX", "OBJC", "CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS", "LIBS",
                                  "CPATH", "LIBRARY_PATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
                                  "OBJC_INCLUDE_PATH", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR", "SDKROOT", "ARCHFLAGS"}
                   and not key.startswith("DYLD_")}
    environment.update({"CC": "clang -arch x86_64", "CFLAGS": "-O2 -g0 -mmacosx-version-min=10.15",
                        "LDFLAGS": "-arch x86_64 -mmacosx-version-min=10.15"})
    configure = [str(source / "configure"), "--build=x86_64-apple-darwin", "--host=x86_64-apple-darwin",
                 "--prefix=" + str(installed), "--enable-shared", "--disable-static",
                 "--disable-dependency-tracking", "--disable-tests-build", "--disable-examples-build"]
    with (DEST / "libusb-build.log").open("w") as log:
        for command in (configure, ["make", "-j4"], ["make", "install"]):
            subprocess.run(command, cwd=build, env=environment, check=True, stdout=log, stderr=subprocess.STDOUT)
    collect_closure(installed / "lib", ["libusb-1.0.0.dylib"], RUNTIME / "lib")
    header_dir = DEST / "sdk/include/libusb-1.0"
    shutil.copytree(installed / "include/libusb-1.0", header_dir, dirs_exist_ok=True)
    records = relocate((RUNTIME / "lib").glob("libusb*.dylib"), RUNTIME / "lib")
    license_dir = RUNTIME / "share/licenses/dependencies/libusb"
    license_dir.mkdir(parents=True, exist_ok=True)
    notices = {}
    for name in ("COPYING", "AUTHORS"):
        shutil.copy2(source / name, license_dir / name)
        notices[name] = sha256(license_dir / name)
    probe = ("import ctypes,sys; f=ctypes.CDLL(sys.argv[1]).libusb_get_version; "
             "f.restype=ctypes.POINTER(ctypes.c_uint16); print('.'.join(map(str,f()[:3])))")
    version = run("arch", "-x86_64", "/usr/bin/python3", "-c", probe,
                  RUNTIME / "lib/libusb-1.0.0.dylib").strip()
    if version != "1.0.29":
        raise RuntimeError(f"Unexpected x86_64 libusb version: {version}")
    manifest = {"source": {"url": SOURCES[archive_name][0], "sha256": SOURCES[archive_name][1]},
                "configure": configure[1:], "compiler": run("clang", "-arch", "x86_64", "--version"),
                "validation_host_macos": run("sw_vers", "-productVersion").strip(),
                "environment": {key: environment[key] for key in ("CC", "CFLAGS", "LDFLAGS")},
                "images": records, "license_files": notices,
                "header_sha256": sha256(header_dir / "libusb.h"),
                "validation": f"x86_64 ctypes dlopen and libusb_get_version returned {version}"}
    (DEST / "libusb-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"x86_64 libusb {version} prepared: {RUNTIME / 'lib/libusb-1.0.0.dylib'}", flush=True)


def expand_pkg(name):
    archive = download(name)
    target = DEST / ".work" / name.removesuffix(".pkg")
    marker = target / ".expanded-sha256"
    if marker.exists() and marker.read_text().strip() == SOURCES[name][1]:
        return target
    if target.exists():
        raise RuntimeError(f"Incomplete package expansion: remove {target} explicitly before retrying")
    print(f"Expanding {name} (no installer scripts are run)", flush=True)
    run("pkgutil", "--expand-full", archive, target)
    marker.write_text(SOURCES[name][1] + "\n")
    return target


def prepare_gstreamer():
    runtime_pkg = expand_pkg("gstreamer-1.0-1.28.7-universal.pkg")
    devel_pkg = expand_pkg("gstreamer-1.0-devel-1.28.7-universal.pkg")
    source = DEST / ".work/gstreamer-pool"
    source.mkdir(parents=True, exist_ok=True)
    plugins = {}
    tools = {}
    for payload in sorted(runtime_pkg.glob("*.pkg/Payload")):
        for path in (payload / "lib").glob("*.dylib"):
            target = source / path.name
            if target.exists() or target.is_symlink():
                if target.resolve() != path.resolve() and sha256(target) != sha256(path):
                    raise RuntimeError(f"Duplicate GStreamer library: {path.name}")
            else:
                target.symlink_to(path.resolve())
        for path in (payload / "lib/gstreamer-1.0").glob("*.dylib"):
            if path.name in plugins and sha256(plugins[path.name]) != sha256(path):
                raise RuntimeError(f"Duplicate GStreamer plugin: {path.name}")
            plugins[path.name] = path
        for name in ("bin/gst-inspect-1.0", "bin/gst-launch-1.0",
                     "libexec/gstreamer-1.0/gst-plugin-scanner"):
            if (payload / name).is_file():
                tools[name] = payload / name
    keep_plugins = """
        coreelements typefindfunctions app playback videoconvertscale videofilter
        audioconvert audioresample volume rawparse pbtypes deinterlace isomp4
        matroska avi ogg flv asf mpegtsdemux mpegpsdemux id3demux apetag audioparsers
        videoparsersbad vorbis theora opus flac mpg123 dav1d libav wavparse applemedia
    """.split()
    plugin_dir = RUNTIME / "lib/gstreamer-1.0"
    plugin_dir.mkdir(parents=True, exist_ok=True)
    dependency_roots = ["libgstreamer-1.0.0.dylib", "libgstvideo-1.0.0.dylib",
                        "libgstaudio-1.0.0.dylib", "libgsttag-1.0.0.dylib",
                        "libgstapp-1.0.0.dylib", "libgstbase-1.0.0.dylib",
                        "libgobject-2.0.0.dylib", "libglib-2.0.0.dylib"]
    images = []
    for name in keep_plugins:
        filename = f"libgst{name}.dylib"
        path = plugins[filename]
        destination = plugin_dir / filename
        shutil.copy2(path, destination)
        images.append(destination)
        dependency_roots.extend(Path(d).name for d in linked_libraries(path)
                                if not system_library(d) and Path(d).name != filename)
    for name in ("bin/gst-inspect-1.0", "bin/gst-launch-1.0",
                 "libexec/gstreamer-1.0/gst-plugin-scanner"):
        path = tools[name]
        destination = RUNTIME / "libexec" / Path(name).name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, destination)
        images.append(destination)
        dependency_roots.extend(Path(d).name for d in linked_libraries(path)
                                if not system_library(d))
    libraries = RUNTIME / "lib/gstreamer-deps"
    collect_closure(source, dependency_roots, libraries)
    images.extend(libraries.glob("*.dylib"))
    records = relocate(images, libraries)
    sdk = DEST / "sdk"
    licenses = RUNTIME / "share/licenses/gstreamer-1.28.7"
    for payload in sorted(devel_pkg.glob("*.pkg/Payload")):
        if (payload / "share/licenses").is_dir():
            shutil.copytree(payload / "share/licenses", licenses, dirs_exist_ok=True)
        if payload.parent.name.startswith(("base-system-1.0-devel-", "gstreamer-1.0-core-devel-")):
            if (payload / "include").is_dir():
                shutil.copytree(payload / "include", sdk / "include", dirs_exist_ok=True)
            if (payload / "lib/glib-2.0/include").is_dir():
                shutil.copytree(payload / "lib/glib-2.0/include", sdk / "lib/glib-2.0/include",
                                dirs_exist_ok=True)
    shutil.copy2(runtime_pkg / "Resources/license.txt", licenses / "INSTALLER-LICENSE.txt")
    required_headers = [sdk / "include/gstreamer-1.0/gst/gst.h",
                        sdk / "include/glib-2.0/glib.h",
                        sdk / "lib/glib-2.0/include/x86_64/glibconfig.h",
                        Path("/opt/homebrew/opt/freetype/include/freetype2/ft2build.h"),
                        Path("/opt/homebrew/opt/gnutls/include/gnutls/gnutls.h"),
                        Path("/opt/homebrew/opt/sdl2/include/SDL2/SDL.h")]
    for path in required_headers:
        if not path.is_file():
            raise RuntimeError(f"Required development header missing: {path}")
    include = sdk / "include"
    link_root = f"-L{shlex.quote(str(RUNTIME / 'lib'))}"
    link_gst = f"-L{shlex.quote(str(libraries))}"
    environment = {
        **usb_build_environment(),
        "FREETYPE_CFLAGS": "-I/opt/homebrew/opt/freetype/include/freetype2",
        "FREETYPE_LIBS": f"{link_root} -lfreetype",
        "GNUTLS_CFLAGS": "-I/opt/homebrew/opt/gnutls/include",
        "GNUTLS_LIBS": f"{link_root} -lgnutls",
        "SDL2_CFLAGS": "-I/opt/homebrew/opt/sdl2/include/SDL2 -D_THREAD_SAFE",
        "SDL2_LIBS": f"{link_root} -lSDL2",
        "GSTREAMER_CFLAGS": " ".join(f"-I{shlex.quote(str(p))}" for p in
                                      (include / "gstreamer-1.0", include / "glib-2.0",
                                       sdk / "lib/glib-2.0/include")),
        "GSTREAMER_LIBS": f"{link_gst} -lgstvideo-1.0 -lgstaudio-1.0 -lgstbase-1.0 "
                          "-lgsttag-1.0 -lgstreamer-1.0 -lgobject-2.0 -lglib-2.0",
        "LDFLAGS": f"{link_root} {link_gst} -Wl,-rpath,{shlex.quote(str(RUNTIME / 'lib'))} "
                   f"-Wl,-rpath,{shlex.quote(str(libraries))}",
    }
    runtime_env = {
        "GST_PLUGIN_SYSTEM_PATH_1_0": str(plugin_dir),
        "GST_PLUGIN_PATH_1_0": str(plugin_dir),
        "GST_PLUGIN_SCANNER_1_0": str(RUNTIME / "libexec/gst-plugin-scanner"),
    }
    verification_env = os.environ | runtime_env | {
        "GST_REGISTRY_1_0": str(DEST / ".work/gst-registry-x86_64.bin"),
    }
    validations = {}
    for element in ("decodebin", "qtdemux", "h264parse", "avdec_h264", "vtdec"):
        completed = subprocess.run(["arch", "-x86_64", str(RUNTIME / "libexec/gst-inspect-1.0"), element],
                                   env=verification_env, check=True, text=True, capture_output=True)
        validations[element] = completed.stdout
    with tempfile.TemporaryDirectory(prefix="relocation check ", dir=DEST / ".work") as temporary:
        relocated = Path(temporary) / "runtime"
        shutil.copytree(RUNTIME, relocated, symlinks=True)
        relocated_env = os.environ | {
            "GST_PLUGIN_SYSTEM_PATH_1_0": str(relocated / "lib/gstreamer-1.0"),
            "GST_PLUGIN_PATH_1_0": str(relocated / "lib/gstreamer-1.0"),
            "GST_PLUGIN_SCANNER_1_0": str(relocated / "libexec/gst-plugin-scanner"),
            "GST_REGISTRY_1_0": str(Path(temporary) / "gst-registry.bin"),
        }
        for element in ("avdec_h264", "vtdec"):
            completed = subprocess.run(["arch", "-x86_64", str(relocated / "libexec/gst-inspect-1.0"), element],
                                       env=relocated_env, check=True, text=True, capture_output=True)
            if str(relocated / "lib/gstreamer-1.0") not in completed.stdout:
                raise RuntimeError(f"Relocation loaded an unexpected plugin: {element}")
        validations["relocation"] = "H.264 software/hardware plugins load from a copied path containing spaces"
    (DEST / "gstreamer-validation.json").write_text(json.dumps(validations, indent=2) + "\n")
    (DEST / "gstreamer-manifest.json").write_text(json.dumps({
        "sources": SOURCES, "images": records, "plugins": keep_plugins,
        "headers": {str(p): sha256(p) for p in required_headers},
        "validation": "x86_64 gst-inspect loads decodebin, MP4 and H.264 software/hardware decoders",
    }, indent=2) + "\n")
    (DEST / "runtime-env.json").write_text(json.dumps(runtime_env, indent=2) + "\n")
    # Publish only after the complete video-capable dependency closure validates.
    (DEST / "build-env.json").write_text(json.dumps(environment, indent=2) + "\n")
    print(f"Complete build environment: {DEST / 'build-env.json'}", flush=True)


def check_shared_moltenvk(patched):
    """Check ABI and runtime loading on a disposable copy of prepared dependencies."""
    patched = patched.resolve(strict=True)
    consumers = [Path("lib/gstreamer-deps/libgstvulkan-1.0.0.dylib"),
                 Path("lib/gstreamer-1.0/libgstapplemedia.dylib")]
    required = set()
    for relative in consumers:
        required.update(line.split()[-1] for line in run("nm", "-u", RUNTIME / relative).splitlines()
                        if line.split() and line.split()[-1].startswith("_vk"))
    exports = {line.split()[-1] for line in run("nm", "-gU", patched).splitlines() if line.split()}
    missing = sorted(required - exports)
    if missing:
        raise RuntimeError(f"Patched MoltenVK lacks GStreamer imports: {missing}")
    identity = run("otool", "-L", patched).splitlines()[1].strip()
    if "compatibility version 1.0.0, current version 1.0.0" not in identity:
        raise RuntimeError(f"Unexpected MoltenVK ABI identity: {identity}")
    with tempfile.TemporaryDirectory(prefix="shared MoltenVK check ", dir=DEST / ".work") as temporary:
        relocated = Path(temporary) / "runtime"
        shutil.copytree(RUNTIME, relocated, symlinks=True)
        shutil.copy2(patched, relocated / "lib/libMoltenVK.dylib")
        changes = {
            consumers[0]: ("@loader_path/libMoltenVK.dylib", "@loader_path/../libMoltenVK.dylib"),
            consumers[1]: ("@loader_path/../gstreamer-deps/libMoltenVK.dylib",
                           "@loader_path/../libMoltenVK.dylib"),
        }
        for relative, (old, new) in changes.items():
            if old not in linked_libraries(relocated / relative):
                raise RuntimeError(f"Unexpected MoltenVK import: {relative}")
            run("install_name_tool", "-change", old, new, relocated / relative)
            run("codesign", "--force", "--sign", "-", relocated / relative)
        (relocated / "lib/gstreamer-deps/libMoltenVK.dylib").unlink()
        environment = os.environ | {
            "GST_PLUGIN_SYSTEM_PATH_1_0": str(relocated / "lib/gstreamer-1.0"),
            "GST_PLUGIN_PATH_1_0": str(relocated / "lib/gstreamer-1.0"),
            "GST_PLUGIN_SCANNER_1_0": str(relocated / "libexec/gst-plugin-scanner"),
            "GST_REGISTRY_1_0": str(Path(temporary) / "gst-registry.bin"),
            "DYLD_PRINT_LIBRARIES": "1",
        }
        inspector = relocated / "libexec/gst-inspect-1.0"
        if run("lipo", "-archs", inspector).strip() != "x86_64":
            raise RuntimeError(f"Shared MoltenVK check requires an x86_64 inspector: {inspector}")
        # /usr/bin/arch is protected and removes DYLD_* variables before exec.
        # This thinned x86_64 executable enters Rosetta directly.
        completed = subprocess.run([str(inspector), "vtdec"],
                                   env=environment, check=True, text=True, capture_output=True)
        moltenvk_loads = [line for line in completed.stderr.splitlines() if "libMoltenVK.dylib" in line]
        if not moltenvk_loads or any("gstreamer-deps/libMoltenVK.dylib" in line for line in moltenvk_loads):
            raise RuntimeError(f"Unexpected MoltenVK loader evidence: {moltenvk_loads}")
        report = {"patched": str(patched), "sha256": sha256(patched), "identity": identity,
                  "required_vulkan_symbols": sorted(required), "missing_symbols": missing,
                  "x86_64_vtdec_load": "passed", "loaded_images": moltenvk_loads,
                  "scope": "ABI and plugin loading; real video playback remains an integration check"}
    (DEST / "shared-moltenvk-validation.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"Shared patched MoltenVK: {len(required)} imports present, x86_64 vtdec loads successfully")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    stages = parser.add_mutually_exclusive_group()
    stages.add_argument("--base-only", action="store_true")
    stages.add_argument("--usb-only", action="store_true",
                        help="build libusb and update the existing complete build environment")
    stages.add_argument("--licenses-only", action="store_true",
                        help="add license texts without modifying prepared runtime libraries")
    stages.add_argument("--addons-only", action="store_true",
                        help="add pinned Mono/Gecko MSI packages and licenses without rebuilding dependencies")
    stages.add_argument("--check-shared-moltenvk", type=Path,
                        help="check a patched library using a disposable runtime copy")
    args = parser.parse_args()
    CACHE.mkdir(parents=True, exist_ok=True)
    DEST.mkdir(parents=True, exist_ok=True)
    if args.addons_only:
        prepare_addons()
        return
    if args.licenses_only:
        prepare_licenses()
        return
    if args.check_shared_moltenvk:
        check_shared_moltenvk(args.check_shared_moltenvk)
        return
    if args.usb_only:
        environment_path = DEST / "build-env.json"
        environment = json.loads(environment_path.read_text())
        prepare_usb()
        environment.update(usb_build_environment())
        environment_path.write_text(json.dumps(environment, indent=2) + "\n")
        return
    records = base_dependencies()
    prepare_usb()
    prepare_licenses()
    prepare_addons()
    (DEST / "base-manifest.json").write_text(json.dumps({"sources": SOURCES, "images": records}, indent=2) + "\n")
    print(f"Base dependencies ready: {RUNTIME}", flush=True)
    if not args.base_only:
        prepare_gstreamer()


if __name__ == "__main__":
    main()
