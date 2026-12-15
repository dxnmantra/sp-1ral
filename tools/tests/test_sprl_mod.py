# SPDX-License-Identifier: Apache-2.0
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import sprl_mod as m  # noqa: E402

REPO = os.path.dirname(os.path.dirname(HERE))
EXAMPLES = os.path.join(REPO, "mods", "examples")
MANIFEST = {"name": "t", "version": "1.0", "author": "a", "api": 1, "icon": 0x11,
            "permissions": ["led", "store"]}


def blob(files=(("main.lua", b"led.set(1, 1)"), ("notes.txt", b"hi")), **kw):
    return m.pack_files(dict(MANIFEST, **kw), list(files))


def reseal(b):
    """Recompute body crc32, sha256 and header crc32 after an edit."""
    b = bytearray(b)
    body = bytes(b[m.HEADER_SIZE:])
    b[24:56] = __import__("hashlib").sha256(body).digest()
    struct.pack_into("<I", b, 88, zlib.crc32(body))
    struct.pack_into("<I", b, 92, zlib.crc32(bytes(b[:92])))
    return bytes(b)


class ModTest(unittest.TestCase):
    def test_round_trip(self):
        info = m.check(blob())
        self.assertEqual(info["manifest"], MANIFEST)
        self.assertEqual(info["files"], [("main.lua", b"led.set(1, 1)"), ("notes.txt", b"hi")])
        b = blob()
        self.assertEqual(b[:8], b"SPRLMOD1")
        api, hsize, perms, icon = struct.unpack_from("<HHHB", b, 8)
        self.assertEqual((api, hsize, perms, icon), (1, 96, 0b1001, 0x11))
        self.assertEqual(b[56:88], b"t".ljust(32, b"\0"))

    def test_pack_dir_and_examples(self):
        for n in ("blink", "fader-meter", "button-piano"):
            info = m.check(m.pack(os.path.join(EXAMPLES, n)))
            self.assertEqual(info["manifest"]["name"], n)
            self.assertEqual(info["files"][0][0], "main.lua")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d)
        with open(os.path.join(d, "manifest.json"), "w") as f:
            json.dump(MANIFEST, f)
        with open(os.path.join(d, "main.lua"), "w") as f:
            f.write("-- hi")
        self.assertEqual(m.pack(d), blob(files=[("main.lua", b"-- hi")]))
        os.mkdir(os.path.join(d, "sub"))
        with self.assertRaisesRegex(m.ModError, "subdirectories"):
            m.pack(d)

    def test_corruption(self):
        b = blob()
        for off, why in ((m.HEADER_SIZE + 5, "body crc32"), (len(b) - 1, "body crc32"),
                         (60, "header crc32"), (12, "header crc32")):
            bad = bytearray(b)
            bad[off] ^= 0x40
            with self.assertRaisesRegex(m.ModError, why):
                m.check(bytes(bad))
        with self.assertRaisesRegex(m.ModError, "body bytes"):
            m.check(b[:-1])
        with self.assertRaisesRegex(m.ModError, "body bytes"):
            m.check(b + b"\0")
        with self.assertRaisesRegex(m.ModError, "shorter than the header"):
            m.check(b[:50])

    def test_bad_magic(self):
        with self.assertRaisesRegex(m.ModError, "bad magic"):
            m.check(b"SPRLIMG1" + blob()[8:])

    def test_oversized(self):
        big = [("main.lua", b"--"), ("data.bin", b"x" * m.MOD_MAX)]
        with self.assertRaisesRegex(m.ModError, "limit is 32768"):
            blob(files=big)
        with self.assertRaisesRegex(m.ModError, "limit is 32768"):
            m.check(blob() + b"\0" * m.MOD_MAX)

    def test_manifest_rules(self):
        for kw, why in (({"api": 2}, "api"), ({"icon": 256}, "icon"), ({"icon": True}, "icon"),
                        ({"permissions": ["net"]}, "permissions"),
                        ({"permissions": ["led", "led"]}, "permissions"),
                        ({"name": "x" * 32}, "name"), ({"name": ""}, "name"),
                        ({"extra": 1}, "keys")):
            with self.assertRaisesRegex(m.ModError, why):
                blob(**kw)

    def test_files_rules(self):
        for files, why in (([("x.lua", b"")], "no main.lua"),
                           ([("main.lua", b"\x1bLua")], "binary chunk"),
                           ([("main.lua", b""), (".hidden", b"")], "file name"),
                           ([("main.lua", b""), ("a/b", b"")], "file name"),
                           ([("main.lua", b""), ("main.lua", b"")], "duplicate")):
            with self.assertRaisesRegex(m.ModError, why):
                blob(files=files)

    def test_header_must_mirror_manifest(self):
        b = bytearray(blob())
        b[14] = 0x22  # icon
        with self.assertRaisesRegex(m.ModError, "do not match the manifest"):
            m.check(reseal(b))
        b = bytearray(blob())
        b[15] = 1  # reserved
        with self.assertRaisesRegex(m.ModError, "reserved"):
            m.check(reseal(b))

    def test_sim_put(self):
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d)
        b = blob()
        m.sim_put(d, 3, b)
        img = os.path.join(d, "emmc.img")
        self.assertEqual(os.path.getsize(img), m.SIM_BLOCKS * 512)
        with open(img, "rb") as f:
            f.seek((m.SIM_BLOCKS - 131072 - 32768 + 4 * 2048) * 512)
            self.assertEqual(f.read(len(b)), b)
        with self.assertRaisesRegex(m.ModError, "slot 15"):
            m.sim_put(d, 15, b)

    def test_main(self):
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d)
        out = os.path.join(d, "x.sprlmod")
        self.assertEqual(m.main(["pack", os.path.join(EXAMPLES, "blink"), "-o", out]), 0)
        self.assertEqual(m.main(["check", out]), 0)
        with open(out, "r+b") as f:
            f.write(b"X")
        self.assertEqual(m.main(["check", out]), 1)
        self.assertEqual(m.main(["check", os.path.join(d, "missing")]), 1)


if __name__ == "__main__":
    unittest.main()
