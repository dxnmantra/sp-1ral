// SPDX-License-Identifier: Apache-2.0
// The baked wash (apps/sp-1ll/engine/wash.h, render.h sp1ll_wash_*): a song's wash is rendered before the upload as
// up to 8 tracks ("bakes") of the stems in its group, each the grains at one level's settings; the player's wash fader
// picks among them. This file: the settings and their records, the renderer of the bakes, the player the audition's
// worklet runs (the same calls: what it plays at a level is that level's track), and the sand view's picture. No DOM,
// no imports (the worklet loads it).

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

/** A stem as stored (y: song.mjs lofi(x, lofi, bits), interleaved stereo at 48 kHz >> lofi) at the engine's rate
 *  (48 kHz >> hs), as the device plays it: each stored frame held where its rate is below the engine's. */
export function atRate(y, lofi, hs) {
  const rep = 1 << Math.max(0, lofi - hs);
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
    Object.assign(this, { w, group, rest: rest || new Int16Array(group.length), hs, frames: group.length >> 1, pos: 0, fresh: true });
    w.sp1ll_wash_begin(hs);
  }
  set(par) { new Uint8Array(this.w.memory.buffer, this.w.sp1ll_wash_par(), PAR).set(par); }
  /** The next n (<= N) frames from pos: an Int16Array view of the mix (valid until the next run). Past the end: silence in. */
  run(n = N) {
    if (this.fresh) this.fill();
    const w = this.w, a = 2 * this.pos, i16 = (p) => new Int16Array(w.memory.buffer, p, 2 * N);
    const fill = (dst, src) => { dst.fill(0, 0, 2 * n); if (a < src.length) dst.set(src.subarray(a, Math.min(src.length, a + 2 * n))); };
    fill(i16(w.sp1ll_wash_in()), this.group); fill(i16(w.sp1ll_wash_rest()), this.rest);
    w.sp1ll_wash_run(n);
    this.pos += n;
    return new Int16Array(w.memory.buffer, w.sp1ll_wash_out(), 2 * n);
  }
  bake(k, n = N) { return new Int16Array(this.w.memory.buffer, this.w.sp1ll_wash_bake(k), 2 * n); }
  /** Start again at frame f: the grains' windows filled from the second before it. */
  seek(f) { this.pos = f; this.fresh = true; }
  /** The grains' windows filled (with the settings as they are at the first run) from the 1.1 s before pos; at the
   *  song's start, where there is none, from its first 1.1 s: a wash starts with sound, a bake as the audition. */
  fill() {
    const f = this.pos, pre = Math.ceil((48000 >> this.hs) * 1.1 / N) * N;
    this.fresh = false;
    this.w.sp1ll_wash_begin(this.hs);
    this.pos = Math.max(0, f - pre);
    for (const end = this.pos + pre; this.pos < end;) this.run(Math.min(N, end - this.pos));
    this.pos = f;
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

// ---- the sand view: grains fall slowly from a funnel through the four devices' windows. A grain is a particle
// (position, velocity, a slow gravity, a little drag, soft side walls); each window is a rule on the particles
// inside it, by its device's settings (not by the audio), and what it did stays on the particle below it. Three
// values a pixel: 0 black, 1 the LED dim, 2 the LED full. Everything random is a hash of the grain and the piece:
// the same settings give the same pictures.
export const SAND = { W: 64, H: 96, FUNNEL: 10, CLEAR: 10, WIN: 18, PERIOD: 150, G: 0.0012, DRAG: 0.012 }; // a fall of 0.1 pixel a frame
const hash = (a, b) => { let x = (a * 374761393 + b * 668265263) >>> 0; x = ((x ^ (x >>> 13)) * 1274126177) >>> 0; return ((x ^ (x >>> 16)) >>> 0) / 4294967296; };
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
/** The view's state: step(v) moves it a frame on under the settings v (sandOf), frame(sel) is its picture. */
export class Sand {
  constructor() { this.t = 0; this.ps = []; this.v = null; }
  /** skip: a device name whose window does nothing (the tests' identity). */
  step(v, skip = "") {
    const { W, H, WIN, PERIOD, G, DRAG } = SAND, on = (d) => d !== skip && v[d].a > 0, t = this.t++, born = [];
    this.v = v; this.skip = skip;
    if (t % PERIOD === 0) this.ps.push({ g: t / PERIOD, j: 0, x: W / 2, y: SAND.FUNNEL - 1, vx: 0, vy: 0.1, sz: 1, cloud: false, lit: 0, nx: 0, nv: 0, blk: 0, hot: false, trail: 0 });
    // the wash's band (rows, top to bottom over the view at the scan's speed), the ring's front (columns, left to right)
    this.band = on("wash") ? (t * (0.05 + 0.5 * v.wash.scan)) % H : -1;
    this.front = on("ring") ? (t * (0.08 + 0.5 * v.ring.waves)) % W : -1;
    for (const p of this.ps) {
      const k = Math.floor((p.y - top(0)) / WIN), d = k >= 0 && k < 4 ? ORDER[k] : "";
      if (d === "wash" && on(d) && !p.cloud) { // the grain bursts: pieces by the density, their speed apart by the spread, their size by the size
        const n = Math.round(v.wash.a * v.wash.dens * 15);
        p.cloud = true; p.sz = 1 + Math.round(v.wash.a * v.wash.size * 1.4);
        for (let j = 1; j <= n; j++) born.push({ ...p, j, vx: (2 * hash(p.g, 3 * j) - 1) * (0.02 + 0.14 * v.wash.spread) * v.wash.a, vy: p.vy * (0.6 + 0.8 * hash(p.g, 3 * j + 1)) });
      }
      if (d === "ring" && on(d) && hash(p.g, 97 + p.j) < v.ring.a) { // the front passes: lit, and pushed along; then it swings back
        const dx = this.front - p.x;
        if (dx >= 0 && dx < 1.5) { p.lit = Math.round(8 + 110 * v.ring.decay); p.nv += 0.25; }
      }
      if (d === "color" && on(d)) { // blocky: on a coarser grid, bigger, more of them full
        const c = v.color.a * Math.max(v.color.drive, v.color.crush);
        p.blk = Math.max(p.blk, Math.round(1 + 2.4 * c)); p.hot = p.hot || hash(p.g, 197 + p.j) < 0.3 + 0.7 * c;
      }
      if (d === "space" && on(d)) { p.vy *= 1 - 0.05 * v.space.a; p.trail = Math.max(p.trail, Math.round(2 + 12 * v.space.a * v.space.decay)); } // it floats, and leaves a trail
      p.nv += -0.02 * p.nx - 0.06 * p.nv; p.nx += p.nv; p.lit -= p.lit > 0;
      if (p.cloud && p.j) p.vx += (hash(p.g * 131 + p.j, t >> 5) - 0.5) * 0.004; // a small drift
      p.vy = Math.max(0.02, (p.vy + G) * (1 - DRAG)); p.vx *= 1 - DRAG / 4;
      p.x += p.vx; p.y += p.vy;
      if (p.x < 5) { p.x = 5; p.vx = Math.abs(p.vx) * 0.6; } else if (p.x > W - 6) { p.x = W - 6; p.vx = -Math.abs(p.vx) * 0.6; } // soft walls
    }
    this.ps = [...this.ps, ...born].filter((p) => p.y < H + 16);
  }
  /** The picture: W x H values (0, 1, 2). sel: the device whose window is marked. */
  frame(sel = "") {
    const { W, H, FUNNEL, WIN } = SAND, px = new Uint8Array(W * H), put = (x, y, b) => { if (x >= 0 && x < W && y >= 0 && y < H && px[y * W + x] < b) px[y * W + x] = b; };
    for (let y = 0; y < FUNNEL; y++) { const h = Math.max(1, Math.round((FUNNEL - 1 - y) * 1.6)); put(W / 2 - h, y, 1); put(W / 2 + h, y, 1); } // the funnel
    ORDER.forEach((d, k) => { // the windows: their sides, the marked one's full
      const b = d === sel ? 2 : 1, y0 = top(k);
      for (let y = y0 + 1; y < y0 + WIN - 1; y++) { put(0, y, b); put(W - 1, y, b); }
      for (let x = 0; x < 4; x++) { put(x, y0, b); put(W - 1 - x, y0, b); put(x, y0 + WIN - 1, b); put(W - 1 - x, y0 + WIN - 1, b); }
    });
    if (this.front >= 0) for (let y = top(1) + 1; y < top(1) + WIN - 1; y += 2) put(Math.round(this.front), y, 1); // the ring's front, in its window
    for (const p of this.ps) {
      const sz = p.sz + p.blk, g = p.blk ? p.blk + 1 : 1, y0 = p.blk ? top(2) : 0; // a blocky piece sits on its grid (never above the color window)
      const x = Math.floor(Math.round(p.x + p.nx - (sz - 1) / 2) / g) * g, y = Math.max(y0, Math.floor(Math.round(p.y) / g) * g);
      const b = !p.cloud || p.hot || p.lit > 0 || Math.abs(p.y - this.band) < 2.5 ? 2 : 1; // a cloud's piece is dim but under the band
      for (let k = 1; k <= p.trail && y - k >= top(3); k++) for (let a = 0; a < sz; a++) put(x + a, y - k, 1);
      for (let a = 0; a < sz; a++) for (let c = 0; c < sz; c++) put(x + a, y + c, b);
    }
    return px;
  }
}
