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
export const DEVICES = { ring: ["pitch", "decay", "tone", "wet", "waves", "noise", "rate"], color: ["drive", "wow", "crush", "tone", "noise"], space: ["decay", "tone", "smear", "time", "wet"] };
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
  color: [{ drive: 120, wow: 60, crush: 0, tone: 200, noise: 0 }, { drive: 200, wow: 0, crush: 140, tone: 128, noise: 90 }],
  space: [{ decay: 150, tone: 128, smear: 128, time: 128, wet: 160 }, { decay: 230, tone: 90, smear: 200, time: 180, wet: 200 }],
};
/** A wash: on (bake it into the upload), group (bit n: stem n of the upload's order), its levels, the fader, and the
 *  three devices, each an amount (its fader), the scene that is on and its two scenes. */
export const washDef = (n = 4) => ({ on: false, group: 0, fader: 255, preset: "default", edited: false, levels: levelsDef(n),
  devices: Object.fromEntries(Object.keys(DEVICES).map((d) => [d, { amount: 0, scene: 0, scenes: SCENES[d].map((s) => ({ ...s })) }])) });


// ---- presets: the whole wash's sound (the level count, every level, the devices' scenes), not the group, the
// fader or the amounts ----
/** The deeper ladder's top: long grains in four layers, the scan nearly still, most of the window kept, a third of the
 *  grains reversed: the song is not followed any more. Its bottom is the default's. */
const DEEP = { size: 240, density: 255, spread: 230, scan: 10, feedback: 100, keep: 200, reverse: 110, octaves: 0, drift: 180, tone: 128, pitch: 128, texture: 0, layers: 4, head: 255, gain: 0 };
const deepDef = (n) => [...Array(n)].map((_, k) => { const t = n > 1 ? k / (n - 1) : 1, a = levelDef(0); return Object.fromEntries(LEVEL_KEYS.map((key) => [key, lerp(a[key], DEEP[key], t)])); });
const scenesDef = () => Object.fromEntries(Object.keys(DEVICES).map((d) => [d, SCENES[d].map((s) => ({ ...s }))]));
/** The built-in presets, by name: { levels, scenes: { device: its two scenes } }. */
export const PRESETS = { default: () => ({ levels: levelsDef(4), scenes: scenesDef() }), deep: () => ({ levels: deepDef(4), scenes: scenesDef() }) };
/** A wash's sound as a preset. */
export const presetOf = (w) => ({ levels: w.levels.map((l) => Object.fromEntries(LEVEL_KEYS.map((k) => [k, l[k]]))),
  scenes: Object.fromEntries(Object.keys(DEVICES).map((d) => [d, w.devices[d].scenes.map((s) => Object.fromEntries(DEVICES[d].map((k) => [k, s[k] ?? 0])))])) });
/** A preset into a wash (its group, fader, amounts and scene keys stay); name: the preset now in use, not edited. */
export function applyPreset(w, p, name) {
  w.levels = p.levels.slice(0, LEVELS).map((l) => ({ ...l }));
  for (const d of Object.keys(DEVICES)) if (p.scenes?.[d]?.length === 2) w.devices[d].scenes = p.scenes[d].map((s) => ({ ...s }));
  w.preset = name; w.edited = false;
  return w;
}
/** The shown page back to its defaults: the level at its place on the default ladder, or a device's scene. */
export function resetPage(w, page, level) {
  if (page === "wash") { const n = w.levels.length; w.levels[level] = levelDef(n > 1 ? level / (n - 1) : 1); } else { const x = w.devices[page], i = x.scene ? 1 : 0; x.scenes[i] = { ...SCENES[page][i] }; }
  w.edited = true;
  return w;
}

const u8 = (v) => Math.max(0, Math.min(255, Math.round(+v || 0)));
export function levelRecord(l) {
  const b = new Uint8Array(16);
  LEVEL_KEYS.forEach((k, i) => { b[i] = u8(l[k]); });
  b[12] = Math.max(1, Math.min(LAYERS, b[12]));
  return b;
}
/** The renderer's params (render.h): the levels, the fader (0..255), the song's key byte, the devices as they are now. */
export function washPar(w, key = 0x40, fader = w.fader, only = false) {
  const b = new Uint8Array(PAR), n = Math.max(1, Math.min(LEVELS, w.levels.length));
  b[0] = n; b[1] = u8(fader); b[2] = key; b[4] = only ? 1 : 0; // (only: the audition's "wash only", no dry part in the mix)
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
    Object.assign(this, { w, group, rest: rest || (group && new Int16Array(group.length)), hs, frames: group ? group.length >> 1 : 0, pos: 0, fresh: true, stems: null });
    w.sp1ll_wash_begin(hs);
  }
  /** In place of the two sums: the stems themselves, summed as they play (sums()' sums): those of the mask group into
   *  the wash, the others beside it, a muted one (mask mute) in neither. Changed while it plays: heard from the next run. */
  mix(stems, group, mute = 0) {
    Object.assign(this, { stems, gm: group, mute, frames: Math.max(...stems.map((x) => x.length)) >> 1 });
    this.acc ||= [new Int32Array(2 * N), new Int32Array(2 * N)];
  }
  set(par) { new Uint8Array(this.w.memory.buffer, this.w.sp1ll_wash_par(), PAR).set(par); }
  /** The next n (<= N) frames from pos: an Int16Array view of the mix (valid until the next run). Past the end: silence in. */
  run(n = N) {
    if (this.fresh) this.fill();
    const w = this.w, a = 2 * this.pos, i16 = (p) => new Int16Array(w.memory.buffer, p, 2 * N);
    const fill = (dst, src) => { dst.fill(0, 0, 2 * n); if (a < src.length) dst.set(src.subarray(a, Math.min(src.length, a + 2 * n))); };
    if (this.stems) {
      const acc = this.acc, dst = [i16(w.sp1ll_wash_in()), i16(w.sp1ll_wash_rest())];
      acc[0].fill(0, 0, 2 * n); acc[1].fill(0, 0, 2 * n);
      this.stems.forEach((x, k) => { if (this.mute >> k & 1) return; const c = acc[this.gm >> k & 1 ? 0 : 1], m = Math.min(2 * n, x.length - a); for (let j = 0; j < m; j++) c[j] += x[a + j]; });
      for (let c = 0; c < 2; c++) for (let j = 0; j < 2 * n; j++) dst[c][j] = Math.max(-32768, Math.min(32767, acc[c][j]));
    } else { fill(i16(w.sp1ll_wash_in()), this.group); fill(i16(w.sp1ll_wash_rest()), this.rest); }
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

/** A wash's levels at another count: one ladder from light to drown. A level that was edited (ed) keeps its settings
 *  and its place along the ladder (the first stays first, the last last); the others are the new count's defaults.
 *  The edited ones are not sorted by depth (an edit has no one depth): between defaults they stand where they stood. */
export function relevel(levels, n) {
  const out = levelsDef(n), m = levels.length;
  levels.forEach((l, i) => { if (l.ed) out[m > 1 ? Math.round(i * (n - 1) / (m - 1)) : 0] = l; });
  return out;
}

// ---- the sand view: grains fall slowly from a funnel through the four devices' windows, one under the other, each a
// band between two rules. A grain is a particle (position, velocity, a slow gravity, a little drag, soft side walls), a
// cell or two in size; each window is a rule on the particles inside it, by its device's settings (not by the audio),
// and what it did stays on the particle below it: a device shows only in what it does to the sand. Three values a
// cell: 0 black, 1 the LED dim, 2 the LED full. Everything random is a hash of the grain and the piece: the same
// settings and size give the same pictures.
export const SAND = { PERIOD: 18, MAX: 8192, PIECES: 7, FALL: 40 * 60 }; // (frames between two grains; pieces a grain at the densest; frames through the view)
const hash = (a, b) => { let x = (a * 374761393 + b * 668265263) >>> 0; x = ((x ^ (x >>> 13)) * 1274126177) >>> 0; return ((x ^ (x >>> 16)) >>> 0) / 4294967296; };
/** What the picture needs of a wash (0..1 each): the wash by the fader (its amount: 0 at the bottom, the level it
 *  picks), the devices by their amounts and the scenes that are on. */
export function sandOf(w, fader = w.fader) {
  const n = w.levels.length, x = fader / 255 * n, l = w.levels[Math.min(n - 1, Math.max(0, Math.ceil(x) - 1))], dev = (d) => { const v = w.devices[d]; return { a: v.amount / 255, s: v.scenes[v.scene ? 1 : 0] }; };
  const r = dev("ring"), c = dev("color"), s = dev("space");
  return { wash: { a: Math.min(1, x), size: l.size / 255, dens: (1 + Math.floor(l.density * 7 / 255)) * l.layers / 32, spread: l.spread / 255, scan: l.scan / 255 },
    ring: { a: r.a * r.s.wet / 255, decay: r.s.decay / 255, waves: r.s.waves / 255 }, color: { a: c.a, drive: c.s.drive / 255, crush: c.s.crush / 255, noise: (c.s.noise || 0) / 255 },
    space: { a: s.a * s.s.wet / 255, decay: s.s.decay / 255 } };
}
const F_CLOUD = 1, F_HOT = 2, F_TRAIL = 4, F_NOISE = 8, F_FINE = 16, F_ECHO = 32;
/** The view's state at W x H cells: step(v) moves it a frame on under the settings v (sandOf), frame(sel) is its
 *  picture. The funnel lets out a thin steady stream of grains (one every PERIOD frames, each a cell or two off the
 *  center line): that is the picture with everything at its minimum, and what every device acts on. What a device
 *  does to a particle is by the settings as they are now, for every particle in or under its window: a change shows
 *  in the whole view at once. The particles are typed arrays (n of them): x, y, vx, vy, nx / nv (the ring's push and
 *  its swing back), g (the grain), j (the piece: 0 the grain itself), pc (a grain's pieces out), sz, blk (the color's
 *  block), trail, lit (frames), fl (F_CLOUD a wash's piece, F_HOT, F_TRAIL, F_NOISE: it has shed its noise, F_FINE: a
 *  speck of it, F_ECHO: a ring's echo). */
export class Sand {
  constructor(W = 256, H = 448) {
    const M = SAND.MAX, f = () => new Float32Array(M), b = () => new Uint8Array(M);
    Object.assign(this, { W, H, cx: W >> 1, t: 0, n: 0, band: -1, front: -1, v: null, skip: "", s0: 0, nz0: 0,
      FUNNEL: Math.round(H * 0.06), CLEAR: Math.round(H * 0.06), x: f(), y: f(), vx: f(), vy: f(), nx: f(), nv: f(), tv: f(),
      g: new Uint16Array(M), j: new Uint16Array(M), lit: new Uint16Array(M), pc: b(), sz: b(), blk: b(), trail: b(), fl: b(), px: new Uint8Array(W * H) });
    this.WIN = Math.floor((H - this.FUNNEL - this.CLEAR) / 4);
    this.GAP = Math.max(2, Math.round(this.WIN / 16)); // a window's rules stand this far inside it: between two windows, twice that of black
    this.fall = H / SAND.FALL;
  }
  top(k) { return this.FUNNEL + this.CLEAR + this.WIN * k; } // window k's first row
  add(g, j, x, y, vx, vy, sz, fl) {
    const i = this.n; if (i >= SAND.MAX) return;
    this.n++; this.tv[i] = j ? this.fall * (0.55 + 0.9 * hash(g, 7 * j + 5)) : this.fall; /* (a piece's own speed of fall: a burst becomes a cloud, not a row) */ this.x[i] = Math.min(this.W - 5, Math.max(4, x)); this.y[i] = y; this.vx[i] = vx; this.vy[i] = vy; this.nx[i] = this.nv[i] = 0;
    this.g[i] = g; this.j[i] = j; this.sz[i] = sz; this.fl[i] = fl; this.blk[i] = this.trail[i] = this.lit[i] = this.pc[i] = 0;
  }
  /** skip: a device name whose window does nothing (the tests' identity). */
  step(v, skip = "") {
    const { W, H, WIN, fall } = this, on = (d) => d !== skip && v[d].a > 0, t = this.t++, n0 = this.n, t0 = this.top(0), t2 = this.top(2), t3 = this.top(3), drag = 0.012;
    const wa = on("wash"), ri = on("ring"), co = on("color"), sp = on("space"), cc = v.color.a * Math.max(v.color.drive, v.color.crush);
    // the wash: pieces a grain by the density, their speed apart by the spread, some of 2 cells by the size
    const want = wa ? Math.max(1, Math.round(v.wash.a * v.wash.dens * SAND.PIECES)) : 0, s = wa ? (0.15 + v.wash.spread) * v.wash.a * W / 3600 : 0, big = wa ? v.wash.size * v.wash.a * 0.6 : 0;
    const re = this.s0 > 0 && s > 0 ? s / this.s0 : 1, nz = co ? v.color.a * (v.color.noise || 0) : 0, renz = nz !== this.nz0, bl = cc > 0.5 ? 3 : 2, tr = sp ? Math.round(4 + 28 * v.space.a * v.space.decay) : 0;
    this.v = v; this.skip = skip; this.s0 = s; this.nz0 = nz;
    if (t % SAND.PERIOD === 0) { const g = t / SAND.PERIOD & 65535; this.add(g, 0, this.cx + Math.round(3 * hash(g, 11) - 1.5), this.FUNNEL - 1, 0, fall, 1, 0); }
    // the wash's band (rows, down the view at the scan's speed), the ring's front (columns, left to right in 3 to 8 s)
    this.band = wa ? (t * H / 600 * (0.2 + v.wash.scan)) % H : -1;
    const f0 = this.front, f1 = ri ? (t * W / (480 - 300 * v.ring.waves)) % W : -1;
    this.front = f1;
    for (let i = 0; i < n0; i++) {
      const y = this.y[i], k = Math.floor((y - t0) / WIN), g = this.g[i], j = this.j[i];
      let fl = this.fl[i];
      if (!j && y >= t0) { // a grain in or under the wash's window: its pieces, as many as the density says now (a later one where it would be by now)
        for (; this.pc[i] < want; this.pc[i]++) { const q = this.pc[i] + 1, age = (y - t0) / fall, vx = (2 * hash(g, 3 * q) - 1) * s;
          this.add(g, q, this.x[i] + vx * age, y + (0.9 * hash(g, 7 * q + 5) - 0.45) * (y - t0), vx, fall * (0.5 + hash(g, 3 * q + 1)), 1, F_CLOUD); }
        this.pc[i] = want;
      }
      if (fl & F_CLOUD && !(fl & (F_FINE | F_ECHO))) { // a piece: gone when the density has no place for it; its spread and size the settings'
        if (j > want) { this.y[i] = H + 99; continue; }
        this.vx[i] *= re * (k === 0 ? 1.0015 : 1); this.sz[i] = hash(g, 3 * j + 2) < big ? 2 : 1;
      }
      if (fl & F_ECHO && !ri || fl & F_FINE && (!nz || renz)) { this.y[i] = H + 99; continue; }
      if (renz) fl &= ~F_NOISE;
      if (!ri) this.lit[i] = 0;
      if (k === 1 && ri) { // the front passes a piece: it is lit, and pushed along; then it swings back and forth
        const x = this.x[i], xs = (x + 1.5 * (y - t0 - WIN)) % W; // (the front leans: it reaches a piece further down later, so a column bends as a wave)
        if (f0 >= 0 && (f0 <= f1 ? xs > f0 && xs <= f1 : xs > f0 || xs <= f1)) { this.lit[i] = Math.round((480 - 300 * v.ring.waves) * (0.3 + 0.7 * v.ring.decay)); /* (lit for a part of the front's round, by the decay) */ this.nv[i] += (0.25 + 0.75 * v.ring.a) * W / 250;
          // a grain leaves echoes of itself, carried on by the wave
          if (!j) for (let q = 1; q <= 3; q++) this.add(g, 1000 + 8 * (t & 4095) + q, x, y, W / (480 - 300 * v.ring.waves) * q / 5, this.vy[i], 1, F_CLOUD | F_ECHO); }
      }
      // the color, from its window down: chunkier (a block of 2 or 3 cells on a coarser grid, more of them full), and
      // its noise: a second, finer cloud around each, of single dim cells (a lone grain sheds the most)
      if (y >= t2 && co && !(fl & F_FINE)) {
        this.blk[i] = bl; fl = hash(g, 197 + j) < 0.3 + 0.7 * cc ? fl | F_HOT : fl & ~F_HOT;
        if (nz && !(fl & F_NOISE)) {
          const m = j ? Math.floor(1.2 * nz + hash(g, 419 + j)) : Math.round(6 * nz), jj = (j * 13 + 40000) & 65535;
          fl |= F_NOISE;
          for (let q = 1; q <= m; q++) this.add(g, (jj + q) & 65535 || 1, this.x[i] + (2 * hash(g, jj + 5 * q) - 1) * W / 24, y + hash(g, jj + 5 * q + 1) * WIN / 4,
            (2 * hash(g, jj + 5 * q + 2) - 1) * W / 9000, this.vy[i], 1, F_CLOUD | F_FINE);
        }
      } else { this.blk[i] = 0; fl &= ~F_HOT; }
      if (y >= t3 && sp) { // the space: it floats, and leaves a thin trail (every grain, some of a cloud's pieces)
        this.vy[i] *= 1 - 0.03 * v.space.a; this.trail[i] = tr;
        fl = !j || hash(g, 311 + j) < 0.3 ? fl | F_TRAIL : fl & ~F_TRAIL;
      } else { this.trail[i] = 0; fl &= ~F_TRAIL; }
      this.fl[i] = fl;
      this.nv[i] += -0.004 * this.nx[i] - 0.004 * this.nv[i]; this.nx[i] += this.nv[i]; if (this.lit[i]) this.lit[i]--;
      if (j) this.vx[i] += (hash(g * 131 + j, t >> 5) - 0.5) * 0.0015 * W / 256; // a small drift
      this.vy[i] = Math.max(fall / 5, (this.vy[i] + this.tv[i] * drag) * (1 - drag)); this.vx[i] *= 1 - drag / 12;
      this.x[i] += this.vx[i]; this.y[i] += this.vy[i];
      if (this.x[i] < 4) { this.x[i] = 4; this.vx[i] = Math.abs(this.vx[i]) * 0.6; } else if (this.x[i] > W - 5) { this.x[i] = W - 5; this.vx[i] = -Math.abs(this.vx[i]) * 0.6; } // soft walls
    }
    let m = 0; // the ones past the view go
    for (let i = 0; i < this.n; i++) {
      if (this.y[i] >= H + 40) continue;
      if (m !== i) for (const a of [this.x, this.y, this.vx, this.vy, this.nx, this.nv, this.tv, this.g, this.j, this.lit, this.pc, this.sz, this.blk, this.trail, this.fl]) a[m] = a[i];
      m++;
    }
    this.n = m;
  }
  /** The picture: W x H values (0, 1, 2), valid until the next frame(). sel: the device whose window is marked. */
  frame(sel = "") {
    const { W, H, FUNNEL, WIN, GAP, cx, px } = this;
    const put = (x, y, b) => { if (x >= 0 && x < W && y >= 0 && y < H && px[y * W + x] < b) px[y * W + x] = b; };
    px.fill(0);
    for (let y = 0; y < FUNNEL; y++) { const h = Math.max(1, Math.round((FUNNEL - 1 - y) * 1.6)); put(cx - h, y, 1); put(cx + h, y, 1); } // the funnel
    ORDER.forEach((d, k) => { // a window: a rule along its top and its bottom: the marked one's full and two rows, the others' dim and one
      const y0 = this.top(k) + GAP, y1 = this.top(k) + WIN - 1 - GAP;
      if (d === sel) { px.fill(2, y0 * W, (y0 + 2) * W); px.fill(2, (y1 - 1) * W, (y1 + 1) * W); } else { px.fill(1, y0 * W, y0 * W + W); px.fill(1, y1 * W, y1 * W + W); }
    });
    for (let i = 0; i < this.n; i++) {
      const blk = this.blk[i], sz = blk || (this.lit[i] ? 2 : this.sz[i]), g = blk ? 2 * blk : 1, y0 = blk ? this.top(2) : 0; // a block sits on a grid twice its size (never above the color window)
      const x = Math.floor(Math.round(this.x[i] + this.nx[i]) / g) * g, y = Math.max(y0, Math.floor(Math.round(this.y[i]) / g) * g), lit = this.lit[i];
      const b = !(this.fl[i] & F_CLOUD) || this.fl[i] & (F_HOT | F_ECHO) || lit || Math.abs(this.y[i] - this.band) < H / 60 ? 2 : 1; // a cloud's piece is dim but under the band; a grain, an echo, a lit or hot one full
      if (this.fl[i] & F_TRAIL) for (let q = 1, tr = this.trail[i]; q <= tr && y - q >= this.top(3); q += q < tr / 3 ? 1 : q < 2 * tr / 3 ? 2 : 3) put(x, y - q, 1); // one cell wide, thinning out
      for (let a = 0; a < sz; a++) for (let c = 0; c < sz; c++) put(x + a, y + c, b);
    }
    return px;
  }
}
