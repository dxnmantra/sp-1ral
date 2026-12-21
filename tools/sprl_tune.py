#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""sp-1ll's device tuning record: the Python mirror of apps/sp-1ll/engine/tune.h.

  sprl_tune.py fields                          # every field: default, range, units
  sprl_tune.py defaults -o tune.json           # the compiled defaults as JSON
  sprl_tune.py check tune.json                 # validate like the device does
  sprl_tune.py get -o tune.json                # read the record from the installer (proto 5)
  sprl_tune.py set tune.json                   # write it (refused unless `check` passes)
  sprl_tune.py reset                           # delete it: sp-1ll runs its defaults
  sprl_tune.py sim-put tune.json --sim-dir DIR # into a native_sim emmc.img
  sprl_tune.py sim-get --sim-dir DIR

JSON: {"version": 1, "fields": {"name": value, ...}}; a missing name takes its default, an
unknown one is refused. The record lives in sp-1ll's app-store window (docs/CONTRACTS.md §11);
the installer reaches that window only (STORE_READ / STORE_WRITE, §6 proto 5). A write goes to
the copy not holding the newest record, data first, header last, seq + 1, as the app's own
save does. sp-1ll reads it at boot: a bad record (or one failing the sanity rules) runs the
defaults, a value out of range is clamped; both nack on the LEDs.

Device commands take --port, or --dry-run (the installer's C core on a fake eMMC, as
sprl_install.py). Stdlib only.
"""
import argparse
import json
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sprl_install  # noqa: E402
import sprl_song  # noqa: E402

VERSION = 1
# (name, default, min, max, units): tune.h SP1LL_TUNE_FIELDS, same order (fields only append)
FIELDS = (
    ("track_mv_1", 190, 40, 340, "mV"),
    ("track_mv_2", 357, 207, 507, "mV"),
    ("track_mv_3", 506, 356, 656, "mV"),
    ("track_mv_4", 645, 495, 795, "mV"),
    ("track_mv_5", 766, 616, 916, "mV"),
    ("track_mv_6", 876, 726, 1026, "mV"),
    ("track_mv_7", 975, 825, 1125, "mV"),
    ("track_mv_8", 1073, 923, 1223, "mV"),
    ("track_mv_9", 1156, 1006, 1306, "mV"),
    ("track_mv_10", 1235, 1085, 1385, "mV"),
    ("track_mv_11", 1309, 1159, 1459, "mV"),
    ("track_mv_12", 1374, 1224, 1524, "mV"),
    ("track_mv_13", 1437, 1287, 1587, "mV"),
    ("track_mv_14", 1495, 1345, 1645, "mV"),
    ("track_mv_15", 1547, 1397, 1697, "mV"),
    ("play_mv_1", 1600, 1450, 1750, "mV"),
    ("play_mv_2", 1646, 1496, 1796, "mV"),
    ("play_mv_3", 1687, 1537, 1837, "mV"),
    ("play_mv_4", 1771, 1621, 1921, "mV"),
    ("rwd_mv_lo", 355, 155, 555, "mV"),
    ("rwd_mv_hi", 441, 241, 641, "mV"),
    ("vdn_mv_lo", 638, 438, 838, "mV"),
    ("vdn_mv_hi", 793, 593, 993, "mV"),
    ("fwd_mv_lo", 1064, 864, 1264, "mV"),
    ("fwd_mv_hi", 1321, 1121, 1521, "mV"),
    ("vup_mv_lo", 1598, 1398, 1798, "mV"),
    ("vup_mv_hi", 1984, 1784, 2184, "mV"),
    ("pair_mv", 0, 0, 3300, "mV, 0 = off"),
    ("fader_full", 3701, 2000, 4095, "raw counts at the top"),
    ("fader_offset", 0, 0, 400, "raw counts at the bottom"),
    ("deadband", 2, 1, 32, "of 1023"),
    ("flush_ms", 50, 8, 500, "ms: a change inside the deadband is sent"),
    ("scan_ms", 8, 4, 20, "ms: fader and ladder scan period"),
    ("settle_ms", 24, 0, 200, "ms: faders frozen after a ladder key"),
    ("rocker_faders", 1, 0, 1, "1 = faders read under rwd / fwd"),
    ("sag_k", 1780, 0, 20000, "1e-5: rail sag gain K"),
    ("sag_a", 3604, 2000, 4095, "raw counts: ladder divider A"),
    ("sag_r_fwd", 1216, 0, 3500, "raw counts: fwd load r"),
    ("sag_r_rwd", 403, 0, 3500, "raw counts: rwd load r"),
    ("budget_pct", 85, 50, 95, "% of the CPU"),
    ("cy_overhead", 339, 0, 1333, "cycles/frame"),
    ("cy_voice", 95, 0, 1333, "cycles/frame: a voice at 1.0x"),
    ("cy_resample", 225, 0, 1333, "cycles/frame: a resampling voice"),
    ("cy_xfade", 152, 0, 1333, "cycles/frame: a crossfading voice at 1.0x"),
    ("cy_cut", 10, 0, 1333, "cycles/frame: a voice cut to silence"),
    ("cy_filter", 55, 0, 1333, "cycles/frame"),
    ("cy_scoop", 55, 0, 1333, "cycles/frame"),
    ("cy_mids", 60, 0, 1333, "cycles/frame"),
    ("cy_color", 165, 0, 1333, "cycles/frame"),
    ("cy_verb", 220, 0, 1333, "cycles/frame"),
    ("cy_wah", 90, 0, 1333, "cycles/frame"),
    ("cy_duck", 45, 0, 1333, "cycles/frame"),
    ("cy_brep", 390, 0, 1333, "cycles/frame: beat repeat"),
    ("cy_send", 8, 0, 1333, "cycles/frame"),
    ("cy_blend", 50, 0, 1333, "cycles/frame"),
    ("cy_lr2", 100, 0, 1333, "cycles/frame"),
    ("cy_lr4", 120, 0, 1333, "cycles/frame"),
    ("emmc_bus", 2, 0, 2, "0 bit-bang, 1 SPIM 16 MHz, 2 SPIM 32 MHz"),
    ("read_seed", 900, 100, 4000, "blocks/s until a rate is measured"),
    ("late_ms", 30, 0, 60, "ms: snap late window"),
    ("glide_min_ms", 30, 10, 100, "ms: shortest fader glide"),
    ("led_1", 0, 0, 7, "Track 1 LED output"),
    ("led_2", 1, 0, 7, "Track 2 LED output"),
    ("led_3", 2, 0, 7, "Track 3 LED output"),
    ("led_4", 3, 0, 7, "Track 4 LED output"),
    ("led_5", 4, 0, 7, "Play 1 (top) LED output"),
    ("led_6", 5, 0, 7, "Play 2 LED output"),
    ("led_7", 6, 0, 7, "Play 3 LED output"),
    ("led_8", 7, 0, 7, "Play 4 (bottom) LED output"),
    ("cy_shift", 245, 0, 1333, "cycles/frame: whammy, one interval"),
    ("cy_shift2", 165, 0, 1333, "cycles/frame: whammy, a 2nd interval"),
    ("cy_grain", 270, 0, 1333, "cycles/frame: granular, 8 grains + its loop"),
    ("cy_warp", 10, 0, 1333, "unused since 0.17.0 (was granular warp)"),
    ("cy_gsrc", 3, 0, 1333, "cycles/frame: granular from another source"),
    ("grain_mono", 0, 0, 1, "unused since 0.17.0 (the window is 1 s mono)"),
    ("cy_pad", 320, 0, 1333, "cycles/frame: chord pad, 4 tones"),
    ("cy_pluck", 155, 0, 1333, "cycles/frame: chord pluck, 4 strings"),
    ("cy_harm", 300, 0, 1333, "cycles/frame: chord stem harmonizer, 3 copies"),
    ("cy_sarp", 78, 0, 1333, "cycles/frame: chord stem arpeggio"),
    ("rd_req_us", 130, 0, 2500, "us: eMMC read CPU per request"),
    ("rd_blk_us", 120, 0, 2500, "us: eMMC read CPU per block"),
    ("mac_pickup", 20, 2, 200, "of 1023: a Function macro waits for this move"),
    ("cy_brake_tape", 60, 0, 1333, "cycles/frame: brake, tape (the bus resampler)"),
    ("cy_brake_crush", 50, 0, 1333, "cycles/frame: brake, crush"),
    ("cy_brake_wash", 130, 0, 1333, "cycles/frame: brake, wash"),
    ("brake_style", 0, 0, 15, "0 tape, 1 crush, 2 wash (others: tape)"),
    ("cy_up", 16, 0, 1333, "cycles/frame: 24 -> 48 kHz upsampler (lo-fi mix)"),
    ("cy_vdec", 16, 0, 1333, "cycles/frame: a lo-fi voice's decode (not halved at 24 kHz)"),
    ("lofi_24k", 1, 0, 1, "1 = a lo-fi mix runs at 24 kHz (0: always 48 kHz)"),
    ("cy_midi", 12, 0, 1333, "cycles/frame: a USB-MIDI clock while it holds the tempo"),
    ("bed_lvl", 2866, 0, 5732, "tape bed level on a lo-fi song: 0 off, 2866 = about -46 dBFS rms, 5732 = -40"),
)
N = len(FIELDS)
I = {f[0]: i for i, f in enumerate(FIELDS)}
OK, CLAMPED, BAD, NONE = range(4)                  # tune.h SP1LL_TUNE_*
STATUS = ("ok", "clamped", "bad", "none")
GAP, PAIR_GAP = 20, 80                              # tune.c: mV between levels, pair to keys

# --- CONTRACTS §11 app store (sprl/store.h), sp-1ll's window ------------------------------
BLOCK = 512
APP = "sp-1ll"
OWNER = zlib.crc32(APP.encode().ljust(32, b"\0"))
STORE_OFF, STORE_WINDOWS, STORE_BLOCKS, STORE_COPY = 64, 31, 64, 32
STORE_MAX = (STORE_COPY - 1) * BLOCK
STORE_MAGIC = b"SPRLAPP1"
_HDR = struct.Struct("<8sIIIII")                    # 28 B: magic, owner, seq, len, crc, hdr_crc


class TuneError(Exception):
    pass


def window(cap: int) -> int:
    """First block of sp-1ll's window (sprl_store_window); 0 = no store (card <= 128 MiB)."""
    if cap <= sprl_song.MIN_CAP:
        return 0
    area = cap - sprl_song.LIB_BLOCKS - sprl_song.AREA_BLOCKS
    return area + STORE_OFF + OWNER % STORE_WINDOWS * STORE_BLOCKS


# --- the record (tune.c) --------------------------------------------------------------------
def defaults():
    return [f[1] for f in FIELDS]


def pack(v) -> bytes:
    b = struct.pack(f"<HH{N}H", VERSION, N, *v)
    return b + struct.pack("<I", zlib.crc32(b))


def insane(v) -> str:
    """Why v fails sp1ll_tune_sane() (every field in range assumed), or '' if it passes."""
    n = [f[0] for f in FIELDS]
    for i in range(I["track_mv_2"], I["track_mv_15"] + 1):
        if v[i] < v[i - 1] + GAP:
            return f"{n[i]} must be at least {GAP} mV above {n[i - 1]}"
    if v[I["play_mv_1"]] <= v[I["track_mv_15"]]:
        return "play_mv_1 must be above track_mv_15 (all four tracks)"
    for i in range(I["play_mv_2"], I["play_mv_4"] + 1):
        if v[i] <= v[i - 1]:
            return f"{n[i]} must be above {n[i - 1]}"
    for k in range(4):   # rwd, vol-, fwd, vol+
        lo = I["rwd_mv_lo"] + 2 * k
        if v[lo] > v[lo + 1]:
            return f"{n[lo]} must not be above {n[lo + 1]}"
        if k and v[lo] < v[lo - 1] + GAP:
            return f"{n[lo]} must be at least {GAP} mV above {n[lo - 1]}"
    pair = v[I["pair_mv"]]
    if pair and pair < PAIR_GAP:
        return f"pair_mv must be 0 (off) or at least {PAIR_GAP} mV"
    for i in range(I["rwd_mv_lo"], I["vup_mv_hi"] + 1):
        if pair and abs(pair - v[i]) < PAIR_GAP:
            return f"pair_mv must be at least {PAIR_GAP} mV from {n[i]}"
    for r in ("sag_r_fwd", "sag_r_rwd"):
        if v[I[r]] >= v[I["sag_a"]]:
            return f"{r} must be below sag_a"
    if sorted(v[I["led_1"]:I["led_8"] + 1]) != list(range(8)):
        return "led_1..led_8 must use each LED output 0-7 once"
    return ""


def load(buf: bytes):
    """sp1ll_tune_load() from the defaults: (status, values, why)."""
    d = defaults()
    if not buf:
        return NONE, d, ""
    if len(buf) < 8 or struct.unpack_from("<H", buf)[0] != VERSION:
        return BAD, d, "not a version 1 record"
    cnt = struct.unpack_from("<H", buf, 2)[0]
    if len(buf) < 8 + 2 * cnt:
        return BAD, d, "bad length"
    if zlib.crc32(buf[:4 + 2 * cnt]) != struct.unpack_from("<I", buf, 4 + 2 * cnt)[0]:
        return BAD, d, "bad crc"
    if cnt == 0:  # sp-1ll's own record (its device draws follow, as they may any record)
        return NONE, d, ""
    r, clamped = list(d), False
    for i, x in enumerate(struct.unpack_from(f"<{min(cnt, N)}H", buf, 4)):
        r[i] = min(max(x, FIELDS[i][2]), FIELDS[i][3])
        clamped |= r[i] != x
    why = insane(r)
    if why:
        return BAD, d, why
    return (CLAMPED if clamped else OK), r, ""


def to_json(v) -> dict:
    return {"version": VERSION, "fields": {f[0]: x for f, x in zip(FIELDS, v)}}


def from_json(obj) -> list:
    """JSON -> values: unknown names refused, missing names = defaults. No range check."""
    if not isinstance(obj, dict) or obj.get("version") != VERSION or \
            not isinstance(obj.get("fields"), dict):
        raise TuneError('expected {"version": 1, "fields": {...}}')
    v = defaults()
    for k, x in obj["fields"].items():
        if k not in I:
            raise TuneError(f"unknown field {k!r}")
        if type(x) is not int or not 0 <= x <= 0xFFFF:
            raise TuneError(f"{k}: {x!r} is not a whole number 0..65535")
        v[I[k]] = x
    return v


def check(v):
    """What `set` writes: every field in range and the sanity rules, else TuneError."""
    for f, x in zip(FIELDS, v):
        if not f[2] <= x <= f[3]:
            raise TuneError(f"{f[0]} = {x} is outside {f[2]}..{f[3]} ({f[4]})")
    why = insane(v)
    if why:
        raise TuneError(why)


# --- the store record in a 64-block window image (store.c) ---------------------------------
def _hdr(win: bytes, c: int):
    b = win[c * STORE_COPY * BLOCK:][:_HDR.size]
    magic, owner, seq, ln, crc, hcrc = _HDR.unpack(b)
    if magic != STORE_MAGIC or owner != OWNER or ln > STORE_MAX or hcrc != zlib.crc32(b[:24]):
        return None
    return dict(seq=seq, len=ln, crc=crc)


def newest(win: bytes):
    """(copy with the newer valid header or None, its header) like store.c scan()."""
    h = [_hdr(win, 0), _hdr(win, 1)]
    if not h[0] and not h[1]:
        return None, None
    if not h[0] or not h[1]:
        c = 0 if h[0] else 1
    else:   # (int32_t)(seq1 - seq0) > 0
        c = int(0 < (h[1]["seq"] - h[0]["seq"]) & 0xFFFFFFFF < 0x80000000)
    return c, h[c]


def record(win: bytes) -> bytes:
    """The newest valid record (b'' = empty), like sprl_store_load(): newest first, a copy
    whose data fails its crc falls back to the other."""
    c, _ = newest(win)
    for k in (c, 1 - c) if c is not None else ():
        h = _hdr(win, k)
        if h:
            d = win[(k * STORE_COPY + 1) * BLOCK:][:h["len"]]
            if zlib.crc32(d) == h["crc"]:
                return d
    return b""


def save_plan(win: bytes, data: bytes):
    """[(block offset, bytes)] for sprl_store_save(): the other copy, data (0xFF-padded)
    first, header last, seq + 1."""
    if len(data) > STORE_MAX:
        raise TuneError("record too long")
    c, h = newest(win)
    dst = 1 if c == 0 else 0
    seq = 1 if h is None else (h["seq"] + 1) & 0xFFFFFFFF
    hdr = _HDR.pack(STORE_MAGIC, OWNER, seq, len(data), zlib.crc32(data), 0)[:24]
    hdr += struct.pack("<I", zlib.crc32(hdr))
    pad = -(-len(data) // BLOCK) * BLOCK
    return [(dst * STORE_COPY + 1, data.ljust(pad, b"\xFF")),
            (dst * STORE_COPY, hdr.ljust(BLOCK, b"\0"))]


DELETE_PLAN = [(0, bytes(BLOCK)), (STORE_COPY, bytes(BLOCK))]   # both headers zeroed


# --- a window: rd() -> 64 blocks, wr(block offset, data) ------------------------------------
def get(rd):
    """(status, values, why, raw record) from a window."""
    raw = record(rd())
    return (*load(raw), raw)


def put(rd, wr, v_or_raw):
    """Write a record (values: checked first; raw bytes: as given), then read it back."""
    raw = v_or_raw if isinstance(v_or_raw, (bytes, bytearray)) else None
    if raw is None:
        check(v_or_raw)
        raw = pack(v_or_raw)
    for off, data in save_plan(rd(), bytes(raw)):
        wr(off, data)
    if record(rd()) != raw:
        raise TuneError("the record read back differs")


def reset(wr):
    for off, data in DELETE_PLAN:
        wr(off, data)


class SimWindow:
    """sp-1ll's window on a native_sim emmc.img (sprl_song.ImgCard); writes stay inside it."""

    def __init__(self, sim_dir):
        self.card = sprl_song.ImgCard(sim_dir)
        self.w = window(sprl_song.SIM_BLOCKS)

    def rd(self):
        return self.card.read(self.w, STORE_BLOCKS)

    def wr(self, off, data):
        n = len(data) // BLOCK
        if len(data) % BLOCK or not (0 <= off and off + n <= STORE_BLOCKS and n):
            raise TuneError(f"refused write at window block {off} (+{n})")
        self.card.f.seek((self.w + off) * BLOCK)
        self.card.f.write(data)

    def close(self):
        self.card.close()


def sim_put(sim_dir: str, rec):
    """Write a record into <sim_dir>/emmc.img: a {name: value} dict (missing = defaults) or a
    value list, both checked, or raw record bytes (written as given, e.g. a corrupt one)."""
    if isinstance(rec, dict):
        rec = from_json({"version": VERSION, "fields": rec})
    s = SimWindow(sim_dir)
    try:
        put(s.rd, s.wr, rec)
    finally:
        s.close()


def sim_get(sim_dir: str):
    s = SimWindow(sim_dir)
    try:
        return get(s.rd)
    finally:
        s.close()


def _read_json(path):
    try:
        with open(path, encoding="utf-8") as f:
            return from_json(json.load(f))
    except json.JSONDecodeError as e:
        raise TuneError(f"{path}: {e}") from None


def _write_json(v, path):
    text = json.dumps(to_json(v), indent=1) + "\n"
    if path:
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
    else:
        sys.stdout.write(text)


def _report(status, why):
    print(f"record: {STATUS[status]}" + (f" ({why}): sp-1ll runs the defaults" if why else ""),
          file=sys.stderr)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="serial device (default: find the installer)")
    ap.add_argument("--dry-run", action="store_true",
                    help="no hardware: the installer's C core on a fake eMMC")
    ap.add_argument("--sim-state", help="--dry-run: file that keeps the fake card between runs")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("fields", help="every field: default, range, units")
    p = sub.add_parser("defaults", help="the compiled defaults as JSON")
    p.add_argument("-o", "--output")
    p = sub.add_parser("check", help="validate a JSON record")
    p.add_argument("json")
    p = sub.add_parser("get", help="read the record from the installer (proto 5)")
    p.add_argument("-o", "--output")
    p = sub.add_parser("set", help="write a JSON record to the installer")
    p.add_argument("json")
    sub.add_parser("reset", help="delete the record: sp-1ll runs its defaults")
    p = sub.add_parser("sim-put", help="write a JSON record into a sim dir's emmc.img")
    p.add_argument("json")
    p.add_argument("--sim-dir", required=True)
    p = sub.add_parser("sim-get", help="read the record from a sim dir's emmc.img")
    p.add_argument("--sim-dir", required=True)
    p.add_argument("-o", "--output")
    a = ap.parse_args(argv)
    if a.sim_state and not a.dry_run:
        ap.error("--sim-state needs --dry-run")
    close = None
    try:
        if a.cmd == "fields":
            for name, d, lo, hi, units in FIELDS:
                print(f"{name:14} {d:5}  {lo}..{hi}  {units}")
        elif a.cmd == "defaults":
            _write_json(defaults(), a.output)
        elif a.cmd == "check":
            check(_read_json(a.json))
            print("OK")
        elif a.cmd == "sim-put":
            sim_put(a.sim_dir, _read_json(a.json))
            print(f"{a.json} -> {a.sim_dir}/emmc.img block {window(sprl_song.SIM_BLOCKS)}")
        elif a.cmd == "sim-get":
            status, v, why, _ = sim_get(a.sim_dir)
            _report(status, why)
            _write_json(v, a.output)
        else:
            v = _read_json(a.json) if a.cmd == "set" else None
            if v is not None:
                check(v)   # refuse a bad record before touching the device
            link, close = (sprl_install.open_sim(a.sim_state) if a.dry_run
                           else sprl_install.open_serial(a.port))
            sprl_install.need_store(link)

            def rd():
                return sprl_install.store_read(link, 0, STORE_BLOCKS)

            def wr(off, data):
                sprl_install.store_write(link, off, data)
            if a.cmd == "get":
                status, v, why, _ = get(rd)
                _report(status, why)
                _write_json(v, a.output)
            elif a.cmd == "set":
                put(rd, wr, v)
                print("record written; sp-1ll reads it at its next start")
            else:
                reset(wr)
                print("record deleted; sp-1ll runs its defaults at its next start")
    except (TuneError, sprl_install.InstallError, sprl_song.SongError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    finally:
        if close:
            close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
