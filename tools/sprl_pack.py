#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build and inspect sp-1ral .sprl images (docs/CONTRACTS.md §3).

  sprl_pack.py pack build/app/zephyr/zephyr.bin -o app.sprl --name NAME --version 1.0 --icon 0b00010001
  sprl_pack.py inspect app.sprl
  sprl_pack.py seal build/app/zephyr/zephyr.bin   # the SDK's post-build step runs this

A .sprl is a 256-byte header followed by the raw zephyr.bin. All integers are little-endian.
The link address is read from the build's zephyr/.config (beside zephyr.bin) and must be
0x30000. A zephyr.bin with no .config beside it needs an explicit --link-addr.
Every image must carry the SDK app tag at offset 0x100 (CONTRACTS §3a); `seal` fills its
image_size + crc32 in zephyr.bin and, beside it, zephyr.hex and zephyr.elf. `pack` seals too.
Stdlib only.
"""
import argparse
import hashlib
import os
import struct
import sys
import zlib

# --- CONTRACTS.md §3 (image file) and §1/§2 (flash map, RAM) ----------------------------------
MAGIC = b"SPRLIMG1"          # CONTRACTS.md §3, off 0
ABI = 1                      # CONTRACTS.md §3, off 8 (=1); §2 SPRL_ABI 1u
HEADER_SIZE = 256            # CONTRACTS.md §3, off 10 (=256)
APP_ADDR = 0x30000           # CONTRACTS.md §1, app slot start; §3 load_addr
APP_SIZE_MAX = 0xCD000       # CONTRACTS.md §1 app slot 0x30000-0xFD000; §3 "image size <= 0xCD000"
RAM_START = 0x20000000       # CONTRACTS.md §3 "0x20000000 < sp"
SP_MAX = 0x2003FF00          # CONTRACTS.md §3 "sp <= 0x2003FF00" (= §2 SPRL_HANDOFF_ADDR)
NAME_LEN, VERSION_LEN = 32, 16   # CONTRACTS.md §3, off 56 / off 88
CRC_OFF = 252                    # CONTRACTS.md §3, crc32 of bytes [0, 252)

# Layout up to led_icon; reserved [105, 252) is zero; crc32 at 252.
_HDR = struct.Struct("<8sHHIII32s32s16sB")   # ends at offset 105
assert _HDR.size == 105


TAG_OFF = 0x100                  # CONTRACTS.md §3a app tag: magic, abi, size, image_size, crc32
TAG_MAGIC = 0x4C525053           # "SPRL"
_TAG = struct.Struct("<IHHII")
TAG_CRC_OFF = TAG_OFF + 12


class SprlError(Exception):
    pass


def _tag_crc(img: bytes) -> int:
    """crc32 of the image with the tag's crc32 field read as 0 (CONTRACTS.md §3a)."""
    return zlib.crc32(img[TAG_CRC_OFF + 4:],
                      zlib.crc32(b"\0\0\0\0", zlib.crc32(img[:TAG_CRC_OFF])))


def seal(img: bytes) -> bytes:
    """Fill the app tag's image_size + crc32. Raises SprlError if the image has no tag."""
    if len(img) <= TAG_OFF + _TAG.size:   # launcher: image_size > 0x110 (code past the tag)
        raise SprlError(f"image is {len(img)} bytes; too short for the app tag at {TAG_OFF:#x}")
    magic, abi, size, _, _ = _TAG.unpack_from(img, TAG_OFF)
    if (magic, abi, size) != (TAG_MAGIC, ABI, _TAG.size):
        raise SprlError(f"no sp-1ral app tag at offset {TAG_OFF:#x}: not built against the "
                        "sp-1ral SDK (CONFIG_SPRL), or the vector table isn't 0x100 bytes")
    out = bytearray(img)
    struct.pack_into("<I", out, TAG_OFF + 8, len(img))
    struct.pack_into("<I", out, TAG_CRC_OFF, _tag_crc(out))
    return bytes(out)


def check_tag(img: bytes) -> None:
    """Valid, sealed tag for exactly these bytes, as the launcher checks it. Raises SprlError."""
    if seal(img) != img:
        raise SprlError("app tag not sealed for this image (image_size/crc32); run "
                        "`sprl_pack.py seal`, or the image was modified after sealing")


def _patch_hex(text: str, addr: int, data: bytes) -> str:
    """Overwrite bytes [addr, addr+len) in Intel HEX text; record checksums recomputed."""
    out, upper, hit = [], 0, 0
    for line in text.splitlines():
        rec = bytearray.fromhex(line[1:]) if line.startswith(":") else None
        if rec and rec[3] in (2, 4):
            upper = int.from_bytes(rec[4:6], "big") << (4 if rec[3] == 2 else 16)
        elif rec and rec[3] == 0:
            base = upper + int.from_bytes(rec[1:3], "big")
            for i in range(rec[0]):
                if addr <= base + i < addr + len(data):
                    rec[4 + i] = data[base + i - addr]
                    hit += 1
            rec[-1] = -sum(rec[:-1]) & 0xFF
            line = ":" + rec.hex().upper()
        out.append(line)
    if hit != len(data):
        raise SprlError(f"hex file doesn't hold {addr:#x}..{addr + len(data):#x}")
    return "\n".join(out) + "\n"


def _patch_elf(elf: bytes, addr: int, data: bytes) -> bytes:
    """Overwrite load-address bytes [addr, addr+len) in an ELF32 LE file (PT_LOAD segment)."""
    if elf[:6] != b"\x7fELF\x01\x01":
        raise SprlError("not an ELF32 little-endian file")
    phoff, = struct.unpack_from("<I", elf, 0x1C)
    phentsize, phnum = struct.unpack_from("<HH", elf, 0x2A)
    for i in range(phnum):
        ptype, off, _, paddr, filesz = struct.unpack_from("<IIIII", elf, phoff + i * phentsize)
        if ptype == 1 and paddr <= addr and addr + len(data) <= paddr + filesz:
            o = off + addr - paddr
            return elf[:o] + data + elf[o + len(data):]
    raise SprlError(f"no PT_LOAD segment holds {addr:#x}")


# Zephyr outputs that carry the image but that seal_build doesn't patch: built
# before the seal, they'd stay unsealed (the launcher refuses an untagged app).
UNSEALED_OUTPUTS = ("EFI", "EXE", "MOT", "S19", "STRIPPED", "UF2", "VERILOG")


def seal_build(bin_path: str) -> None:
    """Seal zephyr.bin in place, and the zephyr.hex / zephyr.elf beside it if present.
    Refuses (nothing written) if .config enables an output format it can't seal."""
    addr = link_addr(bin_path) + TAG_OFF
    cfg = os.path.join(os.path.dirname(os.path.abspath(bin_path)), ".config")
    if os.path.isfile(cfg):
        with open(cfg, encoding="utf-8", errors="replace") as f:
            on = set(f.read().splitlines())
        bad = [k for k in UNSEALED_OUTPUTS if f"CONFIG_BUILD_OUTPUT_{k}=y" in on]
        if bad:
            raise SprlError("can't seal " + ", ".join(f"CONFIG_BUILD_OUTPUT_{k}" for k in bad)
                            + ": only bin/hex/elf get the app tag (an unsealed image won't "
                            "boot from the launcher). Turn it off in prj.conf.")
    with open(bin_path, "rb") as f:
        img = seal(f.read())
    with open(bin_path, "wb") as f:
        f.write(img)
    tag, d = img[TAG_OFF:TAG_OFF + _TAG.size], os.path.dirname(os.path.abspath(bin_path))
    hexp, elfp = os.path.join(d, "zephyr.hex"), os.path.join(d, "zephyr.elf")
    if os.path.isfile(hexp):
        with open(hexp) as f:
            text = _patch_hex(f.read(), addr, tag)
        with open(hexp, "w") as f:
            f.write(text)
    if os.path.isfile(elfp):
        with open(elfp, "rb") as f:
            elf = _patch_elf(f.read(), addr, tag)
        with open(elfp, "wb") as f:
            f.write(elf)


def check_vectors(img: bytes, load_addr: int, max_size: int = APP_SIZE_MAX) -> None:
    """CONTRACTS.md §3 size + vector-table sanity checks. Raises SprlError.
    This can't prove the link address (see link_addr()), only catch garbage."""
    if len(img) <= 8:   # same rule as launcher lk_header_ok: image_size > 8
        raise SprlError(f"image is {len(img)} bytes; must be more than 8 (vector table + code)")
    if len(img) > max_size:
        raise SprlError(f"image is {len(img):#x} bytes; max is {max_size:#x}")
    sp, reset = struct.unpack_from("<II", img, 0)
    # Zephyr's initial SP is the interrupt-stack top, not the end of RAM, so this does NOT
    # prove sram0 was shrunk to 0x3FF00; it only rejects non-images.
    if not (RAM_START < sp <= SP_MAX):
        raise SprlError(f"initial SP {sp:#010x} not in ({RAM_START:#x}, {SP_MAX:#x}]; "
                        "is this really a zephyr.bin for this chip?")
    if not reset & 1:
        raise SprlError(f"reset vector {reset:#010x} has no Thumb bit")
    if not (load_addr <= (reset & ~1) < load_addr + len(img)):
        raise SprlError(f"reset vector {reset:#010x} outside image "
                        f"[{load_addr:#x}, {load_addr + len(img):#x}); linked elsewhere?")


def link_addr(bin_path: str, override=None) -> int:
    """Link address of a Zephyr zephyr.bin: CONFIG_FLASH_BASE_ADDRESS + CONFIG_FLASH_LOAD_OFFSET
    from the zephyr/.config beside it. The vectors can't tell 0x20000 from 0x30000 once an
    image is > 64 KB, so no guessing: no .config and no override -> refuse."""
    cfg, found = os.path.join(os.path.dirname(os.path.abspath(bin_path)), ".config"), None
    if os.path.isfile(cfg):
        kv = {}
        with open(cfg, encoding="utf-8", errors="replace") as f:
            for line in f:
                k, _, v = line.strip().partition("=")
                if k in ("CONFIG_FLASH_BASE_ADDRESS", "CONFIG_FLASH_LOAD_OFFSET"):
                    kv[k] = int(v, 0)
        if "CONFIG_FLASH_LOAD_OFFSET" in kv:
            found = kv.get("CONFIG_FLASH_BASE_ADDRESS", 0) + kv["CONFIG_FLASH_LOAD_OFFSET"]
    if found is None and override is None:
        raise SprlError(f"can't tell where {bin_path} is linked: no CONFIG_FLASH_LOAD_OFFSET in "
                        f"{cfg}. Use the zephyr.bin inside its build dir, or pass --link-addr")
    if found is not None and override is not None and found != override:
        raise SprlError(f"--link-addr {override:#x} contradicts {cfg} ({found:#x})")
    return found if found is not None else override


def safety_kit(bin_path: str):
    """CONFIG_SPRL_SAFETY from the zephyr/.config beside the bin: True/False, None with no .config.
    An app without the kit (WDT feed, fault reboot, Function power-off, exit gesture) can hang
    the device with no way out but the battery, so pack refuses it unless --unsafe."""
    cfg = os.path.join(os.path.dirname(os.path.abspath(bin_path)), ".config")
    if not os.path.isfile(cfg):
        return None
    with open(cfg, encoding="utf-8", errors="replace") as f:
        return any(line.strip() == "CONFIG_SPRL_SAFETY=y" for line in f)


def build_header(img: bytes, name: str, version: str, icon: int, load_addr: int) -> bytes:
    try:
        nb, vb = name.encode(), version.encode()
    except UnicodeEncodeError:   # undecodable argv bytes arrive as surrogates
        raise SprlError("--name/--version must be valid UTF-8") from None
    if not nb or len(nb) > NAME_LEN:
        raise SprlError(f"--name must be 1..{NAME_LEN} UTF-8 bytes (got {len(nb)})")
    if len(vb) > VERSION_LEN:
        raise SprlError(f"--version must be <= {VERSION_LEN} bytes (got {len(vb)})")
    if not 0 <= icon <= 0xFF:
        raise SprlError(f"--icon must fit 8 bits (got {icon:#x})")
    head = _HDR.pack(MAGIC, ABI, HEADER_SIZE, 0, load_addr, len(img),
                     hashlib.sha256(img).digest(), nb, vb, icon)
    head += bytes(CRC_OFF - len(head))
    return head + struct.pack("<I", zlib.crc32(head))


def pack(img: bytes, name: str, version: str, icon: int, link: int = APP_ADDR) -> bytes:
    """`link` = where the image is linked (from link_addr()). Only APP_ADDR is packable: the
    launcher rejects every other load_addr, so there is no standalone .sprl."""
    if link != APP_ADDR:
        raise SprlError(f"image is linked at {link:#x}; a .sprl must be linked at {APP_ADDR:#x} "
                        "(build with -b sp1, without -S sp1-standalone)")
    img = seal(img)   # idempotent on a sprl-built zephyr.bin; refuses a tagless image
    check_vectors(img, APP_ADDR)
    return build_header(img, name, version, icon, APP_ADDR) + img


def parse(blob: bytes) -> dict:
    """Parse and validate a .sprl like the launcher does. Returns the header fields."""
    if len(blob) < HEADER_SIZE:
        raise SprlError(f"file is {len(blob)} bytes; shorter than the {HEADER_SIZE}-byte header")
    (magic, abi, hsize, flags, load_addr, size, sha, name, ver,
     icon) = _HDR.unpack_from(blob, 0)
    if magic != MAGIC:
        raise SprlError(f"bad magic {magic!r}; not a .sprl")
    (crc,) = struct.unpack_from("<I", blob, CRC_OFF)
    if zlib.crc32(blob[:CRC_OFF]) != crc:
        raise SprlError(f"header crc32 mismatch (stored {crc:#010x}, "
                        f"computed {zlib.crc32(blob[:CRC_OFF]):#010x})")
    if abi != ABI:
        raise SprlError(f"abi {abi}; this tool knows abi {ABI}")
    if hsize != HEADER_SIZE:
        raise SprlError(f"header size {hsize}; expected {HEADER_SIZE}")
    if load_addr != APP_ADDR:   # launcher lk_header_ok rejects anything else
        raise SprlError(f"load_addr {load_addr:#x}; the launcher only loads {APP_ADDR:#x}")
    # Strict rule (the launcher enforces the same):
    # flags == 0 and reserved [105, 252) all zero, else reject. New fields need an abi bump.
    if flags != 0 or any(blob[_HDR.size:CRC_OFF]):
        raise SprlError("flags/reserved bytes are not zero")
    img = blob[HEADER_SIZE:]
    if len(img) != size:
        raise SprlError(f"header says {size} image bytes, file has {len(img)}")
    if hashlib.sha256(img).digest() != sha:
        raise SprlError("sha256 of image bytes does not match header")
    check_vectors(img, load_addr)
    check_tag(img)
    return dict(abi=abi, header_size=hsize, flags=flags, load_addr=load_addr, size=size,
                sha256=sha.hex(), name=name.rstrip(b"\0").decode(errors="replace"),
                version=ver.rstrip(b"\0").decode(errors="replace"), led_icon=icon, crc32=crc)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pack", help="wrap a zephyr.bin in a .sprl header")
    p.add_argument("bin")
    p.add_argument("-o", "--output", required=True)
    p.add_argument("--name", required=True)
    p.add_argument("--version", required=True)
    p.add_argument("--icon", required=True, type=lambda s: int(s, 0),
                   help="LED bitmask, bit0..3 = Track1..4, bit4..7 = Play1..4 (e.g. 0b00010001)")
    p.add_argument("--link-addr", type=lambda s: int(s, 0),
                   help="link address; needed only when no zephyr/.config sits beside the .bin")
    p.add_argument("--unsafe", action="store_true",
                   help="pack even without the SDK safety kit (CONFIG_SPRL_SAFETY) or a .config to prove it")
    i = sub.add_parser("inspect", help="print and validate a .sprl header")
    i.add_argument("sprl")
    s = sub.add_parser("seal", help="fill the app tag in zephyr.bin (+ .hex/.elf beside it)")
    s.add_argument("bin")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "seal":
            seal_build(a.bin)
        elif a.cmd == "pack":
            with open(a.bin, "rb") as f:
                img = f.read()
            out = pack(img, a.name, a.version, a.icon, link_addr(a.bin, a.link_addr))
            kit = safety_kit(a.bin)
            if kit is not True and not a.unsafe:
                raise SprlError(("no zephyr/.config beside the bin, so the SDK safety kit can't be "
                                 "confirmed" if kit is None else "built without the SDK safety kit "
                                 "(CONFIG_SPRL_SAFETY=y)") + ": an app without it can hang the device "
                                "with no way out. pack from the build dir, or pass --unsafe")
            with open(a.output, "wb") as f:
                f.write(out)
            print(f"wrote {a.output}: {len(img)} image bytes @ {APP_ADDR:#x}")
        else:
            with open(a.sprl, "rb") as f:
                h = parse(f.read())
            for k, v in h.items():
                print(f"{k:12} {v:#x}" if k in ("load_addr", "size", "crc32") else
                      f"{k:12} {v:#010b}" if k == "led_icon" else f"{k:12} {v}")
            print("OK")
    except (SprlError, OSError, ValueError) as e:   # ValueError: malformed .config value
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
