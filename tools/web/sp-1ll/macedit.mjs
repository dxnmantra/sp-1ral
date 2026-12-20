// SPDX-License-Identifier: Apache-2.0
// sp-1ll's macro target editor, its model: a stem's macro record (v1 or v2, chains.mjs macroList) as up to 6 v2
// targets { kind (0 node, 1 slot, 2 beat repeat), node, param, curve, zone, from, to } and back (macroRecord).
// The rack draws it on the macro plate. No DOM.
import { macroList, macroRecord, ZONES, PARAMS, CURVES } from "./chains.mjs";

export { CURVES, ZONES };
export const MAX = 6;
export const SLOT_PARAMS = ["blend", "spring send", "dj filter", "pan"]; // engine.c mac_load: the slot's own params
const z8 = (k) => Math.floor((k * 255 + 4) / 8);

/** The zone whose ends lie nearest fader positions t0..t1 (u8): exact for a v2 target. */
export function zoneOf(t0, t1) {
  let best = 0, d = Infinity;
  ZONES.forEach(([a, b], z) => { const e = Math.abs(z8(a) - t0) + Math.abs(z8(b) - t1); if (e < d) { d = e; best = z; } });
  return best;
}
/** Record rec's targets as the editor holds them. */
export const targetsOf = (rec) => macroList(rec).map(({ kind, node, param, curve, t0, t1, from, to }) =>
  ({ kind, node: kind ? 0 : node, param: kind === 2 ? 0 : param, curve, zone: zoneOf(t0, t1), from, to }));
/** The custom v2 record of targets ts (macroRecord: flags custom + v2). */
export const recordOf = (ts) => macroRecord(ts.slice(0, MAX));

const frac = (n) => (n === 0 ? "0" : n === 8 ? "1" : n % 4 === 0 ? "1/2" : n % 2 === 0 ? `${n / 2}/4` : `${n}/8`);
/** "whole travel", "0 – 1/2", ... */
export const zoneLabel = (z) => { const [a, b] = ZONES[z]; return a === 0 && b === 8 ? "whole travel" : `${frac(a)} – ${frac(b)}`; };
/** The params target t can move on chain c (fromRecord): [[index, name]]. */
export function paramsOf(t, c) {
  if (t.kind === 1) return SLOT_PARAMS.map((p, j) => [j, p]);
  if (t.kind === 2) return [[0, "amount"]];
  return PARAMS[c.nodes[t.node].type].map((p, j) => [j, p]).filter(([, p]) => p);
}
/** Target t moved to a node kind / slot: its param kept when the new place has it, else the mix (vol) or the first. */
export function retarget(t, kind, node, c) {
  const n = { ...t, kind, node: kind ? 0 : node };
  const ps = paramsOf(n, c);
  if (!ps.some(([j]) => j === t.param)) n.param = ps.find(([j]) => j === 8)?.[0] ?? ps[0]?.[0] ?? 0;
  return n;
}
/** A new target: the first node that is in the chain, its mix, over the whole travel. */
export function fresh(c) {
  const k = c.nodes.findIndex((n) => n.type !== "empty");
  return k < 0 ? { kind: 1, node: 0, param: 0, curve: 0, zone: 0, from: 0, to: 255 } : { kind: 0, node: k, param: 8, curve: 0, zone: 0, from: 0, to: 255 };
}
