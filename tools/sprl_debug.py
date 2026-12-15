#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""sp-1ral debug kit, host side (docs/SDK-PLAN.md P1, CONTRACTS.md §8). It never flashes and
never talks to the TE bootloader. The only bytes it sends are the debug kit's read-only shell
commands (`sprl info`, `sprl threads`), and only to a debug-kit device (1209:0007) or the port
you name.

  sprl_debug.py log    [--port P | --pty PATH]   print the device log (reconnects on --port)
  sprl_debug.py dump   [--port P | --from-file F] [--elf-dir D] [--no-gdb]
                       check a crash dump, pick the ELF by app tag, open it in GDB
  sprl_debug.py doctor [--port P]                `sprl info`, and the installer's slots
  sprl_debug.py stats  [--port P] [--watch SEC]  `sprl threads` (stack use)

Without --port the device is found by its USB ID, 1209:0007 (CONFIG_SPRL_DEBUG; listed in
tools/udev/60-sprl.rules). Other sp-1ral IDs (installer, spike, midi, TE bootloader) are
never sent anything; `doctor` hands the installer to sprl_install.py ls.
--pty is a native_sim UART (sp1-sim): "uart connected to pseudotty: /dev/pts/N".
Exit codes: 0 ok, 1 error, 2 no device, 3 no valid dump, 4 no ELF for the dump's tag.
"""
import argparse
import errno
import glob
import os
import re
import select
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import time
import tty
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sprl_pack import TAG_CRC_OFF, SprlError, seal  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WS = os.path.dirname(REPO)
ZEPHYR = os.environ.get("ZEPHYR_BASE") or os.path.join(WS, "zephyr")
DEBUG_KIT = (0x1209, 0x0007)   # sdk/lib/sprl/debug/Kconfig CDC_ACM_SERIAL_VID/PID
INSTALLER = (0x1209, 0x0006)   # tools/sprl_install.py USB_VID/USB_PID
EXIT_OK, EXIT_ERR, EXIT_NO_DEVICE, EXIT_NO_DUMP, EXIT_NO_ELF = 0, 1, 2, 3, 4

DUMP_HDR = struct.Struct("<8sHHIIII")   # CONTRACTS §8 struct sprl_dump_hdr
DUMP_MAGIC, DUMP_VERSION, DUMP_TRUNCATED = b"SPRLDUMP", 1, 0x0001
HDR_LINE, CD = "#SPRL-HDR:", "#CD:"   # text form: header line, then Zephyr's #CD: block
DUMP_WAIT_S = 10       # dump --port: how long to listen for a dump
RECONNECT_S = 0.5
ANSI = re.compile(rb"\x1b\[[0-9;?]*[ -/]*[@-~]")
PROMPT = re.compile(r"(?m)^\S*:~\$ ")


class DeviceError(Exception):
    pass


class DumpError(Exception):
    pass


# ---- devices ----

def usb_ports():
    """[(device, vid, pid)] of the host's USB serial ports (pyserial; none without it)."""
    try:
        from serial.tools import list_ports
    except ImportError:
        return []
    return [(p.device, p.vid, p.pid) for p in list_ports.comports() if p.vid is not None]


def find_ports(ids):
    return sorted(dev for dev, vid, pid in usb_ports() if (vid, pid) in ids)


def pick_port(port):
    """--port (if it exists), else the one debug device found, else None."""
    if port:
        return port if os.path.exists(port) else None
    hits = find_ports({DEBUG_KIT})
    if len(hits) > 1:
        raise DeviceError(f"more than one debug device: {hits}; pass --port")
    return hits[0] if hits else None


def no_device():
    print("no device: no debug kit (%04x:%04x) found (CONFIG_SPRL_DEBUG off? pass --port)"
          % DEBUG_KIT, file=sys.stderr)
    return EXIT_NO_DEVICE


def open_tty(path):
    try:
        fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    except OSError as e:
        raise DeviceError(f"{path}: {e.strerror}") from None
    if os.isatty(fd):
        tty.setraw(fd, termios.TCSANOW)   # TCSAFLUSH would drop what is already queued
    return fd


def read_some(fd, wait):
    """Bytes available within `wait` s; b"" if none; None once the other side is gone."""
    if not select.select([fd], [], [], wait)[0]:
        return b""
    try:
        return os.read(fd, 4096) or None
    except OSError as e:
        if e.errno == errno.EIO:   # pty master closed / USB device gone
            return None
        raise


def shell(path, cmd, timeout=5.0):
    """Run one shell command; its output between the echo and the next prompt."""
    fd = open_tty(path)
    try:
        os.write(fd, b"\x15" + cmd.encode() + b"\r")   # Ctrl-U: clear a half-typed line, don't run it
        buf, end = b"", time.monotonic() + timeout
        while time.monotonic() < end:
            chunk = read_some(fd, 0.1)
            if chunk is None:
                break
            buf += chunk
            text = ANSI.sub(b"", buf).decode(errors="replace").replace("\r", "")
            i = text.rfind(cmd + "\n")
            m = PROMPT.search(text, i + len(cmd) + 1) if i >= 0 else None
            if m:
                return text[i + len(cmd) + 1:m.start()].rstrip("\n")
    finally:
        os.close(fd)
    raise DeviceError(f"{path}: no shell reply to `{cmd}` (is CONFIG_SPRL_DEBUG on?)")


def stream(path, out):
    """Copy the port to `out` until the device goes away."""
    fd = open_tty(path)
    try:
        while (chunk := read_some(fd, 1.0)) is not None:
            out.write(chunk)
            out.flush()
    finally:
        os.close(fd)


# ---- dumps ----

def dump_from_text(text):
    """The last dump in a log: `#SPRL-HDR:<hex>`, then `#CD:BEGIN#`, `#CD:<hex>`.., `#CD:END#`."""
    lines = text.splitlines()
    start = max((i for i, l in enumerate(lines) if HDR_LINE in l), default=None)
    if start is None:
        raise DumpError("no dump in the input (no " + HDR_LINE + " line)")
    blob, state = bytearray(), "hdr"
    try:
        blob += bytes.fromhex(lines[start].split(HDR_LINE, 1)[1].strip())
        for line in lines[start + 1:]:
            if CD not in line:
                continue
            rest = line.split(CD, 1)[1].strip()
            if rest == "BEGIN#":
                state = "body"
            elif rest == "END#":
                return bytes(blob)
            elif rest.startswith("ERROR"):
                raise DumpError("the device could not write the dump (#CD:ERROR)")
            elif state == "body":
                blob += bytes.fromhex(rest)
    except ValueError as e:
        raise DumpError(f"bad hex in the dump: {e}") from None
    raise DumpError("dump is incomplete (no #CD:END#)")


def parse_dump(blob):
    """Check a dump (header + payload). Returns (header dict, payload). Raises DumpError."""
    if len(blob) < DUMP_HDR.size:
        raise DumpError(f"dump is {len(blob)} B, shorter than its {DUMP_HDR.size} B header")
    magic, ver, flags, n, tag_crc, tag_size, crc = DUMP_HDR.unpack_from(blob)
    if magic != DUMP_MAGIC:
        raise DumpError(f"bad magic {magic!r}")
    if ver != DUMP_VERSION:
        raise DumpError(f"dump version {ver}, this tool reads {DUMP_VERSION}")
    payload = blob[DUMP_HDR.size:]
    if len(payload) != n:
        raise DumpError(f"payload is {len(payload)} B, header says {n} B")
    if zlib.crc32(payload, zlib.crc32(blob[:DUMP_HDR.size - 4])) != crc:
        raise DumpError("CRC mismatch: the dump is corrupt")
    return {"flags": flags, "len": n, "tag_crc32": tag_crc, "tag_size": tag_size}, payload


def elf_tags(elf_dir):
    """[(zephyr.elf, tag crc32, tag size)] for every build under elf_dir that has the
    zephyr.bin beside it; the tag is what `sprl_pack.py seal` puts in the image."""
    out = []
    for elf in sorted(glob.glob(os.path.join(elf_dir, "**", "zephyr.elf"), recursive=True)):
        try:
            with open(os.path.join(os.path.dirname(elf), "zephyr.bin"), "rb") as f:
                img = seal(f.read())
        except (OSError, SprlError):
            continue   # no bin (native_sim) or no app tag
        out.append((elf, struct.unpack_from("<I", img, TAG_CRC_OFF)[0], len(img)))
    return out


def find_gdb():
    sdk = os.environ.get("ZEPHYR_SDK_INSTALL_DIR")
    cands = ([os.path.join(sdk, "gnu", "arm-zephyr-eabi", "bin", "arm-zephyr-eabi-gdb")]
             if sdk else [])
    cands += sorted(glob.glob(os.path.expanduser(
        "~/zephyr-sdk-*/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb")), reverse=True)
    return shutil.which("arm-zephyr-eabi-gdb") or next(
        (c for c in cands if os.access(c, os.X_OK)), None)


def read_port_dump(path):
    fd = open_tty(path)
    buf, end = b"", time.monotonic() + DUMP_WAIT_S
    try:
        while time.monotonic() < end and b"#CD:END#" not in buf:
            chunk = read_some(fd, 0.2)
            if chunk is None:
                break
            buf += chunk
    finally:
        os.close(fd)
    if HDR_LINE.encode() not in buf:
        raise DumpError(f"no dump on {path} within {DUMP_WAIT_S} s (sp1 has no dump storage "
                        "until S2, CONTRACTS §8)")
    return dump_from_text(buf.decode(errors="replace"))


# ---- commands ----

def cmd_log(a):
    out = sys.stdout.buffer
    if a.pty:
        stream(a.pty, out)
        return EXIT_OK
    path = pick_port(a.port)
    if not path:
        return no_device()
    while True:
        try:
            stream(path, out)
        except DeviceError:
            pass
        print("-- device gone, waiting (after a crash the launcher has no USB: the log "
              "resumes when the app runs again; Ctrl-C stops)", file=sys.stderr)
        path = None
        while not path:
            time.sleep(RECONNECT_S)
            path = pick_port(a.port)


def cmd_dump(a):
    try:
        if a.from_file:
            with open(a.from_file, "rb") as f:
                raw = f.read()
            blob = raw if raw.startswith(DUMP_MAGIC) else dump_from_text(
                raw.decode(errors="replace"))
        else:
            path = pick_port(a.port)
            if not path:
                return no_device()
            blob = read_port_dump(path)
        hdr, payload = parse_dump(blob)
    except DumpError as e:
        print(f"no valid dump: {e}", file=sys.stderr)
        return EXIT_NO_DUMP
    tag = (hdr["tag_crc32"], hdr["tag_size"])
    print(f"dump: {hdr['len']} B, app tag crc32 {tag[0]:#010x} size {tag[1]}")
    if hdr["flags"] & DUMP_TRUNCATED:
        print("warning: dump truncated (raise CONFIG_SPRL_DEBUG_DUMP_SIZE)", file=sys.stderr)
    hits = [elf for elf, crc, size in elf_tags(a.elf_dir) if (crc, size) == tag]
    if not hits:
        print(f"no ELF for tag {tag[0]:#010x}/{tag[1]} under {a.elf_dir} (never guessed: "
              "rebuild the exact image, or pass --elf-dir)", file=sys.stderr)
        return EXIT_NO_ELF
    elf = hits[0]
    print(f"elf: {elf}" + (f" (same image also in {len(hits) - 1} more)" if hits[1:] else ""))
    gdb = None if a.no_gdb else find_gdb()
    if not gdb:   # print the command; its dump file stays (the caller runs GDB later)
        if not a.no_gdb:
            print("arm-zephyr-eabi-gdb not found (Zephyr SDK); run this yourself:",
                  file=sys.stderr)
        print(shlex.join(gdb_cmd("arm-zephyr-eabi-gdb", elf, payload,
                                 tempfile.mkdtemp(prefix="sprl-dump-"))))
        return EXIT_OK if a.no_gdb else EXIT_ERR
    with tempfile.TemporaryDirectory(prefix="sprl-dump-") as tmp:   # removed after GDB
        subprocess.call(gdb_cmd(gdb, elf, payload, tmp))
    return EXIT_OK


def gdb_cmd(gdb, elf, payload, tmp):
    """Write the coredump stream to tmp; GDB on the ELF through Zephyr's coredump server."""
    out = os.path.join(tmp, "coredump.bin")
    with open(out, "wb") as f:
        f.write(payload)
    server = [sys.executable, os.path.join(ZEPHYR, "scripts", "coredump",
                                           "coredump_gdbserver.py"), "--pipe", elf, out]
    return [gdb, "-q", elf, "-ex", "target remote | " + shlex.join(server)]


def cmd_doctor(a):
    found = False
    try:
        path = pick_port(a.port)
    except DeviceError as e:   # e.g. two debug kits: say so, still list the installer
        found, path = True, None
        print(f"== {e}")
    if path:
        found = True
        print(f"== debug kit on {path}: sprl info")
        try:
            print(shell(path, "sprl info"))
        except DeviceError as e:
            print(f"   {e}")
    inst = find_ports({INSTALLER})
    if inst:
        found = True
        print(f"== installer on {inst[0]}: sprl_install.py ls")
        import sprl_install
        sprl_install.main(["--port", inst[0], "ls"])
    return EXIT_OK if found else no_device()


def cmd_stats(a):
    path = pick_port(a.port)
    if not path:
        return no_device()
    while True:
        print(shell(path, "sprl threads"), flush=True)
        if not a.watch:
            return EXIT_OK
        time.sleep(a.watch)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("log", help="print the device log")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--port")
    g.add_argument("--pty", help="native_sim pty (no reconnect)")
    p = sub.add_parser("dump", help="check a crash dump and open it in GDB")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--port")
    g.add_argument("--from-file", help="binary dump, or a log with the text form")
    p.add_argument("--elf-dir", default=os.path.join(WS, "build"),
                   help="search zephyr.elf + zephyr.bin here (default: workspace build/)")
    p.add_argument("--no-gdb", action="store_true", help="print the GDB command instead")
    p = sub.add_parser("doctor", help="what the device says about itself")
    p.add_argument("--port")
    p = sub.add_parser("stats", help="thread stack usage")
    p.add_argument("--port")
    p.add_argument("--watch", type=float, metavar="SEC", help="repeat every SEC seconds")
    a = ap.parse_args(argv)
    try:
        return {"log": cmd_log, "dump": cmd_dump, "doctor": cmd_doctor, "stats": cmd_stats}[a.cmd](a)
    except DeviceError as e:
        print(f"error: {e}", file=sys.stderr)
        return EXIT_ERR
    except KeyboardInterrupt:
        return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
