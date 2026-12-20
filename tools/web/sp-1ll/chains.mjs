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
  granular: ["speed", "pitch", "size", "spread", "feedback", "tone", "recapture chance", "freeze chance", "mix"],
  space: ["decay", "tone", "dispersion", "drip", "", "", "knock chance", "crash chance", "mix"],
  "auto-wah": ["sensitivity", "range", "q", "mode", "", "", "", "", "mix"],
  whammy: ["interval", "glide", "2nd interval", "harmonizer mix", "", "", "", "", "vol"],
};
export const DEFAULTS = {
  empty: [0, 0, 0, 0, 0, 0, 0, 0, 0],
  filter: [128, 0, 0, 128, 0, 133, 0, 0, 255],
  color: [0, 0, 0, 255, 0, 0, 0, 0, 255],
  granular: [192, 128, 138, 89, 64, 128, 0, 0, 153],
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
  const b = [...Array(n)].reduce((a, _, i) => a + BLK_PER_S_Q16 / 2 ** shOf(sh, i), 0), rq = Math.min(b / 4, 500 * 65536); // a request per 4 blocks (READ_BATCH)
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
/** Stem i's lo-fi shift from lofi, a number (every stem) or an array of 4 (per stem). */
const shOf = (lofi, i) => (Array.isArray(lofi) ? lofi[i] : lofi) || 0;
/** The engine's rate for a song (engine.c eng_hs): 1 = 24 kHz when every one of its n stems is lo-fi (tuning
 *  lofi_24k on), else 0. lofi: a number or an array of 4. */
export const rateShift = (lofi, cy, n = 4) => (cy.lofi_24k && [...Array(n)].every((_, i) => shOf(lofi, i)) ? 1 : 0);
/** A cost of what renders at the engine's rate, at rate shift h (engine.c rc): halved, rounded up, item by item. */
export const rc = (c, h) => (c + h) >> h;
/** A voice's cost at rate shift h (engine.c voice_cost): halved but for its decode share cy_vdec. */
export const voiceAt = (c, cy, h) => { const d = Math.min(cy.cy_vdec, c); return h ? rc(c - d, h) + d : c; };

/** A slot panned off center (engine.h ENG_PAN_CY), cycles a frame at 48 kHz. */
export const CY_PAN = 4;
const panCost = (pan, n, h) => (pan || []).slice(0, n).filter((p) => Math.floor((p || 0) * 31 + 0.5)).length * rc(CY_PAN, h);
/** What mono stems save (engine.c voice_cost): half a decode each, cy_vdec >> lofi; mono = header byte 197. */
export const monoSave = (mono, n, cy, lofi) => [0, 1, 2, 3].filter((i) => i < n && mono >> i & 1).reduce((a, i) => a + (cy.cy_vdec >> shOf(lofi, i)), 0);
/** A song at its start on the device (engine.c eng_fx_cycles): { model, budget, room, hs } cycles a frame, the
 *  overhead, its stems' voices (resampling when the device plays it off its tempo) and reads (lo-fi:
 *  2^lofi fewer) and the chain nodes on at the start; a lo-fi song runs at 24 kHz (hs 1): each voice and node
 *  halved (a voice but for its decode), + the upsampler. */
export function songCost(recs, v = T.defaults(), { resample = false, lofi = 0, mono = 0, pan = [] } = {}) {
  const cy = Object.fromEntries(T.FIELDS.map((f, i) => [f[0], v[i]])), n = recs.length, h = rateShift(lofi, cy, n);
  let model = panCost(pan, n, h) + cy.cy_overhead + n * voiceAt(resample ? cy.cy_resample : cy.cy_voice, cy, h) + readCost(n, cy, lofi) + (h ? cy.cy_up : 0) - monoSave(mono, n, cy, lofi);
  for (const r of recs) if (r && !isDefault(r)) model += fromRecord(r).nodes.filter((x) => x.on).reduce((a, x) => a + rc(nodeCost(x, cy), h), 0);
  const budget = Math.floor(1333 * cy.budget_pct / 100);
  return { model, budget, room: budget - model, hs: h };
}
/** The song's start as the device admits it (engine.c chain_apply, slot by slot, each slot's split then
 *  its on-at-start nodes in chain order): an instance busy on an earlier slot (one each, color and whammy
 *  two, the filter one per slot) or a cost over the budget is refused and stays off. ->
 *  { base, model, wanted, budget, room, per (cycles a slot), nodes[slot][k] ({ state: "" empty | "off" |
 *  "on" | "refused", cost, why }), split[slot] (same, state "" = no split) }. model = songCost's when nothing
 *  is refused, no record splits and no slot holds an instance twice. */
export function admit(recs, v = T.defaults(), { resample = false, lofi = 0, mono = 0, pan = [], names = [] } = {}) {
  const cy = Object.fromEntries(T.FIELDS.map((f, i) => [f[0], v[i]])), n = recs.length, hs = rateShift(lofi, cy, n);
  const base = panCost(pan, n, hs) + cy.cy_overhead + n * voiceAt(resample ? cy.cy_resample : cy.cy_voice, cy, hs) + readCost(n, cy, lofi) + (hs ? cy.cy_up : 0) - monoSave(mono, n, cy, lofi);
  const budget = Math.floor(1333 * cy.budget_pct / 100), held = {}, POOL = { color: 2, whammy: 2 };
  let model = base, wanted = base;
  const per = recs.map(() => 0), nodes = recs.map(() => []), split = recs.map(() => ({ state: "", cost: 0, why: "" }));
  const take = (s, cost) => {
    wanted += cost;
    if (model + cost > budget) return { state: "refused", cost, why: `no room: ${cost} wanted, ${budget - model} left` };
    model += cost; per[s] += cost;
    return { state: "on", cost, why: "" };
  };
  recs.forEach((r, s) => {
    const c = fromRecord(r || new Uint8Array(48)), custom = r && !isDefault(r);
    const sc = rc(c.crossover === "lr4" ? cy.cy_lr4 : c.crossover === "lr2" ? cy.cy_lr2 : c.blend < 255 ? cy.cy_blend : 0, hs);
    for (let k = 0; k <= 4; k++) {
      if (custom && k === c.split && sc) split[s] = take(s, sc);
      if (k === 4) break;
      const x = c.nodes[k], cost = rc(nodeCost(x, cy), hs);
      if (x.type === "empty") { nodes[s][k] = { state: "", cost: 0, why: "" }; continue; }
      if (!custom || !x.on) { nodes[s][k] = { state: "off", cost, why: "" }; continue; }
      const h = held[x.type === "filter" ? `filter ${s}` : x.type] ||= []; // the filter: one per slot
      if (h.includes(s) && !POOL[x.type]) { nodes[s][k] = { state: "on", cost: 0, why: "" }; continue; } // its instance, taken again
      if (h.length >= (POOL[x.type] || 1)) {
        wanted += cost;
        nodes[s][k] = { state: "refused", cost, why: `${x.type} is busy on ${names[h[0]] || `stem ${h[0] + 1}`}: stays off` };
        continue;
      }
      nodes[s][k] = take(s, cost);
      if (nodes[s][k].state === "on") h.push(s);
    }
  });
  return { base, model, wanted, budget, room: budget - model, per, nodes, split, hs };
}

// ---- flavor macros: the per-role defaults (engine.c mac_def), a 25 B record each --------------------------
export const MAC_DEF = [
  [0x00, 0x48, 1, 0, 179, 128, 41, 0x04, 0, 102, 204, 38, 115, 0x01, 2, 64, 255, 0, 165, 0x80, 4, 217, 255, 191, 64],
  [0x00, 0x48, 1, 0, 204, 128, 31, 0x01, 0, 0, 255, 0, 128, 0x05, 0, 128, 255, 0, 77, 0x44, 2, 179, 255, 0, 51],
  [0x00, 0x40, 2, 0, 179, 0, 230, 0x16, 0, 77, 255, 170, 85, 0x44, 2, 77, 255, 0, 153, 0x05, 0, 153, 255, 0, 102],
  [0x00, 0x40, 2, 0, 179, 0, 217, 0xC0, 0, 0, 0, 0, 0, 0x44, 2, 51, 255, 0, 204, 0x48, 1, 191, 255, 128, 201],
];
const SLOT_PARAMS = ["blend", "spring send", "dj filter", "pan"]; // pan: an offset, 128 none, 0 / 255 = -2 / +2
export const CURVES = ["lin", "exp", "sq", "sqrt", "step4", "step8"]; // exp plays as lin (engine.c mcurve)
/** v2 zones (engine.c mac_load Z8): [start, end] in 1/8 of the fader travel, by index 0-15. */
export const ZONES = [[0, 8], [0, 4], [4, 8], [0, 2], [2, 4], [4, 6], [6, 8], [0, 6], [2, 8], [2, 6], [0, 1], [1, 8], [4, 7], [6, 7], [7, 8], [3, 8]];
const z8 = (k) => Math.floor((k * 255 + 4) / 8);
const mcurve = (c, t) => (c === 2 ? t * t : c === 3 ? Math.sqrt(t) : c === 4 ? Math.min(1, Math.floor(t * 4) / 3) : c === 5 ? Math.min(1, Math.floor(t * 8) / 7) : t);

/** A macro record's valid targets as engine.c mac_load reads them (v1: 4 x 6 B; v2, flags bit 2: 6 x 4 B with
 *  a zone index): [{ kind (0 node, 1 slot, 2 beat repeat), node, param, curve, t0, t1, from, to }] (u8). */
export function macroList(rec) {
  const v2 = rec[0] & 4, out = [];
  for (let i = 0; i < (v2 ? 6 : 4); i++) {
    const b = v2 ? rec.slice(1 + 4 * i, 5 + 4 * i) : rec.slice(1 + 6 * i, 7 + 6 * i), kind = b[0] >> 6, param = b[0] >> 2 & 15;
    const curve = v2 ? b[1] & 15 : b[1] & 7, t0 = v2 ? z8(ZONES[b[1] >> 4][0]) : b[2];
    let t1 = v2 ? z8(ZONES[b[1] >> 4][1]) : b[3];
    t1 = !t0 && !t1 ? 255 : t1;
    if (kind === 3 || t1 <= t0 || curve > 5 || (kind === 0 && param >= 9) || (kind === 1 && param > 3)) continue;
    out.push({ kind, node: b[0] & 3, param, curve, t0, t1, from: v2 ? b[2] : b[4], to: v2 ? b[3] : b[5] });
  }
  return out;
}

/** A v2 macro record (25 B) from up to 6 targets { kind, node, param, curve, zone, from, to }; id = the preset
 *  (flags bits 3-7, display only). */
export function macroRecord(targets, id = 0) {
  const r = new Uint8Array(25);
  r[0] = 0x05 | (id & 31) << 3;
  for (let i = 0; i < 6; i++) {
    const t = targets[i], o = 1 + 4 * i;
    if (!t) { r[o] = 0xC0; continue; }
    r[o] = t.kind << 6 | t.param << 2 | (t.node || 0); r[o + 1] = (t.zone || 0) << 4 | (t.curve || 0); r[o + 2] = t.from; r[o + 3] = t.to;
  }
  return r;
}

/** Built-in performance macros (S-4 style): a target names a node type (resolved to the first such node of the
 *  stem's chain; none = the target is dropped) or a slot param. [type | "slot", param, curve, zone, from, to]. */
export const MACRO_PRESETS = [
  { name: "wash", id: 1, t: [["space", 8, 3, 0, 0, 255], ["space", 0, 0, 8, 120, 240], ["filter", 0, 2, 2, 128, 70],
    ["space", 3, 0, 15, 64, 200], ["granular", 8, 2, 12, 0, 140], ["granular", 4, 0, 6, 64, 200]] },
  { name: "dub", id: 2, t: [["space", 8, 0, 0, 0, 200], ["space", 0, 2, 2, 150, 250], ["filter", 0, 0, 1, 128, 185],
    ["filter", 1, 0, 0, 0, 150], ["color", 1, 0, 8, 0, 140], ["slot", 1, 2, 15, 0, 180]] },
  { name: "close", id: 3, t: [["filter", 0, 2, 0, 128, 25], ["filter", 1, 0, 0, 0, 170], ["color", 0, 0, 2, 0, 110],
    ["color", 3, 0, 0, 255, 120], ["color", 2, 4, 14, 0, 80]] },
  { name: "lift", id: 4, t: [["filter", 0, 3, 0, 128, 235], ["filter", 1, 0, 0, 0, 140], ["space", 8, 0, 2, 0, 170],
    ["space", 0, 0, 2, 120, 220], ["granular", 1, 4, 14, 128, 160]] },
  { name: "full rip", id: 5, t: [["granular", 8, 3, 0, 0, 255], ["granular", 2, 0, 0, 138, 243], ["granular", 3, 0, 8, 89, 255],
    ["granular", 4, 0, 0, 64, 235], ["granular", 5, 0, 2, 128, 100], ["space", 8, 0, 2, 0, 200]] },
];

/** A preset's macro record for chain c (fromRecord or defaultChain), or null if the name is unknown. */
export function macroPreset(name, c) {
  const p = MACRO_PRESETS.find((x) => x.name === name);
  if (!p) return null;
  const ts = [];
  for (const [ty, param, curve, zone, from, to] of p.t) {
    if (ty === "slot") { ts.push({ kind: 1, node: 0, param, curve, zone, from, to }); continue; }
    const node = c.nodes.findIndex((x) => x.type === ty);
    if (node >= 0) ts.push({ kind: 0, node, param, curve, zone, from, to });
  }
  return macroRecord(ts, p.id);
}

/** A macro record's targets (engine.c mac_load) as { label, pts: [[fader, amount 0..1], ...] } over 33 points;
 *  node targets named from chain c (fromRecord). */
export function macroTargets(rec, c) {
  return macroList(rec).map(({ kind, node: nd, param: par, curve, t0, t1 }) => {
    const node = c.nodes[nd], label = kind === 2 ? "beat repeat" : kind === 1 ? SLOT_PARAMS[par]
      : `${node.type === "space" ? "spring" : node.type === "color" ? "tape color" : node.type} ${PARAMS[node.type][par] || `param ${par + 1}`}`;
    const a = t0 / 255, b = t1 / 255;
    const pts = Array.from({ length: 33 }, (_, j) => { const x = j / 32; return [x, mcurve(curve, Math.min(1, Math.max(0, (x - a) / (b - a))))]; });
    return { label, pts };
  });
}

// ---- bake: static nodes rendered into the stem before upload (render.wasm sp1ll_bake_*) ----------------
/** Whether node x runs the same every block (render.c sp1ll_bake_begin): filter without LFO, color, space without
 *  chances, auto-wah as a follower, whammy. */
export const staticNode = (x) => x.on && ((x.type === "filter" && !x.params[2]) || x.type === "color" || x.type === "whammy"
  || (x.type === "space" && !x.params[6] && !x.params[7]) || (x.type === "auto-wah" && x.params[3] < 128));
/** How many leading nodes of chain c can be baked: on at start, static, before the split, not a target of the
 *  stem's macro record mac (a v1 / v2 record; the role default when not custom). Lanes are the caller's. */
export function bakeable(c, mac) {
  const hit = new Set(macroList(mac).filter((t) => t.kind === 0).map((t) => t.node));
  let m = 0;
  while (m < 4 && m < c.split && staticNode(c.nodes[m]) && !hit.has(m)) m++;
  return m;
}
/** Chain c and macro record mac (as the device reads it: pass MAC_DEF[role] for a stem without its own) with their
 *  first m nodes baked away: nodes shift down, empties at the end, the split m earlier; the macro (made custom) has
 *  its node targets m lower (bakeable() keeps every target off the baked ones). */
export function bakeChain(c, mac, m) {
  if (!m) return { chain: c, mac };
  const r = Uint8Array.from(mac), v2 = r[0] & 4;
  r[0] |= 1;
  for (let i = 0; i < (v2 ? 6 : 4); i++) {
    const o = 1 + (v2 ? 4 : 6) * i;
    if (r[o] >> 6 === 0) r[o] = r[o] & ~3 | ((r[o] & 3) - m) & 3;
  }
  return { chain: { ...c, nodes: [...c.nodes.slice(m), ...Array.from({ length: m }, () => node())], split: c.split - m }, mac: r };
}

// ---- a stem's studio choices: its macro and its bake (rack.mjs, page.mjs) ------------------------------------
export const MACRO_CHOICES = ["default", ...MACRO_PRESETS.map((p) => p.name), "custom"];
/** Stem macro choice ("default", a MACRO_PRESETS name resolved on chain record r, "custom" = its own record rec) ->
 *  { rec (what the device reads), packed (packSong's macros entry; null = the role default) }. */
export function stemMacro(choice, r, role, rec) {
  if (choice === "custom" && rec) return { rec, packed: rec };
  const p = macroPreset(choice, fromRecord(r));
  return p ? { rec: p, packed: p } : { rec: Uint8Array.from(MAC_DEF[role < 4 ? role : 2]), packed: null };
}
/** Record r with macro mac after a bake of up to cap leading nodes -> { max (bakeable), m (baked), chain (48 B, as the
 *  device plays it), mac }. */
export function stemBake(r, mac, cap) {
  const c = fromRecord(r), max = isDefault(r) ? 0 : bakeable(c, mac), m = Math.min(max, cap || 0);
  if (!m) return { max, m, chain: r, mac };
  const b = bakeChain(c, mac, m);
  return { max, m, chain: chainRecord(b.chain), mac: b.mac };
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
// params (fx.h, 0.17.0): speed (128 = 0, 64 a unit), pitch (64 = -12 st), size (10 ms x 100^(k/255): 128 ~ 100 ms, 255 = 1 s),
// spread (spray, jitter, pan; 102+ pitch scatter, 204+ octave shimmer), feedback (0.98 k; 248+ = freeze hold), tone (128 open,
// below low-pass, above high-pass, in the loop), recapture / freeze chance, mix (0 dry .. 255 wet)
export const BUILTIN = [
  { name: "grain cloud", chain: gran([144, 64, 166, 180, 140, 100, 0, 0, 200], tex(2, 2, 1, 0), true) },
  { name: "drone wall", chain: gran([128, 64, 255, 220, 230, 90, 0, 0, 255], tex(3, 2, 0, 1), true) },
  { name: "percussive grains", chain: gran([192, 128, 61, 0, 0, 128, 0, 0, 200], tex(2, 2, 0, 0)) },
  { name: "grain stretch", chain: gran([141, 128, 204, 70, 100, 128, 0, 0, 230], tex(1, 0, 0, 0)) },
  { name: "full rip", chain: gran([160, 128, 243, 255, 235, 110, 0, 0, 255], tex(2, 2, 0, 0), true) },
];
