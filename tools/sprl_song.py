#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build and check sp-1ll songs (docs/CONTRACTS.md §12); the Python mirror of sprl/song.h.

  sprl_song.py pack drums.wav bass.wav other.wav vocals.wav -o song.sp1l --title "t" --bpm 120 --key Am
  sprl_song.py check song.sp1l
  sprl_song.py sim-put song.sp1l --sim-dir DIR      # into the sim's emmc.img + its catalog
  sprl_song.py sim-ls --sim-dir DIR

A .sp1l file is a song as it lies on the eMMC: header block, then the stems as IMA-ADPCM
blocks (505 frames each). Stems are 48 kHz WAV (16/24/32-bit PCM, mono or stereo), in role
order drums, bass, other, vocals (fewer = the rest empty; one = a mix on slot 1). Without
--bpm the song has no grid (plays at its own tempo). On a device a song goes up with
`sprl_install.py song push` (installer proto 4); the studio's sp-1ll page does the same from a
browser, with detection. Stdlib only; the encoder is plain Python (slow: ~1 min per
stem-minute), meant for test songs and the sim.
"""
import argparse
import array
import os
import struct
import sys
import wave
import zlib

# --- CONTRACTS §12 (sprl/song.h) ----------------------------------------------------------
BLOCK = 512
CAT, CAT_COPY, CAT_USED = 8192, 64, 33
DATA, GUARD, ALIGN = 16384, 8192, 16
LIB_BLOCKS, AREA_BLOCKS, MIN_CAP = 131072, 32768, 262144
CAT_MAGIC, CAT_VERSION, CAT_MAX, ENTRY = b"SP1LCAT1", 1, 256, 64
SONG_MAGIC, SONG_VERSION, CODEC_IMA4, RATE, FRAMES = b"SP1LSNG1", 1, 0, 48000, 505
F_BEATMAP, F_SLICE, F_HIDDEN, F_JAM, F_SET, F_NOGRID, F_STRETCH = 1, 2, 4, 8, 16, 32, 64
T_GRID, T_MANUAL, T_BPMHAND, T_KEYHAND, T_STRETCH = 1, 2, 4, 8, 16
ROLES = ("drums", "bass", "other", "vocals")
ROLL_DEFAULT = 0xE4
SIM_BLOCKS = 7733248              # CONTRACTS §4/§7 SEC_COUNT
NOTES = ("c", "c#", "d", "d#", "e", "f", "f#", "g", "g#", "a", "a#", "b")

_CAT_HDR = struct.Struct("<8sIHHIII")        # + hdr_crc
_ENTRY = struct.Struct("<IIIIBBH28s16s")
_STEM = struct.Struct("<IIBb6s")
_CHORD = struct.Struct("<B15sIIBb3s3s")
_HEAD = struct.Struct("<8sHHIIIIBBBB4I")     # bytes [0, 48)
assert _CAT_HDR.size == 28 and _ENTRY.size == ENTRY and _STEM.size == 16
assert _CHORD.size == 32 and _HEAD.size == 48


class SongError(Exception):
    pass


def data_end(cap: int) -> int:
    """End (exclusive) of the song data range: area - 8192; 0 = no region."""
    if cap <= MIN_CAP:
        return 0
    area = cap - LIB_BLOCKS - AREA_BLOCKS
    return area - GUARD if area > DATA + GUARD else 0


def _text(s: str, n: int) -> bytes:
    """UTF-8, cut at a character boundary to at most n bytes (NUL-padded by struct)."""
    b = s.encode()
    while len(b) > n:
        s = s[:-1]
        b = s.encode()
    return b


def _untext(b: bytes) -> str:
    return b.rstrip(b"\0").decode(errors="replace")


def key_byte(name):
    """'Am', 'c#', 'F#m' -> tonic | 0x80 if minor; None -> 0."""
    if not name:
        return 0
    n = name.strip().lower()
    minor = n.endswith("m")
    n = n[:-1] if minor else n
    n = {"db": "c#", "eb": "d#", "gb": "f#", "ab": "g#", "bb": "a#"}.get(n, n)
    if n not in NOTES:
        raise SongError(f"key {name!r}: want e.g. C, F#, Bbm")
    return NOTES.index(n) | (0x80 if minor else 0)


def key_name(k: int) -> str:
    return NOTES[k & 15 if (k & 15) < 12 else 0].upper() + ("m" if k & 0x80 else "")


# --- song header ---------------------------------------------------------------------------
def song_header(frames, stems, bpm=0, downbeat=0, beats_per_bar=4, key=0, key_conf=0,
                tflags=0, cue=(0, 0, 0, 0), title="", artist="", roll=ROLL_DEFAULT,
                chord=None, chain=None, macro=None, orig_bpm=0, notes=(0, 0, 0)) -> bytes:
    """512-byte header. bpm/orig_bpm in BPM (float, stored Q16.16); stems = up to 4 dicts
    (start, len, role, trim, name), blocks from the song start; notes = the note track
    (start, len, bits)."""
    h = bytearray(BLOCK)
    _HEAD.pack_into(h, 0, SONG_MAGIC, SONG_VERSION, CODEC_IMA4, RATE, frames,
                    round(bpm * 65536), downbeat, beats_per_bar, key, key_conf, tflags, *cue)
    for i, s in enumerate(stems[:4]):
        _STEM.pack_into(h, 48 + 16 * i, s["start"], s["len"], s.get("role", i),
                        s.get("trim", 0), _text(s.get("name", ""), 6))
    c = chord or {}
    _CHORD.pack_into(h, 120, c.get("type", 0), bytes(c.get("params", b"")),
                     c.get("slice_start", 0), c.get("slice_len", 0), c.get("root", 0),
                     c.get("cents", 0), c.get("loop_start", 0).to_bytes(3, "little"),
                     c.get("loop_end", 0).to_bytes(3, "little"))
    struct.pack_into("<28s16sB", h, 152, _text(title, 28), _text(artist, 16), roll)
    for i, rec in enumerate((chain or [])[:4]):
        h[200 + 48 * i:248 + 48 * i] = bytes(rec).ljust(48, b"\0")[:48]
    for i, rec in enumerate((macro or [])[:4]):
        h[392 + 25 * i:417 + 25 * i] = bytes(rec).ljust(25, b"\0")[:25]
    struct.pack_into("<IHB", h, 492, *notes)
    struct.pack_into("<I", h, 500, round(orig_bpm * 65536))
    struct.pack_into("<I", h, 508, zlib.crc32(h[:508]))
    return bytes(h)


# --- chord sound and note track (CONTRACTS §12.2) ------------------------------------------
CHORD_TYPES = ("pad", "pluck", "slice", "harmonizer", "arpeggio", "sample", "sample-streamed")
NOTES_MAGIC = b"SP1LNTK1"
NOTES_NONE = 15
NOTES_SEG50 = 0x10


def note_entry(pc, conf=7) -> int:
    """One segment's byte: pitch class 0-11 (None = no note), confidence 0-7."""
    return NOTES_NONE if pc is None else (pc % 12) | (max(0, min(7, conf)) << 4)


def note_track(tracks, cents=0) -> bytes:
    """The note-track extent: tracks = per stem (up to 4) the segment bytes (note_entry) or
    None (not analyzed); every track is padded with no-note to the longest. Returns block 0
    (the header) + each analyzed stem's track from a block boundary."""
    segs = max((len(t) for t in tracks if t is not None), default=0)
    body, ext, at = bytearray(), [(0, 0)] * 4, 1
    for i, t in enumerate(list(tracks)[:4]):
        if t is None:
            continue
        b = bytes(t).ljust(segs, bytes([NOTES_NONE]))
        n = max(1, -(-len(b) // BLOCK))
        if any(x > 0x7F for x in b):
            raise SongError("note entry: bit 7 must be 0")
        body += b.ljust(n * BLOCK, bytes([NOTES_NONE]))
        ext[i] = (at, n)
        at += n
    h = bytearray(BLOCK)
    struct.pack_into("<8sIb3x", h, 0, NOTES_MAGIC, segs, cents)
    for i, (st, n) in enumerate(ext):
        struct.pack_into("<HH", h, 16 + 4 * i, st, n)
    struct.pack_into("<I", h, 32, zlib.crc32(body))
    return bytes(h) + bytes(body)


def parse_note_track(ext: bytes) -> dict:
    if len(ext) < BLOCK or ext[:8] != NOTES_MAGIC:
        raise SongError("note track: bad magic")
    segs, cents = struct.unpack_from("<Ib", ext, 8)
    if zlib.crc32(ext[BLOCK:]) != struct.unpack_from("<I", ext, 32)[0]:
        raise SongError("note track: crc32 mismatch")
    tracks = []
    for i in range(4):
        st, n = struct.unpack_from("<HH", ext, 16 + 4 * i)
        if st and (st + n) * BLOCK > len(ext):
            raise SongError(f"note track: stem {i + 1} outside the extent")
        tracks.append(ext[st * BLOCK:st * BLOCK + segs] if st else None)
    return dict(segs=segs, cents=cents, tracks=tracks)


def chord_field(kind="pad", params=None) -> dict:
    """The chord sound: a type name (CHORD_TYPES) and params {index: value} (0 = default)."""
    p = bytearray(15)
    for k, v in (params or {}).items():
        if not 0 <= int(k) < 15 or not 0 <= int(v) <= 255:
            raise SongError(f"chord param {k}={v}: index 0-14, value 0-255")
        p[int(k)] = int(v)
    if kind not in CHORD_TYPES:
        raise SongError(f"chord type: one of {', '.join(CHORD_TYPES)}")
    return dict(type=CHORD_TYPES.index(kind), params=bytes(p))


# --- chain record (stem effect chain, 48 B); a studio preset is one of these ----------------
NODE_TYPES = ("empty", "filter", "color", "granular", "space", "auto-wah", "whammy")
CROSSOVERS = ("off", "lr2", "lr4")
# chance grid per node: 1/32, 1/16, 1/8, 1/4 beat, 1 beat, 1 bar (0-5)
KNOBS = 9  # p1-p4, page 2 p5-p8, vol


def chain_record(c: dict) -> bytes:
    """A chain as its 48-byte record. c: nodes (4 dicts: type, on, params[9], grid), split
    (0 = before node 1 .. 4 = after node 4), crossover, freq (u8, log 40 Hz - 2 kHz), blend
    (0 clean .. 255 dirty), capture (granular source), texture (granular, u8: 2 bits each,
    timing jitter, spread, pitch scatter, reversed grains), tag (u16)."""
    nodes = (list(c.get("nodes", [])) + [{}] * 4)[:4]
    r = bytearray(48)
    r[0] = 1 | CROSSOVERS.index(c.get("crossover", "off")) << 1 | (c.get("split", 0) & 7) << 3
    r[1] = c.get("freq", 0)
    for i, n in enumerate(nodes):
        r[2 + i // 2] |= NODE_TYPES.index(n.get("type", "empty")) << (4 * (i & 1))
        r[4] |= (1 << i) if n.get("on") else 0
        r[6 + i // 2] |= (n.get("grid", 1) & 15) << (4 * (i & 1))
        r[8 + KNOBS * i:8 + KNOBS * (i + 1)] = bytes((list(n.get("params", [])) + [0] * KNOBS)[:KNOBS])
    r[5] = c.get("blend", 255)
    r[44] = c.get("capture", 0)
    r[45] = c.get("texture", 0)
    struct.pack_into("<H", r, 46, c.get("tag", 0))
    return bytes(r)


def parse_chain_record(r: bytes):
    """The record as a chain dict (chain_record's form); None = not custom: the default
    chain (filter > color > granular > space, the effects' default params, all off)."""
    if not r[0] & 1:
        return None
    nodes = []
    for i in range(4):
        t = r[2 + i // 2] >> (4 * (i & 1)) & 15
        g = r[6 + i // 2] >> (4 * (i & 1)) & 15
        nodes.append(dict(type=NODE_TYPES[t] if t < len(NODE_TYPES) else "empty",
                          on=bool(r[4] >> i & 1), params=list(r[8 + KNOBS * i:8 + KNOBS * (i + 1)]),
                          grid=g if g <= 5 else 1))
    xo = r[0] >> 1 & 3
    return dict(nodes=nodes, split=min(r[0] >> 3 & 7, 4), crossover=CROSSOVERS[xo if xo < 3 else 0],
                freq=r[1], blend=r[5], capture=r[44], texture=r[45], tag=struct.unpack_from("<H", r, 46)[0])


def parse_song_header(h: bytes, blocks: int = None) -> dict:
    """The header as a dict; SongError if it fails the device's check (sprl_song_hdr_ok)."""
    if len(h) < BLOCK:
        raise SongError("short header")
    (magic, ver, codec, rate, frames, bpm, downbeat, bpb, key, conf, tflags,
     *cue) = _HEAD.unpack_from(h, 0)
    if magic != SONG_MAGIC or ver != SONG_VERSION or codec != CODEC_IMA4 or rate != RATE:
        raise SongError("not an sp-1ll song header (magic, version, codec or rate)")
    if struct.unpack_from("<I", h, 508)[0] != zlib.crc32(h[:508]):
        raise SongError("song header crc32 mismatch")
    stems = []
    for i in range(4):
        start, n, role, trim, name = _STEM.unpack_from(h, 48 + 16 * i)
        if n and blocks is not None and not (1 <= start < blocks and n <= blocks - start):
            raise SongError(f"stem {i + 1} extent outside the song")
        stems.append(dict(start=start, len=n, role=role, trim=trim, name=_untext(name)))
    bm_start, bm_count = struct.unpack_from("<II", h, 112)
    ct, cp, ss, sl, root, cents, ls, le = _CHORD.unpack_from(h, 120)
    title, artist, roll = struct.unpack_from("<28s16sB", h, 152)
    notes_start, notes_len, notes_bits = struct.unpack_from("<IHB", h, 492)
    return dict(frames=frames, bpm=bpm / 65536, downbeat=downbeat, beats_per_bar=bpb, key=key,
                key_conf=conf, tflags=tflags, cue=list(cue), stems=stems,
                beatmap=(bm_start, bm_count),
                chord=dict(type=ct, params=cp, slice_start=ss, slice_len=sl, root=root,
                           cents=cents, loop_start=int.from_bytes(ls, "little"),
                           loop_end=int.from_bytes(le, "little")),
                title=_untext(title), artist=_untext(artist), roll=roll,
                chain=[h[200 + 48 * i:248 + 48 * i] for i in range(4)],
                macro=[h[392 + 25 * i:417 + 25 * i] for i in range(4)],
                notes=(notes_start, notes_len, notes_bits),
                orig_bpm=struct.unpack_from("<I", h, 500)[0] / 65536, uid=zlib.crc32(h[:BLOCK]))


# --- set record (sp-1ll engine.h: the lanes part; the rest of the record is to come) --------
LANE_SRC = {"off": 0, "shape": 1, "follow": 2, "random": 3, "env": 4}
LANE_BIND = {"none": 0, "vol": 1, "dj": 2, "send": 3, "blend": 4, "macro": 5, "node": 6}


def lane_record(src="shape", rate=2, triplet=False, depth=0, bind="none", slot=0, node=0,
                param=0, points=(0, 85, 170, 255), morph=255, f=(0, 0, 0)) -> bytes:
    """16 B: rate 0-7 = 4 bars .. 1/32, depth -8..8 (1/8 steps), slot 4 = all slots."""
    if not -8 <= depth <= 8 or not 0 <= rate <= 7 or not 0 <= slot <= 4:
        raise SongError("lane out of range")
    return bytes([LANE_SRC[src], rate | (8 if triplet else 0), depth & 0xFF, LANE_BIND[bind],
                  slot, node, param, *points, morph, *f, 0])


def set_record(lanes=(), threshold=12, floor=0) -> bytes:
    """One 512-byte block: magic, 4 lane records (missing = off), the transient threshold
    (0.5 dB steps, 0 = +6 dB) and floor (-dBFS, 0 = 40), crc32 at 508."""
    lanes = list(lanes) + [lane_record("off")] * (4 - len(lanes))
    b = (b"SP1LSET1" + b"".join(lanes[:4]) + bytes([threshold, floor])).ljust(508, b"\0")
    return b + struct.pack("<I", zlib.crc32(b))


# --- catalog -------------------------------------------------------------------------------
def cat_entry(e: dict) -> bytes:
    return _ENTRY.pack(e["start"], e["len"], e["uid"], round(e.get("bpm", 0) * 65536),
                       e.get("key", 0), e.get("flags", 0), min(e.get("duration", 0), 65535),
                       _text(e.get("title", ""), 28), _text(e.get("artist", ""), 16))


def parse_cat_entry(b: bytes) -> dict:
    start, n, uid, bpm, key, flags, dur, title, artist = _ENTRY.unpack(b[:ENTRY])
    return dict(start=start, len=n, uid=uid, bpm=bpm / 65536, key=key, flags=flags,
                duration=dur, title=_untext(title), artist=_untext(artist))


def entry_for(song: bytes, start: int) -> dict:
    """The catalog entry of a song image placed at block `start`."""
    h = parse_song_header(song, len(song) // BLOCK)
    t = h["tflags"]
    flags = (0 if t & T_GRID else F_NOGRID) | (F_STRETCH if t & T_STRETCH else 0) | \
        (F_BEATMAP if h["beatmap"][1] else 0) | (F_SLICE if h["chord"]["slice_len"] else 0)
    return dict(start=start, len=len(song) // BLOCK, uid=h["uid"], bpm=h["bpm"], key=h["key"],
                flags=flags, duration=round(h["frames"] / RATE), title=h["title"],
                artist=h["artist"])


def cat_entries_bytes(entries) -> bytes:
    return b"".join(cat_entry(e) for e in entries)


def cat_header(seq: int, entries, end: int) -> bytes:
    """512-byte catalog header block for `entries` (dicts) on a card whose data range ends
    at `end`."""
    if len(entries) > CAT_MAX:
        raise SongError(f"{len(entries)} catalog entries (max {CAT_MAX})")
    h = bytearray(BLOCK)
    _CAT_HDR.pack_into(h, 0, CAT_MAGIC, seq & 0xFFFFFFFF, len(entries), CAT_VERSION, DATA, end,
                       zlib.crc32(cat_entries_bytes(entries)))
    struct.pack_into("<I", h, 28, zlib.crc32(h[:28]))
    return bytes(h)


def parse_cat_header(h: bytes, end: int):
    """dict(seq, count, entries_crc) if the header passes sprl_cat_hdr_ok, else None."""
    magic, seq, count, ver, start, dend, ecrc = _CAT_HDR.unpack_from(h, 0)
    if (end == 0 or magic != CAT_MAGIC or ver != CAT_VERSION or count > CAT_MAX or start != DATA
            or dend != end or struct.unpack_from("<I", h, 28)[0] != zlib.crc32(h[:28])):
        return None
    return dict(seq=seq, count=count, entries_crc=ecrc)


def newer(a: int, b: int) -> bool:
    return 0 < (a - b) & 0xFFFFFFFF < 0x80000000


def read_catalog(read, cap: int):
    """read(lba, n) -> bytes. Returns (active copy 0/1 or None, seq, entries). A copy counts
    only if its header passes and its entries match the header's crc; the newer wins."""
    end, best = data_end(cap), (None, 0, [])
    for c in (0, 1):
        base = CAT + c * CAT_COPY
        h = parse_cat_header(read(base, 1), end)
        if h is None:
            continue
        nb = -(-h["count"] * ENTRY // BLOCK)
        raw = read(base + 1, nb)[:h["count"] * ENTRY] if nb else b""
        if zlib.crc32(raw) != h["entries_crc"]:
            continue
        if best[0] is None or newer(h["seq"], best[1]):
            best = (c, h["seq"], [parse_cat_entry(raw[i:i + ENTRY])
                                  for i in range(0, len(raw), ENTRY)])
    return best


def inactive(active) -> int:
    """The copy a new catalog goes into: not the active one (none valid: copy A)."""
    return 1 if active == 0 else 0


def allocate(entries, nblocks: int, end: int) -> int:
    """First fit, 16-block aligned, inside [DATA, end)."""
    used = sorted((e["start"], e["start"] + e["len"]) for e in entries)
    at = DATA
    for s, t in used + [(end, end)]:
        if at + nblocks <= s:
            return at
        at = max(at, -(-t // ALIGN) * ALIGN)
    raise SongError(f"no room for {nblocks} blocks ({nblocks * BLOCK // 1048576} MiB) in the song region")


# --- IMA-ADPCM (CONTRACTS §12.3, apps/sp-1ll/engine/adpcm.c) -------------------------------
STEP = (7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55,
        60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
        337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411,
        1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
        5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
        20350, 22385, 24623, 27086, 29794, 32767)
IDX = (-1, -1, -1, -1, 2, 4, 6, 8)


def _apply(pred, idx, code):
    s = STEP[idx]
    d = s >> 3
    if code & 4:
        d += s
    if code & 2:
        d += s >> 1
    if code & 1:
        d += s >> 2
    pred = pred - d if code & 8 else pred + d
    pred = 32767 if pred > 32767 else -32768 if pred < -32768 else pred
    idx += IDX[code & 7]
    return pred, 0 if idx < 0 else 88 if idx > 88 else idx


def decode_block(blk: bytes):
    """One block -> 505 interleaved stereo frames (list of int)."""
    out = [0] * (2 * FRAMES)
    st = []
    for c in (0, 1):
        p = struct.unpack_from("<h", blk, 4 * c)[0]
        i = blk[4 * c + 2]
        if i > 88:
            raise SongError("bad ADPCM step index")
        out[c] = p
        st.append([p, i])
    for k in range(FRAMES - 1):
        b = blk[8 + k]
        st[0] = _apply(*st[0], b & 15)
        st[1] = _apply(*st[1], b >> 4)
        out[2 * k + 2], out[2 * k + 3] = st[0][0], st[1][0]
    return out


def _enc_chan(x, c, i0):
    pred, idx, err, codes = x[c], i0, 0, bytearray(FRAMES - 1)
    for k in range(1, FRAMES):
        v = x[2 * k + c]
        diff, code, s = v - pred, 0, STEP[idx]
        if diff < 0:
            code, diff = 8, -diff
        if diff >= s:
            code |= 4
            diff -= s
        if diff >= s >> 1:
            code |= 2
            diff -= s >> 1
        if diff >= s >> 2:
            code |= 1
        pred, idx = _apply(pred, idx, code)
        codes[k - 1] = code
        err += (v - pred) ** 2
    return err, codes, idx


def encode_block(x, idx):
    """505 interleaved stereo int16 frames -> (block, new idx); idx = [L, R] start centers,
    as adpcm_encode()."""
    blk = bytearray(BLOCK)
    best = []
    new = []
    for c in (0, 1):
        b = None
        for d in (-4, -2, 0, 2, 4):
            i0 = min(88, max(0, idx[c] + d))
            r = _enc_chan(x, c, i0)
            if b is None or r[0] < b[0]:
                b = (r[0], r[1], r[2], i0)
        struct.pack_into("<hBB", blk, 4 * c, x[c], b[3], 0)
        best.append(b[1])
        new.append(b[2])
    blk[8:] = bytes(l | r << 4 for l, r in zip(*best))
    return bytes(blk), new


def encode_stem(pcm) -> bytes:
    """Interleaved stereo int16 (any sequence) -> ADPCM blocks; the tail is zero-padded."""
    n = len(pcm) // 2
    out, idx = bytearray(), [0, 0]
    for f in range(0, n, FRAMES):
        x = list(pcm[2 * f:2 * (f + FRAMES)])
        x += [0] * (2 * FRAMES - len(x))
        blk, idx = encode_block(x, idx)
        out += blk
    return bytes(out)


# --- WAV + pack ----------------------------------------------------------------------------
def read_wav(path):
    """48 kHz PCM WAV -> interleaved stereo array('h')."""
    with wave.open(path, "rb") as w:
        ch, width, rate, n = w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()
        raw = w.readframes(n)
    if rate != RATE:
        raise SongError(f"{path}: {rate} Hz; resample to {RATE} Hz first (the studio does it)")
    if ch not in (1, 2) or width not in (2, 3, 4):
        raise SongError(f"{path}: want mono or stereo 16/24/32-bit PCM")
    if width == 2:
        s = array.array("h", raw)
    else:
        s = array.array("h", (int.from_bytes(raw[i + width - 2:i + width], "little", signed=True)
                              for i in range(0, len(raw), width)))
    if sys.byteorder != "little" and width == 2:
        s.byteswap()
    if ch == 1:
        st = array.array("h", bytes(len(s) * 4))
        st[0::2], st[1::2] = s, s
        s = st
    return s


def pack(stems, title="", artist="", bpm=0.0, downbeat=0, beats_per_bar=4, key=0, key_hand=False,
         roles=None, names=None, trims=None, cue=0, roll=ROLL_DEFAULT, chains=None,
         chord=None, notes=None, notes_cents=0, orig_bpm=0.0) -> bytes:
    """stems: interleaved stereo int16 arrays (1-4). bpm 0 = no grid. cue: the bar a cue
    starts the song at (0 = bar 1). roll: the roll order byte. chains: per stem a chain dict
    (chain_record), a 48-byte record or None (the default chain). chord: chord_field().
    notes: per stem the note-track bytes (note_entry per segment: 1/16 beat, or 50 ms without
    a grid) or None. orig_bpm: the stems were stretched from this BPM to bpm (the project
    tempo). Returns the song image: header block + stems (each padded to the longest) + the
    note track."""
    if not 1 <= len(stems) <= 4:
        raise SongError("want 1 to 4 stems")
    frames = max(len(s) // 2 for s in stems)
    if frames == 0:
        raise SongError("empty stems")
    data, ext, at = bytearray(), [], 1
    for i, s in enumerate(stems):
        enc = encode_stem(list(s) + [0] * (2 * frames - len(s)))
        n = len(enc) // BLOCK
        ext.append(dict(start=at, len=n, role=(roles or range(4))[i],
                        trim=(trims or [0] * 4)[i],
                        name=(names or ROLES)[i] if names or len(stems) > 1 else "mix"))
        data += enc
        at += n
    nt, notes_hdr = b"", (0, 0, 0)
    if notes and any(t is not None for t in notes):
        nt = note_track(notes, notes_cents)
        bits = sum(1 << i for i, t in enumerate(notes[:4]) if t is not None)
        notes_hdr = (at, len(nt) // BLOCK, bits | (0 if bpm else NOTES_SEG50))
    tflags = (T_GRID if bpm else 0) | (T_KEYHAND if key_hand else 0) | \
        (T_STRETCH if bpm and orig_bpm else 0)
    hdr = song_header(frames, ext, bpm=bpm, downbeat=downbeat, beats_per_bar=beats_per_bar,
                      key=key, key_conf=255 if key_hand else 0, tflags=tflags, title=title,
                      artist=artist, cue=(cue, 0, 0, 0), roll=roll, chord=chord, notes=notes_hdr,
                      orig_bpm=orig_bpm if bpm else 0,
                      chain=[chain_record(c) if isinstance(c, dict) else bytes(c or bytes(48))
                             for c in (chains or [])])
    return hdr + bytes(data) + nt


def check(song: bytes) -> dict:
    if len(song) < BLOCK or len(song) % BLOCK:
        raise SongError("a song is a whole number of 512-byte blocks")
    h = parse_song_header(song, len(song) // BLOCK)
    for i, s in enumerate(h["stems"]):
        for b in range(s["start"], s["start"] + s["len"]):
            if song[b * BLOCK + 2] > 88 or song[b * BLOCK + 6] > 88:
                raise SongError(f"stem {i + 1} block {b}: bad ADPCM step index")
    return h


# --- sim card (CONTRACTS §7 emmc.img) ------------------------------------------------------
class ImgCard:
    """emmc.img as a block device: read(lba, n), write(lba, data)."""

    def __init__(self, sim_dir):
        os.makedirs(sim_dir, exist_ok=True)
        path = os.path.join(sim_dir, "emmc.img")
        self.f = open(path, "r+b" if os.path.exists(path) else "w+b")
        if self.f.seek(0, 2) < SIM_BLOCKS * BLOCK:
            self.f.truncate(SIM_BLOCKS * BLOCK)

    def read(self, lba, n):
        self.f.seek(lba * BLOCK)
        return self.f.read(n * BLOCK)

    def write(self, lba, data):
        end = data_end(SIM_BLOCKS)
        n = len(data) // BLOCK
        ok = (DATA <= lba and lba + n <= end) or \
            (CAT <= lba and lba + n <= CAT + 2 * CAT_COPY)
        if not ok or len(data) % BLOCK:
            raise SongError(f"refused write at block {lba} (+{n})")
        self.f.seek(lba * BLOCK)
        self.f.write(data)

    def close(self):
        self.f.close()


def commit_catalog(card, entries, active, seq):
    """New catalog into the inactive copy: entries first, header last, seq + 1."""
    c = inactive(active)
    base = CAT + c * CAT_COPY
    raw = cat_entries_bytes(entries)
    if raw:
        card.write(base + 1, raw.ljust(-(-len(raw) // BLOCK) * BLOCK, b"\0"))
    card.write(base, cat_header(seq + 1 if active is not None else 1, entries,
                                data_end(SIM_BLOCKS)))


def sim_put(sim_dir: str, song: bytes) -> dict:
    """Place a checked song in <sim_dir>/emmc.img and add it to the catalog."""
    check(song)
    card = ImgCard(sim_dir)
    try:
        active, seq, entries = read_catalog(card.read, SIM_BLOCKS)
        start = allocate(entries, len(song) // BLOCK, data_end(SIM_BLOCKS))
        card.write(start, song)
        e = entry_for(song, start)
        commit_catalog(card, entries + [e], active, seq)
        return e
    finally:
        card.close()


def sim_put_set(sim_dir: str, rec: bytes) -> dict:
    """Place a set record (one block) in <sim_dir>/emmc.img as the catalog's set entry."""
    card = ImgCard(sim_dir)
    try:
        active, seq, entries = read_catalog(card.read, SIM_BLOCKS)
        start = allocate(entries, 1, data_end(SIM_BLOCKS))
        card.write(start, rec)
        e = dict(start=start, len=1, uid=zlib.crc32(rec), flags=F_SET, title="set")
        commit_catalog(card, entries + [e], active, seq)
        return e
    finally:
        card.close()


def roll_byte(order: str) -> int:
    """'vocals,other,bass,drums' -> the roll order byte (position i in bits 2i..2i+1)."""
    names = [n.strip() for n in order.split(",")]
    if sorted(names) != sorted(ROLES):
        raise SongError(f"roll order: each of {', '.join(ROLES)} once")
    return sum(ROLES.index(n) << (2 * i) for i, n in enumerate(names))


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pack", help="WAV stems -> a .sp1l song image")
    p.add_argument("wav", nargs="+", help="1-4 stems: drums bass other vocals (or one mix)")
    p.add_argument("-o", "--output", required=True)
    p.add_argument("--title", default="")
    p.add_argument("--artist", default="")
    p.add_argument("--bpm", type=float, default=0.0, help="grid tempo (default: no grid)")
    p.add_argument("--downbeat", type=int, default=0, help="first downbeat, frames")
    p.add_argument("--beats-per-bar", type=int, default=4)
    p.add_argument("--key", help="e.g. C, F#m, Bbm (set by hand)")
    p.add_argument("--cue", type=int, default=0, help="the bar a cue starts the song at (0 = bar 1)")
    p.add_argument("--roll", help="roll order, e.g. vocals,other,bass,drums "
                   "(default drums,bass,other,vocals)")
    p.add_argument("--chord", default="pad", help="chord sound: " + ", ".join(CHORD_TYPES))
    p.add_argument("--chord-param", action="append", default=[], metavar="N=V",
                   help="chord param N (0-14) = V (0-255), CONTRACTS §12.2; repeatable")
    c = sub.add_parser("check", help="validate a .sp1l and print its header")
    c.add_argument("song")
    s = sub.add_parser("sim-put", help="write .sp1l songs into a sim dir's emmc.img + catalog "
                       "(in order: the set list)")
    s.add_argument("song", nargs="+")
    s.add_argument("--sim-dir", required=True)
    s2 = sub.add_parser("sim-ls", help="list the catalog of a sim dir's emmc.img")
    s2.add_argument("--sim-dir", required=True)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "pack":
            if len(a.wav) > 4:
                raise SongError("at most 4 stems")
            song = pack([read_wav(w) for w in a.wav], title=a.title, artist=a.artist,
                        bpm=a.bpm, downbeat=a.downbeat, beats_per_bar=a.beats_per_bar,
                        key=key_byte(a.key), key_hand=bool(a.key), cue=a.cue,
                        roll=roll_byte(a.roll) if a.roll else ROLL_DEFAULT,
                        chord=chord_field(a.chord, dict(x.split("=", 1) for x in a.chord_param)))
            with open(a.output, "wb") as f:
                f.write(song)
            print(f"wrote {a.output}: {len(song) // BLOCK} blocks, uid {zlib.crc32(song[:BLOCK]):08x}")
        elif a.cmd == "sim-ls":
            card = ImgCard(a.sim_dir)
            try:
                active, seq, entries = read_catalog(card.read, SIM_BLOCKS)
            finally:
                card.close()
            print(f"catalog copy {'-AB'[1 + active] if active is not None else '-'} seq {seq}")
            for i, e in enumerate(entries):
                print(f"{i:3}  {e['title'] or '-'}  {e['bpm']:.2f} bpm  {key_name(e['key'])}  "
                      f"{e['duration']} s  block {e['start']} +{e['len']}  uid {e['uid']:08x}")
        elif a.cmd == "sim-put":
            for path in a.song:
                with open(path, "rb") as f:
                    e = sim_put(a.sim_dir, f.read())
                print(f"{path} -> {a.sim_dir}/emmc.img block {e['start']} (+{e['len']})")
        else:
            with open(a.song, "rb") as f:
                song = f.read()
            h = check(song)
            print(f"title        {h['title']}\nartist       {h['artist']}")
            print(f"frames       {h['frames']} ({h['frames'] / RATE:.1f} s)")
            print(f"bpm          {h['bpm']:.3f}" + ("" if h["tflags"] & T_GRID else " (no grid)"))
            print(f"key          {key_name(h['key'])}")
            print(f"chord        {CHORD_TYPES[h['chord']['type']] if h['chord']['type'] < len(CHORD_TYPES) else h['chord']['type']}")
            if h["notes"][1]:
                st, n, _ = h["notes"]
                nt = parse_note_track(song[st * BLOCK:(st + n) * BLOCK])
                print(f"note track   {nt['segs']} segments, stems "
                      f"{','.join(str(i + 1) for i, t in enumerate(nt['tracks']) if t is not None)}")
            for i, st in enumerate(h["stems"]):
                if st["len"]:
                    print(f"stem {i + 1}       {st['name']} ({ROLES[st['role']] if st['role'] < 4 else st['role']}) "
                          f"block {st['start']} +{st['len']}")
            print(f"uid          {h['uid']:08x}\nOK")
    except (SongError, OSError, wave.Error, EOFError, ValueError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
