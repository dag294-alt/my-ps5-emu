#!/usr/bin/env python3
"""Pack a PS4/PS5 game dump folder into a macOS .app for my-ps5-emu.

The nxnative shape, for this project: one command takes a dump
folder (eboot.bin at its root) and produces "<Title>.app" in
build/games/, using the same bundle layout as the hand-built
Marvel's Wolverine app:

  <Title>.app/Contents/MacOS/GameRuntime      (the runtime binary)
  <Title>.app/Contents/Resources/Game/        (the dump itself)
  <Title>.app/Contents/Resources/Game.icns    (from sce_sys/icon0.png)
  <Title>.app/Contents/Info.plist             (from the dump metadata)

Metadata comes from sce_sys/param.json (PS5: titleId,
localizedParameters titleName, contentVersion) or sce_sys/param.sfo
(PS4: TITLE_ID, TITLE, APP_VER). Packaging is universal; whether a
given game runs depends on the runtime's HLE coverage for that
title, which is per game.

Run on the Mac:
  python3 scripts/package_game_app.py <dump-folder>
  python3 scripts/package_game_app.py <dump-folder> --link   # symlink, no copy
  python3 scripts/package_game_app.py <dump-folder> --dry-run
"""
import argparse
import json
import plistlib
import shutil
import struct
import subprocess
import sys
from pathlib import Path

REPO = Path("/Users/DAG294/my-ps5-emu")
DEFAULT_OUTPUT = REPO / "build" / "games"
DEFAULT_RUNTIME = (DEFAULT_OUTPUT / "Marvel's Wolverine.app" / "Contents"
                   / "MacOS" / "GameRuntime")


def parse_param_sfo(path):
    """Minimal param.sfo (PSF) reader: returns {key: str|int}."""
    data = path.read_bytes()
    if data[:4] != b"\x00PSF":
        raise ValueError("not a param.sfo")
    _ver, key_off, data_off, count = struct.unpack_from("<IIII", data, 4)
    out = {}
    for i in range(count):
        koff, fmt, plen, _pmax, doff = struct.unpack_from("<HHIII", data, 20 + i * 16)
        kend = data.index(b"\x00", key_off + koff)
        key = data[key_off + koff:kend].decode("ascii", "replace")
        raw = data[data_off + doff:data_off + doff + plen]
        if fmt == 0x0404:
            out[key] = struct.unpack("<I", raw[:4])[0]
        else:
            out[key] = raw.split(b"\x00")[0].decode("utf-8", "replace")
    return out


def read_metadata(dump):
    """Return (title, title_id, version) from the dump's sce_sys."""
    sce_sys = dump / "sce_sys"
    pj = sce_sys / "param.json"
    if pj.exists():
        d = json.loads(pj.read_text(encoding="utf-8"))
        loc = d.get("localizedParameters", {})
        lang = loc.get("defaultLanguage", "en-US")
        title = (loc.get(lang, {}).get("titleName")
                 or loc.get("en-US", {}).get("titleName"))
        return title, d.get("titleId"), (d.get("contentVersion")
                                         or d.get("masterVersion"))
    sf = sce_sys / "param.sfo"
    if sf.exists():
        d = parse_param_sfo(sf)
        return d.get("TITLE"), d.get("TITLE_ID"), d.get("APP_VER")
    return None, None, None


def safe_name(title):
    bad = '/:\\?%*|"<>'
    return "".join("_" if c in bad else c for c in title).strip() or "Game"


def make_icns(icon_png, dest_icns):
    """icon0.png -> Game.icns via sips + iconutil (Mac tools)."""
    iconset = dest_icns.with_suffix(".iconset")
    try:
        iconset.mkdir(exist_ok=True)
        sizes = [(16, ""), (16, "@2x"), (32, ""), (32, "@2x"), (128, ""),
                 (128, "@2x"), (256, ""), (256, "@2x"), (512, ""),
                 (512, "@2x")]
        for px, suffix in sizes:
            real = px * (2 if suffix else 1)
            out = iconset / f"icon_{px}x{px}{suffix}.png"
            subprocess.run(["sips", "-z", str(real), str(real),
                            str(icon_png), "--out", str(out)],
                           check=True, capture_output=True)
        subprocess.run(["iconutil", "-c", "icns", str(iconset),
                        "-o", str(dest_icns)], check=True, capture_output=True)
        return True
    except (subprocess.CalledProcessError, FileNotFoundError):
        return False
    finally:
        shutil.rmtree(iconset, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dump", type=Path, help="dump folder with eboot.bin at its root")
    ap.add_argument("--output", type=Path, default=DEFAULT_OUTPUT,
                    help=f"where the .app goes (default {DEFAULT_OUTPUT})")
    ap.add_argument("--runtime", type=Path, default=DEFAULT_RUNTIME,
                    help="built GameRuntime binary to bundle")
    ap.add_argument("--name", help="override the app/title name")
    ap.add_argument("--link", action="store_true",
                    help="symlink the dump into the bundle instead of copying it")
    ap.add_argument("--force", action="store_true", help="overwrite an existing .app")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the plan and the Info.plist, change nothing")
    args = ap.parse_args()

    dump = args.dump.expanduser().resolve()
    if not (dump / "eboot.bin").exists():
        print(f"ABORT: no eboot.bin in {dump} — not a game dump folder")
        return 1
    title, title_id, version = read_metadata(dump)
    title = args.name or title or dump.name
    title_id = title_id or "UNKNOWN000"
    version = str(version or "01.00")
    app = args.output / f"{safe_name(title)}.app"
    bundle_id = f"local.my-ps5-emu.{title_id}"

    print(f"title:    {title}")
    print(f"title id: {title_id}")
    print(f"version:  {version}")
    print(f"app:      {app}")
    print(f"mode:     {'link' if args.link else 'copy'}"
          f"{' (dry run)' if args.dry_run else ''}")

    plist = {
        "CFBundleDisplayName": title,
        "CFBundleExecutable": "GameRuntime",
        "CFBundleIdentifier": bundle_id,
        "CFBundleName": title,
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": "1",
        "NSHighResolutionCapable": True,
        "PS5GameBundle": True,
    }
    icon = dump / "sce_sys" / "icon0.png"
    if icon.exists():
        plist["CFBundleIconFile"] = "Game.icns"
    if args.dry_run:
        print("\nInfo.plist would be:")
        print(plistlib.dumps(plist).decode())
        return 0

    if not args.runtime.exists():
        print(f"ABORT: runtime binary not found at {args.runtime}\n"
              "Build first (cmake --preset bbcpu-release, then "
              "cmake --build build/bbcpu-release) or pass --runtime.")
        return 1
    if app.exists():
        if not args.force:
            print(f"ABORT: {app} already exists (use --force to replace it)")
            return 1
        shutil.rmtree(app)

    contents = app / "Contents"
    macos = contents / "MacOS"
    resources = contents / "Resources"
    macos.mkdir(parents=True)
    resources.mkdir(parents=True)

    shutil.copy2(args.runtime, macos / "GameRuntime")
    (macos / "GameRuntime").chmod(0o755)

    game_dest = resources / "Game"
    if args.link:
        game_dest.symlink_to(dump, target_is_directory=True)
    else:
        shutil.copytree(dump, game_dest)

    if icon.exists() and make_icns(icon, resources / "Game.icns"):
        print("icon:     Game.icns built from sce_sys/icon0.png")
    elif icon.exists():
        del plist["CFBundleIconFile"]
        print("icon:     skipped (sips/iconutil unavailable)")
    with open(contents / "Info.plist", "wb") as f:
        plistlib.dump(plist, f)

    r = subprocess.run(["codesign", "--force", "--deep", "--sign", "-",
                        str(app)], capture_output=True, text=True)
    if r.returncode == 0:
        print("signing:  ad hoc")
    else:
        print(f"signing:  FAILED (app may still launch): {r.stderr.strip()}")

    print(f"\ndone: {app}")
    print(f'launch: open "{app}"')
    return 0


if __name__ == "__main__":
    sys.exit(main())
