// SPDX-License-Identifier: Apache-2.0
// The baked wash (apps/sp-1ll/engine/wash.h, render.h sp1ll_wash_*): a song's wash is rendered before the upload as
// up to 8 tracks ("bakes") of the stems in its group, each the grains at one level's settings; the player's wash fader
// picks among them. This file: the settings and their records, the renderer of the bakes, the player the audition's
// worklet runs (the same calls: what it plays at a level is that level's track), and the sand view's picture. No DOM.
import { lofi as down } from "./song.mjs";

export const LEVELS = 8, LAYERS = 4, N = 960, PAR = 160; // render.h
/** A level's params in its record's order (wash.h), each 0..255. */
export const LEVEL_KEYS = ["size", "density", "spread", "scan", "feedback", "keep", "reverse", "octaves", "drift", "tone", "pitch", "texture", "layers", "head", "gain"];
/** The devices after the wash, in the engine's order (the ring on the grains, then color and space on the whole mix),
 *  and each one's scene params in its record's order after the amount. */
export const DEVICES = { ring: ["pitch", "decay", "tone", "wet", "waves", "noise", "rate"], color: ["drive", "wow", "crush", "tone"], space: ["decay", "tone", "smear", "time", "wet"] };
export const ORDER = ["wash", "ring", "color", "space"];
const DEV_OFF = { space: 136, color: 144, ring: 152 };

const lerp = (a, b, t) => Math.round(a + (b - a) * t);
/** Level t (0 the lightest .. 1 the drown): from a few grains at the song's speed to four layers of long grains,
 *  sprayed over the window, scanning slowly, the window kept. */
export const levelDef = (t) => ({ size: lerp(110, 215, t), density: lerp(110, 255, t), spread: lerp(40, 210, t), scan: lerp(255, 40, t), feedback: lerp(0, 90, t),
  keep: lerp(0, 150, t), reverse: lerp(0, 70, t), octaves: 0, drift: lerp(0, 128, t), tone: 128, pitch: 128, texture: 0, layers: 1 + Math.round(3 * t), head: 255, gain: 0 });
export const levelsDef = (n) => [...Array(n)].map((_, k) => levelDef(n > 1 ? k / (n - 1) : 1));
const SCENES = {
  ring: [{ pitch: 128, decay: 150, tone: 128, wet: 180, waves: 80, noise: 0, rate: 128 }, { pitch: 128, decay: 230, tone: 160, wet: 255, waves: 200, noise: 60, rate: 100 }],
  color: [{ drive: 120, wow: 60, crush: 0, tone: 200 }, { drive: 200, wow: 0, crush: 140, tone: 128 }],
  space: [{ decay: 150, tone: 128, smear: 128, time: 128, wet: 160 }, { decay: 230, tone: 90, smear: 200, time: 180, wet: 200 }],
};
/** A wash: on (bake it into the upload), group (bit n: stem n of the upload's order), its levels, the fader, and the
 *  three devices, each an amount (its fader), the scene that is on and its two scenes. */
export const washDef = (n = 4) => ({ on: false, group: 0, fader: 255, levels: levelsDef(n),
  devices: Object.fromEntries(Object.keys(DEVICES).map((d) => [d, { amount: 0, scene: 0, scenes: SCENES[d].map((s) => ({ ...s })) }])) });

const u8 = (v) => Math.max(0, Math.min(255, Math.round(+v || 0)));
export function levelRecord(l) {
  const b = new Uint8Array(16);
  LEVEL_KEYS.forEach((k, i) => { b[i] = u8(l[k]); });
  b[12] = Math.max(1, Math.min(LAYERS, b[12]));
  return b;
}
/** The renderer's params (render.h): the levels, the fader (0..255), the song's key byte, the devices as they are now. */
export function washPar(w, key = 0x40, fader = w.fader) {
  const b = new Uint8Array(PAR), n = Math.max(1, Math.min(LEVELS, w.levels.length));
  b[0] = n; b[1] = u8(fader); b[2] = key;
  w.levels.slice(0, n).forEach((l, k) => b.set(levelRecord(l), 8 + 16 * k));
  for (const [d, keys] of Object.entries(DEVICES)) {
    const x = w.devices?.[d];
    if (x) b.set([u8(x.amount), ...keys.map((k) => u8(x.scenes[x.scene ? 1 : 0][k]))], DEV_OFF[d]);
  }
  return b;
}

/** A stem's 48 kHz frames (interleaved stereo Int16Array) at the engine's rate (48 kHz >> hs), as the device plays
 *  it: stored at its own rate (lofi 0-2, bits), each stored frame held where that rate is below the engine's. */
export function atRate(x, lofi, bits, hs) {
  const y = down(x, lofi, bits), rep = 1 << Math.max(0, lofi - hs);
  if (rep === 1) return y;
  const z = new Int16Array(y.length * rep);
  for (let k = 0; k < y.length >> 1; k++) for (let j = 0; j < rep; j++) { z[2 * (k * rep + j)] = y[2 * k]; z[2 * (k * rep + j) + 1] = y[2 * k + 1]; }
  return z;
}
/** Stems at the engine's rate -> { group, rest }: the sums of those in the mask and of the others, clipped. */
export function sums(pcm, mask) {
  const n = Math.max(...pcm.map((p) => p.length)), group = new Int16Array(n), rest = new Int16Array(n), acc = [new Int32Array(n), new Int32Array(n)];
  pcm.forEach((p, i) => { const a = acc[mask >> i & 1 ? 0 : 1]; for (let k = 0; k < p.length; k++) a[k] += p[k]; });
  for (let k = 0; k < n; k++) { group[k] = Math.max(-32768, Math.min(32767, acc[0][k])); rest[k] = Math.max(-32768, Math.min(32767, acc[1][k])); }
  return { group, rest };
}

/** Instantiate render.wasm (its bytes, or a compiled module). */
export async function washEngine(wasm) {
  const mod = wasm instanceof WebAssembly.Module ? wasm : await WebAssembly.compile(wasm);
  return (await WebAssembly.instantiate(mod, washImports(mod))).exports;
}
export function washImports(mod) {
  const env = {};
  for (const im of WebAssembly.Module.imports(mod)) if (im.kind === "function") env[im.name] = () => 1;
  return { env };
}

/** The player: the group's and the other stems' sums in (engine rate), the mix out, N frames a run, from frame 0
 *  or after seek. bakes: also keep every level's track of the last run. */
export class WashPlayer {
  constructor(w, group, rest, hs) {
    Object.assign(this, { w, group, rest: rest || new Int16Array(group.length), hs, frames: group.length >> 1, pos: 0 });
    w.sp1ll_wash_begin(hs);
  }
  set(par) { new Uint8Array(this.w.memory.buffer, this.w.sp1ll_wash_par(), PAR).set(par); }
  /** The next n (<= N) frames from pos: an Int16Array view of the mix (valid until the next run). Past the end: silence in. */
  run(n = N) {
    const w = this.w, a = 2 * this.pos, i16 = (p) => new Int16Array(w.memory.buffer, p, 2 * N);
    const fill = (dst, src) => { dst.fill(0, 0, 2 * n); if (a < src.length) dst.set(src.subarray(a, Math.min(src.length, a + 2 * n))); };
    fill(i16(w.sp1ll_wash_in()), this.group); fill(i16(w.sp1ll_wash_rest()), this.rest);
    w.sp1ll_wash_run(n);
    this.pos += n;
    return new Int16Array(w.memory.buffer, w.sp1ll_wash_out(), 2 * n);
  }
  bake(k, n = N) { return new Int16Array(this.w.memory.buffer, this.w.sp1ll_wash_bake(k), 2 * n); }
  /** Start again at frame f: the grains' windows filled from the second before it. */
  seek(f) {
    const pre = Math.min(f, Math.ceil((48000 >> this.hs) * 1.1 / N) * N);
    this.w.sp1ll_wash_begin(this.hs);
    this.pos = f - pre;
    while (this.pos < f) this.run(Math.min(N, f - this.pos));
  }
}

/** Every level's track: [Int16Array] (interleaved stereo, the group's length), from the song's start. */
export function renderBakes(w, wash, group, hs, key = 0x40, progress) {
  const p = new WashPlayer(w, group, null, hs), n = Math.max(1, Math.min(LEVELS, wash.levels.length));
  const out = [...Array(n)].map(() => new Int16Array(group.length));
  p.set(washPar({ levels: wash.levels }, key, 0));
  while (p.pos < p.frames) {
    const at = p.pos, m = Math.min(N, p.frames - at);
    p.run(m);
    for (let k = 0; k < n; k++) out[k].set(p.bake(k, m), 2 * at);
    progress?.(p.pos / p.frames);
  }
  return out;
}

// ---- the sand view: a grain falls from a funnel through the four devices' windows, each changing how it looks by its
// settings (not by the audio); what a window did stays on the grain below it. Three values a pixel: 0 black, 1 the
// LED dim, 2 the LED full.
export const SAND = { W: 64, H: 96, FUNNEL: 10, CLEAR: 10, WIN: 18, PERIOD: 44, SPEED: 0.5 };
const hash = (a, b) => { let x = (a * 374761393 + b * 668265263) >>> 0; x = ((x ^ (x >>> 13)) * 1274126177) >>> 0; return ((x ^ (x >>> 16)) >>> 0) / 4294967296; };
const fract = (x) => x - Math.floor(x);
/** What the picture needs of a wash (0..1 each): the wash by the fader (its amount: 0 at the bottom, the level it
 *  picks), the devices by their amounts and the scenes that are on. */
export function sandOf(w, fader = w.fader) {
  const n = w.levels.length, x = fader / 255 * n, l = w.levels[Math.min(n - 1, Math.max(0, Math.ceil(x) - 1))], dev = (d) => { const v = w.devices[d]; return { a: v.amount / 255, s: v.scenes[v.scene ? 1 : 0] }; };
  const r = dev("ring"), c = dev("color"), s = dev("space");
  return { wash: { a: Math.min(1, x), size: l.size / 255, dens: (1 + Math.floor(l.density * 7 / 255)) * l.layers / 32, spread: l.spread / 255, scan: l.scan / 255 },
    ring: { a: r.a * r.s.wet / 255, decay: r.s.decay / 255, waves: r.s.waves / 255 }, color: { a: c.a, drive: c.s.drive / 255, crush: c.s.crush / 255 },
    space: { a: s.a * s.s.wet / 255, decay: s.s.decay / 255 } };
}
const top = (k) => SAND.FUNNEL + SAND.CLEAR + SAND.WIN * k; // window k's first row
/** The grains in the view at frame t: [{ x, y, sz, b, trail }] pieces (x, y a piece's top-left; sz its side; b 1 dim,
 *  2 full; trail: dim pixels above it). skip: a device name whose window does nothing (the tests' identity). */
export function sandPieces(v, t, skip = "") {
  const { W, H, WIN, PERIOD, SPEED } = SAND, out = [];
  const on = (d) => d !== skip && v[d].a > 0;
  const slow = on("wash") ? 1 - 0.6 * v.wash.a * v.wash.size : 1;
  for (let i = Math.floor(t / PERIOD); i >= 0; i--) {
    const age = t - i * PERIOD;
    // the fall: the funnel's neck to the wash's window, slowed inside it, then on
    let y = SAND.FUNNEL - 1 + age * SPEED;
    const w0 = top(0);
    if (y > w0) { const inw = (y - w0) * slow; y = inw <= WIN ? w0 + inw : w0 + WIN + (y - w0 - WIN / slow); }
    if (y >= H + 14) break;
    const prog = (k) => Math.max(0, Math.min(1, (y - top(k)) / WIN)); // through window k
    let ps = [{ dx: 0, dy: 0, sz: 1, b: 2, j: 0 }];
    const uw = prog(0);
    if (on("wash") && uw > 0) { // the grain becomes a cloud; its pieces are dim until the scan passes over them
      const n = 1 + Math.round(v.wash.a * v.wash.dens * 23), sp = v.wash.spread * v.wash.a * 26 * uw, sz = 1 + Math.round(v.wash.a * v.wash.size * 2 * uw);
      const s = fract(t * (0.004 + 0.03 * v.wash.scan));
      ps = [...Array(n)].map((_, j) => {
        const ph = hash(i, 3 * j + 1), d = Math.abs(ph - s);
        return { dx: j ? (2 * hash(i, 3 * j + 2) - 1) * sp : 0, dy: j ? (2 * hash(i, 3 * j + 3) - 1) * 4 * uw * v.wash.a : 0, sz, b: Math.min(d, 1 - d) < 0.12 ? 2 : 1, lit: Math.min(d, 1 - d) < 0.12, j };
      });
    }
    const cx = W / 2;
    if (on("ring") && prog(1) > 0) { // a wave of light travels left to right over the cloud and lingers behind its front
      const xf = fract(t * (0.003 + 0.02 * v.ring.waves)) * W, linger = 2 + v.ring.decay * 20;
      // (a piece that takes part is full in the wave and dim outside it, unless the scan has it lit)
      for (const p of ps) if (hash(i, 97 + p.j) < v.ring.a) p.b = ((xf - (cx + p.dx)) % W + W) % W < linger || p.lit ? 2 : 1;
    }
    const uc = prog(2);
    if (on("color") && uc > 0) { // blockier and more of it full, with the drive and the crush
      const k = v.color.a * Math.max(v.color.drive, v.color.crush);

      for (const p of ps) { p.sz += Math.round(2 * k); if (hash(i, 197 + p.j) < k) p.b = 2; }
    }
    const us = prog(3), trail = on("space") ? Math.round(v.space.a * v.space.decay * 10 * us) : 0;
    for (const p of ps) out.push({ x: Math.round(cx + p.dx - (p.sz - 1) / 2), y: Math.round(y + p.dy) - (p.sz - 1), sz: p.sz, b: p.b, trail, g: i });
  }
  return out;
}
/** The picture at frame t: W x H values (0, 1, 2). sel: the device whose window is marked. */
export function sandFrame(v, t, sel = "", skip = "") {
  const { W, H, FUNNEL, WIN } = SAND, px = new Uint8Array(W * H), put = (x, y, b) => { if (x >= 0 && x < W && y >= 0 && y < H && px[y * W + x] < b) px[y * W + x] = b; };
  for (let y = 0; y < FUNNEL; y++) { const h = Math.max(1, Math.round((FUNNEL - 1 - y) * 1.6)); put(W / 2 - h, y, 1); put(W / 2 + h, y, 1); } // the funnel
  ORDER.forEach((d, k) => { // the windows: their sides, the marked one's full
    const b = d === sel ? 2 : 1, y0 = top(k);
    for (let y = y0 + 1; y < y0 + WIN - 1; y++) { put(0, y, b); put(W - 1, y, b); }
    for (let x = 0; x < 4; x++) { put(x, y0, b); put(W - 1 - x, y0, b); put(x, y0 + WIN - 1, b); put(W - 1 - x, y0 + WIN - 1, b); }
  });
  for (const p of sandPieces(v, t, skip)) {
    for (let k = 1; k <= p.trail; k++) for (let a = 0; a < p.sz; a++) put(p.x + a, p.y - k, 1);
    for (let a = 0; a < p.sz; a++) for (let c = 0; c < p.sz; c++) put(p.x + a, p.y + c, p.b);
  }
  return px;
}
