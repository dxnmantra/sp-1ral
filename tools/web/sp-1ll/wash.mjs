// SPDX-License-Identifier: Apache-2.0
// The baked wash (apps/sp-1ll/engine/wash.h, render.h sp1ll_wash_*): a song's wash is rendered before the upload as
// up to 8 tracks ("bakes") of the stems in its group, each the grains at one level's settings; the player's wash fader
// picks among them. This file: the settings and their records, the renderer of the bakes, the player the audition's
// worklet runs (the same calls: what it plays at a level is that level's track), and the sand view's picture. No DOM,
// no imports (the worklet loads it).

export const LEVELS = 8, LAYERS = 4, N = 960, PAR = 224, PAR_MK = 160, PAR_CUT = 192; // render.h
/** A level's params in its record's order (wash.h), each 0..255. */
export const LEVEL_KEYS = ["size", "density", "spread", "scan", "feedback", "keep", "reverse", "octaves", "drift", "tone", "pitch", "texture", "layers", "head", "gain", "memory"];
/** The devices after the wash, in the engine's order (the ring on the grains, then color and space on the whole mix),
 *  and each one's params in its record's order after the amount. */
export const DEVICES = { ring: ["pitch", "decay", "tone", "wet", "waves", "noise", "rate"], color: ["drive", "wow", "crush", "tone", "noise"], space: ["decay", "tone", "smear", "time", "wet"] };
export const ORDER = ["wash", "ring", "color", "space"];
const DEV_OFF = { space: 136, color: 144, ring: 152 };

const lerp = (a, b, t) => Math.round(a + (b - a) * t);
/** Level t (0 the lightest .. 1 the drown): from a few grains at the song's speed to four layers of long grains,
 *  sprayed over the window, scanning slowly, the window kept. */
export const levelDef = (t) => ({ size: lerp(110, 215, t), density: lerp(110, 255, t), spread: lerp(40, 210, t), scan: lerp(255, 40, t), feedback: lerp(0, 90, t),
  keep: lerp(0, 150, t), reverse: lerp(0, 70, t), octaves: 0, drift: lerp(0, 128, t), tone: 128, pitch: 128, texture: 0, layers: 1 + Math.round(3 * t), head: 255, gain: 0, memory: 0 });
export const levelsDef = (n) => [...Array(n)].map((_, k) => levelDef(n > 1 ? k / (n - 1) : 1));
/** A device's sound: what it is with its amount all the way up (the engine's defaults, engine.c wsc_def). */
const SOUNDS = {
  ring: { pitch: 128, decay: 150, tone: 128, wet: 180, waves: 80, noise: 0, rate: 128 },
  color: { drive: 120, wow: 60, crush: 0, tone: 200, noise: 0 },
  space: { decay: 150, tone: 128, smear: 128, time: 128, wet: 160 },
};
/** A device's amount under its fader at f (0..255), as the engine counts it (engine.c bk_amt). Its two scenes are the
 *  two halves of the one range: the first from nothing to the middle over the whole travel; the second nothing at the
 *  fader's bottom (below FLOOR), and from just above the middle to the top. */
export const FLOOR = 8;
export const amountOf = (f, scene) => (!scene ? f >> 1 : f < FLOOR ? 0 : 128 + Math.floor((f - FLOOR) * 127 / (255 - FLOOR)));
/** A wash: on (bake it into the upload), group (bit n: stem n of the upload's order), its levels, the fader, and the
 *  three devices, each a fader (amount), the scene that is on (the half of the range the fader has) and its sound. */
// ---- the cut curve: what is taken out of what the grains get (render.h: the filter; here its points) ----
/** The curve's limits: its points (2 .. 6, { hz, db }: 20 Hz .. 20 kHz, 0 .. -48 dB, the floor), the joins. */
export const CUT = { MIN: 2, MAX: 6, LO: 20, HI: 20000, FLOOR: -48, JOINS: ["stepped", "linear", "curved"], APART: 1.12, SLOPE: 24 };
/** The curve that is the low cut knob of before at v (0 off, 1 .. 255: 20 Hz .. 400 Hz): the knob was two one-pole
 *  high-passes at its frequency fc, 20 log10(1 + (fc / f)^2) dB down at f; the curve is six points on that (0.2 dB
 *  over it, the line between two of them passing as much under), closer where it bends (evenly by atan(f / fc)), from
 *  where it meets the floor (or 20 Hz, if that comes first) to 6 fc, where it is at 0. */
export function cutOfCorner(fc) {
  const down = (r) => -20 * Math.log10(1 + 1 / (r * r)), from = Math.atan(Math.max(CUT.LO / fc, 1 / Math.sqrt(10 ** (-CUT.FLOOR / 20) - 1))), to = Math.atan(6);
  const pts = [0, 1, 2, 3, 4, 5].map((i) => { const r = Math.tan(from + (to - from) * i / 5); return { hz: fc * r, db: i === 5 ? 0 : Math.max(CUT.FLOOR, Math.min(0, down(r) + (i ? 0.2 : 0))) }; });
  return { v: 2, join: "linear", pts };
}
export const cutOfKnob = (v) => (v ? cutOfCorner(CUT.LO * 20 ** (v / 255)) : { v: 2, join: "linear", pts: [{ hz: CUT.LO, db: 0 }, { hz: CUT.HI, db: 0 }] });
export const LOWCUT = 153; // the cut a fresh wash has: the knob's 120 Hz
export const cutDef = () => cutOfKnob(LOWCUT);
/** How far (dB) point b may be from its neighbor a: CUT.SLOPE dB an octave between them (render.h: what the filter follows). */
export const cutReach = (a, b) => CUT.SLOPE * Math.abs(Math.log2(b.hz / a.hz));
/** A wash's (or a preset's) curve, whole, in order and no steeper than the filter follows (a point too far from the one
 *  before it is brought as near as it has to be): its own, or the one its low cut knob was (a wash kept before the
 *  curve; one kept with the curve's first form, a point on the floor at 20 Hz and one at the knob's frequency at 0, which
 *  was the knob's high-pass and not a line). A copy. */
export function cutOf(w) {
  const own = w?.cut?.pts?.length >= CUT.MIN ? w.cut : null, clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, +v || 0));
  const first = own && !own.v && own.pts.length === 2 && own.pts[0].hz === CUT.LO && own.pts[0].db === CUT.FLOOR && own.pts[1].db === 0;
  const c = first ? cutOfCorner(own.pts[1].hz) : own || cutOfKnob(w?.lowcut || 0);
  const pts = c.pts.slice(0, CUT.MAX).map((p) => ({ hz: clamp(p.hz, CUT.LO, CUT.HI), db: clamp(p.db, CUT.FLOOR, 0) })).sort((a, b) => a.hz - b.hz);
  pts.forEach((p, i) => { if (i) p.db = clamp(p.db, pts[i - 1].db - cutReach(pts[i - 1], p), pts[i - 1].db + cutReach(pts[i - 1], p)); });
  return { v: 2, join: CUT.JOINS.includes(c.join) ? c.join : "linear", pts };
}
/** The curve as the renderer's par has it (render.h): the count, the join, 3 B a point. */
export function cutBytes(cut) {
  const b = new Uint8Array(2 + 3 * CUT.MAX);
  b[0] = cut.pts.length; b[1] = CUT.JOINS.indexOf(cut.join);
  cut.pts.forEach((p, i) => {
    const f = Math.round(65535 * Math.log(p.hz / CUT.LO) / Math.log(1000));
    b[2 + 3 * i] = f & 255; b[3 + 3 * i] = f >> 8; b[4 + 3 * i] = Math.round(255 * p.db / CUT.FLOOR);
  });
  return b;
}
/** The filter the renderer w makes of a curve at 48 kHz >> hs: its numbers (render.h sp1ll_wash_cut), a copy. The
 *  renderer's par is left with this curve in it: w is one kept for this, not a player's. */
export function cutFilter(w, cut, hs) {
  new Uint8Array(w.memory.buffer, w.sp1ll_wash_par() + PAR_CUT, 2 + 3 * CUT.MAX).set(cutBytes(cut));
  return new Float64Array(w.memory.buffer, w.sp1ll_wash_cut(hs ? 1 : 0), 4 + 5 * (2 + 42 + 3 * CUT.MAX)).slice();
}
/** What that filter does at hz, in dB (-Infinity: nothing left): the response its numbers have, at their rate. */
export function cutDb(f, hz, hs) {
  const w = 2 * Math.PI * hz / (48000 >> (hs ? 1 : 0)), c1 = Math.cos(w), s1 = Math.sin(w), c2 = Math.cos(2 * w), s2 = Math.sin(2 * w);
  let p = f[0] * f[0];
  if (f[1] > 0) { // the high-pass: a (1 - z) / (1 - b z), twice
    const one = f[1] * f[1] * (2 - 2 * c1) / (1 - 2 * f[2] * c1 + f[2] * f[2]);
    p *= one * one;
  }
  for (let j = 0; j < f[3]; j++) {
    const [b0, b1, b2, a1, a2] = f.subarray(4 + 5 * j, 9 + 5 * j);
    p *= ((b0 + b1 * c1 + b2 * c2) ** 2 + (b1 * s1 + b2 * s2) ** 2) / ((1 + a1 * c1 + a2 * c2) ** 2 + (a1 * s1 + a2 * s2) ** 2);
  }
  return 10 * Math.log10(p);
}
/** A line through points ([x, y], by rising x) by a join, at x: linear straight from point to point, curved flat at the
 *  two points and steepest half way, stepped flat from each and the whole step half way between them, over ramp(the
 *  step) along x (0: at once); before the first point and after the last it stays where they are. */
export function joinAt(pts, join, x, ramp = () => 0) {
  const i = pts.findIndex((q) => q[0] > x) - 1, smooth = (t) => t * t * (3 - 2 * t);
  if (x <= pts[0][0]) return pts[0][1];
  if (i < 0) return pts[pts.length - 1][1];
  const [x0, y0] = pts[i], [x1, y1] = pts[i + 1], wide = x1 - x0, d = y1 - y0;
  let t = (x - x0) / wide;
  if (join === "curved") t = smooth(t);
  if (join === "stepped") { const over = Math.min(1, ramp(d) / wide); t = over > 0 ? smooth(Math.max(0, Math.min(1, (t - 0.5) / over + 0.5))) : t < 0.5 ? 0 : 1; }
  return y0 + d * t;
}
/** The line a cut curve's points and join are, in dB at hz (render.h: what the filter is fitted to), by octaves; its
 *  step takes half an octave, or as long as CUT.SLOPE dB an octave takes. */
export const cutLine = (cut, hz) => joinAt(cut.pts.map((p) => [Math.log2(p.hz), p.db]), cut.join, Math.log2(hz), (d) => Math.max(Math.abs(d) / CUT.SLOPE, 0.5));
/** How much of the song a curve takes, 0 .. 1: its line, by its depth of the floor's, a mean over the octaves
 *  20 Hz .. 20 kHz. For the picture. */
export function cutShare(cut) {
  const n = 200;
  let sum = 0;
  for (let i = 0; i < n; i++) sum += cutLine(cut, CUT.LO * (CUT.HI / CUT.LO) ** ((i + 0.5) / n)) / CUT.FLOOR;
  return sum / n;
}
// ---- the depth curve: how the sound goes from the shallow sound to the deep sound along the wash fader ----
// A wash has two sounds (a level's record each) and a curve between them: its points { x: the fader's place, 0 dry .. 1
// its top; y: 0 the shallow sound .. 1 the deep sound }, 2 .. 6 by rising x, and a join (as the cut curve's). The levels
// the device gets are filled from it: level k of n is at the fader's k / n, each of its params that far from the
// shallow sound's to the deep sound's. The bake and the audition know only the levels.
export const DEPTH = { MIN: 2, MAX: 6, APART: 0.03 };
/** The curve a fresh wash of n levels has: the first level the shallow sound, the last the deep one, evenly between. */
export const depthDef = (n = 4) => ({ join: "linear", pts: [{ x: n > 1 ? 1 / n : 0, y: 0 }, { x: 1, y: 1 }] });
/** How deep the sound is at the fader's x, 0 .. 1. */
export const depthAt = (depth, x) => Math.max(0, Math.min(1, joinAt(depth.pts.map((p) => [p.x, p.y]), depth.join, x)));
/** The n levels a wash's two sounds and its curve make. */
export function fillLevels(w, n = w.levels.length) {
  return [...Array(n)].map((_, k) => {
    const t = Math.round(1e9 * depthAt(w.depth, (k + 1) / n)) / 1e9; // (a level on a point is on it, not a rounding beside it)
    return Object.fromEntries(LEVEL_KEYS.map((key) => [key, lerp(w.shallow[key], w.deep[key], t)]));
  });
}
/** The two sounds and the curve that levels kept one by one are (a wash or a preset from before the curve): the first
 *  level the shallow sound, the last the deep one, and each level between as far along from the one to the other as it
 *  is nearest to (a point a level; those on the line between their neighbors left out). hand: the levels are not what
 *  that fills (set one by one, off the way from the one sound to the other by more than a step of a knob, or more
 *  points than a curve holds). */
export function depthOf(levels) {
  const n = levels.length, rec = (l) => Object.fromEntries(LEVEL_KEYS.map((k) => [k, l[k] ?? 0]));
  const deep = rec(levels[n - 1]), shallow = n > 1 ? rec(levels[0]) : levelDef(0);
  const way = LEVEL_KEYS.reduce((sum, k) => sum + (deep[k] - shallow[k]) ** 2, 0);
  const along = (l) => (way ? Math.max(0, Math.min(1, LEVEL_KEYS.reduce((sum, k) => sum + ((l[k] ?? 0) - shallow[k]) * (deep[k] - shallow[k]), 0) / way)) : 1);
  const off = (depth) => Math.max(...fillLevels({ shallow, deep, depth }, n).flatMap((l, i) => LEVEL_KEYS.map((k) => Math.abs(l[k] - (levels[i][k] ?? 0)))));
  let depth = depthDef(n);
  if (off(depth) > 1) { // not the even ladder (to a step of a knob: a half rounds either way): a point a level, then the ones that say nothing new taken out
    const pts = levels.map((l, i) => ({ x: (i + 1) / n, y: i === n - 1 ? 1 : i ? along(l) : 0 }));
    const beside = (i) => Math.abs(pts[i].y - joinAt([[pts[i - 1].x, pts[i - 1].y], [pts[i + 1].x, pts[i + 1].y]], "linear", pts[i].x));
    for (;;) {
      const mid = pts.slice(1, -1).map((_, j) => j + 1), least = mid.sort((a, b) => beside(a) - beside(b))[0];
      if (least === undefined || (beside(least) > 1e-9 && pts.length <= DEPTH.MAX)) break;
      pts.splice(least, 1);
    }
    if (pts.length < DEPTH.MIN) pts.unshift({ x: 0, y: pts[0].y });
    depth = { join: "linear", pts };
  }
  return { shallow, deep, depth, hand: off(depth) > 1 };
}
/** A wash with its two sounds and its curve: one kept before them gets them of its levels (depthOf; the levels stay
 *  as they are: it sounds as it did). */
export function sounds(w) {
  if (!w.depth?.pts?.length || !w.shallow || !w.deep) Object.assign(w, depthOf(w.levels));
  if (!w.hand) delete w.hand;
  return w;
}
/** The levels made again (n of them) from the two sounds and the curve: after a change of any of those. Levels set
 *  one by one go with it. */
export function refill(w, n = w.levels.length) {
  sounds(w);
  w.levels = fillLevels(w, n); delete w.hand;
  return w;
}
export const washDef = (n = 4) => ({ on: false, group: 0, amt: null, cut: cutDef(), fader: 255, preset: "default", edited: false, levels: levelsDef(n), shallow: levelDef(0), deep: levelDef(1), depth: depthDef(n),
  devices: Object.fromEntries(Object.keys(DEVICES).map((d) => [d, { amount: 0, scene: 0, sound: { ...SOUNDS[d] } }])) });
/** A wash kept when a device had two scenes of its own: its first is the device's sound. */
export function oneSound(w) {
  for (const d of Object.keys(DEVICES)) { const x = w?.devices?.[d]; if (x && !x.sound) x.sound = { ...(x.scenes?.[0] || SOUNDS[d]) }; if (x) delete x.scenes; }
  return w;
}


// ---- presets: the whole wash's sound (the level count, every level, the devices' sounds), not the group, the
// fader or the amounts ----
/** The deeper ladder's top: long grains in four layers, the scan nearly still, most of the window kept, a third of the
 *  grains reversed: the song is not followed any more. Its bottom is the default's. */
const DEEP = { size: 240, density: 255, spread: 230, scan: 10, feedback: 100, keep: 200, reverse: 110, octaves: 0, drift: 180, tone: 128, pitch: 128, texture: 0, layers: 4, head: 255, gain: 0, memory: 255 };
const deepDef = (n) => [...Array(n)].map((_, k) => { const t = n > 1 ? k / (n - 1) : 1, a = levelDef(0); return Object.fromEntries(LEVEL_KEYS.map((key) => [key, lerp(a[key], DEEP[key], t)])); });
const devicesDef = () => Object.fromEntries(Object.keys(DEVICES).map((d) => [d, { ...SOUNDS[d] }]));
/** "ring + color": the ring as a swell (long, bright, all wet at the top, waves and noise), the color as a crush with
 *  half its hiss, the default space; the wash's default ladder with every level at the most grains at once. */
const RING_COLOR = { ring: { pitch: 128, decay: 230, tone: 160, wet: 255, waves: 200, noise: 60, rate: 100 }, color: { drive: 200, wow: 0, crush: 140, tone: 128, noise: 45 }, space: { ...SOUNDS.space } };
/** The built-in presets, by name: { levels, devices: { device: its sound } }. */
export const PRESETS = { default: () => ({ cut: cutDef(), levels: levelsDef(4), devices: devicesDef() }), deep: () => ({ cut: cutDef(), levels: deepDef(4), devices: devicesDef() }),
  "ring + color": () => ({ cut: cutDef(), levels: levelsDef(4).map((l) => ({ ...l, density: 255 })), devices: Object.fromEntries(Object.keys(DEVICES).map((d) => [d, { ...RING_COLOR[d] }])) }) };
/** A preset's sound of device d (one kept when a device had two scenes: its first). */
const presetSound = (p, d) => p?.devices?.[d] || p?.scenes?.[d]?.[0];
/** A wash's sound as a preset. */
export const presetOf = (w) => ({ cut: cutOf(w), levels: w.levels.map((l) => Object.fromEntries(LEVEL_KEYS.map((k) => [k, l[k]]))),
  ...(({ shallow, deep, depth, hand }) => ({ shallow: { ...shallow }, deep: { ...deep }, depth: { join: depth.join, pts: depth.pts.map((p) => ({ ...p })) }, ...(hand ? { hand } : {}) }))(sounds({ ...w })),
  devices: Object.fromEntries(Object.keys(DEVICES).map((d) => [d, Object.fromEntries(DEVICES[d].map((k) => [k, w.devices[d].sound[k] ?? 0]))])) });
/** A preset into a wash (its group, fader, amounts and scene keys stay); name: the preset now in use, not edited. */
export function applyPreset(w, p, name) {
  w.levels = p.levels.slice(0, LEVELS).map((l) => ({ ...l }));
  for (const k of ["shallow", "deep", "depth", "hand"]) delete w[k];
  sounds(Object.assign(w, p.depth && p.shallow && p.deep ? { shallow: { ...p.shallow }, deep: { ...p.deep }, depth: { join: p.depth.join, pts: p.depth.pts.map((q) => ({ ...q })) }, hand: !!p.hand } : {})); // (a preset from before the curve: its levels' own)
  for (const d of Object.keys(DEVICES)) if (presetSound(p, d)) w.devices[d].sound = { ...presetSound(p, d) };
  w.cut = cutOf(p); delete w.lowcut; // (a preset kept before the curve: its low cut knob's)
  w.preset = name; w.edited = false;
  return w;
}
/** The shown page back to where the preset in use has it (preset), else to its defaults: the wash page's sound (end:
 *  "shallow" or "deep"; the levels filled again), or a device's sound. */
export function resetPage(w, page, end, preset = null) {
  if (page === "wash") { const from = preset ? (preset.depth && preset[end] ? preset : depthOf(preset.levels)) : null; sounds(w); w[end] = { ...(from?.[end] || levelDef(end === "deep" ? 1 : 0)) }; refill(w); }
  else w.devices[page].sound = { ...(presetSound(preset, page) || SOUNDS[page]) };
  w.edited = true;
  return w;
}

const u8 = (v) => Math.max(0, Math.min(255, Math.round(+v || 0)));
export function levelRecord(l) {
  const b = new Uint8Array(16);
  LEVEL_KEYS.forEach((k, i) => { b[i] = u8(l[k] ?? 0); });
  b[12] = Math.max(1, Math.min(LAYERS, b[12]));
  return b;
}
/** The renderer's params (render.h): the levels, the fader (0..255), the song's key byte, the devices as they are now. */
export function washPar(w, key = 0x40, fader = w.fader, only = false, gains = []) {
  const b = new Uint8Array(PAR), n = Math.max(1, Math.min(LEVELS, w.levels.length));
  gains.slice(0, 4).forEach((g, q) => b.set(g.subarray(0, LEVELS), PAR_MK + LEVELS * q)); // (the make-up: a washed stem's levels, in the washed stems' order)
  b[0] = n; b[1] = u8(fader); b[2] = key; b[4] = only ? 1 : 0; // (only: the audition's "wash only", no dry part in the mix)
  w.levels.slice(0, n).forEach((l, k) => b.set(levelRecord(l), 8 + 16 * k));
  b.set(cutBytes(cutOf(w)), PAR_CUT);
  for (const [d, keys] of Object.entries(DEVICES)) {
    const x = w.devices?.[d];
    if (x) b.set([amountOf(u8(x.amount), x.scene), ...keys.map((k) => u8(x.sound[k]))], DEV_OFF[d]);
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
/** Stem i's share in the wash, 0 .. 1: none outside the group (mask), else its amount (amt[i] of 255; none given: all of it). */
export const share = (mask, amt, i) => (mask >> i & 1 ? (amt?.[i] ?? 255) / 255 : 0);
/** The wash's group as the amounts give it (bit n: stem n has one). */
export const groupOf = (amt) => amt.reduce((m, a, i) => m | (a > 0 ? 1 << i : 0), 0);
/** Stems at the engine's rate -> { group, rest }: what goes into the wash (every stem by its share; what a bake
 *  replaces) and what stays beside it (the rest of every stem), clipped. */
export function sums(pcm, mask, amt) {
  const n = Math.max(...pcm.map((p) => p.length)), group = new Int16Array(n), rest = new Int16Array(n), acc = [new Float64Array(n), new Float64Array(n)];
  pcm.forEach((p, i) => { const a = share(mask, amt, i); for (let k = 0; k < p.length; k++) { acc[0][k] += a * p[k]; acc[1][k] += (1 - a) * p[k]; } });
  for (let k = 0; k < n; k++) { group[k] = Math.max(-32768, Math.min(32767, Math.round(acc[0][k]))); rest[k] = Math.max(-32768, Math.min(32767, Math.round(acc[1][k]))); }
  return { group, rest };
}

// ---- the make-up: a level's track as loud as its stem ------------------------------------------
// One gain for a washed stem's level, for the whole song: the bake and the audition both get it from
// measureGains(gainSegments(stem)), so they have the same number and nothing in it follows the music.
// It is measured on a fixed sample of the song: MK.windows windows of MK.seconds, spread evenly over
// the half seconds in which the stem sounds, each with the lead-in the grains, a kept loop and a level's
// memory need to be as they are in the song (a shorter lead-in reads the deep levels 1 to 2 dB too quiet).
// On four real stems these numbers sit within 0.6 dB of the whole song's.
export const MK = { windows: 8, seconds: 5, lead: 6.5, chunk: 0.5, floorDb: -30, maxDb: 12 };

/** A stem's power in chunks of MK.chunk seconds (p: interleaved stereo at the engine's rate). */
function chunkPowers(p, rate) {
  const len = 2 * Math.round(MK.chunk * rate), out = new Float64Array(Math.ceil(p.length / len));
  for (let c = 0; c < out.length; c++) {
    const end = Math.min(p.length, (c + 1) * len);
    let sum = 0;
    for (let i = c * len; i < end; i++) sum += p[i] * p[i];
    out[c] = sum / len;
  }
  return out;
}

/** Where a stem is measured: the first frames of the windows (none: the stem is silent). */
export function gainWindows(p, hs) {
  const rate = 48000 >> hs, pw = chunkPowers(p, rate);
  const floor = Math.max(...pw, 0) * 10 ** (MK.floorDb / 10);
  const sounding = [...pw.keys()].filter((c) => pw[c] > floor && pw[c] > 0);
  if (!sounding.length) return [];
  const n = Math.min(MK.windows, sounding.length), chunk = Math.round(MK.chunk * rate);
  return [...Array(n).keys()].map((i) => sounding[Math.floor((i + 0.5) * sounding.length / n)] * chunk);
}

/** The frames of a stem its measure needs: for each window its lead-in and itself, as one piece
 *  (silence where the song has not begun or is over). -> [Int16Array] */
export function gainSegments(p, hs) {
  const rate = 48000 >> hs, lead = Math.round(MK.lead * rate), len = Math.round(MK.seconds * rate);
  return gainWindows(p, hs).map((start) => {
    const seg = new Int16Array(2 * (lead + len)), from = start - lead;
    const a = Math.max(0, from), b = Math.min(p.length >> 1, start + len);
    if (b > a) seg.set(p.subarray(2 * a, 2 * b), 2 * (a - from));
    return seg;
  });
}

/** One segment through every level with no make-up: the power of what went in and of what each level
 *  gave, over the window (the lead-in only fills the grains). */
function measureSegment(w, par, seg, a, hs) {
  const rate = 48000 >> hs, lead = Math.round(MK.lead * rate), frames = seg.length >> 1, levels = par[0];
  const out = { src: 0, wash: new Float64Array(levels) };
  w.sp1ll_wash_begin(hs);
  new Uint8Array(w.memory.buffer, w.sp1ll_wash_par(), PAR).set(par);
  for (let at = 0; at < frames; at += N) {
    const n = Math.min(N, frames - at), inp = new Int16Array(w.memory.buffer, w.sp1ll_wash_in(), 2 * N);
    for (let j = 0; j < 2 * n; j++) inp[j] = Math.round(a * seg[2 * at + j]);
    new Int16Array(w.memory.buffer, w.sp1ll_wash_rest(), 2 * N).fill(0);
    w.sp1ll_wash_run(n);
    const first = Math.max(0, lead - at); // (frames of this run still in the lead-in)
    for (let j = 2 * first; j < 2 * n; j++) out.src += inp[j] * inp[j];
    for (let k = 0; k < levels; k++) {
      const t = new Int16Array(w.memory.buffer, w.sp1ll_wash_bake(k), 2 * N);
      for (let j = 2 * first; j < 2 * n; j++) out.wash[k] += t[j] * t[j];
    }
  }
  return out;
}

/** The make-up of a washed stem's levels: a byte a level (0 none .. 255 MK.maxDb), LEVELS of them.
 *  segs: gainSegments(stem); a: the stem's share in the wash (0..1]. The track, the stem's dry share
 *  and its wash taken as unrelated sounds, is as loud as the stem when
 *    gain^2 x wash's power = (1 - (1 - a)^2) x the stem's power
 *  (the stem's power = what went in / a^2), the gain kept within 0 .. MK.maxDb. A level's own gain
 *  knob is not in the measure: it stays on top. */
export function measureGains(w, wash, segs, a, hs) {
  const gains = new Uint8Array(LEVELS), n = Math.max(1, Math.min(LEVELS, wash.levels.length));
  if (!segs.length || !(a > 0)) return gains;
  const flat = wash.levels.slice(0, n).map((l) => ({ ...l, gain: 0 })); // (gain 0: x 1)
  const par = washPar({ levels: flat, cut: cutOf(wash) }, 0x40, 0);
  par[5] = 1; par[6] = 0;
  let src = 0;
  const washPower = new Float64Array(n);
  for (const seg of segs) {
    const m = measureSegment(w, par, seg, a, hs);
    src += m.src;
    m.wash.forEach((v, k) => { washPower[k] += v; });
  }
  const stem = src / (a * a), want = (1 - (1 - a) ** 2) * stem;
  for (let k = 0; k < n; k++) {
    if (!(washPower[k] > 0) || !(want > 0)) continue;
    const db = Math.max(0, Math.min(MK.maxDb, 10 * Math.log10(want / washPower[k])));
    gains[k] = Math.round(255 * db / MK.maxDb);
  }
  return gains;
}

/** The most levels a wash of that many stems can have: a track a washed stem and level, 28 in a song's table. */
export const TRACKS = 28;
export const maxLevels = (washed) => Math.min(LEVELS, Math.floor(TRACKS / Math.max(1, washed)));
/** A song's bakes: for each washed stem (in stem order) its levels' tracks, each the stem's dry share and its wash,
 *  (1 - a) x stem + wash(a x stem), a the stem's amount: what its slot plays in the stem's place at that level.
 *  pcm: the stems at the engine's rate; each(track) -> what is kept of it (the packer's: its encoding). */
export function renderStemBakes(w, wash, pcm, mask, amt, hs, key = 0x40, progress, each = (t) => t) {
  const n = Math.max(...pcm.map((p) => p.length)), ws = pcm.map((_, i) => i).filter((i) => share(mask, amt, i) > 0), out = [];
  ws.forEach((i, q) => {
    const a = share(mask, amt, i), p = pcm[i], inp = new Int16Array(n);
    for (let k = 0; k < p.length; k++) inp[k] = Math.round(a * p[k]);
    const gains = measureGains(w, wash, gainSegments(p, hs), a, hs);
    for (const t of renderBakes(w, wash, inp, hs, key, progress && ((f) => progress((q + f) / ws.length)), gains)) {
      if (a < 1) for (let k = 0; k < p.length; k++) t[k] = Math.max(-32768, Math.min(32767, t[k] + Math.round((1 - a) * p[k])));
      out.push(each(t));
    }
  });
  return out;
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
   *  the wash, the others beside it, a muted one (mask mute) in neither. Each washed stem has its own wash, as its
   *  tracks are made (the mix at a level is the sum of the stems' tracks there, as the device's); a muted one's runs
   *  on unheard, so it is cut at once, tail and all, and whole at once when it is back, as the device's track under a
   *  cut. Changed while it plays: heard from the next run. */
  mix(stems, group, mute = 0, amt = null) {
    Object.assign(this, { stems, gm: group, mute, amt, frames: Math.max(...stems.map((x) => x.length)) >> 1 });
    this.acc ||= new Float64Array(2 * N);
  }
  set(par) { new Uint8Array(this.w.memory.buffer, this.w.sp1ll_wash_par(), PAR).set(par); this.long = [...Array(par[0]).keys()].some((k) => par[8 + 16 * k + 15]); }
  /** The next n (<= N) frames from pos: an Int16Array view of the mix (valid until the next run). Past the end: silence in. */
  run(n = N) {
    if (this.fresh) this.fill();
    const w = this.w, a = 2 * this.pos, i16 = (p) => new Int16Array(w.memory.buffer, p, 2 * N);
    const fill = (dst, src) => { dst.fill(0, 0, 2 * n); if (a < src.length) dst.set(src.subarray(a, Math.min(src.length, a + 2 * n))); };
    if (this.stems) {
      const acc = this.acc, rest = i16(w.sp1ll_wash_rest()), par = new Uint8Array(w.memory.buffer, w.sp1ll_wash_par(), PAR);
      let q = 0, mm = 0;
      acc.fill(0, 0, 2 * n);
      this.stems.forEach((x, k) => {
        const s = share(this.gm, this.amt, k), m = Math.max(0, Math.min(2 * n, x.length - a)), mute = this.mute >> k & 1;
        if (s > 0) { // its share into its own wash (as a bake's input), muted or not
          const d = i16(w.sp1ll_wash_stem(q));
          d.fill(0, 0, 2 * n);
          for (let j = 0; j < m; j++) d[j] = Math.round(s * x[a + j]);
          mm |= mute << q++;
        }
        if (!mute && s < 1) for (let j = 0; j < m; j++) acc[j] += (1 - s) * x[a + j];
      });
      if (!q) i16(w.sp1ll_wash_stem(0)).fill(0, 0, 2 * n);
      for (let j = 0; j < 2 * n; j++) rest[j] = Math.max(-32768, Math.min(32767, Math.round(acc[j])));
      par[5] = q; par[6] = mm;
    } else { fill(i16(w.sp1ll_wash_in()), this.group); fill(i16(w.sp1ll_wash_rest()), this.rest); }
    w.sp1ll_wash_run(n);
    this.pos += n;
    return new Int16Array(w.memory.buffer, w.sp1ll_wash_out(), 2 * n);
  }
  bake(k, n = N) { return new Int16Array(this.w.memory.buffer, this.w.sp1ll_wash_bake(k), 2 * n); }
  /** Start again at frame f: the grains' windows filled from the seconds before it. */
  seek(f) { this.pos = f; this.fresh = true; }
  /** The player made as a bake is at pos (with the settings as they are at the first run). A bake begins by running
   *  the song's first 1.1 s (PRE.start) before its frame 0, so a wash starts with sound. Near the start the player
   *  comes the same way, from the start: the bake's samples. Further in, it starts PRE's seconds back with every
   *  level's scan where the bake's is there (sp1ll_wash_at) and runs up to pos: what the grains hold is then the
   *  bake's but for what they kept from before that. */
  fill() {
    const f = this.pos, rate = 48000 >> this.hs, block = 96 >> this.hs;
    const frames = (secs) => Math.ceil(rate * secs / N) * N;
    const lead = frames(this.long ? PRE.memory : PRE.start), back = frames(this.long ? PRE.memory : PRE.seek);
    this.fresh = false;
    this.w.sp1ll_wash_begin(this.hs);
    if (f <= back) {
      this.pos = 0; this.skip(lead);
      this.pos = 0; this.skip(f);
    } else {
      this.w.sp1ll_wash_at(Math.round((lead + f - back) / block));
      this.pos = f - back; this.skip(f);
    }
    this.pos = f;
  }
  /** Run on to frame `to`, unheard. */
  skip(to) { while (this.pos < to) this.run(Math.min(N, to - this.pos)); }
}

/** Seconds a player runs unheard to be as the bake is at a place: start, what a bake itself runs of the song's first
 *  second before its frame 0; seek, how far back a player begins after a seek (the deep levels keep what they read:
 *  with 1.1 s the deepest of the default ladder was 3 to 4 dB low for a quarter second and level only after 3 s);
 *  memory, the same with a level's memory on (its 5.3 s). The time a seek takes grows with them. */
export const PRE = { start: 1.1, seek: 4, memory: 6.5 };

/** Every level's track: [Int16Array] (interleaved stereo, the group's length), from the song's start. */
export function renderBakes(w, wash, group, hs, key = 0x40, progress, gains = null) {
  const p = new WashPlayer(w, group, null, hs), n = Math.max(1, Math.min(LEVELS, wash.levels.length));
  const out = [...Array(n)].map(() => new Int16Array(group.length));
  p.set(washPar({ levels: wash.levels, cut: cutOf(wash) }, key, 0, false, gains ? [gains] : []));
  while (p.pos < p.frames) {
    const at = p.pos, m = Math.min(N, p.frames - at);
    p.run(m);
    for (let k = 0; k < n; k++) out[k].set(p.bake(k, m), 2 * at);
    progress?.(p.pos / p.frames);
  }
  return out;
}

// ---- the sand view: the wash and its devices as a picture, drawn from the settings and the time alone (no state:
// the same settings, time and size give the same frame, and a changed knob shows in the whole view at once). A thin
// stream of grains falls from a funnel through four windows, wash, ring, color, space, each a band between two rules.
// One knob is one property of the picture, readable in a still. A cell has five values: 0 black, 1..4 the LED at 25,
// 50, 75, 100 %. In every window: how many = how much sound; a dash's length = how long a grain lasts; brightness =
// loudness. The property of the knob in the hand (hot: "wash.size", "ring.decay", ...) is a step brighter.
//
// The wash window. A tape along its top is the grains' window of the song: now at its right end (a bright tick),
// older to the left; the cut curve takes its cells' rows away from the bottom up, as much of them as it takes of the song (cutShare). Under it a second row is the keep: as
// much of it lit as stays on the tape. The lit column, down the whole window, is where the grains read: the head is
// where it stands (top: at now, 0: a window to the left), the scan how far it trails that place (a bright trail under
// the keep's row, from the head's place back to the column: none at the top, at 0 out to the window's end and back),
// the drift how wide it swings (a dim band as wide as its wander). Grains are born under the column: spread
// scatters them around it, density is how many a second, size the dash's length, reverse the share that leans left,
// pitch the speed of the fall in this window (faster and shorter up, slower and longer down), octaves the share on
// another note (those fall at half, one and a half or twice the speed, a step brighter), layers the planes of rain
// (each a step dimmer, a little aside), feedback the share that goes back to the window's top at its bottom rule, a
// step dimmer each time, tone (the filter in that way back: no feedback, no tone) below its center the share of
// those come back two cells wide (dull), above it the share drawn dotted (thin), gain the brightness of what leaves the window (0 is unity, as the record has it).
// The ring window: ten strings, the bank's bands, low at the bottom. pitch moves the whole stack up or down, wet is
// their brightness against the grains' (which dim), tone which strings are solid (below center the low ones, above
// it the high ones; the others thin out), waves thins each string in a sine that travels along it, each string a
// part of a turn after the one below, noise thins them at random in blocks and rate is how short those blocks are
// (how often the levels change). A grain crossing a string plucks it: light runs along the string from the crossing,
// decay is how long it stays.
// The color window, and under it: crush puts the grains on a coarser grid, in blocks; drive takes the dim values
// away (at the top everything full, and a cell fatter); wow sways the stream; tone is the share made dull (two cells
// wide, a step dimmer: its top is open); noise is a static of single dim cells around the grains (it follows the sound).
// The space window: every grain has copies of itself above it: time is their gap, decay how many (each a step
// dimmer), smear breaks each further copy into more scattered cells, tone below its top makes the later copies dull
// (two wide), wet is their brightness against the grain's.
// A device at amount 0 (the wash: the fader at dry) does nothing to the stream; the window of the open page then
// shows what its knobs are set to at the dimmest value (a ghost), so a knob turned there is still seen.
export const SAND = { PERIOD: 18, FALL: 40 * 60, ROUND: 480, GRAIN: 120, STRINGS: 10 }; // frames between two grains of the stream; frames through the view; a round of the tape; between two grains of a plane at the thinnest (at 256 cells of width); the ring's strings
const hash = (a, b) => { let x = (a * 374761393 + b * 668265263) >>> 0; x = ((x ^ (x >>> 13)) * 1274126177) >>> 0; return ((x ^ (x >>> 16)) >>> 0) / 4294967296; };
/** What the picture needs of a wash (0..1 each unless said): the wash by the fader (a: 0 at the bottom; the level it
 *  picks: every knob; layers 1..4; gain as a factor, 1 unity), the devices by their amounts (the faders by their scenes) and their sounds. */
export function sandOf(w, fader = w.fader) {
  const n = w.levels.length, x = fader / 255 * n, l = w.levels[Math.min(n - 1, Math.max(0, Math.ceil(x) - 1))], u = (k) => (l[k] ?? 0) / 255;
  const dev = (d) => { const v = w.devices[d], s = v.sound; return { a: amountOf(v.amount, v.scene) / 255, ...Object.fromEntries(DEVICES[d].map((k) => [k, (s[k] ?? 0) / 255])) }; };
  return { wash: { a: Math.min(1, x), size: u("size"), dens: Math.floor(l.density * 7 / 255) / 7, spread: u("spread"), scan: u("scan"), feedback: u("feedback"), keep: u("keep"), reverse: u("reverse"),
    octaves: u("octaves"), drift: u("drift"), tone: u("tone"), pitch: u("pitch"), layers: Math.max(1, Math.min(LAYERS, l.layers || 1)), head: u("head"), gain: l.gain ? l.gain / 128 : 1, memory: u("memory"), cut: cutShare(cutOf(w)) },
  ring: dev("ring"), color: dev("color"), space: dev("space") };
}
/** The view's rows at W x H cells: the funnel's height F, a window's WIN and its rules' inset GAP, top(k), and the
 *  rows inside window k's rules [in0(k), in1(k)]; the tape's TAPE rows from tape, the grains from yT to yB. */
export function sandGeo(W, H) {
  const F = Math.round(H * 0.06), WIN = Math.floor((H - 2 * F) / 4), GAP = Math.max(2, Math.round(WIN / 16)), top = (k) => 2 * F + WIN * k;
  const in0 = (k) => top(k) + GAP + 2, in1 = (k) => top(k) + WIN - GAP - 3;
  return { W, H, F, WIN, GAP, cx: W >> 1, M: 4, top, in0, in1, tape: in0(0) + 2, TAPE: 4, yT: in0(0) + 10, yB: in1(0) };
}
/** The frame at time t (frames): W x H values 0..4 into px. sel: the open page (its window's rules full and double,
 *  and its ghost when it does nothing); hot: the knob in the hand ("page.knob"); st: an object that gets what was
 *  drawn, counted (the tests' measurables). */
export function sandFrame(v, t, W = 256, H = 448, sel = "", hot = "", px = new Uint8Array(W * H), st = {}) {
  const G = sandGeo(W, H), { F, WIN, cx, M, yT, yB } = G, Wt = W - 2 * M, vf = H / SAND.FALL;
  const is = (k) => hot === k, clamp = (x, a, b) => (x < a ? a : x > b ? b : x);
  // a device that does nothing is on for the picture when its page is open: drawn at the dimmest value
  const ghost = Object.fromEntries(ORDER.map((d) => [d, sel === d && !(v[d].a > 0)])), A = (d) => (ghost[d] ? 1 : v[d].a);
  const wa = v.wash, ri = v.ring, co = v.color, sp = v.space, aw = A("wash"), ar = A("ring") * ri.wet, ac = A("color"), as = A("space") * sp.wet;
  const cap = (d, b) => (ghost[d] ? (hot.startsWith(d + ".") ? 2 : 1) : clamp(b, 1, 4));
  Object.assign(st, { stream: 0, grains: 0, dash: 0, left: 0, other: 0, dull: 0, thin: 0, back: 0, planes: 0, out: 0, outSum: 0, tape: 0, tapeCells: 0, taps: 0, kept: 0, colx: -1, headx: -1, nowx: -1, speed: 0,
    lag: 0, band: 0, off: 0, stringSum: 0, stringDark: 0, copyParts: 0, strings: 0, stringRow: 0, stringTop: 0, stringLow: 0, stringVar: 0, stringRuns: 0, pluck: 0, block: 0, hot: 0, fat: 0, sway: 0, dullc: 0, specks: 0, copies: 0, copyGap: 0, copyCells: 0, copyWide: 0, copySum: 0, ccells: 0 });
  px.fill(0);
  const put = (x, y, b) => { if (x >= 0 && x < W && y >= 0 && y < H && px[y * W + x] < b) px[y * W + x] = b; };
  for (let y = 0; y < F; y++) { const h = Math.max(1, Math.round((F - 1 - y) * 1.6)); put(cx - h, y, 1); put(cx + h, y, 1); } // the funnel
  ORDER.forEach((d, k) => { // a window: a rule along its top and its bottom: the open page's full and two rows, the others' dim and one
    const y0 = G.top(k) + G.GAP, y1 = G.top(k) + WIN - 1 - G.GAP;
    if (d === sel) { px.fill(4, y0 * W, (y0 + 2) * W); px.fill(4, (y1 - 1) * W, (y1 + 1) * W); } else { px.fill(1, y0 * W, y0 * W + W); px.fill(1, y1 * W, y1 * W + W); }
  });

  // ---- the ring's strings (drawn first: the grains fall over them)
  const NS = SAND.STRINGS, rIn0 = G.in0(1), rIn1 = G.in1(1), gap = Math.max(2, Math.floor((rIn1 - rIn0) / (2 * NS))), room = Math.max(0, ((rIn1 - rIn0) - gap * (NS - 1)) >> 1);
  const row = (s) => Math.round((rIn0 + rIn1) / 2 - (ri.pitch - 0.5) * 2 * room - (s - (NS - 1) / 2) * gap); // string s (0 the lowest note) at its row: the stack up with the pitch
  const sLv = clamp(1 + Math.round(2 * ar) + (hot.startsWith("ring.") && !is("ring.decay") ? 1 : 0), 1, 4), bw = Math.round(3 + 45 * (1 - ri.rate)), tilt = 2 * ri.tone - 1;
  if (ar > 0) {
    const fr = [];
    for (let s = 0; s < NS; s++) {
      const y = row(s), tl = clamp(1 + tilt * (2 * s / (NS - 1) - 1) * 1.2, 0.08, 1);
      let lit = 0, runs = 0, was = -1;
      for (let x = M; x < W - M; x++) {
        const wv = 1 - ri.waves * 0.5 * (1 + Math.sin(2 * Math.PI * (2 * x / W - t / 300 - 0.3 * s)));
        const nz = 1 - ri.noise * hash(s + 31, Math.floor((x + t * (0.05 + 0.6 * ri.rate)) / bw));
        const lv = tl * wv * nz, on = lv >= 0.25; // a string's level along it: gone, then in steps up to the wet's brightness
        const q = !on ? 0 : cap("ring", Math.max(1, Math.round(sLv * (lv < 0.5 ? 0.34 : lv < 0.75 ? 0.67 : 1))));
        if (on) { put(x, y, q); lit += lv; st.stringSum += q; } else st.stringDark++;
        if (q !== was) runs++;
        was = q;
      }
      fr.push(lit / Wt); st.strings++; st.stringRow += y / NS; st.stringRuns += runs;
      if (s < NS / 2) st.stringLow += lit; else st.stringTop += lit;
    }
    const mean = fr.reduce((a, b) => a + b) / NS;
    st.stringVar = fr.reduce((a, b) => a + (b - mean) * (b - mean), 0) / NS;
  }
  const vr = W / 240, pluckT = 6 + 70 * ri.decay; // a pluck's light: cells a frame along the string; frames it stays
  /** A grain's head at (x, y) below string s by dy rows at speed vy: the light it left on the string. */
  const pluck = (x, y, vy) => {
    if (!(ar > 0) || y < rIn0) return;
    for (let s = 0; s < NS; s++) {
      const r = row(s), tau = (y - r) / vy;
      if (tau < 0 || tau > pluckT) continue;
      const a = Math.round(x + vr * Math.max(0, 2 * tau - pluckT)), b = Math.min(W - M - 1, Math.round(x + vr * tau)); // it runs out, then its tail catches up
      for (let xx = a; xx <= b; xx++) { put(xx, r, cap("ring", xx > b - 3 ? 4 : sLv + 1 + (is("ring.decay") ? 1 : 0))); st.pluck++; }
    }
  };

  // ---- what the devices under the wash do to a cell of a grain at (x, y), value b
  const cTop = G.top(2), sTop = G.in0(3), sBot = G.in1(3), cIn = (y) => (ghost.color ? y >= G.in0(2) && y <= G.in1(2) : y >= cTop);
  const blk = 1 + Math.round(3 * co.crush * ac), dr = co.drive * ac, swayA = co.wow * ac * Math.min(28, W / 9), dullC = (1 - co.tone) * ac, hotC = hot.startsWith("color.") && !is("color.noise") ? 1 : 0;
  const cell = (x, y, b, id) => {
    if (y >= G.top(1) && ar > 0 && !ghost.ring) b = Math.max(1, b - Math.round(2 * ar)); // the ring's wet: the grains dim
    if (ac > 0 && cIn(y)) {
      const s = Math.round(swayA * Math.sin(2 * Math.PI * (t / 300 + y / (WIN * 0.9))));
      x += s; b = Math.min(4, b + Math.round(3 * dr)) + hotC;
      const wide = hash(id, 211) < dullC;
      if (wide) b--;
      b = cap("color", b);
      const gx = Math.floor(x / blk) * blk, gy = Math.floor(y / blk) * blk, w = blk + (dr > 0.66 ? 1 : 0) + (wide ? 1 : 0);
      for (let i = 0; i < w; i++) for (let j = 0; j < blk; j++) put(gx + i, gy + j, b);
      st.block += blk > 1; st.hot += b; st.fat += w; st.sway += Math.abs(s); st.dullc += wide; st.ccells++;
      return;
    }
    put(x, y, clamp(b, 1, 4));
  };
  /** A grain's dash: its head at (x, y), len cells up, leaning by dir, value b; wide: two cells; thin: dotted. Its head plucks, sheds static and has its copies. */
  const dash = (x, y, len, dir, b, wide, thin, id, vy, y0 = 0, y1 = H) => {
    const X = Math.round(x), Y = Math.round(y);
    for (let c = 0; c < len; c++) {
      const yy = Y - c, xx = X - dir * (c >> 2);
      if (yy < y0 || yy > y1 || (thin && c & 1)) continue;
      cell(xx, yy, b, id);
      if (wide) cell(xx + 1, yy, b, id);
    }
    if (Y > y1) return;
    pluck(X, Y, vy);
    if (ac > 0 && co.noise > 0 && Y >= G.in0(2) && Y <= G.in1(2) + 6) { // the color's noise: static around the grain
      const m = Math.round(14 * co.noise * ac);
      for (let q = 0; q < m; q++) { const sx = X + Math.round((2 * hash(id, 400 + q + (t >> 3)) - 1) * W / 12), sy = Y - Math.round((2 * hash(id, 500 + q + (t >> 3)) - 0.5) * 14); if (sy >= G.in0(2) && sy <= G.in1(2)) { put(sx, sy, cap("color", (q & 3 ? 1 : 2) + (is("color.noise") ? 1 : 0))); st.specks++; } }
    }
    if (as > 0 && Y >= sTop) { // the space: copies above the grain
      const gp = 3 + Math.round(13 * sp.time), kd = 0.3 + 0.68 * sp.decay, hs = hot.startsWith("space.") ? 1 : 0; // (a copy is the one before x the decay: more of them the higher it is)
      st.copyGap = gp;
      for (let m = 1; m <= 6; m++) {
        const raw = Math.round(Math.max(1, b) * as * kd ** (m - 1)), cy = Y - m * gp, lv = cap("space", raw + hs);
        if (raw < 1) break;
        if (cy < sTop || cy > sBot) continue;
        const parts = 1 + Math.round(sp.smear * m * 1.5), w = hash(id, 600 + m) < (1 - sp.tone) * Math.min(1, m / 2) ? 2 : 1;
        st.copies++; st.copySum += lv; st.copyWide += w === 2; st.copyParts += parts;
        for (let q = 0; q < parts; q++) { const ox = parts > 1 ? Math.round((2 * hash(id, 700 + 9 * m + q) - 1) * sp.smear * m * 5) : 0, oy = parts > 1 ? Math.round((2 * hash(id, 800 + 9 * m + q) - 1) * sp.smear * 3) : 0;
          for (let c = 0; c < Math.max(1, Math.ceil(len / (2 * parts))); c++) { if (cy - c + oy < sTop) break; for (let i = 0; i < w; i++) put(X + ox + i - dir * (c >> 2), cy - c + oy, lv); st.copyCells++; } }
      }
    }
  };

  // ---- the stream: a grain every PERIOD frames, a cell, straight down the middle; under a wash that is on it ends at the tape
  const on = wa.a > 0, sB = on ? Math.round(3 * (1 - wa.a)) : 3;
  for (let n = Math.floor(t / SAND.PERIOD), n0 = Math.ceil((t - SAND.FALL) / SAND.PERIOD); n >= n0; n--) {
    const y = F - 1 + vf * (t - n * SAND.PERIOD);
    if (y >= H) continue;
    if (y >= G.tape && on && !sB) continue;
    st.stream++;
    dash(cx + Math.round(3 * hash(n & 65535, 11) - 1.5), y, 1, 0, y >= G.tape && on ? sB : 3, false, false, n & 65535, vf);
  }
  if (!(aw > 0)) return px;

  // ---- the wash's tape: the grains' window of the song, now at its right end, older to the left
  const span = 0.9 * Wt, base = (1 - wa.head) * span, nowX = Wt - 1, wrap = (x) => ((x % Wt) + Wt) % Wt, lmax = span - base;
  /** How far the read column trails the head's place at time tt: the scan's lag (out to the window's end and back). */
  const lagAt = (tt) => {
    const d = (1 - wa.scan) * Wt / SAND.ROUND;
    if (!(d > 0 && lmax > 0)) return 0;
    const half = lmax / d, ph = tt % (2 * half);
    return ph < half ? d * ph : lmax - d * (ph - half);
  };
  /** The read column at time tt, in tape cells: left of now by the head's place and the scan's lag, swung by the drift. */
  const swing = wa.drift * 0.25 * span;
  const col = (tt) => {
    const k = Math.floor(tt / 90), f = tt / 90 - k, sm = f * f * (3 - 2 * f), wn = (2 * hash(k, 901) - 1) * (1 - sm) + (2 * hash(k + 1, 901) - 1) * sm;
    return clamp(nowX - base - lagAt(tt) - wn * swing, 0, nowX);
  };
  const gB = (b) => cap("wash", Math.max(1, Math.round(b * (ghost.wash ? 1 : wa.a))));
  const lowRows = Math.round(wa.cut * (G.TAPE - 1)); // the cut curve: the tape's cells lose their rows from the bottom up
  for (let c = 0; c < Wt; c++) {
    if (hash(Math.floor((t - (nowX - c) / Wt * SAND.ROUND) / 6), 79) >= 0.55) continue;
    st.tape++;
    for (let r = 0; r < G.TAPE - lowRows; r++) { st.tapeCells++; put(M + c, G.tape + r, gB(2 + (is("wash.cut") ? 1 : 0))); }
  }
  const pf = 2 ** (2 * wa.pitch - 1), xHead = Math.round(nowX - base), xCol = Math.round(col(t)), lag = Math.round(lagAt(t));
  Object.assign(st, { nowx: M + nowX, headx: M + xHead, colx: M + xCol, lag, kept: Math.round(wa.keep * Wt), band: 0 });
  for (let r = -2; r < G.TAPE + 2; r++) for (let i = 0; i < 2; i++) put(M + nowX - i, G.tape + r, gB(4)); // now
  // the keep: a second row under the tape, as much of it lit as is kept
  for (let c = 0; c < st.kept; c++) for (let r = 0; r < 3; r++) put(M + c, G.tape + G.TAPE + 1 + r, gB(3 + (is("wash.keep") ? 1 : 0)));
  // the scan: a bright trail from the head's place back to where the column reads, as long as it lags
  for (let c = 0; c <= lag && lag > 0; c++) for (let r = 0; r < 2; r++) put(M + clamp(xHead - c, 0, nowX), G.tape + G.TAPE + 5 + r, gB(4));
  // the memory: the columns of the song's earlier moments, left of the one read now, dimmer the older (one, two, three as the knob rises)
  st.taps = Math.ceil(3 * wa.memory - 1e-9);
  for (let k = 1; k <= st.taps; k++) for (let y = G.tape + G.TAPE + 8; y <= yB; y++) for (let i = 0; i < 2; i++) put(M + wrap(xCol - Math.round(k * 0.11 * Wt)) + i, y, gB(Math.max(1, 3 - k) + (is("wash.memory") ? 1 : 0)));
  // the drift: a dim band as wide as the column's swing; the column that is read: lit down the whole window, two cells wide
  const hotCol = is("wash.scan") || is("wash.drift") || is("wash.head") ? 1 : 0, bx = nowX - base - lagAt(t), sw = Math.round(swing);
  for (let y = G.tape + G.TAPE + 8; y <= yB; y++) {
    if (sw > 1) for (let c = Math.max(0, Math.round(bx) - sw); c <= Math.min(nowX, Math.round(bx) + sw); c++) { if ((c + y) & 1) { put(M + c, y, gB(1 + (is("wash.drift") ? 1 : 0))); st.band += y === yB; } }
    for (let i = 0; i < 2; i++) put(M + Math.min(nowX, xCol + i), y, gB(3 + hotCol));
  }

  // ---- the grains: planes of rain born under the column
  const P = SAND.GRAIN / (1 + 7 * wa.dens) / Math.max(1, Wt / 248) /* (a wider view: as many more grains, the rain as thick) */, len0 = 1 + 23 * wa.size, hw = yB - yT, gl = wa.gain < 0.5 ? -2 : wa.gain < 0.9 ? -1 : wa.gain > 1.2 ? 1 : 0;
  const hotAll = is("wash.size") || is("wash.density") || is("wash.spread") || is("wash.pitch") ? 1 : 0, vOut = 3 * vf, tOut = (H - yB) / vOut;
  st.speed = vf * pf;
  for (let p = 0; p < wa.layers; p++) {
    const tMax = 2 * hw / (vf * pf * 0.5) + tOut;
    for (let n = Math.floor(t / P), n0 = Math.ceil((t - tMax) / P); n >= n0; n--) {
      const id = ((n * 4 + p) % 65521 + 65521) % 65521, h = (k) => hash(id, k), b0 = n * P + (h(9) - 0.5) * wa.spread * P, age = t - b0;
      if (age < 0) continue;
      const dir = h(1) < wa.reverse ? -1 : 1, oc = h(2) < wa.octaves ? (h(3) < 0.5 ? 0.5 : h(3) < 0.75 ? 1.5 : 2) : 1, f = pf * oc, vy = vf * f, tw = hw / vy;
      const len = clamp(Math.round(len0 / f), 1, 2 * hw), dull = wa.tone < 0.5 && h(4) < (0.5 - wa.tone) * 2, thin = wa.tone > 0.5 && h(4) < (wa.tone - 0.5) * 2;
      const off = (2 * h(5) - 1) * wa.spread * Wt / 2, x0 = M + wrap(col(b0) + off + 3 * p);
      let b = 3 - p + (oc !== 1 ? 1 : 0) + hotAll + (is("wash.reverse") && dir < 0 ? 1 : 0) + (is("wash.octaves") && oc !== 1 ? 1 : 0) + (is("wash.layers") && p ? 1 : 0);
      const pass = Math.floor(age / tw);
      if (pass === 0) { // in the window
        const y = yT + vy * age;
        dash(x0 + dir * 0.04 * (y - yT), y, len, dir, gB(b), false, false, id, vy, yT, yB);
        st.grains++; st.dash += len; st.left += dir < 0; st.other += oc !== 1; st.planes += p > 0; st.off += Math.abs(off);
        continue;
      }
      if (pass === 1 && hash(id, 61) < wa.feedback) { // the feedback: back in at the top at the bottom rule, a step dimmer (at the knob's top every grain: twice the rain); the tone is in that way back only
        const fbHot = (is("wash.feedback") ? 1 : 0) + (is("wash.tone") && (dull || thin) ? 1 : 0), y = yT + vy * (age - tw);
        dash(x0 + dir * 0.04 * (y - yT) + 2, y, len, dir, gB(Math.max(1, b - 1) + fbHot), dull, thin, id, vy, yT, yB); st.back++; st.dull += dull; st.thin += thin;
      }
      if (ghost.wash) continue; // (a ghost sends nothing on)
      const y = yB + vOut * (age - tw); // out of the window: on through the devices, at the gain's brightness
      if (y >= H + len) continue;
      b = clamp(b + gl + (is("wash.gain") ? 1 : 0), 1, 4);
      st.out++; st.outSum += gB(b);
      dash(x0 + dir * 0.04 * hw, y, len, dir, gB(b), false, false, id, vOut, yT, H);
    }
  }
  return px;
}
