#!/usr/bin/env python3
"""Package an extracted title with the project's native macOS runtime."""
import argparse
import ctypes
import errno
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LIBC = ctypes.CDLL(None, use_errno=True)


def metadata(dump):
    info = dump / "sce_sys"
    if (info / "param.json").is_file():
        param = json.loads((info / "param.json").read_text(encoding="utf-8-sig"))
        locales = param.get("localizedParameters", {})
        title = locales.get(locales.get("defaultLanguage", "en-US"), {}).get("titleName")
        return title or dump.name, param.get("titleId"), param.get("contentVersion")
    if (info / "param.sfo").is_file():
        data = (info / "param.sfo").read_bytes()
        magic, _, keys, values, count = struct.unpack_from("<4s4I", data)
        if magic != b"\0PSF" or not 20 + count * 16 <= keys <= values <= len(data):
            raise ValueError("Invalid param.sfo header")
        strings = {}
        for i in range(count):
            key, fmt, length, _, offset = struct.unpack_from("<HHIII", data, 20 + 16 * i)
            if fmt != 0x0204:
                continue
            end = data.find(b"\0", keys + key, values)
            if end < 0 or values + offset + length > len(data):
                raise ValueError("Invalid string in param.sfo")
            strings[data[keys + key:end]] = data[values + offset:values + offset + length].rstrip(b"\0").decode()
        return strings.get(b"TITLE", dump.name), strings.get(b"TITLE_ID"), strings.get(b"APP_VER")
    return dump.name, None, None


def clone_or_copy(source, destination):
    if not os.path.isfile(source) or os.path.islink(source):
        raise ValueError(f"Expected a regular dump file at {source}")
    if LIBC.clonefile(os.fsencode(source), os.fsencode(destination), 3) == 0:
        return destination
    error = ctypes.get_errno()
    if error not in (errno.EXDEV, errno.ENOTSUP):
        raise OSError(error, os.strerror(error), source)
    return shutil.copy2(source, destination)


def package(dump, output, runtime):
    dump = dump.resolve(strict=True)
    runtime = runtime.resolve(strict=True)
    output = output.absolute()
    if output.suffix.lower() != ".app" or os.path.lexists(output):
        raise ValueError("Choose a new output path ending in .app")
    if output.resolve().is_relative_to(dump):
        raise ValueError("Choose an output location outside the dump")
    if not (dump / "eboot.bin").is_file():
        raise ValueError("The dump must contain eboot.bin")
    backend = subprocess.check_output([runtime, "--native-backend"], text=True).strip()
    if backend != "arm64-bbcpu":
        raise ValueError("Build the bbcpu-debug preset first")
    title, title_id, version = metadata(dump)
    if not title_id:
        with (dump / "eboot.bin").open("rb") as f:
            title_id = hashlib.sha256(f.read(65536)).hexdigest()[:16]
    identifier = "local.my-ps5-emu." + re.sub("[^A-Za-z0-9-]", "-", title_id)
    # A bundle can be moved anywhere. Reject external or absolute links and
    # special files before copying anything from the game tree.
    for path in dump.rglob("*"):
        if path.is_symlink():
            raise ValueError(f"The game bundle requires regular files and directories: {path}")
        if not (path.is_file() or path.is_dir()):
            raise ValueError(f"Unsupported dump entry: {path}")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".game-export-") as temp:
        app = Path(temp) / output.name
        contents = app / "Contents"
        binaries = contents / "MacOS"
        resources = contents / "Resources"
        binaries.mkdir(parents=True)
        resources.mkdir()
        shutil.copy2(runtime, binaries / "GameRuntime")
        print(f"Bundling {title}…", flush=True)
        shutil.copytree(dump, resources / "Game", copy_function=clone_or_copy)
        properties = {
            "CFBundleDisplayName": title, "CFBundleName": title,
            "CFBundleIdentifier": identifier, "CFBundleExecutable": "GameRuntime",
            "CFBundlePackageType": "APPL", "CFBundleVersion": "1",
            "CFBundleShortVersionString": version or "1.0", "PS5GameBundle": True,
            "NSHighResolutionCapable": True,
        }
        icon = resources / "Game/sce_sys/icon0.png"
        if icon.is_file():
            subprocess.run(["/usr/bin/sips", "-z", "512", "512", "-s", "format", "icns",
                            icon, "--out", resources / "Game.icns"], check=True, stdout=subprocess.DEVNULL)
            properties["CFBundleIconFile"] = "Game.icns"
        with (contents / "Info.plist").open("wb") as handle:
            plistlib.dump(properties, handle)
        print("Signing the local app…", flush=True)
        subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", app], check=True)
        # RENAME_EXCL fails if a competing export has published the destination.
        if LIBC.renamex_np(os.fsencode(app), os.fsencode(output), 4) != 0:
            error = ctypes.get_errno()
            raise OSError(error, os.strerror(error), output)
    print(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path)
    parser.add_argument("output", type=Path)
    rel_runtime = ROOT / "build/bbcpu-release/src/app/my_ps5_emu"
    dbg_runtime = ROOT / "build/bbcpu-debug/src/app/my_ps5_emu"
    default_runtime = rel_runtime if rel_runtime.is_file() else dbg_runtime
    parser.add_argument("--runtime", type=Path, default=default_runtime)
    args = parser.parse_args()
    try:
        package(args.dump, args.output, args.runtime)
    except (OSError, ValueError, struct.error, subprocess.SubprocessError) as exc:
        parser.exit(1, f"Export failed: {exc}\n")


if __name__ == "__main__":
    main()
