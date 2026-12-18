# SPDX-License-Identifier: Apache-2.0
"""sp-1ll on sp1-sim: a song made with sprl_song.py, put in emmc.img with sim_put, played
through the SDK eMMC path and the engine, and written by --sprl-audio=wav. Checks the
render against the decoded stems, the exit gate while playing, the fader freeze under a
ladder key, Function power-off and the vol pair restart (stand-in pair level)."""
import os
import shutil
import struct
import sys
import tempfile
import unittest
import wave

sys.path.insert(0, os.path.dirname(__file__))
from simlib import Sim, EXIT_EXIT, EXIT_POWEROFF  # noqa: E402

WS = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(WS, "tools"))
import sprl_song  # noqa: E402

BUILD = os.environ.get("SPRL_SIM_BUILD", os.path.join(os.path.dirname(WS), "build", "sim"))
SP1LL = BUILD + "-sp-1ll/zephyr/zephyr.exe"
BLOCK = 96
SECS = 8


def stems():
    """4 stems: distinct saws, quiet enough that the mix never reaches the limiter."""
    out = []
    for n in range(4):
        per = 400 + 170 * n
        out.append([((f % per) * 3000 // per - 1500) * (1 if c == 0 else -1)
                    for f in range(SECS * 48000) for c in (0, 1)])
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
    """Master 12/16 (gain 0.5625), fader gain = value^2: the engine's mix below the limiter."""
    lr = []
    for c in (0, 1):
        x = sum(dec[n][2 * frame + c] * faders[n] ** 2 for n in range(4))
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

    def stop_and_exit(self, at):
        """Function, then Play (+0.1 s) held 1.2 s (stop at 1 s), then Track1+4 1.5 s: the
        gate is open."""
        return [key(at - 100, "fn", True), key(at, "play", True), key(at + 1200, "play", False),
                key(at + 1200, "fn", False), key(at + 1500, "track_1", True),
                key(at + 1500, "track_4", True), key(at + 3000, "track_1", False),
                key(at + 3000, "track_4", False)]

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

    def test_fader_freeze(self):
        """Fader 1 pulled down while Track 3 is held: no change until the release (+ settle)."""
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
        self.assertEqual(rms(a, 2800 * 48, 3400 * 48), 0.0)  # read after the release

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


if __name__ == "__main__":
    unittest.main()
