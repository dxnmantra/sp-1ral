// SPDX-License-Identifier: Apache-2.0
// sp-1ll song + catalog formats (sprl/song.h; the same offsets as tools/sprl_song.py) and the
// upload / delete flows over the installer (proto 4, ../sprl.js). No DOM: the page, the worker
// and node tests import it.
import { encodeStem, decodeStem, BLOCK, FRAMES } from "./adpcm.mjs";

export { BLOCK, FRAMES };
export const CAT = 8192, CAT_COPY = 64, DATA = 16384, GUARD = 8192, ALIGN = 16;
const LIB_BLOCKS = 131072, AREA_BLOCKS = 32768, MIN_CAP = 262144;
export const CAT_MAX = 256, ENTRY = 64, RATE = 48000;
export const F_BEATMAP = 1, F_SLICE = 2, F_HIDDEN = 4, F_JAM = 8, F_SET = 16, F_NOGRID = 32, F_STRETCH = 64;
export const T_GRID = 1, T_MANUAL = 2, T_BPMHAND = 4, T_KEYHAND = 8, T_STRETCH = 16;
export const ROLES = ["drums", "bass", "other", "vocals"];
export const ROLL_DEFAULT = 0xE4;
export const NOTES = ["c", "c#", "d", "d#", "e", "f", "f#", "g", "g#", "a", "a#", "b"];
const CAT_MAGIC = "SP1LCAT1", SONG_MAGIC = "SP1LSNG1";

// ---- crc32 (zlib) ----------------------------------------------------------------------------
const T = new Uint32Array(256);
for (let n = 0; n < 256; n++) { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1; T[n] = c >>> 0; }
export function crc32(b, crc = 0) {
  let c = ~crc;
  for (let i = 0; i < b.length; i++) c = T[(c ^ b[i]) & 0xFF] ^ (c >>> 8);
  return (c ^ 0xFFFFFFFF) >>> 0;
}

const dv = (b) => new DataView(b.buffer, b.byteOffset, b.byteLength);
const enc = new TextEncoder();
const putText = (b, off, s, n) => { // UTF-8 cut at a character boundary to at most n bytes
  let t = enc.encode(s || "");
  while (t.length > n) { s = [...s].slice(0, -1).join(""); t = enc.encode(s); }
  b.set(t, off);
};
const getText = (b, off, n) => {
  let e = off + n;
  while (e > off && !b[e - 1]) e--;
  return new TextDecoder().decode(b.subarray(off, e));
};
const q16 = (bpm) => Math.round(bpm * 65536) >>> 0;
const ascii = (b, off, n) => String.fromCharCode(...b.subarray(off, off + n));

/** End (exclusive) of the song data range for a card of `cap` blocks; 0 = no region. */
export function dataEnd(cap) {
  if (cap <= MIN_CAP) return 0;
  const area = cap - LIB_BLOCKS - AREA_BLOCKS;
  return area > DATA + GUARD ? area - GUARD : 0;
}

/** "Am", "c#", "F#m", "bb" -> tonic | 0x80 if minor; "" -> 0. */
export function keyByte(name) {
  if (!name) return 0;
  let n = name.trim().toLowerCase();
  const minor = n.endsWith("m");
  if (minor) n = n.slice(0, -1);
  n = { db: "c#", eb: "d#", gb: "f#", ab: "g#", bb: "a#" }[n] || n;
  const i = NOTES.indexOf(n);
  if (i < 0) throw new Error(`key ${name}: want e.g. c, f#, bbm`);
  return i | (minor ? 0x80 : 0);
}
export const keyName = (k) => NOTES[(k & 15) < 12 ? k & 15 : 0] + (k & 0x80 ? "m" : "");

// ---- chord sound, note track, chain record (sprl_song.py's twins) -------------------------------
export const CHORD_TYPES = ["pad", "pluck", "slice", "harmonizer", "arpeggio", "sample", "sample-streamed"];
export const NOTES_MAGIC = "SP1LNTK1", NOTES_NONE = 15, NOTES_SEG50 = 0x10;

/** The chord sound: a type name and params {index 0-14: value 0-255} (0 = default). */
export function chordField(kind = "pad", params = {}) {
  const p = new Uint8Array(15);
  for (const [k, v] of Object.entries(params)) {
    if (!(+k >= 0 && +k < 15 && Number.isInteger(+k)) || !(v >= 0 && v <= 255 && Number.isInteger(v))) throw new Error(`chord param ${k}=${v}: index 0-14, value 0-255`);
    p[+k] = v;
  }
  const type = CHORD_TYPES.indexOf(kind);
  if (type < 0) throw new Error(`chord type: one of ${CHORD_TYPES.join(", ")}`);
  return { type, params: p };
}

/** One segment's byte: pitch class 0-11 (null = no note), confidence 0-7. */
export const noteEntry = (pc, conf = 7) => (pc === null || pc === undefined ? NOTES_NONE : (((pc % 12) + 12) % 12) | (Math.max(0, Math.min(7, conf)) << 4));

/** The note-track extent: tracks = per stem (up to 4) segment bytes or null; padded with no-note to
 *  the longest. Block 0 (magic, segments, cents, per stem start + length, crc32 of the body), then
 *  each analyzed stem's bytes from a block boundary. */
export function noteTrack(tracks, cents = 0) {
  const segs = Math.max(0, ...tracks.filter(Boolean).map((t) => t.length)), parts = [], ext = [];
  let at = 1;
  tracks.slice(0, 4).forEach((t, i) => {
    if (!t) return;
    if (t.some((x) => x > 0x7F)) throw new Error("note entry: bit 7 must be 0");
    const n = Math.max(1, Math.ceil(segs / BLOCK)), b = new Uint8Array(n * BLOCK).fill(NOTES_NONE);
    b.set(t);
    parts.push(b); ext[i] = [at, n]; at += n;
  });
  const out = new Uint8Array(at * BLOCK), d = dv(out);
  out.set(enc.encode(NOTES_MAGIC), 0); d.setUint32(8, segs, true); d.setInt8(12, cents);
  for (let i = 0; i < 4; i++) if (ext[i]) { d.setUint16(16 + 4 * i, ext[i][0], true); d.setUint16(18 + 4 * i, ext[i][1], true); }
  let off = BLOCK;
  for (const p of parts) { out.set(p, off); off += p.length; }
  d.setUint32(32, crc32(out.subarray(BLOCK)), true);
  return out;
}

export function parseNoteTrack(ext) {
  if (ext.length < BLOCK || ascii(ext, 0, 8) !== NOTES_MAGIC) throw new Error("note track: bad magic");
  const d = dv(ext), segs = d.getUint32(8, true);
  if (crc32(ext.subarray(BLOCK)) !== d.getUint32(32, true)) throw new Error("note track: crc32 mismatch");
  const tracks = [0, 1, 2, 3].map((i) => {
    const st = d.getUint16(16 + 4 * i, true), n = d.getUint16(18 + 4 * i, true);
    if (st && (st + n) * BLOCK > ext.length) throw new Error(`note track: stem ${i + 1} outside the extent`);
    return st ? ext.slice(st * BLOCK, st * BLOCK + segs) : null;
  });
  return { segs, cents: d.getInt8(12), tracks };
}

export const NODE_TYPES = ["empty", "filter", "color", "granular", "space", "auto-wah", "whammy"];
export const CROSSOVERS = ["off", "lr2", "lr4"];
export const KNOBS = 9; // page 1 f1-f4, page 2 f1-f4, vol

/** A chain { nodes: 4 x { type, on, params[9], grid }, split, crossover, freq, blend, capture, texture, tag }
 *  as its 48-byte record (custom). texture: granular's, u8, 2 bits each (TEXTURE in chains.mjs). */
export function chainRecord(c) {
  const r = new Uint8Array(48), nodes = [...(c.nodes || []), {}, {}, {}, {}].slice(0, 4);
  r[0] = 1 | CROSSOVERS.indexOf(c.crossover || "off") << 1 | ((c.split || 0) & 7) << 3;
  r[1] = c.freq || 0;
  nodes.forEach((n, i) => {
    r[2 + (i >> 1)] |= (n.type === "granular" ? 0 : NODE_TYPES.indexOf(n.type || "empty")) << (4 * (i & 1)); // granular left the chains
    if (n.on) r[4] |= 1 << i;
    r[6 + (i >> 1)] |= ((n.grid ?? 1) & 15) << (4 * (i & 1));
    r.set([...(n.params || []), 0, 0, 0, 0, 0, 0, 0, 0, 0].slice(0, KNOBS), 8 + KNOBS * i);
  });
  r[5] = c.blend ?? 255; r[44] = c.capture || 0; r[45] = c.texture || 0;
  dv(r).setUint16(46, c.tag || 0, true);
  return r;
}

/** The record as a chain; null = not custom (the default chain). */
export function parseChainRecord(r) {
  if (!(r[0] & 1)) return null;
  const nodes = [0, 1, 2, 3].map((i) => {
    const t = r[2 + (i >> 1)] >> (4 * (i & 1)) & 15, g = r[6 + (i >> 1)] >> (4 * (i & 1)) & 15;
    return { type: t === 3 ? "empty" : NODE_TYPES[t] || "empty", on: t !== 3 && !!(r[4] >> i & 1), params: [...r.subarray(8 + KNOBS * i, 8 + KNOBS * (i + 1))], grid: g <= 5 ? g : 1 };
  });
  const xo = r[0] >> 1 & 3;
  return { nodes, split: Math.min(r[0] >> 3 & 7, 4), crossover: CROSSOVERS[xo < 3 ? xo : 0], freq: r[1], blend: r[5], capture: r[44], texture: r[45], tag: dv(r).getUint16(46, true) };
}

// ---- song header (512 B) ---------------------------------------------------------------------
/** h: { frames, stems: [{start, len, role, trim, name}], bpm, downbeat, beats_per_bar, key,
 *  key_conf, tflags, cue, title, artist, roll, chord ({type, params}), chains (4 x 48 B or null),
 *  macros (4 x 25 B or null), notes ([start, len, bits]), orig_bpm }. The beat map stays 0. */
/** Up to 7 hot cues, beats from the downbeat (null = none) -> header bytes 36-47: 13 bits each, beat + 1
 *  (sprl_song.hot_cue_bytes); they replace cue[1..3]. */
export function hotCueBytes(cues) {
  if (cues.length > 7) throw new Error("at most 7 hot cues");
  let u = 0n;
  cues.forEach((b, k) => {
    if (b === null || b === undefined) return;
    if (!(b >= 0 && b < 8191)) throw new Error("hot cue: a beat 0-8190");
    u |= BigInt(b + 1) << BigInt(13 * k);
  });
  return [...Array(12)].map((_, i) => Number(u >> BigInt(8 * i) & 255n));
}
const hotCueList = (b) => {
  let u = 0n;
  for (let i = 11; i >= 0; i--) u = u << 8n | BigInt(b[36 + i]);
  return [...Array(7)].map((_, k) => { const v = Number(u >> BigInt(13 * k) & 0x1FFFn); return v ? v - 1 : null; });
};

/** 4 pans -1 (left) .. 1 (right), 0 = center -> header bytes 505-507: 6 bits a stem, -31..31 (sprl_song.pan_bytes). */
export function panBytes(pan = []) {
  let u = 0;
  for (let i = 0; i < 4; i++) {
    const p = pan[i] || 0;
    if (!(p >= -1 && p <= 1)) throw new Error("pan: -1 .. 1");
    u |= (Math.floor(p * 31 + 0.5) & 63) << 6 * i;
  }
  return [u & 255, u >> 8 & 255, u >> 16 & 255];
}
const panList = (b) => { const u = b[505] | b[506] << 8 | b[507] << 16; return [0, 1, 2, 3].map((i) => { const v = u >> 6 * i & 63; return (v === 32 ? -31 : v > 32 ? v - 64 : v) / 31; }); };

/** lofi as a number (every stem) or an array of 4 (per stem), 0-2 = 48 / 24 / 12 kHz -> 4 numbers. */
export const lofiList = (lofi) => [0, 1, 2, 3].map((i) => (Array.isArray(lofi) ? lofi[i] : lofi) || 0);

export function songHeader(h) {
  const b = new Uint8Array(BLOCK), d = dv(b), sh = lofiList(h.lofi);
  // stems at one rate: version 1 (any sp-1ll); else version 2: the fastest stem's rate, byte 198 per stem
  const used = sh.filter((_, i) => h.stems[i]?.len), mixed = new Set(used).size > 1;
  b.set(enc.encode(SONG_MAGIC), 0);
  d.setUint16(8, mixed ? 2 : 1, true); d.setUint16(10, 0, true); d.setUint32(12, RATE >> (used.length ? Math.min(...used) : 0), true);
  b[198] = mixed ? sh.reduce((a, x, i) => a | x << 2 * i, 0) : 0;
  d.setUint32(16, h.frames, true); d.setUint32(20, q16(h.bpm || 0), true); d.setUint32(24, h.downbeat || 0, true);
  b[28] = h.beats_per_bar ?? 4; b[29] = h.key || 0; b[30] = h.key_conf || 0; b[31] = h.tflags || 0;
  (h.cue || [0, 0, 0, 0]).forEach((c, i) => d.setUint32(32 + 4 * i, c, true));
  h.stems.slice(0, 4).forEach((s, i) => {
    const o = 48 + 16 * i;
    d.setUint32(o, s.start, true); d.setUint32(o + 4, s.len, true);
    b[o + 8] = s.role ?? i; d.setInt8(o + 9, s.trim || 0); putText(b, o + 10, s.name, 6);
  });
  if (h.chord) { b[120] = h.chord.type; b.set([...h.chord.params].slice(0, 15), 121); }
  putText(b, 152, h.title, 28); putText(b, 180, h.artist, 16); b[196] = h.roll ?? ROLL_DEFAULT; b[197] = (h.mono || 0) & 15; b[199] = h.speeds || 0; /* the baked speeds (speedBits) */
  (h.chains || []).slice(0, 4).forEach((r, i) => r && b.set([...r].slice(0, 48), 200 + 48 * i));
  (h.macros || []).slice(0, 4).forEach((r, i) => r && b.set([...r].slice(0, 25), 392 + 25 * i));
  const [ns, nl, nb] = h.notes || [0, 0, 0];
  d.setUint32(492, ns, true); d.setUint16(496, nl, true); b[498] = nb; b[499] = (h.bakes || 0) | ((h.bake_group || 0) & 15) << 4;
  d.setUint32(500, q16(h.orig_bpm || 0), true); b[504] = sh.some(Boolean) ? 1 : 0; /* the tape bed: on the master of every lo-fi song */ b.set(panBytes(h.pan), 505);
  if (h.hot_cues) b.set(hotCueBytes(h.hot_cues), 36);
  d.setUint32(508, crc32(b.subarray(0, 508)), true);
  return b;
}

/** Parse + check a song header like sprl_song_hdr_ok / sprl_song.py parse_song_header. */
export function parseSongHeader(b, blocks) {
  if (b.length < BLOCK) throw new Error("short header");
  const d = dv(b);
  const ver = d.getUint16(8, true);
  if (ascii(b, 0, 8) !== SONG_MAGIC || (ver !== 1 && ver !== 2) || d.getUint16(10, true) !== 0 || ![RATE, RATE / 2, RATE / 4].includes(d.getUint32(12, true)) ||
    (ver === 2 && [0, 1, 2, 3].some((i) => (b[198] >> 2 * i & 3) === 3)))
    throw new Error("not an sp-1ll song header (magic, version, codec or rate)");
  if (d.getUint32(508, true) !== crc32(b.subarray(0, 508))) throw new Error("song header crc32 mismatch");
  const stems = [], lofi = Math.log2(RATE / d.getUint32(12, true));
  const lofis = [0, 1, 2, 3].map((i) => (ver === 2 ? b[198] >> 2 * i & 3 : lofi));
  for (let i = 0; i < 4; i++) {
    const o = 48 + 16 * i, start = d.getUint32(o, true), len = d.getUint32(o + 4, true);
    if (len && blocks !== undefined && !(start >= 1 && start < blocks && len <= blocks - start)) throw new Error(`stem ${i + 1} extent outside the song`);
    stems.push({ start, len, role: b[o + 8], trim: d.getInt8(o + 9), name: getText(b, o + 10, 6), lofi: lofis[i] });
  }
  return {
    frames: d.getUint32(16, true), bpm: d.getUint32(20, true) / 65536, downbeat: d.getUint32(24, true), beats_per_bar: b[28],
    key: b[29], key_conf: b[30], tflags: b[31], cue: [0, 1, 2, 3].map((i) => d.getUint32(32 + 4 * i, true)), stems,
    beatmap_len: d.getUint32(116, true), slice_len: d.getUint32(140, true),
    chord: { type: b[120], params: b.slice(121, 136) },
    title: getText(b, 152, 28), artist: getText(b, 180, 16), roll: b[196], mono: b[197] & 15,
    chains: [0, 1, 2, 3].map((i) => b.slice(200 + 48 * i, 248 + 48 * i)),
    macros: [0, 1, 2, 3].map((i) => b.slice(392 + 25 * i, 417 + 25 * i)),
    bakes: b[499] & 15, bake_group: b[499] >> 4, speeds: b[199], notes: [d.getUint32(492, true), d.getUint16(496, true), b[498]], orig_bpm: d.getUint32(500, true) / 65536,
    lofi, lofis, hiss: b[504], pan: panList(b), hot_cues: hotCueList(b), // pan: per stem -1..1; hot cues: beats or null // lofi: the fastest stem's (version 1: every stem's); lofis: per stem
    uid: d.getUint32(508, true), // the header's crc32: each song its own
  };
}

/**
 * Song image: header block + stems back to back (first at block 1), each padded to the longest,
 * + the note track. pcm: 1-4 interleaved stereo Int16Arrays, in role order of `roles` (default
 * 0..). As sprl_song.py pack(): one stem without names is named "mix".
 * o: { title, artist, bpm, downbeat, beats_per_bar, key, key_conf, tflags, roles, names, trims,
 *      cue, roll, chord, chains (per stem a chain record or null), notes (per stem segment bytes or
 *      null: 1/16 beat with a grid, else 50 ms), notes_cents, orig_bpm,
 *      lofi (0-2: stored at 48 / 24 / 12 kHz, each stored frame held 2^lofi; a number for every stem
 *      or an array of 4, per stem), bits (16 = full; 8-15 baked in; a number or an array of 4), pan (4 x -1 left .. 1 right, 0 = center), hot_cues (up to 7 beats, null = none), mono (bit n: stem n stored
 *      mono, L = R = the mid; a stem whose channels are equal is mono anyway) }
 */
/** Lo-fi: every 2^sh frames averaged into one stored frame (the device holds it 2^sh frames), then
 *  rounded to `bits`. sh 0, bits 16: x itself. */
export function lofi(x, sh, bits) {
  if (!sh && bits >= 16) return x;
  const n = Math.ceil((x.length >> 1) / (1 << sh)), y = new Int16Array(2 * n), q = 1 << (16 - Math.min(16, bits));
  for (let k = 0; k < n; k++) {
    for (let c = 0; c < 2; c++) {
      let a = 0, m = 0;
      for (let j = k << sh; j < (k + 1) << sh && j < x.length >> 1; j++, m++) a += x[2 * j + c];
      y[2 * k + c] = Math.max(-32768, Math.min(32767, Math.round(a / m / q) * q));
    }
  }
  return y;
}

/** A stem's mid in both channels ((L + R) / 2, rounded): the device decodes one (CONTRACTS §12.2 byte 197). */
export function toMono(x) {
  const y = new Int16Array(x.length);
  for (let k = 0; k < x.length; k += 2) y[k] = y[k + 1] = Math.round((x[k] + x[k + 1]) / 2);
  return y;
}
/** Every frame L = R. */
export function isMono(x) {
  for (let k = 0; k < x.length; k += 2) if (x[k] !== x[k + 1]) return false;
  return true;
}

/** The bake table (CONTRACTS 12.2, the baked wash): { group (bit n: stem n is washed), amt ([stem n's amount, 1 .. 255:
 *  its share in the wash]; none: all of it), shift (the tracks' rate: 0 = 48 kHz, 1 = 24), levels, bakes: [{ start, len
 *  (blocks from the song start), mono, stem, level }]: a track a washed stem and level, stem by stem, each its levels
 *  up (levels x washed stems, BAKE_TRACKS at most). */
export const BAKES = 8, BAKE_TRACKS = 28, BAKE_MAGIC = "SP1LBAK2";
const bits4 = (m) => (m & 1) + (m >> 1 & 1) + (m >> 2 & 1) + (m >> 3 & 1);
// The baked speeds: the song speed's steps (-3 .. 3, the engine's spd_tab, Q16) a song carries its stems for, played
// at x 1. Header byte 199: bit k = SPEED_STEPS[k], bit 7 = pitch kept (written; the player plays tape-style tracks only).
export const SPEED_Q16 = { "-3": 32768, "-2": 43691, "-1": 49152, 1: 87381, 2: 98304, 3: 131072 }, SPEED_STEPS = [-3, -2, -1, 1, 2, 3], SPEED_PITCH = 0x80;
export function speedBits(steps, pitch = false) {
  if (steps.some((k) => !SPEED_Q16[k]) || new Set(steps).size !== steps.length) throw new Error("speeds: steps of -3 .. 3 without 0, each once");
  return steps.reduce((a, k) => a | 1 << SPEED_STEPS.indexOf(k), 0) | (pitch && steps.length ? SPEED_PITCH : 0);
}
/** A track of n frames at a speed step: its frames (the step's Q16 ratio, as the player counts). */
export const speedFrames = (n, step) => Math.floor((n * 65536 + SPEED_Q16[step] - 1) / SPEED_Q16[step]);
/** Interleaved stereo int16 at x 1 -> the same at a speed step, tape-style: the player's own 4-point Hermite
 *  (engine.c hermite) at its Q16 ratio, in doubles; sprl_song.speed_track makes the same samples. */
// The table's blocks for its tracks: 28 in the first, 31 in each one more (sprl_song.table_blocks).
export const tableBlocks = (tracks) => (tracks > BAKE_TRACKS ? 1 + Math.floor((tracks - BAKE_TRACKS + 30) / 31) : 1);
// The blocks left empty after the speed tracks (sprl_song.speed_pad): one where their blocks and the table's blocks
// past its first divide by the wash's track count (2 or more), so a player that does not know byte 199 finds no wash.
export const speedPad = (blocks, washTracks, table = 1) => blocks && washTracks > 1 && (blocks + table - 1) % washTracks === 0 ? 1 : 0;
// The speed tracks a header names, in their order: every stem at a step (level 0), then the wash's tracks at it.
export function speedWant(song) {
  const d = dv(song), stems = [0, 1, 2, 3].filter((i) => d.getUint32(48 + 16 * i + 4, true)), levels = song[499] & 15;
  const washed = levels ? [0, 1, 2, 3].filter((i) => song[499] >> 4 >> i & 1) : [];
  return SPEED_STEPS.filter((_, b) => song[199] >> b & 1).flatMap((step) => [...stems.map((stem) => ({ step, stem, level: 0 })),
    ...washed.flatMap((stem) => [...Array(levels).keys()].map((l) => ({ step, stem, level: l + 1 })))]);
}

export function speedTrack(x, step) {
  const q = SPEED_Q16[step], n = x.length >> 1, m = speedFrames(n, step), out = new Int16Array(2 * m);
  for (let j = 0; j < m; j++) {
    const p = j * q, i = Math.floor(p / 65536), t = (p - i * 65536) / 65536;
    for (let c = 0; c < 2; c++) {
      const x0 = x[2 * (i ? i - 1 : 0) + c], x1 = i < n ? x[2 * i + c] : 0, x2 = i + 1 < n ? x[2 * i + 2 + c] : 0, x3 = i + 2 < n ? x[2 * i + 4 + c] : 0;
      const cc = 0.5 * (x2 - x0), v = x1 - x2, w = cc + v, a = w + v + 0.5 * (x3 - x1), b = w + a;
      out[2 * j + c] = Math.max(-32768, Math.min(32767, Math.floor(((a * t - b) * t + cc) * t + x1 + 0.5)));
    }
  }
  return out;
}
export function bakeTable(t) {
  const rows = [...t.bakes.map((x) => ({ ...x, step: 0 })), ...(t.speeds || []).map((x) => ({ ...x, level: x.level || 0 }))], tb = tableBlocks(rows.length);
  const out = new Uint8Array(tb * BLOCK);
  for (let k = 0; k < tb; k++) {
    const b = out.subarray(k * BLOCK, (k + 1) * BLOCK), d = dv(b), part = k ? rows.slice(BAKE_TRACKS + 31 * (k - 1), BAKE_TRACKS + 31 * k) : rows.slice(0, BAKE_TRACKS);
    if (!k) {
      b.set(enc.encode(BAKE_MAGIC), 0);
      b[8] = t.levels; b[9] = (t.group || 0) & 15; b[10] = t.shift || 0; b[15] = t.speeds?.length || 0; // the baked speeds' tracks after the wash's
      for (let n = 0; n < 4; n++) b[11 + n] = b[9] >> n & 1 ? (t.amt?.[n] ?? 255) % 255 : 0; // (0 in the group: all of it, as a table from before the field)
    }
    part.forEach((x, i) => { const o = (k ? 0 : 16) + 16 * i; d.setUint32(o, x.start, true); d.setUint32(o + 4, x.len, true); b[o + 8] = x.mono ? 1 : 0; b[o + 9] = x.stem; b[o + 10] = x.level; d.setInt8(o + 11, x.step); });
    d.setUint32(508, crc32(b.subarray(0, 508)), true);
  }
  return out;
}
/** A song image's bake table (its last blocks, tableBlocks), or null: no bakes, or the table does not check out (a baked
 *  speed is every stem and every wash track at that step, or the table is refused). */
export function parseBakeTable(song) {
  const n = song.length / BLOCK, want = speedWant(song), nw = (song[499] & 15) * bits4(song[499] >> 4), tb = tableBlocks(nw + want.length);
  if (n <= tb || !(song[499] & 15 || song[199] & 63)) return null;
  const t = song.subarray((n - tb) * BLOCK), b = t.subarray(0, BLOCK), d = dv(t);
  if (ascii(b, 0, 8) !== BAKE_MAGIC || b[8] !== (song[499] & 15) || b[9] !== song[499] >> 4 || b[8] > BAKES || nw > BAKE_TRACKS || b[15] !== want.length) return null; // (a table from before a track a stem: another magic, no bakes)
  for (let k = 0; k < tb; k++) if (d.getUint32(k * BLOCK + 508, true) !== crc32(t.subarray(k * BLOCK, k * BLOCK + 508))) return null;
  const at = (i) => (i < BAKE_TRACKS ? 16 + 16 * i : BLOCK * (1 + Math.floor((i - BAKE_TRACKS) / 31)) + 16 * ((i - BAKE_TRACKS) % 31));
  const all = [...Array(nw + want.length).keys()].map((i) => ({ start: d.getUint32(at(i), true), len: d.getUint32(at(i) + 4, true), mono: !!(t[at(i) + 8] & 1), stem: t[at(i) + 9], level: t[at(i) + 10], step: d.getInt8(at(i) + 11) }));
  const bakes = all.slice(0, nw).map(({ step, ...x }) => x), speeds = all.slice(nw);
  if (!all.length || !all.every((x) => x.len && x.start >= 1 && x.start + x.len <= n - tb) || speeds.some((x, i) => x.step !== want[i].step || x.stem !== want[i].stem || x.level !== want[i].level)) return null;
  return { group: b[9], amt: [0, 1, 2, 3].map((k) => (b[9] >> k & 1 ? b[11 + k] || 255 : 0)), shift: b[10], levels: b[8], bakes, speeds };
}

/** A song's note track as its image holds it (o.notes: a stem's segments or null, o.notes_cents): its blocks (none:
 *  empty), and the header's byte for it (the stems that have one; the 50 ms segments of a song with no grid). */
const notesPart = (o) => (o.notes?.some(Boolean) ? noteTrack(o.notes, o.notes_cents || 0) : new Uint8Array(0));
const notesBits = (o) => o.notes.slice(0, 4).reduce((a, t, i) => a | (t ? 1 << i : 0), 0) | (o.bpm && (o.tflags & T_GRID) ? 0 : NOTES_SEG50);

/** A packed song with another note track (o: notes, notes_cents, and bpm, tflags as packSong takes them; no notes:
 *  the track taken out): the image packSong makes of the same stems with those notes, with nothing encoded again.
 *  The note track lies after the stems; the bake tracks behind it move, and their table says where to. */
export function withNotes(song, o) {
  const was = { start: dv(song).getUint32(492, true), len: dv(song).getUint16(496, true) };
  const stemsEnd = [0, 1, 2, 3].reduce((a, i) => Math.max(a, dv(song).getUint32(48 + 16 * i, true) + dv(song).getUint32(52 + 16 * i, true)), 1);
  const at = was.len ? was.start : stemsEnd, nt = notesPart(o), len = nt.length / BLOCK, move = len - was.len;
  const img = new Uint8Array(song.length + move * BLOCK), d = dv(img);
  img.set(song.subarray(0, at * BLOCK), 0);
  img.set(nt, at * BLOCK);
  img.set(song.subarray((at + was.len) * BLOCK), (at + len) * BLOCK);
  d.setUint32(492, len ? at : 0, true); d.setUint16(496, len, true); img[498] = len ? notesBits(o) : 0;
  d.setUint32(508, crc32(img.subarray(0, 508)), true);
  const was0 = move && parseBakeTable(song);
  if (was0) { // (the tracks' starts: blocks from the song's start)
    const to = (x) => ({ ...x, start: x.start + move }), t = bakeTable({ ...was0, bakes: was0.bakes.map(to), speeds: was0.speeds.map(to) });
    img.set(t, img.length - t.length);
  }
  return img;
}

/** The blocks of a song's image, part by part, as packSong lays it out (it takes the table and the pad from here and
 *  checks its own count against the total): the header, the stems, the note track, a baked wash's tracks, the baked
 *  speeds' tracks (every stem at a step, then every wash track at it), the pad and the table. stems: each stem's
 *  stored frames (its own rate); notes: the note track's blocks; wash: each wash track's blocks; washFrames: the
 *  frames a wash track has at the wash's rate (what a speed step's wash tracks are made from); steps: the speeds baked. */
export function songLayout({ stems, notes = 0, wash = [], washFrames = 0, steps = [] }) {
  const blocks = (frames) => Math.ceil(frames / FRAMES), sum = (a) => a.reduce((x, y) => x + y, 0);
  const at1 = stems.map(blocks), speed = steps.flatMap((step) => [...stems, ...wash.map(() => washFrames)].map((f) => blocks(speedFrames(f, step))));
  const tracks = wash.length + speed.length, table = tracks ? tableBlocks(tracks) : 0, pad = speedPad(sum(speed), wash.length, table);
  return { stems: at1, notes, wash, speed, pad, table, total: 1 + sum(at1) + notes + sum(wash) + sum(speed) + pad + table };
}

/** A step's supplied track k (its stems as stored, then its wash tracks; one given encoded is decoded): refused unless
 *  the step has a track a stem and a wash track, each of the frames the tape-style one has (speedFrames). */
function givenTrack(g, k, stems, washes, frames) {
  if (g.stems?.length !== stems || (g.wash?.length || 0) !== washes) throw new Error(`speed tracks at step ${g.step}: ${g.stems?.length || 0} stems and ${g.wash?.length || 0} wash tracks given, ${stems} and ${washes} wanted`);
  const t = k < stems ? g.stems[k] : g.wash[k - stems], x = t instanceof Uint8Array ? decodeStem(t).subarray(0, 2 * frames) : t;
  if (x.length !== 2 * frames) throw new Error(`speed tracks at step ${g.step}: track ${k + 1} has ${x.length >> 1} frames, ${frames} wanted`);
  return x;
}
export function packSong(pcm, o = {}, progress) {
  if (!(pcm.length >= 1 && pcm.length <= 4)) throw new Error("want 1 to 4 stems");
  const frames = Math.max(...pcm.map((s) => s.length >> 1));
  if (!frames) throw new Error("empty stems");
  const parts = [], stems = [], stored = [];
  let at = 1, mono = 0;
  pcm.forEach((s, i) => {
    let x = s;
    if (s.length !== 2 * frames) { x = new Int16Array(2 * frames); x.set(s); }
    if (o.mono >> i & 1) x = toMono(x);
    if (isMono(x)) mono |= 1 << i;
    const bits = (Array.isArray(o.bits) ? o.bits[i] : o.bits) || 16;
    stored.push(lofi(x, lofiList(o.lofi)[i], bits));
    const e = encodeStem(stored[i], progress && ((b, n) => progress(i, b, n)));
    const n = e.length / BLOCK;
    stems.push({ start: at, len: n, role: (o.roles || [0, 1, 2, 3])[i], trim: (o.trims || [])[i] || 0,
      name: o.names ? o.names[i] : pcm.length > 1 ? ROLES[i] : "mix" });
    parts.push(e); at += n;
  });
  const nt = notesPart(o), notes = nt.length ? [at, nt.length / BLOCK, notesBits(o)] : [0, 0, 0];
  if (nt.length) { parts.push(nt); at += nt.length / BLOCK; }
  const steps = [...(o.speeds || [])].sort((a, b) => a - b), sbits = speedBits(steps, o.speedPitch), bakes = o.wash?.tracks || [];
  const washed = [0, 1, 2, 3].filter((i) => (o.wash?.group || 0) >> i & 1), levels = bakes.length / (washed.length || 1);
  let ext = [];
  if (bakes.length) { // the baked wash: its tracks (a washed stem's levels, then the next one's; PCM, or encoded already), then their table in the image's last block
    if (!washed.length || levels % 1 || levels > BAKES || bakes.length > BAKE_TRACKS) throw new Error(`${bakes.length} bake tracks for ${washed.length} washed stems (a track a stem and level, ${BAKES} levels and ${BAKE_TRACKS} tracks at most)`);
    ext = bakes.map((t, i) => {
      const e = t instanceof Uint8Array ? t : encodeStem(t), x = { start: at, len: e.length / BLOCK, mono: !(t instanceof Uint8Array) && isMono(t), stem: washed[Math.floor(i / levels)], level: i % levels + 1 };
      parts.push(e); at += x.len;
      return x;
    });
    if (ext.some((x) => x.len !== ext[0].len)) throw new Error("bake tracks of different lengths");
  }
  // the baked speeds, the steps up: every stem at a step, then the wash's tracks at it (the frames the song has at the
  // wash's rate: 24 kHz when every stem is lo-fi, as the player counts; a track given encoded is decoded for it)
  const wsh = pcm.every((_, i) => lofiList(o.lofi)[i]) ? 1 : 0, wf = (frames + wsh) >> wsh;
  const wash = steps.length ? bakes.map((t) => { const x = new Int16Array(2 * wf); x.set((t instanceof Uint8Array ? decodeStem(t) : t).subarray(0, 2 * wf)); return x; }) : [];
  // (o.speedTracks: a step's tracks made elsewhere, a time stretch with the pitch kept, stored in place of the tape-style ones)
  const given = new Map((o.speedTracks || []).map((g) => [g.step, g]));
  for (const k of given.keys()) if (!steps.includes(k)) throw new Error(`speed tracks for step ${k}, which is not among the speeds to bake`);
  const sext = steps.flatMap((step) => [...stored.map((x, stem) => ({ x, stem, level: 0 })), ...wash.map((x, j) => ({ x, stem: ext[j].stem, level: ext[j].level }))].map(({ x, stem, level }, k) => {
    const t = given.has(step) ? givenTrack(given.get(step), k, stored.length, wash.length, speedFrames(x.length >> 1, step)) : speedTrack(x, step), e = encodeStem(t), r = { start: at, len: e.length / BLOCK, mono: isMono(t), stem, level, step };
    parts.push(e); at += r.len;
    return r;
  }));
  const lay = songLayout({ stems: stored.map((x) => x.length >> 1), notes: nt.length / BLOCK, wash: ext.map((x) => x.len), washFrames: wf, steps }), tb = lay.table, pad = lay.pad;
  if (lay.total !== at + pad + tb) throw new Error(`the image is ${at + pad + tb} blocks where its layout counts ${lay.total}`); // (songLayout is what a card's room is asked for)
  if (pad) { parts.push(new Uint8Array(pad * BLOCK)); at += pad; }
  if (ext.length || sext.length) { parts.push(bakeTable({ group: ext.length ? o.wash.group : 0, amt: o.wash?.amt, shift: o.wash?.shift, levels: ext.length ? levels : 0, bakes: ext, speeds: sext })); at += tb; }
  const img = new Uint8Array(at * BLOCK);
  img.set(songHeader({ ...o, frames, stems, notes, mono, bakes: bakes.length ? levels : 0, bake_group: bakes.length ? o.wash.group : 0, speeds: sbits }), 0);
  let off = BLOCK;
  for (const p of parts) { img.set(p, off); off += p.length; }
  return img;
}

// ---- catalog ---------------------------------------------------------------------------------
export function catEntry(e) {
  const b = new Uint8Array(ENTRY), d = dv(b);
  d.setUint32(0, e.start, true); d.setUint32(4, e.len, true); d.setUint32(8, e.uid, true);
  d.setUint32(12, q16(e.bpm || 0), true); b[16] = e.key || 0; b[17] = e.flags || 0;
  d.setUint16(18, Math.min(e.duration || 0, 65535), true);
  putText(b, 20, e.title, 28); putText(b, 48, e.artist, 16);
  return b;
}

export function parseCatEntry(b) {
  const d = dv(b);
  return { start: d.getUint32(0, true), len: d.getUint32(4, true), uid: d.getUint32(8, true), bpm: d.getUint32(12, true) / 65536,
    key: b[16], flags: b[17], duration: d.getUint16(18, true), title: getText(b, 20, 28), artist: getText(b, 48, 16) };
}

/** The catalog entry of a song image placed at block `start`. */
export function entryFor(song, start) {
  const h = parseSongHeader(song, song.length / BLOCK), t = h.tflags;
  const flags = (t & T_GRID ? 0 : F_NOGRID) | (t & T_STRETCH ? F_STRETCH : 0) | (h.beatmap_len ? F_BEATMAP : 0) | (h.slice_len ? F_SLICE : 0);
  return { start, len: song.length / BLOCK, uid: h.uid, bpm: h.bpm, key: h.key, flags,
    duration: Math.round(h.frames / RATE), title: h.title, artist: h.artist };
}

export function catEntriesBytes(entries) {
  const b = new Uint8Array(entries.length * ENTRY);
  entries.forEach((e, i) => b.set(catEntry(e), i * ENTRY));
  return b;
}

export function catHeader(seq, entries, end) {
  if (entries.length > CAT_MAX) throw new Error(`${entries.length} catalog entries (max ${CAT_MAX})`);
  const b = new Uint8Array(BLOCK), d = dv(b);
  b.set(enc.encode(CAT_MAGIC), 0);
  d.setUint32(8, seq >>> 0, true); d.setUint16(12, entries.length, true); d.setUint16(14, 1, true);
  d.setUint32(16, DATA, true); d.setUint32(20, end, true); d.setUint32(24, crc32(catEntriesBytes(entries)), true);
  d.setUint32(28, crc32(b.subarray(0, 28)), true);
  return b;
}

/** { seq, count, entries_crc } if the header passes sprl_cat_hdr_ok, else null. */
export function parseCatHeader(b, end) {
  const d = dv(b);
  if (!end || ascii(b, 0, 8) !== CAT_MAGIC || d.getUint16(14, true) !== 1 || d.getUint16(12, true) > CAT_MAX ||
      d.getUint32(16, true) !== DATA || d.getUint32(20, true) !== end || d.getUint32(28, true) !== crc32(b.subarray(0, 28))) return null;
  return { seq: d.getUint32(8, true), count: d.getUint16(12, true), entries_crc: d.getUint32(24, true) };
}

/** a is newer than b, with wrap. */
export const newer = (a, b) => { const x = (a - b) >>> 0; return x > 0 && x < 0x80000000; };

/** The uid every song and set had before sp-1ll 0.18.0: the crc32 of a whole block that ends in its
 *  own crc32 (the CRC residue). A catalog read gives such an entry its header's crc32 (the uid now),
 *  kept at the next catalog write. */
export const UID_OLD = 0x2144DF1C;

/** read(lba, n) -> Promise<Uint8Array>. { active (0/1/null), seq, entries }: a copy counts only if
 *  its header passes and its entries match the header's crc; the newer of two wins. */
export async function readCatalog(read, end) {
  let best = { active: null, seq: 0, entries: [] };
  for (const c of [0, 1]) {
    const base = CAT + c * CAT_COPY, h = parseCatHeader(await read(base, 1), end);
    if (!h) continue;
    const nb = Math.ceil(h.count * ENTRY / BLOCK);
    const raw = nb ? (await read(base + 1, nb)).subarray(0, h.count * ENTRY) : new Uint8Array(0);
    if (crc32(raw) !== h.entries_crc) continue;
    if (best.active === null || newer(h.seq, best.seq)) {
      const entries = [];
      for (let i = 0; i < raw.length; i += ENTRY) entries.push(parseCatEntry(raw.subarray(i, i + ENTRY)));
      best = { active: c, seq: h.seq, entries };
    }
  }
  for (const e of best.entries) if (e.uid === UID_OLD && !(e.flags & F_JAM)) e.uid = dv(await read(e.start, 1)).getUint32(508, true);
  return best;
}

/** The copy a new catalog goes into: not the active one (none valid: copy A). */
export const inactive = (active) => (active === 0 ? 1 : 0);

/** First fit, 16-block aligned, inside [DATA, end). */
export function allocate(entries, n, end) {
  const used = entries.map((e) => [e.start, e.start + e.len]).sort((a, b) => a[0] - b[0] || a[1] - b[1]);
  let at = DATA;
  for (const [s, t] of [...used, [end, end]]) {
    if (at + n <= s) return at;
    at = Math.max(at, Math.ceil(t / ALIGN) * ALIGN);
  }
  throw new Error(`no room for ${n} blocks (${Math.floor(n * BLOCK / 1048576)} MiB) in the song region`);
}

/** Space in bytes: { total, used, free } (free ignores gaps smaller than a song). */
export function space(entries, end) {
  const total = Math.max(0, end - DATA) * BLOCK, used = entries.reduce((a, e) => a + e.len * BLOCK, 0);
  return { total, used, free: total - used };
}

// ---- over the installer (proto 4) --------------------------------------------------------------
export const CHUNK = 32, CRC_CHUNK = 2048; // blocks per SONG_WRITE / SONG_CRC

/** { info, active, seq, entries } as the device holds them. S = ../sprl.js. */
export async function library(S, link) {
  const info = await S.songInfo(link);
  if (!info.data_end) throw Object.assign(new Error("the card has no song region"), { status: 6 });
  const read = async (lba, n) => {
    const out = new Uint8Array(n * BLOCK);
    for (let i = 0; i < n; i += S.READ_MAX) out.set(await S.regionRead(link, lba + i, Math.min(S.READ_MAX, n - i)), i * BLOCK);
    return out;
  };
  return { info, ...(await readCatalog(read, info.data_end)) };
}

/** Write `entries` as the next catalog: entry blocks into the inactive copy, then its header. */
export async function commitCatalog(S, link, lib, entries) {
  const copy = inactive(lib.active), raw = catEntriesBytes(entries);
  const blocks = new Uint8Array(Math.ceil(raw.length / BLOCK) * BLOCK);
  blocks.set(raw);
  for (let i = 0; i < blocks.length; i += S.SONG_MAX) await S.catWrite(link, copy, 1 + i / BLOCK, blocks.subarray(i, i + S.SONG_MAX));
  await S.catCommit(link, copy, catHeader(lib.active === null ? 1 : lib.seq + 1, entries, lib.info.data_end));
  return copy;
}

/**
 * Upload a song image: allocate, SONG_WRITE in 16 KiB chunks, SONG_CRC against the local crc32,
 * then a new catalog with the song added. progress(stage, done, total), stage "write" | "verify" |
 * "catalog". Until CAT_COMMIT the previous catalog stays the device's catalog; an error before it
 * carries .catalogKept = true. set = true: the image is a set record (./set.mjs), its entry the
 * catalog's set (flag F_SET), and the catalog's old set goes.
 */
export async function upload(S, link, image, progress = () => {}, set = false) {
  let committing = false;
  try {
    const lib = await library(S, link);
    const n = image.length / BLOCK, start = allocate(lib.entries, n, lib.info.data_end); // the old set kept until the commit
    if (set) lib.entries = lib.entries.filter((e) => !(e.flags & F_SET)); // one set at a time
    if (lib.entries.length >= CAT_MAX) throw new Error(`the catalog is full (${CAT_MAX} songs)`);
    const entry = set ? { start, len: n, uid: dv(image).getUint32(508, true), flags: F_SET, title: "set" } : entryFor(image, start);
    for (let b = 0; b < n; b += CHUNK) {
      await S.songWrite(link, start + b, image.subarray(b * BLOCK, Math.min(n, b + CHUNK) * BLOCK));
      progress("write", Math.min(n, b + CHUNK), n);
    }
    for (let b = 0; b < n; b += CRC_CHUNK) {
      const c = Math.min(CRC_CHUNK, n - b);
      const got = await S.songCrc(link, start + b, c), want = crc32(image.subarray(b * BLOCK, (b + c) * BLOCK));
      if (got !== want) throw new Error(`verify failed at block ${start + b}: device crc ${got.toString(16)}, expected ${want.toString(16)}`);
      progress("verify", b + c, n);
    }
    committing = true;
    progress("catalog", 0, 1);
    await commitCatalog(S, link, lib, [...lib.entries, entry]);
    progress("catalog", 1, 1);
    return entry;
  } catch (e) {
    e.catalogKept = !committing;
    throw e;
  }
}

/** Remove catalog entry `i` (the song's blocks become free space). */
export async function remove(S, link, i) {
  const lib = await library(S, link);
  if (!(i >= 0 && i < lib.entries.length)) throw new Error("no such song");
  await commitCatalog(S, link, lib, lib.entries.filter((_, k) => k !== i));
}
