// SPDX-License-Identifier: Apache-2.0
// sp-1ll stem chains in the studio: node params with the device's names and defaults, the cost
// line against the CPU cap, single-instance warnings, and presets (json export / import; applied
// into the song header's chain record, song.mjs, with crc16 of the name as its tag). No DOM.
import { NODE_TYPES, chainRecord, parseChainRecord } from "./song.mjs";
import * as T from "./tune.mjs";

export { NODE_TYPES };
// per type: page 1 f1-f4, page 2 f1-f4, vol ("" = unused); defaults = the engine's fx_def
export const PARAMS = {
  empty: ["", "", "", "", "", "", "", "", ""],
  filter: ["cutoff", "resonance", "lfo depth", "lfo rate", "mode", "scoop width", "", "", "mix"],
  color: ["drive", "wow", "crush", "tone", "", "", "", "", "mix"],
  granular: ["speed", "pitch", "size", "spray", "warp", "stretch", "recapture chance", "freeze chance", "density"],
  space: ["decay", "tone", "dispersion", "drip", "", "", "knock chance", "crash chance", "mix"],
  "auto-wah": ["sensitivity", "range", "q", "mode", "", "", "", "", "mix"],
  whammy: ["interval", "glide", "2nd interval", "harmonizer mix", "", "", "", "", "vol"],
};
export const DEFAULTS = {
  empty: [0, 0, 0, 0, 0, 0, 0, 0, 0],
  filter: [128, 0, 0, 128, 0, 133, 0, 0, 255],
  color: [0, 0, 0, 255, 0, 0, 0, 0, 255],
  granular: [192, 128, 128, 32, 128, 170, 0, 0, 255],
  space: [170, 149, 128, 64, 0, 0, 0, 0, 255],
  "auto-wah": [128, 128, 128, 0, 0, 0, 0, 0, 255],
  whammy: [191, 64, 0, 0, 0, 0, 0, 0, 255],
};
export const FILTER_MODES = ["lp/hp", "scoop", "mids"]; // filter page 2 f1 = 0, 1, 2
export const GRIDS = ["1/32", "1/16", "1/8", "1/4", "1 beat", "1 bar"];
export const CAPTURES = ["own input", "slot 1", "slot 2", "slot 3", "slot 4", "master"];
export const hasChance = (type) => type === "granular" || type === "space";
/** Granular texture (record byte 45): 4 fields of 2 bits, [name, shift, the 4 steps]. */
export const TEXTURE = [
  ["grain timing", 0, ["regular", "±25 %", "±50 %", "±100 %"]],
  ["grain spread", 2, ["center", "a little", "half", "full"]],
  ["grain pitch", 4, ["even", "±0.3 st", "±3 st", "octaves"]],
  ["reversed grains", 6, ["none", "1 in 4", "1 in 2", "all"]],
];
export const texField = (t, shift) => (t >> shift) & 3;
export const texSet = (t, shift, v) => (t & ~(3 << shift)) | (v & 3) << shift;

export const node = (type = "empty", on = false) => ({ type, on, params: DEFAULTS[type].slice(), grid: 1 });
/** The chain a stem plays without a record: filter > color > granular > space, all off. */
export const defaultChain = () => ({ nodes: ["filter", "color", "granular", "space"].map((t) => node(t)), split: 4, crossover: "off", freq: 0, blend: 255, capture: 0, texture: 0, tag: 0 });
/** A record (48 B, or all zero) as an editable chain. */
export const fromRecord = (r) => parseChainRecord(r) || defaultChain();
export const isDefault = (r) => !(r[0] & 1);

/** "filter > color | granular > space", the split as "|"; "default" for no record. */
export function summary(r) {
  if (isDefault(r)) return "default";
  const c = parseChainRecord(r), parts = [];
  c.nodes.forEach((n, i) => { if (i === c.split) parts.push("|"); if (n.type !== "empty") parts.push(n.type); });
  return parts.map((p, i) => (!i ? p : p === "|" || parts[i - 1] === "|" ? " " + p : " > " + p)).join("") || "empty";
}

// ---- cost against the CPU cap (the tuning record's table, eng_cycles) -------------------------------
const nodeCost = (n, cy) => ({
  empty: 0, color: cy.cy_color, granular: cy.cy_grain, space: cy.cy_spring, "auto-wah": cy.cy_wah,
  filter: [cy.cy_filter, cy.cy_scoop, cy.cy_mids][n.params[4]] ?? cy.cy_filter,
  whammy: cy.cy_shift + (n.params[2] >= 37 ? cy.cy_shift2 : 0), // f3 below 1/7 = no 2nd interval
}[n.type]);

const BLK_PER_S_Q16 = 95 * 65536 + 3277; // engine.c: 48000 / 505 blocks a second at 1.0x, Q16

/** The eMMC reads' CPU of n voices at 1.0x, cycles a frame (engine.c read_cost: rd_req_us a request, at most
 *  one per 2 ms block, + rd_blk_us a block). */
export function readCost(n, cy, sh = 0) {
  const b = n * BLK_PER_S_Q16 / 2 ** sh, rq = Math.min(b / 4, 500 * 65536); // a request per 4 blocks (READ_BATCH)
  return Math.floor(Math.floor((rq * cy.rd_req_us + b * cy.rd_blk_us) * 1333 / 1e6) / 65536);
}

/** { cycles (every node engaged + the split), room4, room8 (per frame, the budget less the overhead,
 *  n voices at 1.0x and their reads) } from tuning values v (tune.mjs order; default = the compiled defaults). */
export function cost(r, v = T.defaults()) {
  const cy = Object.fromEntries(T.FIELDS.map((f, i) => [f[0], v[i]])), c = fromRecord(r);
  let cycles = c.nodes.reduce((a, n) => a + nodeCost(n, cy), 0);
  if (c.split < 4) cycles += c.crossover === "lr4" ? cy.cy_lr4 : c.crossover === "lr2" ? cy.cy_lr2 : cy.cy_blend;
  const budget = Math.floor(1333 * cy.budget_pct / 100) - cy.cy_overhead;
  const room = (n) => budget - n * cy.cy_voice - readCost(n, cy);
  return { cycles, room4: room(4), room8: room(8) };
}
/** A song at its start on the device (engine.c eng_fx_cycles): { model, budget, room } cycles a frame, the
 *  overhead, its stems' voices (resampling when the device plays it off its tempo) and reads (lo-fi:
 *  2^lofi fewer) and the chain nodes on at the start. */
export function songCost(recs, v = T.defaults(), { resample = false, lofi = 0 } = {}) {
  const cy = Object.fromEntries(T.FIELDS.map((f, i) => [f[0], v[i]])), n = recs.length;
  let model = cy.cy_overhead + n * (resample ? cy.cy_resample : cy.cy_voice) + readCost(n, cy, lofi);
  for (const r of recs) if (r && !isDefault(r)) model += fromRecord(r).nodes.filter((x) => x.on).reduce((a, x) => a + nodeCost(x, cy), 0);
  const budget = Math.floor(1333 * cy.budget_pct / 100);
  return { model, budget, room: budget - model };
}
/** The heavy-song warning (lowercase), or "" when beat repeat (the costliest effect) still fits. */
export function heavyLine(k, v = T.defaults()) {
  const brep = v[T.I.cy_brep];
  if (k.room >= brep) return "";
  return k.room < 0 ? `heavy song: ${k.model} of ${k.budget} cycles a frame at the start. the device will refuse effects and macros and fade chords; try lo-fi, fewer stems or fewer chain nodes on.`
    : `heavy song: ${k.model} of ${k.budget} cycles a frame at the start, ${k.room} left: beat repeat (${brep}) and big macros will be refused. lo-fi or fewer chain nodes on frees room.`;
}
export function costLine(r, v) {
  const k = cost(r, v);
  return `${k.cycles} / ${k.room4} at 4 voices; ${k.cycles <= k.room8 ? `fits at 8 (${k.room8})` : "does not fit at 8"}`;
}

/** Warnings for a song's 4 records: on-at-start nodes that need the same single instance, or a 3rd color. */
export function conflicts(recs) {
  const on = recs.flatMap((r, s) => (isDefault(r) ? [] : fromRecord(r).nodes.filter((n) => n.on).map((n) => [s, n.type])));
  const out = [];
  for (const t of ["granular", "space", "auto-wah"]) {
    const s = on.filter(([, x]) => x === t).map(([i]) => i + 1);
    if (s.length > 1) out.push(`${t} on at start on stems ${s.join(" and ")}: one instance, the later one stays off.`);
  }
  if (on.filter(([, x]) => x === "color").length > 2) out.push("more than 2 colors on at start: the 3rd stays off.");
  return out;
}

// ---- presets ------------------------------------------------------------------------------------------
/** crc16/ccitt-false (poly 0x1021, init 0xffff) of the utf-8 name: the record's preset tag. */
export function crc16(name) {
  let c = 0xFFFF;
  for (const b of new TextEncoder().encode(name)) {
    c ^= b << 8;
    for (let k = 0; k < 8; k++) c = c & 0x8000 ? ((c << 1) ^ 0x1021) & 0xFFFF : (c << 1) & 0xFFFF;
  }
  return c;
}
/** A preset = { name, chain } (the whole chain, tag dropped). */
export function preset(name, r) {
  const n = name.trim();
  if (!n) throw new Error("a preset needs a name");
  const { tag, ...chain } = fromRecord(r); // eslint-disable-line no-unused-vars
  return { name: n, chain };
}
/** The record a preset writes into a song: its chain, tagged with crc16(name). */
export const apply = (p) => chainRecord({ ...p.chain, tag: crc16(p.name) });

export const FORMAT = 1;
export const exportJson = (list) => JSON.stringify({ format: FORMAT, presets: list.map((p) => ({ name: p.name, chain: p.chain })) }, null, 1) + "\n";
/** Presets from a sp-1ll-chains.json; every value checked, so an applied preset is a valid record. */
export function importJson(text) {
  const o = JSON.parse(text);
  if (o?.format !== FORMAT || !Array.isArray(o.presets)) throw new Error(`not a sp-1ll chains file (format ${FORMAT})`);
  const u8 = (x, what) => { if (!Number.isInteger(x) || x < 0 || x > 255) throw new Error(`${what}: 0..255`); return x; };
  return o.presets.map((p) => {
    const c = p.chain, where = `preset "${p.name}"`;
    if (typeof p.name !== "string" || !p.name.trim() || !c || !Array.isArray(c.nodes) || c.nodes.length !== 4) throw new Error(`${where}: name and 4 nodes`);
    const nodes = c.nodes.map((n) => {
      if (!NODE_TYPES.includes(n.type) || !Array.isArray(n.params) || n.params.length !== 9 || !(n.grid >= 0 && n.grid <= 5)) throw new Error(`${where}: bad node`);
      return { type: n.type, on: !!n.on, params: n.params.map((x) => u8(x, where)), grid: n.grid };
    });
    if (!(c.split >= 0 && c.split <= 4) || !["off", "lr2", "lr4"].includes(c.crossover) || !(c.capture >= 0 && c.capture <= 5)) throw new Error(`${where}: split, crossover or capture`);
    return { name: p.name.trim(), chain: { nodes, split: c.split, crossover: c.crossover, freq: u8(c.freq, where), blend: u8(c.blend, where), capture: c.capture,
      texture: c.texture === undefined ? 0 : u8(c.texture, where) } }; // files from before the texture: 0
  });
}

// ---- built-in presets: the granular lessons (Higgins, Underdog), always listed, never stored --------
const gran = (p, texture, space = false) => ({ nodes: [{ type: "granular", on: true, params: p, grid: 1 },
  space ? { type: "space", on: true, params: DEFAULTS.space.slice(), grid: 1 } : node(), node(), node()],
  split: 4, crossover: "off", freq: 0, blend: 255, capture: 0, texture });
const tex = (timing, spread, pitch, rev) => timing | spread << 2 | pitch << 4 | rev << 6;
// params: speed (128 = 0, 64 a unit), pitch (64 = -12 st), size (5 ms x 2^(4k/255)), spray (48 ms x k/255), warp (0 percussive,
// 128 hann), stretch (170 = 1), recapture / freeze chance, density (0 = 1 .. 255 = 4 grains)
export const BUILTIN = [
  { name: "grain cloud", chain: gran([144, 64, 191, 106, 128, 170, 0, 0, 255], tex(2, 2, 1, 0), true) },
  { name: "drone wall", chain: gran([128, 64, 64, 53, 128, 170, 0, 0, 255], tex(3, 2, 0, 1), true) },
  { name: "percussive grains", chain: gran([192, 128, 243, 0, 0, 170, 0, 0, 0], tex(2, 2, 0, 0)) },
  { name: "grain stretch", chain: gran([141, 128, 229, 27, 128, 170, 0, 0, 255], tex(1, 0, 0, 0)) },
];
