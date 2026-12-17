# SPDX-License-Identifier: Apache-2.0
"""sprl_debug.py against fakes only: pty pairs replay a recorded log and shell transcript,
synthetic crash dumps in the CONTRACTS §8 format (checked with Zephyr's own coredump
parsers), GDB mocked. No real device or serial port is touched."""
import contextlib
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import tty
import unittest
import zlib
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import sprl_debug as sd  # noqa: E402
import sprl_pack  # noqa: E402

CD_SCRIPTS = os.path.join(sd.ZEPHYR, "scripts", "coredump")

# Recorded from the template on sp1-sim (CONFIG_SPRL_DEBUG=y).
PROMPT = b"\x1b[1;32muart:~$ \x1b[m"
INFO = (b"build: zephyr 4.5.0 sp1/nrf52840\r\ntag: crc32 0x5c8b343c size 106292\r\n"
        b"reset: 0x00000004\r\ngpregret2: 0x00\r\nhandoff: empty request=0 slot=0xffffffff "
        b"boot_reason=0x00000000 boot_count=0\r\nuptime: 82060 ms\r\n")
THREADS = (b" thread               prio state        stack  used\r\n"
           b"*shell_uart              14 running       2048   912\r\n"
           b" main                     0 suspended     1024   512\r\n")
LOG = (b"*** Booting Zephyr OS build 41d10b597304 ***\r\n"
       b"[00:00:00.000,000] \x1b[0m<inf> app: hello from sp-1ral template\x1b[0m\r\n"
       b"[00:00:00.000,000] \x1b[0m<inf> app: RESETREAS at boot: 0x00000004\x1b[0m\r\n")


def setUpModule():
    # Never enumerate (let alone open) the host's real serial ports; tests patch their own.
    p = mock.patch.object(sd, "usb_ports", return_value=[])
    p.start()
    unittest.addModuleCleanup(p.stop)


def coredump_payload():
    """Zephyr coredump stream as the ARM Cortex-M port writes it (coredump_core.c,
    arch/arm/core/cortex_m/coredump.c): header v2, arch block v3, one memory block."""
    hdr = struct.pack("<ccHHBBI", b"Z", b"E", 2, 3, 5, 0, 3)   # ARM_CORTEX_M, 2**5 bit, OOPS
    regs = struct.pack("<19I", *range(19))
    mem = bytes(range(16))
    return (hdr + struct.pack("<cHH", b"A", 3, len(regs)) + regs
            + struct.pack("<cHII", b"M", 1, 0x20000000, 0x20000000 + len(mem)) + mem)


def sprl_dump(payload, tag, flags=0):
    head = struct.pack("<8sHHIII", b"SPRLDUMP", 1, flags, len(payload), *tag)
    return head + struct.pack("<I", zlib.crc32(payload, zlib.crc32(head))) + payload


def text_form(blob):
    """CONTRACTS §8 text form inside log noise, as a device would print it."""
    pre = "[00:00:01.234,000] <err> sprl: "
    rows = [pre + sd.HDR_LINE + blob[:28].hex(), pre + "#CD:BEGIN#"]
    body = blob[28:]
    rows += [pre + "#CD:" + body[i:i + 64].hex() for i in range(0, len(body), 64)]
    return "\n".join(["boot noise", *rows, pre + "#CD:END#", "after"]) + "\n"


def image(seed):
    """A sealed fake image with the §3a tag at 0x100; returns (bytes, (crc32, size))."""
    img = bytearray(seed * 0x200)
    struct.pack_into("<IHHII", img, 0x100, 0x4C525053, 1, 16, 0, 0)
    img = sprl_pack.seal(bytes(img))
    return img, (struct.unpack_from("<I", img, 0x10C)[0], len(img))


def pty_pair():
    master, slave = os.openpty()
    tty.setraw(slave)
    return master, slave, os.ttyname(slave)


class FakeShell(threading.Thread):
    """Device end of a pty: answers each known command with its recorded reply."""
    def __init__(self, master, replies):
        super().__init__(daemon=True)
        self.master, self.replies, self.seen = master, replies, []

    def run(self):
        buf = b""
        while True:
            try:
                data = os.read(self.master, 1024)
            except OSError:
                return
            buf += data
            *lines, buf = buf.split(b"\r")
            for raw in lines:
                self.seen.append(raw.decode())
                cmd = raw.lstrip(b"\x15")   # Ctrl-U clears the line
                if not cmd:
                    continue
                reply = self.replies.get(cmd.decode(), cmd + b": command not found\r\n")
                os.write(self.master, b"\r\n" + PROMPT + cmd + b"\r\n" + reply + PROMPT)


class Out:
    """sys.stdout stand-in with .buffer, readable while a tool thread writes to it."""
    def __enter__(self):
        self.raw = io.BytesIO()
        self.wrap = io.TextIOWrapper(self.raw, write_through=True)
        self.old, sys.stdout = sys.stdout, self.wrap
        return self

    def __exit__(self, *exc):
        sys.stdout = self.old

    def wait_for(self, data, timeout=5):
        end = time.monotonic() + timeout
        while data not in self.raw.getvalue():
            if time.monotonic() > end:
                raise AssertionError(f"{data!r} not in {self.raw.getvalue()!r}")
            time.sleep(0.01)


def run_main(*argv):
    err = io.StringIO()
    with Out() as out, contextlib.redirect_stderr(err):
        rc = sd.main(list(argv))
    return rc, out.raw.getvalue().decode(), err.getvalue()


class Ports(unittest.TestCase):
    def test_debug_kit_id_in_udev_rules(self):
        with open(os.path.join(os.path.dirname(HERE), "udev", "60-sprl.rules")) as f:
            self.assertIn('ATTRS{idVendor}=="1209", ATTRS{idProduct}=="726c"', f.read())
        self.assertEqual(sd.DEBUG_KIT, (0x1209, 0x726C))

    def test_autodetect_only_the_debug_kit(self):
        """Never the installer (raw protocol), TE bootloader, spike (has `spike selfwrite`)
        or sp1-midi: only 1209:726C gets shell commands."""
        others = [("/dev/ttyACM0", 0x1209, 0x5370), ("/dev/ttyACM1", 0x2367, 0x1701),
                  ("/dev/ttyACM3", 0x1209, 0x0005), ("/dev/ttyACM4", 0x1209, 0x0001),
                  ("/dev/ttyUSB0", 0x0403, 0x6001)]
        with mock.patch.object(sd, "usb_ports", return_value=others + [("/dev/ttyACM2", 0x1209, 0x726C)]):
            self.assertEqual(sd.pick_port(None), "/dev/ttyACM2")
        with mock.patch.object(sd, "usb_ports", return_value=others):
            self.assertIsNone(sd.pick_port(None))
            for argv in (["doctor"], ["stats"], ["log"], ["dump"]):
                with mock.patch.object(sd, "open_tty", side_effect=AssertionError("opened")), \
                        mock.patch("sprl_install.main", return_value=0) as inst:
                    rc = run_main(*argv)[0]
                self.assertEqual(rc, 0 if argv == ["doctor"] else sd.EXIT_NO_DEVICE, argv)
                if argv == ["doctor"]:   # the installer only via sprl_install.py ls
                    inst.assert_called_once_with(["--port", "/dev/ttyACM0", "ls"])

    def test_no_device(self):
        with mock.patch.object(sd, "usb_ports", return_value=[]):
            for argv in (["log"], ["doctor"], ["stats"], ["dump"],
                         ["log", "--port", "/nonexistent/tty"]):
                self.assertEqual(run_main(*argv)[0], sd.EXIT_NO_DEVICE, argv)


class Log(unittest.TestCase):
    def test_pty_replay(self):
        master, slave, path = pty_pair()
        self.addCleanup(os.close, slave)
        os.write(master, LOG)
        with Out() as out:
            t = threading.Thread(target=lambda: setattr(self, "rc", sd.main(["log", "--pty", path])))
            t.start()
            out.wait_for(LOG)
            os.close(master)   # the sim exits: the pty goes away
            t.join(5)
        self.assertFalse(t.is_alive())
        self.assertEqual(self.rc, 0)
        self.assertEqual(out.raw.getvalue(), LOG)

    def test_port_reconnects(self):
        (ma, sa, pa), (mb, sb, pb) = pty_pair(), pty_pair()
        for fd in (sa, sb):
            self.addCleanup(os.close, fd)
        os.write(ma, b"first boot\r\n")
        os.write(mb, b"second boot\r\n")
        picks = mock.Mock(side_effect=[pa, None, pb, KeyboardInterrupt()])
        with mock.patch.object(sd, "pick_port", picks), mock.patch.object(sd, "RECONNECT_S", 0.01), \
                contextlib.redirect_stderr(io.StringIO()), Out() as out:
            t = threading.Thread(target=lambda: setattr(self, "rc", sd.main(["log"])))
            t.start()
            out.wait_for(b"first boot\r\n")
            os.close(ma)       # unplugged
            out.wait_for(b"second boot\r\n")
            os.close(mb)
            t.join(5)
        self.assertFalse(t.is_alive())
        self.assertEqual(self.rc, 0)
        self.assertEqual(out.raw.getvalue(), b"first boot\r\nsecond boot\r\n")


class Shell(unittest.TestCase):
    def fake(self, replies):
        master, slave, path = pty_pair()
        self.addCleanup(os.close, slave)
        self.addCleanup(os.close, master)
        sh = FakeShell(master, replies)
        sh.start()
        return sh, path

    def test_doctor(self):
        sh, path = self.fake({"sprl info": INFO})
        ports = [(path, 0x1209, 0x726C), ("/dev/ttyACM9", 0x1209, 0x5370)]
        with mock.patch.object(sd, "usb_ports", return_value=ports), \
                mock.patch("sprl_install.main", return_value=0) as inst:
            rc, out, _ = run_main("doctor")
        self.assertEqual(rc, 0)
        self.assertIn("tag: crc32 0x5c8b343c size 106292", out)
        self.assertIn("uptime: 82060 ms", out)
        self.assertNotIn("uart:~$", out)
        inst.assert_called_once_with(["--port", "/dev/ttyACM9", "ls"])
        self.assertEqual(sh.seen, ["\x15sprl info"])   # nothing else; no bare Enter

    def test_doctor_two_debug_kits_still_lists_installer(self):
        ports = [("/dev/ttyACM1", 0x1209, 0x726C), ("/dev/ttyACM2", 0x1209, 0x726C),
                 ("/dev/ttyACM9", 0x1209, 0x5370)]
        with mock.patch.object(sd, "usb_ports", return_value=ports), \
                mock.patch.object(sd, "open_tty", side_effect=AssertionError("opened")), \
                mock.patch("sprl_install.main", return_value=0) as inst:
            rc, out, _ = run_main("doctor")
        self.assertEqual(rc, 0)
        self.assertIn("more than one debug device", out)
        inst.assert_called_once_with(["--port", "/dev/ttyACM9", "ls"])

    def test_doctor_without_debug_kit(self):
        sh, path = self.fake({})
        rc, out, _ = run_main("doctor", "--port", path)
        self.assertEqual(rc, 0)
        self.assertIn("command not found", out)

    def test_stats(self):
        sh, path = self.fake({"sprl threads": THREADS})
        rc, out, _ = run_main("stats", "--port", path)
        self.assertEqual((rc, out.strip()), (0, THREADS.decode().replace("\r", "").strip()))


class Dump(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="sprl-debug-test-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.elfs = {}
        for name, seed in (("a", b"\x11"), ("b", b"\x22")):
            d = os.path.join(self.dir, "build", name, "zephyr")
            os.makedirs(d)
            img, tag = image(seed)
            with open(os.path.join(d, "zephyr.bin"), "wb") as f:
                f.write(img)
            with open(os.path.join(d, "zephyr.elf"), "wb") as f:
                f.write(b"\x7fELF fake")
            self.elfs[name] = (os.path.join(d, "zephyr.elf"), tag)
        sim = os.path.join(self.dir, "build", "sim", "zephyr")   # native_sim: no zephyr.bin
        os.makedirs(sim)
        open(os.path.join(sim, "zephyr.elf"), "wb").close()
        self.payload = coredump_payload()

    def write(self, data, name="dump"):
        p = os.path.join(self.dir, name)
        with open(p, "wb" if isinstance(data, bytes) else "w") as f:
            f.write(data)
        return p

    def dump(self, path, *extra):
        self.seen_bin = None

        def gdb(cmd):   # mocked GDB: grab the coredump file the server would read
            with open(cmd[4].split("| ", 1)[1].split()[4], "rb") as f:
                self.seen_bin = f.read()
            return 0
        with mock.patch.object(sd, "find_gdb", return_value="/sdk/arm-zephyr-eabi-gdb"), \
                mock.patch("subprocess.call", side_effect=gdb) as call:
            rc, out, err = run_main("dump", "--from-file", path,
                                    "--elf-dir", os.path.join(self.dir, "build"), *extra)
        return rc, out, err, call

    def test_elf_tags(self):
        got = {e: (c, s) for e, c, s in sd.elf_tags(os.path.join(self.dir, "build"))}
        self.assertEqual(got, dict(self.elfs.values()))

    def test_right_elf_and_gdb(self):
        elf, tag = self.elfs["b"]
        for blob in (sprl_dump(self.payload, tag), text_form(sprl_dump(self.payload, tag))):
            rc, out, _, call = self.dump(self.write(blob))
            self.assertEqual(rc, 0)
            cmd = call.call_args[0][0]
            self.assertEqual(cmd[:3], ["/sdk/arm-zephyr-eabi-gdb", "-q", elf])
            self.assertTrue(cmd[4].startswith("target remote | "))
            server = cmd[4].split("| ", 1)[1].split()
            self.assertTrue(server[1].endswith("scripts/coredump/coredump_gdbserver.py"))
            self.assertEqual(server[2:4], ["--pipe", elf])
            self.assertEqual(self.seen_bin, self.payload)
            self.assertFalse(os.path.exists(os.path.dirname(server[4])))   # temp dir removed

    def test_no_gdb_prints_command(self):
        elf, tag = self.elfs["a"]
        rc, out, _, call = self.dump(self.write(sprl_dump(self.payload, tag)), "--no-gdb")
        self.assertEqual(rc, 0)
        call.assert_not_called()
        self.assertIn("coredump_gdbserver.py --pipe " + elf, out)
        kept = out.split()[-1].rstrip("'")   # --no-gdb keeps the dump file for the printed command
        self.addCleanup(shutil.rmtree, os.path.dirname(kept), True)
        with open(kept, "rb") as f:
            self.assertEqual(f.read(), self.payload)

    def test_wrong_tag(self):
        _, (crc, size) = self.elfs["a"]
        for tag in ((crc ^ 1, size), (crc, size + 4), (0, 0)):
            rc, _, err, call = self.dump(self.write(sprl_dump(self.payload, tag)))
            self.assertEqual(rc, sd.EXIT_NO_ELF, tag)
            self.assertIn("no ELF for tag", err)
            call.assert_not_called()

    def test_invalid_dumps(self):
        _, tag = self.elfs["a"]
        good = sprl_dump(self.payload, tag)
        bad_crc = good[:-1] + bytes([good[-1] ^ 1])
        bad_magic = b"SPRLDUMQ" + good[8:]
        bad_ver = good[:8] + b"\x02" + good[9:]
        short = good[:-3]
        long_ = good + b"\0"
        bad_hdr_crc = good[:20] + bytes([good[20] ^ 1]) + good[21:]   # tag_size field
        cases = {"crc": bad_crc, "hdr": bad_hdr_crc, "short": short, "long": long_,
                 "version": bad_ver, "tiny": good[:10], "magic-text": text_form(bad_magic),
                 "crc-text": text_form(bad_crc), "no-end": text_form(good).replace("#CD:END#", ""),
                 "error": text_form(good).replace("#CD:END#", "#CD:ERROR CANNOT DUMP#"),
                 "empty-log": "just a log\n"}
        for name, blob in cases.items():
            rc, _, err, call = self.dump(self.write(blob, name))
            self.assertEqual(rc, sd.EXIT_NO_DUMP, name)
            self.assertIn("no valid dump", err)
            call.assert_not_called()

    def test_truncated_flag_warns(self):
        _, tag = self.elfs["a"]
        rc, _, err, _ = self.dump(self.write(sprl_dump(self.payload, tag, sd.DUMP_TRUNCATED)))
        self.assertEqual(rc, 0)
        self.assertIn("truncated", err)

    def test_port_dump(self):
        _, tag = self.elfs["a"]
        master, slave, path = pty_pair()
        self.addCleanup(os.close, slave)
        self.addCleanup(os.close, master)
        os.write(master, text_form(sprl_dump(self.payload, tag)).replace("\n", "\r\n").encode())
        with mock.patch.object(sd, "find_gdb", return_value="/sdk/gdb"), \
                mock.patch("subprocess.call", return_value=0) as call:
            rc, _, _ = run_main("dump", "--port", path, "--elf-dir",
                                os.path.join(self.dir, "build"))
        self.assertEqual(rc, 0)
        self.assertEqual(call.call_args[0][0][2], self.elfs["a"][0])

    @unittest.skipUnless(os.path.isdir(CD_SCRIPTS), "needs the Zephyr tree (ZEPHYR_BASE)")
    def test_zephyr_parsers_accept_it(self):
        """The text form is what Zephyr's serial log parser reads, and the payload is what
        its coredump parser (used by coredump_gdbserver.py) accepts."""
        _, tag = self.elfs["a"]
        log = self.write(text_form(sprl_dump(self.payload, tag)), "serial.log")
        out = os.path.join(self.dir, "zephyr.bin")
        subprocess.run([sys.executable, os.path.join(CD_SCRIPTS, "coredump_serial_log_parser.py"),
                        log, out], check=True, capture_output=True)
        with open(out, "rb") as f:
            self.assertEqual(f.read(), self.payload)
        sys.path.insert(0, CD_SCRIPTS)
        try:
            from coredump_parser.log_parser import CoredumpLogFile
        finally:
            sys.path.remove(CD_SCRIPTS)
        lf = CoredumpLogFile(out)
        self.assertTrue(lf.parse())
        lf.close()
        self.assertEqual(lf.log_hdr["ptr_size"], 32)
        self.assertEqual(lf.get_arch_data()["hdr_ver"], 3)
        self.assertEqual(lf.get_memory_regions()[0]["start"], 0x20000000)


if __name__ == "__main__":
    unittest.main()
