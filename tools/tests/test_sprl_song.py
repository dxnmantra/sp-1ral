# SPDX-License-Identifier: Apache-2.0
"""tools/sprl_song.py: the song / catalog formats (CONTRACTS §12) against sdk/include/sprl/song.h
compiled on the host, the ADPCM vectors of apps/sp-1ll/engine, catalog rules, the sim's
emmc.img, and song upload end to end against the installer's real C core (--dry-run).
C parts need `cc`: skipped locally without it, FAIL when env CI is set."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
REPO = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)
sys.path.insert(0, os.path.join(REPO, "apps", "sp-1ll", "engine", "tests"))
import sprl_song as ss  # noqa: E402
import sprl_install as si  # noqa: E402
import gen_vectors  # noqa: E402

CAP = ss.SIM_BLOCKS
END = ss.data_end(CAP)


def need_cc(test):
    if shutil.which("cc"):
        return
    if os.environ.get("CI"):
        raise RuntimeError("CI must compile sprl/song.h: no cc")
    test.skipTest("no cc")


def tone(frames, f=440.0, amp=8000):
    import math
    out = []
    for i in range(frames):
        v = int(amp * math.sin(2 * math.pi * f * i / ss.RATE))
        out += [v, -v]
    return out


def song(frames=2000, **kw):
    return ss.pack([tone(frames), tone(frames // 2, 220.0)], **kw)


# C: reads header block + catalog header block + one entry from stdin, prints what song.h sees
C_PROG = r"""
#include <stdio.h>
#include <zephyr/kernel.h>
#include <sprl/song.h>
extern uint32_t crc32(const uint8_t *, size_t);
uint32_t crc32(const uint8_t *p, size_t n) {
	uint32_t c = ~0u;
	while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & -(c & 1)); }
	return ~c;
}
int main(void) {
	static uint8_t b[3 * 512];
	if (fread(b, 1, sizeof(b), stdin) != sizeof(b)) return 2;
	const struct sprl_song_hdr *h = (const void *)b;
	const struct sprl_cat_hdr *c = (const void *)(b + 512);
	const struct sprl_cat_entry *e = (const void *)(b + 1024);
	printf("%d %u %u %u %u %u %u %u %u %u %.28s %.16s %u\n",
	       sprl_song_hdr_ok(h, crc32(b, 508), 40), h->frames, h->bpm, h->downbeat, h->key,
	       h->tflags, h->stem[1].start, h->stem[1].len, h->stem[1].role,
	       (unsigned)h->chord.loop_end[0] | h->chord.loop_end[1] << 8 | h->chord.loop_end[2] << 16,
	       h->title, h->artist, h->roll);
	printf("%d %u %u %u\n", sprl_cat_hdr_ok(c, crc32(b + 512, 28), %END%), c->seq, c->count,
	       c->entries_crc);
	printf("%d %u %u %u %u %u %u %.28s\n", sprl_cat_entry_ok(e, %END%), e->start, e->len,
	       e->uid, e->bpm, e->key, e->duration, e->title);
	printf("%u\n", sprl_song_data_end(%CAP%u));
	return 0;
}
"""


class Formats(unittest.TestCase):
    def test_header_roundtrip(self):
        s = song(title="tïtle", artist="me", bpm=123.5, downbeat=77, key=ss.key_byte("F#m"),
                 key_hand=True)
        h = ss.check(s)
        self.assertEqual((h["frames"], h["bpm"], h["downbeat"], h["key"], h["key_conf"]),
                         (2000, 123.5, 77, 6 | 0x80, 255))
        self.assertEqual(h["title"], "tïtle")
        self.assertEqual([x["role"] for x in h["stems"][:2]], [0, 1])
        self.assertEqual(h["stems"][0]["start"], 1)
        self.assertEqual(h["stems"][1]["start"], 1 + h["stems"][0]["len"])
        self.assertEqual(h["stems"][0]["len"], h["stems"][1]["len"])   # padded to the longest
        self.assertTrue(h["tflags"] & ss.T_GRID and h["tflags"] & ss.T_KEYHAND)
        self.assertEqual(h["roll"], ss.ROLL_DEFAULT)
        self.assertEqual(ss.key_name(h["key"]), ss.key_name(ss.key_byte("F#m")))
        bad = bytearray(s)
        bad[20] ^= 1
        with self.assertRaises(ss.SongError):
            ss.check(bytes(bad))
        with self.assertRaises(ss.SongError):
            ss.check(s[:-1])
        nogrid = ss.check(song())
        self.assertFalse(nogrid["tflags"] & ss.T_GRID)
        self.assertTrue(ss.entry_for(song(), 16384)["flags"] & ss.F_NOGRID)

    def test_lofi_per_stem(self):
        h = ss.check(song(lofi=[0, 2]))
        self.assertEqual((h["lofi"], h["lofis"][:2]), (0, [0, 2]))
        self.assertEqual(h["stems"][1]["len"], (h["stems"][0]["len"] + 3) // 4)
        one = song(lofi=[1, 1])
        self.assertEqual((one[8], one[198]), (1, 0))      # one rate: version 1, as before
        self.assertEqual(one, song(lofi=1))
        self.assertEqual(ss.check(one)["lofis"], [1] * 4)
        self.assertEqual(ss._lofi([1, 2, 4, -6, 9, 9], 1), [3, -2, 9, 9])
        with self.assertRaises(ss.SongError):
            song(lofi=[0, 3])

    def test_pan(self):
        s = song(pan=[-1, 0.5])
        self.assertEqual([round(p * 31) for p in ss.check(s)["pan"]], [-31, 16, 0, 0])
        self.assertEqual(ss.check(song())["pan"], [0.0] * 4)
        self.assertEqual(ss.pan_bytes([0, 0, 0, -1]), bytes([0, 0, 33 << 2]))
        self.assertEqual(ss.lane_record(bind="pan", depth=8)[3], 8)
        with self.assertRaises(ss.SongError):
            song(pan=[1.5])

    def test_hot_cues_and_pads(self):
        cues = [4, None, 0, 8190, None, None, 12]
        h = ss.check(song(bpm=120, hot_cues=cues))
        self.assertEqual((h["hot_cues"], h["cue"][0]), (cues, 0))
        self.assertEqual(ss.check(song())["hot_cues"], [None] * 7)
        with self.assertRaises(ss.SongError):
            song(hot_cues=[0] * 8)
        b = ss.set_record(settings={"pads": "fx throws", "rocker_tap": "cue",
                                    "rocker_armed_tap": "octave"})
        self.assertEqual(b[164:169], bytes([5, 2, 3, 0, 0]))
        self.assertEqual((ss.set_record()[172], ss.set_record(settings={"fn_brake": "brake"})[172]), (0, 2))
        # the wash's movers: none given = none, as []
        self.assertEqual(list(ss.set_record()[501:507]), [0] * 6)
        self.assertEqual(list(ss.set_record(settings={"wash": {"movers": []}})[501:507]), [0] * 6)
        with self.assertRaises(ValueError):
            ss.set_record(settings={"wash": {"movers": [{"period": 61, "amount": 1}]}})
        self.assertEqual(ss.set_record(settings={"pads": "punch pads"})[164], 5)
        # bytes 169-171: packed now = the new default (2); 0 is a set from before them
        self.assertEqual(ss.set_record()[170], 2)
        self.assertEqual((ss.set_record()[169], ss.set_record(settings={"chord_layout": "steps"})[169]), (2, 1))
        self.assertEqual((ss.set_record()[171], ss.set_record(settings={"chord_fader3": "bend"})[171]), (2, 1))
        self.assertEqual(ss.set_record(settings={"chord_replaces": "off"})[170], 1)
        with self.assertRaises(ss.SongError):
            ss.set_record(settings={"chord_replaces": "bass"})
        b = ss.set_record(settings={"snap": "loose", "swing": "58%"})
        self.assertEqual((b[74], b[168]), (3, 3))
        with self.assertRaises(ss.SongError):
            ss.set_record(settings={"swing": "70%"})
        with self.assertRaises(ss.SongError):
            ss.set_record(settings={"pads": "drums"})

    def test_ratio_bits_round_trip(self):
        """Tempo flags bits 5-7 (the ratio a pre-stretched song was counted at; the studio's): read back as written,
        named in CONTRACTS' order, and a header with them passes the check."""
        self.assertEqual(ss.T_RATIOS, ("1:1", "2:1", "1:2", "3:2", "2:3", "4:3", "3:4"))
        for i in range(8):
            t = ss.T_GRID | ss.T_STRETCH | i << 5
            h = ss.parse_song_header(ss.song_header(1234, [dict(start=1, len=10, role=0)], bpm=77, tflags=t,
                                                    orig_bpm=119.68 / 1.5), 11)
            self.assertEqual(h["tflags"], t)
            self.assertEqual(ss.ratio_name(h["tflags"]), ss.T_RATIOS[i] if i < 7 else "1:1")
            self.assertAlmostEqual(h["bpm"], 77)
        self.assertEqual(ss.ratio_name(ss.T_GRID | ss.T_STRETCH), "1:1")

    def test_c_header_agrees(self):
        need_cc(self)
        s = ss.song_header(1234, [dict(start=1, len=10, role=0), dict(start=11, len=29, role=3)],
                           bpm=98.25, downbeat=5, key=0x89, tflags=ss.T_GRID, title="abc",
                           artist="xyz", chord=dict(loop_end=0x123456), lofi=[0, 1])
        self.assertEqual(s[8], ss.SONG_VERSION_STEMS)     # stems at two rates: sprl/song.h takes it
        e = dict(start=16384, len=40, uid=zlib.crc32(s), bpm=98.25, key=0x89, duration=3,
                 title="abc")
        cat = ss.cat_header(9, [e], END).ljust(512, b"\0")
        ent = ss.cat_entry(e).ljust(512, b"\0")
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "t.c")
            with open(src, "w") as f:
                f.write(C_PROG.replace("%END%", str(END)).replace("%CAP%", str(CAP)))
            inc = [os.path.join(REPO, p) for p in (
                "sdk/lib/sprl/tests/shim", "sdk/lib/sprl/debug/tests/shim", "launcher/tests/shim",
                "sdk/include")]
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", *("-I" + i for i in inc), src,
                            "-o", os.path.join(d, "t")], check=True)
            out = subprocess.run([os.path.join(d, "t")], input=s + cat + ent, check=True,
                                 capture_output=True).stdout.decode().split("\n")
        self.assertEqual(out[0].split(), ["1", "1234", str(round(98.25 * 65536)), "5", str(0x89),
                                          str(ss.T_GRID), "11", "29", "3", str(0x123456), "abc",
                                          "xyz", str(ss.ROLL_DEFAULT)])
        self.assertEqual(out[1].split(), ["1", "9", "1", str(zlib.crc32(ss.cat_entry(e)))])
        self.assertEqual(out[2].split(), ["1", "16384", "40", str(e["uid"]),
                                          str(round(98.25 * 65536)), str(0x89), "3", "abc"])
        self.assertEqual(out[3], str(END))
        self.assertEqual(END, 7561216)

    def test_adpcm_vectors(self):
        with open(os.path.join(gen_vectors.HERE, "vectors", "adpcm_enc.bin"), "rb") as f:
            enc_ref = f.read()
        with open(os.path.join(gen_vectors.HERE, "vectors", "adpcm_dec.bin"), "rb") as f:
            dec_ref = f.read()
        enc, dec = gen_vectors.make()
        self.assertEqual(enc, enc_ref)
        self.assertEqual(dec, dec_ref)
        # decode(encode(x)) stays close on a plain tone
        x = tone(505 * 4)
        out = []
        blob = ss.encode_stem(x)
        for b in range(0, len(blob), ss.BLOCK):
            out += ss.decode_block(blob[b:b + ss.BLOCK])
        err = sum((a - b) ** 2 for a, b in zip(x, out)) / len(x)
        self.assertLess(err, 8000 ** 2 / 300)   # better than ~25 dB


CHAIN_VECTOR = ("0d56125405c810540102030405060708090b0c0d0e0f1011121315161718191a1b"
                "1c1d1f20212223242526270598efbe")  # also in apps/sp-1ll/engine/tests/test_engine.c
CHAIN_PRESET = dict(
    nodes=[dict(type=t, on=on, grid=g, params=[10 * i + j + 1 for j in range(9)])
           for i, (t, on, g) in enumerate((("color", True, 0), ("filter", False, 1),
                                          ("space", True, 4), ("auto-wah", False, 5)))],
    split=1, crossover="lr4", freq=86, blend=200, capture=5, texture=0x98, tag=0xBEEF)
C_CHAIN = r"""
#include <stdio.h>
#include "engine.h"
int main(void)
{
	uint8_t r[48], o[48];
	struct eng_chain c;

	if (fread(r, 1, 48, stdin) != 48) return 2;
	int custom = eng_chain_parse(r, &c);
	eng_chain_pack(&c, o);
	printf("%d ", custom);
	for (int i = 0; i < 48; i++) printf("%02x", o[i]);
	printf(" %d %d %d %d %d %d %d\n", c.type[0], c.on, c.xo, c.split, c.blend, c.grid[2], c.tag);
	return 0;
}
"""


class Chords(unittest.TestCase):
    def test_note_track(self):
        voc = [ss.note_entry(9, 7)] * 600 + [ss.note_entry(None)] * 10
        bass = [ss.note_entry(2, 3)] * 5
        s = ss.pack([tone(2000), tone(2000)], bpm=120, chord=ss.chord_field("harmonizer", {6: 10}),
                     notes=[None, bass, None, voc], notes_cents=-7)
        h = ss.check(s)
        st, n, bits = h["notes"]
        self.assertEqual(st, 1 + 2 * h["stems"][0]["len"])            # after the stems
        self.assertEqual(bits, 0b1010)                                # gridded: 1/16 segments
        self.assertEqual((h["chord"]["type"], h["chord"]["params"][6]), (3, 10))
        self.assertEqual(len(s), (st + n) * ss.BLOCK)
        ext = s[st * ss.BLOCK:]
        self.assertEqual(ext[:8], b"SP1LNTK1")
        self.assertEqual(struct.unpack_from("<4H", ext, 16 + 4), (1, 2, 0, 0))   # bass: block 1, 2 blocks
        self.assertEqual(struct.unpack_from("<2H", ext, 16 + 12), (3, 2))        # vocals after it
        nt = ss.parse_note_track(ext)
        self.assertEqual((nt["segs"], nt["cents"]), (610, -7))
        self.assertEqual(nt["tracks"][3], bytes(voc))
        self.assertEqual(nt["tracks"][1][:5], bytes(bass[:5]))
        self.assertEqual(nt["tracks"][1][5:], bytes([ss.NOTES_NONE]) * 605)     # padded: no note
        self.assertIsNone(nt["tracks"][0])
        self.assertEqual(ss.note_entry(14, 9), 2 | 7 << 4)
        bad = bytearray(ext)
        bad[ss.BLOCK + 3] ^= 1
        with self.assertRaises(ss.SongError):
            ss.parse_note_track(bytes(bad))
        nogrid = ss.check(ss.pack([tone(2000)], notes=[[ss.note_entry(0)]]))
        self.assertEqual(nogrid["notes"][2], 0x11)                    # 50 ms segments
        with self.assertRaises(ss.SongError):
            ss.chord_field("organ")
        with self.assertRaises(ss.SongError):
            ss.chord_field("pad", {15: 1})

    def test_c_notes_layout(self):
        need_cc(self)
        prog = ('#include <stdio.h>\n#include <stddef.h>\n#include <stdint.h>\n#include <stdbool.h>\n'
                '#include "sprl/song.h"\nint main(void) { printf("%zu %zu %zu %zu", '
                'sizeof(struct sprl_notes_hdr), offsetof(struct sprl_notes_hdr, segs), '
                'offsetof(struct sprl_notes_hdr, stem), offsetof(struct sprl_notes_hdr, crc)); '
                'return 0; }\n')
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "t.c")
            with open(src, "w") as f:
                f.write(prog)
            inc = [os.path.join(REPO, p) for p in (
                "sdk/lib/sprl/tests/shim", "sdk/lib/sprl/debug/tests/shim", "launcher/tests/shim",
                "sdk/include")]
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", *("-I" + i for i in inc), src,
                            "-o", os.path.join(d, "t")], check=True)
            out = subprocess.run([os.path.join(d, "t")], check=True, capture_output=True).stdout
        self.assertEqual(out.decode().split(), ["512", "8", "16", "32"])


class Chains(unittest.TestCase):
    """The chain record (a stem's chain, the form a studio preset is applied in)."""

    def test_vector(self):
        self.assertEqual(ss.chain_record(CHAIN_PRESET).hex(), CHAIN_VECTOR)
        self.assertEqual(ss.parse_chain_record(bytes.fromhex(CHAIN_VECTOR)), CHAIN_PRESET)
        self.assertIsNone(ss.parse_chain_record(bytes(48)))  # the default chain

    def test_preset_through_song(self):
        """preset -> record -> song header -> parse -> the same preset; other stems default."""
        song = ss.pack([tone(600)] * 2, bpm=120, chains=[CHAIN_PRESET])
        h = ss.parse_song_header(song[:512])
        self.assertEqual(ss.parse_chain_record(h["chain"][0]), CHAIN_PRESET)
        self.assertIsNone(ss.parse_chain_record(h["chain"][1]))
        self.assertEqual(h["chain"][0], bytes.fromhex(CHAIN_VECTOR))

    def test_c_agrees(self):
        """The engine's C parse + pack gives back the same 48 bytes and the same fields."""
        need_cc(self)
        rec = ss.chain_record(CHAIN_PRESET)
        eng = os.path.join(REPO, "apps", "sp-1ll", "engine")
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "t.c")
            with open(src, "w") as f:
                f.write(C_CHAIN)
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-I" + eng, src,
                            os.path.join(eng, "song.c"), "-o", os.path.join(d, "t")], check=True)
            for r in (rec, bytes(48)):
                out = subprocess.run([os.path.join(d, "t")], input=r, check=True,
                                     capture_output=True).stdout.decode().split()
                if r == rec:
                    self.assertEqual(out[:2], ["1", CHAIN_VECTOR])
                    self.assertEqual(out[2:], ["2", "5", "2", "1", "200", "4", str(0xBEEF)])
                else:  # not custom: the default structure (packing makes it custom)
                    self.assertEqual(out[0], "0")
                    self.assertEqual(out[2:], ["1", "0", "0", "0", "255", "1", "0"])


class Catalog(unittest.TestCase):
    def test_allocate_first_fit_aligned(self):
        self.assertEqual(ss.allocate([], 40, END), 16384)
        es = [dict(start=16384, len=40), dict(start=16384 + 48 + 64, len=10)]
        self.assertEqual(ss.allocate(es, 64, END), 16384 + 48)          # fits the hole
        self.assertEqual(ss.allocate(es, 65, END), 16384 + 48 + 64 + 16)
        self.assertEqual(ss.allocate([], END - 16384, END), 16384)
        with self.assertRaises(ss.SongError):
            ss.allocate([], END - 16383, END)

    def test_inactive_and_newer(self):
        self.assertEqual((ss.inactive(None), ss.inactive(0), ss.inactive(1)), (0, 1, 0))
        self.assertTrue(ss.newer(0, 0xFFFFFFFF) and not ss.newer(5, 5) and ss.newer(6, 5))

    def test_read_catalog_newest_valid_wins(self):
        card = {}

        def read(lba, n):
            return b"".join(card.get(lba + i, bytes(512)) for i in range(n))

        def put(copy, seq, entries, corrupt=False):
            base = ss.CAT + copy * ss.CAT_COPY
            raw = ss.cat_entries_bytes(entries).ljust(512 * 32, b"\0")
            for i in range(32):
                card[base + 1 + i] = raw[i * 512:(i + 1) * 512]
            h = bytearray(ss.cat_header(seq, entries, END).ljust(512, b"\0"))
            if corrupt:
                h[0] ^= 1
            card[base] = bytes(h)

        e1 = [dict(start=16384, len=16, uid=1)]
        e2 = e1 + [dict(start=16400, len=16, uid=2)]
        self.assertEqual(ss.read_catalog(read, CAP), (None, 0, []))
        put(0, 5, e1)
        self.assertEqual(ss.read_catalog(read, CAP)[:2], (0, 5))
        put(1, 6, e2)
        a, seq, es = ss.read_catalog(read, CAP)
        self.assertEqual((a, seq, [e["uid"] for e in es]), (1, 6, [1, 2]))
        put(1, 6, e2, corrupt=True)                       # torn header: back to copy 0
        self.assertEqual(ss.read_catalog(read, CAP)[:2], (0, 5))
        put(1, 6, e2)
        card[ss.CAT + ss.CAT_COPY + 1] = bytes(512)       # entries do not match the crc
        self.assertEqual(ss.read_catalog(read, CAP)[:2], (0, 5))
        self.assertIsNone(ss.read_catalog(read, CAP + 2048)[0])   # another card's bounds

    def test_read_catalog_old_uids(self):
        """A catalog written before 0.18.0 (every uid the CRC residue): each song and set gets
        its header's crc32; a jam pool keeps its uid."""
        card = {}
        for k, lba in enumerate((16384, 16400, 16416)):
            h = bytes([k + 1]) + bytes(507)
            card[lba] = h + struct.pack("<I", zlib.crc32(h))
        self.assertEqual(zlib.crc32(card[16384]), ss.UID_OLD)

        def read(lba, n):
            return b"".join(card.get(lba + i, bytes(512)) for i in range(n))

        es = [dict(start=s, len=3, uid=ss.UID_OLD, flags=f)
              for s, f in ((16384, 0), (16400, ss.F_SET), (16416, ss.F_JAM))] + \
            [dict(start=16432, len=3, uid=7)]
        raw = ss.cat_entries_bytes(es).ljust(512, b"\0")
        card[ss.CAT] = ss.cat_header(1, es, END).ljust(512, b"\0")
        card[ss.CAT + 1] = raw
        got = [e["uid"] for e in ss.read_catalog(read, CAP)[2]]
        self.assertEqual(got, [ss.uid_of(card[16384]), ss.uid_of(card[16400]), ss.UID_OLD, 7])


SET_JSON = {
    "settings": {"snap": False, "grid": "1/8t", "late_ms": 12, "rocker_hold": "arpeggiator",
                 "chord_source": "last touched", "pickup_hint": True, "project_bpm": 110.5,
                 "capture": "mono", "live_key": "F#m"},
    "lanes": [{"src": "shape", "rate": 4, "depth": -3, "bind": "chord", "param": 1,
               "points": [1, 2, 3, 4], "morph": 9}],
    "shapes": [{"points": [10 * i, 1, 2, 3], "morph": i, "rate": i % 8, "triplet": i == 3}
               for i in range(8)],
    "items": [{"kind": "song", "uid": 0x1234, "start": 16384, "len": 99,
               "swap": ["vocals", "other", "bass", "drums"]},
              {"kind": "none"}, {"kind": "scene", "scene": 15}],
    "scenes": [{"slots": [{"uid": k, "start": 16384, "len": 99, "stem": 3, "reverse": True,
                           "macro": 7, "chain": "01" + "00" * 47},
                          {"keep": True}, {}, {"half": True}],
                "bpm": 128, "lead": 0, "loop": 8,
                "lanes": [None, {"src": "random", "depth": 2, "bind": "vol", "slot": 4}, None, None]}
               for k in range(16)],
}


class SetRecord(unittest.TestCase):
    def test_layout(self):
        r = ss.set_from_json(SET_JSON)
        self.assertEqual(len(r), (ss.SET_SCENES + 16) * 512)
        b0 = r[:512]
        self.assertEqual(b0[74:80], bytes([2, 6, 12, 2, 3, 1]))
        self.assertEqual(struct.unpack_from("<I", b0, 80)[0], round(110.5 * 65536))
        self.assertEqual(b0[84], 2)
        self.assertEqual(b0[90], 0x40 | 0x80 | 6)
        self.assertEqual(struct.unpack_from("<HB", b0, 92), (3, 16))
        self.assertEqual(b0[8:24], bytes([1, 4, 0xFD, 7, 0, 0, 1, 1, 2, 3, 4, 9, 0, 0, 0, 0]))
        self.assertEqual(b0[96 + 3 * 8:104 + 3 * 8], bytes([30, 1, 2, 3, 3, 3 | 8, 0, 0]))
        self.assertEqual(r[512:528], struct.pack("<BBHIII", 1, 0x1B, 0, 0x1234, 16384, 99))
        self.assertEqual(r[544], 2)
        self.assertEqual(r[545], 15)
        s = r[(ss.SET_SCENES + 5) * 512:(ss.SET_SCENES + 6) * 512]
        self.assertEqual(s[:8], b"SP1LSCN1")
        self.assertEqual(struct.unpack_from("<IIIBBB", s, 8), (5, 16384, 99, 3, 1 | 8, 7))
        self.assertEqual(s[8 + 16 + 13], 4)              # keep
        self.assertEqual(s[8 + 48 + 13], 2)              # half
        self.assertEqual(struct.unpack_from("<IBBB", s, 72), (128 << 16, 0, 8, 2))
        self.assertEqual(s[80], 1)
        self.assertEqual(s[272 + 16:272 + 20], bytes([3, 2, 2, 1]))
        p = ss.parse_set_record(r)
        self.assertEqual((len(p["items"]), len(p["scenes"]), p["project_bpm"]), (3, 16, 110.5))
        self.assertEqual(p["scenes"][15][0]["uid"], 15)
        bad = bytearray(r)
        bad[520] ^= 1                                    # an item byte: the items crc
        with self.assertRaises(ss.SongError):
            ss.parse_set_record(bytes(bad))
        self.assertEqual(len(ss.set_record()), 512)       # lanes only: one block, as before

    def test_key_routing(self):
        for v, b in (("stock", 0), ("vol+ out", 1), ("vol- out", 2), (None, 0)):
            self.assertEqual(ss.set_record(settings={"key_routing": v})[95], b)
        with self.assertRaises(ValueError):
            ss.set_record(settings={"key_routing": "rwd out"})

    def test_sim_put_set_replaces(self):
        with tempfile.TemporaryDirectory() as d:
            ss.sim_put(d, song(title="one"))
            ss.sim_put_set(d, ss.set_record())
            e = ss.sim_put_set(d, ss.set_from_json(SET_JSON))
            card = ss.ImgCard(d)
            try:
                _, _, es = ss.read_catalog(card.read, CAP)
            finally:
                card.close()
            sets = [x for x in es if x["flags"] & ss.F_SET]
            self.assertEqual([(x["start"], x["len"]) for x in sets], [(e["start"], 25)])

    def test_cli_set(self):
        import json
        with tempfile.TemporaryDirectory() as d:
            j, o = os.path.join(d, "set.json"), os.path.join(d, "set.sp1lset")
            with open(j, "w") as f:
                json.dump(SET_JSON, f)
            self.assertEqual(ss.main(["set", j, "-o", o]), 0)
            with open(o, "rb") as f:
                self.assertEqual(f.read(), ss.set_from_json(SET_JSON))
            self.assertEqual(ss.main(["sim-put-set", o, "--sim-dir", d]), 0)


class SimImage(unittest.TestCase):
    def test_sim_put_twice_and_list(self):
        with tempfile.TemporaryDirectory() as d:
            a, b = song(title="one"), song(frames=5000, title="two")
            e1 = ss.sim_put(d, a)
            e2 = ss.sim_put(d, b)
            self.assertEqual(e1["start"], 16384)
            self.assertEqual(e2["start"], 16384 + -(-e1["len"] // 16) * 16)
            card = ss.ImgCard(d)
            try:
                act, seq, es = ss.read_catalog(card.read, CAP)
                self.assertEqual((act, seq, [e["title"] for e in es]), (1, 2, ["one", "two"]))
                self.assertEqual(card.read(e2["start"], e2["len"]), b)
                with self.assertRaises(ss.SongError):
                    card.write(8191, bytes(512))           # below the catalog: never
                with self.assertRaises(ss.SongError):
                    card.write(END, bytes(512))            # the guard
            finally:
                card.close()
            self.assertEqual(os.path.getsize(os.path.join(d, "emmc.img")), CAP * 512)

    def test_cli_pack_check(self):
        import wave
        with tempfile.TemporaryDirectory() as d:
            w = os.path.join(d, "a.wav")
            with wave.open(w, "wb") as f:
                f.setnchannels(2)
                f.setsampwidth(2)
                f.setframerate(48000)
                f.writeframes(struct.pack("<%dh" % 4000, *tone(2000)))
            o = os.path.join(d, "a.sp1l")
            self.assertEqual(ss.main(["pack", w, "-o", o, "--title", "x", "--bpm", "120",
                                      "--key", "Am"]), 0)
            self.assertEqual(ss.main(["check", o]), 0)
            o3 = os.path.join(d, "c.sp1l")
            self.assertEqual(ss.main(["pack", w, "-o", o3, "--chord", "pluck", "--chord-param",
                                      "6=12", "--chord-param", "12=2"]), 0)
            with open(o3, "rb") as f:
                c = ss.parse_song_header(f.read(ss.BLOCK))["chord"]
            self.assertEqual((c["type"], c["params"][6], c["params"][12]), (1, 12, 2))
            self.assertEqual(ss.main(["pack", w, "-o", o3, "--chord-param", "x"]), 1)
            o2 = os.path.join(d, "b.sp1l")
            self.assertEqual(ss.main(["pack", w, "-o", o2, "--bpm", "100", "--cue", "3",
                                      "--roll", "vocals,other,bass,drums"]), 0)
            with open(o2, "rb") as f:
                h = ss.parse_song_header(f.read(ss.BLOCK))
            self.assertEqual((h["cue"][0], h["roll"]), (3, 0x1B))
            self.assertEqual(ss.main(["pack", w, "-o", o2, "--roll", "drums,bass"]), 1)
            self.assertEqual(ss.main(["sim-put", o, o2, "--sim-dir", d]), 0)
            self.assertEqual(ss.main(["sim-ls", "--sim-dir", d]), 0)
            card = ss.ImgCard(d)
            try:
                entries = ss.read_catalog(card.read, ss.SIM_BLOCKS)[2]
            finally:
                card.close()
            self.assertEqual([e["bpm"] for e in entries], [120.0, 100.0])  # the set list order


class Upload(unittest.TestCase):
    """song push / ls / rm against the installer's C core (proto 4)."""

    def setUp(self):
        if not shutil.which("cc"):
            if os.environ.get("CI"):
                raise RuntimeError("CI must run the installer simulator: no cc")
            self.skipTest("no cc")
        self.d = tempfile.mkdtemp()
        self.state = os.path.join(self.d, "card.img")

    def tearDown(self):
        shutil.rmtree(self.d, ignore_errors=True)

    def cli(self, *args):
        return si.main(["--dry-run", "--sim-state", self.state, *args])

    def test_push_ls_rm(self):
        a = os.path.join(self.d, "a.sp1l")
        big = song(frames=505 * 80, title="big")   # > 32 blocks: several SONG_WRITEs
        with open(a, "wb") as f:
            f.write(big)
        self.assertEqual(self.cli("song", "push", a), 1)            # first upload: asks
        self.assertEqual(self.cli("song", "push", a, "--yes-overwrite-album"), 0)
        self.assertEqual(self.cli("song", "push", a), 0)            # catalog exists now
        link, close = si.open_sim(self.state)
        try:
            i = si.song_info(link)
            self.assertEqual((i["data_end"], i["active"], i["seq"], i["count"]), (END, 1, 2, 2))
            act, seq, es = si.song_catalog(link)
            self.assertEqual([e["start"] for e in es],
                             [16384, 16384 + -(-len(big) // 512 // 16) * 16])
            self.assertEqual(si.region_read(link, es[1]["start"], len(big) // 512), big)
            si.song_rm(link, 0)
            act, seq, es = si.song_catalog(link)
            self.assertEqual((act, seq, len(es)), (0, 3, 1))
            e = si.song_push(link, song(title="small"))   # reuses the freed space
            self.assertEqual(e["start"], 16384)
            with self.assertRaises(si.InstallError):
                si.song_rm(link, 7)
            # the device refuses a write outside the song data range (guard, status 4)
            with self.assertRaises(si.InstallError):
                link.call(si.SONG_WRITE, struct.pack("<I", 8192) + bytes(512))
        finally:
            close()
        self.assertEqual(self.cli("song", "ls"), 0)
        self.assertEqual(self.cli("song", "info"), 0)

    def catalog(self):
        link, close = si.open_sim(self.state)
        try:
            return si.song_catalog(link)[2]
        finally:
            close()

    def test_push_set(self):
        files = {"a.sp1l": song(title="one"), "b.sp1l": song(title="two"),
                 "first.sp1lset": ss.set_record(), "second.sp1lset": ss.set_from_json(SET_JSON)}
        for name, data in files.items():
            with open(os.path.join(self.d, name), "wb") as f:
                f.write(data)
        path = lambda name: os.path.join(self.d, name)  # noqa: E731
        self.assertEqual(self.cli("song", "push", path("a.sp1l"), "--yes-overwrite-album"), 0)
        self.assertEqual(self.cli("song", "push", path("b.sp1l")), 0)
        songs = self.catalog()
        # each kind of file is refused as the other, before the device
        self.assertEqual(self.cli("song", "push", "--set", path("a.sp1l")), 1)
        self.assertEqual(self.cli("song", "push", path("first.sp1lset")), 1)
        self.assertEqual(self.catalog(), songs)
        self.assertEqual(self.cli("song", "push", "--set", path("first.sp1lset")), 0)
        self.assertEqual(self.cli("song", "push", "--set", path("second.sp1lset")), 0)
        es = self.catalog()
        sets = [e for e in es if e["flags"] & ss.F_SET]
        self.assertEqual([e for e in es if not e["flags"] & ss.F_SET], songs)
        self.assertEqual([(e["len"], e["uid"], e["title"]) for e in sets],
                         [(25, ss.uid_of(files["second.sp1lset"]), "set")])
        link, close = si.open_sim(self.state)
        try:
            self.assertEqual(si.region_read(link, sets[0]["start"], 25), files["second.sp1lset"])
        finally:
            close()
        self.assertEqual(self.cli("song", "ls"), 0)

    def test_timeouts(self):
        self.assertAlmostEqual(si.timeout_for(si.SONG_WRITE, 16384), 2 * 32 * 1.5 + 5)
        self.assertAlmostEqual(si.timeout_for(si.SONG_CRC, 2048), 2048 * 0.8 + 5)
        self.assertGreater(si.timeout_for(si.CAT_COMMIT), 2 * 33 * 0.8 + 32 * 0.8)



class MasterRecord(unittest.TestCase):
    """The master recording: the greedy encoder, a jam's audio blocks, gaps as silence."""

    def test_greedy_vector(self):
        with open(os.path.join(os.path.dirname(gen_vectors.__file__), "vectors",
                               "adpcm_greedy.bin"), "rb") as f:
            self.assertEqual(ss.encode_greedy(gen_vectors.signal()), f.read())

    def test_jam_audio(self):
        pcm = [(f * 37) % 2000 - 1000 for f in range(2 * 3 * ss.FRAMES)]
        enc = ss.encode_greedy(pcm)
        gap = bytearray(enc[1024:])
        gap[3] = 2  # 2 blocks dropped before the third
        jam = bytearray(2 * ss.BLOCK)
        struct.pack_into("<I", jam, 12, 7)

        def head(seq, n):
            h = bytearray(ss.BLOCK)
            struct.pack_into("<4H", h, 0, 7, seq, 0, n << 9)  # (the payload crc: not checked)
            return h
        jam += head(0, 2) + enc[:1024] + head(1, 1) + gap + head(9, 0)  # a stray head ends it
        self.assertEqual(ss.jam_audio(bytes(jam)), enc[:1024] + bytes(gap))
        out = ss.recording_pcm(ss.jam_audio(bytes(jam)))
        self.assertEqual(len(out), 2 * 5 * ss.FRAMES)
        self.assertEqual(out[4 * ss.FRAMES:8 * ss.FRAMES], [0] * 4 * ss.FRAMES)
        self.assertEqual(out[:2 * ss.FRAMES], ss.decode_block(enc[:512]))


if __name__ == "__main__":
    unittest.main()
