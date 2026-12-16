#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a bootstrap bundle: launcher + first app as ONE binary for the TE bootloader.

The TE bootloader (and solderless.engineering's firmware utility) write one contiguous image
from 0x20000. A bundle is the launcher padded with 0xFF to 0x10000, then the app, so the app
lands at 0x30000 (docs/CONTRACTS.md §1). The launcher image is capped at 0xF000: the padding
covers the launcher state page (0x2F000), so a flashed bundle leaves it erased, and with no lstate the launcher
boots an app with a valid app tag + sane vectors (CONTRACTS.md §3a/§5, launcher lk_app_ok). The app
is sealed here (sprl_pack.seal), so an unsealed or tagless zephyr.bin is sealed or refused.

  sprl_bundle.py bundle --launcher build/launcher --app build/template -o bundle.bin

Writes bundle.bin and bundle.bin.json (components, offsets, sizes, sha256s, link addresses).
Flash it with solderless's firmware utility, or: te_flash.py bundle.bin --link-addr 0x20000.
Stdlib only.
"""
import argparse
import hashlib
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sprl_pack import (APP_ADDR, APP_SIZE_MAX, SprlError, check_tag, check_vectors,  # noqa: E402
                       link_addr, seal)

LAUNCHER_ADDR = 0x20000          # CONTRACTS.md §1
LAUNCHER_SIZE = APP_ADDR - LAUNCHER_ADDR   # 0x10000: app offset in the bundle
LAUNCHER_MAX = 0xF000            # launcher image cap; its state page is 0x2F000 (CONTRACTS.md §1)
BUNDLE_END = APP_ADDR + APP_SIZE_MAX       # 0xFD000, app settings page starts here
KIND = "sprl-bundle"
FORMAT = 1


def resolve_bin(path: str) -> str:
    """Build dir, its zephyr/ subdir, or a zephyr.bin -> path to zephyr.bin."""
    for cand in (os.path.join(path, "zephyr", "zephyr.bin"), os.path.join(path, "zephyr.bin")):
        if os.path.isdir(path) and os.path.isfile(cand):
            return cand
    if os.path.isfile(path):
        return path
    raise SprlError(f"no zephyr.bin at {path}")


def _part(role, data, link, offset, src=None):
    d = dict(role=role, link_addr=link, offset=offset, size=len(data),
             sha256=hashlib.sha256(data).hexdigest())
    if src:
        d["source"] = src
    return d


def build(launcher: bytes, launcher_link: int, app: bytes, app_link: int,
          launcher_src=None, app_src=None):
    """Returns (bundle bytes, sidecar dict). Raises SprlError."""
    if launcher_link != LAUNCHER_ADDR:
        raise SprlError(f"launcher is linked at {launcher_link:#x}; must be {LAUNCHER_ADDR:#x}")
    if app_link != APP_ADDR:
        raise SprlError(f"app is linked at {app_link:#x}; must be {APP_ADDR:#x} "
                        "(build with -b sp1, without -S sp1-standalone)")
    try:
        check_vectors(launcher, LAUNCHER_ADDR, LAUNCHER_MAX)
    except SprlError as e:
        raise SprlError(f"launcher: {e}") from None
    try:
        app = seal(app)
        check_vectors(app, APP_ADDR, APP_SIZE_MAX)
    except SprlError as e:
        raise SprlError(f"app: {e}") from None
    blob = launcher + b"\xff" * (LAUNCHER_SIZE - len(launcher)) + app
    assert LAUNCHER_ADDR + len(blob) <= BUNDLE_END
    meta = dict(kind=KIND, format=FORMAT, base=LAUNCHER_ADDR, size=len(blob),
                sha256=hashlib.sha256(blob).hexdigest(),
                components=[_part("launcher", launcher, LAUNCHER_ADDR, 0, launcher_src),
                            _part("app", app, APP_ADDR, LAUNCHER_SIZE, app_src)])
    return blob, meta


def verify(blob: bytes, meta: dict) -> None:
    """Check a bundle against its sidecar (used by te_flash). Raises SprlError."""
    try:
        if meta.get("kind") != KIND or meta.get("format") != FORMAT:
            raise SprlError(f"sidecar is not a {KIND} v{FORMAT}")
        if meta["base"] != LAUNCHER_ADDR or meta["size"] != len(blob) or \
                meta["sha256"] != hashlib.sha256(blob).hexdigest():
            raise SprlError("bundle does not match its sidecar (size/sha256/base); rebuild it")
        parts = {c["role"]: c for c in meta["components"]}
        lc, ac = parts["launcher"], parts["app"]
        if (lc["offset"], lc["link_addr"], ac["offset"], ac["link_addr"]) != \
                (0, LAUNCHER_ADDR, LAUNCHER_SIZE, APP_ADDR) or len(meta["components"]) != 2:
            raise SprlError("sidecar layout is not launcher@0x20000 + app@0x30000")
        if not 8 < lc["size"] <= LAUNCHER_MAX:
            raise SprlError(f"sidecar launcher size {lc['size']!r} out of range")
        launcher, pad, app = blob[:lc["size"]], blob[lc["size"]:LAUNCHER_SIZE], blob[LAUNCHER_SIZE:]
        if pad.strip(b"\xff") or ac["size"] != len(app):
            raise SprlError("bundle layout broken (0xFF padding or app size)")
        for c, data in ((lc, launcher), (ac, app)):
            if c["sha256"] != hashlib.sha256(data).hexdigest():
                raise SprlError(f"{c['role']} sha256 does not match the sidecar")
    except (KeyError, TypeError, AttributeError) as e:
        raise SprlError(f"malformed sidecar: {e!r}") from None
    check_vectors(launcher, LAUNCHER_ADDR, LAUNCHER_MAX)
    check_vectors(app, APP_ADDR, APP_SIZE_MAX)
    check_tag(app)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("bundle", help="launcher + app -> one 0x20000 image")
    b.add_argument("--launcher", required=True, help="launcher build dir or zephyr.bin (0x20000)")
    b.add_argument("--app", required=True, help="app build dir or zephyr.bin (0x30000)")
    b.add_argument("-o", "--output", required=True)
    a = ap.parse_args(argv)
    try:
        lp, ap_ = resolve_bin(a.launcher), resolve_bin(a.app)
        with open(lp, "rb") as f:
            launcher = f.read()
        with open(ap_, "rb") as f:
            app = f.read()
        blob, meta = build(launcher, link_addr(lp), app, link_addr(ap_),
                           os.path.abspath(lp), os.path.abspath(ap_))
        with open(a.output, "wb") as f:
            f.write(blob)
        with open(a.output + ".json", "w") as f:
            json.dump(meta, f, indent=2)
            f.write("\n")
        print(f"wrote {a.output}: {len(blob):#x} bytes, 0x20000..{LAUNCHER_ADDR + len(blob):#x} "
              f"(launcher {len(launcher):#x}, app {len(app):#x} @ {APP_ADDR:#x})")
    except (SprlError, OSError, ValueError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
