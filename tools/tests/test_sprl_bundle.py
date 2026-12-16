# SPDX-License-Identifier: Apache-2.0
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
import sprl_bundle as b  # noqa: E402
import te_flash as t  # noqa: E402
from sprl_pack import SprlError, check_tag  # noqa: E402

REPO = os.path.dirname(os.path.dirname(HERE))
BUILD = os.path.join(os.path.dirname(REPO), "build")
LAUNCHER = os.path.join(BUILD, "launcher")
APP = os.path.join(BUILD, "template")
TOOLS = os.path.dirname(HERE)


def run(tool, *args):
    return subprocess.run([sys.executable, os.path.join(TOOLS, tool), *args],
                          capture_output=True, text=True)


def fake(addr, size):
    """Minimal image with sane vectors: SP in RAM, Thumb reset inside the image."""
    img = bytearray(struct.pack("<II", 0x20010000, addr + 0x101) + b"\x00" * (size - 8))
    struct.pack_into("<IHH", img, 0x100, 0x4C525053, 1, 16)   # unsealed SDK app tag
    return bytes(img)


class Synthetic(unittest.TestCase):
    def test_app_sealed_or_refused(self):
        # The launcher boots a no-lstate app only with a sealed tag
        l, a = fake(0x20000, 0x1000), fake(0x30000, 0x1000)
        blob, meta = b.build(l, 0x20000, a, 0x30000)
        check_tag(blob[0x10000:])
        b.verify(blob, meta)
        with self.assertRaisesRegex(SprlError, "app: no sp-1ral app tag"):
            b.build(l, 0x20000, a[:0x100] + bytes(16) + a[0x110:], 0x30000)

    def test_wrong_link_refused(self):
        l, a = fake(0x20000, 0x1000), fake(0x30000, 0x1000)
        with self.assertRaisesRegex(SprlError, "launcher is linked"):
            b.build(l, 0x30000, a, 0x30000)
        with self.assertRaisesRegex(SprlError, "app is linked"):
            b.build(l, 0x20000, fake(0x20000, 0x1000), 0x20000)

    def test_oversize_refused(self):
        a = fake(0x30000, 0x1000)
        with self.assertRaisesRegex(SprlError, "launcher"):
            b.build(fake(0x20000, 0xF001), 0x20000, a, 0x30000)   # would reach lstate 0x2F000
        with self.assertRaisesRegex(SprlError, "app"):
            b.build(fake(0x20000, 0x1000), 0x20000, fake(0x30000, 0xCD001), 0x30000)

    def test_max_sizes_end_at_settings_page(self):
        blob, _ = b.build(fake(0x20000, 0xF000), 0x20000, fake(0x30000, 0xCD000), 0x30000)
        self.assertEqual(0x20000 + len(blob), 0xFD000)
        self.assertEqual(blob[0xF000:0x10000], b"\xff" * 0x1000)   # lstate page 0x2F000 left erased
        t.check_image(blob, 0x20000)            # te_flash's own size limit agrees

    def test_bad_vectors_refused(self):
        with self.assertRaisesRegex(SprlError, "app"):
            b.build(fake(0x20000, 0x1000), 0x20000, fake(0x20000, 0x1000), 0x30000)

    def test_verify_catches_tampering(self):
        blob, meta = b.build(fake(0x20000, 0x1000), 0x20000, fake(0x30000, 0x1000), 0x30000)
        b.verify(blob, meta)
        for bad in (blob[:-1], blob[:0x2000] + b"\0" + blob[0x2001:]):
            with self.assertRaises(SprlError):
                b.verify(bad, meta)
        with self.assertRaises(SprlError):
            b.verify(blob, dict(meta, kind="other"))
        with self.assertRaises(SprlError):
            b.verify(blob, {"kind": b.KIND, "format": 1})


@unittest.skipUnless(all(os.path.isfile(os.path.join(d, "zephyr/zephyr.bin")) for d in (LAUNCHER, APP)),
                     "build/launcher and build/template not built")
class RealBuilds(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.out = os.path.join(self.tmp, "bundle.bin")
        r = run("sprl_bundle.py", "bundle", "--launcher", LAUNCHER, "--app", APP, "-o", self.out)
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(self.out, "rb") as f:
            self.blob = f.read()
        with open(os.path.join(LAUNCHER, "zephyr/zephyr.bin"), "rb") as f:
            self.launcher = f.read()
        with open(os.path.join(APP, "zephyr/zephyr.bin"), "rb") as f:
            self.app = f.read()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_layout(self):
        self.assertEqual(self.blob[:len(self.launcher)], self.launcher)
        self.assertEqual(self.blob[0x10000], self.app[0])
        self.assertEqual(self.blob[0x10000:], self.app)
        self.assertEqual(len(self.blob), 0x10000 + len(self.app))

    def test_padding_is_ff(self):
        pad = self.blob[len(self.launcher):0x10000]
        self.assertEqual(pad, b"\xff" * (0x10000 - len(self.launcher)))

    def test_sidecar(self):
        with open(self.out + ".json") as f:
            meta = json.load(f)
        self.assertEqual([(c["role"], c["link_addr"], c["offset"], c["size"]) for c in meta["components"]],
                         [("launcher", 0x20000, 0, len(self.launcher)),
                          ("app", 0x30000, 0x10000, len(self.app))])
        b.verify(self.blob, meta)

    def test_dir_or_bin_accepted(self):
        out2 = os.path.join(self.tmp, "b2.bin")
        r = run("sprl_bundle.py", "bundle", "--launcher", os.path.join(LAUNCHER, "zephyr/zephyr.bin"),
                "--app", os.path.join(APP, "zephyr"), "-o", out2)
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(out2, "rb") as f:
            self.assertEqual(f.read(), self.blob)

    def test_swapped_refused(self):
        r = run("sprl_bundle.py", "bundle", "--launcher", APP, "--app", LAUNCHER, "-o", self.out + "x")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("linked at 0x30000", r.stderr)
        self.assertFalse(os.path.exists(self.out + "x"))

    def test_loose_bin_refused(self):
        loose = os.path.join(self.tmp, "app.bin")
        shutil.copy(os.path.join(APP, "zephyr/zephyr.bin"), loose)
        r = run("sprl_bundle.py", "bundle", "--launcher", LAUNCHER, "--app", loose, "-o", self.out + "x")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("can't tell where", r.stderr)

    def test_te_flash_dry_run(self):
        r = run("te_flash.py", self.out, "--dry-run", "--link-addr", "0x20000")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("sidecar verified", r.stderr)
        writes = [t.parse_response(bytes.fromhex(l.split()[1])) for l in r.stdout.splitlines()]
        chunks = [w[2] for w in writes if w[0] == t.CMD_WRITE]
        addrs = [t.read_le32(p, 4) for p in chunks]
        last = addrs[-1] + len(chunks[-1]) - 8
        self.assertEqual(min(addrs), 0x20000)
        self.assertIn(0x30000, addrs)        # page-aligned app start gets its own chunk
        self.assertEqual(last, 0x20000 + len(self.blob))
        data = b"".join(p[8:] for p in chunks)
        self.assertEqual(data, self.blob)

    def test_te_flash_refuses_stale_sidecar(self):
        with open(self.out, "r+b") as f:
            f.seek(0x10000 + 0x200)
            f.write(b"\x5a")
        r = run("te_flash.py", self.out, "--dry-run", "--link-addr", "0x20000")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("does not match its sidecar", r.stderr)


if __name__ == "__main__":
    unittest.main()
