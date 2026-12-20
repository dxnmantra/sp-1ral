# SPDX-License-Identifier: Apache-2.0
"""Sim checks. Run via tests/sim/run.sh, which builds
the executables first. All timing asserts use the bridge's sim time "t" (ms)."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.dirname(__file__))
from simlib import Sim, EXIT_EXIT, EXIT_FAULT, EXIT_POWEROFF, EXIT_WDT  # noqa: E402

WS = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
BUILD = os.environ.get("SPRL_SIM_BUILD", os.path.join(WS, "build", "sim"))
TEMPLATE = BUILD + "-template/zephyr/zephyr.exe"
TESTAPP = BUILD + "-test/zephyr/zephyr.exe"
TESTAPP_RK = BUILD + "-test-rk/zephyr/zephyr.exe"   # + restart gesture, 30 s dead-man
TICK = 10  # ms, CONFIG_SYS_CLOCK_TICKS_PER_SEC=100 on native_sim

KEYS = {"track_1": 2, "track_2": 3, "track_3": 4, "track_4": 5, "play": 207,
        "rwd": 158, "fwd": 208, "vol_down": 114, "vol_up": 115, "fn": 139}
LIB_START = 7602176
WIN_FIRST, WIN_COUNT = LIB_START, 64 * 2048   # the 64 slots end at the card's end


def handoff(s):
    with open(os.path.join(s.sim_dir, "handoff.bin"), "rb") as f:
        return f.read()


def kconfig(exe, name):
    with open(os.path.join(os.path.dirname(exe), ".config")) as f:
        for line in f:
            if line.startswith(name + "="):
                return int(line.split("=", 1)[1])
    raise KeyError(name)


class SimTest(unittest.TestCase):
    def sim(self, exe, args=(), script=(), seed=None):
        d = tempfile.mkdtemp(prefix="sprl-sim-")  # short path: socket limit is 100 B
        self.addCleanup(shutil.rmtree, d, True)
        if seed:
            with open(os.path.join(d, "handoff.bin"), "wb") as f:
                f.write(seed)
        s = Sim(exe, d, args).start(script)
        self.addCleanup(s.stop)
        return s

    def test_template_blink(self):
        """Status patterns first (sprl/status.h): loading, a progress bar, the ready fade to
        all off; then play_1: on 100 ms / off 900 ms, +-1 tick."""
        s = self.sim(TEMPLATE)
        self.assertIsNotNone(s.wait(lambda e: e.get("t", 0) > 8000, 9000))
        trk = [(e["t"], e["pulse"]) for e in s.events if e.get("led") == "track_4"]
        p4 = [(e["t"], e["pulse"]) for e in s.events if e.get("led") == "play_4"]
        self.assertTrue(any(p for _, p in trk) and trk[-1][1] == 0, trk)  # loading dot, then off
        self.assertTrue(p4 and p4[-1][1] == 0, p4)  # the bar reached Play 4, ready ended off
        ready_end = max(trk[-1][0], p4[-1][0])
        self.assertLess(ready_end, 3000)
        led = [(e["t"], e["pulse"] > 0) for e in s.events
               if e.get("led") == "play_1" and e["t"] > ready_end]
        self.assertGreaterEqual(len(led), 8)
        for (t0, on), (t1, _) in zip(led, led[1:]):
            want = 100 if on else 900
            self.assertLessEqual(abs((t1 - t0) - want), TICK, led)

    def test_exit_gesture(self):
        """Track1+Track4 shorter than the hold: nothing. Held for the hold: exit 10 after
        release; handoff.bin has GPREGRET2 = OPEN_MENU and a valid RAM block, request
        OPEN_MENU (CONTRACTS §2)."""
        hold = kconfig(TEMPLATE, "CONFIG_SPRL_EXIT_HOLD_MS")
        both = lambda at, down: [{"at": at, "key": k, "down": down} for k in ("track_1", "track_4")]
        s = self.sim(TEMPLATE, script=both(1000, True) + both(1000 + hold - 300, False)
                     + both(3000, True) + both(3000 + hold + 300, False))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        ex = [e for e in s.events if "exit" in e]
        self.assertEqual(ex[0]["exit"], EXIT_EXIT)
        self.assertGreaterEqual(ex[0]["t"], 3000 + hold + 300)
        b = handoff(s)
        self.assertEqual(b[256], 0x5A)
        magic, abi, size, request = struct.unpack_from("<IHHI", b)
        self.assertEqual((magic, abi, size, request), (0x4C525053, 1, 64, 1))
        self.assertEqual(struct.unpack_from("<I", b, 60)[0], zlib.crc32(b[:60]))

    def test_exit_gesture_cancel(self):
        """Track1+Track4 held past the hold (LEDs lit), then another key pressed: no exit on
        release; the app keeps running."""
        hold = kconfig(TEMPLATE, "CONFIG_SPRL_EXIT_HOLD_MS")
        both = lambda at, down: [{"at": at, "key": k, "down": down} for k in ("track_1", "track_4")]
        s = self.sim(TEMPLATE, script=both(1000, True) + [
            {"at": 1000 + hold + 300, "key": "track_2", "down": True},
            {"at": 1000 + hold + 400, "key": "track_2", "down": False}] + both(1000 + hold + 600, False))
        self.assertIsNotNone(s.wait(lambda e: e.get("t", 0) > 1000 + hold + 3000, 8000))  # well past release
        self.assertFalse([e for e in s.events if "exit" in e], "exited despite the cancel")

    def test_wdt(self):
        """Feeds after 2000 ms ignored -> exit 12 one WDT period after the kit's last
        real feed (bridge "wdt" lines), +-1 tick."""
        s = self.sim(TEMPLATE, ["--sprl-stop-feed-at=2000"])
        self.assertEqual(s.exit_code(), EXIT_WDT)
        feeds = [e["t"] for e in s.events if "wdt" in e]
        t = [e["t"] for e in s.events if e.get("exit") == EXIT_WDT][0]
        self.assertTrue(len(feeds) >= 2 and 1000 < feeds[-1] <= 2000, feeds)  # 1 s cadence
        self.assertTrue(5000 <= t - feeds[-1] <= 5000 + TICK, (feeds, t))

    def exit_t(self, s):
        return [e["t"] for e in s.events if "exit" in e][0]

    def test_gesture_feeds_wdt(self):
        """App channel 0 (test app) last fed at 1000 ms: late at 5000 (4 s deadline) -> WDT
        exit 12 5 s after the kit's last feed. A Track1+4 hold or a Function hold started
        after that, before the WDT fires, completes (exit 10 / 11): a kit gesture overrides
        late app channels."""
        hold = kconfig(TESTAPP, "CONFIG_SPRL_EXIT_HOLD_MS")
        both = lambda at, down: [{"at": at, "key": k, "down": down} for k in ("track_1", "track_4")]
        s = self.sim(TESTAPP, ["-testargs", "hang=2000"], seed=bytes(256) + b"\x5a")
        self.assertEqual(s.exit_code(), EXIT_WDT)
        feeds = [e["t"] for e in s.events if "wdt" in e]
        t = self.exit_t(s)
        self.assertTrue(feeds[-1] <= 1000 + 4000 and 5000 <= t - feeds[-1] <= 5000 + TICK,
                        (feeds, t))
        self.assertEqual(handoff(s)[256], 0)  # GPREGRET2 lost on a WDT reset, as on hardware

        s = self.sim(TESTAPP, ["-testargs", "hang=2000"],
                     script=both(6000, True) + both(6000 + hold + 800, False))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        self.assertGreaterEqual(self.exit_t(s), 6000 + hold + 800)

        s = self.sim(TESTAPP, ["-testargs", "hang=2000"],
                     script=[{"at": 6000, "key": "fn", "down": True},
                             {"at": 9500, "key": "fn", "down": False}])
        self.assertEqual(s.exit_code(), EXIT_POWEROFF)

    def test_stuck_combo_capped(self):
        """(e) Track1+4 held forever on an app whose channel is late: the gesture feeds
        for at most 10 s, then the WDT fires (it used to last until the 10 s release
        cancel, 1.2 s later; an ungated feed: never)."""
        both = [{"at": 6000, "key": k, "down": True} for k in ("track_1", "track_4")]
        s = self.sim(TESTAPP, ["-testargs", "hang=2000"], script=both)
        self.assertEqual(s.exit_code(), EXIT_WDT)
        t = self.exit_t(s)
        self.assertTrue(6000 + 10000 + 5000 - 500 <= t <= 6000 + 10000 + 5000 + 500 + 2 * TICK, t)

    def test_wq_blocked_resets(self):
        """(a) A system workqueue item that never returns (from boot), main still
        feeding its channel: the kit's heartbeat goes late, WDT exit 12 within 8 s."""
        s = self.sim(TESTAPP, ["-testargs", "wqblock"])
        self.assertEqual(s.exit_code(), EXIT_WDT)
        self.assertLessEqual(self.exit_t(s), 8000)

    def test_coop_spin_resets(self):
        """(b) A cooperative thread spinning forever (from 1000 ms): WDT exit 12 within 8 s."""
        s = self.sim(TESTAPP, ["-testargs", "spin"])
        self.assertEqual(s.exit_code(), EXIT_WDT)
        self.assertLessEqual(self.exit_t(s), 1000 + 8000)

    def test_function_deadman(self):
        """(c) The kit's end thread is stuck (suspended), so the 3 s power-off can't run,
        while every heartbeat stays fresh. Function held 7 s: nothing. Held for good from
        1000 ms: the timer stops feeding at 8 s held, WDT exit 12 about 5 s later."""
        s = self.sim(TESTAPP, ["-testargs", "noend"],
                     script=[{"at": 1000, "key": "fn", "down": True},
                             {"at": 8000, "key": "fn", "down": False}])
        self.assertIsNone(s.wait(lambda e: "exit" in e, 20000))
        s = self.sim(TESTAPP, ["-testargs", "noend"],
                     script=[{"at": 1000, "key": "fn", "down": True}])
        self.assertEqual(s.exit_code(), EXIT_WDT)
        t = self.exit_t(s)
        self.assertTrue(1000 + 8000 + 4500 <= t <= 1000 + 8500 + 5000 + TICK, t)

    def test_exit_gate(self):
        """sprl_exit_enable(false): Track1+Track4 held 60 s never exits (no ack either)."""
        s = self.sim(TESTAPP, ["-testargs", "gate"],
                     script=[{"at": 1000, "key": "track_1", "down": True},
                             {"at": 1000, "key": "track_4", "down": True},
                             {"at": 61000, "key": "track_1", "down": False},
                             {"at": 61000, "key": "track_4", "down": False}])
        self.assertIsNone(s.wait(lambda e: "exit" in e, 65000))
        self.assertFalse([e for e in s.events if e.get("led") and e["pulse"] > 0])

    def pair(self, at, hold):
        return [{"at": at, "key": "vol_up", "down": True}, {"at": at, "key": "vol_down", "down": True},
                {"at": at + hold, "key": "vol_up", "down": False},
                {"at": at + hold, "key": "vol_down", "down": False}]

    def test_restart(self):
        """vol+ & vol- 2 s (restart build, stand-in pair level): countdown blink, then a soft
        reset (exit 10) at the release with GPREGRET2 0 and the RAM block cleared, so the
        launcher boots the app again (launcher host test, step 6). Also with the exit gated."""
        seed = bytes(i % 255 + 1 for i in range(256)) + b"\x77"
        for args in ([], ["-testargs", "gate"]):
            s = self.sim(TESTAPP_RK, args, script=self.pair(1000, 2500), seed=seed)
            self.assertEqual(s.exit_code(), EXIT_EXIT, args)
            self.assertTrue(3500 <= self.exit_t(s) <= 3500 + 6 * TICK, self.exit_t(s))
            b = handoff(s)
            self.assertEqual((b[:64], b[256]), (bytes(64), 0), args)   # block cleared, no request
            on = [e["t"] for e in s.events if e.get("led") == "play_1" and e["pulse"] > 0]
            self.assertTrue(on and 1500 <= on[0] <= 1500 + 6 * TICK, on[:3])

    def test_restart_short(self):
        """vol+ & vol- 1.9 s, or one key released mid-hold: nothing."""
        script = self.pair(1000, 1900) + [{"at": 5000, "key": "vol_up", "down": True},
                                          {"at": 5000, "key": "vol_down", "down": True},
                                          {"at": 6000, "key": "vol_down", "down": False},
                                          {"at": 9000, "key": "vol_up", "down": False}]
        s = self.sim(TESTAPP_RK, script=script)
        self.assertIsNone(s.wait(lambda e: "exit" in e, 15000))

    def test_restart_deadman(self):
        """30 s dead-man build, exit gated, end thread stuck: the pair can't restart (nothing
        happens), Function held 29 s = nothing, held for good = WDT exit 30 s + ~5 s later."""
        s = self.sim(TESTAPP_RK, ["-testargs", "noend", "gate"],
                     script=self.pair(1000, 2500) + [{"at": 5000, "key": "fn", "down": True},
                                                     {"at": 34000, "key": "fn", "down": False}])
        self.assertIsNone(s.wait(lambda e: "exit" in e, 45000))
        s = self.sim(TESTAPP_RK, ["-testargs", "noend", "gate"],
                     script=[{"at": 1000, "key": "fn", "down": True}])
        self.assertEqual(s.exit_code(), EXIT_WDT)
        t = self.exit_t(s)
        self.assertEqual(kconfig(TESTAPP_RK, "CONFIG_SPRL_DEADMAN_MS"), 30000)
        self.assertTrue(1000 + 30000 + 4500 <= t <= 1000 + 30500 + 5000 + TICK, t)

    def test_deadman_defer(self):
        """30 s dead-man build, end thread stuck, Function held from 1000 ms. An app that
        defers on key presses (defer): a Track press every 20 s and Function up 29 s after the
        last = nothing; pressed on for good = WDT exit at the 120 s cap + ~5 s; one press at
        11 s, the key then stuck down = 30 s after that press. An app that defers every second
        with no key (deferloop) = the cap. An app that never defers = the plain 30 s, presses
        or not."""
        fn = [{"at": 1000, "key": "fn", "down": True}]
        taps = [{"at": 1000 + 20000 * i + d, "key": "track_2", "down": not d}
                for i in range(1, 8) for d in (0, 100)]
        self.assertEqual(kconfig(TESTAPP_RK, "CONFIG_SPRL_DEADMAN_MAX_MS"), 120000)
        s = self.sim(TESTAPP_RK, ["-testargs", "noend", "gate", "defer"],
                     script=fn + taps[:6] + [{"at": 90000, "key": "fn", "down": False}])
        self.assertIsNone(s.wait(lambda e: "exit" in e, 100000))
        for args, script, base in ((["defer"], taps, 1000 + 120000), (["deferloop"], [], 1000 + 120000),
                                   (["defer"], [{"at": 11000, "key": "track_2", "down": True}], 11500 + 30000),
                                   ([], taps, 1000 + 30000)):
            s = self.sim(TESTAPP_RK, ["-testargs", "noend", "gate"] + args, script=fn + script)
            self.assertEqual(s.exit_code(), EXIT_WDT, args)
            t = self.exit_t(s)
            self.assertTrue(base + 4500 <= t <= base + 500 + 5000 + TICK, (args, len(script), t))

    def test_healthy_not_reset(self):
        """(d) A healthy app is fed for 30 s: the template (input thread, no channel) and
        the test app (channel 0 fed every 1 s), with a short Function press and Track1+4 tap."""
        script = [{"at": 2000, "key": "fn", "down": True}, {"at": 2500, "key": "fn", "down": False},
                  {"at": 4000, "key": "track_1", "down": True}, {"at": 4000, "key": "track_4", "down": True},
                  {"at": 4300, "key": "track_1", "down": False}, {"at": 4300, "key": "track_4", "down": False}]
        for exe in (TEMPLATE, TESTAPP):
            s = self.sim(exe, script=script)
            self.assertIsNotNone(s.wait(lambda e: e.get("t", 0) > 30000, 31000), exe)
            self.assertFalse([e for e in s.events if "exit" in e], exe)

    def test_poweroff(self):
        """A 1 s Function press does nothing; held 3 s -> INPUT_KEY_POWER, and exit 11 only
        after release. The RAM block is lost over power-off, GPREGRET2 is kept."""
        seed = bytes(i % 255 + 1 for i in range(256)) + b"\x77"
        s = self.sim(TEMPLATE, seed=seed, script=[
            {"at": 500, "key": "fn", "down": True}, {"at": 1500, "key": "fn", "down": False},
            {"at": 2000, "key": "fn", "down": True}, {"at": 5500, "key": "fn", "down": False}])
        self.assertEqual(s.exit_code(), EXIT_POWEROFF)
        menu = [e["t"] for e in s.events if e.get("input") == 139 and e["v"] == 1]
        power = [e["t"] for e in s.events if e.get("input") == 116 and e["v"] == 1]
        self.assertEqual(len(menu), 2, s.events)
        self.assertEqual(len(power), 1, s.events)
        self.assertTrue(3000 <= power[0] - menu[1] <= 3000 + TICK, (menu, power))
        self.assertGreaterEqual([e["t"] for e in s.events if "exit" in e][0], 5500)
        b = handoff(s)
        self.assertEqual(b[:256], bytes(256))
        self.assertEqual(b[256], 0x77)

    def test_oops(self):
        """k_oops() -> exit 13 and GPREGRET2 = FAULT (0x5D) for the launcher."""
        s = self.sim(TESTAPP, ["-testargs", "oops"])
        self.assertEqual(s.exit_code(), EXIT_FAULT)
        self.assertEqual(handoff(s)[256], 0x5D)

    def test_resetreas(self):
        """sprl_reset_reason() = --sprl-resetreas, default 0x4 (SREQ)."""
        for args, rr, code in (([], "4", EXIT_EXIT), (["--sprl-resetreas=0x2"], "2", EXIT_EXIT),
                               (["--sprl-resetreas=0x2"], "4", EXIT_FAULT)):
            s = self.sim(TESTAPP, args + ["-testargs", "rr=" + rr])
            self.assertEqual(s.exit_code(), code, args)

    def test_bad_options(self):
        """Empty, negative, overflowing or unknown option values: refused before the sim
        dir is created."""
        for opt in ("--sprl-resetreas=", "--sprl-resetreas=0x100000000", "--sprl-resetreas=zz",
                    "--sprl-stop-feed-at=", "--sprl-stop-feed-at=-5",
                    "--sprl-stop-feed-at=99999999999999999999", "--sprl-wdt=maybe"):
            d = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, d, True)
            r = subprocess.run([TEMPLATE, "--no-rt", "--sprl-dir=" + d + "/x", opt],
                               capture_output=True, timeout=30)
            self.assertNotEqual(r.returncode, 0, opt)
            self.assertIn(opt.split("=")[0].encode(), r.stdout + r.stderr, opt)
            self.assertFalse(os.path.exists(d + "/x"), opt)

    def test_emmc_window(self):
        """Writes outside the window are refused; only the in-window block changes."""
        s = self.sim(TESTAPP, ["-testargs", "emmc"])
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        img = os.path.join(s.sim_dir, "emmc.img")
        self.assertEqual(os.path.getsize(img), 7733248 * 512)
        with open(img, "rb") as f:
            def blk(n):
                f.seek(n * 512)
                return f.read(512)
            self.assertEqual(blk(WIN_FIRST), b"\xa5" * 512)
            for n in (0, WIN_FIRST - 1, WIN_FIRST + WIN_COUNT - 1):
                self.assertEqual(blk(n), bytes(512), n)
            self.assertEqual(blk(WIN_FIRST + WIN_COUNT), b"")   # past the card

    def test_songs_roundtrip(self):
        """sprl_song.py sim-put -> emmc.img -> the SDK driver on the sim reads the catalog and
        every song back bit for bit; the installer's two write windows hold."""
        sys.path.insert(0, os.path.join(WS, "sp-1ral", "tools"))
        import sprl_song
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        songs = []
        for n, frames in (("one", 3000), ("two", 505 * 70)):
            pcm = [(i * 37 % 2000) - 1000 for i in range(2 * frames)]
            songs.append(sprl_song.pack([pcm, pcm[::-1]], title=n, bpm=120))
            sprl_song.sim_put(d, songs[-1])
        s = Sim(TESTAPP, d, ["-testargs", "songs"]).start(())
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        with open(os.path.join(d, "sim.log"), errors="replace") as f:
            log = f.read()
        self.assertIn("catalog 1 seq 2 count 2", log)
        for i, b in enumerate(songs):
            self.assertIn("song %d %08x %08x" % (i, zlib.crc32(b[:508]), zlib.crc32(b)), log)
        end = sprl_song.data_end(7733248)
        with open(os.path.join(d, "emmc.img"), "rb") as f:
            f.seek((end - 1) * 512)
            self.assertEqual(f.read(1024), b"\x5a" * 512 + bytes(512))   # guard untouched
            f.seek(8191 * 512)
            self.assertEqual(f.read(512), bytes(512))

    def test_app_store(self):
        """The app store saves into its window only, and reads it back on the next start."""
        s = self.sim(TESTAPP, ["-testargs", "store=empty"])
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        d = s.sim_dir
        for mode in ("save", "load"):
            r = Sim(TESTAPP, d, ["-testargs", "store=" + mode]).start(())
            self.addCleanup(r.stop)
            self.assertEqual(r.exit_code(), EXIT_EXIT, mode)
        owner = zlib.crc32(b"sim-test".ljust(32, b"\0"))
        win = LIB_START - 16 * 2048 + 64 + (owner % 31) * 64
        with open(os.path.join(d, "emmc.img"), "rb") as f:   # every data extent: in the window
            fd, pos, end = f.fileno(), 0, os.fstat(f.fileno()).st_size
            extents = []
            while pos < end:
                try:
                    pos = os.lseek(fd, pos, os.SEEK_DATA)
                except OSError:
                    break
                hole = os.lseek(fd, pos, os.SEEK_HOLE)
                extents.append((pos // 512, hole // 512))
                pos = hole
            self.assertTrue(extents)
            for a, b in extents:
                f.seek(a * 512)
                data = f.read((b - a) * 512)
                used = [a + i // 512 for i in range(0, len(data), 512)
                        if data[i:i + 512] != bytes(512)]
                self.assertTrue(all(win <= n < win + 64 for n in used), (win, used[:4]))
            f.seek(win * 512)
            self.assertEqual(f.read(8), b"SPRLAPP1")

    def test_keys(self):
        """Every bridge key, and T1+T4, decodes to its input code; play+T1 is refused."""
        script, at = [], 500
        for k in KEYS:
            script += [{"at": at, "key": k, "down": True}, {"at": at + 200, "key": k, "down": False}]
            at += 500
        combo_at = at
        script += [{"at": at, "key": "track_1", "down": True}, {"at": at, "key": "track_4", "down": True},
                   {"at": at + 200, "key": "track_1", "down": False},
                   {"at": at + 200, "key": "track_4", "down": False},
                   {"at": at + 500, "key": "play", "down": True},
                   {"at": at + 500, "key": "track_1", "down": True}]
        s = self.sim(TESTAPP, script=script)
        self.assertIsNotNone(s.wait(lambda e: e.get("err") == "combo", at + 1000))
        ins = [(e["t"], e["input"], e["v"]) for e in s.events if "input" in e]
        at = 500
        for k, code in KEYS.items():
            got = [(v, t) for t, c, v in ins if c == code and at <= t < at + 500]
            self.assertEqual([v for v, _ in got], [1, 0], (k, ins))
            at += 500
        both = {c for t, c, v in ins if v == 1 and combo_at <= t < combo_at + 200}
        self.assertEqual(both, {KEYS["track_1"], KEYS["track_4"]}, ins)
        err = [e for e in s.events if e.get("err")]
        self.assertEqual(err, [{"t": err[0]["t"], "err": "combo", "keys": ["track_1", "play"]}])

    def test_socket_path_limit(self):
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        long_dir = os.path.join(d, "x" * (101 - len(d)))
        r = subprocess.run([TEMPLATE, "--no-rt", "--sprl-dir=" + long_dir], capture_output=True,
                           timeout=30)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn(b"over 100 bytes", r.stdout + r.stderr)
        self.assertFalse(os.path.exists(long_dir))

    def test_long_line(self):
        """An over-long line is refused whole: its tail is not run as a command."""
        pad = "x" * 600
        s = self.sim(TESTAPP, script=[{"pad": pad, "key": "fn", "down": True},
                                      {"at": 300, "key": "track_2", "down": True}])
        self.assertIsNotNone(s.wait(lambda e: e.get("input") == 3, 1000))
        self.assertEqual([e["err"] for e in s.events if "err" in e], ["long"])
        self.assertFalse([e for e in s.events if e.get("input") == 139])


if __name__ == "__main__":
    unittest.main()
