#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""ADPCM test vectors shared by the C codec (test_adpcm.c), the Python mirror
(tools/sprl_song.py, tools/tests/test_sprl_song.py) and the studio's JS twin
(tools/web/sp-1ll/adpcm.mjs, tools/web/test/run.mjs).

  python3 gen_vectors.py          # rewrite vectors/adpcm_enc.bin + adpcm_dec.bin
  python3 gen_vectors.py --check  # exit 1 if they differ from what the Python mirror makes

Input (same integer generator in all three): 1133 stereo frames (2 whole blocks + a tail),
xorshift32 from 2463534242, stepped once per frame. Left: a triangle (+/-30000) plus noise;
right: a full-scale square (period 14) for 300 frames, then full-range noise. The tail block
is padded with zeros. enc = the 3 blocks; dec = their decode, int16 LE interleaved.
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


def main():
    enc, dec = make()
    d = os.path.join(HERE, "vectors")
    files = {"adpcm_enc.bin": enc, "adpcm_dec.bin": dec}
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
