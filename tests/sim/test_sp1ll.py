# SPDX-License-Identifier: Apache-2.0
"""sp-1ll on sp1-sim: a song made with sprl_song.py, put in emmc.img with sim_put, played
through the SDK eMMC path and the engine, and written by --sprl-audio=wav. Checks the
render against the decoded stems, the exit gate while playing, the fader freeze under a
ladder key, Function power-off and the vol pair restart (stand-in pair level). A 3-song image
(the set list): cue + take all lands each stem's switch on its bar, in the roll order, and
ends sample-exact on the cued song; loop presses at uneven times land on the 1/16 grid. Flavor
macros (Function + fader): the drums default darkens and returns to the dry mix sample-exact;
the vocals default's echo-verb tail outlives the release, then the slot is dry again. A custom
chain (split, crossover, chance) is heard and renders bit-identically twice. The granular mode
(a set's Function + Track) plays its default map: grains, the band bank, crush. With the
audio stream down the engine runs on: stop and the exit still work."""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import wave
import zlib

sys.path.insert(0, os.path.dirname(__file__))
from simlib import Sim, EXIT_EXIT, EXIT_POWEROFF, EXIT_WDT  # noqa: E402

WS = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(WS, "tools"))
import sprl_install as install  # noqa: E402
import sprl_song  # noqa: E402
import sprl_tune  # noqa: E402
from test_debug import pty_of  # noqa: E402

BUILD = os.environ.get("SPRL_SIM_BUILD", os.path.join(os.path.dirname(WS), "build", "sim"))
SP1LL = BUILD + "-sp-1ll/zephyr/zephyr.exe"
BLOCK = 96
SECS = 8


def stems(secs=SECS, song=0):
    """4 stems: distinct saws, quiet enough that the mix never reaches the limiter; right =
    -left / 2 (a mono sum that is not 0: the echo-verb's input)."""
    out = []
    for n in range(4):
        per = 400 + 170 * n + 61 * song
        saw = [(f % per) * 3000 // per - 1500 for f in range(secs * 48000)]
        out.append([x if c == 0 else -x // 2 for x in saw for c in (0, 1)])
    return out


def decoded(song):
    """The song's stems as the device decodes them: [stem][frame][channel]."""
    h = sprl_song.parse_song_header(song[:512])
    res = []
    for s in h["stems"]:
        pcm = []
        for b in range(s["len"]):
            o = 512 * (s["start"] + b)
            pcm += sprl_song.decode_block(song[o:o + 512])
        res.append(pcm)
    return res


def mix(dec, frame, faders=(1, 1, 1, 1)):
    """Master 12/16 (gain 0.5625), fader gain = value^2: the engine's mix below the limiter.
    dec: one song's stems, or per slot (stems, frame offset)."""
    src = dec if isinstance(dec[0], tuple) else [(dec, 0)] * 4
    lr = []
    for c in (0, 1):
        x = sum(src[n][0][n][2 * (frame - src[n][1]) + c] * faders[n] ** 2 for n in range(4))
        v = x * 0.5625 / 32768 * 32767
        lr.append(int(v - 0.5) if v < 0 else int(v + 0.5))
    return lr


def wav(d):
    with wave.open(os.path.join(d, "audio.wav")) as w:
        assert (w.getnchannels(), w.getsampwidth(), w.getframerate()) == (2, 2, 48000)
        raw = w.readframes(w.getnframes())
    return struct.unpack("<%dh" % (len(raw) // 2), raw)


def rms(a, f0, f1):
    seg = a[2 * f0:2 * f1:2]
    return (sum(x * x for x in seg) / max(1, len(seg))) ** 0.5


def key(at, name, down):
    return {"at": at, "key": name, "down": down}


class Sp1llTest(unittest.TestCase):
    song = None

    @classmethod
    def setUpClass(cls):
        cls.song = sprl_song.pack(stems(), title="sim", bpm=120)
        cls.dec = decoded(cls.song)

    def sim(self, script, args=("--sprl-audio=wav",), song=True):
        d = tempfile.mkdtemp(prefix="sprl-sim-")  # short path: socket limit is 100 B
        self.addCleanup(shutil.rmtree, d, True)
        if song:
            sprl_song.sim_put(d, self.song)
        s = Sim(SP1LL, d, list(args)).start(script)
        self.addCleanup(s.stop)
        return s, d

    def stop_and_exit(self, at, pair=True):
        """The stop, then Track1+4 1.5 s: the gate is open. The sim's vol pair decodes (the
        volpair snippet), so the stop is vol+ & vol- held 1.2 s (stop at 1 s; let go before the
        restart's 2 s). With a key routing, or a tuning record on the card (its pair level is
        0: off), pair=False: Function, then Play (+0.1 s) held 1.2 s, as on a unit as it
        ships."""
        stop = [key(at, "vol_up", True), key(at + 20, "vol_down", True),
                key(at + 1200, "vol_up", False), key(at + 1200, "vol_down", False)]
        if not pair:
            stop = [key(at - 100, "fn", True), key(at, "play", True),
                    key(at + 1200, "play", False), key(at + 1200, "fn", False)]
        return stop + [key(at + 1500, "track_1", True),
                       key(at + 1500, "track_4", True), key(at + 3000, "track_1", False),
                       key(at + 3000, "track_4", False)]

    def test_stop_pair(self):
        """Where the vol pair decodes (here) Function + Play held 1.5 s does not stop: the mix
        plays on; vol+ & vol- held 1.2 s stops it (silence), and the exit gate opens."""
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False),
                   key(2000, "fn", True), key(2100, "play", True), key(3600, "play", False),
                   key(3600, "fn", False)]
        s, d = self.sim(script + self.stop_and_exit(5000))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        self.assertGreater(rms(a, 3200 * 48, 4900 * 48), 100.0)  # Function + Play 1 s: plays on
        self.assertEqual(rms(a, 6200 * 48, len(a) // 2 - 10), 0.0)  # the pair at 1 s: stopped

    def test_render_and_exit_gate(self):
        """Play at 1 s renders the 4 stems' mix sample-exact (the frames after the start
        block's fade-in); Track1+4 held 2 s while playing only cuts slots 1 and 4 (the exit is
        gated); stopped, it exits."""
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False),
                   key(2000, "track_1", True), key(2000, "track_4", True),
                   key(4000, "track_1", False), key(4000, "track_4", False)]
        script += self.stop_and_exit(5000)
        s, d = self.sim(script)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        exit_t = s.now()
        self.assertGreater(exit_t, 7500)  # not at 2000 + 1200 (gated while playing)
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2  # first frame with sound
        f0 = k - k % BLOCK + BLOCK  # first block after the fade-in block
        self.assertTrue(950 * 48 <= k <= 1120 * 48, k)
        s0 = k - k % BLOCK  # output frame of song frame 0

        def bad(lo, hi, faders):
            return [f for f in range(lo, hi) if list(a[2 * f:2 * f + 2]) !=
                    mix(self.dec, f - s0, faders)]
        self.assertEqual(bad(f0, f0 + 40000, (1, 1, 1, 1)), [])
        # Track 1 + 4 held from 2 s: cut (momentary) while the exit hold is gated
        self.assertEqual(bad(2200 * 48, 3800 * 48, (0, 1, 1, 0)), [])
        # stopped at ~6 s: silence from then on
        self.assertEqual(rms(a, 6300 * 48, len(a) // 2 - 10), 0.0)

    def test_lofi_per_stem(self):
        """A song with its stems at 48 / 24 / 12 / 24 kHz (header version 2): the device takes
        it and plays each stem's stored frames held 2^sh, sample-exact in the 48 kHz mix (with
        the tape bed of a lo-fi song, header byte 504, taken out; with it the mix has the bed's
        noise on top, quiet and never silent)."""
        sh = [0, 1, 2, 1]
        bed = sprl_song.pack(stems(3), title="lofi", bpm=120, lofi=sh)
        self.assertEqual(bed[504], 1)
        h = bytearray(bed[:512])
        h[504] = 0
        h[508:] = struct.pack("<I", zlib.crc32(bytes(h[:508])))
        song = bytes(h) + bed[512:]
        dec = []
        for n, x in enumerate(decoded(song)):
            dec.append([x[2 * (f >> sh[n]) + c] for f in range(len(x) // 2 << sh[n]) for c in (0, 1)])
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, song)
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script + self.stop_and_exit(3500))
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2
        s0, f0 = k - k % BLOCK, k - k % BLOCK + BLOCK
        self.assertEqual([f for f in range(f0, f0 + 48000) if list(a[2 * f:2 * f + 2]) !=
                          mix(dec, f - s0)], [])
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, bed)
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script + self.stop_and_exit(3500))
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        b = wav(d)
        dif = [b[2 * f] - mix(dec, f - s0)[0] for f in range(f0, f0 + 48000)]
        self.assertTrue(0 < max(abs(x) for x in dif) < 3000, max(abs(x) for x in dif))
        self.assertGreater(sum(1 for x in dif if x), 40000)

    def test_pan(self):
        """Stem 1 stored hard left (header 505): a stereo stem pans as a balance, so its left
        stays sample-exact and its right is silent."""
        song = sprl_song.pack(stems(3), title="pan", bpm=120, pan=[-1, 0, 0, 0])
        dec = decoded(song)
        script = [{"at": 0, "fader": 1, "v": 1.0}, key(1000, "play", True), key(1100, "play", False)]
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, song)
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script + self.stop_and_exit(3500))
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2
        s0, f0 = k - k % BLOCK, k - k % BLOCK + 4 * BLOCK  # past the pan ramp
        self.assertEqual([f for f in range(f0, f0 + 48000) if a[2 * f] != mix(dec, f - s0, (1, 0, 0, 0))[0]], [])
        self.assertEqual(rms(a[1:] + (0,), f0, f0 + 48000), 0.0)

    def test_stream_down(self):
        """The audio stream down while playing (--sp1ll-stall, as after an underrun or a lost
        frame clock): the engine runs on. The stop (the vol pair) stops it during the stall (silence
        once the stream is back), Track1+4 exits; down for good, Track1+4 exits while the
        engine still plays (nothing is heard, so the gate is open)."""
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        script += self.stop_and_exit(2500)  # stop held 2.5-3.7 s, exit hold 4-5.5 s
        s, d = self.sim(script, args=("--sprl-audio=wav", "--sp1ll-stall=2000:3900"))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        self.assertGreater(rms(a, 1300 * 48, 1900 * 48), 300)  # playing
        self.assertEqual(rms(a, 2010 * 48, 3890 * 48), 0.0)  # down
        self.assertEqual(rms(a, 3950 * 48, len(a) // 2 - 10), 0.0)  # back up: stopped
        script = [key(1000, "play", True), key(1100, "play", False),
                  key(3000, "track_1", True), key(3000, "track_4", True),
                  key(4500, "track_1", False), key(4500, "track_4", False)]
        s, _ = self.sim(script, args=("--sprl-audio=wav", "--sp1ll-stall=2000:0"))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        self.assertLess(s.now(), 5000)

    def test_overload_runs_on(self):
        """Renders slower than real time (--sp1ll-slow, from 1.5 s): the stream runs dry again
        and again (as the device's I2S), yet the audio thread gives the other threads time:
        the watchdog stays fed (a feed every ~500 ms) and the keys work. At 4x real time (8 ms a
        2 ms block) nothing resets for 15 s (before the fix: a watchdog reset at 7 s); at 1.25x
        Function + Play (held 2.5 s: fewer blocks a second; the stop with the pair off, which
        a 2.5 s pair hold could not be: the restart is at 2 s) stops and Track1+4 exits."""
        def feeds_ok(s, until):
            feeds = [1500] + [e["t"] for e in s.events if "wdt" in e and 1500 <= e["t"] <= until]
            self.assertLess(max(b - a for a, b in zip(feeds, feeds[1:] + [until])), 1200, feeds)

        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        s, _ = self.sim(script, args=("--sp1ll-slow=1500:60000:8000",))
        self.assertIsNone(s.wait(lambda e: "exit" in e, timeout_sim_ms=15000))
        self.assertGreaterEqual(s.now(), 15000)
        feeds_ok(s, 15000)
        s.stop()
        script += [key(5900, "fn", True), key(6000, "play", True), key(8500, "play", False),
                   key(8500, "fn", False), key(9000, "track_1", True), key(9000, "track_4", True),
                   key(11000, "track_1", False), key(11000, "track_4", False)]
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        sprl_tune.sim_put(d, {})  # a tuning record: its pair level is 0, the stop is Function + Play
        s = Sim(SP1LL, d, ["--sp1ll-slow=1500:60000:2500"]).start(script)
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        feeds_ok(s, s.now() - 100)

    def test_boot_reason(self):
        """The first sp-1ll line after boot names the reset before it, decoded (here the sim's
        RESETREAS: no launcher handoff), so a logger catches a crash's reboot."""
        for hexv, want in (("2", "watchdog"), ("6", "watchdog"), ("8", "lockup"),
                           ("4", "soft reset (exit or fault)"), ("80000004", "fault"), ("1", "reset pin"),
                           ("0", "power on / brownout")):
            s, d = self.sim([], args=("--sprl-resetreas=" + hexv,))
            s.wait(lambda e: e.get("t", 0) >= 300, timeout_sim_ms=300)
            s.stop()
            with open(os.path.join(d, "sim.log"), errors="replace") as f:
                lines = [x for x in f.read().splitlines() if x.startswith("boot reason=")]
            self.assertEqual(len(lines), 1, hexv)
            self.assertTrue(lines[0].startswith("boot reason=%s launcher=" % want), lines[0])

    def test_live_input(self):
        """USB audio in (--sp1ll-live: a host 120 ppm fast opens the stream at 0.5 s): a rwd
        tap cues the live entry, rocker fwd + Track 2 takes it into slot 2 next to the 3
        other stems (it replaces the slot's stem at no more than its cost: no cut needed); with
        the transport stopped only the live slot sounds, through its fader. The host closes the
        stream at 6 s: the slot fades out and waits. Track1+4 exits (stopped). Twice: the
        same samples."""
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1600, "rwd", True),
                   key(1660, "rwd", False),
                   key(2000, "fwd", True), key(2100, "track_2", True),
                   key(2160, "track_2", False), key(2300, "fwd", False),
                   {"at": 4000, "fader": 2, "v": 0.5},
                   key(7000, "track_1", True), key(7000, "track_4", True),
                   key(8500, "track_1", False), key(8500, "track_4", False)]
        runs = []
        for _ in range(2):
            s, d = self.sim(script, args=("--sprl-audio=wav", "--sp1ll-live=500:6000:120"))
            self.assertEqual(s.exit_code(), EXIT_EXIT)
            runs.append(wav(d))
        a = runs[0]
        self.assertEqual(rms(a, 500 * 48, 2000 * 48), 0.0)  # stopped, nothing taken
        full = rms(a, 2600 * 48, 3900 * 48)  # 16384 x 0.5625 / sqrt 2 ~ 6517
        self.assertGreater(full, 6000)
        self.assertLess(full, 7000)
        half = rms(a, 4300 * 48, 5900 * 48)  # fader 2 halfway: ~v^2 (the sim's fader scale)
        self.assertGreater(half / full, 0.2)
        self.assertLess(half / full, 0.4)
        self.assertEqual(rms(a, 6100 * 48, 6900 * 48), 0.0)  # the host stopped
        self.assertEqual(runs[0], runs[1])

    def test_fader_freeze(self):
        """Fader 1 pulled down while Track 3 is held: no change under the key; at the release
        the volume glides to where the fader was left, with no further move (same layer)."""
        script = [{"at": 0, "fader": 1, "v": 1.0}] + [
            {"at": 0, "fader": n, "v": 0.0} for n in (2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False),
                   key(2000, "track_3", True), {"at": 2100, "fader": 1, "v": 0.0},
                   key(2600, "track_3", False)]
        script += self.stop_and_exit(3500)
        s, d = self.sim(script)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        self.assertGreater(rms(a, 2200 * 48, 2550 * 48), 300)  # still at 1.0
        self.assertEqual(rms(a, 2750 * 48, 3450 * 48), 0.0)  # taken within 150 ms, nothing moved

    def test_sag_log(self):
        """One ladder key held alone 300 ms prints a `sag` line: the key, the four raw fader
        readings from before the press and four from under it (the sim's rail does not sag:
        the same). Not for a tap, a key of each ladder together, or a second press within a
        second."""
        script = [{"at": 0, "fader": 1, "v": 1.0}, {"at": 0, "fader": 2, "v": 0.5}] + [
            {"at": 0, "fader": n, "v": 0.0} for n in (3, 4)]
        script += [key(1000, "track_2", True), key(1500, "track_2", False),   # a line
                   key(1600, "track_3", True), key(2000, "track_3", False),   # too soon after it
                   key(2600, "track_4", True), key(2700, "track_4", False),   # a tap
                   key(3000, "track_1", True), key(3000, "vol_down", True),   # two keys
                   key(3500, "track_1", False), key(3500, "vol_down", False),
                   key(4000, "vol_up", True), key(4400, "vol_up", False)]     # a line
        s, d = self.sim(script)
        s.wait(lambda e: e.get("t", 0) >= 5000, timeout_sim_ms=5000)
        s.stop()
        with open(os.path.join(d, "sim.log"), errors="replace") as f:
            lines = [x for x in f.read().splitlines() if x.startswith("sag ")]
        self.assertEqual([x.split()[1] for x in lines], ["key=t2", "key=vol+"], lines)
        for x in lines:
            m = re.fullmatch(r"sag key=\S+ before=(\d+),(\d+),(\d+),(\d+) during=(\d+),(\d+),(\d+),(\d+)", x)
            self.assertIsNotNone(m, x)
            v = [int(g) for g in m.groups()]
            self.assertEqual(v[:4], v[4:], x)
            self.assertTrue(v[0] > v[1] > v[2] and v[0] > 1000 and v[3] < 50, x)

    def test_cut_ride(self):
        """A cut rhythm on Track 3 while fader 1 rides down in steps under the presses: the
        volume is at the fader in every gap (no stall), and never steps up."""
        script = [{"at": 0, "fader": 1, "v": 1.0}] + [
            {"at": 0, "fader": n, "v": 0.0} for n in (2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        for i in range(4):
            t = 2000 + 400 * i
            script += [key(t, "track_3", True), {"at": t + 50, "fader": 1, "v": 0.75 - 0.25 * i},
                       key(t + 150, "track_3", False)]
        script += self.stop_and_exit(4000)
        s, d = self.sim(script)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        lv = [rms(a, 1700 * 48, 1950 * 48)] + [
            rms(a, (2000 + 400 * i + 280) * 48, (2000 + 400 * i + 390) * 48) for i in range(4)]
        for hi, lo in zip(lv, lv[1:]):
            self.assertLess(lo, hi * 0.8, lv)  # each gap quieter than the one before
        self.assertEqual(lv[-1], 0.0, lv)

    def test_poweroff_stopped(self):
        """Function alone 4 s while stopped powers off; held while playing it does not."""
        # held 3.8 s: nothing; then 4 s + held on: powers off once Function is up (the kit
        # waits for the release, no wake edge while it is held)
        s, _ = self.sim([key(500, "fn", True), key(4300, "fn", False), key(4500, "fn", True),
                         key(9000, "fn", False)], song=False)
        self.assertEqual(s.exit_code(), EXIT_POWEROFF)
        self.assertTrue(9000 <= s.now() <= 9500, s.now())
        s, _ = self.sim([key(500, "play", True), key(600, "play", False), key(1000, "fn", True),
                         key(6000, "fn", False)] + self.stop_and_exit(6500), song=False)
        self.assertEqual(s.exit_code(), EXIT_EXIT)

    def test_deadman_layer(self):
        """Function held while playing (from 1000 ms). Alone: the dead-man, WDT exit 30 s +
        ~5 s later. With a Track press under it every 10 s: nothing for 120 s, then the cap. A
        fader ridden under it every 10 s (a real move) does the same; a still fader's noise
        (a count or two of 1023, every second) does not: 30 s."""
        play = [{"at": 0, "fader": 2, "v": 0.5}, key(500, "play", True), key(600, "play", False),
                key(1000, "fn", True)]
        taps = [key(1000 + 10000 * i + d, "track_2", not d) for i in range(1, 14) for d in (0, 100)]
        ride = [{"at": 1000 + 10000 * i, "fader": 2, "v": 0.3 + 0.4 * (i & 1)} for i in range(1, 14)]
        noise = [{"at": 1000 + 1000 * i, "fader": 2, "v": 0.5 + 0.002 * (i & 1)} for i in range(1, 40)]
        for script, base in ((play, 30000), (play + taps, 120000), (play + ride, 120000),
                             (play + noise, 30000)):
            s, _ = self.sim(script, args=(), song=False)
            self.assertEqual(s.exit_code(), EXIT_WDT, base)
            t = [e["t"] for e in s.events if "exit" in e][0]
            self.assertTrue(1000 + base + 4500 <= t <= 1000 + base + 500 + 5000 + 10, (base, t))

    def leds(self, rec, script):
        """LED events [(t, led, pulse)] of 2 s with tuning record rec (None: no record)."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        if rec is not None:
            sprl_tune.sim_put(d, rec)
        s = Sim(SP1LL, d, []).start(script)
        self.addCleanup(s.stop)
        s.wait(lambda e: e.get("t", 0) >= 2000, timeout_sim_ms=2500)
        return [(e["t"], e["led"], e["pulse"]) for e in s.events
                if "led" in e and e["t"] < 2000]

    def test_tuning_record(self):
        """The tuning record is read at boot: a reversed LED map mirrors every LED event; a bad
        record (crc) runs the defaults and double-flashes all 8 LEDs; a clamped field flashes
        too."""
        names = [f"track_{i}" for i in range(1, 5)] + [f"play_{i}" for i in range(1, 5)]
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(500, "play", True), key(600, "play", False), key(1000, "track_2", True),
                   key(1100, "track_2", False)]
        base = self.leds(None, script)
        rev = self.leds({f"led_{i + 1}": 7 - i for i in range(8)}, script)
        mirror = {n: names[7 - i] for i, n in enumerate(names)}
        self.assertTrue(any(p for _, _, p in base))
        self.assertEqual(sorted(rev), sorted((t, mirror[n], p) for t, n, p in base))

        def flash(ev):  # all 8 on in the first 500 ms (the boot nack, before Play)
            on = {n for t, n, p in ev if t < 500 and p > 0}
            return on == set(names)
        self.assertFalse(flash(base))
        good = sprl_tune.pack(sprl_tune.defaults())
        bad = good[:-1] + bytes([good[-1] ^ 1])
        ev = self.leds(bad, script)
        self.assertTrue(flash(ev))
        self.assertEqual([x for x in ev if x[0] >= 500], [x for x in base if x[0] >= 500])
        raw = bytearray(sprl_tune.pack(sprl_tune.defaults()))  # deadband 0: clamped to 1
        i = 4 + 2 * [f[0] for f in sprl_tune.FIELDS].index("deadband")
        raw[i:i + 2] = (0).to_bytes(2, "little")
        raw[-4:] = (zlib.crc32(bytes(raw[:-4])) & 0xFFFFFFFF).to_bytes(4, "little")
        self.assertTrue(flash(self.leds(bytes(raw), script)))

    def test_set_lanes(self):
        """A set record's lane is read at boot: a 1-bar stepped shape on every slot's volume
        (beats 1 and 3 down to half the fader, 2 and 4 full) is heard beat by beat."""
        lane = sprl_song.lane_record("shape", rate=2, depth=-8, bind="vol", slot=4,
                                     points=(255, 0, 255, 0), morph=0)
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        script += self.stop_and_exit(6000)
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        sprl_song.sim_put_set(d, sprl_song.set_record([lane]))
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script)
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2  # song frame 0 = beat 1
        beat = [rms(a, k + b * 24000 + 4800, k + b * 24000 + 19200) for b in range(8)]
        for b in range(0, 8, 2):
            self.assertGreater(beat[b + 1], 3 * beat[b], beat)

    def test_draws_survive(self):
        """Device draws: Function tap, then held, faders draw lane 1's points; the draw is
        saved to the app store once it ends (stopped) and is there after a power cycle (the
        Track LEDs show the same points in the next boot's draw context)."""
        names = [f"track_{i}" for i in range(1, 5)]

        def draw_leds(s):
            s.wait(lambda e: e.get("t", 0) >= 2400, timeout_sim_ms=3000)
            return {n: [p for t, m, p in ((e["t"], e["led"], e["pulse"]) for e in s.events
                                         if "led" in e) if m == n and t < 2000][-1:]
                    for n in names}

        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        enter = [key(500, "fn", True), key(600, "fn", False), key(700, "fn", True)]
        script = [{"at": 0, "fader": n, "v": 0.5} for n in (1, 2, 3, 4)] + enter
        script += [{"at": 1000 + 50 * n, "fader": n, "v": v}
                   for n, v in ((1, 0.2), (2, 0.9), (3, 0.6), (4, 0.0))]
        script += [key(2000, "fn", False), key(2600, "track_1", True),
                   key(2600, "track_4", True), key(4200, "track_1", False),
                   key(4200, "track_4", False)]
        s = Sim(SP1LL, d, []).start(script)
        first = draw_leds(s)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        s.stop()
        w = sprl_tune.SimWindow(d)
        rec = sprl_tune.record(w.rd())
        w.close()
        self.assertEqual((len(rec), rec[8:12]), (56, b"SLD1"))
        self.assertEqual(sprl_tune.load(rec)[0], sprl_tune.NONE)  # no tuning part: 0 fields
        s = Sim(SP1LL, d, []).start(enter + [key(2000, "fn", False)])
        self.addCleanup(s.stop)
        again = draw_leds(s)
        self.assertTrue(all(first[n] for n in names), first)
        self.assertEqual(again, first)
        self.assertNotEqual(first["track_1"], first["track_2"])
        s.stop()
        # a new set goes up: the old draws are not loaded, and the store drops them
        sprl_song.sim_put_set(d, sprl_song.set_record(threshold=13))
        s = Sim(SP1LL, d, []).start([key(1000, "track_1", True), key(1000, "track_4", True),
                                     key(2600, "track_1", False), key(2600, "track_4", False)])
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        s.stop()
        w = sprl_tune.SimWindow(d)
        rec = sprl_tune.record(w.rd())
        w.close()
        self.assertEqual(rec[8:12], b"SLD1")
        self.assertEqual(rec[12:16], sprl_song.set_record(threshold=13)[508:512])  # its crc
        self.assertEqual(rec[8 + 8 + 6], 0)  # nothing drawn

    def test_draw_while_playing(self):
        """A lane drawn while playing: the audio runs on sample-exact through the draw and after
        it (no underrun: the store is not written while playing); the draw is saved once
        stopped and is in the app store after the exit."""
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False),
                   key(1500, "fn", True), key(1600, "fn", False), key(1700, "fn", True)]
        script += [{"at": 1900 + 50 * n, "fader": n, "v": v}
                   for n, v in ((1, 0.2), (2, 0.9), (3, 0.6), (4, 0.3))]
        script += [key(2400, "fn", False)]
        script += [{"at": 2600 + 10 * n, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += self.stop_and_exit(5000)
        s, d = self.sim(script)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        s.stop()
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2
        s0 = k - k % BLOCK
        # the faders mean the lane points in the draw: the volumes hold at 1.0 throughout
        bad = [f for f in range(s0 + BLOCK, 4800 * 48) if list(a[2 * f:2 * f + 2]) !=
               mix(self.dec, f - s0)]
        self.assertEqual(bad[:3], [])
        w = sprl_tune.SimWindow(d)
        rec = sprl_tune.record(w.rd())
        w.close()
        self.assertEqual(rec[8:12], b"SLD1")
        self.assertEqual(rec[8 + 8 + 6], 1)  # lane 1 drawn
        p = list(rec[16:20])  # the 4 points, as drawn: 0.2, 0.9, 0.6, 0.3
        self.assertTrue(p[1] > p[2] > p[3] > p[0] > 0, p)

    def test_restart_pair(self):
        """vol+ & vol- held 2 s (while playing) restarts: exit, handoff cleared."""
        s, d = self.sim([{"at": 0, "fader": 1, "v": 1.0}, key(500, "play", True),
                         key(600, "play", False), key(1000, "vol_up", True),
                         key(1020, "vol_down", True), key(3200, "vol_up", False),
                         key(3200, "vol_down", False)])
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        self.assertTrue(3200 <= s.now() <= 3400, s.now())
        with open(os.path.join(d, "handoff.bin"), "rb") as f:
            self.assertEqual(f.read()[:64], bytes(64))

    def routed(self, routing, script):
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        sprl_song.sim_put_set(d, sprl_song.set_record(settings={"key_routing": routing}))
        s = Sim(SP1LL, d, []).start(script)
        self.addCleanup(s.stop)
        return s, d

    def test_restart_routed(self):
        """Key routing (a dead vol key): Track 2 + Track 3 + the live vol key held 2 s while
        playing restarts (handoff cleared); the vol pair no longer does (the dead key is
        ignored), nor the combination under Function, nor one let go before 2 s: those runs
        end only at the stop and exit after them."""
        start = [{"at": 0, "fader": 1, "v": 1.0}, key(500, "play", True), key(600, "play", False)]
        for routing, live, dead in (("vol+ out", "vol_down", "vol_up"), ("vol- out", "vol_up", "vol_down")):
            with self.subTest(routing=routing):
                s, d = self.routed(routing, start + [
                    key(1000, "track_2", True), key(1000, "track_3", True), key(1050, live, True),
                    key(3300, live, False), key(3300, "track_2", False), key(3300, "track_3", False)])
                self.assertEqual(s.exit_code(), EXIT_EXIT)
                self.assertTrue(3300 <= s.now() <= 3500, s.now())
                with open(os.path.join(d, "handoff.bin"), "rb") as f:
                    self.assertEqual(f.read()[:64], bytes(64))
                held = [  # the pair (dead key ignored); under Function; let go at 1.5 s
                    key(1000, dead, True), key(1020, live, True), key(3200, dead, False),
                    key(3200, live, False),
                    key(3500, "fn", True), key(3600, "track_2", True), key(3600, "track_3", True),
                    key(3650, live, True), key(6000, live, False), key(6000, "track_2", False),
                    key(6000, "track_3", False), key(6000, "fn", False),
                    key(6500, "track_2", True), key(6500, "track_3", True), key(6550, live, True),
                    key(8000, live, False), key(8000, "track_2", False), key(8000, "track_3", False)]
                s, d = self.routed(routing, start + held + self.stop_and_exit(9000, pair=False))
                self.assertEqual(s.exit_code(), EXIT_EXIT)
                self.assertTrue(s.now() >= 10500, s.now())

    def test_fn_rwd_held(self):
        """Function + rwd held 2.5 s (a hot cue set): with the set's brake option the mix brakes
        to silence and comes back at the release; without it (the default) the mix plays on."""
        script = [{"at": 0, "fader": 1, "v": 1.0}, key(500, "play", True), key(600, "play", False),
                  key(2000, "fn", True), key(2100, "rwd", True), key(4600, "rwd", False),
                  key(4700, "fn", False)]
        for opt, braked in (("brake", True), (None, False)):
            with self.subTest(fn_brake=opt):
                d = tempfile.mkdtemp(prefix="sprl-sim-")
                self.addCleanup(shutil.rmtree, d, True)
                sprl_song.sim_put(d, self.song)
                st = {"pads": "hot cues"}
                if opt:
                    st["fn_brake"] = opt
                sprl_song.sim_put_set(d, sprl_song.set_record(settings=st))
                s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script + self.stop_and_exit(7000))
                self.addCleanup(s.stop)
                self.assertEqual(s.exit_code(), EXIT_EXIT)
                a = wav(d)
                self.assertGreater(rms(a, 1000 * 48, 1900 * 48), 100.0)
                held = rms(a, 4000 * 48, 4500 * 48)
                if braked:
                    self.assertLess(held, 1.0)
                else:
                    self.assertGreater(held, 100.0)
                self.assertGreater(rms(a, 5600 * 48, 6800 * 48), 100.0)  # back, or never gone

    def solo(self, n, script, end):
        """Slot n alone at full, playing from 1 s, stopped and exited at end; returns the
        render and the frame of song frame 0."""
        faders = (1, 0, 0, 0) if n == 1 else (0, 0, 0, 1)
        s, d = self.sim([{"at": 0, "fader": i + 1, "v": float(faders[i])} for i in range(4)] +
                        [key(1000, "play", True), key(1100, "play", False)] + script +
                        self.stop_and_exit(end))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2
        return a, k - k % BLOCK, faders

    def test_flavor_macro_drums(self):
        """Function + fader 1 (the drums role default): darker (its low-pass) while up; it
        stays after Function; back at the bottom the slot is the dry mix again, sample-exact."""
        a, s0, fd = self.solo(1, [key(2000, "fn", True), {"at": 2100, "fader": 1, "v": 0.6},
                                  key(2500, "fn", False), key(3500, "fn", True),
                                  {"at": 3600, "fader": 1, "v": 0.0}, key(3800, "fn", False)],
                              6500)

        def bright(f0, f1):  # first-difference RMS over RMS: high-frequency share
            seg = a[2 * f0:2 * f1:2]
            dif = [seg[i] - seg[i - 1] for i in range(1, len(seg))]
            return (sum(x * x for x in dif) / len(dif)) ** 0.5 / max(1.0, rms(a, f0, f1))
        dry, wet = bright(1300 * 48, 1900 * 48), bright(2700 * 48, 3400 * 48)
        self.assertLess(wet, 0.5 * dry, (dry, wet))
        self.assertGreater(rms(a, 2700 * 48, 3400 * 48), 0.2 * rms(a, 1300 * 48, 1900 * 48))
        bad = [f for f in range(4200 * 48, 6000 * 48)
               if list(a[2 * f:2 * f + 2]) != mix(self.dec, f - s0, fd)]
        self.assertEqual(bad, [])

    def test_flavor_macro_vocals(self):
        """Function + fader 4 up (vocals: send to the echo-verb on the bus): it latches (0.17.0: no
        spring back), so the echo-verb keeps going after Function is let go; Function again and the
        fader to the bottom lets it go: a tail that outlives it; once it dies the bus idles and
        the slot is the dry mix again, sample-exact. Slots 1-3 (faders down) are cut first: with
        four stems rendering and reading, the CPU cap has no room for the echo-verb."""
        cuts = [key(1200 + 60 * i + d, "track_%d" % (i + 1), not d)
                for i in range(3) for d in (0, 30)]
        a, s0, fd = self.solo(4, cuts + [key(1500, "fn", True), {"at": 1600, "fader": 4, "v": 0.85},
                                         key(2500, "fn", False), key(3500, "fn", True),
                                         {"at": 3600, "fader": 4, "v": 0.0}, key(3800, "fn", False)],
                              9300)

        def diff(f0, f1):
            return sum(1 for f in range(f0, f1) if list(a[2 * f:2 * f + 2]) !=
                       mix(self.dec, f - s0, fd))
        self.assertEqual(diff(1200 * 48, 1500 * 48), 0)  # dry before
        self.assertGreater(diff(2000 * 48, 2400 * 48), 15000)  # the echo-verb while up
        self.assertGreater(diff(2700 * 48, 3400 * 48), 15000)  # latched after Function
        self.assertGreater(diff(3700 * 48, 4000 * 48), 5000)  # its tail after the let-go
        self.assertEqual(diff(7000 * 48, 8500 * 48), 0)  # tail gone: dry, bit for bit


class Sp1llChainTest(unittest.TestCase):
    """A song whose drums stem carries a custom chain: filter (resting low-pass) > color, an
    LR4 split after the filter at blend 160, an echo-verb at the end of the dirty path;
    every node on at start, so it plays from the first block. Its stems 2-4 keep the default chain (dry)."""
    CHAIN = dict(nodes=[dict(type="filter", on=True, params=[40, 0, 0, 128, 0, 133, 0, 0, 255]),
                        dict(type="color", on=True, params=[160, 40, 0, 255, 0, 0, 0, 0, 255]),
                        dict(type="empty"),
                        dict(type="space", on=True, grid=3,
                             params=[170, 149, 128, 64, 0, 0, 160, 30, 200])],
                 split=1, crossover="lr4", freq=86, blend=160)

    @classmethod
    def setUpClass(cls):
        cls.song = sprl_song.pack(stems(), bpm=120, chains=[cls.CHAIN])
        cls.dec = decoded(cls.song)

    def render(self):
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        script = [{"at": 0, "fader": n, "v": 1.0 if n == 1 else 0.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        script += Sp1llTest.stop_and_exit(self, 5000)
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script)
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        return wav(d)

    def test_custom_chain(self):
        """The chain is heard (unlike the dry stem, not silent, not clipping) and two runs are
        bit-identical."""
        a, b = self.render(), self.render()
        self.assertEqual(a, b)
        k = next(i for i, x in enumerate(a) if x) // 2
        s0 = k - k % BLOCK
        seg = range(1500 * 48, 4500 * 48)
        dry = [mix(self.dec, f - s0, (1, 0, 0, 0))[0] for f in seg]
        wet = [a[2 * f] for f in seg]
        self.assertGreater(sum(1 for x, y in zip(dry, wet) if x != y), 0.9 * len(seg))
        self.assertGreater(rms(a, 1500 * 48, 4500 * 48), 100)
        self.assertTrue(all(abs(x) < 32767 for x in wet))


class Sp1llGrainTest(unittest.TestCase):
    """The granular mode (a set whose Function + Track is granular) with the default map: under
    Function fader 2 raises the grains on the master, fader 4 the band bank's ring, Track 3 held
    is crush; fader 2 back down lets the grains go. The song is untouched before the first
    move, the grains are heard while they are up, and two runs are bit-identical."""

    def render(self, jam=True):
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, sprl_song.pack(stems(), bpm=120))
        sprl_song.sim_put_set(d, sprl_song.set_record(settings={"pads": "granular"}))
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        if jam:
            script += [key(2600, "fn", True), {"at": 2800, "fader": 2, "v": 0.9},
                       {"at": 2900, "fader": 2, "v": 0.8}, {"at": 3300, "fader": 4, "v": 0.5},
                       {"at": 3400, "fader": 4, "v": 0.9}, key(3900, "track_3", True),
                       key(4400, "track_3", False), {"at": 5000, "fader": 2, "v": 0.0},
                       key(5400, "fn", False)]
        script += Sp1llTest.stop_and_exit(self, 6500)
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script)
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        return wav(d)

    def test_grains(self):
        a, b, ref = self.render(), self.render(), self.render(jam=False)
        self.assertEqual(a, b)
        k = next(i for i, x in enumerate(ref) if x) // 2  # the song's first frame
        f = next(i for i, (x, y) in enumerate(zip(a, ref)) if x != y) // 2
        self.assertTrue(1500 * 48 < f - k < 2300 * 48, (k, f))  # the first fader move, 1.8 s in
        seg = range(2 * (k + 2200 * 48), 2 * (k + 3800 * 48))
        self.assertGreater(sum(1 for i in seg if a[i] != ref[i]), 0.9 * len(seg))
        self.assertTrue(all(abs(x) < 32767 for x in a))
        self.assertGreater(rms(a, k + 2200 * 48, k + 3800 * 48), 100)

    def latch(self, gap):
        """Two Function taps of 400 ms, gap ms apart, through the app's key path, the four
        faders 2 and 3 moving two counts all the while (a hand resting on them: the scan's
        noise); then, nothing held, fader 2 is ridden."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, sprl_song.pack(stems(), bpm=120))
        sprl_song.sim_put_set(d, sprl_song.set_record(settings={"pads": "granular"}))
        script = [{"at": 0, "fader": n, "v": 0.5} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        script += [{"at": 2500 + 240 * i, "fader": n, "v": 0.5 + 0.002 * ((i + n) & 1)}
                   for i in range(6) for n in (2, 3)]  # (the bridge holds 32 lines that wait)
        script += [key(2600, "fn", True), key(3000, "fn", False),
                   key(3000 + gap, "fn", True), key(3400 + gap, "fn", False)]
        script += [{"at": 4700, "fader": 2, "v": 0.8}, {"at": 4800, "fader": 2, "v": 0.9}]
        script.sort(key=lambda e: e["at"])  # (stable: the sim plays the script in order)
        script += Sp1llTest.stop_and_exit(self, 6500)
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script)
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        return wav(d)

    def test_latch_slow_hand(self):
        """400 ms apart the taps latch the layer: fader 2 brings the grains in with no key
        held. 900 ms apart they are two taps: fader 2 is stem 2's volume, no grains."""
        a, b, c = self.latch(400), self.latch(400), self.latch(900)
        self.assertEqual(a, b)
        k = next(i for i, x in enumerate(c) if x) // 2
        seg = range(2 * (k + 4000 * 48), 2 * (k + 5200 * 48))  # after the ride at 4.7 s
        self.assertGreater(sum(1 for i in seg if a[i] != c[i]), 0.9 * len(seg))
        self.assertEqual(a[:2 * (k + 1400 * 48)], c[:2 * (k + 1400 * 48)])  # the same until the taps


class Sp1llChordTest(unittest.TestCase):
    """The stem harmonizer chord on a song with a note track (vocals: A, confident, for 3 s,
    then no note): a jam of Function holds with degrees, a pair, strums, a rocker hold,
    bends on fader 3, color on fader 4 and vol- quality. Heard over the silent slots, and two
    runs are bit-identical (every input an event, the sound seeded)."""

    @classmethod
    def setUpClass(cls):
        voc = [sprl_song.note_entry(9, 7)] * 48 + [sprl_song.note_entry(None)] * 200
        cls.song = sprl_song.pack(stems(), bpm=120, key=0,
                                  chord=sprl_song.chord_field("harmonizer", {6: 12}),
                                  notes=[None, None, None, voc])

    def render(self, jam=True):
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        script = [{"at": 0, "fader": n, "v": 0.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        if jam:
            script += [key(1500, "fn", True), key(1600, "track_1", True),
                       key(1620, "track_2", True), key(2200, "track_1", False),
                       key(2200, "track_2", False), key(2400, "track_4", True),
                       key(2500, "fwd", True), key(2560, "fwd", False),
                       {"at": 2700, "fader": 3, "v": 0.9}, {"at": 2900, "fader": 4, "v": 0.8},
                       key(3000, "vol_down", True), key(3080, "vol_down", False),
                       key(3300, "rwd", True), {"at": 3500, "fader": 3, "v": 0.2},
                       key(4200, "rwd", False), key(4200, "track_4", False),
                       key(4400, "fn", False)]
        script += Sp1llTest.stop_and_exit(self, 6000)
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script)
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        return wav(d)

    def test_chord_jam(self):
        a, b, quiet = self.render(), self.render(), self.render(jam=False)
        self.assertEqual(a, b)
        self.assertLess(rms(quiet, 1600 * 48, 4400 * 48), 1)  # the slots are silent
        self.assertGreater(rms(a, 1700 * 48, 4400 * 48), 30)  # the copies of the vocals
        self.assertTrue(all(abs(x) < 32767 for x in a))


class Sp1llSetTest(unittest.TestCase):
    """Three songs in the catalog: the set list. Songs 0 and 1 at 120 BPM (song 1 rolls
    vocals, other, bass, drums), song 2 at 100."""

    @classmethod
    def setUpClass(cls):
        cls.songs = [sprl_song.pack(stems(12, 0), bpm=120),
                     sprl_song.pack(stems(12, 1), bpm=120, roll=0x1B),
                     sprl_song.pack(stems(12, 2), bpm=100)]
        cls.decs = [decoded(x) for x in cls.songs]

    def sim(self, script):
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        for x in self.songs:
            sprl_song.sim_put(d, x)
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script)
        self.addCleanup(s.stop)
        return s, d

    def test_take_all(self):
        """a fwd tap cues song 1; fwd + Play takes all: one stem per bar from the next
        bar, vocals first; each crossfade starts on its bar (the frames before it are the old
        mix exactly); after the last one the output is song 1 sample-exact."""
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False),
                   key(1500, "fwd", True), key(1600, "fwd", False),
                   key(2000, "fwd", True), key(2100, "play", True), key(2150, "play", False),
                   key(2400, "fwd", False)]
        s, d = self.sim(script + Sp1llTest.stop_and_exit(self, 12500))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2
        s0 = k - k % BLOCK  # output frame of song frame 0 (and of the master bar 0)
        A, B = self.decs[0], self.decs[1]
        b1 = s0 + 96000  # the press is in bar 1 (M ~ 48000): the roll starts on bar 2
        src = [(A, s0)] * 4

        def first_bad(lo, hi, srcs):
            return next((f for f in range(lo, hi) if list(a[2 * f:2 * f + 2]) !=
                         mix(srcs, f)), None)
        for i, slot in enumerate((3, 2, 1, 0)):  # vocals, other, bass, drums
            bar = b1 + 96000 * i
            if i:  # the previous switch is done: settled mix up to this bar
                self.assertIsNone(first_bad(bar - 60000, bar, src), (i, slot))
            f = first_bad(bar - 2000, bar + 2000, src)
            self.assertIsNotNone(f, (i, slot))
            self.assertTrue(bar <= f < bar + 48, (i, slot, f - bar))  # starts on the bar
            src = src[:slot] + [(B, b1)] + src[slot + 1:]
        self.assertIsNone(first_bad(b1 + 3 * 96000 + 24000 + BLOCK, s0 + 11 * 48000, src))

    def test_scene_recall(self):
        """A set record with 16 scenes and 8 shapes (sim_put_set): the set list is song 0, a
        separator, the scenes. a fwd tap cues scene 1 (the separator stepped over); fwd +
        Play takes it: the slots roll to it one a bar from the next bar (the frames before it
        are the old mix exactly), to song 1, stems as the scene says (slot n: stem 3 - n); after
        the last 1-beat crossfade the output is that sample-exact (no volume moved)."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        es = [sprl_song.sim_put(d, x) for x in self.songs]
        ref = lambda e: dict(uid=e["uid"], start=e["start"], len=e["len"])  # noqa: E731
        scenes = []
        for k in range(16):
            e = es[1] if k == 0 else es[k % 3]
            slots = [dict(ref(e), stem=3 - n if k == 0 else (k + n) % 4) for n in range(4)]
            lanes = [None] * 4
            lanes[k % 4] = sprl_song.lane_record("shape", rate=k % 8, depth=0, points=(k, 1, 2, 3))
            scenes.append(sprl_song.scene_record(slots, lanes=lanes))
        shapes = [sprl_song.shape_record((i, 2 * i, 3 * i, 4 * i), 32 * i, i) for i in range(8)]
        items = [sprl_song.set_item("song", **ref(es[0])), sprl_song.set_item("none")]
        items += [sprl_song.set_item("scene", scene=k) for k in range(16)]
        sprl_song.sim_put_set(d, sprl_song.set_record(shapes=shapes, items=items, scenes=scenes))
        # 4 sources at once = 8 voices for the crossfade beat: a card rate that holds them
        # (the sim's reads take no time, so no rate is measured over the seed)
        sprl_tune.sim_put(d, {"read_seed": 2000})
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False),
                   key(1500, "fwd", True), key(1600, "fwd", False),
                   key(2000, "fwd", True), key(2100, "play", True), key(2150, "play", False),
                   key(2400, "fwd", False)]
        s = Sim(SP1LL, d, ["--sprl-audio=wav"]).start(script + Sp1llTest.stop_and_exit(self, 11000, pair=False))
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2
        s0 = k - k % BLOCK
        A, B = self.decs[0], self.decs[1]
        b1 = s0 + 96000  # the press is in bar 1: the scene lands on bar 2
        old = [(A, s0)] * 4
        new = [([B[3 - n] if m == n else B[m] for m in range(4)], b1) for n in range(4)]

        def first_bad(lo, hi, srcs):
            return next((f for f in range(lo, hi) if list(a[2 * f:2 * f + 2]) !=
                         mix(srcs, f)), None)
        self.assertIsNone(first_bad(s0 + BLOCK, b1, old))
        f = first_bad(b1, b1 + 2000, old)
        self.assertTrue(f is not None and f < b1 + 48, f)
        end = b1 + 3 * 96000  # one slot a bar: the last joins on bar 5
        self.assertIsNone(first_bad(end + 24000 + BLOCK, end + 96000, new))

    def test_loop_grid(self):
        """Play held 1.3 s at uneven times: each loop starts on a 1/16 point (6000 frames
        at 120 BPM), the one before the press when within 30 ms, else the next."""
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)]
        presses = [1837, 3913, 6071]
        for t in presses:
            script += [key(t, "play", True), key(t + 1300, "play", False)]
        s, d = self.sim(script + Sp1llTest.stop_and_exit(self, 8000))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        a = wav(d)
        k = next(i for i, x in enumerate(a) if x) // 2
        s0 = k - k % BLOCK
        A = self.decs[0]
        def at(f, off):  # output frame f plays song frame f - s0 - off
            return list(a[2 * f:2 * f + 2]) == mix(A, f - s0 - off)

        jumps, off, f = [], 0, s0 + BLOCK
        while f < s0 + 6 * 48000:  # every place the song position jumps
            if at(f, off):
                f += 1
                continue
            cand = [off + n * 1500 for n in (1, 2, 4, 8, 16, 32, 64)]  # a wrap: + its length
            new = next((c for c in cand + list(range(-200000, 200001))
                        if all(at(g, c) for g in range(f, f + 64))), None)
            if new is None:  # a release's short fade: not one position
                f += BLOCK
                continue
            jumps.append((f - s0, f - s0 - new, new - off))  # (output, song frame, size)
            off = new
        for t in presses:
            p = (t - 1000) * 48  # about the press, output frames from the start
            loop = [j for j in jumps if j[0] > p and j[2] > 0][0]  # the first wrap back
            la = loop[1]
            self.assertEqual(la % 6000, 0, (t, jumps))  # the loop start: a 1/16 point
            self.assertTrue(abs(la - (p - (loop[0] - loop[1]) + loop[2])) < 9000, (t, jumps))


class JamTest(unittest.TestCase):
    """Jams (CONTRACTS §12.5): a pool the studio made (sim_put_pool), formatted on boot."""

    @classmethod
    def setUpClass(cls):
        cls.song = sprl_song.pack(stems(12, 0), bpm=120)

    def card(self):
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        sprl_song.sim_put_pool(d, 512)
        return d

    def run_sim(self, d, script, exit_at, args=(), pair=True):
        s = Sim(SP1LL, d, ["--sprl-audio=wav", *args]).start(script + Sp1llTest.stop_and_exit(self, exit_at, pair))
        self.addCleanup(s.stop)
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        with open(os.path.join(d, "sim.log"), errors="replace") as f:
            return f.read()

    @staticmethod
    def tap(at):  # Function + Play tap: record / stop
        return [key(at, "fn", True), key(at + 50, "play", True), key(at + 100, "play", False),
                key(at + 150, "fn", False)]

    @staticmethod
    def gestures(t0):  # fader rides and track taps while recording (the bridge holds 32 inputs)
        out = [{"at": t0 + 400 * i, "fader": 1 + i % 4, "v": 0.3 + 0.1 * i} for i in range(6)]
        return out + [key(t0 + 500, "track_2", True), key(t0 + 620, "track_2", False),
                      key(t0 + 1900, "track_3", True), key(t0 + 2000, "track_3", False)]

    def record(self, stop=9000):
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)] + self.tap(1300)
        script += self.gestures(4200)
        return script + (self.tap(stop) if stop else [])

    def test_record_replay(self):
        """Record a jam (Function + Play taps, faders and track keys between); it is saved and
        listed; taking it (a fwd tap cues it, fwd + Play) twice gives bit-identical
        output, every checkpoint matching; recording costs no underrun."""
        d = self.card()
        log = self.run_sim(d, self.record(), 10500)
        self.assertRegex(log, r"jam 1 saved: \d+ blocks, \d+ ms, lost 0 \(ring 0\), underruns 0, rc=0")
        _, jams = sprl_song.sim_jams(d)
        self.assertEqual([(j["id"], j["flags"], j["name"]) for j in jams], [(1, 0, "jam 001")])
        self.assertGreater(jams[0]["dur"], 2500)  # 5 s+ of 2 ms blocks
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        outs = []
        for _ in range(2):
            e = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, e, True)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 13000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            n = int(m[0].split()[2])
            self.assertGreaterEqual(n, 5, m)
            self.assertIn(", 0 bad", m[0])
            self.assertIn("snaps 0, late 0, underruns 0", m[0])
            outs.append(wav(e))
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])

    def test_replay_loops(self):
        """A replayed jam loops: taken at 2 s (a take of about 8 s), it still plays at 24 s; the
        Function + Play tap stops it (silence, one replay line, no underrun). (The other jam
        tests end a looping replay with the vol pair's stop, then exit.)"""
        d = self.card()
        self.run_sim(d, self.record(), 10500)
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        log = self.run_sim(d, take + self.tap(26000), 28000)
        m = [x for x in log.splitlines() if x.startswith("jam replay:")]
        self.assertEqual(len(m), 1, log[-2000:])
        self.assertIn(", 0 bad", m[0])
        self.assertIn("underruns 0", m[0])
        a = wav(d)
        self.assertGreater(rms(a, 22 * 48000, 25 * 48000), 100)
        self.assertEqual(rms(a, 27 * 48000, 28 * 48000), 0)

    def test_pad_modes_replay(self):
        """A jam recorded in hot-cue mode (Function + Track 1 jumps to beat 16 on the next
        beat), the set then switched to chords: the replay keeps the recorded mode (its start
        state) and matches every checkpoint, twice bit-identical."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, sprl_song.pack(stems(12, 0), bpm=120, hot_cues=[16]))
        sprl_song.sim_put_pool(d, 512)
        sprl_song.sim_put_set(d, sprl_song.set_record(settings={"pads": "hot cues"}))
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)] + self.tap(1300)
        script += [key(4000, "fn", True), key(4100, "track_1", True), key(4300, "track_1", False),
                   key(4400, "fn", False)]
        log = self.run_sim(d, script + self.tap(7000), 9500)
        # the jump reads ahead from the press (the cue's first blocks), the rest of the ring
        # after it: the sim's read model leaves a short gap (README, hot cues), a stem or two
        # more often on a 1/16 than it did on the beat (less time to read ahead)
        self.assertRegex(log, r"jam 1 saved: .*lost 0 .*underruns [0-5], rc=0")
        sprl_song.sim_put_set(d, sprl_song.set_record(settings={"pads": "chords"}))
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        outs = []
        for _ in range(2):
            e = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, e, True)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 11000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            self.assertIn(", 0 bad", m[0])
            outs.append(wav(e))
        self.assertEqual(outs[0], outs[1])

    def test_snap_dial_replay(self):
        """A set with loose snap, a 66 % swing and hot-cue pads: a jam with two cue presses (the
        jumps land on the snap grid or at the press) and a loop replays from the same set with
        every checkpoint and snap offset matching, twice bit-identical."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, sprl_song.pack(stems(12, 0), bpm=120, hot_cues=[16, 8]))
        sprl_song.sim_put_pool(d, 512)
        sprl_song.sim_put_set(d, sprl_song.set_record(
            settings={"pads": "hot cues", "snap": "loose", "swing": "66%"}))
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)] + self.tap(1300)
        script += [key(4000, "fn", True), key(4100, "track_1", True), key(4300, "track_1", False),
                   key(4777, "track_2", True), key(4900, "track_2", False), key(5000, "fn", False),
                   key(5333, "play", True), key(5400, "play", False),
                   key(6000, "play", True), key(6100, "play", False)]
        log = self.run_sim(d, script + self.tap(7000), 9500)
        self.assertRegex(log, r"jam 1 saved: .*lost 0 .*underruns ([0-9]|10), rc=0")  # two jumps
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        outs = []
        for _ in range(2):
            e = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, e, True)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 11000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            self.assertIn(", 0 bad", m[0])
            self.assertIn("snaps 0, late 0", m[0])
            outs.append(wav(e))
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])

    def test_punch_pads_replay(self):
        """A set saved with the 0.20.0 name "fx throws" plays punch pads: a jam that sets macro
        4's depth under Function, punches it out and back, then punches slots 1 and 2 in
        together replays with every checkpoint matching, twice bit-identical."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, sprl_song.pack(stems(12, 0), bpm=120))
        sprl_song.sim_put_pool(d, 512)
        rec = sprl_song.set_record(settings={"pads": "fx throws"})
        self.assertEqual(rec[164], 1 + sprl_song.PAD_MODES.index("punch pads"))
        sprl_song.sim_put_set(d, rec)
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)] + self.tap(1300)
        script += [key(3000, "fn", True), {"at": 3100, "fader": 4, "v": 0.7}, key(3600, "fn", False),
                   key(4000, "fn", True), key(4100, "track_4", True), key(4400, "track_4", False),
                   key(4600, "track_1", True), key(4650, "track_2", True),
                   key(4900, "track_1", False), key(4950, "track_2", False), key(5000, "fn", False)]
        log = self.run_sim(d, script + self.tap(7000), 9500)
        self.assertRegex(log, r"jam 1 saved: .*lost 0 .*rc=0")
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        outs = []
        for _ in range(2):
            e = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, e, True)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 11000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            self.assertIn(", 0 bad", m[0])
            outs.append(wav(e))
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])

    def test_snap_back_replay(self):
        """A jam with a snap-back hold (Function + Play tapped, Function kept down 2 s: a cut,
        a volume and a loop inside it, all back at the release) replays with every checkpoint
        matching, twice bit-identical; the mix after the hold is the mix before it."""
        d = self.card()
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)] + self.tap(1300)
        script += [key(3000, "fn", True), key(3050, "play", True), key(3100, "play", False),
                   key(3700, "track_2", True), key(3800, "track_2", False),  # the hold: from 3500
                   {"at": 3900, "fader": 1, "v": 0.2},
                   key(4000, "play", True), key(4100, "play", False), key(5000, "fn", False)]
        log = self.run_sim(d, script + self.tap(7000), 9500)
        self.assertRegex(log, r"jam 1 saved: .*lost 0 .*underruns 0, rc=0")
        a = wav(d)
        before, inside, after = (rms(a, t * 48, (t + 500) * 48) for t in (2400, 4300, 5300))
        self.assertLess(inside, 0.8 * before, (before, inside, after))  # a slot cut, one down
        self.assertLess(abs(after - before), 0.1 * before, (before, inside, after))  # all back
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        outs = []
        for _ in range(2):
            e = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, e, True)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 11000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            self.assertIn(", 0 bad", m[0])
            outs.append(wav(e))
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])

    def test_gesture_loop_replay(self):
        """A jam with a gesture loop (fwd held + Function: a take over the bar from 5 s with a
        momentary cut of slot 2 in it, closed on the bar line at 7 s) plays the cut again in
        each pass with no hand on it, and replays with every checkpoint matching, twice
        bit-identical."""
        d = self.card()
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)] + self.tap(1300)
        for at in (3300, 6300):  # the take's key, twice
            script += [key(at, "fwd", True), key(at + 100, "fn", True), key(at + 150, "fn", False),
                       key(at + 250, "fwd", False)]
        script += [key(5500, "track_2", True), key(6000, "track_2", False)]
        log = self.run_sim(d, script + self.tap(11500), 13500)
        self.assertRegex(log, r"jam 1 saved: .*lost 0 .*underruns 0, rc=0")
        a = wav(d)
        hand, cut1, open1, cut2, open2 = (rms(a, t * 48, (t + 300) * 48) for t in (5650, 7650, 8400, 9650, 10400))
        for cut in (hand, cut1, cut2):
            self.assertLess(cut, 0.9 * open1, (hand, cut1, open1, cut2, open2))
        self.assertLess(abs(open2 - open1), 0.1 * open1, (open1, open2))
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        outs = []
        for _ in range(2):
            e = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, e, True)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 15000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            self.assertIn(", 0 bad", m[0])
            outs.append(wav(e))
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])

    def test_ratchet_replay(self):
        """A set whose rocker hold after a strike is ratchet (byte 167): a jam that strikes a
        pluck chord, sets fader 1 (the rate) under Function, holds fwd and moves faders 1 and 2
        (rate, gate) under the hold replays with every checkpoint matching, twice bit-identical."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, sprl_song.pack(stems(12, 0), bpm=120, chord=sprl_song.chord_field("pluck")))
        sprl_song.sim_put_pool(d, 512)
        rec = sprl_song.set_record(settings={"rocker_hold": "arpeggiator", "rocker_armed_hold": "ratchet"})
        self.assertEqual((rec[77], rec[167]), (2, 2))
        sprl_song.sim_put_set(d, rec)
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)] + self.tap(1300)
        script += [key(3000, "fn", True), key(3100, "track_1", True), key(3300, "track_1", False),
                   {"at": 3500, "fader": 1, "v": 0.4}, key(3800, "fwd", True),
                   {"at": 4500, "fader": 1, "v": 0.95}, {"at": 5000, "fader": 2, "v": 0.1},
                   key(5600, "fwd", False), {"at": 5800, "fader": 1, "v": 0.5}, key(6000, "fn", False)]
        log = self.run_sim(d, script + self.tap(7000), 9500)
        self.assertRegex(log, r"jam 1 saved: .*lost 0 .*rc=0")
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        outs = []
        for _ in range(2):
            e = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, e, True)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 11000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            self.assertIn(", 0 bad", m[0])
            outs.append(wav(e))
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])

    def test_midi_clock_jam(self):
        """A USB-MIDI host's clock at 128 BPM (from 0.5 s, its Start at 2.5 s; each message at
        the next 1 ms USB frame + 0-150 us) holds the master; a jam recorded from before the
        Start replays from its logged tempo and transport outcomes with no clock: every
        checkpoint matching, twice bit-identical, the clock's BPM held in the replay too."""
        d = self.card()
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)] + self.tap(1300)
        script += self.gestures(3200) + self.tap(7000)
        log = self.run_sim(d, script, 8500, ("--sp1ll-midi=500:0:128:2500",))
        self.assertRegex(log, r"jam 1 saved: \d+ blocks, \d+ ms, lost 0 \(ring 0\), underruns 0, rc=0")
        held = [float(x.split()[3]) for x in log.splitlines() if x.startswith("midi clock holds")]
        self.assertGreaterEqual(len(held), 3, log[-2000:])
        for b in held[1:]:
            self.assertAlmostEqual(b, 128.0, delta=0.1)
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        outs = []
        for _ in range(2):
            e = tempfile.mkdtemp(prefix="sprl-sim-")
            self.addCleanup(shutil.rmtree, e, True)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 9000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            self.assertGreaterEqual(int(m[0].split()[2]), 4, m)
            self.assertIn(", 0 bad", m[0])
            self.assertIn("snaps 0, late 0, underruns 0", m[0])
            held = [float(x.split()[3]) for x in log.splitlines() if x.startswith("midi clock holds")]
            self.assertTrue(held and abs(held[-1] - 128.0) <= 0.1, log[-2000:])
            outs.append(wav(e))
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])

    def test_record_8_voices(self):
        """Recording through a take-all of a second song (4 crossfades = 8 voices) costs no
        underrun; the replay re-performs the take, every checkpoint matching."""
        d = self.card()
        sprl_song.sim_put(d, sprl_song.pack(stems(12, 1), bpm=120))
        sprl_tune.sim_put(d, {"read_seed": 2000})  # a card rate that holds 8 voices
        script = [{"at": 0, "fader": n, "v": 1.0} for n in (1, 2, 3, 4)]
        script += [key(1000, "play", True), key(1100, "play", False)] + self.tap(1300)
        script += [key(4300, "fwd", True), key(4400, "fwd", False),
                   key(4800, "fwd", True), key(4900, "play", True),
                   key(4950, "play", False), key(5100, "fwd", False)] + self.tap(14000)
        log = self.run_sim(d, script, 15500, pair=False)
        self.assertRegex(log, r"jam 1 saved: \d+ blocks, \d+ ms, lost 0 \(ring 0\), underruns 0, rc=0")
        cue2 = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1300, "fwd", True), key(1400, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True), key(1950, "play", False),
                key(2100, "fwd", False)]
        log = self.run_sim(d, cue2, 17000, pair=False)
        m = [x for x in log.splitlines() if x.startswith("jam replay:")]
        self.assertEqual(len(m), 1, log[-2000:])
        self.assertGreaterEqual(int(m[0].split()[2]), 10, m)
        self.assertIn(", 0 bad", m[0])
        self.assertIn("snaps 0, late 0, underruns 0", m[0])

    def test_render_cli_wasm(self):
        """10 jams (2 a session, track taps between): the host CLI renders each with every
        checkpoint matching, and the studio's wasm render is the same WAV byte for byte."""
        d = self.card()
        sprl_song.sim_put(d, sprl_song.pack(stems(12, 1), bpm=120))
        for r in range(5):
            script = [key(1000, "play", True), key(1100, "play", False)]
            for a, bar in ((1300, 3000), (4900, 7000)):  # bars every 2 s from Play
                t = bar + 300 + 100 * r  # a different gesture each time
                script += self.tap(a) + [key(t, "track_%d" % (1 + r % 4), True),
                                         key(t + 150, "track_%d" % (1 + r % 4), False)]
                script += self.tap(bar + 1600)
            log = self.run_sim(d, script, 10000)
            self.assertEqual(log.count(", lost 0 (ring 0), underruns 0, rc=0"), 2, log[-1500:])
        pe, jams = sprl_song.sim_jams(d)
        self.assertEqual([j["id"] for j in jams], list(range(1, 11)))
        out = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, out, True)
        app = os.path.join(WS, "apps", "sp-1ll", "render")
        cli = subprocess.run(["sh", os.path.join(app, "build.sh"), out], check=True,
                             capture_output=True, text=True).stdout.strip()
        wasm = os.path.join(WS, "tools", "web", "sp-1ll", "render.wasm")
        fresh = os.path.join(out, "render.wasm")
        with open(fresh, "rb") as f, open(wasm, "rb") as g:
            same = f.read() == g.read()
        # Bytes match on the toolchain that built the committed wasm. Another clang (CI) emits
        # other bytes for the same sources, so there the fresh build must render the same WAVs.
        wasms = [wasm] if same else [wasm, fresh]
        js = os.path.join(WS, "tools", "web", "test", "jam-render.mjs")
        img = os.path.join(d, "emmc.img")
        for j in jams:
            lba = str(pe["start"] + j["start"])
            a, b = os.path.join(out, "a.wav"), os.path.join(out, "b.wav")
            r = subprocess.run([cli, img, lba, str(j["len"]), a], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertRegex(r.stdout, r"\d+ checkpoints, 0 bad")
            with open(a, "rb") as f:
                x = f.read()
            self.assertGreater(len(x), 44 + 4 * 48000, j)
            for w in wasms:
                subprocess.run(["node", js, img, w, lba,
                                str(j["len"]), b], check=True, capture_output=True)
                with open(b, "rb") as g:
                    self.assertEqual(x, g.read(), (j, w, "the studio's render.wasm is stale: build.sh"))

    def test_master_record(self):
        """The master record on (set record byte 89): the jam carries its recording (index flag
        2, one block per 505 frames of the jam, 0 gaps, no underrun). The host render's encode
        (CLI out.adpcm, the studio's wasm) is the recording byte for byte (device = host, in the
        sim); the replay re-performs it under the same reserve, every checkpoint matching."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        sprl_song.sim_put_pool(d, 4096)  # 6 s of audio = 580 blocks
        sprl_song.sim_put_set(d, sprl_song.set_record(settings={"master_record": True}))
        log = self.run_sim(d, self.record(), 10500)
        self.assertRegex(log, r"jam 1 saved: \d+ blocks, \d+ ms, lost 0 \(ring 0\), underruns 0, rc=0")
        m = re.search(r"jam 1 audio: (\d+) blocks, gaps 0 \(ring 0, card 0\)", log)
        self.assertTrue(m, log[-2000:])
        pe, jams = sprl_song.sim_jams(d)
        j = jams[0]
        self.assertEqual(j["flags"], 2)
        img = os.path.join(d, "emmc.img")
        with open(img, "rb") as f:
            f.seek((pe["start"] + j["start"]) * 512)
            jam = f.read(j["len"] * 512)
        self.assertEqual(jam[9], 1)
        rec = sprl_song.jam_audio(jam)
        self.assertEqual(len(rec) // 512, int(m[1]))
        self.assertEqual(len(rec) // 512, -(-j["dur"] * 96 // 505))
        self.assertGreater(sum(1 for x in sprl_song.recording_pcm(rec) if x), 48000)
        out = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, out, True)
        cli = subprocess.run(["sh", os.path.join(WS, "apps", "sp-1ll", "render", "build.sh"), out],
                             check=True, capture_output=True, text=True).stdout.strip()
        lba, w, a, b = (str(pe["start"] + j["start"]), os.path.join(out, "a.wav"),
                        os.path.join(out, "a.adpcm"), os.path.join(out, "b.adpcm"))
        r = subprocess.run([cli, img, lba, str(j["len"]), w, a], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        subprocess.run(["node", os.path.join(WS, "tools", "web", "test", "jam-render.mjs"), img,
                        os.path.join(out, "render.wasm"), lba, str(j["len"]), w, b], check=True,
                       capture_output=True)
        for p in (a, b):
            with open(p, "rb") as f:
                self.assertEqual(f.read(), rec, p)
        take = [key(1100, "fwd", True), key(1200, "fwd", False),
                key(1800, "fwd", True), key(1900, "play", True),
                key(1950, "play", False), key(2100, "fwd", False)]
        log = self.run_sim(d, take, 13000)
        m = [x for x in log.splitlines() if x.startswith("jam replay:")]
        self.assertEqual(len(m), 1, log[-2000:])
        self.assertIn(", 0 bad", m[0])
        self.assertIn("snaps 0, late 0, underruns 0", m[0])

    def test_master_record_pool_full(self):
        """A pool too small for the recording: the audio that does not fit is dropped and
        counted (card gaps), the log goes on whole; the jam lists with what was written."""
        d = self.card()  # 512 blocks: ~3 s of audio
        sprl_song.sim_put_set(d, sprl_song.set_record(settings={"master_record": True}))
        log = self.run_sim(d, self.record(), 10500)
        self.assertRegex(log, r"jam 1 saved: \d+ blocks, \d+ ms, lost 0 \(ring 0\), underruns 0, rc=0")
        m = re.search(r"jam 1 audio: (\d+) blocks, gaps (\d+) \(ring 0, card (\d+)\)", log)
        self.assertTrue(m and int(m[2]) > 0 and m[2] == m[3], log[-2000:])
        pe, jams = sprl_song.sim_jams(d)
        self.assertEqual(len(jams), 1)
        with open(os.path.join(d, "emmc.img"), "rb") as f:
            f.seek((pe["start"] + jams[0]["start"]) * 512)
            self.assertEqual(len(sprl_song.jam_audio(f.read(jams[0]["len"] * 512))) // 512,
                             int(m[1]))

    def jam_bytes(self, d, j):
        pe, _ = sprl_song.sim_jams(d)
        with open(os.path.join(d, "emmc.img"), "rb") as f:
            f.seek((pe["start"] + j["start"]) * 512)
            return f.read(j["len"] * 512)

    def replay(self, d, cues):  # take the jams group's item `cues` (1 = newest): log line, wav
        take = []
        for i in range(cues):
            take += [key(1100 + 200 * i, "fwd", True), key(1200 + 200 * i, "fwd", False)]
        take += [key(1800, "fwd", True),
                 key(1900, "play", True), key(1950, "play", False), key(2100, "fwd", False)]
        e = tempfile.mkdtemp(prefix="sprl-sim-")
        try:  # one card copy at a time (the tmpfs quota)
            shutil.copy(os.path.join(d, "emmc.img"), e)
            log = self.run_sim(e, take, 13000)
            m = [x for x in log.splitlines() if x.startswith("jam replay:")]
            self.assertEqual(len(m), 1, log[-2000:])
            return m[0], wav(e)
        finally:
            shutil.rmtree(e, True)

    def test_overdub(self):
        """Overdub (§6.7): jam 1 cued (a fwd tap), Function + Play tap arms (it waits for
        the take), fwd + Play takes it: its log re-performed while the hand takes fader 2 and
        Track 3 over. At the log's end jam 2 is saved (overdub flag, parent 1). It replays
        bit-identically twice, every checkpoint matching; jam 1's blocks and index entry are
        unchanged and it still replays clean."""
        d = self.card()
        self.run_sim(d, self.record(), 10500)
        _, jams = sprl_song.sim_jams(d)
        src, src_ent = self.jam_bytes(d, jams[0]), jams[0]
        od = [key(1100, "fwd", True), key(1200, "fwd", False)] + self.tap(1400)
        od += [key(1800, "fwd", True), key(1900, "play", True), key(1950, "play", False),
               key(2100, "fwd", False)]
        od += [{"at": 3700, "fader": 2, "v": 0.5}, {"at": 4000, "fader": 2, "v": 0.0}]
        od += [key(5200, "track_3", True), key(5350, "track_3", False)]
        log = self.run_sim(d, od, 14000)
        self.assertRegex(log, r"jam 2 saved: \d+ blocks, \d+ ms, lost 0 \(ring 0\), underruns 0, rc=0")
        _, jams = sprl_song.sim_jams(d)
        self.assertEqual([(j["id"], j["flags"]) for j in jams], [(1, 0), (2, 8)])
        self.assertEqual(jams[0], src_ent)
        self.assertEqual(self.jam_bytes(d, jams[0]), src)
        new = self.jam_bytes(d, jams[1])
        self.assertEqual((new[9], struct.unpack_from("<I", new, 28)[0]), (2, 1))
        self.assertEqual(new[512 + 383], src[512 + 383] | 4)  # the start state: + the reserve
        self.assertEqual(new[512:512 + 383], src[512:512 + 383])
        self.assertGreater(jams[1]["dur"], jams[0]["dur"] - 5)
        outs = []
        for _ in range(2):
            m, w = self.replay(d, 1)
            self.assertIn(", 0 bad", m)
            self.assertIn("snaps 0, late 0, underruns 0", m)
            self.assertGreaterEqual(int(m.split()[2]), 5, m)
            outs.append(w)
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])
        m, w = self.replay(d, 2)  # jam 1, unchanged
        self.assertIn(", 0 bad", m)
        self.assertNotEqual(w, outs[0])

    def pool_append(self, d, jam, ent):  # as the installer's JAM_COMMIT: jam, index, header
        pe, jams = sprl_song.sim_jams(d)
        with open(os.path.join(d, "emmc.img"), "r+b") as f:
            hs = []
            for c in (0, 1):
                f.seek((pe["start"] + c) * 512)
                h = f.read(512)
                if h[:8] == b"SP1LJPL1" and zlib.crc32(h[:508]) == struct.unpack_from("<I", h, 508)[0]:
                    hs.append(h)
            h = max(hs, key=lambda x: struct.unpack_from("<I", x, 8)[0])
            seq, wp, count, nxt = struct.unpack_from("<4I", h, 8)
            act = h[24]
            f.seek((pe["start"] + 2 + 32 * act) * 512)
            idx = bytearray(f.read(count * 64))
            ent = bytearray(ent)
            struct.pack_into("<2I", ent, 0, nxt, wp)
            idx += ent
            f.seek((pe["start"] + wp) * 512)
            f.write(jam)
            f.seek((pe["start"] + 2 + 32 * (1 - act)) * 512)
            f.write(bytes(idx) + bytes(-len(idx) % 512))
            nh = bytearray(512)
            nh[:8] = b"SP1LJPL1"
            struct.pack_into("<5I", nh, 8, seq + 1, wp + len(jam) // 512, count + 1, nxt + 1, 0)
            nh[24] = 1 - act
            struct.pack_into("<I", nh, 28, zlib.crc32(bytes(idx)))
            struct.pack_into("<I", nh, 508, zlib.crc32(bytes(nh[:508])))
            f.seek((pe["start"] + ((seq + 1) & 1)) * 512)
            f.write(bytes(nh))
        return nxt

    def test_jam_edit(self):
        """The studio's jam editor (tools/web/test/jam-edit.mjs): jam 1 quantized (1/16, 100 %),
        a gesture moved a beat, the end trimmed, saved (the engine re-performs it: new outcomes
        and checkpoints; checks there: the no-op save is the jam's own bytes, the anchors on
        the grid, the tracks add up to the pre-master mix, the saved jam's replay = the pass).
        Put in the pool as the send-back does, the sim replays it bit-identically twice, every
        checkpoint (the studio's) matching; jam 1 still replays clean and sounds different."""
        d = self.card()
        self.run_sim(d, self.record(), 10500)
        pe, jams = sprl_song.sim_jams(d)
        out = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, out, True)
        subprocess.run(["sh", os.path.join(WS, "apps", "sp-1ll", "render", "build.sh"), out],
                       check=True, capture_output=True)
        r = subprocess.run(["node", os.path.join(WS, "tools", "web", "test", "jam-edit.mjs"),
                            os.path.join(d, "emmc.img"), os.path.join(out, "render.wasm"),
                            str(pe["start"] + jams[0]["start"]), str(jams[0]["len"]), out],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with open(os.path.join(out, "edited.jam"), "rb") as f, \
                open(os.path.join(out, "edited.ent"), "rb") as g:
            jam, ent = f.read(), g.read()
        self.assertEqual(self.pool_append(d, jam, ent), 2)
        _, jams2 = sprl_song.sim_jams(d)
        self.assertEqual([(j["id"], j["flags"]) for j in jams2], [(1, 0), (2, 8 | 16)])
        outs = []
        for _ in range(2):
            m, w = self.replay(d, 1)
            self.assertIn(", 0 bad", m)
            self.assertIn("snaps 0, late 0, underruns 0", m)
            self.assertGreaterEqual(int(m.split()[2]), 4, m)  # ~4.9 s after the trim
            outs.append(w)
        self.assertGreater(sum(1 for x in outs[0] if x), 48000)
        self.assertEqual(outs[0], outs[1])
        m, w = self.replay(d, 2)
        self.assertIn(", 0 bad", m)
        self.assertNotEqual(w, outs[0])

    def test_exit_saves(self):
        """The exit while recording (never stopped) saves the jam first."""
        d = self.card()
        log = self.run_sim(d, self.record(stop=None), 9000)
        self.assertRegex(log, r"jam 1 saved: \d+ blocks, \d+ ms, lost 0 \(ring 0\), underruns 0, rc=0")
        _, jams = sprl_song.sim_jams(d)
        self.assertEqual([(j["id"], j["flags"]) for j in jams], [(1, 0)])

    def test_console_boot(self):
        """The console boot line while recording (CONFIG_SPRL_CONSOLE_BOOT, CONTRACTS §2d),
        written to the sim's UART pty as the host tool writes it: noise and a near miss first
        do nothing; the line saves the jam and exits into BOOT_SLOT 0 (GPREGRET2 0x80, RAM
        request 2, arg 0)."""
        d = self.card()
        s = Sim(SP1LL, d, []).start(self.record(stop=None))  # never stopped
        self.addCleanup(s.stop)
        fd = os.open(pty_of(s), os.O_WRONLY | os.O_NOCTTY)
        self.addCleanup(os.close, fd)  # held open: a closed slave can hang up the master
        self.assertIsNotNone(s.wait(lambda ev: ev.get("t", 0) > 5000, 60000))
        os.write(fd, b"sprl:boot-slot 0 02757389 junk\nsprl:boot-slot 0 02757388\n")
        t0 = s.now()
        self.assertIsNone(s.wait(lambda ev: "exit" in ev, t0 + 1000))
        os.write(fd, install.boot_line(0))
        self.assertEqual(s.exit_code(), EXIT_EXIT)
        with open(os.path.join(d, "sim.log"), errors="replace") as f:
            self.assertRegex(f.read(), r"jam 1 saved: \d+ blocks")
        with open(os.path.join(d, "handoff.bin"), "rb") as f:
            h = f.read()
        self.assertEqual(h[256], 0x80)
        magic, _, _, req, arg = struct.unpack_from("<IHHII", h)
        self.assertEqual((magic, req, arg), (0x4C525053, 2, 0))
        self.assertEqual(h[60:64], struct.pack("<I", zlib.crc32(h[:60])))

    def test_power_cut(self):
        """The sim killed mid-recording: the next boot commits the jam up to its last written
        event block (flagged recovered)."""
        d = self.card()
        s = Sim(SP1LL, d, []).start(self.record(stop=None))  # never stopped
        self.addCleanup(s.stop)
        # the log's checkpoints and rates fill an event block in about a minute
        self.assertIsNotNone(s.wait(lambda ev: ev.get("t", 0) > 150000, 200000))
        s.stop()  # the power cut: no commit
        _, jams = sprl_song.sim_jams(d)
        self.assertEqual(jams, [])
        log = self.run_sim(d, [], 1000)
        self.assertRegex(log, r"jam 1 recovered: [1-9]\d* event blocks")
        _, jams = sprl_song.sim_jams(d)
        self.assertEqual([(j["id"], j["flags"]) for j in jams], [(1, 1)])
        self.assertGreater(jams[0]["len"], 2)

    def test_power_cut_audio(self):
        """Killed mid-recording with the master record on: the next boot commits the jam with
        the audio its last valid log block names (flagged recovered + audio)."""
        d = tempfile.mkdtemp(prefix="sprl-sim-")
        self.addCleanup(shutil.rmtree, d, True)
        sprl_song.sim_put(d, self.song)
        sprl_song.sim_put_pool(d, 4096)
        sprl_song.sim_put_set(d, sprl_song.set_record(settings={"master_record": True}))
        s = Sim(SP1LL, d, []).start(self.record(stop=None))
        self.addCleanup(s.stop)
        self.assertIsNotNone(s.wait(lambda ev: ev.get("t", 0) > 8000, 60000))
        s.stop()
        log = self.run_sim(d, [], 1000)
        m = re.search(r"jam 1 recovered: ([1-9]\d*) event blocks, ([1-9]\d*) audio", log)
        self.assertTrue(m, log[-2000:])
        pe, jams = sprl_song.sim_jams(d)
        self.assertEqual([(j["id"], j["flags"]) for j in jams], [(1, 3)])
        with open(os.path.join(d, "emmc.img"), "rb") as f:
            f.seek((pe["start"] + jams[0]["start"]) * 512)
            rec = sprl_song.jam_audio(f.read(jams[0]["len"] * 512))
        self.assertEqual(len(rec) // 512, int(m[2]))
        self.assertGreater(sum(1 for x in sprl_song.recording_pcm(rec) if x), 48000)


if __name__ == "__main__":
    unittest.main()
