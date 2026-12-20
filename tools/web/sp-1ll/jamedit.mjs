// SPDX-License-Identifier: Apache-2.0
// sp-1ll jam editor (CONTRACTS §12.5): a jam's log as events, its gestures, the edits (quantize,
// delete, move, duplicate, trim end), and the save: the edited inputs re-performed by the
// engine (render.wasm, an overdub pass with no hand), which logs what it applied, decides its
// own outcomes and writes new checkpoints. No DOM: the page and the node tests import it.
import { BLOCK, CHUNK, CRC_CHUNK, crc32 } from "./song.mjs";
import { PLAY_VER, POOL_JAMS, poolHead } from "./jam.mjs";

export const KEYS = ["track 1", "track 2", "track 3", "track 4", "play", "rwd", "fwd", "vol-", "vol+", "function"];
export const E_FDELTA = 0x14, E_FABS = 0x18, E_RATE = 0x1C, E_CPU = 0x1D, E_NACK = 0x1E, E_UNDER = 0x1F, E_CK = 0x20, E_END = 0x21;
// a MIDI clock's outcomes (applied on replay, kept by an edit): tempo u32 BPM Q16.16, transport u8 kind + u16 + u16
export const E_TEMPO = 0x22, E_XPORT = 0x23;
export const H_OVERDUB = 2, H_EDITED = 4;  // jam header flags (byte 9): bit 0 master audio
export const J_EDITED = 16;                // index entry flags: bit 4 edited in the studio
const FPB = 96;                            // frames per engine block (2 ms)
const dv = (b) => new DataView(b.buffer, b.byteOffset, b.byteLength);

export function crc16(b) { // CRC-16/CCITT-FALSE, the log blocks' (engine.c eng_crc16)
  let c = 0xFFFF;
  for (const x of b) { c ^= x << 8; for (let k = 0; k < 8; k++) c = c & 0x8000 ? ((c << 1) ^ 0x1021) & 0xFFFF : (c << 1) & 0xFFFF; }
  return c;
}

const npay = (code) => (code < E_FDELTA ? -1 : code === E_TEMPO ? 4 : code === E_XPORT ? 5 : code === E_CPU || code === E_NACK || code === E_END ? 0 : code < E_FABS || code === E_UNDER ? 1 : 2);

/** The log's byte stream from a jam's blocks: the event blocks' payloads in order (audio blocks
 * stepped over); stops at the first head that does not match, like the device. */
export function logStream(bytes) {
  const len = bytes.length / BLOCK, id = dv(bytes).getUint32(12, true) & 0xFFFF, parts = [];
  let p = 2, k = 0;
  for (; p < len; k++) {
    const h = bytes.subarray(p * BLOCK, (p + 1) * BLOCK), d = dv(h), used = d.getUint16(6, true) & 0x1FF;
    if (d.getUint16(0, true) !== id || d.getUint16(2, true) !== (k & 0xFFFF) || used > 504 || d.getUint16(4, true) !== crc16(h.subarray(8))) break;
    parts.push(h.subarray(8, 8 + used));
    p += 1 + (d.getUint16(6, true) >> 9);
  }
  const out = new Uint8Array(parts.reduce((a, b) => a + b.length, 0));
  parts.reduce((o, b) => (out.set(b, o), o + b.length), 0);
  return out;
}

/** Events from a log stream: { t (jam block), code, v (payload: a key's snap offset, a fader's
 * delta or value, ...), abs (a fader's value) }. A torn event at the end is left out. */
export function parseLog(s) {
  const ev = [], fv = [-1, -1, -1, -1];
  let i = 0, t = 0;
  const uleb = () => { let v = 0, sh = 0, b; do { if (i >= s.length) return null; b = s[i++]; v += (b & 127) * 2 ** sh; sh += 7; } while (b & 128); return v; };
  while (i < s.length) {
    const i0 = i, d = uleb();
    if (d === null || i >= s.length) break;
    const code = s[i++], n = npay(code);
    let v = 0;
    if (code > E_XPORT) break;
    if (n < 0) { v = uleb(); if (v === null) { i = i0; break; } }
    else if (i + n > s.length) { i = i0; break; }
    else if (n === 1) v = s[i];
    else if (n === 2) v = s[i] | s[i + 1] << 8;
    else if (n > 2) v = Array.from(s.subarray(i, i + n)); // the outcome's bytes, kept as they came
    i += Math.max(0, n);
    t += d;
    const e = { t, code, v };
    if (code >= E_FDELTA && code < E_RATE) {
      const f = code & 3;
      fv[f] = code < E_FABS ? (fv[f] + ((v << 24) >> 24)) & 0xFFFF : v;
      e.abs = fv[f];
    }
    ev.push(e);
  }
  return ev;
}

const ulebBytes = (v, out) => { do { let b = v % 128; v = Math.floor(v / 128); out.push(v ? b | 128 : b); } while (v); };

/** The events back into a stream; abs = faders as absolute values (an edited log: deltas would
 * break where events moved). Unedited events re-encode to the bytes they came from. */
export function encodeLog(events, abs = false) {
  const out = [];
  let t = 0;
  for (const e of events) {
    ulebBytes(e.t - t, out);
    t = e.t;
    let code = e.code, v = e.v;
    if (abs && code >= E_FDELTA && code < E_FABS) { code = E_FABS + (code & 3); v = e.abs; }
    out.push(code);
    const n = npay(code);
    if (n < 0) ulebBytes(v, out);
    else if (n === 1) out.push(v & 255);
    else if (n === 2) out.push(v & 255, v >> 8 & 255);
    else if (n > 2) out.push(...v);
  }
  return Uint8Array.from(out);
}

/** A jam: { bytes, hdr, st, id, events }. */
export function parseJam(bytes) {
  const hdr = bytes.subarray(0, BLOCK);
  if (new TextDecoder().decode(hdr.subarray(0, 8)) !== "SP1LJAM1" || crc32(hdr.subarray(0, 508)) !== dv(hdr).getUint32(508, true))
    throw new Error("not a jam");
  return { bytes, hdr, st: bytes.subarray(BLOCK, 2 * BLOCK), id: dv(hdr).getUint32(12, true), events: parseLog(logStream(bytes)) };
}

/** Jam bytes: header (id, flags, parent set; crc), start state, the stream in 504 B blocks. */
export function packJam(hdr, st, stream, { id, flags, parent, ver }) {
  const nb = Math.max(1, Math.ceil(stream.length / 504)), out = new Uint8Array((2 + nb) * BLOCK), d = dv(out);
  out.set(hdr.subarray(0, BLOCK), 0);
  d.setUint32(12, id, true);
  if (ver !== undefined) d.setUint32(16, ver, true); // re-recorded: the renderer's playback version
  out[9] = flags;
  d.setUint32(28, parent, true);
  d.setUint32(508, crc32(out.subarray(0, 508)), true);
  out.set(st.subarray(0, BLOCK), BLOCK);
  for (let k = 0; k < nb; k++) {
    const b = out.subarray((2 + k) * BLOCK, (3 + k) * BLOCK), part = stream.subarray(k * 504, (k + 1) * 504), h = dv(b);
    b.set(part, 8);
    h.setUint16(0, id & 0xFFFF, true); h.setUint16(2, k & 0xFFFF, true); h.setUint16(6, part.length, true);
    h.setUint16(4, crc16(b.subarray(8)), true);
  }
  return out;
}

// ---- gestures --------------------------------------------------------------------------------

/** Gestures: from a key down with nothing held to every key up again, with every event inside
 * (faders included): { first, last (event indices), t0, t1, keys (bits), label }. Faders while
 * nothing is held are moves of their own: { fader, first, t0 }. */
export function gestures(events) {
  const out = [];
  let held = 0, g = null;
  events.forEach((e, i) => {
    if (e.code < E_FDELTA) {
      const k = e.code >> 1;
      if (e.code & 1 && !held) out.push(g = { first: i, last: i, t0: e.t, t1: e.t, keys: 0, anchor: i });
      if (g) { g.last = i; g.t1 = e.t; g.keys |= e.code & 1 ? 1 << k : 0; }
      held = e.code & 1 ? held | 1 << k : held & ~(1 << k);
      if (!held) g = null;
    } else if (e.code < E_RATE) {
      if (g) { g.last = i; g.t1 = e.t; } else out.push({ fader: e.code & 3, first: i, last: i, t0: e.t, t1: e.t });
    }
  });
  for (const x of out) if (x.fader === undefined) x.label = KEYS.filter((_, k) => x.keys >> k & 1).join(" + ");
    else x.label = `fader ${x.fader + 1}`;
  return out;
}

const PLAYING = 1;
/** The clock per jam block from a render (run, opt.clock): the grid point nearest frame f. */
export function gridPoint(c, t, { div = 16, triplet = false, swing = 0.5 }) {
  const beat = c.beat[t];
  if (!(c.flags[t] & PLAYING) || !beat) return null;
  const step = beat * 4 / div * (triplet ? 2 / 3 : 1), g0 = c.g0[t], m = c.M[t], k0 = Math.round((m - g0) / step);
  let best = null;
  for (let k = k0 - 1; k <= k0 + 1; k++) {
    const f = g0 + k * step + (((k % 2) + 2) % 2 ? (swing - 0.5) * 2 * step : 0);
    if (best === null || Math.abs(f - m) < Math.abs(best - m)) best = f;
  }
  return best;
}

/** The jam block whose first frame is at or just before frame f (the block it fires in). */
export function blockAt(c, t, f) {
  let b = Math.max(0, Math.min(c.M.length - 2, t + Math.floor((f - c.M[t]) / FPB)));
  while (b > 0 && c.M[b] > f) b--;
  while (b + 1 < c.M.length && c.M[b + 1] <= f) b++;
  return b;
}

// ---- edits: each returns a new event list ---------------------------------------------------

const sorted = (ev) => ev.map((e, i) => [e, i]).sort((a, b) => a[0].t - b[0].t || a[1] - b[1]).map(([e]) => e);
const span = (events, g) => events.slice(g.first, g.last + 1).filter((e) => e.code < E_RATE);

/** Moves gestures (by index into gestures(events)) by dt[i] blocks, whole. */
export function moveGestures(events, gs, sel, dt) {
  const moved = new Map();
  sel.forEach((gi, j) => { for (const e of span(events, gs[gi])) moved.set(e, dt[j]); });
  return sorted(events.map((e) => (moved.has(e) ? { ...e, t: Math.max(0, e.t + moved.get(e)) } : e)));
}

export function deleteGestures(events, gs, sel) {
  const gone = new Set(sel.flatMap((gi) => span(events, gs[gi])));
  return events.filter((e) => !gone.has(e));
}

/** Copies of gestures (by index) dt blocks later. */
export function duplicateGestures(events, gs, sel, dt) {
  return sorted([...events, ...sel.flatMap((gi) => span(events, gs[gi]).map((e) => ({ ...e, t: e.t + dt })))]);
}

/** Quantize: each gesture's anchor (its first key down) to the nearest grid point, moved by
 * strength (0..1), the gesture rigidly with it. Faders outside gestures are never moved. */
export function quantize(events, gs, sel, clock, opt) {
  const dt = sel.map((gi) => {
    const g = gs[gi], t = events[g.anchor ?? g.first].t, f = g.fader === undefined ? gridPoint(clock, t, opt) : null;
    return f === null ? 0 : Math.round((blockAt(clock, t, f) - t) * (opt.strength ?? 1));
  });
  return moveGestures(events, gs, sel.filter((_, j) => dt[j]), dt.filter((x) => x));
}

/** Gestures whose keys an edit joined to another's (the engine reads them as one gesture,
 * with another meaning): how many key gestures were lost, 0 = none. */
export function joined(before, after) {
  const n = (ev) => gestures(ev).filter((g) => g.fader === undefined).length;
  return Math.max(0, n(before) - n(after));
}

/** Trim the end at block t: later inputs dropped, held keys let go, the end there. */
export function trimEnd(events, t) {
  const out = events.filter((e) => e.t <= t && e.code !== E_END);
  let held = 0;
  for (const e of out) if (e.code < E_FDELTA) held = e.code & 1 ? held | 1 << (e.code >> 1) : held & ~(1 << (e.code >> 1));
  for (let k = 0; k < KEYS.length; k++) if (held >> k & 1) out.push({ t, code: k << 1, v: 0 });
  out.push({ t, code: E_END, v: 0 });
  return out;
}

// ---- the engine (render.wasm) ------------------------------------------------------------------

/** The engine over blocks (Map lba -> 512 B, a Uint8Array per block). */
export async function engine(wasm, blocks) {
  let mem;
  const { instance } = await WebAssembly.instantiate(wasm, { env: {
    sp1ll_card_read(a, n, dst) {
      for (let i = 0; i < n; i++) {
        const b = blocks.get(a + i);
        if (!b) return 1;
        new Uint8Array(mem.buffer, dst + i * BLOCK, BLOCK).set(b);
      }
      return 0;
    },
  } });
  mem = instance.exports.memory;
  return { x: instance.exports, mem, blocks };
}

const TAPS = 13, T_PRE = 10, T_OUT = 11, T_MG = 12, NB = 96;
const r24 = (v) => Math.round(v * 256); // int16-unit float -> 24-bit
const clamp24 = (v) => Math.max(-8388608, Math.min(8388607, v));

/** One pass: { pcm (int16 stereo), clock { M, g0, beat (frames), flags } per jam block, log
 * (a re-record's new stream), ost (its start state), stats, tracks (opt.tracks: Int32Array
 * stereo 24-bit per slot 0-3, chord, send, master fx; and the mix), snaps ([{ at, block,
 * state }] every opt.snapBars bars) }. */
export function run(w, lba, len, opt = {}) {
  const { x, mem } = w;
  if (x.sp1ll_render_begin(lba, len)) throw new Error("not a jam");
  if (opt.rerec && x.sp1ll_render_rerec()) throw new Error("the re-record did not arm");
  const out = x.sp1ll_render_out(), lb = x.sp1ll_render_logbuf(), parts = [], logs = [], snaps = [];
  const M = [], g0 = [], beat = [], bpb = [], flags = [], tr = opt.tracks ? [] : null, size = x.sp1ll_render_size();
  let rc, ost = null, lastBar = -1;
  do {
    rc = x.sp1ll_render_next();
    const c = new DataView(mem.buffer, x.sp1ll_render_clock(), 32), at = c.getUint32(24, true), mode = c.getUint8(28);
    if (mode === 5 || mode === 6) { // FILL, PLAY: the clock at the block's start, before its events
      const q = 2 ** 32, m = Number(c.getBigInt64(0, true)), bq = Number(c.getBigUint64(16, true)) / q;
      M[at] = m; g0[at] = Number(c.getBigInt64(8, true)) / q; beat[at] = bq; bpb[at] = c.getUint8(29) || 4; flags[at] = c.getUint8(30) ? PLAYING : 0;
      if (opt.snapBars && bq && c.getUint8(30)) {
        const bar = Math.floor((m - g0[at]) / (bq * (c.getUint8(29) || 4)) / opt.snapBars);
        if (bar !== lastBar) { lastBar = bar; snaps.push({ at, state: new Uint8Array(mem.buffer.slice(x.sp1ll_render_snap(), x.sp1ll_render_snap() + size)), pcm: parts.length }); }
      }
    }
    if (opt.rerec) {
      for (let n; (n = x.sp1ll_render_drain());) logs.push(new Uint8Array(mem.buffer.slice(lb, lb + n)));
      if (!ost && x.sp1ll_render_ost()) ost = new Uint8Array(mem.buffer.slice(x.sp1ll_render_ost(), x.sp1ll_render_ost() + BLOCK));
    }
    if (rc === 0) {
      parts.push(new Int16Array(mem.buffer.slice(out, out + 4 * NB)));
      if (tr) tr.push(new Float32Array(mem.buffer.slice(x.sp1ll_render_taps(), x.sp1ll_render_taps() + TAPS * 2 * NB * 4)));
    }
  } while (rc === 0);
  if (rc < 0) throw new Error(`render failed (${rc})`);
  const s = new Uint32Array(mem.buffer, x.sp1ll_render_stat(), 8);
  const pcm = new Int16Array(parts.length * 2 * NB);
  parts.forEach((p, i) => pcm.set(p, i * 2 * NB));
  const log = new Uint8Array(logs.reduce((a, b) => a + b.length, 0));
  logs.reduce((o, b) => (log.set(b, o), o + b.length), 0);
  return { pcm, log, ost, snaps, tracks: tr && tracks(tr),
    clock: { M: Float64Array.from(M), g0: Float64Array.from(g0), beat: Float64Array.from(beat), bpb: Uint8Array.from(bpb), flags: Uint8Array.from(flags) },
    stats: { checkpoints: s[0], bad: s[1], firstBad: s[2], snaps: s[3], late: s[4], underruns: s[5], blocks: s[6], id: s[7] } };
}

/** Taps -> tracks: each stage's running sum (times the master gain) rounded to 24 bit, a track
 * = the difference of its stage's rounded sums: the tracks add up to the rounded pre-master
 * mix exactly. */
function tracks(tr) {
  const n = tr.length * NB, names = ["slot 1", "slot 2", "slot 3", "slot 4", "chord", "send", "master fx"];
  const T = names.map(() => new Int32Array(2 * n)), pre = new Int32Array(2 * n), mix = new Int32Array(2 * n);
  tr.forEach((b, k) => {
    const tap = (j, ch, i) => b[(j * 2 + ch) * NB + i];
    for (let i = 0; i < NB; i++) for (let ch = 0; ch < 2; ch++) {
      const mg = tap(T_MG, ch, i), c = [];
      for (let j = 0; j <= T_PRE; j++) c.push(j === 0 ? 0 : r24(tap(j, ch, i) * mg));
      const o = 2 * (k * NB + i) + ch;
      for (let s = 0; s < 4; s++) T[s][o] = c[s + 1] - c[s] + (s < 3 ? c[6 + s] - c[5 + s] : c[9] - c[8]);
      T[4][o] = c[5] - c[4];
      T[5][o] = c[10] - c[9];
      pre[o] = c[10];
      mix[o] = clamp24(Math.round(tap(T_OUT, ch, i) * 8388607));
      T[6][o] = mix[o] - pre[o];
    }
  });
  return { names, tracks: T, pre, mix };
}

/** Restore a snapshot (run's snaps) into an engine: the next steps go on from there. */
export function restore(w, snap) {
  new Uint8Array(w.mem.buffer, w.x.sp1ll_render_snap(), snap.state.length).set(snap.state);
}

/** n more 2 ms blocks from where the engine is (after restore): stereo int16, fewer at the end. */
export function render(w, n) {
  const { x, mem } = w, out = x.sp1ll_render_out(), pcm = new Int16Array(n * 2 * NB);
  let i = 0;
  for (; i < n && x.sp1ll_render_next() === 0; i++) pcm.set(new Int16Array(mem.buffer, out, 2 * NB), i * 2 * NB);
  return pcm.subarray(0, i * 2 * NB);
}

/** The bar (0-based, from the grid origin) jam block t lies in; -1 = no tempo or stopped there. */
export function barAt(c, t) {
  return c.flags[t] & PLAYING && c.beat[t] ? Math.floor((c.M[t] - c.g0[t]) / (c.beat[t] * c.bpb[t]) + 1e-9) : -1;
}

/** The first jam block of bar b (or of the first bar after it), -1 = none. */
export function barStart(c, b) {
  for (let t = 0; t < c.M.length; t++) if (barAt(c, t) >= b) return t;
  return -1;
}

/** An open jam (the page's worker keeps one): the songs' blocks, the jam, its analysis (clock,
 * snapshots every 8 bars) and an engine to play from any block. */
export class Session {
  constructor(wasm, blocks) { this.wasm = wasm; this.blocks = new Map(blocks); this.LBA = 0x0FE00000; }

  /** Opens jam bytes: { events, gestures, clock, stats, blocks (jam blocks rendered) }. */
  async open(bytes) {
    this.jam = parseJam(bytes);
    for (const k of [...this.blocks.keys()]) if (k >= this.LBA) this.blocks.delete(k);
    for (let i = 0; i < bytes.length / BLOCK; i++) this.blocks.set(this.LBA + i, bytes.subarray(i * BLOCK, (i + 1) * BLOCK));
    this.w = await engine(this.wasm, this.blocks);
    const r = run(this.w, this.LBA, bytes.length / BLOCK, { snapBars: 8 });
    this.snaps = r.snaps;
    this.clock = r.clock;
    return { bytes, events: this.jam.events, gestures: gestures(this.jam.events), clock: r.clock, stats: r.stats, frames: r.pcm.length / 2 };
  }

  /** The edited events saved (re-recorded) and opened. */
  async edit(events) {
    return this.open((await save(this.wasm, this.jam, events, this.blocks)).bytes);
  }

  /** n blocks of audio from jam block `at`: the nearest snapshot at or before it, rendered forward. */
  play(at, n) {
    const { x, mem } = this.w, s = this.snaps.findLast((p) => p.at <= at);
    if (s) restore(this.w, s);
    else if (x.sp1ll_render_begin(this.LBA, this.jam.bytes.length / BLOCK)) throw new Error("not a jam");
    for (let i = 0; i < 1 << 22; i++) {
      const c = new DataView(mem.buffer, x.sp1ll_render_clock(), 32), mode = c.getUint8(28);
      if ((mode === 5 || mode === 6) && c.getUint32(24, true) >= at) break;
      if (x.sp1ll_render_next() !== 0) break;
    }
    return render(this.w, n);
  }

  /** The export pass: tracks (see run). */
  tracks() {
    return run(this.w, this.LBA, this.jam.bytes.length / BLOCK, { tracks: true }).tracks;
  }
}

// ---- save ------------------------------------------------------------------------------------

/** The edited inputs as a source jam for the re-record: keys and faders (absolute), the device's
 * read rate and CPU marks where they were, the end; outcomes and checkpoints left to the pass. */
export function sourceJam(jam, events) {
  const keep = events.filter((e) => e.code !== E_CK && e.code !== E_NACK && e.code !== E_UNDER);
  return packJam(jam.hdr, jam.st, encodeLog(keep, true), { id: jam.id, flags: jam.hdr[9] & ~1, parent: dv(jam.hdr).getUint32(28, true) });
}

/** Save: unchanged = the jam's own bytes; else the re-record's new jam (id = the jam's own until
 * sent back), { bytes, pass (the re-record's output, == the new jam's replay) }. */
export async function save(wasm, jam, events, songBlocks, { id = jam.id } = {}) {
  if (events === jam.events) return { bytes: jam.bytes, pass: null };
  const LBA = 0x0FF00000, src = sourceJam(jam, events), blocks = new Map(songBlocks);
  for (let i = 0; i < src.length / BLOCK; i++) blocks.set(LBA + i, src.subarray(i * BLOCK, (i + 1) * BLOCK));
  const p = run(await engine(wasm, blocks), LBA, src.length / BLOCK, { rerec: true });
  if (!p.ost) throw new Error("the re-record did not start");
  const bytes = packJam(jam.hdr, p.ost, p.log, { id, flags: (jam.hdr[9] & ~1) | H_OVERDUB | H_EDITED, parent: jam.id, ver: PLAY_VER });
  return { bytes, pass: p };
}

/** The index entry for a jam (64 B, CONTRACTS §12.5). */
export function jamEntry(bytes, start, { flags = 8 | J_EDITED, name = "" } = {}) {
  const e = new Uint8Array(64), d = dv(e), h = dv(bytes), ev = parseLog(logStream(bytes)), end = ev.findLast((x) => x.code === E_END);
  d.setUint32(0, h.getUint32(12, true), true); d.setUint32(4, start, true); d.setUint32(8, bytes.length / BLOCK, true);
  e[13] = flags;
  d.setUint32(16, end ? end.t : ev.length ? ev.at(-1).t : 0, true);
  d.setUint32(20, h.getUint32(20, true), true); d.setUint32(24, h.getUint32(16, true), true);
  d.setUint32(28, [0, 1, 2, 3].map((n) => h.getUint32(BLOCK + 8 + 16 * n, true)).find((u) => u) || 0, true); // the start state's first song
  e.set(new TextEncoder().encode(name).subarray(0, 16), 32);
  return e;
}

/** The jam under another id: its header (crc) and every log block's head (crc16 covers the
 * payload only). */
export function withId(bytes, id) {
  const b = bytes.slice(), d = dv(b);
  d.setUint32(12, id, true);
  d.setUint32(508, crc32(b.subarray(0, 508)), true);
  for (let p = 2; p < b.length / BLOCK; p += 1 + (b[p * BLOCK + 7] >> 1)) d.setUint16(p * BLOCK, id & 0xFFFF, true);
  return b;
}

/** Send a jam back into the device's pool (installer proto 9): written at the pool's free tail
 * and verified, the index (+ its entry) into the inactive copy, then JAM_COMMIT (the device
 * checks it all, then writes the header). pool = the catalog entry, read(lba, n) = jam.mjs jams'.
 * The jam takes the pool's next id. Returns { id, name, start }. */
export async function sendBack(S, link, pool, read, bytes, progress = () => {}) {
  if ((await S.info(link)).proto < 9) throw new Error("sending a jam back needs installer 0.10.0 or later");
  const h = await poolHead((k, n) => read(pool.start + k, n));
  if (!h) throw new Error("the jam pool is not formatted yet (sp-1ll does it at its next start)");
  const n = bytes.length / BLOCK;
  if (h.count >= POOL_JAMS || h.wp + n > pool.len) throw new Error("the jam pool is full");
  const jam = withId(bytes, h.next), name = `jam ${String(h.next).padStart(3, "0")}`, at = pool.start + h.wp;
  for (let b = 0; b < n; b += CHUNK) {
    await S.songWrite(link, at + b, jam.subarray(b * BLOCK, Math.min(n, b + CHUNK) * BLOCK));
    progress(Math.min(n, b + CHUNK), n);
  }
  for (let b = 0; b < n; b += CRC_CHUNK) {
    const c = Math.min(CRC_CHUNK, n - b);
    if (await S.songCrc(link, at + b, c) !== crc32(jam.subarray(b * BLOCK, (b + c) * BLOCK))) throw new Error("the jam did not verify");
  }
  const count = h.count + 1, idx = new Uint8Array(Math.ceil(count * 64 / BLOCK) * BLOCK);
  idx.set(h.index);
  idx.set(jamEntry(jam, h.wp, { name }), h.count * 64);
  await S.songWrite(link, pool.start + 2 + 32 * (1 - h.act), idx);
  const nh = h.raw.slice(), d = dv(nh);
  d.setUint32(8, h.seq + 1, true); d.setUint32(12, h.wp + n, true); d.setUint32(16, count, true); d.setUint32(20, h.next + 1, true);
  nh[24] = 1 - h.act;
  d.setUint32(28, crc32(idx.subarray(0, count * 64)), true);
  d.setUint32(508, crc32(nh.subarray(0, 508)), true);
  await S.jamCommit(link, 1 - h.act, nh, n);
  return { id: h.next, name, start: h.wp };
}

/** 24-bit stereo 48 kHz WAV bytes (interleaved Int32Array of 24-bit values). */
export function wav24(s) {
  const b = new Uint8Array(44 + s.length * 3), d = dv(b), t = new TextEncoder();
  b.set(t.encode("RIFF"), 0); d.setUint32(4, 36 + s.length * 3, true);
  b.set(t.encode("WAVEfmt "), 8); d.setUint32(16, 16, true); d.setUint16(20, 1, true);
  d.setUint16(22, 2, true); d.setUint32(24, 48000, true); d.setUint32(28, 288000, true);
  d.setUint16(32, 6, true); d.setUint16(34, 24, true);
  b.set(t.encode("data"), 36); d.setUint32(40, s.length * 3, true);
  for (let i = 0, o = 44; i < s.length; i++, o += 3) { const v = Math.max(-8388608, Math.min(8388607, s[i])); b[o] = v & 255; b[o + 1] = v >> 8 & 255; b[o + 2] = v >> 16 & 255; }
  return b;
}
