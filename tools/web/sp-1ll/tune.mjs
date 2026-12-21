// SPDX-License-Identifier: Apache-2.0
// sp-1ll's device tuning record (apps/sp-1ll/engine/tune.h; the Python mirror is tools/sprl_tune.py)
// and its app-store record (sprl/store.h, CONTRACTS §11), reached through the installer's STORE_READ /
// STORE_WRITE (proto 5, ../sprl.js). No DOM: the page (page.mjs) and node tests share it.
import { crc32 } from "./song.mjs";

export const VERSION = 1;
// [name, default, min, max, units]: tune.h SP1LL_TUNE_FIELDS, same order (fields only append)
export const FIELDS = [
  ["track_mv_1", 190, 40, 340, "mV"], ["track_mv_2", 357, 207, 507, "mV"], ["track_mv_3", 506, 356, 656, "mV"],
  ["track_mv_4", 645, 495, 795, "mV"], ["track_mv_5", 766, 616, 916, "mV"], ["track_mv_6", 876, 726, 1026, "mV"],
  ["track_mv_7", 975, 825, 1125, "mV"], ["track_mv_8", 1073, 923, 1223, "mV"], ["track_mv_9", 1156, 1006, 1306, "mV"],
  ["track_mv_10", 1235, 1085, 1385, "mV"], ["track_mv_11", 1309, 1159, 1459, "mV"], ["track_mv_12", 1374, 1224, 1524, "mV"],
  ["track_mv_13", 1437, 1287, 1587, "mV"], ["track_mv_14", 1495, 1345, 1645, "mV"], ["track_mv_15", 1547, 1397, 1697, "mV"],
  ["play_mv_1", 1600, 1450, 1750, "mV"], ["play_mv_2", 1646, 1496, 1796, "mV"], ["play_mv_3", 1687, 1537, 1837, "mV"],
  ["play_mv_4", 1771, 1621, 1921, "mV"],
  ["rwd_mv_lo", 355, 155, 555, "mV"], ["rwd_mv_hi", 441, 241, 641, "mV"], ["vdn_mv_lo", 638, 438, 838, "mV"],
  ["vdn_mv_hi", 793, 593, 993, "mV"], ["fwd_mv_lo", 1064, 864, 1264, "mV"], ["fwd_mv_hi", 1321, 1121, 1521, "mV"],
  ["vup_mv_lo", 1598, 1398, 1798, "mV"], ["vup_mv_hi", 1984, 1784, 2184, "mV"], ["pair_mv", 0, 0, 3300, "mV, 0 = off"],
  ["fader_full", 3701, 2000, 4095, "raw counts at the top"], ["fader_offset", 0, 0, 400, "raw counts at the bottom"],
  ["deadband", 2, 1, 32, "of 1023"], ["flush_ms", 50, 8, 500, "ms: a change inside the deadband is sent"],
  ["scan_ms", 8, 4, 20, "ms: fader and ladder scan period"], ["settle_ms", 24, 0, 200, "ms: faders frozen after a ladder key"],
  ["rocker_faders", 1, 0, 1, "1 = faders read under rwd / fwd"], ["sag_k", 1780, 0, 20000, "1e-5: rail sag gain K"],
  ["sag_a", 3604, 2000, 4095, "raw counts: ladder divider A"], ["sag_r_fwd", 1216, 0, 3500, "raw counts: fwd load r"],
  ["sag_r_rwd", 403, 0, 3500, "raw counts: rwd load r"],
  ["budget_pct", 85, 50, 95, "% of the CPU"], ["cy_overhead", 339, 0, 1333, "cycles/frame"],
  ["cy_voice", 95, 0, 1333, "cycles/frame: a voice at 1.0x"], ["cy_resample", 225, 0, 1333, "cycles/frame: a resampling voice"],
  ["cy_xfade", 152, 0, 1333, "cycles/frame: a crossfading voice at 1.0x"], ["cy_cut", 10, 0, 1333, "cycles/frame: a voice cut to silence"],
  ["cy_filter", 55, 0, 1333, "cycles/frame"], ["cy_scoop", 55, 0, 1333, "cycles/frame"], ["cy_mids", 60, 0, 1333, "cycles/frame"],
  ["cy_color", 165, 0, 1333, "cycles/frame"], ["cy_verb", 220, 0, 1333, "cycles/frame"], ["cy_wah", 90, 0, 1333, "cycles/frame"],
  ["cy_duck", 45, 0, 1333, "cycles/frame"], ["cy_brep", 390, 0, 1333, "cycles/frame: beat repeat"], ["cy_send", 8, 0, 1333, "cycles/frame"],
  ["cy_blend", 50, 0, 1333, "cycles/frame"], ["cy_lr2", 100, 0, 1333, "cycles/frame"], ["cy_lr4", 120, 0, 1333, "cycles/frame"],
  ["emmc_bus", 2, 0, 2, "0 bit-bang, 1 SPIM 16 MHz, 2 SPIM 32 MHz"], ["read_seed", 900, 100, 4000, "blocks/s until a rate is measured"],
  ["late_ms", 30, 0, 60, "ms: snap late window"], ["glide_min_ms", 30, 10, 100, "ms: shortest fader glide"],
  ["led_1", 0, 0, 7, "Track 1 LED output"], ["led_2", 1, 0, 7, "Track 2 LED output"], ["led_3", 2, 0, 7, "Track 3 LED output"],
  ["led_4", 3, 0, 7, "Track 4 LED output"], ["led_5", 4, 0, 7, "Play 1 (top) LED output"], ["led_6", 5, 0, 7, "Play 2 LED output"],
  ["led_7", 6, 0, 7, "Play 3 LED output"], ["led_8", 7, 0, 7, "Play 4 (bottom) LED output"],
  ["cy_shift", 245, 0, 1333, "cycles/frame: whammy, one interval"], ["cy_shift2", 165, 0, 1333, "cycles/frame: whammy, a 2nd interval"],
  ["cy_grain", 270, 0, 1333, "cycles/frame: granular, 8 grains + its loop"], ["cy_warp", 10, 0, 1333, "unused since 0.17.0 (was granular warp)"], ["cy_gsrc", 3, 0, 1333, "cycles/frame: granular from another source"],
  ["grain_mono", 0, 0, 1, "unused since 0.17.0 (the window is 1 s mono)"],
  ["cy_pad", 320, 0, 1333, "cycles/frame: chord pad, 4 tones"], ["cy_pluck", 155, 0, 1333, "cycles/frame: chord pluck, 4 strings"],
  ["cy_harm", 300, 0, 1333, "cycles/frame: chord stem harmonizer, 3 copies"], ["cy_sarp", 78, 0, 1333, "cycles/frame: chord stem arpeggio"],
  ["rd_req_us", 130, 0, 2500, "us: eMMC read CPU per request"], ["rd_blk_us", 120, 0, 2500, "us: eMMC read CPU per block"],
  ["mac_pickup", 20, 2, 200, "of 1023: a Function macro waits for this move"],
  ["cy_brake_tape", 60, 0, 1333, "cycles/frame: brake, tape (the bus resampler)"], ["cy_brake_crush", 50, 0, 1333, "cycles/frame: brake, crush"],
  ["cy_brake_wash", 130, 0, 1333, "cycles/frame: brake, wash"], ["brake_style", 0, 0, 15, "0 tape, 1 crush, 2 wash (others: tape)"],
  ["cy_up", 16, 0, 1333, "cycles/frame: 24 -> 48 kHz upsampler (lo-fi mix)"],
  ["cy_vdec", 16, 0, 1333, "cycles/frame: a lo-fi voice's decode (not halved at 24 kHz)"],
  ["lofi_24k", 1, 0, 1, "1 = a lo-fi mix runs at 24 kHz (0: always 48 kHz)"],
  ["cy_midi", 12, 0, 1333, "cycles/frame: a USB-MIDI clock while it holds the tempo"],
  ["bed_lvl", 2866, 0, 5732, "tape bed level on a lo-fi song: 0 off, 2866 = about -46 dBFS rms, 5732 = -40"],
];
export const N = FIELDS.length;
export const I = Object.fromEntries(FIELDS.map((f, i) => [f[0], i]));
// the page's sections: [title, first field, last field]
export const GROUPS = [["ladders", "track_mv_1", "pair_mv"], ["faders, scan", "fader_full", "sag_r_rwd"],
  ["cpu", "budget_pct", "cy_lr4"], ["emmc", "emmc_bus", "read_seed"], ["timing, leds", "late_ms", "led_8"],
  ["whammy, granular", "cy_shift", "grain_mono"], ["chords", "cy_pad", "cy_sarp"], ["emmc cpu", "rd_req_us", "rd_blk_us"],
  ["macros", "mac_pickup", "mac_pickup"], ["brake", "cy_brake_tape", "brake_style"], ["24 khz mix", "cy_up", "lofi_24k"],
  ["usb midi", "cy_midi", "cy_midi"], ["tape bed", "bed_lvl", "bed_lvl"]];
export const OK = 0, CLAMPED = 1, BAD = 2, NONE = 3; // tune.h SP1LL_TUNE_*
export const STATUS = ["ok", "clamped", "bad", "none"];
const GAP = 20, PAIR_GAP = 80; // tune.c: mV between levels, pair to keys

export class TuneError extends Error {}

export const defaults = () => FIELDS.map((f) => f[1]);

export function pack(v) {
  const b = new Uint8Array(8 + 2 * N), d = new DataView(b.buffer);
  d.setUint16(0, VERSION, true); d.setUint16(2, N, true);
  v.forEach((x, i) => d.setUint16(4 + 2 * i, x, true));
  d.setUint32(4 + 2 * N, crc32(b.subarray(0, 4 + 2 * N)), true);
  return b;
}

/** Why v fails sp1ll_tune_sane() (every field in range assumed), or "" if it passes. */
export function insane(v) {
  const n = (i) => FIELDS[i][0];
  for (let i = I.track_mv_2; i <= I.track_mv_15; i++) if (v[i] < v[i - 1] + GAP) return `${n(i)} must be at least ${GAP} mV above ${n(i - 1)}`;
  if (v[I.play_mv_1] <= v[I.track_mv_15]) return "play_mv_1 must be above track_mv_15 (all four tracks)";
  for (let i = I.play_mv_2; i <= I.play_mv_4; i++) if (v[i] <= v[i - 1]) return `${n(i)} must be above ${n(i - 1)}`;
  for (let k = 0; k < 4; k++) { // rwd, vol-, fwd, vol+
    const lo = I.rwd_mv_lo + 2 * k;
    if (v[lo] > v[lo + 1]) return `${n(lo)} must not be above ${n(lo + 1)}`;
    if (k && v[lo] < v[lo - 1] + GAP) return `${n(lo)} must be at least ${GAP} mV above ${n(lo - 1)}`;
  }
  const pair = v[I.pair_mv];
  if (pair && pair < PAIR_GAP) return `pair_mv must be 0 (off) or at least ${PAIR_GAP} mV`;
  for (let i = I.rwd_mv_lo; pair && i <= I.vup_mv_hi; i++) if (Math.abs(pair - v[i]) < PAIR_GAP) return `pair_mv must be at least ${PAIR_GAP} mV from ${n(i)}`;
  for (const r of ["sag_r_fwd", "sag_r_rwd"]) if (v[I[r]] >= v[I.sag_a]) return `${r} must be below sag_a`;
  const leds = v.slice(I.led_1, I.led_8 + 1);
  if (new Set(leds).size !== 8 || leds.some((x) => x > 7)) return "led_1..led_8 must use each LED output 0-7 once";
  return "";
}

/** sp1ll_tune_load() from the defaults: { status, values, why }. */
export function load(buf) {
  const d = defaults();
  if (!buf.length) return { status: NONE, values: d, why: "" };
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  if (buf.length < 8 || dv.getUint16(0, true) !== VERSION) return { status: BAD, values: d, why: "not a version 1 record" };
  const cnt = dv.getUint16(2, true);
  if (buf.length < 8 + 2 * cnt) return { status: BAD, values: d, why: "bad length" };
  if (crc32(buf.subarray(0, 4 + 2 * cnt)) !== dv.getUint32(4 + 2 * cnt, true)) return { status: BAD, values: d, why: "bad crc" };
  // 0 fields: sp-1ll's own record (the device draws follow it, as they may any record)
  if (!cnt) return { status: NONE, values: d, why: "" };
  const r = d.slice();
  let clamped = false;
  for (let i = 0; i < Math.min(cnt, N); i++) {
    const x = dv.getUint16(4 + 2 * i, true);
    r[i] = Math.min(Math.max(x, FIELDS[i][2]), FIELDS[i][3]);
    clamped ||= r[i] !== x;
  }
  const why = insane(r);
  if (why) return { status: BAD, values: d, why };
  return { status: clamped ? CLAMPED : OK, values: r, why: "" };
}

export const toJson = (v) => ({ version: VERSION, fields: Object.fromEntries(FIELDS.map((f, i) => [f[0], v[i]])) });

/** JSON -> values: unknown names refused, missing names = defaults. No range check (check() does). */
export function fromJson(obj) {
  if (!obj || obj.version !== VERSION || typeof obj.fields !== "object" || Array.isArray(obj.fields) || !obj.fields)
    throw new TuneError('expected {"version": 1, "fields": {...}}');
  const v = defaults();
  for (const [k, x] of Object.entries(obj.fields)) {
    if (!(k in I)) throw new TuneError(`unknown field "${k}"`);
    if (!Number.isInteger(x) || x < 0 || x > 0xFFFF) throw new TuneError(`${k}: ${JSON.stringify(x)} is not a whole number 0..65535`);
    v[I[k]] = x;
  }
  return v;
}

/** Why the record would be refused for writing (out of range, or the sanity rules), or "". */
export function problem(v) {
  for (const [i, [name, , lo, hi, units]] of FIELDS.entries()) {
    if (!Number.isInteger(v[i]) || v[i] < lo || v[i] > hi) return `${name} = ${v[i]} is outside ${lo}..${hi} (${units})`;
  }
  return insane(v);
}

// ---- the store record in sp-1ll's 64-block window (sprl/store.h, store.c) ----------------------
export const BLOCK = 512, STORE_BLOCKS = 64, STORE_COPY = 32, STORE_MAX = 31 * BLOCK;
const MAGIC = "SPRLAPP1";
const name32 = new Uint8Array(32);
new TextEncoder().encodeInto("sp-1ll", name32);
export const OWNER = crc32(name32);

/** First block of sp-1ll's window (sprl_store_window); 0 = no store. */
export const storeWindow = (cap) => (cap <= 262144 ? 0 : cap - 131072 - 32768 + 64 + (OWNER % 31) * STORE_BLOCKS);

function hdr(win, c) {
  const b = win.subarray(c * STORE_COPY * BLOCK, c * STORE_COPY * BLOCK + 28), d = new DataView(b.buffer, b.byteOffset, 28);
  const ok = String.fromCharCode(...b.subarray(0, 8)) === MAGIC && d.getUint32(8, true) === OWNER &&
    d.getUint32(16, true) <= STORE_MAX && d.getUint32(24, true) === crc32(b.subarray(0, 24));
  return ok ? { seq: d.getUint32(12, true), len: d.getUint32(16, true), crc: d.getUint32(20, true) } : null;
}

/** The copy with the newer valid header (null = none) and that header, like store.c scan(). */
export function newest(win) {
  const h = [hdr(win, 0), hdr(win, 1)];
  if (!h[0] && !h[1]) return { copy: null, h: null };
  const x = h[0] && h[1] ? (h[1].seq - h[0].seq) >>> 0 : 0;
  const copy = !h[0] ? 1 : !h[1] ? 0 : x > 0 && x < 0x80000000 ? 1 : 0;
  return { copy, h: h[copy] };
}

/** The newest valid record (empty = none): newest first, a copy whose data fails its crc falls back. */
export function record(win) {
  const { copy } = newest(win);
  for (const c of copy === null ? [] : [copy, 1 - copy]) {
    const h = hdr(win, c);
    if (!h) continue;
    const d = win.subarray((c * STORE_COPY + 1) * BLOCK, (c * STORE_COPY + 1) * BLOCK + h.len);
    if (d.length === h.len && crc32(d) === h.crc) return d.slice();
  }
  return new Uint8Array(0);
}

/** [[block offset, bytes], ...] for a save: the other copy, data (0xFF-padded) first, header last, seq + 1. */
export function savePlan(win, data) {
  if (data.length > STORE_MAX) throw new TuneError("record too long");
  const { copy, h } = newest(win), dst = copy === 0 ? 1 : 0;
  const blk = new Uint8Array(BLOCK), d = new DataView(blk.buffer);
  blk.set(new TextEncoder().encode(MAGIC));
  d.setUint32(8, OWNER, true); d.setUint32(12, h ? (h.seq + 1) >>> 0 : 1, true);
  d.setUint32(16, data.length, true); d.setUint32(20, crc32(data), true);
  d.setUint32(24, crc32(blk.subarray(0, 24)), true);
  const body = new Uint8Array(Math.ceil(data.length / BLOCK) * BLOCK).fill(0xFF);
  body.set(data);
  return [[dst * STORE_COPY + 1, body], [dst * STORE_COPY, blk]];
}

export const DELETE_PLAN = [[0, new Uint8Array(BLOCK)], [STORE_COPY, new Uint8Array(BLOCK)]]; // both headers zeroed

// ---- device flows (S = window.SPRL / require("../sprl.js")) ---------------------------------------
const readWindow = async (S, link) => {
  const a = await S.storeRead(link, 0, 32), b = await S.storeRead(link, 32, 32), w = new Uint8Array(STORE_BLOCKS * BLOCK);
  w.set(a); w.set(b, 32 * BLOCK);
  return w;
};

/** The record on the device: { status, values, why }. */
export async function read(S, link) {
  return load(record(await readWindow(S, link)));
}

/** Write values (refused unless problem() is ""), then read the record back. */
export async function write(S, link, v) {
  const why = problem(v);
  if (why) throw new TuneError(why);
  const rec = pack(v);
  for (const [off, data] of savePlan(await readWindow(S, link), rec)) await S.storeWrite(link, off, data);
  const back = record(await readWindow(S, link));
  if (back.length !== rec.length || back.some((x, i) => x !== rec[i])) throw new TuneError("the record read back differs");
}

/** Delete the record: sp-1ll runs its defaults (no nack). */
export async function reset(S, link) {
  for (const [off, data] of DELETE_PLAN) await S.storeWrite(link, off, data);
}
