#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Flash a raw firmware .bin through the SP-1's TE factory bootloader (fallback for
solderless.engineering).

*** UNTESTED ON HARDWARE. *** This is a line-by-line port of solderless's firmware utility,
checked byte-for-byte against that JS (tools/tests), but it has never talked to a real SP-1.

*** Flashing REPLACES THE STOCK TE FIRMWARE FOR GOOD. *** There is no TE image to restore.

The image is written from 0x20000 (the bootloader always starts at FLASH_START), so it must be
linked at 0x20000: the sp-1ral launcher, or a standalone app. A .sprl is NOT accepted.
The link address is read from the build's zephyr/.config beside zephyr.bin (the vector table
can't tell 0x20000 from 0x30000 for images > 64 KB). No .config -> pass --link-addr 0x20000.

A sprl_bundle.py bundle (launcher + app) is a 0x20000 image too; if its `<bin>.json` sidecar
sits beside it, the bundle must also match that sidecar (see check_bundle()).

Enter the bootloader: device off, hold Track 1 + Track 4, plug in USB-C.

  te_flash.py zephyr.bin --dry-run     # full sequence against a fake port, packets as hex
  te_flash.py zephyr.bin --yes         # real flash (needs pyserial)
"""
# Citations. P = ref/sp-1/assets/solderless-2026-05-18/utility/js/protocol.js
#            F = ref/sp-1/assets/solderless-2026-05-18/utility/js/firmware.js
#            R15 = ref/sp-1/references/15-bootloader-protocol.md
#            W = ref/sp-1/hallucination-watchlist.md
#            C = docs/CONTRACTS.md
import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sprl_pack import MAGIC as SPRL_MAGIC, SprlError, check_vectors, link_addr  # noqa: E402
from sprl_bundle import verify as verify_bundle  # noqa: E402

FW_PAGE_SIZE = 4096        # P:8
FW_CHUNK_SIZE = 240        # P:9
FLASH_START = 0x20000      # P:10  (also C §1: TE bootloader ends here; never write below)
FLASH_END = 0xFF000        # P:11  (JS size limit = FLASH_END - FLASH_START, F:23)
FIRST_PAGE = 0x20          # P:12
# Stricter than the JS: stop at the app-settings page (C §1, 0xFD000; 0xFF000 is reserved, D-007).
MAX_IMAGE = 0xFD000 - FLASH_START

PKT_MAGIC = 0x51           # P:124 body = [0x51, seq, cmd, plen, ...payload], then crc8 (P:125-126)
CMD_STATE = 0x52           # F:94  'R'; reply 0x53 (F:95). A state query, not "version" (W:119)
RSP_STATE = 0x53           # F:95
CMD_RESET_BL = 0x51        # F:105 "reset to bootloader", sent when state == upload mode
CMD_FORMAT = 0x46          # F:118 'F'; reply 0x47 (F:119), 5 s timeout
RSP_FORMAT = 0x47          # F:119
CMD_WRITE = 0x45           # F:145 'E'; payload le32(eSeq) + le32(addr) + data; no reply
CMD_COMMIT = 0x48          # F:164, F:181 'H'; reply 0x49 (F:165, F:188)
RSP_COMMIT = 0x49          # F:165
CMD_REBOOT = 0x50          # F:199 'P'
# 0x53 payload [1,0,5,1,0] = upload mode. JS compares payload.join("") == "10510" (F:102-103);
# the bytes are raw integers, never ASCII (W:121-125, R15:140-142).
# Deliberately STRICTER than the JS: join("") also matches [1,0,5,10], [10,5,1,0], [1,0,51,0].
# Those are artefacts of string-joining, not documented states; we match only the exact
# 5 raw bytes. If the device ever reports one of them, the JS would send 0x51 and we go
# straight to format. Known divergence from the line-by-line port (review TC-12).
STATE_UPLOAD_MODE = bytes([1, 0, 5, 1, 0])

USB_VID, USB_PID = 0x2367, 0x1701   # R15:13-14 (empirical; the JS uses requestPort() unfiltered)
BAUD = 115200                       # F:51

# P:64-81, verbatim.
CRC8_TABLE = bytes([
    0xea, 0xd4, 0x96, 0xa8, 0x12, 0x2c, 0x6e, 0x50, 0x7f, 0x41, 0x03, 0x3d, 0x87, 0xb9, 0xfb, 0xc5,
    0xa5, 0x9b, 0xd9, 0xe7, 0x5d, 0x63, 0x21, 0x1f, 0x30, 0x0e, 0x4c, 0x72, 0xc8, 0xf6, 0xb4, 0x8a,
    0x74, 0x4a, 0x08, 0x36, 0x8c, 0xb2, 0xf0, 0xce, 0xe1, 0xdf, 0x9d, 0xa3, 0x19, 0x27, 0x65, 0x5b,
    0x3b, 0x05, 0x47, 0x79, 0xc3, 0xfd, 0xbf, 0x81, 0xae, 0x90, 0xd2, 0xec, 0x56, 0x68, 0x2a, 0x14,
    0xb3, 0x8d, 0xcf, 0xf1, 0x4b, 0x75, 0x37, 0x09, 0x26, 0x18, 0x5a, 0x64, 0xde, 0xe0, 0xa2, 0x9c,
    0xfc, 0xc2, 0x80, 0xbe, 0x04, 0x3a, 0x78, 0x46, 0x69, 0x57, 0x15, 0x2b, 0x91, 0xaf, 0xed, 0xd3,
    0x2d, 0x13, 0x51, 0x6f, 0xd5, 0xeb, 0xa9, 0x97, 0xb8, 0x86, 0xc4, 0xfa, 0x40, 0x7e, 0x3c, 0x02,
    0x62, 0x5c, 0x1e, 0x20, 0x9a, 0xa4, 0xe6, 0xd8, 0xf7, 0xc9, 0x8b, 0xb5, 0x0f, 0x31, 0x73, 0x4d,
    0x58, 0x66, 0x24, 0x1a, 0xa0, 0x9e, 0xdc, 0xe2, 0xcd, 0xf3, 0xb1, 0x8f, 0x35, 0x0b, 0x49, 0x77,
    0x17, 0x29, 0x6b, 0x55, 0xef, 0xd1, 0x93, 0xad, 0x82, 0xbc, 0xfe, 0xc0, 0x7a, 0x44, 0x06, 0x38,
    0xc6, 0xf8, 0xba, 0x84, 0x3e, 0x00, 0x42, 0x7c, 0x53, 0x6d, 0x2f, 0x11, 0xab, 0x95, 0xd7, 0xe9,
    0x89, 0xb7, 0xf5, 0xcb, 0x71, 0x4f, 0x0d, 0x33, 0x1c, 0x22, 0x60, 0x5e, 0xe4, 0xda, 0x98, 0xa6,
    0x01, 0x3f, 0x7d, 0x43, 0xf9, 0xc7, 0x85, 0xbb, 0x94, 0xaa, 0xe8, 0xd6, 0x6c, 0x52, 0x10, 0x2e,
    0x4e, 0x70, 0x32, 0x0c, 0xb6, 0x88, 0xca, 0xf4, 0xdb, 0xe5, 0xa7, 0x99, 0x23, 0x1d, 0x5f, 0x61,
    0x9f, 0xa1, 0xe3, 0xdd, 0x67, 0x59, 0x1b, 0x25, 0x0a, 0x34, 0x76, 0x48, 0xf2, 0xcc, 0x8e, 0xb0,
    0xd0, 0xee, 0xac, 0x92, 0x28, 0x16, 0x54, 0x6a, 0x45, 0x7b, 0x39, 0x07, 0xbd, 0x83, 0xc1, 0xff,
])


class FlashError(Exception):
    pass


def crc8(data) -> int:                      # P:85-89
    crc = 0
    for b in data:
        crc = CRC8_TABLE[crc ^ b]
    return crc


def cobs_encode(data) -> bytes:             # P:91-104
    # The JS has no 254-byte block split: a run of >= 254 non-zero bytes yields a wrong code
    # byte (>= 0xFF, truncated by Uint8Array). Refuse instead. Real packets are <= 253 bytes.
    out = bytearray()
    idx = 0
    while idx <= len(data):
        end = idx
        while end < len(data) and data[end] != 0:
            end += 1
        if end - idx >= 254:
            raise ValueError("COBS: run of >= 254 non-zero bytes (JS encoder would corrupt it)")
        out.append(end - idx + 1)
        out += bytes(data[idx:end])
        if end < len(data):
            idx = end + 1
        else:
            break
    out.append(0)
    return bytes(out)


def cobs_decode(raw) -> bytes:              # P:106-121
    data = bytes(raw)
    if data and data[-1] == 0:
        data = data[:-1]
    out = bytearray()
    idx = 0
    while idx < len(data):
        code = data[idx]
        idx += 1
        if code == 0:
            break
        for _ in range(code - 1):
            if idx < len(data):
                out.append(data[idx])
                idx += 1
        if code < 0xFF and idx < len(data):
            out.append(0)
    return bytes(out)


def build_packet(cmd: int, payload: bytes = b"", seq: int = 1) -> bytes:   # P:123-127
    if len(payload) > 0xFF:
        raise ValueError("payload > 255 bytes (plen is one byte)")
    body = bytes([PKT_MAGIC, seq & 0xFF, cmd, len(payload)]) + bytes(payload)
    return cobs_encode(body + bytes([crc8(body)]))


def parse_response(data):                   # P:129-139
    """Returns (cmd, seq, payload, crc_ok) or None."""
    if not data or len(data) < 3:
        return None
    d = cobs_decode(data)
    if len(d) < 5:
        return None
    seq, cmd, plen = d[1], d[2], d[3]
    if len(d) < 5 + plen:
        return None
    payload = d[4:4 + plen]
    return cmd, seq, payload, d[4 + plen] == crc8(d[:4 + plen])


def le32(v: int) -> bytes:                  # P:141-143
    return (v & 0xFFFFFFFF).to_bytes(4, "little")


def read_le32(b, o: int = 0) -> int:        # P:145-147
    return int.from_bytes(bytes(b[o:o + 4]), "little")


def write_packet(e_seq: int, addr: int, data: bytes, seq: int) -> bytes:
    """0x45 chunk packet (F:145). Every flash write goes through here: hard address guard."""
    if addr < FLASH_START or addr + len(data) > FLASH_START + MAX_IMAGE:
        raise FlashError(f"REFUSED: write {addr:#x}+{len(data)} outside "
                         f"[{FLASH_START:#x}, {FLASH_START + MAX_IMAGE:#x})")
    return build_packet(CMD_WRITE, le32(e_seq) + le32(addr) + bytes(data), seq)


# --- serial I/O (P:161-202) ----------------------------------------------------------------

class Link:
    """Packet I/O over a byte stream with .write(bytes) and .read_some(timeout_s) -> bytes."""

    def __init__(self, port, log=print):
        self.port, self.log, self.rx = port, log, b""

    def read_until_zero(self, timeout_ms):  # P:166-189
        deadline = time.monotonic() + timeout_ms / 1000
        while time.monotonic() < deadline:
            zi = self.rx.find(b"\0")
            if zi >= 0:
                pkt, self.rx = self.rx[:zi + 1], self.rx[zi + 1:]
                return pkt
            try:
                self.rx += self.port.read_some(max(0.05, deadline - time.monotonic()))
            except TimeoutError:
                break
        return None

    def send_cmd(self, cmd, payload=b"", seq=1, timeout_ms=3000):   # P:193-198
        self.rx = b""                                              # drainRx, P:191
        self.port.write(build_packet(cmd, payload, seq))
        raw = self.read_until_zero(timeout_ms)
        return parse_response(raw) if raw else None

    def send_raw(self, pkt):                                       # sendNoReply, P:200-202
        self.port.write(pkt)


class SerialPort:
    def __init__(self, device):
        try:
            import serial
        except ImportError:
            sys.exit("pyserial is missing: uv pip install pyserial")
        self.device = device
        self.s = serial.Serial(device, BAUD, timeout=0.05)

    def write(self, b):
        self.s.write(b)

    def read_some(self, timeout_s):
        self.s.timeout = min(timeout_s, 0.05)
        return self.s.read(self.s.in_waiting or 1)

    def close(self):
        self.s.close()


def find_port():
    try:
        from serial.tools import list_ports
    except ImportError:
        sys.exit("pyserial is missing: uv pip install pyserial")
    hits = [p.device for p in list_ports.comports() if (p.vid, p.pid) == (USB_VID, USB_PID)]
    if len(hits) > 1:
        raise FlashError(f"more than one SP-1 bootloader found: {hits}; pass --port")
    return hits[0] if hits else None


class FakePort:
    """Fake bootloader for --dry-run and tests. Replies like F expects; records every write."""

    def __init__(self, state=bytes([0, 0, 1, 0, 0])):
        self.state, self.writes, self.pending, self.chunks = state, [], b"", 0

    def write(self, b):
        self.writes.append(bytes(b))
        r = parse_response(b)
        if r is None:
            return
        cmd, seq = r[0], r[1]
        reply = {CMD_STATE: (RSP_STATE, self.state), CMD_FORMAT: (RSP_FORMAT, b""),
                 CMD_COMMIT: (RSP_COMMIT, le32(self.chunks))}.get(cmd)
        if cmd == CMD_WRITE:
            self.chunks += 1
        if cmd == CMD_RESET_BL:
            self.state = bytes([0, 0, 1, 0, 0])
        if reply:
            self.pending += build_packet(reply[0], reply[1], seq)

    def read_some(self, timeout_s):
        if not self.pending:
            raise TimeoutError
        out, self.pending = self.pending, b""
        return out


# --- the firmware-flash sequence (F:85-201) ------------------------------------------------

def flash(link, fw: bytes, sleep=time.sleep, reconnect=None):
    """Port of flashFirmware(). Raises FlashError. `reconnect()` must return a fresh Link after
    the device re-enumerates (only needed if it starts in upload mode)."""
    if not fw or len(fw) > MAX_IMAGE:
        raise FlashError(f"image is {len(fw)} bytes; must be 1..{MAX_IMAGE:#x}")
    num_pages = -(-len(fw) // FW_PAGE_SIZE)
    seq = 1

    link.log("phase 0: status (R)")
    r0 = link.send_cmd(CMD_STATE, b"", seq, 3000); seq += 1
    if not r0 or not r0[3] or r0[0] != RSP_STATE:
        raise FlashError("device did not respond to R (0x52)")
    if len(r0[2]) >= 4:
        link.log(f"  pages: {read_le32(r0[2])}  state bytes: {list(r0[2])}")
        if r0[2] == STATE_UPLOAD_MODE:            # F:102-106 (exact bytes; see STATE_UPLOAD_MODE)
            link.log("  device in upload mode: 0x51 reset to bootloader, waiting to re-enumerate")
            link.send_cmd(CMD_RESET_BL)           # F:105 sendCmd(0x51): seq 1, no payload, 3 s
            if reconnect is None:
                raise FlashError("device is in upload mode and needs a reconnect")
            link = reconnect()                    # F:109-112 waits for the serial 'connect' event

    link.log("phase 1: format (F)")
    r1 = link.send_cmd(CMD_FORMAT, b"", seq, 5000); seq += 1
    if not r1 or not r1[3] or r1[0] != RSP_FORMAT:
        raise FlashError("format (0x46) failed")

    link.log(f"phase 2: writing {len(fw)} bytes, {num_pages} pages")
    e_seq = 0
    for pg in range(num_pages):                   # F:135-155
        base = pg * FW_PAGE_SIZE
        page_len = min(FW_PAGE_SIZE, len(fw) - base)
        for off in range(0, page_len, FW_CHUNK_SIZE):
            e_seq += 1
            n = min(FW_CHUNK_SIZE, page_len - off)
            link.send_raw(write_packet(e_seq, FLASH_START + base + off, fw[base + off:base + off + n], seq))
            seq += 1
            sleep(0.100 if off == 0 and pg > 0 else 0.005)   # F:152-153
    link.log(f"  sent {e_seq} chunks.")

    link.log("phase 3: commit (H)")
    sleep(0.150)                                  # F:162
    r3 = link.send_cmd(CMD_COMMIT, le32(FIRST_PAGE + num_pages - 1), seq, 5000); seq += 1
    if not r3 or not r3[3] or r3[0] != RSP_COMMIT:
        raise FlashError("commit (0x48 last_page) failed")
    counter = read_le32(r3[2]) if len(r3[2]) >= 4 else e_seq      # F:171-175
    link.log(f"  counter: {counter}")

    link.log("phase 4: finalize (H)")
    r4 = link.send_cmd(CMD_COMMIT, le32(counter), seq, 5000); seq += 1
    if not r4 or not r4[3]:
        raise FlashError(f"finalize failed; retry with H({counter})")
    if r4[0] != RSP_COMMIT:
        raise FlashError(f"unexpected finalize response {r4[0]:#04x}")
    link.log("firmware update complete; rebooting (P)")
    link.send_cmd(CMD_REBOOT, b"", seq, 3000)     # F:199 ("now auto reset?")
    return True


def check_image(fw: bytes, link: int):
    """`link` = the image's real link address (sprl_pack.link_addr), never guessed."""
    if fw[:len(SPRL_MAGIC)] == SPRL_MAGIC:
        raise FlashError("this is a .sprl; the TE bootloader needs the raw zephyr.bin linked at 0x20000")
    if link != FLASH_START:
        raise FlashError(f"image is linked at {link:#x}, but the TE bootloader runs whatever sits at "
                         f"{FLASH_START:#x}. Flash the launcher, or rebuild the app with "
                         "-S sp1-standalone. (0x30000 images go through the launcher.)")
    try:
        check_vectors(fw, FLASH_START, MAX_IMAGE)
    except SprlError as e:
        raise FlashError(f"image sanity check failed (must be linked at {FLASH_START:#x}): {e}")


def check_bundle(bin_path: str, fw: bytes):
    """Extra checks, never fewer: if `<bin>.json` (sprl_bundle.py sidecar) exists, the image must
    match it (sha256s, launcher@0x20000 padded with 0xFF to 0x30000, app vectors @0x30000).
    check_image() has already run on the whole file. A plain zephyr.bin has no sidecar."""
    side = bin_path + ".json"
    if not os.path.exists(side):
        return False
    try:
        with open(side, encoding="utf-8") as f:
            verify_bundle(fw, json.load(f))
    except (SprlError, ValueError) as e:
        raise FlashError(f"{side}: {e}")
    print(f"bundle: launcher @ {FLASH_START:#x} + app @ 0x30000, end "
          f"{FLASH_START + len(fw):#x}; sidecar verified", file=sys.stderr)
    return True


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("bin", help="raw zephyr.bin linked at 0x20000")
    ap.add_argument("--port", help="serial device (default: find VID:PID 2367:1701)")
    ap.add_argument("--dry-run", action="store_true", help="fake port, dump packets as hex, no hardware")
    ap.add_argument("--yes", action="store_true", help="confirm: erase the stock TE firmware for good")
    ap.add_argument("--link-addr", type=lambda s: int(s, 0),
                    help="link address; needed only when no zephyr/.config sits beside the .bin")
    a = ap.parse_args(argv)
    try:
        with open(a.bin, "rb") as f:
            fw = f.read()
        try:
            link = link_addr(a.bin, a.link_addr)
        except (SprlError, ValueError) as e:
            raise FlashError(str(e))
        check_image(fw, link)
        check_bundle(a.bin, fw)
        if a.dry_run:
            fake = FakePort()
            flash(Link(fake, log=lambda m: print(m, file=sys.stderr)), fw, sleep=lambda s: None)
            for i, w in enumerate(fake.writes):
                print(f"{i:5} {w.hex()}")
            print(f"dry run OK: {len(fake.writes)} packets", file=sys.stderr)
            return 0
        if not a.yes:
            raise FlashError("this ERASES THE STOCK TE FIRMWARE FOR GOOD and is UNTESTED ON "
                             "HARDWARE. Re-run with --yes if you accept that.")
        dev = a.port or find_port()
        if not dev:
            raise FlashError("no SP-1 bootloader (2367:1701). Hold Track 1 + Track 4 and plug in USB-C.")
        port = SerialPort(dev)

        def reconnect():
            port.close()
            time.sleep(1)
            for _ in range(150):                  # JS polls every 100 ms, forever (F:109-112)
                d = a.port or find_port()
                if d and os.path.exists(d):
                    try:
                        return Link(SerialPort(d))
                    except OSError:
                        pass
                time.sleep(0.1)
            raise FlashError("device did not re-enumerate within 15 s")

        flash(Link(port), fw, reconnect=reconnect)
    except (FlashError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
