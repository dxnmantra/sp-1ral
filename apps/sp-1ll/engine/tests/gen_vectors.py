#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Test vectors shared by the C engine (test_adpcm.c, test_engine.c), the Python mirror
(tools/sprl_song.py, tools/tests/test_sprl_song.py) and the studio's JS twin
(tools/web/sp-1ll/adpcm.mjs, song.mjs; tools/web/test/sp-1ll.mjs).

  python3 gen_vectors.py          # rewrite vectors/adpcm_enc.bin + adpcm_dec.bin
  python3 gen_vectors.py --check  # exit 1 if they differ from what the Python mirror makes

Input (same integer generator in all three): 1133 stereo frames (2 whole blocks + a tail),
xorshift32 from 2463534242, stepped once per frame. Left: a triangle (+/-30000) plus noise;
right: a full-scale square (period 14) for 300 frames, then full-range noise. The tail block
is padded with zeros. enc = the 3 blocks; dec = their decode, int16 LE interleaved; greedy = the
same signal through the master record's greedy encoder (encode_greedy, adpcm_enc_frame).

song.bin: a whole song image as the studio uploads it (song_vector()): bass and vocals stems
of 18,000 frames (saws), pre-stretched to 120 BPM from 113.5, downbeat 1,234, key f# minor by hand, a
stem harmonizer chord sound with settings (source: vocals), a custom chain on each stem and a
note track (both stems, tuning -7 cents). The engine decodes it (test_engine.c).
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "tools"))
import sprl_song  # noqa: E402

FRAMES = 1133


def signal():
    x, out = 2463534242, []
    for f in range(FRAMES):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        left = ((f * 97) % 2000 - 1000) * 30 + ((x >> 20) & 1023) - 512
        left = max(-32768, min(32767, left))
        if f < 300:
            right = 32767 if (f // 7) % 2 == 0 else -32768
        else:
            right = (x >> 16) - 65536 if (x >> 16) >= 32768 else x >> 16
        out += [left, right]
    return out


def make():
    enc = sprl_song.encode_stem(signal())
    dec = b"".join(struct.pack(f"<{2 * sprl_song.FRAMES}h", *sprl_song.decode_block(enc[i:i + 512]))
                   for i in range(0, len(enc), 512))
    return enc, dec


def song_vector():
    stems = []
    for n in range(2):
        per = 300 + 70 * n
        x = [(f % per) * 4000 // per - 2000 for f in range(18000)]
        stems.append([v if c == 0 else -v // 2 for v in x for c in (0, 1)])
    node = lambda t, on, g, k: dict(type=t, on=on, grid=g, params=[k + j for j in range(9)])
    chains = [dict(nodes=[node("filter", True, 1, 10), node("color", False, 2, 30),
                          node("auto-wah", False, 3, 50), node("space", False, 4, 70)],
                   split=2, crossover="lr2", freq=128, blend=180, capture=5, tag=0x1D0F),
              dict(nodes=[node("whammy", False, 0, 90), node("auto-wah", False, 5, 110),
                          node("empty", False, 1, 0), node("empty", False, 1, 0)],
                   split=4, crossover="off", freq=0, blend=255, capture=0, tag=0)]
    chord = sprl_song.chord_field("harmonizer", {0: 40, 4: 200, 6: 12, 7: 0x13, 8: 0x06, 9: 2,
                                                 10: 1, 11: 4, 12: 2, 13: 5, 14: 0x05})
    notes = [[sprl_song.note_entry(2, 3)] * 2,
             [sprl_song.note_entry(9, 7), sprl_song.note_entry(9, 6), sprl_song.note_entry(9, 5),
              sprl_song.note_entry(None)]]
    return sprl_song.pack(stems, title="vector", artist="sp-1ll", bpm=120, downbeat=1234,
                          key=sprl_song.key_byte("f#m"), key_hand=True, roles=(1, 3),
                          names=("bass", "vocals"), cue=1, chains=chains, chord=chord,
                          notes=notes, notes_cents=-7, orig_bpm=113.5)


def main():
    enc, dec = make()
    d = os.path.join(HERE, "vectors")
    files = {"adpcm_enc.bin": enc, "adpcm_dec.bin": dec, "song.bin": song_vector(),
             "adpcm_greedy.bin": sprl_song.encode_greedy(signal())}
    if "--check" in sys.argv:
        bad = [n for n, b in files.items() if open(os.path.join(d, n), "rb").read() != b]
        print("FAIL " + " ".join(bad) if bad else "PASS")
        return 1 if bad else 0
    os.makedirs(d, exist_ok=True)
    for n, b in files.items():
        with open(os.path.join(d, n), "wb") as f:
            f.write(b)
    return 0


if __name__ == "__main__":
    sys.exit(main())
