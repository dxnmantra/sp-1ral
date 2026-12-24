#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Talk to the sp-1ral installer app (USB CDC ACM 1209:5370) to manage the eMMC image library.

  sprl_install.py info
  sprl_install.py ls
  sprl_install.py status                      # last reset, booted slot, flash wear (installer 0.3.0+)
  sprl_install.py stats [--clear]             # transfer timing since the last clear (0.7.0+)
  sprl_install.py push app.sprl --slot 3      # chunked WRITE, then COMMIT (header last)
                                              # (--yes-untested: not in tools/web/assets/verified.json)
  sprl_install.py rm --slot 3
  sprl_install.py boot --slot 3               # the launcher installs slot 3 and runs it
  sprl_install.py to-installer                # running app (console 2fe3:*) -> installer
  sprl_install.py --from-app push app.sprl --slot 3   # the same first, if no installer is up
  sprl_install.py mod ls                      # the 15 mod slots (installer 0.4.0+)
  sprl_install.py mod push blink.sprlmod --slot 0
  sprl_install.py mod rm --slot 0
  sprl_install.py song push a.sp1l            # an sp-1ll song (installer 0.5.0+)
  sprl_install.py song push --set a.sp1lset   # sp-1ll's set record: replaces the one there

Protocol: docs/CONTRACTS.md §6 (to-installer: the console boot line, §2d). Slot 0 holds the installer by convention (§4). Mods (§9) go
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
import termios
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sprl_pack import SprlError, parse  # noqa: E402
import sprl_mod  # noqa: E402
import sprl_song  # noqa: E402

USB_VID, USB_PID = 0x1209, 0x5370   # apps/installer/prj.conf (pid.codes, pidcodes#1462)
APP_VID = 0x2fe3   # the apps' console (Zephyr's CDC ACM serial backend), e.g. sp-1ll 2fe3:0004
INFO, LIST, WRITE, COMMIT, ERASE, BOOT, EXIT, STAT = range(1, 9)   # CONTRACTS §6 (8 = STATUS)
MOD_LIST, MOD_WRITE, MOD_COMMIT, MOD_ERASE = range(9, 13)          # proto 3 (installer 0.4.0)
MOD_SLOTS, MOD_HDR = sprl_mod.SLOTS, sprl_mod.HEADER_SIZE           # 15, 96
SONG_INFO, SONG_WRITE, SONG_CRC, CAT_WRITE, CAT_COMMIT, REGION_READ = range(13, 19)  # proto 4
SONG_MAX, CRC_MAX, READ_MAX = 16384, 4096, 32   # bytes per SONG/CAT_WRITE, blocks per CRC/READ
STORE_READ, STORE_WRITE = 0x13, 0x14   # proto 5 (installer 0.6.0): sp-1ll's app-store window
STORE_BLOCKS = 64
STATS = 0x15   # proto 6 (installer 0.7.0): transfer timing counters
JAM_COMMIT = 0x16   # proto 9 (installer 0.10.0): a jam sent back into sp-1ll's jam pool
STATS_FIELDS = ("frames", "rx_bytes", "rx_us", "rx_wait_us", "handle_us", "write_us", "card_us",
                "write_blocks", "tx_us", "gap_us", "crc_errors", "timeouts", "burst_aborts",
                "fallbacks")   # CONTRACTS §6 STATS, in order
STATS_CPU = ("cpu_main_us", "cpu_other_us", "cpu_idle_us")   # + flag bit 1 (proto 7)
STATS_PHASE = ("decode_us", "crc_us", "handle_main_us", "rx_reads")   # + flag bit 2 (proto 8)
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


def boot_line(slot=0):
    """CONTRACTS §2d console boot line, with a newline first (ends whatever came before)."""
    body = f"sprl:boot-slot {slot}"
    return f"\n{body} {zlib.crc32(body.encode()):08x}\n".encode()


def usb_ports(vid, pid=None, comports=None):
    """Sorted devices of the host's USB serial ports with that VID (and PID)."""
    if comports is None:
        try:
            from serial.tools.list_ports import comports
        except ImportError:
            raise InstallError("pyserial is missing: uv pip install pyserial") from None
    return sorted(p.device for p in comports() if p.vid == vid and pid in (None, p.pid))


def send_line(path, data):
    """Write without touching the tty's settings or taking it over, so a console logger that
    has it open keeps reading."""
    fd = os.open(path, os.O_WRONLY | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        if os.write(fd, data) != len(data):
            raise InstallError(f"{path}: short write")
        if os.isatty(fd):
            try:
                termios.tcdrain(fd)
            except termios.error:   # the device already went (it reboots on the line)
                pass
    finally:
        os.close(fd)


def to_installer(app_port=None, timeout=30.0, comports=None, sleep=time.sleep):
    """Send the app console (VID 2fe3) the boot line for slot 0, wait for the installer to
    enumerate; returns its port. An installer already up is returned as it is."""
    hits = usb_ports(USB_VID, USB_PID, comports)
    if hits:
        return hits[0]
    if app_port is None:
        apps = usb_ports(APP_VID, comports=comports)
        if not apps:
            raise InstallError(f"no app console found ({APP_VID:04x}:*) and no installer")
        if len(apps) > 1:
            raise InstallError(f"more than one app console: {apps}; pass --app-port")
        app_port = apps[0]
    send_line(app_port, boot_line(0))
    for _ in range(max(1, round(timeout / 0.25))):
        sleep(0.25)
        hits = usb_ports(USB_VID, USB_PID, comports)
        if hits:
            return hits[0]
    raise InstallError(f"sent the boot line to {app_port}, but no installer ({USB_VID:04x}:"
                       f"{USB_PID:04x}) came up within {timeout:g} s. An app without "
                       "CONFIG_SPRL_CONSOLE_BOOT ignores it: use the launcher menu (slot 0)")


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
    """Device bound for one request (CONTRACTS §6) + MARGIN_S. image_size: COMMIT /
    MOD_COMMIT image bytes; SONG_WRITE / CAT_WRITE / STORE_WRITE data bytes; SONG_CRC blocks."""
    write = (1 + MAX_DATA // BLOCK) * WRITE_BLOCK_S + READ_BLOCK_S   # invalidate + read-back + 8
    commit = -(-image_size // BLOCK) * READ_BLOCK_S + WRITE_BLOCK_S + READ_BLOCK_S
    cat_reads = 2 * (1 + READ_MAX) * READ_BLOCK_S    # both copies' headers + entries
    song = {
        SONG_WRITE: 2 * -(-image_size // BLOCK) * WRITE_BLOCK_S,
        STORE_WRITE: 2 * -(-image_size // BLOCK) * WRITE_BLOCK_S,
        STORE_READ: READ_MAX * READ_BLOCK_S,
        CAT_WRITE: cat_reads + -(-image_size // BLOCK) * WRITE_BLOCK_S,
        SONG_CRC: image_size * READ_BLOCK_S,
        REGION_READ: READ_MAX * READ_BLOCK_S,
        SONG_INFO: cat_reads,
        CAT_COMMIT: cat_reads + READ_MAX * READ_BLOCK_S + WRITE_BLOCK_S + READ_BLOCK_S,
        # catalog, the active copy again, 2 pool headers, both index copies, the jam's blocks
        JAM_COMMIT: cat_reads + (1 + READ_MAX + 2 + 2 * READ_MAX + image_size) * READ_BLOCK_S
        + WRITE_BLOCK_S + READ_BLOCK_S,
    }
    if cmd in song:
        return song[cmd] + MARGIN_S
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
        self.window = 1      # requests in flight: 2 once INFO says proto >= 7 (info() sets it)
        self.inflight = []   # [(cmd, seq, timeout)] sent by send(), answers not read yet

    def resync(self, drain: float = 0.3):
        """0x00 ends any partial frame the device holds, then a bounded drain drops its
        answer (and anything else already in flight)."""
        self.inflight = []
        self.write(b"\0")
        end = time.monotonic() + drain
        while time.monotonic() < end:
            if self.read() is None:
                raise InstallError("device closed the connection")
        self.rx = b""

    def _post(self, cmd, payload):
        self.seq = self.seq % 0xFFFF + 1   # 1..65535: seq 0 is the device's "unknown"
        pkt = struct.pack("<BBH", cmd, 0, self.seq) + payload
        frame = cobs_encode(pkt + struct.pack("<I", zlib.crc32(pkt))) + b"\0"
        if getattr(self, "proto", 0) >= 8 and len(frame) % 64 == 0:
            frame += b"\0"   # proto 8: end on a short USB packet (an empty frame, ignored)
        self.write(frame)
        return self.seq

    def flush(self, keep: int = 0):
        """Read answers to what send() left in flight until at most `keep` remain; the first
        failure raises (the rest is dropped: its late answers are discarded by seq)."""
        while len(self.inflight) > keep:
            try:
                self._wait(*self.inflight[0])
            except InstallError:
                self.inflight = []
                raise
            self.inflight.pop(0)

    def send(self, cmd: int, payload: bytes = b"", timeout: float = None):
        """A write whose answer may come later (CONTRACTS §6, proto 7: two requests in
        flight). Its failure raises from a later send(), call() or flush(). Window 1 = call()."""
        if timeout is None:
            timeout = timeout_for(cmd)
        if self.window < 2:
            self.call(cmd, payload, timeout)
            return
        self.flush(self.window - 1)
        self.inflight.append((cmd, self._post(cmd, payload), timeout))

    def call(self, cmd: int, payload: bytes = b"", timeout: float = None) -> bytes:
        """One request, its answer awaited (after every answer still in flight)."""
        if timeout is None:
            timeout = timeout_for(cmd)
        self.flush()
        return self._wait(cmd, self._post(cmd, payload), timeout)

    def _wait(self, cmd, want_seq, timeout):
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
                if (rcmd, seq) != (cmd | 0x80, want_seq):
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


def open_serial(port=None, from_app=False):
    try:
        import serial
    except ImportError:
        raise InstallError("pyserial is missing: uv pip install pyserial") from None
    if port is None:
        hits = usb_ports(USB_VID, USB_PID)
        if not hits and from_app:
            hits = [to_installer()]
            print(f"installer up at {hits[0]}", file=sys.stderr)
        if not hits:
            apps = usb_ports(APP_VID)
            raise InstallError(f"no installer found ({USB_VID:04x}:{USB_PID:04x}). " +
                               (f"An app console is up ({', '.join(apps)}): pass --from-app to "
                                "switch it to the installer, or run to-installer" if apps else
                                "Boot the installer from the launcher menu (slot 0), or pass --port"))
        if len(hits) > 1:
            raise InstallError(f"more than one installer: {hits}; pass --port")
        port = hits[0]
    for tries in range(12):   # a fresh port: udev may not have set its permissions yet
        try:
            s = serial.Serial(port, 115200, timeout=0.2)   # baud is ignored by CDC ACM
            break
        except OSError:
            if not from_app or tries == 11:
                raise
            time.sleep(0.25)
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
    link.proto, link.window = proto, 2 if proto >= 7 else 1   # proto 7: writes may overlap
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


def stats(link, clear=False):
    """STATS (0x15, installer 0.7.0+): where the device's time went since the last clear."""
    try:
        cpu = getattr(link, "proto", 0) >= 7   # flag bit 1 (an 0.7.0 would take it as clear)
        phase = getattr(link, "proto", 0) >= 8   # flag bit 2
        body = link.call(STATS, struct.pack("<B3x", (1 if clear else 0) | (2 if cpu else 0)
                                            | (4 if phase else 0)))
    except InstallError as e:
        if "unknown command" in str(e):
            raise InstallError("this installer has no STATS command; update the installer "
                               "(0.7.0 or later) to see this") from None
        raise
    names = STATS_FIELDS + (STATS_CPU if cpu else ()) + (STATS_PHASE if phase else ())
    if len(body) != 4 * len(names):
        raise InstallError(f"STATS payload is {len(body)} bytes, expected {4 * len(names)}")
    return dict(zip(names, struct.unpack(f"<{len(names)}I", body)))


def stats_lines(s):
    """STATS dict -> the lines `stats` prints: totals, then per request."""
    n = max(1, s["frames"])
    busy = s["rx_us"] + s["handle_us"] + s["tx_us"] + s["gap_us"]
    out = [f"{k:16} {v}" for k, v in s.items()]
    out.append(f"per request      rx {s['rx_us'] / n / 1000:.2f} ms (waiting {s['rx_wait_us'] / n / 1000:.2f}), "
               f"handle {s['handle_us'] / n / 1000:.2f} (eMMC write {s['write_us'] / n / 1000:.2f}, "
               f"card {s['card_us'] / n / 1000:.2f}), tx {s['tx_us'] / n / 1000:.2f}, "
               f"host gap {s['gap_us'] / n / 1000:.2f}")
    if busy:
        out.append(f"request bytes    {s['rx_bytes'] / busy * 1e6 / 1000:.0f} KB/s over the counted time")
    if "decode_us" in s:
        other = s["handle_us"] - s["decode_us"] - s["crc_us"] - s["write_us"]
        out.append(f"handle phases    decode {s['decode_us'] / n / 1000:.2f} ms, crc {s['crc_us'] / n / 1000:.2f}, "
                   f"write {s['write_us'] / n / 1000:.2f}, other {other / n / 1000:.2f}; "
                   f"main thread CPU {s['handle_main_us'] / n / 1000:.2f}, "
                   f"{s['rx_bytes'] / max(1, s['rx_reads']):.0f} B per USB read")
    cpu = sum(s.get(k, 0) for k in STATS_CPU)
    if cpu:
        out.append("cpu              " + ", ".join(f"{k[4:-3]} {100 * s[k] / cpu:.0f}%" for k in STATS_CPU))
    return out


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
        link.send(WRITE, struct.pack("<B3xI", slot, off) + blob[off:off + MAX_DATA])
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
        link.send(MOD_WRITE, struct.pack("<B3xI", slot, off) + blob[off:off + MAX_DATA])
        if progress:
            progress(min(off + MAX_DATA, total), total)
    link.call(MOD_COMMIT, struct.pack("<B3x", slot) + blob[:BLOCK],
              timeout=timeout_for(MOD_COMMIT, total))
    if progress:
        progress(total, total)


def need_songs(link):
    """Song commands need proto 4 (installer 0.5.0+)."""
    i = info(link)
    if i["proto"] < 4:
        raise InstallError(f"installer {i['version']} has no song region; update the installer "
                           "(0.5.0 or later)")
    return i


def song_info(link):
    """SONG_INFO (0x0D): the song region bounds and the active catalog copy."""
    cat, start, end, seq, count, active, _, mx = struct.unpack("<IIIIHBBI", link.call(
        SONG_INFO, timeout=timeout_for(SONG_INFO)))
    return dict(cat_start=cat, data_start=start, data_end=end, seq=seq, count=count,
                active=None if active == 0xFF else active, max_data=mx)


def region_read(link, lba: int, n: int) -> bytes:
    """REGION_READ (0x12) in chunks of 32 blocks, over [catalog, data end)."""
    out = bytearray()
    for o in range(0, n, READ_MAX):
        k = min(READ_MAX, n - o)
        out += link.call(REGION_READ, struct.pack("<IH", lba + o, k),
                         timeout=timeout_for(REGION_READ))
    return bytes(out)


def song_catalog(link):
    """(active copy or None, seq, entries) read back from the device (sprl_song.read_catalog)."""
    cap = info(link)["capacity_blocks"]
    return sprl_song.read_catalog(lambda lba, n: region_read(link, lba, n), cap)


def cat_commit(link, entries, active, seq, end):
    """New catalog: entries into the inactive copy (CAT_WRITE), then its header (CAT_COMMIT)
    with seq + 1 (1 for the first). Interrupted before the commit = previous catalog stays."""
    copy = sprl_song.inactive(active)
    raw = sprl_song.cat_entries_bytes(entries)
    raw = raw.ljust(-(-len(raw) // BLOCK) * BLOCK, b"\0")
    for o in range(0, len(raw), SONG_MAX):
        chunk = raw[o:o + SONG_MAX]
        link.send(CAT_WRITE, struct.pack("<B3xI", copy, 1 + o // BLOCK) + chunk,
                  timeout=timeout_for(CAT_WRITE, len(chunk)))
    hdr = sprl_song.cat_header(seq + 1 if active is not None else 1, entries, end)
    link.call(CAT_COMMIT, struct.pack("<B3x", copy) + hdr.ljust(BLOCK, b"\0"),
              timeout=timeout_for(CAT_COMMIT))


def jam_commit(link, copy: int, header: bytes, blocks: int = READ_MAX):
    """JAM_COMMIT (0x16, installer 0.10.0+): the new pool header, after the jam (SONG_WRITE at
    the pool's free tail) and the full index (into index copy `copy`, the inactive one). The
    device checks the jam and the index, then writes the header. blocks: the jam's length."""
    if copy not in (0, 1) or len(header) != BLOCK:
        raise InstallError("JAM_COMMIT takes index copy 0 or 1 and a 512-byte header")
    link.call(JAM_COMMIT, struct.pack("<B3x", copy) + header,
              timeout=timeout_for(JAM_COMMIT, blocks))


def song_check(blob: bytes, is_set=False):
    """Refuse a file that is not what `song push` was told it is: a song, or with --set a set
    record (sprl_song.py set)."""
    if not is_set:
        sprl_song.check(blob)
        return
    if len(blob) < BLOCK or len(blob) % BLOCK:
        raise sprl_song.SongError("a set record is a whole number of 512-byte blocks")
    sprl_song.parse_set_record(blob)


def song_push(link, song: bytes, progress=None, is_set=False) -> dict:
    """Write a checked song into free space (SONG_WRITE, 16 KiB requests), compare SONG_CRC
    with the local crc32, then add it to the catalog. Returns its catalog entry. is_set: the
    file is a set record; its entry carries the set flag and the catalog's old set entry goes
    (one set at a time), its blocks kept until the commit."""
    song_check(song, is_set)
    end = song_info(link)["data_end"]
    active, seq, entries = song_catalog(link)
    start = sprl_song.allocate(entries, len(song) // BLOCK, end)
    for o in range(0, len(song), SONG_MAX):
        chunk = song[o:o + SONG_MAX]
        link.send(SONG_WRITE, struct.pack("<I", start + o // BLOCK) + chunk,
                  timeout=timeout_for(SONG_WRITE, len(chunk)))
        if progress:
            progress(o + len(chunk), len(song))
    step = 2048
    for o in range(0, len(song) // BLOCK, step):
        k = min(step, len(song) // BLOCK - o)
        crc, = struct.unpack("<I", link.call(SONG_CRC, struct.pack("<II", start + o, k),
                                             timeout=timeout_for(SONG_CRC, k)))
        if crc != zlib.crc32(song[o * BLOCK:(o + k) * BLOCK]):
            raise InstallError(f"song read back differs at block {start + o}; catalog unchanged")
    if is_set:
        entries = [x for x in entries if not x["flags"] & sprl_song.F_SET]
        e = dict(start=start, len=len(song) // BLOCK, uid=sprl_song.uid_of(song),
                 flags=sprl_song.F_SET, title="set")
    else:
        e = sprl_song.entry_for(song, start)
    cat_commit(link, entries + [e], active, seq, end)
    return e


def need_store(link):
    """STORE_* need proto 5 (installer 0.6.0+)."""
    i = info(link)
    if i["proto"] < 5:
        raise InstallError(f"installer {i['version']} is too old for the tuning record; update "
                           "the installer (0.6.0 or later)")
    return i


def store_read(link, off: int, n: int) -> bytes:
    """STORE_READ (0x13) in chunks of 32 blocks, from sp-1ll's 64-block window."""
    out = bytearray()
    for o in range(0, n, READ_MAX):
        k = min(READ_MAX, n - o)
        out += link.call(STORE_READ, struct.pack("<IH", off + o, k),
                         timeout=timeout_for(STORE_READ))
    return bytes(out)


def store_write(link, off: int, data: bytes):
    """STORE_WRITE (0x14): whole blocks at block `off` of sp-1ll's window, 16 KiB requests."""
    for o in range(0, len(data), SONG_MAX):
        chunk = data[o:o + SONG_MAX]
        link.call(STORE_WRITE, struct.pack("<I", off + o // BLOCK) + chunk,
                  timeout=timeout_for(STORE_WRITE, len(chunk)))


def song_rm(link, index: int):
    """Drop catalog entry `index` (its blocks become free space)."""
    end = song_info(link)["data_end"]
    active, seq, entries = song_catalog(link)
    if not 0 <= index < len(entries):
        raise InstallError(f"no song {index} (catalog has {len(entries)})")
    cat_commit(link, entries[:index] + entries[index + 1:], active, seq, end)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help=f"serial device (default: find {USB_VID:04x}:{USB_PID:04x})")
    ap.add_argument("--dry-run", action="store_true",
                    help="no hardware: the installer's C core on a fake eMMC")
    ap.add_argument("--sim-state", help="--dry-run: file that keeps the fake library between runs")
    ap.add_argument("--from-app", action="store_true",
                    help="no installer up but an app console (2fe3:*) is: run to-installer first")
    sub = ap.add_subparsers(dest="cmd", required=True)
    ti = sub.add_parser("to-installer", help="tell the running app over its console to boot the "
                        "installer (slot 0); wait for it to enumerate")
    ti.add_argument("--app-port", help=f"app console (default: find {APP_VID:04x}:*)")
    ti.add_argument("--timeout", type=float, default=30.0, help="seconds to wait (default 30)")
    sub.add_parser("info", help="installer version, eMMC size, library start")
    sub.add_parser("ls", help=f"list the {SLOTS} library slots")
    sub.add_parser("status", help="last reset cause, booted slot, launcher slot, flash wear")
    st = sub.add_parser("stats", help="transfer timing counters since the last clear (installer 0.7.0+)")
    st.add_argument("--clear", action="store_true", help="clear them after reading")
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
    s = sub.add_parser("song", help="sp-1ll songs in the song region (installer 0.5.0+)")
    ssub = s.add_subparsers(dest="song_cmd", required=True)
    ssub.add_parser("info", help="song region bounds and the active catalog copy")
    ssub.add_parser("ls", help="list the catalog")
    sp = ssub.add_parser("push", help="write a song file (sprl_song.py pack) and catalog it")
    sp.add_argument("song")
    sp.add_argument("--set", action="store_true", dest="is_set",
                    help="the file is a set record (sprl_song.py set): it replaces the "
                         "catalog's set entry")
    sp.add_argument("--yes-overwrite-album", action="store_true",
                    help="first upload: overwrite the stock album area for good")
    sr = ssub.add_parser("rm", help="remove a catalog entry")
    sr.add_argument("--index", type=int, required=True)
    a = ap.parse_args(argv)
    if a.sim_state and not a.dry_run:
        ap.error("--sim-state needs --dry-run")
    if a.dry_run and (a.from_app or a.cmd == "to-installer"):
        ap.error("--dry-run has no app console")
    close = None
    try:
        if a.cmd == "to-installer":
            print(f"installer up at {to_installer(a.app_port, a.timeout)}")
            return 0
        blob = None
        if a.cmd == "mod" and a.mod_cmd == "push":
            with open(a.mod, "rb") as f:
                blob = f.read()
            mi = sprl_mod.check(blob)["manifest"]   # refuse a bad file before touching the device
        if a.cmd == "song" and a.song_cmd == "push":
            with open(a.song, "rb") as f:
                blob = f.read()
            song_check(blob, a.is_set)   # refuse a bad file before touching the device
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
        link, close = open_sim(a.sim_state) if a.dry_run else open_serial(a.port, a.from_app)
        if a.cmd == "info":
            for k, v in info(link).items():
                print(f"{k:16} {v}")
        elif a.cmd == "status":
            print("\n".join(status_lines(status(link))))
        elif a.cmd == "stats":
            info(link)   # proto 7: ask for the CPU counters too
            print("\n".join(stats_lines(stats(link, a.clear))))
        elif a.cmd == "ls":
            for s, e in enumerate(listing(link)):
                print(f"{s:2}  -" if e is None else
                      f"{s:2}  {e['name']}  {e['version']}  {e['size']} B  "
                      f"sha256 {e['sha256'][:16]}  icon {e['icon']:#010b}")
        elif a.cmd == "push":
            def bar(done, total):
                print(f"\rslot {a.slot}: {100 * done // total:3d}% ({done}/{total} B)",
                      end="" if done < total else "\n", file=sys.stderr, flush=True)
            info(link)   # sets the request window (proto 7)
            push(link, blob, a.slot, bar)
            print(f"slot {a.slot}: {h['name']} {h['version']} committed")
        elif a.cmd == "song":
            need_songs(link)
            if a.song_cmd == "info":
                for k, v in song_info(link).items():
                    print(f"{k:16} {v}")
            elif a.song_cmd == "ls":
                active, seq, entries = song_catalog(link)
                print(f"catalog copy {'-' if active is None else active}, seq {seq}, "
                      f"{len(entries)} songs")
                for i, e in enumerate(entries):
                    print(f"{i:3}  {e['title'] or '-'}  {e['artist'] or '-'}  "
                          f"{e['bpm']:.2f} bpm  {sprl_song.key_name(e['key'])}  "
                          f"{e['duration']} s  block {e['start']} +{e['len']}")
            elif a.song_cmd == "push":
                if song_info(link)["active"] is None and not a.yes_overwrite_album:
                    print("error: no song catalog on this device yet. The first upload "
                          "overwrites the stock album area for good: the stock album will not "
                          "play again. Pass --yes-overwrite-album to go ahead.", file=sys.stderr)
                    return 1

                def sbar(done, total):
                    print(f"\rsong: {100 * done // total:3d}% ({done}/{total} B)",
                          end="" if done < total else "\n", file=sys.stderr, flush=True)
                e = song_push(link, blob, sbar, a.is_set)
                print(f"{'set' if a.is_set else 'song'} at block {e['start']} "
                      f"({e['len']} blocks) committed")
            else:
                song_rm(link, a.index)
                print(f"song {a.index}: removed")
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
    except (InstallError, SprlError, sprl_mod.ModError, sprl_song.SongError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    finally:
        if close:
            close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
