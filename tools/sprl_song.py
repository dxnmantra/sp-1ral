#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build and check sp-1ll songs (docs/CONTRACTS.md §12); the Python mirror of sprl/song.h.

  sprl_song.py pack drums.wav bass.wav other.wav vocals.wav -o song.sp1l --title "t" --bpm 120 --key Am
  sprl_song.py check song.sp1l
  sprl_song.py sim-put song.sp1l --sim-dir DIR      # into the sim's emmc.img + its catalog
  sprl_song.py sim-ls --sim-dir DIR
  sprl_song.py set set.json -o set.sp1lset           # the studio's set json -> a set record
  sprl_song.py sim-put-set set.sp1lset --sim-dir DIR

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
import math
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
SONG_VERSION_STEMS = 2  # stems at different lo-fi rates (byte 198); older readers refuse it


def hot_cue_bytes(cues) -> bytes:
    """Up to 7 hot cues, beats from the downbeat (None = none) -> header bytes 36-47."""
    if len(cues) > 7:
        raise SongError("at most 7 hot cues")
    u = 0
    for k, b in enumerate(cues):
        if b is not None:
            if not 0 <= b < 8191:
                raise SongError("hot cue: a beat 0-8190")
            u |= (b + 1) << 13 * k
    return u.to_bytes(12, "little")


def hot_cue_list(h) -> list:
    u = int.from_bytes(h[36:48], "little")
    return [(u >> 13 * k & 0x1FFF) - 1 if u >> 13 * k & 0x1FFF else None for k in range(7)]


def pan_bytes(pan) -> bytes:
    """4 pans -1..1 (None = center) -> bytes 505-507: 6 bits a stem, signed -31..31."""
    u = 0
    for i, p in enumerate((list(pan or []) + [0] * 4)[:4]):
        if not -1 <= (p or 0) <= 1:
            raise SongError("pan: -1 .. 1")
        u |= (math.floor((p or 0) * 31 + 0.5) & 63) << 6 * i
    return u.to_bytes(3, "little")


def pan_list(h) -> list:
    u = int.from_bytes(h[505:508], "little")
    return [(-31 if v == 32 else v - 64 if v > 32 else v) / 31 for v in (u >> 6 * i & 63 for i in range(4))]


def lofi_list(lofi, n=4) -> list:
    """lofi as a number (every stem) or a list of 4: 0-2 = stored at 48 / 24 / 12 kHz."""
    v = list(lofi) if isinstance(lofi, (list, tuple)) else [lofi or 0] * 4
    v = [int(x or 0) for x in (v + [0] * 4)[:4]]
    if any(not 0 <= x <= 2 for x in v):
        raise SongError("lofi: 0, 1 or 2 a stem")
    return v[:n] + [0] * (4 - n) if n < 4 else v
F_BEATMAP, F_SLICE, F_HIDDEN, F_JAM, F_SET, F_NOGRID, F_STRETCH = 1, 2, 4, 8, 16, 32, 64
T_GRID, T_MANUAL, T_BPMHAND, T_KEYHAND, T_STRETCH = 1, 2, 4, 8, 16
# tempo flags bits 5-7 (a pre-stretched song; the studio's, the device does not read them): the ratio of the set
# tempo it was counted at, its place here (0, and every song packed before: 1:1)
T_RATIOS = ("1:1", "2:1", "1:2", "3:2", "2:3", "4:3", "3:4")


def ratio_name(tflags: int) -> str:
    """The ratio a pre-stretched song was counted at ("1:1" for a value past the table)."""
    return T_RATIOS[tflags >> 5] if tflags >> 5 < len(T_RATIOS) else T_RATIOS[0]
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
                chord=None, chain=None, macro=None, orig_bpm=0, notes=(0, 0, 0), lofi=0,
                pan=None, hot_cues=None, bakes=0, bake_group=0, speeds=0) -> bytes:
    """512-byte header. bakes: the baked wash's levels (byte 499; bake_table). bpm/orig_bpm in BPM (float, stored Q16.16); stems = up to 4 dicts
    (start, len, role, trim, name), blocks from the song start; notes = the note track
    (start, len, bits); lofi: a number (every stem) or 4 (per stem): 0-2 = 48 / 24 / 12 kHz.
    Stems at one rate: version 1, rate = theirs; else version 2, rate = the fastest stem's,
    byte 198 the stems' (2 bits each). pan: 4 values -1 (left) .. 1 (right), 0 = center (bytes
    505-507: 6 bits a stem, -31..31). hot_cues: up to 7 beats from the downbeat (None = no
    cue; bytes 36-47, 13 bits each: beat + 1), replacing cue[1..3]."""
    h = bytearray(BLOCK)
    sh = lofi_list(lofi, len(stems[:4]))
    used = [x for i, x in enumerate(sh) if i < len(stems) and stems[i]["len"]] or [0]
    mixed = len(set(used)) > 1
    _HEAD.pack_into(h, 0, SONG_MAGIC, SONG_VERSION_STEMS if mixed else SONG_VERSION, CODEC_IMA4,
                    RATE >> min(used), frames,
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
    h[198] = sum(x << 2 * i for i, x in enumerate(sh)) if mixed else 0
    for i, rec in enumerate((chain or [])[:4]):
        h[200 + 48 * i:248 + 48 * i] = bytes(rec).ljust(48, b"\0")[:48]
    for i, rec in enumerate((macro or [])[:4]):
        h[392 + 25 * i:417 + 25 * i] = bytes(rec).ljust(25, b"\0")[:25]
    struct.pack_into("<IHB", h, 492, *notes)
    h[499] = bakes | (bake_group & 15) << 4 if bakes else 0
    h[199] = speeds  # the baked speeds (speed_bits)
    struct.pack_into("<I", h, 500, round(orig_bpm * 65536))
    h[504] = 1 if any(sh) else 0  # the tape bed: on the master of every lo-fi song
    h[505:508] = pan_bytes(pan)
    if hot_cues is not None:
        h[36:48] = hot_cue_bytes(hot_cues)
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
        ty = n.get("type", "empty")
        r[2 + i // 2] |= (0 if ty == "granular" else NODE_TYPES.index(ty)) << (4 * (i & 1))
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
    chain (filter > color > (empty) > space, the effects' default params, all off). Type 3 was
    granular: it left the chains and reads as an empty node, off."""
    if not r[0] & 1:
        return None
    nodes = []
    for i in range(4):
        t = r[2 + i // 2] >> (4 * (i & 1)) & 15
        g = r[6 + i // 2] >> (4 * (i & 1)) & 15
        gone = t == 3 or t >= len(NODE_TYPES)
        nodes.append(dict(type="empty" if gone else NODE_TYPES[t],
                          on=bool(r[4] >> i & 1) and t != 3, params=list(r[8 + KNOBS * i:8 + KNOBS * (i + 1)]),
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
    if magic != SONG_MAGIC or ver not in (SONG_VERSION, SONG_VERSION_STEMS) or codec != CODEC_IMA4 or \
            rate not in (RATE, RATE // 2, RATE // 4) or \
            (ver == SONG_VERSION_STEMS and any((h[198] >> 2 * i & 3) == 3 for i in range(4))):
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
                orig_bpm=struct.unpack_from("<I", h, 500)[0] / 65536, uid=uid_of(h),
                lofi=(RATE // rate).bit_length() - 1, pan=pan_list(h), hot_cues=hot_cue_list(h),
                lofis=[h[198] >> 2 * i & 3 for i in range(4)] if ver == SONG_VERSION_STEMS
                else [(RATE // rate).bit_length() - 1] * 4)


# --- set record (CONTRACTS §12.4; sp-1ll engine.h) ------------------------------------------
LANE_SRC = {"off": 0, "shape": 1, "follow": 2, "random": 3, "env": 4}
LANE_BIND = {"none": 0, "vol": 1, "dj": 2, "send": 3, "blend": 4, "macro": 5, "node": 6,
             "chord": 7, "pan": 8}
SET_MAGIC, SCENE_MAGIC = b"SP1LSET1", b"SP1LSCN1"
SET_ITEMS, SET_SCENES, SCENES, SET_ITEM_MAX = 1, 9, 16, 256
ITEM_KINDS = {"none": 0, "song": 1, "scene": 2, "jam": 3}
GRIDS = ("1/4", "1/8", "1/16", "1/32", "1/4t", "1/8t", "1/16t", "1/32t")
SF_REV, SF_HALF, SF_KEEP, SF_CHAIN = 1, 2, 4, 8


def lane_record(src="shape", rate=2, triplet=False, depth=0, bind="none", slot=0, node=0,
                param=0, points=(0, 85, 170, 255), morph=255, f=(0, 0, 0)) -> bytes:
    """16 B: rate 0-7 = 4 bars .. 1/32, depth -8..8 (1/8 steps), slot 4 = all slots (a node
    binding on 4: that effect on the master, node = its type 1-6); chord: param 0 level, 1 tone."""
    if not -8 <= depth <= 8 or not 0 <= rate <= 7 or not 0 <= slot <= 4:
        raise SongError("lane out of range")
    return bytes([LANE_SRC[src], rate | (8 if triplet else 0), depth & 0xFF, LANE_BIND[bind],
                  slot, node, param, *points, morph, *f, 0])


def shape_record(points=(0, 85, 170, 255), morph=255, rate=2, triplet=False) -> bytes:
    """A saved shape, 8 B: p1-p4, morph, rate (bit 3 triplet), 0, 0."""
    return bytes([*points, morph, rate | (8 if triplet else 0), 0, 0])


def _tri(v):  # a setting: None = the device's own (0), True / first = 1, False / second = 2
    return 0 if v is None else 1 if v else 2


def settings_bytes(s=None) -> bytes:
    """Bytes 74-91 of block 0. Every key optional (absent = the device's own value)."""
    s = s or {}
    b = bytearray(18)
    b[0] = 3 if s.get("snap") == "loose" else _tri(s.get("snap"))
    b[1] = GRIDS.index(s["grid"]) + 1 if s.get("grid") else 0
    b[2] = int(s.get("late_ms", 0))
    b[3] = {None: 0, "chords": 1, "arpeggiator": 2}[s.get("rocker_hold")]
    b[4] = {None: 0, "song": 1, "track select": 2, "last touched": 3}[s.get("chord_source")]
    b[5] = _tri(s.get("pickup_hint"))
    b[6:10] = struct.pack("<I", round(s.get("project_bpm", 0) * 65536))
    b[10] = {None: 0, "stereo": 1, "mono": 2}[s.get("capture")]
    b[11] = int(s.get("nudge_ms", 0))
    b[12] = int(s.get("led_pct", 0))
    b[13] = {None: 0, "tap": 1, "track": 2}[s.get("live_tempo")]
    b[14] = _tri(s.get("charge_from_host"))
    b[15] = _tri(s.get("master_record"))
    b[16] = (key_byte(s["live_key"]) | 0x40) if s.get("live_key") else 0
    b[17] = {None: 0, "roll": 1, "all on the bar": 2, "cut": 3}[s.get("scene_transition")]
    return bytes(b)


def set_item(kind="song", uid=0, start=0, len=0, swap=None, scene=0) -> bytes:
    """A set-list item, 16 B: kind, arg (song: role swap, 2 bits per slot, 0 = none; scene:
    its index), 0, 0, u32 uid, u32 start, u32 len (a song's catalog extent)."""
    arg = scene if kind == "scene" else (sum(ROLES.index(r) << (2 * i) for i, r in enumerate(swap))
                                         if swap else 0)
    return struct.pack("<BBHIII", ITEM_KINDS[kind], arg, 0, uid, start, len)


def scene_record(slots, bpm=0.0, lead=None, loop=0, lanes=(None,) * 4) -> bytes:
    """One block. slots: 4 dicts {uid, start, len (a song's extent; len 0 = empty), stem,
    reverse, half, keep, macro, chain (48 B or None = the stem's own)}; lead slot (None = by
    majority); loop 0 keep, 1 off, 2+ on (a beat x 2^(loop - 7)); lanes: 4 lane records or None."""
    b = bytearray(512)
    b[0:8] = SCENE_MAGIC
    for n, s in enumerate(slots):
        fl = (SF_REV if s.get("reverse") else 0) | (SF_HALF if s.get("half") else 0) | \
            (SF_KEEP if s.get("keep") else 0) | (SF_CHAIN if s.get("chain") else 0)
        struct.pack_into("<IIIBBBB", b, 8 + 16 * n, s.get("uid", 0), s.get("start", 0),
                         s.get("len", 0), s.get("stem", n), fl, s.get("macro", 0), 0)
        if s.get("chain"):
            b[80 + 48 * n:128 + 48 * n] = s["chain"]
    struct.pack_into("<IBBBB", b, 72, round(bpm * 65536), 255 if lead is None else lead, loop,
                     sum(1 << i for i, x in enumerate(lanes) if x), 0)
    for i, x in enumerate(lanes):
        if x:
            b[272 + 16 * i:288 + 16 * i] = x
    b[508:] = struct.pack("<I", zlib.crc32(bytes(b[:508])))
    return bytes(b)


# set byte 95: which vol key is broken (its actions move to the other one; README "key routing")
KEY_ROUTINGS = ("stock", "vol+ out", "vol- out")
# set bytes 164-167 (0 = the default): Function + Track pad mode, the home rocker tap, the
# rocker tap and hold after a chord strike (README "pad modes"); sp-1ll 0.20.0 plays the
# modes not marked later (stem stabs, key pads, bass walk: the default for now)
PAD_MODES = ("chords", "hot cues", "loop rolls", "stem stabs", "punch pads", "key pads", "granular")
# set bytes 176, 177: the granular mode's Track 4 and its held loop (README "granular mode")
GRAIN_HOLDS = ("hold the song", "leave the song")
GRAIN_BARS = ("4 bars", "2 bars", "1 bar")
# the baked wash's layer (settings["wash"], bytes 173-175, 178-191, 479-500)
WASH_ON = ("mix", "group")  # the layer's color and space: on the whole mix, or on the wash only
# the wash's movers (settings["wash"]["movers"], bytes 501-506, 2 B each): up to 3 of shape, target,
# period (seconds, 0.3-60), amount (0-31; 0: off); none given: none
MOVER_SHAPES = ("sine", "saw", "square", "random")
MOVER_TARGETS = ("level", "pan", "filter", "space", "color", "ring")
WASH_KEYS = {"ring": ("pitch", "decay", "tone", "wet", "waves", "noise", "rate"),
             "color": ("drive", "wow", "crush", "tone", "noise"), "space": ("decay", "tone", "smear", "time", "wet")}


def _u8(v, what, hi=255):
    if not isinstance(v, int) or isinstance(v, bool) or not 0 <= v <= hi:
        raise ValueError(f"{what}: 0-{hi}")
    return v
# set bytes 192-478: the granular mode's map, 7 records of 41 B (faders 1-4, Track 1-3): flags
# (bit 0 set, bit 1 a fader: bipolar / an action: latched), then 10 targets of 4 B: param
# (255 none), zone << 4 | curve, from, to (README "granular mode")
GRAIN_PARAMS = ("playhead", "mix", "size", "pitch", "spread", "feedback", "tone",
                "bank pitch", "bank decay", "bank tone", "bank wet", "bank waves",
                "bank wave rate", "bank noise", "bank noise rate",
                "color drive", "color wow", "color crush", "color tone",
                "echo-verb mix", "echo-verb decay", "echo-verb tone", "echo-verb smear",
                "echo-verb time", "scan", "reverse", "intervals", "drift", "density", "keep")
GRAIN_TARGETS = 10
GRAIN_REC = 1 + 4 * GRAIN_TARGETS
GRAIN_CURVES = ("lin", "exp", "sq", "sqrt", "step4", "step8")


def grain_map_bytes(gmap=None) -> bytes:
    """settings["grain_map"]: up to 7 entries, None = the device's default for that control,
    else {"flag": bool, "targets": [{"param", "curve", "zone", "from", "to"}]} (10 at most)."""
    out = bytearray(7 * GRAIN_REC)
    gmap = gmap or []
    if len(gmap) > 7:
        raise SongError("grain_map: up to 7 entries (fader 1-4, track 1-3)")
    for i, m in enumerate(gmap):
        if not m:
            continue
        ts = m.get("targets") or []
        if len(ts) > GRAIN_TARGETS:
            raise SongError(f"grain_map: at most {GRAIN_TARGETS} targets a control")
        out[GRAIN_REC * i] = 1 | (2 if m.get("flag") else 0)
        for k in range(GRAIN_TARGETS):
            o = GRAIN_REC * i + 1 + 4 * k
            if k >= len(ts):
                out[o] = 255
                continue
            t = ts[k]
            zone, curve = t.get("zone") or 0, t.get("curve") or "lin"
            if (t.get("param") not in GRAIN_PARAMS or curve not in GRAIN_CURVES
                    or not 0 <= zone < 16
                    or not all(isinstance(t.get(x), int) and 0 <= t[x] <= 255 for x in ("from", "to"))):
                raise SongError(f"grain_map entry {i + 1}: target {k + 1} "
                                "(param, curve, zone 0-15, from / to 0-255)")
            out[o:o + 4] = bytes([GRAIN_PARAMS.index(t["param"]),
                                  zone << 4 | GRAIN_CURVES.index(curve), t["from"], t["to"]])
    return bytes(out)
ROCKER_TAPS = ("nothing", "cue")
FN_BRAKES = ("off", "brake")  # Function + rwd held (byte 172)
ROCKER_ARMED_TAPS = ("strum", "voicing walk", "octave", "bass walk")
ROCKER_ARMED_HOLDS = ("sustain", "ratchet")
# set byte 168: the 1/16 snap grid's off points, as the share of the 1/8 before them
SWINGS = ("straight", "54%", "58%", "62%", "66%")
# set bytes 169-171: 0 = a set from before them (it plays as it did: the first choice); a set
# packed now carries a choice, the second one unless the set says otherwise
CHORD_LAYOUTS = ("steps", "wide")  # 169: Tracks 1-4 = degrees 1 2 3 4 (pairs 5 6 7) / 1 4 5 6 (pairs 2 3 7)
CHORD_REPLACES = ("off", "other")  # 170: a sounding chord cuts the "other" stem's slot
CHORD_FADERS = ("bend", "filter")  # 171: fader 3 after a strike


def _opt(names, v, what):
    if v is None:
        return 0
    if v not in names:
        raise SongError(f"{what}: one of {', '.join(names)}")
    return names.index(v) + 1


def _opt_new(names, v, what):
    return _opt(names, names[1] if v is None else v, what)


def wash_movers(mv):
    mv = () if mv is None else mv
    if not isinstance(mv, (list, tuple)) or len(mv) > 3:
        raise ValueError("wash.movers: up to 3")
    out = bytearray(6)
    for i, m in enumerate(mv):
        per = m.get("period")
        if isinstance(per, bool) or not isinstance(per, (int, float)) or not 0.3 <= per <= 60:
            raise ValueError("wash.movers.period: 0.3-60 s")
        n = math.floor(31 * math.log(per / 0.3) / math.log(200) + 0.5)
        out[2 * i] = (_opt(MOVER_SHAPES, m.get("shape", "sine"), "wash.movers.shape")
                      | _u8(m.get("amount"), "wash.movers.amount", 31) << 3)
        out[2 * i + 1] = _opt(MOVER_TARGETS, m.get("target", "level"), "wash.movers.target") | n << 3
    return bytes(out)


def set_record(lanes=(), threshold=12, floor=0, settings=None, shapes=(), items=(),
               scenes=()) -> bytes:
    """The set record: block 0 (magic, 4 lane records (missing = off), the transient threshold
    (0.5 dB steps, 0 = +6 dB) and floor (-dBFS, 0 = 40), settings, counts, 8 shapes, the
    items' crc32, crc32 at 508), then the set list (items: set_item bytes) from block 1 and
    the scenes (scene_record bytes) from block 9. No items and no scenes: one block."""
    if len(items) > SET_ITEM_MAX or len(scenes) > SCENES or len(shapes) > 8:
        raise SongError("set: at most 256 items, 16 scenes, 8 shapes")
    lanes = list(lanes) + [lane_record("off")] * (4 - len(lanes))
    raw = b"".join(items)
    b = bytearray((SET_MAGIC + b"".join(lanes[:4]) + bytes([threshold, floor])).ljust(508, b"\0"))
    b[74:92] = settings_bytes(settings)
    struct.pack_into("<HB", b, 92, len(items), len(scenes))
    b[95] = KEY_ROUTINGS.index((settings or {}).get("key_routing") or "stock")
    st = settings or {}
    pads = "punch pads" if st.get("pads") == "fx throws" else st.get("pads")  # the 0.20.0 name
    b[164:169] = bytes([_opt(PAD_MODES, pads, "pads"),
                        _opt(ROCKER_TAPS, st.get("rocker_tap"), "rocker_tap"),
                        _opt(ROCKER_ARMED_TAPS, st.get("rocker_armed_tap"), "rocker_armed_tap"),
                        _opt(ROCKER_ARMED_HOLDS, st.get("rocker_armed_hold"), "rocker_armed_hold"),
                        _opt(SWINGS, st.get("swing"), "swing")])
    b[176:178] = bytes([_opt(GRAIN_HOLDS, st.get("grain_hold"), "grain_hold"),
                        _opt(GRAIN_BARS, st.get("grain_bars"), "grain_bars")])
    b[172] = _opt(FN_BRAKES, st.get("fn_brake"), "fn_brake")
    b[169] = _opt_new(CHORD_LAYOUTS, st.get("chord_layout"), "chord_layout")
    b[170] = _opt_new(CHORD_REPLACES, st.get("chord_replaces"), "chord_replaces")
    b[171] = _opt_new(CHORD_FADERS, st.get("chord_fader3"), "chord_fader3")
    b[192:479] = grain_map_bytes(st.get("grain_map"))
    w = st.get("wash") or {}
    # the devices' sound: wash.devices, a row a device; a json from when a device had two scenes of
    # its own (wash.scenes, two rows a device) is taken by its first. wash.second,
    # rows as wash.devices': each device's second scene is that other sound (173 = 2, the bytes
    # 185-191, 488-496, 499), else those stay 0.
    dev = w.get("devices") or {d: (r or [None])[0] for d, r in (w.get("scenes") or {}).items()}
    second = w.get("second")
    if second and not w.get("devices"):
        raise ValueError("wash.second: wash.devices too")
    b[173:176] = bytes([2 if second else 1 if dev else 0, _u8(w.get("ramp", 0), "wash.ramp", 64),
                        _u8(w.get("entry", 0), "wash.entry", 8)])
    for i, rows in enumerate((dev, second)):
        if not rows:
            continue

        def row(d):
            r = rows.get(d)
            if not isinstance(r, list) or len(r) != len(WASH_KEYS[d]):
                raise ValueError(f"wash.devices.{d}: {len(WASH_KEYS[d])} values")
            return [_u8(v, f"wash.devices.{d}") for v in r]
        b[178 + 7 * i:185 + 7 * i] = bytes(row("ring"))
        b[479 + 9 * i:488 + 9 * i] = bytes(row("color")[:4] + row("space"))
        b[497 + 2 * i] = row("color")[4]  # the color's noise
    b[500] = _opt(WASH_ON, w.get("on"), "wash.on")
    b[501:507] = wash_movers(w.get("movers"))
    for i, s in enumerate(shapes):
        b[96 + 8 * i:104 + 8 * i] = s
    struct.pack_into("<I", b, 160, zlib.crc32(raw))
    out = bytes(b) + struct.pack("<I", zlib.crc32(bytes(b)))
    if not items and not scenes:
        return out
    blocks = -(-len(raw) // BLOCK) * BLOCK
    out += raw.ljust(blocks, b"\0")
    if scenes:
        out = out.ljust(SET_SCENES * BLOCK, b"\0") + b"".join(scenes)
    return out


def set_from_json(d: dict) -> bytes:
    """The studio's set json (tools/web/sp-1ll/set.mjs) -> the record, byte for byte."""
    lane = lambda x: lane_record(**{k: (tuple(v) if isinstance(v, list) else v) for k, v in x.items()})  # noqa: E731
    scenes = []
    for sc in d.get("scenes", []):
        slots = [dict(s, chain=bytes.fromhex(s["chain"]) if s.get("chain") else None)
                 for s in sc["slots"]]
        scenes.append(scene_record(slots, sc.get("bpm", 0), sc.get("lead"), sc.get("loop", 0),
                                   [lane(x) if x else None for x in sc.get("lanes", [None] * 4)]))
    return set_record([lane(x) for x in d.get("lanes", [])], d.get("threshold", 12),
                      d.get("floor", 0), d.get("settings"),
                      [shape_record(tuple(s["points"]), s["morph"], s["rate"], s.get("triplet", False))
                       for s in d.get("shapes", [])],
                      [set_item(**i) for i in d.get("items", [])], scenes)


def parse_set_record(r: bytes) -> dict:
    """Counts, project tempo, the items and the scenes' slots (checks: magic, crcs)."""
    if r[:8] != SET_MAGIC or struct.unpack_from("<I", r, 508)[0] != zlib.crc32(r[:508]):
        raise SongError("set record: bad magic or crc")
    n, ns = struct.unpack_from("<HB", r, 92)
    raw = r[BLOCK:BLOCK + 16 * n]
    if struct.unpack_from("<I", r, 160)[0] != zlib.crc32(raw):
        raise SongError("set record: bad items crc")
    items = [dict(zip(("kind", "arg", "uid", "start", "len"),
                      struct.unpack_from("<BBxxIII", raw, 16 * i))) for i in range(n)]
    scenes = []
    for k in range(ns):
        s = r[(SET_SCENES + k) * BLOCK:(SET_SCENES + k + 1) * BLOCK]
        if s[:8] != SCENE_MAGIC or struct.unpack_from("<I", s, 508)[0] != zlib.crc32(s[:508]):
            raise SongError(f"set record: scene {k + 1} bad")
        scenes.append([dict(zip(("uid", "start", "len", "stem", "flags", "macro"),
                                struct.unpack_from("<IIIBBB", s, 8 + 16 * i))) for i in range(4)])
    return dict(items=items, scenes=scenes, project_bpm=struct.unpack_from("<I", r, 80)[0] / 65536,
                shapes=[r[96 + 8 * i:104 + 8 * i] for i in range(8)])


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


# Before sp-1ll 0.18.0 a uid was the crc32 of the whole header block, which ends in its own crc32:
# the CRC residue, the same for every song and set. A catalog read gives such an entry its
# header's crc32 (the uid now), kept at the next catalog write.
UID_OLD = 0x2144DF1C


def uid_of(block: bytes) -> int:
    """A song's (or set record's) uid: its header's crc32 of bytes 0-507, stored at 508."""
    return struct.unpack_from("<I", block, 508)[0]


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
    for e in best[2]:
        if e["uid"] == UID_OLD and not e["flags"] & F_JAM:
            e["uid"] = uid_of(read(e["start"], 1))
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


def encode_greedy(pcm, idx=(0, 0)) -> bytes:
    """Interleaved stereo int16 -> ADPCM blocks as the device's master record encodes them
    (adpcm_enc_frame): no search, the step index carried from block to block; the tail padded
    with silence."""
    out, idx = bytearray(), list(idx)
    for f in range(0, len(pcm) // 2, FRAMES):
        x = list(pcm[2 * f:2 * (f + FRAMES)])
        x += [0] * (2 * FRAMES - len(x))
        blk, codes = bytearray(BLOCK), []
        for c in (0, 1):
            struct.pack_into("<hBB", blk, 4 * c, x[c], idx[c], 0)
            _, cc, idx[c] = _enc_chan(x, c, idx[c])
            codes.append(cc)
        blk[8:] = bytes(l | r << 4 for l, r in zip(*codes))
        out += blk
    return bytes(out)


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


def _lofi(x, sh):
    """Every 2^sh frames averaged into one stored frame (song.mjs lofi, 16 bits)."""
    if not sh:
        return x
    m, n = 1 << sh, len(x) // 2
    out = []
    for k in range(0, n, m):
        j = min(k + m, n)
        for c in (0, 1):
            a = sum(x[2 * f + c] for f in range(k, j))
            out.append(max(-32768, min(32767, _round_half_up(a / (j - k)))))
    return out


def _round_half_up(v):  # JS Math.round
    return math.floor(v + 0.5)


BAKES, BAKE_TRACKS, BAKE_MAGIC = 8, 28, b"SP1LBAK2"  # levels, tracks (a track a washed stem and level)
# The baked speeds: the song speed's steps (-3 .. 3, the engine's spd_tab, Q16) a song carries
# its stems for, played at x 1. Header byte 199: bit k = SPEED_STEPS[k], bit 7 = pitch kept
# (written; the player plays tape-style tracks only).
SPEED_Q16 = {-3: 32768, -2: 43691, -1: 49152, 1: 87381, 2: 98304, 3: 131072}
SPEED_STEPS = (-3, -2, -1, 1, 2, 3)
SPEED_PITCH = 0x80


def speed_bits(steps, pitch=False) -> int:
    if any(k not in SPEED_Q16 for k in steps) or len(set(steps)) != len(steps):
        raise SongError("speeds: steps of -3 .. 3 without 0, each once")
    return sum(1 << SPEED_STEPS.index(k) for k in steps) | (SPEED_PITCH if pitch and steps else 0)


def speed_frames(n, step) -> int:
    """A track of n frames at a speed step: its frames (the step's Q16 ratio, as the player counts)."""
    q = SPEED_Q16[step]
    return (n * 65536 + q - 1) // q


def table_blocks(tracks) -> int:
    """The table's blocks for its tracks: 28 in the first, 31 in each one more."""
    return 1 + (tracks - BAKE_TRACKS + 30) // 31 if tracks > BAKE_TRACKS else 1


def speed_pad(blocks, wash_tracks, table=1) -> int:
    """The blocks left empty after the speed tracks: one where the speed tracks' blocks and the
    table's blocks past its first divide by the wash's track count (2 or more), so that a player
    that does not know byte 199 and takes all after the note track but one block for the wash
    finds a length that does not divide: no wash, never a wrong one."""
    return 1 if blocks and wash_tracks > 1 and (blocks + table - 1) % wash_tracks == 0 else 0


def speed_track(x, step):
    """Interleaved stereo int16 at x 1 -> the same at a speed step, tape-style: the player's own
    4-point Hermite (engine.c hermite) at its Q16 ratio, in doubles; song.mjs speedTrack makes
    the same samples."""
    q, n = SPEED_Q16[step], len(x) // 2
    out = []
    for j in range(speed_frames(n, step)):
        i, t = j * q >> 16, (j * q & 0xFFFF) / 65536
        for c in (0, 1):
            x0 = x[2 * (i - 1 if i else 0) + c]
            x1 = x[2 * i + c] if i < n else 0
            x2 = x[2 * i + 2 + c] if i + 1 < n else 0
            x3 = x[2 * i + 4 + c] if i + 2 < n else 0
            cc, v = 0.5 * (x2 - x0), x1 - x2
            w = cc + v
            a = w + v + 0.5 * (x3 - x1)
            b = w + a
            out.append(max(-32768, min(32767, _round_half_up(((a * t - b) * t + cc) * t + x1))))
    return out


def _given_track(g, k, stems, washes, frames):
    """A step's supplied track k (its stems as stored, then its wash tracks): refused unless the
    step has a track a stem and a wash track, each of the frames the tape-style one has."""
    gs, gw = g.get("stems") or (), g.get("wash") or ()
    if len(gs) != stems or len(gw) != washes:
        raise SongError(f"speed tracks at step {g['step']}: {len(gs)} stems and {len(gw)} wash tracks given, "
                        f"{stems} and {washes} wanted")
    t = list(gs[k] if k < stems else gw[k - stems])
    if len(t) != 2 * frames:
        raise SongError(f"speed tracks at step {g['step']}: track {k + 1} has {len(t) // 2} frames, {frames} wanted")
    return t


def bake_table(group, shift, bakes, amounts=None, speeds=()) -> bytes:
    """The baked wash's and the baked speeds' table (CONTRACTS 12.2), the song image's last
    blocks (table_blocks). bakes: a track a washed stem and level (start, len, mono), a stem's
    levels up, then the next stem's. amounts: per stem how much of it goes into the wash,
    1 .. 255 (none: all of it). speeds: the baked speeds' tracks after them (start, len, mono,
    stem, level, step: level 0 a dry stem at that step, else the wash's track of that level)."""
    washed = [n for n in range(4) if group >> n & 1]
    levels = len(bakes) // max(1, len(washed))
    rows = [(x["start"], x["len"], 1 if x.get("mono") else 0, washed[i // levels], i % levels + 1, 0)
            for i, x in enumerate(bakes)]
    rows += [(x["start"], x["len"], 1 if x.get("mono") else 0, x["stem"], x.get("level", 0), x["step"]) for x in speeds]
    out = b""
    for k in range(table_blocks(len(rows))):
        b = bytearray(BLOCK)
        part = rows[:BAKE_TRACKS] if not k else rows[BAKE_TRACKS + 31 * (k - 1):BAKE_TRACKS + 31 * k]
        if not k:
            b[0:8] = BAKE_MAGIC
            b[8], b[9], b[10], b[15] = levels, group & 15, shift, len(speeds)
            for n in range(4):
                b[11 + n] = (amounts[n] if amounts else 255) % 255 if group >> n & 1 else 0
        for i, r in enumerate(part):
            struct.pack_into("<IIBBBb", b, (0 if k else 16) + 16 * i, *r)
        struct.pack_into("<I", b, 508, zlib.crc32(b[:508]))
        out += bytes(b)
    return out


def speed_want(song: bytes):
    """The speed tracks a header names, in their order: (step, stem, level) for every stem at a
    step (level 0), then the wash's tracks at it (a washed stem's levels up, then the next)."""
    stems = [i for i in range(4) if struct.unpack_from("<I", song, 48 + 16 * i + 4)[0]]
    washed = [i for i in range(4) if song[499] >> 4 >> i & 1] if song[499] & 15 else []
    return [(k, i, lv) for b, k in enumerate(SPEED_STEPS) if song[199] >> b & 1
            for i, lv in [(i, 0) for i in stems] + [(i, lv) for i in washed for lv in range(1, (song[499] & 15) + 1)]]


def parse_bake_table(song: bytes):
    """A song image's bake table, or None: no bakes, or the table does not check out (a baked
    speed is every stem and every wash track at that step, or the table is refused)."""
    n = len(song) // BLOCK
    want = speed_want(song)
    nw = (song[499] & 15) * bin(song[499] >> 4).count("1")
    tb = table_blocks(nw + len(want))
    if n <= tb or not (song[499] & 15 or song[199] & 63):
        return None
    t = song[(n - tb) * BLOCK:]
    b = t[:BLOCK]
    if b[0:8] != BAKE_MAGIC or b[8] != song[499] & 15 or b[9] != song[499] >> 4 or b[8] > BAKES or nw > BAKE_TRACKS or \
            b[15] != len(want) or \
            any(struct.unpack_from("<I", t, k * BLOCK + 508)[0] != zlib.crc32(t[k * BLOCK:k * BLOCK + 508]) for k in range(tb)):
        return None  # (a table from before a track a stem: another magic, no bakes)
    at = [16 + 16 * i for i in range(BAKE_TRACKS)] + [BLOCK * (1 + i // 31) + 16 * (i % 31) for i in range(31 * (tb - 1))]
    rows = [dict(zip(("start", "len", "mono", "stem", "level", "step"), struct.unpack_from("<IIBBBb", t, at[i])))
            for i in range(nw + len(want))]
    bakes, speeds = [{k: v for k, v in x.items() if k != "step"} for x in rows[:nw]], rows[nw:]
    if not rows or not all(x["len"] and x["start"] >= 1 and x["start"] + x["len"] <= n - tb for x in rows) or \
            [(x["step"], x["stem"], x["level"]) for x in speeds] != want:
        return None
    return dict(group=b[9], amounts=[(b[11 + k] or 255) if b[9] >> k & 1 else 0 for k in range(4)],
                shift=b[10], levels=b[8], bakes=bakes, speeds=speeds)


def pack(stems, title="", artist="", bpm=0.0, downbeat=0, beats_per_bar=4, key=0, key_hand=False,
         roles=None, names=None, trims=None, cue=0, roll=ROLL_DEFAULT, chains=None,
         chord=None, notes=None, notes_cents=0, orig_bpm=0.0, lofi=0, pan=None,
         hot_cues=None, bakes=None, bake_group=0, bake_shift=0, bake_amounts=None, speeds=(),
         speed_pitch=False, speed_tracks=None) -> bytes:
    """stems: interleaved stereo int16 arrays (1-4). bakes: the baked wash's tracks (interleaved
    stereo int16 at the song's engine rate, 48 kHz >> bake_shift), bake_group: bit n = stem n is
    in the wash's group. speeds: the song speed's steps to bake (-3 .. 3 without 0): every stem
    and every wash track again at that speed (speed_track), after the wash's tracks (then
    speed_pad's block), all in the table. bpm 0 = no grid. cue: the bar a cue
    starts the song at (0 = bar 1). roll: the roll order byte. chains: per stem a chain dict
    (chain_record), a 48-byte record or None (the default chain). chord: chord_field().
    notes: per stem the note-track bytes (note_entry per segment: 1/16 beat, or 50 ms without
    a grid) or None. orig_bpm: the stems were stretched from this BPM to bpm (the project
    tempo). lofi: a number (every stem) or 4 (per stem), 0-2: stored at 48 / 24 / 12 kHz (each
    2^lofi frames averaged into one). pan: per stem -1..1 (0 center). Returns the song image: header block + stems (each padded
    to the longest at its rate) + the note track."""
    if not 1 <= len(stems) <= 4:
        raise SongError("want 1 to 4 stems")
    frames = max(len(s) // 2 for s in stems)
    if frames == 0:
        raise SongError("empty stems")
    data, ext, at, stored = bytearray(), [], 1, []
    for i, s in enumerate(stems):
        stored.append(_lofi(list(s) + [0] * (2 * frames - len(s)), lofi_list(lofi)[i]))
        enc = encode_stem(stored[i])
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
    bk, sext, sbits = b"", [], speed_bits(sorted(speeds), speed_pitch)
    at += len(nt) // BLOCK if bakes or speeds else 0
    bext = []
    if bakes:
        washed = bin(bake_group & 15).count("1")
        if not washed or len(bakes) % washed or len(bakes) // washed > BAKES or len(bakes) > BAKE_TRACKS:
            raise SongError(f"{len(bakes)} bake tracks for {washed} washed stems (a track a stem and level, "
                            f"{BAKES} levels and {BAKE_TRACKS} tracks at most)")
        for t in bakes:
            enc = encode_stem(list(t))
            bext.append(dict(start=at, len=len(enc) // BLOCK,
                             mono=all(t[k] == t[k + 1] for k in range(0, len(t), 2))))
            bk += enc
            at += len(enc) // BLOCK
    # the baked speeds, the steps up: every stem at a step, then the wash's tracks at it (the
    # frames the song has at the wash's rate: 24 kHz when every stem is lo-fi, as the player counts)
    wsh = 1 if all(lofi_list(lofi)[i] for i in range(len(stems))) else 0
    wf = (frames + wsh) >> wsh
    levels = len(bext) // max(1, bin(bake_group & 15).count("1"))
    wash = [(list(t) + [0] * (2 * wf))[:2 * wf] for t in bakes or ()]
    given = {g["step"]: g for g in speed_tracks or ()}
    for k in given:
        if k not in speeds:
            raise SongError(f"speed tracks for step {k}, which is not among the speeds to bake")
    for step in sorted(speeds):
        for k, (stem, level, x) in enumerate([(i, 0, x) for i, x in enumerate(stored)] +
                [([n for n in range(4) if bake_group >> n & 1][j // levels], j % levels + 1, x) for j, x in enumerate(wash)]):
            t = _given_track(given[step], k, len(stored), len(wash), speed_frames(len(x) // 2, step)) \
                if step in given else speed_track(x, step)
            enc = encode_stem(t)
            sext.append(dict(start=at, len=len(enc) // BLOCK, stem=stem, level=level, step=step,
                             mono=all(t[k] == t[k + 1] for k in range(0, len(t), 2))))
            bk += enc
            at += len(enc) // BLOCK
    bk += bytes(BLOCK * speed_pad(sum(x["len"] for x in sext), len(bext), table_blocks(len(bext) + len(sext))))
    if bext or sext:
        bk += bake_table(bake_group if bext else 0, bake_shift if bext else 0, bext, bake_amounts if bext else None, sext)
    tflags = (T_GRID if bpm else 0) | (T_KEYHAND if key_hand else 0) | \
        (T_STRETCH if bpm and orig_bpm else 0)
    hdr = song_header(frames, ext, bpm=bpm, downbeat=downbeat, beats_per_bar=beats_per_bar,
                      key=key, key_conf=255 if key_hand else 0, tflags=tflags, title=title,
                      artist=artist, cue=(cue, 0, 0, 0), roll=roll, chord=chord, notes=notes_hdr,
                      orig_bpm=orig_bpm if bpm else 0, lofi=lofi, pan=pan, hot_cues=hot_cues,
                      bakes=len(bakes) // bin(bake_group & 15).count("1") if bakes else 0, bake_group=bake_group,
                      speeds=sbits,
                      chain=[chain_record(c) if isinstance(c, dict) else bytes(c or bytes(48))
                             for c in (chains or [])])
    return hdr + bytes(data) + nt + bk


def check(song: bytes) -> dict:
    if len(song) < BLOCK or len(song) % BLOCK:
        raise SongError("a song is a whole number of 512-byte blocks")
    h = parse_song_header(song, len(song) // BLOCK)
    for i, s in enumerate(h["stems"]):
        for b in range(s["start"], s["start"] + s["len"]):
            if song[b * BLOCK + 2] > 88 or song[b * BLOCK + 6] > 88:
                raise SongError(f"stem {i + 1} block {b}: bad ADPCM step index")
    if song[499] & 15 or song[199] & 63:
        t = parse_bake_table(song)
        if t is None:
            raise SongError("the bake table does not check out (a baked speed: every stem and every wash track "
                            "at every step the header names, no other)")
        for i, s in enumerate(t["bakes"] + t["speeds"]):
            for b in range(s["start"], s["start"] + s["len"]):
                if song[b * BLOCK + 2] > 88 or song[b * BLOCK + 6] > 88:
                    raise SongError(f"bake {i + 1} block {b}: bad ADPCM step index")
        h["bakes"] = t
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
    """Place a set record in <sim_dir>/emmc.img as the catalog's set entry (an older set entry
    goes: one set at a time)."""
    card = ImgCard(sim_dir)
    try:
        active, seq, entries = read_catalog(card.read, SIM_BLOCKS)
        start = allocate(entries, len(rec) // BLOCK, data_end(SIM_BLOCKS))  # the old set kept
        card.write(start, rec)
        entries = [x for x in entries if not x["flags"] & F_SET]
        e = dict(start=start, len=len(rec) // BLOCK, uid=uid_of(rec), flags=F_SET,
                 title="set")
        commit_catalog(card, entries + [e], active, seq)
        return e
    finally:
        card.close()


POOL_DATA, POOL_JAMS = 66, 256  # CONTRACTS §12.5


def sim_put_pool(sim_dir: str, blocks: int = 4096) -> dict:
    """A blank jam pool of `blocks` in <sim_dir>/emmc.img (the device formats it on boot)."""
    card = ImgCard(sim_dir)
    try:
        active, seq, entries = read_catalog(card.read, SIM_BLOCKS)
        start = allocate(entries, blocks, data_end(SIM_BLOCKS))
        card.write(start, bytes(2 * BLOCK))  # no header copy: never formatted
        e = dict(start=start, len=blocks, uid=0, flags=F_JAM, title="jams")
        commit_catalog(card, entries + [e], active, seq)
        return e
    finally:
        card.close()


def pool_jams(read_pool) -> list:
    """The jams in a pool, oldest first: dicts of the index entry (id, start, len, flags, dur
    in 2 ms blocks, seed, ver, uid, name). read_pool(k, n) -> n blocks from pool block k."""
    best = None
    for c in (0, 1):
        h = read_pool(c, 1)
        if h[:8] == b"SP1LJPL1" and zlib.crc32(h[:508]) == struct.unpack_from("<I", h, 508)[0]:
            seq, wp, count, nxt, act = struct.unpack_from("<5I", h, 8)
            act = h[24]
            if best is None or newer(seq, best[0]):
                best = (seq, count, act, struct.unpack_from("<I", h, 28)[0])
    if best is None:
        return []
    _, count, act, icrc = best
    raw = read_pool(2 + 32 * act, max(1, -(-count * 64 // BLOCK)))[:count * 64]
    if count and zlib.crc32(raw) != icrc:
        raise ValueError("jam index: bad crc")
    out = []
    for i in range(count):
        p = raw[64 * i:64 * i + 64]
        jid, start, ln = struct.unpack_from("<3I", p)
        dur, seed, ver, uid = struct.unpack_from("<4I", p, 16)
        out.append(dict(id=jid, start=start, len=ln, flags=p[13], dur=dur, seed=seed, ver=ver,
                        uid=uid, name=_untext(p[32:48])))
    return out


def sim_jams(sim_dir: str):
    """(pool entry, jams) of the sim card's pool, or (None, [])."""
    card = ImgCard(sim_dir)
    try:
        _, _, entries = read_catalog(card.read, SIM_BLOCKS)
        pe = next((x for x in entries if x["flags"] & F_JAM), None)
        return pe, pool_jams(lambda k, n: card.read(pe["start"] + k, n)) if pe else []
    finally:
        card.close()


def jam_audio(jam: bytes) -> bytes:
    """A jam's blocks (CONTRACTS §12.5) -> its master recording's ADPCM blocks, in order: each
    log block's head names the audio blocks after it (u16 at 6, bits 9-15)."""
    jid, out, p, k = struct.unpack_from("<I", jam, 12)[0] & 0xFFFF, bytearray(), 2, 0
    n_blk = len(jam) // BLOCK
    while p < n_blk:
        i, seq, _, used = struct.unpack_from("<4H", jam, p * BLOCK)
        n = used >> 9
        if i != jid or seq != k & 0xFFFF or used & 0x1FF > 504 or p + 1 + n > n_blk:
            break
        out += jam[(p + 1) * BLOCK:(p + 1 + n) * BLOCK]
        p, k = p + 1 + n, k + 1
    return bytes(out)


def recording_pcm(audio: bytes):
    """Master recording blocks -> interleaved stereo int16 (list); dropped blocks (u16 at bytes
    3 + 7 of the block after them) as silence."""
    pcm = []
    for i in range(0, len(audio), BLOCK):
        b = audio[i:i + BLOCK]
        pcm += [0] * (2 * FRAMES * (b[3] | b[7] << 8))
        pcm += decode_block(b)
    return pcm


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
    p.add_argument("--speeds", default="", help="the song speed's steps to bake, e.g. -1,2 "
                   "(-3 .. 3 without 0: every stem again at that speed, played at x 1)")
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
    s3 = sub.add_parser("set", help="the studio's set json -> a set record (.sp1lset)")
    s3.add_argument("json")
    s3.add_argument("-o", "--output", required=True)
    s4 = sub.add_parser("sim-put-set", help="write a .sp1lset into a sim dir as its set entry")
    s4.add_argument("set")
    s4.add_argument("--sim-dir", required=True)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "set":
            import json
            with open(a.json) as f:
                rec = set_from_json(json.load(f))
            p = parse_set_record(rec)
            with open(a.output, "wb") as f:
                f.write(rec)
            print(f"wrote {a.output}: {len(rec) // BLOCK} blocks, {len(p['items'])} items, "
                  f"{len(p['scenes'])} scenes")
        elif a.cmd == "sim-put-set":
            with open(a.set, "rb") as f:
                rec = f.read()
            parse_set_record(rec) if len(rec) > BLOCK else None
            e = sim_put_set(a.sim_dir, rec)
            print(f"{a.set} -> {a.sim_dir}/emmc.img block {e['start']} (+{e['len']})")
        elif a.cmd == "pack":
            if len(a.wav) > 4:
                raise SongError("at most 4 stems")
            song = pack([read_wav(w) for w in a.wav], title=a.title, artist=a.artist,
                        bpm=a.bpm, downbeat=a.downbeat, beats_per_bar=a.beats_per_bar,
                        key=key_byte(a.key), key_hand=bool(a.key), cue=a.cue,
                        speeds=[int(x) for x in a.speeds.split(",") if x],
                        roll=roll_byte(a.roll) if a.roll else ROLL_DEFAULT,
                        chord=chord_field(a.chord, dict(x.split("=", 1) for x in a.chord_param)))
            with open(a.output, "wb") as f:
                f.write(song)
            print(f"wrote {a.output}: {len(song) // BLOCK} blocks, uid {uid_of(song):08x}")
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
            if h["tflags"] & T_STRETCH:
                print(f"stretched    from {h['orig_bpm']:.3f} bpm, counted {ratio_name(h['tflags'])}")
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
    except (SongError, OSError, wave.Error, EOFError, ValueError, KeyError, TypeError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
