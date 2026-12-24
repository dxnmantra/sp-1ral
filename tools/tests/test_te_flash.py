# SPDX-License-Identifier: Apache-2.0
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import te_flash as t  # noqa: E402

REPO = os.path.dirname(os.path.dirname(HERE))
JS_DIR = os.path.join(REPO, "ref/sp-1/assets/solderless-2026-05-18/utility/js")
BUILD = os.path.join(os.path.dirname(REPO), "build")
SPIKE = os.path.join(BUILD, "spike/zephyr/zephyr.bin")
NODE = shutil.which("node")
TE_FLASH = os.path.join(os.path.dirname(HERE), "te_flash.py")


def bin_of(app):
    return os.path.join(BUILD, app, "zephyr/zephyr.bin")


def cli(*args):
    return subprocess.run([sys.executable, TE_FLASH, *args], capture_output=True, text=True)


class NakPort(t.FakePort):
    """FakePort whose n-th reply to `cmd` comes back as a wrong (but crc-valid) command."""

    def __init__(self, cmd, nth=1):
        super().__init__()
        self.nak, self.nth = cmd, nth

    def write(self, b):
        super().write(b)
        r = t.parse_response(b)
        if r and r[0] == self.nak:
            self.nth -= 1
            if self.nth == 0:
                self.pending = t.build_packet(0x00, b"", r[1])
class GonePort(t.FakePort):
    """FakePort that vanishes on the reboot command, as the real port does: the read fails."""

    gone = False

    def write(self, b):
        super().write(b)
        r = t.parse_response(b)
        self.gone = bool(r and r[0] == t.CMD_REBOOT)

    def read_some(self, timeout_s):
        if self.gone:
            raise OSError("device reports readiness to read but returned no data")
        return super().read_some(timeout_s)


class TestRebootDisconnect(unittest.TestCase):
    def test_port_gone_after_reboot_is_success(self):
        fake, log = GonePort(), []
        self.assertTrue(t.flash(t.Link(fake, log=log.append), b"\xAA" * 5000, sleep=lambda s: None))
        self.assertEqual(t.parse_response(fake.writes[-1])[0], t.CMD_REBOOT)
        self.assertIn("port gone after the reboot command", log[-1])

    def test_port_gone_earlier_still_fails(self):
        fake = GonePort()
        fake.read_some = lambda timeout_s: (_ for _ in ()).throw(OSError("gone"))
        with self.assertRaises(OSError):
            t.flash(t.Link(fake, log=lambda *_: None), b"\xAA" * 5000, sleep=lambda s: None)


BOOT, UPLOAD = [0, 0, 1, 0, 0], [1, 0, 5, 1, 0]


def run_py_flash(fw, state):
    fake, sleeps = t.FakePort(bytes(state)), []
    t.flash(t.Link(fake, log=lambda *_: None), fw, sleep=lambda s: sleeps.append(round(s * 1000)),
            reconnect=lambda: t.Link(fake, log=lambda *_: None))
    return [w.hex() for w in fake.writes], sleeps


class TestAwaitReboot(unittest.TestCase):
    """After a flash the CLI says whether the device came back, like the studio (flash.mjs awaitReboot)."""

    def run_clock(self, seen, secs=10.0):
        clock = [0.0]

        def sleep(s):
            clock[0] += s
        ok, msg = t.await_reboot(lambda: seen(clock[0]), secs=secs, sleep=sleep, now=lambda: clock[0])
        return ok, msg, clock[0]

    def test_spike_comes_back(self):
        P = lambda vid, pid, dev: type("P", (), {"vid": vid, "pid": pid, "device": dev})  # noqa: E731
        boot, spike = P(0x2367, 0x1701, "/dev/ttyACM0"), P(0x1209, 0x0005, "/dev/ttyACM0")
        ok, msg, at = self.run_clock(lambda now: [boot] if now < 1.0 else [boot, spike])
        self.assertTrue(ok)
        self.assertEqual(msg, "rebooted: the new firmware is up (usb 1209:0005, /dev/ttyACM0).")
        self.assertTrue(1.0 <= at < 1.5)

    def test_nothing_comes_back(self):
        ok, msg, at = self.run_clock(lambda now: [], secs=3.0)
        self.assertFalse(ok)
        self.assertTrue(msg.startswith("no sp-1ral usb device within 3 s."))
        self.assertTrue(3.0 <= at < 3.5)


class TestFraming(unittest.TestCase):
    # Vectors produced by running the solderless JS (protocol.js crc8/buildPacket) under node.
    def test_crc8_vectors(self):
        self.assertEqual(t.crc8(b""), 0)
        self.assertEqual(t.crc8(b"\x00"), 0xEA)          # CRC8_TABLE[0], P:65
        self.assertEqual(t.crc8(b"\x51"), 0xC2)
        self.assertEqual(t.crc8(b"123456789"), 0xD8)
        self.assertEqual(t.crc8(bytes([0x51, 1, 0x52, 0])), 0xC0)

    def test_packet_vectors(self):
        self.assertEqual(t.build_packet(0x52, b"", 1).hex(), "0451015202c000")
        self.assertEqual(t.build_packet(0x46, b"", 2).hex(), "04510246024100")
        self.assertEqual(t.build_packet(0x48, t.le32(0x25), 3).hex(), "0651034804250101027800")
        self.assertEqual(t.build_packet(0x50, b"", 200).hex(), "0451c850029800")

    def test_table_is_permutation(self):
        self.assertEqual(sorted(t.CRC8_TABLE), list(range(256)))
        # sha256 of the JS table (P:64-81); the generated table must match it byte for byte.
        self.assertEqual(hashlib.sha256(t.CRC8_TABLE).hexdigest(),
                         "9628cf162c7f92519aa84ac45780e7e1e3956cbed134bca73f413b6eda395357")

    def test_cobs_round_trip(self):
        cases = [b"", b"\0", b"\0\0", b"\0\0\0", b"\x11\x22\0\x33", b"\x01" * 253,
                 b"\0" + b"\x01" * 253, b"\x01" * 253 + b"\0", bytes(range(256))[1:200] + b"\0" * 5]
        for c in cases:
            enc = t.cobs_encode(c)
            self.assertEqual(enc.count(0), 1, c)
            self.assertEqual(enc[-1], 0)
            self.assertEqual(t.cobs_decode(enc), c, c)

    def test_cobs_254_run_refused(self):
        # The JS encoder has no block split; >= 254 non-zero bytes would be mis-encoded.
        for n in (254, 255, 300):
            with self.assertRaises(ValueError):
                t.cobs_encode(b"\x01" * n)

    def test_cobs_decode_ff_block(self):
        # 0xFF code = 254 data bytes with no implied zero (P:118).
        self.assertEqual(t.cobs_decode(b"\xff" + b"\x01" * 254 + b"\x00"), b"\x01" * 254)

    def test_max_packet_fits(self):
        pkt = t.write_packet(1, 0x20000, b"\x01" * 240, 1)
        self.assertEqual(t.parse_response(pkt)[2][8:], b"\x01" * 240)

    def test_parse_response(self):
        cmd, seq, payload, ok = t.parse_response(t.build_packet(0x53, bytes(BOOT), 7))
        self.assertEqual((cmd, seq, payload, ok), (0x53, 7, bytes(BOOT), True))
        bad = bytearray(t.build_packet(0x53, bytes(UPLOAD), 7))
        bad[-2] ^= 1
        self.assertFalse(t.parse_response(bytes(bad))[3])


class TestGuards(unittest.TestCase):
    def test_low_address_refused(self):
        for addr in (0, 0x1F000, 0x1FFFF):
            with self.assertRaises(t.FlashError):
                t.write_packet(1, addr, b"\0", 1)

    def test_past_slot_refused(self):
        # CONTRACTS §1 literals: app-settings page starts at 0xFD000; never write it.
        self.assertEqual(t.MAX_IMAGE, 0xDD000)
        t.write_packet(1, 0xFD000 - 1, b"\0", 1)
        for addr, n in ((0xFD000 - 1, 2), (0xFD000, 1), (0xFE000 - 1, 2)):
            with self.assertRaises(t.FlashError):
                t.write_packet(1, addr, b"\0" * n, 1)

    def test_oversize_image_refused(self):
        with self.assertRaises(t.FlashError):
            t.flash(t.Link(t.FakePort(), log=lambda *_: None), b"\1" * (0xDD000 + 1), sleep=lambda s: None)

    def test_max_image_ends_at_settings_page(self):
        fw = bytes((i % 255) + 1 for i in range(0xDD000))   # no zero runs
        fake = t.FakePort()
        t.flash(t.Link(fake, log=lambda *_: None), fw, sleep=lambda s: None)
        ends = [t.read_le32(p[2], 4) + len(p[2]) - 8
                for p in map(t.parse_response, fake.writes) if p[0] == t.CMD_WRITE]
        self.assertEqual(max(ends), 0xFD000)

    def test_sprl_and_bad_vectors_refused(self):
        with self.assertRaises(t.FlashError):
            t.check_image(b"SPRLIMG1" + bytes(300), 0x20000)
        with self.assertRaises(t.FlashError):
            t.check_image(bytes(1024), 0x20000)

    def test_wrong_link_refused(self):
        # A 0x30000 image > 64 KB has its reset vector inside [0x20000, 0x20000+len):
        # the vectors pass, only the link address catches it.
        fw = struct.pack("<II", 0x20003A08, 0x32081) + bytes(76960)
        t.check_vectors(fw, 0x20000, t.MAX_IMAGE)              # the trap: vectors look fine
        with self.assertRaisesRegex(t.FlashError, "linked at 0x30000"):
            t.check_image(fw, 0x30000)

    def test_nak_replies_raise(self):
        fw = struct.pack("<II", 0x20003A08, 0x20101) + bytes(500)
        for cmd, nth in ((t.CMD_STATE, 1), (t.CMD_FORMAT, 1), (t.CMD_COMMIT, 1), (t.CMD_COMMIT, 2)):
            with self.assertRaises(t.FlashError, msg=(cmd, nth)):
                t.flash(t.Link(NakPort(cmd, nth), log=lambda *_: None), fw, sleep=lambda s: None)

    def test_port_constants(self):
        # R15:13-14 VID:PID, F:51 baud. Literals so an edit can't drift silently.
        self.assertEqual((t.USB_VID, t.USB_PID, t.BAUD), (0x2367, 0x1701, 115200))

    def test_state_parsed_as_raw_ints(self):
        # ASCII "10510" must NOT be treated as upload mode (watchlist W:121-125).
        self.assertNotEqual(b"10510", t.STATE_UPLOAD_MODE)
        self.assertEqual("".join(map(str, t.STATE_UPLOAD_MODE)), "10510")


@unittest.skipUnless(os.path.exists(SPIKE), "spike zephyr.bin not built")
class TestDryRun(unittest.TestCase):
    def setUp(self):
        with open(SPIKE, "rb") as f:
            self.fw = f.read()

    def test_spike_passes_sanity(self):
        t.check_image(self.fw, 0x20000)

    def test_sequence_shape(self):
        writes, sleeps = run_py_flash(self.fw, BOOT)
        cmds = [t.parse_response(bytes.fromhex(w))[0] for w in writes]
        pages = -(-len(self.fw) // 4096)
        self.assertEqual(cmds[:2], [0x52, 0x46])
        self.assertEqual(cmds[-3:], [0x48, 0x48, 0x50])
        self.assertTrue(all(c == 0x45 for c in cmds[2:-3]))
        addrs = [t.read_le32(t.parse_response(bytes.fromhex(w))[2], 4) for w in writes[2:-3]]
        self.assertEqual(min(addrs), 0x20000)
        commit = t.parse_response(bytes.fromhex(writes[-3]))[2]
        self.assertEqual(t.read_le32(commit), 0x20 + pages - 1)
        self.assertEqual(sleeps.count(100), pages - 1)

    def test_cli_dry_run(self):
        out = cli(SPIKE, "--dry-run")
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertIn("dry run OK", out.stderr)

    def test_cli_needs_yes(self):
        out = cli(SPIKE)
        self.assertEqual(out.returncode, 1)
        self.assertIn("--yes", out.stderr)

    def test_cli_bin_without_config(self):
        with tempfile.TemporaryDirectory() as d:
            b = shutil.copy(SPIKE, d)
            out = cli(b, "--dry-run")
            self.assertEqual(out.returncode, 1)
            self.assertIn("--link-addr", out.stderr)
            self.assertEqual(cli(b, "--dry-run", "--link-addr", "0x20000").returncode, 0)
            self.assertEqual(cli(b, "--dry-run", "--link-addr", "0x30000").returncode, 1)


@unittest.skipUnless(all(os.path.exists(bin_of(a)) for a in ("template", "template-sa", "spike")),
                     "build/{template,template-sa,spike} not built")
class TestRealBuildLinkAddr(unittest.TestCase):
    """Build/template (0x30000, 75 KB) passed the old vector heuristic."""

    def test_template_0x30000_refused(self):
        out = cli(bin_of("template"), "--dry-run")
        self.assertEqual(out.returncode, 1)
        self.assertIn("linked at 0x30000", out.stderr)

    def test_0x20000_builds_accepted(self):
        for app in ("spike", "template-sa"):
            out = cli(bin_of(app), "--dry-run")
            self.assertEqual(out.returncode, 0, (app, out.stderr))


def _js_or_fail():
    if NODE and os.path.isdir(JS_DIR):
        return
    msg = "node or mirrored solderless JS not available (run scripts/setup.sh without SKIP_REF)"
    if os.environ.get("CI"):
        raise RuntimeError("CI must run the JS cross-check: " + msg)
    raise unittest.SkipTest(msg)


class TestAgainstJS(unittest.TestCase):
    """Runs the unmodified solderless protocol.js + firmware.js under node (js_harness.js).
    Skips locally if missing; FAILS when env CI is set."""

    @classmethod
    def setUpClass(cls):
        _js_or_fail()
        cls.tmp = tempfile.mkdtemp()
        cls.small = os.path.join(cls.tmp, "small.bin")
        with open(cls.small, "wb") as f:   # 2 pages + a bit, includes zero runs
            f.write(bytes((i * 7) & 0xFF if i % 300 else 0 for i in range(4096 * 2 + 500)))
        cls.req = {
            "js_dir": JS_DIR,
            "crc": ["", "00", "51", "ff" * 40, bytes(range(256)).hex()],
            "cobs": ["", "00", "0000", "11220033", "01" * 253, "00" + "02" * 200 + "00", "7f" * 100 + "00" * 3],
            "decode": ["0100", "031122023300", "ff" + "01" * 254 + "00", "0511220033"],
            "packets": [[0x52, "", 1], [0x46, "", 2], [0x45, ("01000000" "00000200") + "ab" * 240, 3],
                        [0x48, "25000000", 255], [0x48, "00000000", 256], [0x51, "", 1], [0x50, "", 0]],
            "flashes": [{"fw": cls.small, "state": BOOT}, {"fw": cls.small, "state": UPLOAD}],
        }
        if os.path.exists(SPIKE):
            cls.req["flashes"].append({"fw": SPIKE, "state": BOOT})
        p = subprocess.run([NODE, os.path.join(HERE, "js_harness.js")], input=json.dumps(cls.req),
                           capture_output=True, text=True, timeout=120)
        if p.returncode:
            raise RuntimeError(p.stderr)
        cls.js = json.loads(p.stdout)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def test_crc8(self):
        self.assertEqual([t.crc8(bytes.fromhex(h)) for h in self.req["crc"]], self.js["crc"])

    def test_cobs_encode(self):
        self.assertEqual([t.cobs_encode(bytes.fromhex(h)).hex() for h in self.req["cobs"]], self.js["cobs"])

    def test_cobs_decode(self):
        self.assertEqual([t.cobs_decode(bytes.fromhex(h)).hex() for h in self.req["decode"]], self.js["decode"])

    def test_packets(self):
        py = [t.build_packet(c, bytes.fromhex(p), s).hex() for c, p, s in self.req["packets"]]
        self.assertEqual(py, self.js["packets"])

    def test_full_flash_boot_mode(self):
        for f, js in zip(self.req["flashes"], self.js["flashes"]):
            if f["state"] != BOOT:
                continue
            with open(f["fw"], "rb") as fh:
                writes, sleeps = run_py_flash(fh.read(), BOOT)
            self.assertTrue(js["ok"])
            self.assertEqual(len(writes), len(js["writes"]))
            self.assertEqual(writes, js["writes"])
            self.assertEqual(sleeps, js["sleeps"])

    def test_full_flash_upload_mode(self):
        # JS polls sleep(100) waiting for re-enumeration; Python uses reconnect() instead,
        # so compare the bytes on the wire only.
        js = self.js["flashes"][1]
        with open(self.small, "rb") as fh:
            writes, _ = run_py_flash(fh.read(), UPLOAD)
        self.assertTrue(js["ok"])
        # One addition over the JS: R (seq 1, same packet as the first) after reconnect, before F.
        self.assertEqual(writes, js["writes"][:2] + [js["writes"][0]] + js["writes"][2:])
        self.assertEqual(t.parse_response(bytes.fromhex(writes[1]))[0], 0x51)

    def test_finalize_echoes_zero_counter(self):
        # The real H reply reads 0; finalize must echo it, not the chunks sent (would abort good flashes).
        with open(self.small, "rb") as fh:
            writes, _ = run_py_flash(fh.read(), BOOT)
        fin = t.parse_response(bytes.fromhex(writes[-2]))
        self.assertEqual((fin[0], fin[2]), (t.CMD_COMMIT, t.le32(0)))

    def test_reconnect_still_upload_mode_refused(self):
        fake = t.FakePort(bytes(UPLOAD))
        fake.write = (lambda orig: lambda b: (orig(b), setattr(fake, "state", bytes(UPLOAD))))(fake.write)
        with self.assertRaisesRegex(t.FlashError, "still in upload mode"):
            t.flash(t.Link(fake, log=lambda *_: None), b"\0" * 300, sleep=lambda s: None,
                    reconnect=lambda: t.Link(fake, log=lambda *_: None))
        self.assertNotIn(t.CMD_FORMAT, [t.parse_response(w)[0] for w in fake.writes if t.parse_response(w)])


if __name__ == "__main__":
    unittest.main()
