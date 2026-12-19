# SPDX-License-Identifier: Apache-2.0
"""sprl_install.py: COBS/framing, and end to end against the installer's real C core
(apps/installer/tests/host.c via --dry-run). The simulator needs `cc`: skipped locally
without it, FAILS when env CI is set."""
import json
import os
import re
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import sprl_install as si  # noqa: E402
import sprl_pack  # noqa: E402

TOOLS = os.path.dirname(HERE)
BUILD = os.path.join(os.path.dirname(os.path.dirname(TOOLS)), "build")


def run(*args):
    return subprocess.run([sys.executable, os.path.join(TOOLS, "sprl_install.py"), *args],
                          capture_output=True, text=True)


def need_cc(test):
    if shutil.which("cc"):
        return
    if os.environ.get("CI"):
        raise RuntimeError("CI must run the installer simulator: no cc")
    test.skipTest("no cc for the installer simulator")


def fake_sprl(size=70001, name="fake"):
    img = bytearray((i * 7 + (i >> 9)) & 0xFF for i in range(size))
    img[:8] = struct.pack("<II", 0x20010000, 0x30009)
    struct.pack_into("<IHH", img, 0x100, 0x4C525053, 1, 16)   # SDK app tag; pack seals it
    return sprl_pack.pack(bytes(img), name, "1.2.3", 0x11)


class Cobs(unittest.TestCase):
    def test_roundtrip(self):
        for data in (b"", b"\0", b"\0\0", b"\x11\x22\0\x33", bytes(range(1, 256)) * 3,
                     bytes(254), bytes([1] * 254), bytes([1] * 253 + [0]), os.urandom(9000)):
            e = si.cobs_encode(data)
            self.assertNotIn(0, e)
            self.assertEqual(si.cobs_decode(e), data)
        self.assertEqual(si.cobs_encode(b"\x11\x22\0\x33"), bytes([3, 0x11, 0x22, 2, 0x33]))

    def test_bad_frames(self):
        for bad in (bytes([3, 1, 0]), bytes([5, 1, 2])):
            with self.assertRaises(si.InstallError):
                si.cobs_decode(bad)

    def test_link_drops_bad_crc_and_unmatched(self):
        def answer(cmd, seq, crc_xor=0, status=0):
            r = struct.pack("<BBH", cmd | 0x80, status, seq)
            return si.cobs_encode(r + struct.pack("<I", zlib.crc32(r) ^ crc_xor)) + b"\0"
        # corrupt, stale, seq-0 "bad packet", wrong cmd, junk: all dropped, never the answer
        for reply in (answer(1, 1, 1), answer(1, 7), answer(0, 0, status=1), answer(2, 1),
                      b"\x03\x01\0", b"AT\r\0"):
            q = [reply]
            link = si.Link(lambda b: None, lambda: q.pop() if q else b"")
            with self.assertRaisesRegex(si.InstallError, "no response.*1 stale/corrupt"):
                link.call(si.INFO, timeout=0.2)
        # ... and the matching frame behind them is taken
        q = [answer(1, 1), b"AT\r\0" + answer(0, 0, status=1) + answer(1, 9) + answer(1, 1, 1)]
        link = si.Link(lambda b: None, lambda: q.pop() if q else b"")
        self.assertEqual(link.call(si.INFO, timeout=1), b"")
        link = si.Link(lambda b: None, lambda: b"")
        with self.assertRaisesRegex(si.InstallError, "no response"):
            link.call(si.INFO, timeout=0.1)
        link.seq = 0xFFFF   # seq wraps past 0 (the device's "unknown")
        with self.assertRaises(si.InstallError):
            link.call(si.INFO, timeout=0.05)
        self.assertEqual(link.seq, 1)

    def test_link_pad(self):
        """proto 8: a frame ending on a full 64-byte USB packet gets one more 0x00 (an empty
        frame); proto 7 frames go out as before."""
        for proto in (7, 8):
            out = []
            link = si.Link(out.append, lambda: b"")
            link.proto = proto
            for k in range(200):
                link._post(si.SONG_WRITE, bytes([1]) * k)
            full = [b for b in out if len(b) % 64 == 0]
            if proto == 7:
                self.assertTrue(full)
            else:
                self.assertEqual(full, [])
                padded = [b for b in out if b.endswith(b"\0\0")]
                self.assertTrue(padded)
                self.assertTrue(all(len(b) % 64 == 1 for b in padded))

    def test_link_window(self):
        """proto 7: two writes in flight, answers in order; a failure raises from a later
        request and leaves nothing in flight; window 1 = one at a time."""
        def device(fail_seq):
            q, d = [], {"most": 0}

            def write(b):
                p = si.cobs_decode(b[:-1])
                q.append((p[0], struct.unpack_from("<H", p, 2)[0]))
                d["most"] = max(d["most"], len(q))

            def read():
                if not q:
                    return b""
                cmd, seq = q.pop(0)
                r = struct.pack("<BBH", cmd | 0x80, 5 if seq == fail_seq else 0, seq)
                return si.cobs_encode(r + struct.pack("<I", zlib.crc32(r))) + b"\0"
            link = si.Link(write, read)
            link.window = 2
            return link, d
        blk = bytes(512)
        link, d = device(-1)
        for i in range(5):
            link.send(si.SONG_WRITE, struct.pack("<I", 16384 + i) + blk, timeout=1)
        self.assertEqual((d["most"], len(link.inflight)), (2, 2))
        link.flush()
        self.assertEqual(link.inflight, [])
        link, d = device(2)
        for i in range(3):
            link.send(si.SONG_WRITE, struct.pack("<I", 16384 + i) + blk, timeout=1)
        with self.assertRaisesRegex(si.InstallError, "eMMC I/O error"):
            link.send(si.SONG_WRITE, struct.pack("<I", 16387) + blk, timeout=1)
        self.assertEqual(link.inflight, [])
        link, d = device(-1)
        link.window = 1
        for i in range(3):
            link.send(si.SONG_WRITE, struct.pack("<I", 16384 + i) + blk, timeout=1)
        self.assertEqual(d["most"], 1)

    def test_status_cmd_decode_and_old_installer(self):
        def answer(status, payload=b""):
            def read():
                r = struct.pack("<BBH", si.STAT | 0x80, status, link.seq) + payload
                return si.cobs_encode(r + struct.pack("<I", zlib.crc32(r))) + b"\0"
            link = si.Link(lambda b: None, read)
            return link
        # installer < 0.3.0: status 2 (unknown command) -> "update the installer"
        with self.assertRaisesRegex(si.InstallError, "update the installer"):
            si.status(answer(2))
        with self.assertRaisesRegex(si.InstallError, "expected 20"):
            si.status(answer(0, bytes(17)))
        s = si.status(answer(0, struct.pack("<IIIIBB2x", 0x2, 0xFFFFFFFF, 3, 9999, 1, 1)))
        self.assertEqual(s, dict(boot_reason=2, image_slot=0xFFFFFFFF, selected_slot=3,
                                 swap_count=9999, lstate_valid=True, handoff_valid=True))
        self.assertEqual(si.status_lines(s), [
            "last reset       watchdog (DOG) (RESETREAS 0x00000002)", "booted slot      unknown",
            "launcher slot    3", "flash wear       9999 of ~10000 app-area erase cycles used"])
        s = si.status(answer(0, struct.pack("<IIIIBB2x", 0x10002, 5, 0xFFFFFFFF, 0, 0, 0)))
        self.assertEqual(si.status_lines(s), [
            "last reset       unknown (no handoff block from the launcher)", "booted slot      unknown",
            "launcher slot    unknown (no launcher state)", "flash wear       unknown (no launcher state)"])
        self.assertEqual(si.reset_cause(0), "power-on")
        self.assertEqual(si.reset_cause(0x1), "pin reset")
        self.assertEqual(si.reset_cause(0x8), "lockup")
        self.assertEqual(si.reset_cause(0x110004),
                         "soft reset (SREQ), wake from off by GPIO (Function), wake from off by VBUS (USB)")

    def test_status_table_matches_contracts(self):
        # CONTRACTS §6 "**Status:**" paragraph == STATUS (incl. 10 = no valid app tag)
        text = open(os.path.join(si.REPO, "docs", "CONTRACTS.md"), encoding="utf-8").read()
        para = text.split("**Status:**", 1)[1].split("\n\n", 1)[0]
        codes = {int(m) for m in re.findall(r"(?:^|[,(] ?)\s*(\d+) [a-z]", para)}
        self.assertEqual(codes - {0}, set(si.STATUS))
        self.assertEqual(si.STATUS[10], "no valid app tag")

    def test_timeouts_cover_the_device_bound(self):
        # CONTRACTS §6: WRITE <= 9 written blocks + 1 read; host waits that + margin
        self.assertGreaterEqual(si.timeout_for(si.WRITE), 9 * 1.5 + 0.8 + 5)
        self.assertGreaterEqual(si.timeout_for(si.COMMIT, 0xCD000),
                                (0xCD000 // 512) * 0.8 + 1.5 + 0.8)
        self.assertGreaterEqual(si.timeout_for(si.LIST), 64 * 0.8)
        # mod slots (CONTRACTS §6 "Device time bounds")
        self.assertEqual(si.timeout_for(si.MOD_WRITE), si.timeout_for(si.WRITE))
        self.assertEqual(si.timeout_for(si.MOD_ERASE), si.timeout_for(si.ERASE))
        self.assertGreaterEqual(si.timeout_for(si.MOD_COMMIT, 32768), 64 * 0.8 + 2.3 + 5)
        self.assertGreaterEqual(si.timeout_for(si.MOD_LIST), 15 * 0.8 + 5)

    def test_mods_need_proto_3(self):
        def installer(proto, version):
            def read():
                p = struct.pack("<HHIIBBH16s", 1, proto, 7733248, 7602176, 64, 0, 4096,
                                version.encode())
                r = struct.pack("<BBH", si.INFO | 0x80, 0, link.seq) + p
                return si.cobs_encode(r + struct.pack("<I", zlib.crc32(r))) + b"\0"
            link = si.Link(lambda b: None, read)
            return link
        with self.assertRaisesRegex(si.InstallError, "installer 0.3.0 has no mod slots; update"):
            si.need_mods(installer(2, "0.3.0"))
        si.need_mods(installer(3, "0.4.0"))


class Simulated(unittest.TestCase):
    """The real installer core on a fake eMMC, kept in a state file between tool runs."""

    def setUp(self):
        need_cc(self)
        self.dir = tempfile.mkdtemp()
        self.state = os.path.join(self.dir, "card.img")
        self.sprl = os.path.join(self.dir, "fake.sprl")
        with open(self.sprl, "wb") as f:
            f.write(fake_sprl())

    def tearDown(self):
        shutil.rmtree(self.dir)

    def tool(self, *args):
        return run("--dry-run", "--sim-state", self.state, *args)

    def test_resync_after_stray_bytes(self):
        """A half WRITE frame (an earlier run died) and a ModemManager AT probe are
        in the device's receive buffer before the session; every call still succeeds."""
        link, close = si.open_sim(self.state)
        try:
            pkt = struct.pack("<BBH", si.WRITE, 0, 77) + struct.pack("<B3xI", 3, 512) + bytes(4096)
            link.write(si.cobs_encode(pkt + struct.pack("<I", zlib.crc32(pkt)))[:2000])
            link.write(b"AT\r")
            link.resync()
            self.assertEqual(si.info(link)["capacity_blocks"], 7733248)
            link.write(b"AT\r\0ATE0\r\0")   # junk frames mid-session: answered with seq 0
            si.push(link, fake_sprl(), 3)
            self.assertEqual(si.listing(link)[3]["size"], 70001)
            self.assertEqual(si.info(link)["slots"], 64)
        finally:
            close()

    def test_info(self):
        r = self.tool("info")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("capacity_blocks  7733248", r.stdout)
        self.assertIn(f"lib_start        {7733248 - 131072}", r.stdout)
        self.assertIn("version          0.10.0", r.stdout)
        self.assertIn("proto            9", r.stdout)

    def test_push_ls_boot_rm(self):
        r = self.tool("push", "--yes-untested",self.sprl, "--slot", "3")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("100%", r.stderr)
        self.assertIn("slot 3: fake 1.2.3 committed", r.stdout)
        r = self.tool("ls")
        lines = r.stdout.splitlines()
        self.assertEqual(len(lines), 64)
        self.assertRegex(lines[3], r"^ 3  fake  1\.2\.3  70001 B")
        self.assertEqual([ln for i, ln in enumerate(lines) if i != 3], [f"{i:2}  -" for i in
                                                                       range(64) if i != 3])
        r = self.tool("boot", "--slot", "3")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("sim: GPREGRET2=0x83", r.stderr)
        r = self.tool("rm", "--slot", "3")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(" 3  -", self.tool("ls").stdout)
        r = self.tool("boot", "--slot", "3")
        self.assertEqual(r.returncode, 1)
        self.assertIn("slot is empty", r.stderr)

    def test_mod_push_ls_rm(self):
        import sprl_mod
        mods = os.path.join(si.REPO, "mods", "examples")
        files = {}
        for n in ("blink", "button-piano"):
            files[n] = os.path.join(self.dir, n + ".sprlmod")
            with open(files[n], "wb") as f:
                f.write(sprl_mod.pack(os.path.join(mods, n)))
        r = self.tool("mod", "ls")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines(), [f"{i:2}  -" for i in range(15)])
        r = self.tool("mod", "push", files["blink"], "--slot", "0")   # no trust gate for mods
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("mod slot 0: blink 1.0 committed", r.stdout)
        r = self.tool("mod", "push", files["button-piano"], "--slot", "14")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("100%", r.stderr)
        lines = self.tool("mod", "ls").stdout.splitlines()
        with open(files["blink"], "rb") as f:
            blob = bytearray(f.read())
        sha = sprl_mod.check(bytes(blob))["sha256"]
        self.assertRegex(lines[0], r"^ 0  blink  %d B  sha256 %s  icon 0b00010000  led$"
                         % (os.path.getsize(files["blink"]), sha[:16]))
        self.assertRegex(lines[14], r"^14  button-piano  \d+ B")
        self.assertEqual(lines[1:14], [f"{i:2}  -" for i in range(1, 14)])
        # the image library is untouched, and the reverse
        self.assertEqual(self.tool("ls").stdout.splitlines(), [f"{i:2}  -" for i in range(64)])
        r = self.tool("mod", "rm", "--slot", "0")
        self.assertEqual((r.returncode, r.stdout), (0, "mod slot 0: erased\n"))
        self.assertTrue(self.tool("mod", "ls").stdout.startswith(" 0  -\n"))
        # a bad mod is refused before the device; slot 15 doesn't exist
        blob[-1] ^= 1
        with open(files["blink"], "wb") as f:
            f.write(blob)
        r = self.tool("mod", "push", files["blink"], "--slot", "1")
        self.assertEqual(r.returncode, 1)
        self.assertIn("crc32", r.stderr)
        self.assertNotEqual(self.tool("mod", "rm", "--slot", "15").returncode, 0)

    def test_bad_input_refused_before_the_device(self):
        blob = bytearray(fake_sprl())
        blob[-1] ^= 1
        with open(self.sprl, "wb") as f:
            f.write(blob)
        r = self.tool("push", "--yes-untested",self.sprl, "--slot", "2")
        self.assertEqual(r.returncode, 1)
        self.assertIn("sha256", r.stderr)
        self.assertFalse(os.path.exists(self.state))   # simulator never started
        self.assertNotEqual(run("--dry-run", "rm", "--slot", "64").returncode, 0)
        self.assertNotEqual(run("--sim-state", self.state, "ls").returncode, 0)

    def test_stats(self):
        """STATS on the harness: no timing hook there, so every counter is 0."""
        r = self.tool("stats", "--clear")
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = r.stdout.splitlines()
        self.assertEqual(lines[:len(si.STATS_FIELDS)], [f"{k:16} 0" for k in si.STATS_FIELDS])

    def test_status(self):
        """STATUS on the harness: host.c's fixed device (slot 0 after SREQ, lstate 7 swaps)."""
        r = self.tool("status")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines(), [
            "last reset       soft reset (SREQ) (RESETREAS 0x00000004)",
            "booted slot      0",
            "launcher slot    0",
            "flash wear       7 of ~10000 app-area erase cycles used"])
        self.assertFalse(r.stderr)

    def test_untested_needs_yes_untested(self):
        """An image not in verified.json: warned and refused before the device without
        --yes-untested; listed there, it installs without the flag."""
        r = self.tool("push", self.sprl, "--slot", "2")
        self.assertEqual(r.returncode, 1)
        self.assertIn("has not run on hardware", r.stderr)
        self.assertIn("~13 s", r.stderr)
        self.assertIn("battery must be unplugged", r.stderr)
        self.assertIn("--yes-untested", r.stderr)
        self.assertFalse(os.path.exists(self.state))   # simulator never started
        sha = sprl_pack.parse(fake_sprl())["sha256"]
        listed = os.path.join(self.dir, "verified.json")
        with open(listed, "w") as f:
            json.dump([{"sha256": sha.upper(), "name": "fake", "version": "1.2.3",
                        "date": "2026-12-16", "note": "test"}], f)
        old, si.VERIFIED = si.VERIFIED, listed
        try:
            self.assertEqual(si.main(["--dry-run", "--sim-state", self.state, "push", self.sprl,
                                      "--slot", "2"]), 0)
        finally:
            si.VERIFIED = old
        self.assertRegex(self.tool("ls").stdout.splitlines()[2], r"^ 2  fake  1\.2\.3")

    def test_verified_json_shape(self):
        """The tracked list: an array of {sha256, name, version, date, note}."""
        with open(si.VERIFIED, encoding="utf-8") as f:
            entries = json.load(f)
        self.assertIsInstance(entries, list)
        for e in entries:
            self.assertEqual(set(e), {"sha256", "name", "version", "date", "note"})
            self.assertRegex(e["sha256"], r"^[0-9a-f]{64}$")
        self.assertEqual(si.verified(), {e["sha256"] for e in entries})

    def test_slot0_note_and_overwrite(self):
        r = self.tool("push", "--yes-untested",self.sprl, "--slot", "0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("slot 0 holds the installer", r.stderr)
        with open(self.sprl, "wb") as f:
            f.write(fake_sprl(5000, "other"))
        self.assertEqual(self.tool("push", "--yes-untested",self.sprl, "--slot", "0").returncode, 0)
        self.assertRegex(self.tool("ls").stdout.splitlines()[0], r"^ 0  other  1\.2\.3  5000 B")

    def test_tiny_and_full_images(self):
        for size, slot in ((0x111, 7), (sprl_pack.APP_SIZE_MAX, 63)):
            with open(self.sprl, "wb") as f:
                f.write(fake_sprl(size))
            r = self.tool("push", "--yes-untested",self.sprl, "--slot", str(slot))
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertRegex(self.tool("ls").stdout.splitlines()[slot], rf"  {size} B")
        # slot 63 is in the second BOOT_SLOT range (CONTRACTS §2a)
        r = self.tool("boot", "--slot", "63")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("GPREGRET2 = 0xef", r.stdout)
        self.assertIn("sim: GPREGRET2=0xEF", r.stderr)
        self.assertIn("launcher installs slot 63", r.stderr)

    def test_boot_slot_code(self):
        """Two ranges around the chattock codes; same as sprl/abi.h."""
        self.assertEqual([si.boot_slot_code(n) for n in (0, 31, 32, 63)], [0x80, 0x9F, 0xD0, 0xEF])
        codes = {si.boot_slot_code(n) for n in range(si.SLOTS)}
        self.assertEqual(len(codes), 64)
        self.assertFalse(codes & {*range(0xA4, 0xAB), *range(0xB0, 0xB6), *range(0xC0, 0xC4)})

    def test_real_midi_build(self):
        """pack midi -> push slot 3 -> ls -> boot 3, if build/midi exists."""
        binp = os.path.join(BUILD, "midi", "zephyr", "zephyr.bin")
        if not os.path.isfile(binp):
            self.skipTest("build/midi not built")
        out = os.path.join(self.dir, "midi.sprl")
        r = subprocess.run([sys.executable, os.path.join(TOOLS, "sprl_pack.py"), "pack", binp,
                            "-o", out, "--name", "midi", "--version", "0.1", "--icon", "0x0f"],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.tool("push", "--yes-untested", out, "--slot", "3").returncode, 0)
        self.assertRegex(self.tool("ls").stdout.splitlines()[3], r"^ 3  midi  0\.1  ")
        self.assertIn("GPREGRET2=0x83", self.tool("boot", "--slot", "3").stderr)


class ToInstaller(unittest.TestCase):
    """to-installer on a fake port list and a pty as the app's console (no device): the boot
    line is the one the SDK parser takes (sdk/lib/sprl/tests/test_concmd.c), it reaches the
    "device" while a logger holds the tty open, and the installer port is waited for."""

    def setUp(self):
        self.master, self.slave = os.openpty()   # master = the device side
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        self.path = os.ttyname(self.slave)

    def ports(self, *seq):
        """comports() returning seq[0], seq[1], ... (the last one for good)."""
        calls = []

        def comports():
            calls.append(1)
            return [SimpleNamespace(device=d, vid=v, pid=p) for d, v, p in seq[min(len(calls), len(seq)) - 1]]
        return comports

    def read_master(self):
        out = b""
        while select.select([self.master], [], [], 0.2)[0]:
            out += os.read(self.master, 4096)
        return out

    def test_boot_line(self):
        self.assertEqual(si.boot_line(0), b"\nsprl:boot-slot 0 02757389\n")
        self.assertEqual(si.boot_line(63), b"\nsprl:boot-slot 63 afee67ea\n")

    def test_sends_and_waits_with_a_logger_open(self):
        import termios
        import tty
        logger = os.open(self.path, os.O_RDONLY | os.O_NOCTTY)   # e.g. `sprl log`
        self.addCleanup(os.close, logger)
        tty.setraw(logger)
        before = termios.tcgetattr(logger)
        app = [(self.path, 0x2fe3, 0x0004), ("/dev/ttyS0", 0x1234, 1)]
        inst = [("/dev/ttyACM7", 0x1209, 0x5370)]
        sleeps = []
        port = si.to_installer(comports=self.ports(app, app, app, app, inst), sleep=sleeps.append)
        self.assertEqual(port, "/dev/ttyACM7")
        self.assertEqual(len(sleeps), 3)
        self.assertEqual(self.read_master(), si.boot_line(0))   # raw: no \r added
        self.assertEqual(termios.tcgetattr(logger), before)
        os.write(self.master, b"CPU 12%\r\n")   # the logger still reads the device
        self.assertEqual(os.read(logger, 64), b"CPU 12%\r\n")

    def test_installer_already_up(self):
        inst = [("/dev/ttyACM7", 0x1209, 0x5370), (self.path, 0x2fe3, 4)]
        self.assertEqual(si.to_installer(comports=self.ports(inst)), "/dev/ttyACM7")
        self.assertEqual(self.read_master(), b"")   # nothing sent

    def test_errors(self):
        with self.assertRaisesRegex(si.InstallError, "no app console"):
            si.to_installer(comports=self.ports([("/dev/ttyS0", 0x1234, 1)]))
        two = [(self.path, 0x2fe3, 4), ("/dev/ttyACM9", 0x2fe3, 5)]
        with self.assertRaisesRegex(si.InstallError, "more than one app console"):
            si.to_installer(comports=self.ports(two))
        self.assertEqual(self.read_master(), b"")
        with self.assertRaisesRegex(si.InstallError, "no installer .* within 1 s"):
            si.to_installer(timeout=1, comports=self.ports([(self.path, 0x2fe3, 4)]),
                            sleep=lambda s: None)
        self.assertEqual(self.read_master().replace(b"\r\n", b"\n"), si.boot_line(0))

    def test_explicit_app_port(self):
        inst = [("/dev/ttyACM7", 0x1209, 0x5370)]
        port = si.to_installer(self.path, comports=self.ports([], inst), sleep=lambda s: None)
        self.assertEqual(port, "/dev/ttyACM7")
        self.assertEqual(self.read_master().replace(b"\r\n", b"\n"), si.boot_line(0))

    def test_cli_refuses_dry_run(self):
        r = run("--dry-run", "to-installer")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("no app console", r.stderr)


if __name__ == "__main__":
    unittest.main()
