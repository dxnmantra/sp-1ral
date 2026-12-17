#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build and check sp-1ral mods (.sprlmod, docs/CONTRACTS.md §9).

  sprl_mod.py pack mods/examples/blink -o blink.sprlmod
  sprl_mod.py check blink.sprlmod
  sprl_mod.py sim-put blink.sprlmod --sim-dir DIR --slot 0   # into the sim's emmc.img

A mod directory holds manifest.json, main.lua and optional data files (flat, no subdirs).
A .sprlmod is a 96-byte header, the manifest (canonical JSON) and a file table; all
integers little-endian. On a device a mod goes into a mod slot with `sprl_install.py mod push`
(not yet run on hardware). Stdlib only.
"""
import argparse
import hashlib
import json
import os
import re
import struct
import sys
import zlib

# --- CONTRACTS.md §9 ---------------------------------------------------------------------
MAGIC = b"SPRLMOD1"
API = 1
HEADER_SIZE = 96
MOD_MAX = 32768                   # whole file
NAME_LEN = 32                     # header name field, NUL-padded, last byte 0
PERMS = ("led", "input", "fader", "store")   # header perms bit 0..3
_HDR = struct.Struct("<8sHHHBBII32s32sI")    # up to body_crc; header crc32 follows
assert _HDR.size + 4 == HEADER_SIZE
_FILE = struct.Struct("<HHI")                # name_len, 0, size; then name, data
FILE_NAME = re.compile(r"[A-Za-z0-9_-][A-Za-z0-9._-]{0,31}\Z")
MANIFEST_KEYS = {"name", "version", "author", "api", "icon", "permissions"}
# Sim storage (§9): slot i at block AREA + (i + 1) * 2048 of emmc.img.
SIM_BLOCKS = 7733248              # CONTRACTS §4/§7 SEC_COUNT
AREA = SIM_BLOCKS - 131072 - 32768   # lib_start - 16 MiB
SLOTS = 15


class ModError(Exception):
    pass


def _check_manifest(m) -> dict:
    if not isinstance(m, dict):
        raise ModError("manifest is not a JSON object")
    if set(m) != MANIFEST_KEYS:
        raise ModError(f"manifest keys must be exactly {sorted(MANIFEST_KEYS)}")

    def text(k, maxlen):
        v = m[k]
        if not isinstance(v, str) or not v or "\0" in v or len(v.encode(errors="surrogatepass")) > maxlen or any(0xD800 <= ord(c) < 0xE000 for c in v):
            raise ModError(f"manifest {k}: want a non-empty string of at most {maxlen} UTF-8 bytes")
    text("name", NAME_LEN - 1)
    text("version", 15)
    text("author", 63)
    if m["api"] != API or isinstance(m["api"], bool):
        raise ModError(f"manifest api {m['api']!r}: this tool knows api {API}")
    if not isinstance(m["icon"], int) or isinstance(m["icon"], bool) or not 0 <= m["icon"] <= 255:
        raise ModError("manifest icon: want 0..255 (bit0..3 = Track1..4, bit4..7 = Play1..4)")
    p = m["permissions"]
    if not isinstance(p, list) or len(set(p)) != len(p) or any(x not in PERMS for x in p):
        raise ModError(f"manifest permissions: want unique entries from {list(PERMS)}")
    return m


def _perms(m) -> int:
    return sum(1 << PERMS.index(p) for p in m["permissions"])


def _check_files(files):
    names = [n for n, _ in files]
    if len(set(names)) != len(names):
        raise ModError("duplicate file name")
    for n in names:
        if not FILE_NAME.match(n):
            raise ModError(f"file name {n!r}: want 1..32 of [A-Za-z0-9._-], not starting with '.'")
    main = dict(files).get("main.lua")
    if main is None:
        raise ModError("no main.lua")
    if main[:1] == b"\x1b":
        raise ModError("main.lua is a binary chunk; mods are Lua text")


def pack_files(manifest: dict, files) -> bytes:
    """files: [(name, bytes)]. Returns the .sprlmod bytes."""
    _check_manifest(manifest)
    _check_files(files)
    man = json.dumps(manifest, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode()
    body = man + b"".join(_FILE.pack(len(n.encode()), 0, len(d)) + n.encode() + d
                          for n, d in sorted(files))
    if HEADER_SIZE + len(body) > MOD_MAX:
        raise ModError(f"mod is {HEADER_SIZE + len(body)} bytes; the limit is {MOD_MAX}")
    hdr = _HDR.pack(MAGIC, API, HEADER_SIZE, _perms(manifest), manifest["icon"], 0, len(man),
                    len(body), hashlib.sha256(body).digest(), manifest["name"].encode(),
                    zlib.crc32(body))
    return hdr + struct.pack("<I", zlib.crc32(hdr)) + body


def pack(d: str) -> bytes:
    """Pack a mod directory: manifest.json + main.lua + data files."""
    try:
        with open(os.path.join(d, "manifest.json"), encoding="utf-8") as f:
            manifest = json.load(f)
    except ValueError as e:
        raise ModError(f"manifest.json: {e}")
    files = []
    for n in sorted(os.listdir(d)):
        p = os.path.join(d, n)
        if n == "manifest.json" or n.startswith("."):
            continue
        if not os.path.isfile(p):
            raise ModError(f"{n}: only plain files, no subdirectories")
        with open(p, "rb") as f:
            files.append((n, f.read()))
    return pack_files(manifest, files)


def check(blob: bytes) -> dict:
    """Validate a .sprlmod; returns its manifest + files. Raises ModError."""
    if len(blob) < HEADER_SIZE:
        raise ModError(f"file is {len(blob)} bytes; shorter than the header")
    if len(blob) > MOD_MAX:
        raise ModError(f"file is {len(blob)} bytes; the limit is {MOD_MAX}")
    (magic, api, hsize, perms, icon, res, man_len, body_len, sha, name,
     body_crc) = _HDR.unpack_from(blob)
    if magic != MAGIC:
        raise ModError(f"bad magic {magic!r}")
    if struct.unpack_from("<I", blob, _HDR.size)[0] != zlib.crc32(blob[:_HDR.size]):
        raise ModError("header crc32 mismatch")
    if api != API:
        raise ModError(f"api {api}; this tool knows api {API}")
    if hsize != HEADER_SIZE or res != 0 or perms >> len(PERMS):
        raise ModError("bad header size, reserved byte or permission bits")
    body = blob[HEADER_SIZE:]
    if len(body) != body_len or not man_len < body_len:
        raise ModError(f"header says {body_len} body bytes ({man_len} manifest), file has {len(body)}")
    if zlib.crc32(body) != body_crc:
        raise ModError("body crc32 mismatch")
    if hashlib.sha256(body).digest() != sha:
        raise ModError("body sha256 mismatch")
    try:
        manifest = _check_manifest(json.loads(body[:man_len].decode()))
    except ValueError as e:
        raise ModError(f"manifest: {e}")
    if (name != manifest["name"].encode().ljust(NAME_LEN, b"\0") or icon != manifest["icon"]
            or perms != _perms(manifest) or api != manifest["api"]):
        raise ModError("header name/icon/permissions/api do not match the manifest")
    files, off = [], man_len
    while off < body_len:
        if body_len - off < _FILE.size:
            raise ModError("truncated file table")
        nl, zero, size = _FILE.unpack_from(body, off)
        off += _FILE.size
        if zero or nl == 0 or off + nl + size > body_len:
            raise ModError("bad file table entry")
        try:
            n = body[off:off + nl].decode()
        except UnicodeDecodeError:
            raise ModError("bad file name")
        files.append((n, body[off + nl:off + nl + size]))
        off += nl + size
    _check_files(files)
    return dict(manifest=manifest, files=files, sha256=sha.hex())


def sim_put(sim_dir: str, slot: int, blob: bytes):
    """Write a checked .sprlmod into slot `slot` of <sim_dir>/emmc.img (sparse)."""
    check(blob)
    if not 0 <= slot < SLOTS:
        raise ModError(f"slot {slot}: want 0..{SLOTS - 1}")
    os.makedirs(sim_dir, exist_ok=True)
    path = os.path.join(sim_dir, "emmc.img")
    with open(path, "r+b" if os.path.exists(path) else "w+b") as f:
        f.seek((AREA + (slot + 1) * 2048) * 512)
        f.write(blob)
        if f.seek(0, 2) < SIM_BLOCKS * 512:
            f.truncate(SIM_BLOCKS * 512)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pack", help="pack a mod directory")
    p.add_argument("dir")
    p.add_argument("-o", "--output", required=True)
    c = sub.add_parser("check", help="validate a .sprlmod and print its manifest")
    c.add_argument("mod")
    s = sub.add_parser("sim-put", help="write a .sprlmod into a sim dir's emmc.img")
    s.add_argument("mod")
    s.add_argument("--sim-dir", required=True)
    s.add_argument("--slot", type=int, default=0)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "pack":
            blob = pack(a.dir)
            with open(a.output, "wb") as f:
                f.write(blob)
            print(f"wrote {a.output}: {len(blob)} bytes")
            return 0
        with open(a.mod, "rb") as f:
            blob = f.read()
        if a.cmd == "sim-put":
            sim_put(a.sim_dir, a.slot, blob)
            print(f"{a.mod} -> {a.sim_dir}/emmc.img slot {a.slot}")
            return 0
        info = check(blob)
        for k, v in info["manifest"].items():
            print(f"{k:12} {v:#010b}" if k == "icon" else f"{k:12} {v}")
        for n, d in info["files"]:
            print(f"file         {n} ({len(d)} bytes)")
        print(f"sha256       {info['sha256']}")
        print("OK")
    except (ModError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
