# SPDX-License-Identifier: Apache-2.0
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import sprl_pack as s  # noqa: E402

REPO = os.path.dirname(os.path.dirname(HERE))
BUILD = os.path.join(os.path.dirname(REPO), "build")
ABI_H = os.path.join(REPO, "sdk/include/sprl/abi.h")


def bin_of(app):
    return os.path.join(BUILD, app, "zephyr/zephyr.bin")


def tagged(img):
    """An unsealed SDK app tag (as linked) at 0x100: magic "SPRL", abi 1, size 16."""
    img = bytearray(img)
    struct.pack_into("<IHH", img, 0x100, 0x4C525053, 1, 16)
    return bytes(img)


def fake_img(sp=0x20003C60, reset=0x30101, size=4096):
    return tagged(struct.pack("<II", sp, reset) + bytes(size - 8))


def abi_h():
    """(#defines, [(field, offset, size)] of struct sprl_image_header) parsed from abi.h."""
    with open(ABI_H) as f:
        src = f.read()
    defs = {m[1]: m[2] for m in re.finditer(r"#define\s+(\w+)\s+(\S+)", src)}
    body = re.search(r"struct sprl_image_header \{(.*?)\}", src, re.S)[1]
    sizes = {"char": 1, "uint8_t": 1, "uint16_t": 2, "uint32_t": 4}
    fields, off = [], 0
    for typ, name, n in re.findall(r"(\w+)\s+(\w+)(?:\[(\d+)\])?;", body):
        size = sizes[typ] * int(n or 1)
        fields.append((name, off, size))
        off += size
    return defs, fields


def cint(v):
    return int(v.rstrip("u"), 0)


class TestAbiH(unittest.TestCase):
    """Python constants and header layout vs the C ABI (sdk/include/sprl/abi.h)."""

    def test_constants_match_abi_h(self):
        d, _ = abi_h()
        self.assertEqual(s.ABI, cint(d["SPRL_ABI"]))
        self.assertEqual(s.APP_ADDR, cint(d["SPRL_APP_ADDR"]))
        self.assertEqual(s.APP_SIZE_MAX, cint(d["SPRL_APP_SIZE"]))
        self.assertEqual(s.SP_MAX, cint(d["SPRL_HANDOFF_ADDR"]))
        self.assertEqual(s.HEADER_SIZE, cint(d["SPRL_IMG_HDR_SIZE"]))
        self.assertEqual(s.MAGIC, d["SPRL_IMG_MAGIC"].strip('"').encode())
        self.assertEqual(s.APP_ADDR + s.APP_SIZE_MAX, cint(d["SPRL_SETTINGS_ADDR"]))

    def test_header_layout_matches_abi_h(self):
        _, fields = abi_h()
        img = fake_img(reset=0x30009, size=0x200)
        blob = s.pack(img, "golden-name", "9.8.7", 0xA5)
        f = {name: blob[off:off + size] for name, off, size in fields}
        self.assertEqual(sum(size for *_, size in fields), 256)
        self.assertEqual(f["magic"], b"SPRLIMG1")
        self.assertEqual(f["abi"], struct.pack("<H", 1))
        self.assertEqual(f["hdr_size"], struct.pack("<H", 256))
        self.assertEqual(f["flags"], bytes(4))
        self.assertEqual(f["load_addr"], struct.pack("<I", 0x30000))
        self.assertEqual(f["image_size"], struct.pack("<I", 0x200))
        self.assertEqual(f["sha256"], hashlib.sha256(s.seal(img)).digest())
        self.assertEqual(f["name"], b"golden-name".ljust(32, b"\0"))
        self.assertEqual(f["version"], b"9.8.7".ljust(16, b"\0"))
        self.assertEqual(f["led_icon"], b"\xa5")
        self.assertEqual(f["reserved"], bytes(147))
        self.assertEqual(f["crc32"], struct.pack("<I", zlib.crc32(blob[:252])))

    def test_golden_header(self):
        # Pinned literal offsets (CONTRACTS §3) + golden crc over the whole header.
        blob = s.pack(fake_img(reset=0x30009, size=0x200), "golden-name", "9.8.7", 0xA5)
        self.assertEqual((blob[56:67], blob[88:93], blob[104], blob[105:252]),
                         (b"golden-name", b"9.8.7", 0xA5, bytes(147)))
        self.assertEqual(struct.unpack_from("<HHIII", blob, 8), (1, 256, 0, 0x30000, 0x200))
        self.assertEqual(blob[252:256].hex(), GOLDEN_CRC)


GOLDEN_CRC = "0e04c42f"   # crc32 of the 252 header bytes above (magic SPRLIMG1; 0x200-byte tagged fixture); any layout change moves it


class TestPack(unittest.TestCase):
    def test_round_trip(self):
        img = fake_img()
        blob = s.pack(img, "hello", "1.2.3", 0b00010001)
        self.assertEqual(len(blob), 256 + len(img))
        h = s.parse(blob)
        self.assertEqual((h["name"], h["version"], h["led_icon"], h["load_addr"], h["size"]),
                         ("hello", "1.2.3", 0x11, 0x30000, len(img)))
        self.assertEqual(h["crc32"], zlib.crc32(blob[:252]))

    def test_header_crc_detects_corruption(self):
        blob = bytearray(s.pack(fake_img(), "x", "1", 1))
        blob[60] ^= 1
        with self.assertRaisesRegex(s.SprlError, "crc32"):
            s.parse(bytes(blob))

    def test_sha_detects_image_corruption(self):
        blob = bytearray(s.pack(fake_img(), "x", "1", 1))
        blob[-1] ^= 1
        with self.assertRaisesRegex(s.SprlError, "sha256"):
            s.parse(bytes(blob))

    def test_vector_rejections(self):
        bad = [fake_img(sp=0x20000000), fake_img(sp=0x2003FF04), fake_img(sp=0x10000),
               fake_img(reset=0x30100),                  # no Thumb bit
               fake_img(reset=0x20101),                  # below image
               fake_img(reset=0x30000 + 4096 + 1),       # past end
               b"\0" * 4]
        for img in bad:
            with self.assertRaises(s.SprlError):
                s.pack(img, "x", "1", 0)
        self.assertTrue(s.pack(fake_img(sp=0x2003FF00), "x", "1", 0))   # boundary allowed
        self.assertTrue(s.pack(fake_img(sp=0x20000001), "x", "1", 0))

    def test_reset_vector_end_boundary(self):
        s.pack(fake_img(reset=0x30000 + 4096 - 1), "x", "1", 0)       # last byte, Thumb
        with self.assertRaises(s.SprlError):
            s.pack(fake_img(reset=0x30000 + 4096 + 1), "x", "1", 0)

    def test_min_size_matches_launcher(self):
        # launcher lk_header_ok: image_size > 8; lk_tag_size: image_size > 0x110 (tag end)
        with self.assertRaises(s.SprlError):
            s.pack(struct.pack("<II", 0x20003C60, 0x30001), "x", "1", 0)
        with self.assertRaisesRegex(s.SprlError, "too short"):
            s.pack(fake_img(reset=0x30001, size=0x110), "x", "1", 0)
        s.pack(fake_img(reset=0x30001, size=0x111), "x", "1", 0)

    def test_slot_size_boundary(self):
        # CONTRACTS §1/§3 literals: slot 0x30000-0xFD000 = 0xCD000 bytes.
        self.assertTrue(s.pack(fake_img(size=0xCD000), "x", "1", 0))
        with self.assertRaisesRegex(s.SprlError, "max"):
            s.pack(fake_img(size=0xCD000 + 1), "x", "1", 0)

    def test_only_0x30000_packable(self):
        for link in (0x20000, 0x40000, 0):
            with self.assertRaisesRegex(s.SprlError, "linked at"):
                s.pack(fake_img(reset=link + 0x101), "x", "1", 0, link=link)

    def test_parse_rejects_other_load_addr(self):
        blob = bytearray(s.pack(fake_img(), "x", "1", 0))
        struct.pack_into("<I", blob, 16, 0x20000)
        struct.pack_into("<I", blob, 252, zlib.crc32(bytes(blob[:252])))
        with self.assertRaisesRegex(s.SprlError, "load_addr"):
            s.parse(bytes(blob))

    def test_flags_reserved_must_be_zero(self):
        # Strict rule, same as the launcher. Checks first and last reserved byte too.
        for off in (12, 15, 105, 200, 251):
            blob = bytearray(s.pack(fake_img(), "x", "1", 0))
            blob[off] = 1
            struct.pack_into("<I", blob, 252, zlib.crc32(bytes(blob[:252])))
            with self.assertRaisesRegex(s.SprlError, "flags/reserved", msg=off):
                s.parse(bytes(blob))

    def test_field_limits(self):
        for kw in (dict(name=""), dict(name="n" * 33), dict(version="v" * 17), dict(icon=256),
                   dict(name="\udcff\udcfe")):
            args = dict(name="x", version="1", icon=0) | kw
            with self.assertRaises(s.SprlError):
                s.pack(fake_img(), **args)
        s.pack(fake_img(), "n" * 32, "v" * 16, 255)

    def test_non_utf8_name_inspects(self):
        blob = bytearray(s.pack(fake_img(), "x", "1", 0))
        blob[56:58] = b"\xff\xfe"
        struct.pack_into("<I", blob, 252, zlib.crc32(bytes(blob[:252])))
        self.assertIn("�", s.parse(bytes(blob))["name"])


class TestTag(unittest.TestCase):
    def test_c_parity(self):
        # launcher/tests/test_core.c test_tag seals the same bytes -> crc 0xa9916673
        img = bytearray((i * 7 + 3) & 0xFF for i in range(0x200))
        struct.pack_into("<II", img, 0, 0x20010000, 0x30101)
        sealed = s.seal(tagged(img))
        self.assertEqual(struct.unpack_from("<II", sealed, 0x108), (0x200, 0xA9916673))
        s.check_tag(sealed)
        self.assertEqual(s.seal(sealed), sealed)   # idempotent

    def test_tagless_refused(self):
        with self.assertRaisesRegex(s.SprlError, "no sp-1ral app tag"):
            s.seal(bytes(4096))
        for off, val in ((0x100, 0x4C525054), (0x104, 2), (0x106, 64)):   # magic, abi, size
            img = bytearray(fake_img())
            struct.pack_into("<H" if off > 0x100 else "<I", img, off, val)
            with self.assertRaises(s.SprlError):
                s.pack(bytes(img), "x", "1", 0)

    def test_stale_seal_rejected(self):
        blob = bytearray(s.pack(fake_img(), "x", "1", 0))
        img = bytearray(blob[256:])
        s.check_tag(bytes(img))
        for i in (0, 0x10C, 0x110, len(img) - 1):     # any byte, incl. the crc field
            bad = bytearray(img)
            bad[i] ^= 1
            with self.assertRaisesRegex(s.SprlError, "not sealed"):
                s.check_tag(bytes(bad))
        # parse: consistent sha + header crc, stale tag -> refused
        img[2000] ^= 1
        blob[256:] = img
        blob[24:56] = hashlib.sha256(bytes(img)).digest()
        struct.pack_into("<I", blob, 252, zlib.crc32(bytes(blob[:252])))
        with self.assertRaisesRegex(s.SprlError, "not sealed"):
            s.parse(bytes(blob))

    def test_hex_and_elf_patch(self):
        hx = (":020000040003F7\n:10010000" + "00" * 16 + "EF\n:00000001FF\n")
        out = s._patch_hex(hx, 0x30104, b"\xAA\xBB")
        rec = bytearray.fromhex(out.splitlines()[1][1:])
        self.assertEqual(rec[4:10], bytes([0, 0, 0, 0, 0xAA, 0xBB]))
        self.assertEqual(sum(rec) & 0xFF, 0)
        with self.assertRaises(s.SprlError):
            s._patch_hex(hx, 0x30200, b"\x01")
        # ELF32: one PT_LOAD, paddr 0x30000, file offset 0x40
        elf = bytearray(0x100 + 0x200)                   # segment data at file offset 0x100
        elf[:6] = b"\x7fELF\x01\x01"
        struct.pack_into("<I", elf, 0x1C, 0x34)          # e_phoff
        struct.pack_into("<HH", elf, 0x2A, 32, 1)        # e_phentsize, e_phnum
        struct.pack_into("<IIIII", elf, 0x34, 1, 0x100, 0x30000, 0x30000, 0x200)
        out = s._patch_elf(bytes(elf), 0x30100, b"\x11\x22")
        self.assertEqual(out[0x200:0x202], b"\x11\x22")
        self.assertEqual(len(out), len(elf))
        with self.assertRaises(s.SprlError):
            s._patch_elf(bytes(elf), 0x30200, b"\x11")


class TestLinkAddr(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()
        self.bin = os.path.join(self.d, "zephyr.bin")
        open(self.bin, "wb").close()

    def tearDown(self):
        shutil.rmtree(self.d)

    def cfg(self, text):
        with open(os.path.join(self.d, ".config"), "w") as f:
            f.write(text)

    def test_reads_config(self):
        self.cfg("# c\nCONFIG_FLASH_BASE_ADDRESS=0x0\nCONFIG_FLASH_LOAD_OFFSET=0x30000\n")
        self.assertEqual(s.link_addr(self.bin), 0x30000)
        self.assertEqual(s.link_addr(self.bin, 0x30000), 0x30000)
        with self.assertRaisesRegex(s.SprlError, "contradicts"):
            s.link_addr(self.bin, 0x20000)

    def test_seal_refuses_unsealable_outputs(self):
        # An enabled output seal_build can't patch fails the build, nothing written
        img = bytearray(0x200)
        struct.pack_into("<II", img, 0, 0x20010000, 0x30101)
        struct.pack_into("<IHH", img, 0x100, 0x4C525053, 1, 16)
        with open(self.bin, "wb") as f:
            f.write(img)
        base = "CONFIG_FLASH_LOAD_OFFSET=0x30000\nCONFIG_BUILD_OUTPUT_BIN=y\n"
        for k in s.UNSEALED_OUTPUTS:
            self.cfg(base + f"CONFIG_BUILD_OUTPUT_{k}=y\n")
            with self.assertRaisesRegex(s.SprlError, f"CONFIG_BUILD_OUTPUT_{k}"):
                s.seal_build(self.bin)
            with open(self.bin, "rb") as f:
                self.assertEqual(f.read(), bytes(img))
        self.cfg(base + "# CONFIG_BUILD_OUTPUT_UF2 is not set\nCONFIG_BUILD_OUTPUT_UF2_FAMILY_ID=1\n")
        s.seal_build(self.bin)
        with open(self.bin, "rb") as f:
            s.check_tag(f.read())

    def test_no_config_refused_unless_explicit(self):
        with self.assertRaisesRegex(s.SprlError, "--link-addr"):
            s.link_addr(self.bin)
        self.assertEqual(s.link_addr(self.bin, 0x20000), 0x20000)
        self.cfg("CONFIG_FOO=y\n")                     # .config without the offset
        with self.assertRaisesRegex(s.SprlError, "--link-addr"):
            s.link_addr(self.bin)


def run_cli(*args):
    return subprocess.run([sys.executable, os.path.join(os.path.dirname(HERE), "sprl_pack.py"), *args],
                          capture_output=True, text=True)


class TestSafetyGate(unittest.TestCase):
    """pack refuses an app built without CONFIG_SPRL_SAFETY (or with no .config) unless --unsafe."""

    def pack(self, cfg, *extra):
        with tempfile.TemporaryDirectory() as d:
            b = os.path.join(d, "zephyr.bin")
            with open(b, "wb") as f:
                f.write(fake_img())
            if cfg is not None:
                with open(os.path.join(d, ".config"), "w") as f:
                    f.write("CONFIG_FLASH_BASE_ADDRESS=0x0\nCONFIG_FLASH_LOAD_OFFSET=0x30000\n" + cfg)
            link = [] if cfg is not None else ["--link-addr", "0x30000"]
            out = os.path.join(d, "o.sprl")
            r = run_cli("pack", b, "-o", out, "--name", "x", "--version", "1", "--icon", "0", *link, *extra)
            return r, os.path.exists(out)

    def test_gate(self):
        r, made = self.pack("CONFIG_SPRL_SAFETY=y\n")
        self.assertEqual((r.returncode, made), (0, True), r.stderr)
        for cfg, why in (("# CONFIG_SPRL_SAFETY is not set\n", "without the SDK safety kit"),
                         (None, "can't be confirmed")):
            r, made = self.pack(cfg)
            self.assertEqual((r.returncode, made), (1, False))
            self.assertIn(why, r.stderr)
            self.assertIn("--unsafe", r.stderr)
            r, made = self.pack(cfg, "--unsafe")
            self.assertEqual((r.returncode, made), (0, True), r.stderr)


class TestCLI(unittest.TestCase):
    def test_non_utf8_name_clean_error(self):
        with tempfile.TemporaryDirectory() as d:
            b = os.path.join(d, "zephyr.bin")
            with open(b, "wb") as f:
                f.write(fake_img())
            r = subprocess.run([sys.executable, os.path.join(os.path.dirname(HERE), "sprl_pack.py"),
                                "pack", b, "-o", os.path.join(d, "o"), "--name", b"\xff\xfe",
                                "--version", "1", "--icon", "0", "--link-addr", "0x30000"],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 1, r.stderr)
            self.assertIn("UTF-8", r.stderr)
            self.assertNotIn("Traceback", r.stderr)


@unittest.skipUnless(all(os.path.exists(bin_of(a)) for a in ("template", "template-sa", "spike")),
                     "build/{template,template-sa,spike} not built")
class TestRealBuilds(unittest.TestCase):
    def test_template_0x30000_packs(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "t.sprl")
            r = run_cli("pack", bin_of("template"), "-o", out, "--name", "template", "--version", "0.1",
                        "--icon", "1")
            self.assertEqual(r.returncode, 0, r.stderr)
            r = run_cli("inspect", out)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("OK", r.stdout)
            with open(bin_of("template"), "rb") as f, open(out, "rb") as g:
                self.assertEqual(g.read()[256:], f.read())

    def test_west_build_is_sealed(self):
        # The SDK post-build step sealed zephyr.bin, .hex and .elf alike (patching again
        # with the bin's tag changes nothing).
        for app in ("template", "template-sa", "spike"):
            with open(bin_of(app), "rb") as f:
                img = f.read()
            s.check_tag(img)
            d, tag = os.path.dirname(bin_of(app)), img[0x100:0x110]
            addr = s.link_addr(bin_of(app)) + 0x100
            with open(os.path.join(d, "zephyr.hex")) as f:
                hx = f.read()
            self.assertEqual(s._patch_hex(hx, addr, tag).splitlines(), hx.splitlines(), app)
            with open(os.path.join(d, "zephyr.elf"), "rb") as f:
                elf = f.read()
            self.assertEqual(s._patch_elf(elf, addr, tag), elf, app)

    def test_0x20000_builds_refused(self):
        for app in ("template-sa", "spike"):
            with tempfile.TemporaryDirectory() as d:
                r = run_cli("pack", bin_of(app), "-o", os.path.join(d, "x"), "--name", "x",
                            "--version", "1", "--icon", "1")
                self.assertEqual(r.returncode, 1, app)
                self.assertIn("linked at 0x20000", r.stderr)


if __name__ == "__main__":
    unittest.main()
