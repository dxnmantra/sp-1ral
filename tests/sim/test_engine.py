# SPDX-License-Identifier: Apache-2.0
"""Engine checks on sp1-sim (CONTRACTS §9). Run via
tests/sim/run_engine.sh, which builds the engine first; skipped when it isn't built.
Mods go into the sim's emmc.img with tools/sprl_mod.py; timing uses the bridge's "t"."""
import hashlib
import os
import re
import shutil
import struct
import sys
import tempfile
import time
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "tools"))
from simlib import Sim, EXIT_CLEAN, EXIT_EXIT  # noqa: E402
import sprl_mod  # noqa: E402

WS = os.path.dirname(REPO)
BUILD = os.environ.get("SPRL_SIM_BUILD", os.path.join(WS, "build", "sim"))
ENGINE = BUILD + "-engine/zephyr/zephyr.exe"
EXAMPLES = os.path.join(REPO, "mods", "examples")
TICK = 10
MENU = 0.25  # menu LED duty (apps/engine/src/main.c)


def mod(src, perms=("led",), name="test"):
    m = {"name": name, "version": "1", "author": "tests", "api": 1, "icon": 1,
         "permissions": list(perms)}
    return sprl_mod.pack_files(m, [("main.lua", src.encode())])


def mod_start_ms(log, name="test"):
    """Sim time (ms) of the engine's "mod '<name>' ... starting" log line."""
    m = re.search(r"\[(\d+):(\d+):(\d+)\.(\d+),(\d+)\][^\n]*mod '%s' \(slot \d\) starting"
                  % re.escape(name), log)
    h, mi, sec, ms, us = map(int, m.groups())
    return ((h * 60 + mi) * 60 + sec) * 1000 + ms + us / 1000


def leds(s, led):
    return [(e["t"], e["pulse"] / e["period"]) for e in s.events if e.get("led") == led]


@unittest.skipUnless(os.path.exists(ENGINE), "engine not built (tests/sim/run_engine.sh)")
class EngineTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="sprl-eng-")  # short: socket path limit
        self.addCleanup(shutil.rmtree, self.dir, True)

    def run_sim(self, blob=None, script=(), stop_s=3, expect=EXIT_CLEAN):
        """Put blob into slot 0 (if given), run to stop_s, return (sim, log text)."""
        if blob is not None:
            sprl_mod.sim_put(self.dir, 0, blob)
        s = Sim(ENGINE, self.dir, ["--stop_at=%g" % stop_s]).start(script)
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), expect)
        with open(os.path.join(self.dir, "sim.log"), errors="replace") as f:
            return s, f.read()

    def assert_stopped(self, s, log, reason):
        """Reported, back in the menu, and the engine still feeds the WDT afterwards."""
        self.assertRegex(log, r"mod 'test' \(slot 0\) stopped: .*" + reason)
        menu = [t for t, d in leds(s, "track_1") if abs(d - MENU) < 0.01]
        self.assertTrue(menu, "menu not shown")
        self.assertTrue([t for t, d in leds(s, "play_4") if abs(d - MENU) < 0.01])
        self.assertTrue([e for e in s.events if e.get("wdt") and e["t"] > menu[0] + 1000],
                        "no WDT feed after the error")

    # ---- examples ----

    def test_blink(self):
        s, log = self.run_sim(sprl_mod.pack(os.path.join(EXAMPLES, "blink")))
        self.assertIn("mod: blink started", log)
        led = leds(s, "play_1")
        self.assertGreaterEqual(len(led), 10)
        for (t0, d0), (t1, d1) in zip(led, led[1:]):
            self.assertEqual((d0, d1), (0.5, 0.0) if d0 else (0.0, 0.5))
            self.assertLessEqual(abs(t1 - t0 - 250), TICK, led)
        feeds = [e["t"] for e in s.events if e.get("wdt")]
        self.assertLessEqual(max(b - a for a, b in zip(feeds, feeds[1:])), 1000 + TICK)

    def test_fader_meter(self):
        script = [{"at": 500, "fader": 2, "v": 0.5}, {"at": 1000, "fader": 2, "v": 1.0},
                  {"at": 1500, "fader": 2, "v": 0.0}]
        s, _ = self.run_sim(sprl_mod.pack(os.path.join(EXAMPLES, "fader-meter")), script)

        def at(led, d, t0):  # first time the LED reaches duty d after t0, within 50 ms + tick
            hit = [t for t, x in leds(s, led) if t >= t0 and abs(x - d) < 0.01]
            self.assertTrue(hit and hit[0] <= t0 + 50 + TICK, (led, d, t0, leds(s, led)))
        at("play_2", 0.5, 500)
        at("track_2", 1.0, 1000)
        at("play_2", 1.0, 1000)
        at("track_2", 0.0, 1500)
        at("play_2", 0.0, 1500)
        self.assertEqual([d for _, d in leds(s, "play_1")], [])  # untouched faders stay dark

    def test_button_piano(self):
        script = [{"at": 1000, "key": "track_3", "down": True},
                  {"at": 1500, "key": "track_3", "down": False},
                  {"at": 2000, "key": "play", "down": True},
                  {"at": 2100, "key": "play", "down": False}]
        s, log = self.run_sim(sprl_mod.pack(os.path.join(EXAMPLES, "button-piano")), script)
        self.assertIn("button-piano ready", log)
        keys = [e["t"] for e in s.events if e.get("input") == 4]  # INPUT_KEY_3
        down, up = keys[0], keys[1]
        t3 = leds(s, "track_3")
        self.assertEqual(t3[0][1], 1.0)
        self.assertLessEqual(t3[0][0] - down, TICK)
        fade = [(t, d) for t, d in t3 if t > up]
        self.assertTrue(all(a[1] > b[1] for a, b in zip(fade, fade[1:])), fade)  # falls
        self.assertEqual(fade[-1][1], 0.0)
        self.assertLessEqual(abs(fade[-1][0] - (up + 300)), 2 * TICK, fade)
        play = [e["t"] for e in s.events if e.get("input") == 207 and e["v"] == 1][0]
        for led in ("play_1", "play_2", "play_3", "play_4"):
            d = [(t, x) for t, x in leds(s, led) if t >= play]
            self.assertGreater(d[0][1], 0.9)  # set(1) then fade: the fade's first step shows
            self.assertEqual(d[-1][1], 0.0)
            self.assertLessEqual(abs(d[-1][0] - (d[0][0] + 200)), 2 * TICK)

    # ---- hostile mods: stopped, reported, engine alive (never a reboot) ----

    def test_spin_main(self):
        s, log = self.run_sim(mod("while true do end"))
        self.assert_stopped(s, log, "instruction budget exceeded")

    def test_spin_caught_by_pcall(self):
        s, log = self.run_sim(mod(
            "timer.after(100, function() while true do pcall(function() while true do end end) "
            "end end)"))
        self.assert_stopped(s, log, "instruction budget exceeded")

    def test_unbounded_allocation(self):
        s, log = self.run_sim(mod(
            "local t, n = {}, 0\n"
            "timer.every(10, function() for _ = 1, 100 do n = n + 1; t[n] = {n} end end)"))
        self.assert_stopped(s, log, "not enough memory")

    def test_huge_string_rep(self):
        s, log = self.run_sim(mod('local s = string.rep("x", 100000000)'))
        self.assert_stopped(s, log, r"string\.rep: result over 8192 bytes")

    def test_backtracking_pattern(self):
        s, log = self.run_sim(mod(
            'string.find(("a"):rep(40), ("a?"):rep(40) .. ("a"):rep(40))'))
        self.assert_stopped(s, log, "pattern budget exceeded")

    def test_load_bytecode(self):
        s, log = self.run_sim(mod(
            'local f, e = load("\\27Lua\\84\\0")\n'
            'assert(f == nil)\n'
            'error("load said: " .. e)'))
        self.assert_stopped(s, log, "load said: binary chunks are refused")

    def test_bytecode_main(self):
        """A main.lua that is a binary chunk (packer refuses it; built by hand here)."""
        good = mod("-- x")
        blob = bytearray(good)
        off = blob.index(b"-- x")
        blob[off:off + 4] = b"\x1bLua"
        man_len = int.from_bytes(blob[16:20], "little")
        body = bytes(blob[96:])
        hdr = bytearray(blob[:96])
        hdr[24:56] = hashlib.sha256(body).digest()
        struct.pack_into("<I", hdr, 88, zlib.crc32(body))
        struct.pack_into("<I", hdr, 92, zlib.crc32(bytes(hdr[:92])))
        self.assertGreater(man_len, 0)
        with open(os.path.join(self.dir, "emmc.img"), "w+b") as f:  # slot 0, no check()
            f.seek((sprl_mod.AREA + 2048) * 512)
            f.write(bytes(hdr) + body)
        s, log = self.run_sim()
        self.assert_stopped(s, log, "main.lua: binary chunks are refused")

    def test_removed_globals(self):
        s, log = self.run_sim(mod(
            'for _, n in ipairs({"io", "os", "debug", "package", "require", "dofile",\n'
            '    "loadfile", "print", "warn", "coroutine", "fader", "store"}) do\n'
            '  assert(_G[n] == nil, n)\n'
            'end\n'
            'assert(string.dump == nil and ("").dump == nil)\n'
            'assert(not pcall(collectgarbage, "collect"))\n'
            'assert(collectgarbage("count") > 0)\n'
            'error("sandbox ok")'))
        self.assert_stopped(s, log, "sandbox ok")

    def test_io_access(self):
        s, log = self.run_sim(mod('io.write("x")'))
        self.assert_stopped(s, log, r"attempt to index a nil value \(global 'io'\)")

    def test_string_dump_call(self):
        s, log = self.run_sim(mod("string.dump(function() end)"))
        self.assert_stopped(s, log, r"attempt to call a nil value \(field 'dump'\)")

    def test_xpcall_handler_after_overrun(self):
        """The budget error is raised in the hook (hooks off): the handler is skipped."""
        s, log = self.run_sim(mod(
            "timer.after(10, function() xpcall(function() while true do end end,\n"
            "  function(m) while true do end end) end)"))
        self.assert_stopped(s, log, "instruction budget exceeded")

    def test_xpcall_handler_normal_error(self):
        s, log = self.run_sim(mod(
            'local ok, m = xpcall(function() error("x", 0) end, function(m) return "h:" .. m end)\n'
            'error(tostring(ok) .. " " .. m)'))
        self.assert_stopped(s, log, "false h:x")

    def test_gc_refused(self):
        """Finalizers run with hooks off, so no metatable with a __gc key is accepted."""
        for src in ("setmetatable({}, {__gc = function() while true do end end})",
                    "local mt = {__gc = false}\nsetmetatable({}, mt)\n"
                    "mt.__gc = function() while true do end end"):
            with self.subTest(src=src):
                self.setUp()
                s, log = self.run_sim(mod(src))
                self.assert_stopped(s, log, "__gc is not allowed")

    def test_gc_added_later_never_runs(self):
        """A __gc set after setmetatable does not mark the object: the mod just runs on."""
        s, log = self.run_sim(mod(
            "local mt = {}\nsetmetatable({}, mt)\nmt.__gc = function() while true do end end\n"
            "timer.every(10, function() local t = {} for i = 1, 50 do t[i] = {i} end end)\n"
            "led.set(1, 1)"))
        self.assertNotIn("stopped", log)
        self.assertTrue([e for e in s.events if e.get("wdt") and e["t"] >= 2000])

    def test_char_class_find(self):
        """One find over 4096 B x a 252 B class costs more than a tick's budget."""
        t0 = time.monotonic()
        s, log = self.run_sim(mod(
            'local s, p = ("z"):rep(4096), "[" .. ("a"):rep(250) .. "z]*$"\n'
            "timer.after(10, function() for _ = 1, 2000 do s:find(p) end end)"))
        self.assert_stopped(s, log, "pattern budget exceeded")
        menu = [t for t, d in leds(s, "track_1") if abs(d - MENU) < 0.01]
        # Menu within 2 ticks of the timer, counted from the mod's start, not from boot: the
        # sim's eMMC reads take the measured time, so the slot scan and the mod read put the
        # start ~40 ms in (bit-bang, ~2.1 ms a block).
        self.assertLessEqual(menu[0], mod_start_ms(log) + 10 + 2 * TICK)
        self.assertLess(time.monotonic() - t0, 10)  # host time: no 0.4 s-per-tick burn

    def test_char_class_gmatch(self):
        s, log = self.run_sim(mod(
            'local s, p = ("z"):rep(4096), "[" .. ("a"):rep(250) .. "z]*$"\n'
            "for _ in s:gmatch(p) do end"))
        self.assert_stopped(s, log, "pattern budget exceeded")

    def test_full_size_mod(self):
        """A mod of exactly MOD_MAX bytes starts (its file is not in the Lua heap)."""
        m = {"name": "test", "version": "1", "author": "tests", "api": 1, "icon": 1,
             "permissions": ["led"]}
        main = ("main.lua", b'log("data", #files["d.bin"])')
        pad = sprl_mod.MOD_MAX - len(sprl_mod.pack_files(m, [main, ("d.bin", b"")]))
        blob = sprl_mod.pack_files(m, [main, ("d.bin", b"x" * pad)])
        self.assertEqual(len(blob), sprl_mod.MOD_MAX)
        s, log = self.run_sim(blob)
        self.assertIn("mod: data %d" % pad, log)
        self.assertNotIn("stopped", log)

    def test_timer_stale_id(self):
        """A canceled id does not cancel the timer that reuses its slot."""
        s, log = self.run_sim(mod(
            "local a = timer.after(50, function() end)\ntimer.cancel(a)\n"
            'local b = timer.after(100, function() log("B fired") end)\n'
            "timer.cancel(a)\nassert(a ~= b)"))
        self.assertIn("mod: B fired", log)
        self.assertNotIn("stopped", log)

    def test_led_resync_after_cancelled_exit(self):
        """The kit darkens every LED when the exit times out (10 s held); the engine
        rewrites its LEDs once the Track keys are up."""
        both = lambda at, down: [{"at": at, "key": k, "down": down} for k in ("track_1", "track_4")]
        s, _ = self.run_sim(mod("led.set(1, 1)"), both(500, True) + both(12500, False), stop_s=14)
        t1 = leds(s, "track_1")
        self.assertTrue([t for t, d in t1 if d == 0.0 and 11000 < t < 12500], t1)  # cancel
        self.assertTrue([t for t, d in t1 if d == 1.0 and t >= 12500], t1)  # resynced

    # ---- persistence ----

    def test_faulted_mod_not_autostarted(self):
        src = 'led.set(2, 1)\ntimer.after(500, function() error("boom") end)'
        s, log = self.run_sim(mod(src))
        self.assert_stopped(s, log, "boom")
        script = [{"at": 1000, "key": "track_1", "down": True},
                  {"at": 1100, "key": "track_1", "down": False}]
        s, log = self.run_sim(script=script)
        self.assertIn("not autostarting slot 0: it faulted last time", log)
        lit = [t for t, d in leds(s, "track_2") if d == 1.0]
        self.assertTrue(lit and lit[0] >= 1100, lit)  # only once started by hand

    def test_unclean_end_not_autostarted(self):
        """--stop_at ends without the exit hooks, like a WDT reset or a crash would."""
        blob = sprl_mod.pack(os.path.join(EXAMPLES, "blink"))
        self.run_sim(blob)
        s, log = self.run_sim()
        self.assertIn("did not end cleanly: marked faulted", log)
        self.assertEqual(leds(s, "play_1"), [])

    def test_exit_gesture_is_clean(self):
        both = lambda at, down: [{"at": at, "key": k, "down": down} for k in ("track_1", "track_4")]
        blob = sprl_mod.pack(os.path.join(EXAMPLES, "blink"))
        self.run_sim(blob, both(1000, True) + both(2500, False), stop_s=5, expect=EXIT_EXIT)
        s, log = self.run_sim()
        self.assertNotIn("did not end cleanly", log)
        self.assertTrue(leds(s, "play_1"))  # autostarted again

    def test_store(self):
        src = ('local n = (store.get("boots") or 0) + 1\n'
               'store.put("boots", n)\n'
               'assert(store.get("name") == (n > 1 and "piano" or nil))\n'
               'store.put("name", "piano")\n'
               'led.set(n, 1)')
        self.run_sim(mod(src, perms=("led", "store")))
        script = [{"at": 1000, "key": "track_1", "down": True},
                  {"at": 1100, "key": "track_1", "down": False}]
        s, log = self.run_sim(script=script)  # unclean end before: start it by hand
        self.assertTrue([t for t, d in leds(s, "track_2") if d == 1.0 and t >= 1100], log)
        self.assertNotIn("stopped", log)
        # Another mod put into the slot (the installer's MOD_COMMIT does the same) starts
        # with an empty store: a store belongs to its mod's name.
        s, log = self.run_sim(mod(src.replace("piano", "organ"), perms=("led", "store"),
                                  name="other"))  # a new header: autostarts
        self.assertTrue([t for t, d in leds(s, "track_1") if d == 1.0], log)
        self.assertFalse([t for t, d in leds(s, "track_2") if d == 1.0], log)


if __name__ == "__main__":
    unittest.main()
