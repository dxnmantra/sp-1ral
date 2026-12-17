#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Talk to the sp-1ral installer app (USB CDC ACM 1209:5370) to manage the eMMC image library.

  sprl_install.py info
  sprl_install.py ls
  sprl_install.py status                      # last reset, booted slot, flash wear (installer 0.3.0+)
  sprl_install.py push app.sprl --slot 3      # chunked WRITE, then COMMIT (header last)
                                              # (--yes-untested: not in tools/web/assets/verified.json)
  sprl_install.py rm --slot 3
  sprl_install.py boot --slot 3               # the launcher installs slot 3 and runs it
  sprl_install.py mod ls                      # the 15 mod slots (installer 0.4.0+)
  sprl_install.py mod push blink.sprlmod --slot 0
  sprl_install.py mod rm --slot 0

Protocol: docs/CONTRACTS.md §6. Slot 0 holds the installer by convention (§4). Mods (§9) go
into the mod slots below the library; the engine (apps/engine) runs them.

Untested images need --yes-untested (verified.json); mods don't. A mod is Lua text run by the
engine under per-tick CPU, heap and library budgets: a Lua error or an overrun stops it and
the engine shows its menu, and a hang that resets the device marks the mod faulted, so the
engine doesn't autostart it again. The image that runs mods, the engine, still goes through
the image gate.

--dry-run runs the installer's real C core (apps/installer/src/inst.c) on the host against a
fake eMMC (apps/installer/tests/host.c, built with `cc` on first use). --sim-state FILE keeps
that fake card between runs (default: a temp file, gone afterwards).

*** UNTESTED ON HARDWARE. *** A real device needs pyserial (uv pip install pyserial).
Stdlib otherwise.
"""
import argparse
import json
import os
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sprl_pack import SprlError, parse  # noqa: E402
import sprl_mod  # noqa: E402

USB_VID, USB_PID = 0x1209, 0x5370   # apps/installer/prj.conf (pid.codes, pidcodes#1462)
INFO, LIST, WRITE, COMMIT, ERASE, BOOT, EXIT, STAT = range(1, 9)   # CONTRACTS §6 (8 = STATUS)
MOD_LIST, MOD_WRITE, MOD_COMMIT, MOD_ERASE = range(9, 13)          # proto 3 (installer 0.4.0)
MOD_SLOTS, MOD_HDR = sprl_mod.SLOTS, sprl_mod.HEADER_SIZE           # 15, 96
STATUS = {1: "bad packet", 2: "unknown command", 3: "bad argument", 4: "write guard refused",
          5: "eMMC I/O error", 6: "no usable eMMC", 7: "bad header", 8: "sha256 mismatch",
          9: "slot is empty", 10: "no valid app tag"}
SLOTS, BLOCK, MAX_DATA = 64, 512, 4096
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HARNESS_BUILD = os.path.join(REPO, "apps", "installer", "tests", "run.sh")
# Images (by header sha256) that have run on real hardware; the studio reads the same file.
VERIFIED = os.path.join(REPO, "tools", "web", "assets", "verified.json")


def verified(path=None):
    """sha256 set from verified.json: [{sha256, name, version, date, note}, ...]."""
    with open(path or VERIFIED, encoding="utf-8") as f:
        return {e["sha256"].lower() for e in json.load(f)
                if isinstance(e, dict) and isinstance(e.get("sha256"), str)}


def boot_slot_code(slot):
    """CONTRACTS §2a GPREGRET2 BOOT_SLOT code (sprl/abi.h sprl_gpregret2_boot_slot)."""
    return 0x80 + slot if slot < 32 else 0xD0 + slot - 32


class InstallError(Exception):
    pass


def cobs_encode(data: bytes) -> bytes:
    """Standard COBS (no trailing delimiter); same algorithm as inst_cobs_encode()."""
    out, code_at, code = bytearray([0]), 0, 1
    for b in data:
        if b == 0:
            out[code_at] = code
            code_at, code = len(out), 1
            out.append(0)
            continue
        out.append(b)
        code += 1
        if code == 0xFF:
            out[code_at] = code
            code_at, code = len(out), 1
            out.append(0)
    out[code_at] = code
    return bytes(out)


def cobs_decode(data: bytes) -> bytes:
    out, i = bytearray(), 0
    while i < len(data):
        code = data[i]
        i += 1
        if code == 0 or i + code - 1 > len(data) or 0 in data[i:i + code - 1]:
            raise InstallError("bad COBS frame")
        out += data[i:i + code - 1]
        i += code - 1
        if code != 0xFF and i < len(data):
            out.append(0)
    return bytes(out)


# Device worst cases (CONTRACTS §6, sdk/include/sprl/emmc.h), seconds: one eMMC block
# written (all tries + CMD13 recovery) / read (3 tries). Host timeouts derive from them.
WRITE_BLOCK_S, READ_BLOCK_S, MARGIN_S = 1.5, 0.8, 5.0


def timeout_for(cmd: int, image_size: int = 0) -> float:
    """Device bound for one request (CONTRACTS §6) + MARGIN_S."""
    write = (1 + MAX_DATA // BLOCK) * WRITE_BLOCK_S + READ_BLOCK_S   # invalidate + read-back + 8
    commit = -(-image_size // BLOCK) * READ_BLOCK_S + WRITE_BLOCK_S + READ_BLOCK_S
    blocks = {
        WRITE: write, MOD_WRITE: write,
        ERASE: WRITE_BLOCK_S + READ_BLOCK_S, MOD_ERASE: WRITE_BLOCK_S + READ_BLOCK_S,
        COMMIT: commit, MOD_COMMIT: commit,
        LIST: SLOTS * READ_BLOCK_S,
        MOD_LIST: MOD_SLOTS * READ_BLOCK_S,
    }.get(cmd, READ_BLOCK_S)
    return blocks + MARGIN_S


class Link:
    """Request/response over a byte stream. `write(bytes)`, `read() -> bytes` (b'' = nothing
    yet, after a short wait; None = closed).

    A response is the frame whose cmd and seq answer the request; anything else (a reply to
    an earlier request that timed out, the device's seq-0 answer to junk, a corrupt frame) is
    discarded (CONTRACTS §6)."""

    def __init__(self, write, read):
        self.write, self.read, self.seq, self.rx = write, read, 0, b""

    def resync(self, drain: float = 0.3):
        """0x00 ends any partial frame the device holds, then a bounded drain drops its
        answer (and anything else already in flight)."""
        self.write(b"\0")
        end = time.monotonic() + drain
        while time.monotonic() < end:
            if self.read() is None:
                raise InstallError("device closed the connection")
        self.rx = b""

    def call(self, cmd: int, payload: bytes = b"", timeout: float = None) -> bytes:
        if timeout is None:
            timeout = timeout_for(cmd)
        self.seq = self.seq % 0xFFFF + 1   # 1..65535: seq 0 is the device's "unknown"
        pkt = struct.pack("<BBH", cmd, 0, self.seq) + payload
        self.write(cobs_encode(pkt + struct.pack("<I", zlib.crc32(pkt))) + b"\0")
        deadline = time.monotonic() + timeout
        dropped = 0
        while True:
            while b"\0" in self.rx:
                frame, _, self.rx = self.rx.partition(b"\0")
                if not frame:
                    continue
                try:
                    r = cobs_decode(frame)
                except InstallError:
                    r = b""
                if len(r) < 8 or struct.unpack_from("<I", r, len(r) - 4)[0] != zlib.crc32(r[:-4]):
                    dropped += 1   # corrupt (bad COBS / crc32)
                    continue
                rcmd, status, seq = struct.unpack_from("<BBH", r)
                if (rcmd, seq) != (cmd | 0x80, self.seq):
                    dropped += 1   # stale or unmatched
                    continue
                if status:
                    raise InstallError(f"device: {STATUS.get(status, f'status {status}')}")
                return r[4:-4]
            if time.monotonic() > deadline:
                raise InstallError(f"no response to command {cmd:#04x} in {timeout:.0f} s"
                                   + (f" ({dropped} stale/corrupt frames dropped)" if dropped
                                      else ""))
            chunk = self.read()
            if chunk is None:
                raise InstallError("device closed the connection")
            self.rx += chunk


def open_sim(state=None):
    """The installer core on the host (tests/host.c). Returns (Link, close)."""
    priv = tempfile.mkdtemp(prefix="sprl_sim_")   # 0700, unpredictable
    try:
        exe = subprocess.run(["sh", HARNESS_BUILD, "--host", priv], check=True,
                             capture_output=True, text=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError) as e:
        shutil.rmtree(priv)
        raise InstallError(f"can't build the simulator ({HARNESS_BUILD}; needs cc): "
                           f"{getattr(e, 'stderr', '') or e}") from None
    if state is None:
        state = os.path.join(priv, "card.img")
    p = subprocess.Popen([exe, state], stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def write(b):
        p.stdin.write(b)
        p.stdin.flush()

    def read():
        if not select.select([p.stdout], [], [], 0.2)[0]:
            return b""
        return os.read(p.stdout.fileno(), 65536) or None

    def close():
        p.stdin.close()
        p.wait()
        p.stdout.close()
        shutil.rmtree(priv)
    link = Link(write, read)
    link.resync()
    return link, close


def open_serial(port=None):
    try:
        import serial
        from serial.tools import list_ports
    except ImportError:
        raise InstallError("pyserial is missing: uv pip install pyserial") from None
    if port is None:
        hits = [p.device for p in list_ports.comports() if (p.vid, p.pid) == (USB_VID, USB_PID)]
        if not hits:
            raise InstallError(f"no installer found ({USB_VID:04x}:{USB_PID:04x}). Boot the "
                               "installer from the launcher menu (slot 0), or pass --port")
        if len(hits) > 1:
            raise InstallError(f"more than one installer: {hits}; pass --port")
        port = hits[0]
    s = serial.Serial(port, 115200, timeout=0.2)   # baud is ignored by CDC ACM
    s.reset_input_buffer()
    link = Link(s.write, s.read)
    try:
        link.resync()   # ends a partial frame (an earlier run, a ModemManager AT probe)
    except BaseException:
        s.close()
        raise
    return link, s.close


def info(link):
    abi, proto, cap, lib, slots, mods, max_data, ver = struct.unpack("<HHIIBBH16s", link.call(INFO))
    return dict(abi=abi, proto=proto, capacity_blocks=cap, lib_start=lib, slots=slots,
                mod_slots=mods, max_data=max_data, version=ver.rstrip(b"\0").decode(errors="replace"))


# CONTRACTS §2c RESETREAS bits; no bit set = power-on reset. Same table as tools/web/device/studio.mjs.
RESET_BITS = ((0, "pin reset"), (1, "watchdog (DOG)"), (2, "soft reset (SREQ)"), (3, "lockup"),
              (16, "wake from off by GPIO (Function)"), (17, "wake by LPCOMP"),
              (18, "debug interface"), (19, "wake by NFC"), (20, "wake from off by VBUS (USB)"))
UNKNOWN_SLOT = 0xFFFFFFFF
FLASH_CYCLES = 10000   # nRF52840 flash endurance, erase cycles per page


def reset_cause(reason: int) -> str:
    names = [n for b, n in RESET_BITS if reason >> b & 1]
    return ", ".join(names) or "power-on"


def status(link):
    """STATUS (0x08, installer 0.3.0+): what the launcher handed over and its state page.
    An older installer answers 'unknown command'."""
    try:
        body = link.call(STAT)
    except InstallError as e:
        if "unknown command" in str(e):
            raise InstallError("this installer has no STATUS command; update the installer "
                               "(0.3.0 or later) to see this") from None
        raise
    if len(body) != 20:
        raise InstallError(f"STATUS payload is {len(body)} bytes, expected 20")
    boot, image, sel, swaps, lvalid, hvalid = struct.unpack("<IIIIBB2x", body)
    return dict(boot_reason=boot, image_slot=image, selected_slot=sel, swap_count=swaps,
                lstate_valid=bool(lvalid), handoff_valid=bool(hvalid))


def status_lines(s):
    """STATUS dict -> the lines `status` prints."""
    slot = lambda v: "unknown" if v == UNKNOWN_SLOT else str(v)
    h, ls = s["handoff_valid"], s["lstate_valid"]
    return [f"last reset       " + (f"{reset_cause(s['boot_reason'])} (RESETREAS {s['boot_reason']:#010x})"
                                    if h else "unknown (no handoff block from the launcher)"),
            f"booted slot      " + (slot(s["image_slot"]) if h else "unknown"),
            f"launcher slot    " + (slot(s["selected_slot"]) if ls else "unknown (no launcher state)"),
            f"flash wear       " + (f"{s['swap_count']} of ~{FLASH_CYCLES} app-area erase cycles used"
                                    if ls else "unknown (no launcher state)")]


def listing(link):
    body = link.call(LIST)
    if len(body) != SLOTS * 257:   # e.g. an installer built for the old 32-slot library
        raise InstallError(f"LIST payload is {len(body)} bytes, expected {SLOTS * 257}"
                           " (installer older than this tool?)")
    out = []
    for s in range(SLOTS):
        rec = body[s * 257:(s + 1) * 257]
        h = rec[1:]
        out.append(None if not rec[0] else dict(
            slot=s, size=struct.unpack_from("<I", h, 20)[0], sha256=h[24:56].hex(),
            name=h[56:88].rstrip(b"\0").decode(errors="replace"),
            version=h[88:104].rstrip(b"\0").decode(errors="replace"), icon=h[104]))
    return out


def push(link, blob: bytes, slot: int, progress=None):
    """Body (slot bytes 512..) in MAX_DATA chunks, then COMMIT with block 0 (header + image
    bytes 0..255): the device checks the sha256 and writes the header last."""
    parse(blob)   # same checks as sprl_pack.py inspect / the launcher
    blob = blob + b"\xff" * max(0, BLOCK - len(blob))
    total = len(blob)
    for off in range(BLOCK, total, MAX_DATA):
        link.call(WRITE, struct.pack("<B3xI", slot, off) + blob[off:off + MAX_DATA])
        if progress:
            progress(min(off + MAX_DATA, total), total)
    link.call(COMMIT, struct.pack("<B3x", slot) + blob[:BLOCK],
              timeout=timeout_for(COMMIT, total))
    if progress:
        progress(total, total)


def need_mods(link):
    """Mod commands need proto 3 (installer 0.4.0+); an older one would answer 'unknown
    command' only after the first request, so ask INFO first."""
    i = info(link)
    if i["proto"] < 3:
        raise InstallError(f"installer {i['version']} has no mod slots; update the installer "
                           "(0.4.0 or later)")


def mod_listing(link):
    """MOD_LIST: 15 entries, None = empty/invalid (CONTRACTS §6, §9)."""
    body = link.call(MOD_LIST)
    rec = 1 + MOD_HDR
    if len(body) != MOD_SLOTS * rec:
        raise InstallError(f"MOD_LIST payload is {len(body)} bytes, expected {MOD_SLOTS * rec}")
    out = []
    for s in range(MOD_SLOTS):
        r = body[s * rec:(s + 1) * rec]
        h = r[1:]
        perms = struct.unpack_from("<H", h, 12)[0]
        out.append(None if not r[0] else dict(
            slot=s, name=h[56:88].rstrip(b"\0").decode(errors="replace"),
            size=MOD_HDR + struct.unpack_from("<I", h, 20)[0], sha256=h[24:56].hex(), icon=h[14],
            permissions=[p for i, p in enumerate(sprl_mod.PERMS) if perms >> i & 1]))
    return out


def mod_push(link, blob: bytes, slot: int, progress=None):
    """Like push: body (file bytes 512..) in MAX_DATA chunks, then MOD_COMMIT with block 0
    (96-byte header + body bytes 0..415); the device checks sha256 + crc32, header last."""
    sprl_mod.check(blob)   # manifest, file table, hashes: the device checks only the header
    blob = blob + b"\xff" * max(0, BLOCK - len(blob))
    total = len(blob)
    for off in range(BLOCK, total, MAX_DATA):
        link.call(MOD_WRITE, struct.pack("<B3xI", slot, off) + blob[off:off + MAX_DATA])
        if progress:
            progress(min(off + MAX_DATA, total), total)
    link.call(MOD_COMMIT, struct.pack("<B3x", slot) + blob[:BLOCK],
              timeout=timeout_for(MOD_COMMIT, total))
    if progress:
        progress(total, total)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help=f"serial device (default: find {USB_VID:04x}:{USB_PID:04x})")
    ap.add_argument("--dry-run", action="store_true",
                    help="no hardware: the installer's C core on a fake eMMC")
    ap.add_argument("--sim-state", help="--dry-run: file that keeps the fake library between runs")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("info", help="installer version, eMMC size, library start")
    sub.add_parser("ls", help=f"list the {SLOTS} library slots")
    sub.add_parser("status", help="last reset cause, booted slot, launcher slot, flash wear")
    slot = argparse.ArgumentParser(add_help=False)
    slot.add_argument("--slot", type=int, required=True, choices=range(SLOTS),
                      metavar=f"0..{SLOTS - 1}")
    p = sub.add_parser("push", parents=[slot], help="write a .sprl into a slot")
    p.add_argument("sprl")
    p.add_argument("--yes-untested", action="store_true",
                   help="install an image that is not in tools/web/assets/verified.json")
    sub.add_parser("rm", parents=[slot], help="invalidate a slot's header")
    sub.add_parser("boot", parents=[slot], help="reboot; the launcher installs and runs the slot")
    m = sub.add_parser("mod", help=f"the {MOD_SLOTS} mod slots (installer 0.4.0+)")
    msub = m.add_subparsers(dest="mod_cmd", required=True)
    mslot = argparse.ArgumentParser(add_help=False)
    mslot.add_argument("--slot", type=int, required=True, choices=range(MOD_SLOTS),
                       metavar=f"0..{MOD_SLOTS - 1}")
    msub.add_parser("ls", help=f"list the {MOD_SLOTS} mod slots")
    mp = msub.add_parser("push", parents=[mslot], help="write a .sprlmod into a mod slot")
    mp.add_argument("mod")
    msub.add_parser("rm", parents=[mslot], help="invalidate a mod slot's header")
    a = ap.parse_args(argv)
    if a.sim_state and not a.dry_run:
        ap.error("--sim-state needs --dry-run")
    close = None
    try:
        blob = None
        if a.cmd == "mod" and a.mod_cmd == "push":
            with open(a.mod, "rb") as f:
                blob = f.read()
            mi = sprl_mod.check(blob)["manifest"]   # refuse a bad file before touching the device
        if a.cmd == "push":
            with open(a.sprl, "rb") as f:
                blob = f.read()
            h = parse(blob)   # refuse a bad file before touching the device
            if a.slot == 0 and "installer" not in h["name"].lower():
                print("note: slot 0 holds the installer by convention (CONTRACTS §4)",
                      file=sys.stderr)
            if h["sha256"] not in verified():
                print(f"warning: {h['name']} {h['version']} (sha256 {h['sha256'][:16]}) has not run "
                      "on hardware. If it freezes, hold Function up to ~13 s to restart into the "
                      "launcher menu; if that fails, the battery must be unplugged.", file=sys.stderr)
                if not a.yes_untested:
                    print("error: untested image; pass --yes-untested to install it anyway",
                          file=sys.stderr)
                    return 1
        link, close = open_sim(a.sim_state) if a.dry_run else open_serial(a.port)
        if a.cmd == "info":
            for k, v in info(link).items():
                print(f"{k:16} {v}")
        elif a.cmd == "status":
            print("\n".join(status_lines(status(link))))
        elif a.cmd == "ls":
            for s, e in enumerate(listing(link)):
                print(f"{s:2}  -" if e is None else
                      f"{s:2}  {e['name']}  {e['version']}  {e['size']} B  "
                      f"sha256 {e['sha256'][:16]}  icon {e['icon']:#010b}")
        elif a.cmd == "push":
            def bar(done, total):
                print(f"\rslot {a.slot}: {100 * done // total:3d}% ({done}/{total} B)",
                      end="" if done < total else "\n", file=sys.stderr, flush=True)
            push(link, blob, a.slot, bar)
            print(f"slot {a.slot}: {h['name']} {h['version']} committed")
        elif a.cmd == "rm":
            link.call(ERASE, struct.pack("<B3x", a.slot))
            print(f"slot {a.slot}: erased")
        elif a.cmd == "mod":
            need_mods(link)
            if a.mod_cmd == "ls":
                for s, e in enumerate(mod_listing(link)):
                    print(f"{s:2}  -" if e is None else
                          f"{s:2}  {e['name']}  {e['size']} B  sha256 {e['sha256'][:16]}  "
                          f"icon {e['icon']:#010b}  {','.join(e['permissions']) or '-'}")
            elif a.mod_cmd == "push":
                def mbar(done, total):
                    print(f"\rmod slot {a.slot}: {100 * done // total:3d}% ({done}/{total} B)",
                          end="" if done < total else "\n", file=sys.stderr, flush=True)
                mod_push(link, blob, a.slot, mbar)
                print(f"mod slot {a.slot}: {mi['name']} {mi['version']} committed "
                      "(the engine sees it at its next start)")
            else:
                link.call(MOD_ERASE, struct.pack("<B3x", a.slot))
                print(f"mod slot {a.slot}: erased")
        else:
            link.call(BOOT, struct.pack("<B3x", a.slot))
            print(f"slot {a.slot}: rebooting into the launcher (GPREGRET2 = "
                  f"{boot_slot_code(a.slot):#04x})")
    except (InstallError, SprlError, sprl_mod.ModError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    finally:
        if close:
            close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
