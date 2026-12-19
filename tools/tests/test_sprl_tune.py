# SPDX-License-Identifier: Apache-2.0
"""sprl_tune.py: the Python mirror against sp-1ll's C tune.c (test_tune --dump / --load), the
ladder defaults against board sp1's devicetree, the store record format, set/get/reset through
the installer's real C core (--dry-run) and sim_put on an emmc.img. C parts need `cc`: skipped
locally without it, FAIL when env CI is set."""
import json
import os
import random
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
import sprl_tune as st  # noqa: E402
import sprl_song  # noqa: E402

TOOLS = os.path.dirname(HERE)
REPO = os.path.dirname(TOOLS)
ENGINE = os.path.join(REPO, "apps", "sp-1ll", "engine")


def need_cc(test):
    if shutil.which("cc"):
        return
    if os.environ.get("CI"):
        raise RuntimeError("CI must run the C parity tests: no cc")
    test.skipTest("no cc")


def run(*args):
    return subprocess.run([sys.executable, os.path.join(TOOLS, "sprl_tune.py"), *args],
                          capture_output=True, text=True)


def raw(v, version=1, count=None, crc_xor=0):
    """A record with any count / version / crc (pack() makes only the right one)."""
    count = len(v) if count is None else count
    b = struct.pack(f"<HH{len(v)}H", version, count, *v)
    return b + struct.pack("<I", zlib.crc32(b) ^ crc_xor)


class CParity(unittest.TestCase):
    exe = None

    @classmethod
    def setUpClass(cls):
        if not shutil.which("cc"):
            return
        cls.dir = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.dir, "test_tune")
        srcs = [os.path.join(ENGINE, s)
                for s in ("tune.c", "engine.c", "chord.c", "fx.c", "song.c", "adpcm.c", "live.c")]
        subprocess.run(["cc", "-std=c11", "-D_DEFAULT_SOURCE", "-I", ENGINE,
                        os.path.join(ENGINE, "tests", "test_tune.c"), *srcs, "-lm", "-o", cls.exe],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        if cls.exe:
            shutil.rmtree(cls.dir)

    def setUp(self):
        need_cc(self)

    def c_load(self, b: bytes):
        out = subprocess.run([self.exe, "--load", b.hex()], check=True, capture_output=True,
                             text=True).stdout.split()
        return int(out[0]), out[1]

    def same(self, b: bytes):
        status, v, _ = st.load(b)
        self.assertEqual(self.c_load(b), (status, st.pack(v).hex()), b.hex())
        return status

    def test_dump_is_the_mirror(self):
        d = json.loads(subprocess.run([self.exe, "--dump"], check=True, capture_output=True,
                                      text=True).stdout)
        self.assertEqual(d["version"], st.VERSION)
        self.assertEqual(d["fields"], [list(f[:4]) for f in st.FIELDS])
        self.assertEqual(d["default"], st.pack(st.defaults()).hex())
        self.assertEqual(st.insane(st.defaults()), "")

    def test_records_load_alike(self):
        d = st.defaults()
        custom = list(d)
        custom[st.I["fader_full"]] = 3500
        custom[st.I["pair_mv"]] = 1200
        custom[st.I["cy_voice"]] = 70
        custom[st.I["led_1"]], custom[st.I["led_2"]] = 1, 0
        self.assertEqual(self.same(st.pack(custom)), st.OK)
        clamped = list(custom)
        clamped[st.I["budget_pct"]] = 99       # max 95
        clamped[st.I["deadband"]] = 0          # min 1
        self.assertEqual(self.same(st.pack(clamped)), st.CLAMPED)
        insane = [list(d) for _ in range(7)]
        insane[0][st.I["track_mv_3"]] = d[st.I["track_mv_2"]] + 19    # gap < 20 mV
        insane[1][st.I["play_mv_1"]] = d[st.I["track_mv_15"]]         # not above all four
        insane[2][st.I["vdn_mv_lo"]] = insane[2][st.I["vdn_mv_hi"]] + 1
        insane[3][st.I["pair_mv"]] = d[st.I["fwd_mv_hi"]] + 79        # too near fwd
        insane[4][st.I["pair_mv"]] = 50                               # too near all up
        insane[5][st.I["sag_a"]] = insane[5][st.I["sag_r_fwd"]] = 2000  # r = A
        insane[6][st.I["led_8"]] = 0                                  # not a permutation
        for v in insane:
            self.assertNotEqual(st.insane(v), "")
            self.assertEqual(self.same(st.pack(v)), st.BAD)
        good = st.pack(custom)
        for b in (raw(custom, version=2), raw(custom, count=0), raw(custom, count=st.N + 1),
                  raw(custom, crc_xor=1), good[:-1], b"\1\0\0"):
            self.assertEqual(self.same(b), st.BAD)
        self.assertEqual(self.same(good + b"\0" * 48), st.OK)              # sp-1ll's draws after it
        self.assertEqual(self.same(raw([]) + b"\0" * 48), st.NONE)         # 0 fields: its own
        self.assertEqual(self.same(raw(custom[:10])), st.OK)               # rest = defaults
        self.assertEqual(st.load(raw(custom[:10]))[1][10:], d[10:])
        self.assertEqual(self.same(raw(custom + [7, 9])), st.OK)           # extras ignored
        self.assertEqual(self.c_load(b"")[0], st.NONE)
        self.assertEqual(st.load(b"")[0], st.NONE)

    def test_random_records(self):
        rng = random.Random(5)
        seen = set()
        for _ in range(150):
            v = [rng.randint(max(0, lo - 50), hi + 50) for _, _, lo, hi, _ in st.FIELDS]
            if rng.random() < 0.7:   # mostly sane ladders, so OK/CLAMPED show up too
                v[:27] = st.defaults()[:27]
                v[st.I["led_1"]:st.I["led_8"] + 1] = rng.sample(range(8), 8)
            seen.add(self.same(st.pack(v)))
        self.assertTrue({st.CLAMPED, st.BAD} <= seen)


class Ladders(unittest.TestCase):
    def test_defaults_are_the_board_levels(self):
        with open(os.path.join(REPO, "sdk", "boards", "teenageengineering", "sp1", "sp1.dts"),
                  encoding="utf-8") as f:
            dts = f.read()

        def levels(node):
            m = re.search(node + r"\s*\{\s*press-thresholds-mv = <([\d ]+)>", dts)
            return [int(x) for x in m.group(1).split()]
        tracks = [set(levels(f"track_{t}")) for t in range(1, 5)]
        d = st.defaults()
        for mask in range(1, 16):   # the level every held track has and no other one
            want = set.intersection(*(tracks[t] for t in range(4) if mask >> t & 1))
            for t in range(4):
                if not mask >> t & 1:
                    want -= tracks[t]
            self.assertEqual(want, {d[st.I[f"track_mv_{mask}"]]}, mask)
        self.assertEqual(levels("play_key"), d[st.I["play_mv_1"]:st.I["play_mv_4"] + 1])
        for key, node in (("rwd", "rocker_rwd"), ("vdn", "volume_down"), ("fwd", "rocker_fwd"),
                          ("vup", "volume_up")):
            self.assertEqual(levels(node), [d[st.I[f"{key}_mv_lo"]], d[st.I[f"{key}_mv_hi"]]])


class Json(unittest.TestCase):
    def test_round_trip_and_refusals(self):
        v = st.defaults()
        v[st.I["late_ms"]] = 12
        self.assertEqual(st.from_json(json.loads(json.dumps(st.to_json(v)))), v)
        self.assertEqual(st.from_json({"version": 1, "fields": {"late_ms": 12}}), v)  # missing = default
        for bad in ({"version": 1, "fields": {"nope": 1}}, {"version": 2, "fields": {}},
                    {"fields": {}}, {"version": 1, "fields": {"late_ms": 1.5}},
                    {"version": 1, "fields": {"late_ms": -1}}, {"version": 1, "fields": {"late_ms": True}}):
            with self.assertRaises(st.TuneError):
                st.from_json(bad)
        v[st.I["late_ms"]] = 61
        with self.assertRaisesRegex(st.TuneError, "late_ms = 61 is outside 0..60"):
            st.check(v)


class Store(unittest.TestCase):
    """The store record (sprl/store.h) in a 64-block window image."""

    def apply(self, win, plan):
        win = bytearray(win)
        for off, data in plan:
            win[off * 512:off * 512 + len(data)] = data
        return bytes(win)

    def test_copies_alternate_header_last(self):
        self.assertEqual(st.OWNER, 0xAE220575)
        self.assertEqual(st.window(7733248), 7569600)    # window 2
        self.assertEqual(st.window(262144), 0)
        win = bytes(64 * 512)
        self.assertEqual(st.record(win), b"")
        a, b = st.pack(st.defaults()), raw(st.defaults()[:5])
        plan = st.save_plan(win, a)
        self.assertEqual([o for o, _ in plan], [1, 0])             # data first, header last
        self.assertEqual(plan[0][1][len(a):], b"\xff" * (512 - len(a)))
        win = self.apply(win, plan)
        self.assertEqual(st.newest(win)[0], 0)
        self.assertEqual(st.record(win), a)
        plan = st.save_plan(win, b)
        self.assertEqual([o for o, _ in plan], [33, 32])           # the other copy
        torn = self.apply(win, plan[:1])                            # header never written
        self.assertEqual(st.record(torn), a)
        win = self.apply(win, plan)
        self.assertEqual(st.newest(win), (1, {"seq": 2, "len": len(b), "crc": zlib.crc32(b)}))
        self.assertEqual(st.record(win), b)
        bad = bytearray(win)
        bad[33 * 512] ^= 1                                          # newest data corrupt
        self.assertEqual(st.record(bytes(bad)), a)                  # falls back
        self.assertEqual(st.record(self.apply(win, st.DELETE_PLAN)), b"")

    def test_seq_wraps(self):
        win = bytes(64 * 512)
        for c, seq in ((0, 0xFFFFFFFF), (1, 0)):
            h = struct.pack("<8sIIIII", b"SPRLAPP1", st.OWNER, seq, 0, 0, 0)[:24]
            h += struct.pack("<I", zlib.crc32(h))
            win = self.apply(win, [(32 * c, h)])
        self.assertEqual(st.newest(win)[0], 1)                      # 0 is newer than 0xFFFFFFFF
        self.assertEqual(st.save_plan(win, b"x")[1][0], 0)


class Simulated(unittest.TestCase):
    """set -> get -> reset through the installer's real C core (host.c, --dry-run)."""

    def setUp(self):
        need_cc(self)
        self.dir = tempfile.mkdtemp()
        self.state = os.path.join(self.dir, "card.img")
        self.json = os.path.join(self.dir, "t.json")

    def tearDown(self):
        shutil.rmtree(self.dir)

    def tool(self, *args):
        return run("--dry-run", "--sim-state", self.state, *args)

    def window(self):
        # host.c: the mod area at file offset 64 MiB; sp-1ll's window = area + 192
        with open(self.state, "rb") as f:
            f.seek((131072 + 192) * 512)
            return f.read(64 * 512)

    def test_set_get_reset(self):
        r = self.tool("get")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("record: none", r.stderr)
        self.assertEqual(json.loads(r.stdout), st.to_json(st.defaults()))
        v = st.defaults()
        v[st.I["scan_ms"]] = 10
        with open(self.json, "w") as f:
            json.dump(st.to_json(v), f)
        for n in (1, 2):
            r = self.tool("set", self.json)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(st.newest(self.window())[1]["seq"], n)
        self.assertEqual(st.record(self.window()), st.pack(v))
        r = self.tool("get")
        self.assertIn("record: ok", r.stderr)
        self.assertEqual(st.from_json(json.loads(r.stdout)), v)
        r = self.tool("reset")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(st.record(self.window()), b"")
        self.assertIn("record: none", self.tool("get").stderr)

    def test_set_refuses_what_check_refuses(self):
        v = st.defaults()
        v[st.I["led_1"]] = 1
        with open(self.json, "w") as f:
            json.dump(st.to_json(v), f)
        self.assertNotEqual(run("check", self.json).returncode, 0)
        r = self.tool("set", self.json)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("led_1..led_8", r.stderr)
        self.assertFalse(os.path.exists(self.state))   # refused before the device


class Sim(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.dir)

    def test_sim_put_reads_back(self):
        st.sim_put(self.dir, {"cy_lr4": 150})
        with open(os.path.join(self.dir, "emmc.img"), "rb") as f:
            self.assertEqual(os.fstat(f.fileno()).st_size, sprl_song.SIM_BLOCKS * 512)
            f.seek(st.window(sprl_song.SIM_BLOCKS) * 512)
            win = f.read(64 * 512)
        status, v, _ = st.load(st.record(win))
        self.assertEqual((status, v[st.I["cy_lr4"]]), (st.OK, 150))
        st.sim_put(self.dir, raw(st.defaults(), crc_xor=1))         # a corrupt record
        status, v, why, _ = st.sim_get(self.dir)
        self.assertEqual((status, v, why), (st.BAD, st.defaults(), "bad crc"))
        s = st.SimWindow(self.dir)
        try:
            for off, n in ((64, 1), (63, 2), (-1, 1)):
                with self.assertRaises(st.TuneError):
                    s.wr(off, bytes(512 * n))
        finally:
            s.close()


if __name__ == "__main__":
    unittest.main()
