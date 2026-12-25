// SPDX-License-Identifier: Apache-2.0
// The sp-1ll set record (docs/CONTRACTS.md §12.4) from the studio's set json: byte for byte
// what tools/sprl_song.py set_from_json makes. Block 0: lanes, settings, counts, 8 shapes;
// the set list from block 1; the scenes from block 9.
import { BLOCK, ROLES, crc32, keyByte } from "./song.mjs";
import { moverCycles } from "./chains.mjs";
import * as T from "./tune.mjs";
const TUNE_DEFAULT = Object.fromEntries(T.FIELDS.map((f) => [f[0], f[1]])); // the cost table as the device has it with no tuning record

export const SET_ITEMS = 1, SET_SCENES = 9, SCENES = 16, ITEM_MAX = 256, SHAPES = 8;
export const LANE_SRC = ["off", "shape", "follow", "random", "env"];
export const LANE_BIND = ["none", "vol", "dj", "send", "blend", "macro", "node", "chord", "pan"];
export const ITEM_KINDS = ["none", "song", "scene", "jam"];
export const GRIDS = ["1/4", "1/8", "1/16", "1/32", "1/4t", "1/8t", "1/16t", "1/32t"];
export const SCENE_TRANSITIONS = ["roll", "all on the bar", "cut"]; // a scene's take all (byte 91)
export const KEY_ROUTINGS = ["stock", "vol+ out", "vol- out"]; // a broken vol key (byte 95)
// bytes 164-167, 0 = the default (sprl_song PAD_MODES ...): stem stabs, key pads, bass walk play the default for now
export const PAD_MODES = ["chords", "hot cues", "loop rolls", "stem stabs", "punch pads", "key pads", "granular"];
// bytes 176, 177: the granular mode's track 4 and its held loop
export const GRAIN_HOLDS = ["hold the song", "leave the song"];
// bytes 192-478: the granular mode's map (engine.h ENG_GM_*): 7 records of 41 B, faders 1-4 then track 1-3.
// A record: flags (bit 0 set, bit 1 a fader: bipolar / an action: latched), then 10 targets of 4 B as a flavor
// macro's v2 targets: param (GRAIN_PARAMS; 255 none), zone << 4 | curve, from, to.
export const GRAIN_PARAMS = ["playhead", "mix", "size", "pitch", "spread", "feedback", "tone",
  "bank pitch", "bank decay", "bank tone", "bank wet", "bank waves", "bank wave rate", "bank noise", "bank noise rate",
  "color drive", "color wow", "color crush", "color tone",
  "echo-verb mix", "echo-verb decay", "echo-verb tone", "echo-verb smear", "echo-verb time",
  "scan", "reverse", "intervals", "drift", "density", "keep"];
export const GRAIN_CONTROLS = ["fader 1", "fader 2", "fader 3", "fader 4", "track 1", "track 2", "track 3"];
export const GRAIN_CURVES = ["lin", "exp", "sq", "sqrt", "step4", "step8"]; // chains.mjs CURVES
export const GRAIN_TARGETS = 10;
const GRAIN_REC = 1 + 4 * GRAIN_TARGETS;
const gt = (param, from, to, zone = 0) => ({ param, curve: "lin", zone, from, to });
/** The device's default map (engine.c gm_def): what plays with no map in the set. */
export const GRAIN_MAP_DEF = [
  { name: "playhead", targets: [gt("playhead", 0, 255)] },
  { name: "granulate", targets: [gt("mix", 0, 255, 1), gt("size", 77, 242), gt("scan", 255, 46), gt("spread", 0, 199),
    gt("feedback", 0, 128, 2), gt("echo-verb mix", 0, 166, 2), gt("reverse", 0, 64, 2), gt("drift", 0, 128, 2),
    gt("echo-verb tone", 149, 90, 2), gt("keep", 0, 217, 15)] },
  { name: "tone", flag: true, targets: [gt("tone", 128, 255)] },
  { name: "ring", targets: [gt("bank wet", 0, 230, 1), gt("bank decay", 77, 242), gt("bank waves", 0, 204, 2)] },
  { name: "stutter", targets: [gt("size", 0, 38), gt("spread", 0, 0), gt("feedback", 0, 217), gt("mix", 0, 255),
    gt("scan", 0, 255), gt("reverse", 0, 0), gt("drift", 0, 0), gt("density", 0, 109), gt("intervals", 0, 0), gt("keep", 0, 0)] },
  { name: "ring swell", targets: [gt("bank wet", 0, 255), gt("bank decay", 0, 250)] },
  { name: "crush", targets: [gt("color drive", 0, 204), gt("color crush", 0, 153)] },
];
/** The map's 287 B from settings.grain_map: 7 entries { flag (bipolar / latched), targets: [{ param, curve, zone,
 *  from, to }] }; a missing entry = the device's default for that control (all zero). */
export function grainMapBytes(map = []) {
  const out = new Uint8Array(7 * GRAIN_REC);
  if (!Array.isArray(map) || map.length > 7) throw new Error("grain_map: up to 7 entries (fader 1-4, track 1-3)");
  map.forEach((m, i) => {
    if (!m) return;
    const ts = m.targets || [], o = GRAIN_REC * i;
    if (ts.length > GRAIN_TARGETS) throw new Error(`grain_map ${GRAIN_CONTROLS[i]}: at most ${GRAIN_TARGETS} targets`);
    out[o] = 1 | (m.flag ? 2 : 0);
    for (let k = 0; k < GRAIN_TARGETS; k++) {
      const t = ts[k], p = t ? GRAIN_PARAMS.indexOf(t.param) : 255, c = t ? Math.max(0, GRAIN_CURVES.indexOf(t.curve || "lin")) : 0;
      if (t && (p < 0 || !(t.zone >= 0 && t.zone < 16 || t.zone === undefined) || [t.from, t.to].some((v) => !(v >= 0 && v <= 255))))
        throw new Error(`grain_map ${GRAIN_CONTROLS[i]}: target ${k + 1} (param, zone 0-15, from / to 0-255)`);
      out.set(t ? [p, (t.zone || 0) << 4 | c, t.from, t.to] : [255, 0, 0, 0], o + 1 + 4 * k);
    }
  });
  return out;
}
export const GRAIN_BARS = ["4 bars", "2 bars", "1 bar"];
// the baked wash's layer (settings.wash, bytes 173-175, 178-184, 479-487, 497, 500): entry (0 the deepest bake, 1-8 that level), ramp (the
// entry's length in quarter beats, 1-64; none: a beat), devices ({ ring, color, space }: each one's values in
// WASH_KEYS' order, the device with its amount all the way up; none: the device's own. A set json from when a device
// had two scenes of its own, scenes: { ring: [first, second], ... }, is taken by its first), second (rows as devices':
// each device's second scene is this other sound, and both scenes have the fader's whole travel; none: the two halves of the one)
export const WASH_ON = ["mix", "group"]; // what the layer's color and space are on (byte 500): the whole mix, or the wash only
export const WASH_KEYS = { ring: ["pitch", "decay", "tone", "wet", "waves", "noise", "rate"], color: ["drive", "wow", "crush", "tone", "noise"], space: ["decay", "tone", "smear", "time", "wet"] };
const u8of = (v, what, hi = 255) => { if (!Number.isInteger(v) || v < 0 || v > hi) throw new Error(`${what}: 0-${hi}`); return v; };
// the wash's movers (settings.wash.movers, bytes 501-506, 2 B each): up to 3 of { shape, target, period (seconds, 0.3-60),
// amount (0-31; 0: off) }; none given: none
export const MOVER_SHAPES = ["sine", "saw", "square", "random"], MOVER_TARGETS = ["level", "pan", "filter", "space", "color", "ring"];
export const moverPeriod = (n) => 0.3 * 200 ** (n / 31); // a period byte's seconds
/** A period's byte (0 .. 31) for seconds, as the record stores it. */
export const moverStep = (secs) => Math.max(0, Math.min(31, Math.round(31 * Math.log(secs / 0.3) / Math.log(200))));
/** What a mover costs the device, in plain words: the cost model's own numbers (chains.mjs moverCycles), for the
 *  song's rate (hs) and the tuning's table (cy); washed: how many stems are in the wash. "": the mover is off. */
export function moverCost(m, washed = 0, hs = 1, cy = TUNE_DEFAULT) {
  if (!m?.shape || !m.target || !m.amount) return "";
  const { own, each } = moverCycles(m.target, cy, hs), n = `${washed} washed stem${washed > 1 ? "s" : ""}`, up = "costs nothing with the wash down; with it up, ";
  if (m.target === "level") return `${up}${own} cycles a frame.`;
  if (m.target === "pan") return `${up}${washed ? `${own + each * washed} cycles a frame (${own}, and ${each} a washed stem: ${washed})` : `${own} cycles a frame and ${each} more a washed stem`}.`;
  if (m.target === "filter") return `${up}${washed ? `${own + each * washed} cycles a frame (${own}, and a dj filter on ${n}: ${each} each)` : `${own} cycles a frame and a dj filter on each washed stem (${each} cycles each)`}. no room: that stem's filter is not moved.`;
  return `${own} cycles a frame on the ${m.target}; it moves the ${m.target} down from where its fader has it and back, never above.`;
}
function washMovers(w) {
  const mv = w?.movers ?? [], out = new Uint8Array(6);
  if (!Array.isArray(mv) || mv.length > 3) throw new Error("wash.movers: up to 3");
  mv.forEach((m, i) => {
    if (typeof m?.period !== "number" || m.period < 0.3 || m.period > 60) throw new Error("wash.movers.period: 0.3-60 s");
    out[2 * i] = opt(MOVER_SHAPES, m.shape === undefined ? "sine" : m.shape, "wash.movers.shape") | u8of(m.amount, "wash.movers.amount", 31) << 3;
    out[2 * i + 1] = opt(MOVER_TARGETS, m.target === undefined ? "level" : m.target, "wash.movers.target") | Math.round(31 * Math.log(m.period / 0.3) / Math.log(200)) << 3;
  });
  return out;
}
const washBytes = (w) => [w?.second ? 2 : w?.devices || w?.scenes ? 1 : 0, w?.ramp == null ? 0 : u8of(w.ramp, "wash.ramp", 64), w?.entry == null ? 0 : u8of(w.entry, "wash.entry", 8)];
/** part 0: the ring (7 B, at 178); part 1: the color and the space (9 B, at 479); part 2: the color's noise (byte 497).
 *  The bytes after each (185-191, 488-496, 499) are the second scene's own (wash.second), else 0. */
function washDevices(w, part) {
  if (w?.second) { const { second, ...a } = w; if (!a.devices) throw new Error("wash.second: wash.devices too"); return Uint8Array.from([...washDevices(a, part), ...washDevices({ devices: second }, part)]); }
  if (!w?.devices && !w?.scenes) return new Uint8Array(part === 2 ? 1 : part ? 9 : 7);
  const row = (d) => { const r = w.devices ? w.devices[d] : w.scenes[d]?.[0]; if (!Array.isArray(r) || r.length !== WASH_KEYS[d].length) throw new Error(`wash.devices.${d}: ${WASH_KEYS[d].length} values`); return r.map((v) => u8of(v, `wash.devices.${d}`)); };
  if (part === 2) return Uint8Array.from([row("color")[4]]);
  return Uint8Array.from(part ? [...row("color").slice(0, 4), ...row("space")] : row("ring"));
}
/** A granular set whose songs are some with a baked wash and some without (bakes: a count a song, its header's byte
 *  499 & 15): what to tell, or "". */
export const washMixNote = (bakes) => { const w = bakes.filter((n) => n > 0).length;
  return w && w < bakes.length ? `${w} of ${bakes.length} songs have a baked wash: into a song without one the wash before plays on until the lift, and that song has the live granular layer.` : ""; };
/** The function + track mode of a set as the card holds it (b: the record's first block): one of PAD_MODES, "chords"
 *  where it says the default; null: not a set record. */
export function recordPads(b) {
  const d = new DataView(b.buffer, b.byteOffset, b.byteLength);
  if (b.length < BLOCK || String.fromCharCode(...b.subarray(0, 8)) !== "SP1LSET1" || d.getUint32(508, true) !== crc32(b.subarray(0, 508))) return null;
  return PAD_MODES[b[164] - 1] || "chords";
}
/** The device reaches a baked wash only in a granular set (function + fader 2 picks the level there). What to tell
 *  when the card's set is not one: pads, its function + track mode (recordPads; undefined: no set on the card, the
 *  device's default; null: it could not be read); songs, how many songs it is about (0: this upload's). "": nothing. */
export function washReachNote(pads, songs = 0) {
  if (pads === "granular") return "";
  const whose = songs > 1 ? `${songs} songs on the card have a baked wash` : songs ? "a song on the card has a baked wash" : "this song has a baked wash";
  const fix = "to reach it, set function + track to granular on the set plate and upload the set.";
  if (pads === null) return `${whose}, and the set on the card could not be read: the device plays the wash only in a granular set. ${fix}`;
  return `${whose}, but ${pads === undefined ? "there is no set on the card (the device then plays chords on function + track)" : `the set on the card has function + track on ${pads}`}: the device will not play the wash. ${fix}`;
}
/** The pad mode of a saved set: the fx throws of 0.20.0 are punch pads. */
export const padMode = (v) => (v === "fx throws" ? "punch pads" : v);
export const ROCKER_TAPS = ["nothing", "cue"];
export const FN_BRAKES = ["off", "brake"]; // Function + rwd held (byte 172)
export const ROCKER_ARMED_TAPS = ["strum", "voicing walk", "octave", "bass walk"];
export const ROCKER_ARMED_HOLDS = ["sustain", "ratchet"];
// byte 168: the 1/16 snap grid's off points, as the share of the 1/8 before them (straight = 50 %)
export const SWINGS = ["straight", "54%", "58%", "62%", "66%"];
// bytes 169-171: 0 = a set from before them (it plays as it did: the first choice); a set packed now
// carries a choice, the second one unless the set says otherwise
export const CHORD_LAYOUTS = ["steps", "wide"]; // 169: tracks 1-4 = degrees 1 2 3 4 (pairs 5 6 7) / 1 4 5 6 (pairs 2 3 7)
export const CHORD_REPLACES = ["off", "other"]; // 170: a sounding chord cuts the "other" stem's slot
export const CHORD_FADERS = ["bend", "filter"]; // 171: fader 3 after a strike
const opt = (list, v, what) => { if (v === undefined || v === null) return 0; const i = list.indexOf(v); if (i < 0) throw new Error(`${what}: one of ${list.join(", ")}`); return i + 1; };
const enc = new TextEncoder();
const dv = (b) => new DataView(b.buffer, b.byteOffset, b.byteLength);
const optNew = (list, v, what) => opt(list, v ?? list[1], what);
const tri = (v) => (v === undefined || v === null ? 0 : v ? 1 : 2);
const pick = (list, v) => (v ? list.indexOf(v) + 1 : 0);

/** A lane record, 16 B (sprl_song.lane_record). */
export function laneRecord(l = {}) {
  const { src = "shape", rate = 2, triplet = false, depth = 0, bind = "none", slot = 0, node = 0, param = 0,
    points = [0, 85, 170, 255], morph = 255, f = [0, 0, 0] } = l;
  if (!(depth >= -8 && depth <= 8 && rate >= 0 && rate <= 7 && slot >= 0 && slot <= 4)) throw new Error("lane out of range");
  return Uint8Array.from([LANE_SRC.indexOf(src), rate | (triplet ? 8 : 0), depth & 0xff, LANE_BIND.indexOf(bind),
    slot, node, param, ...points, morph, ...f, 0]);
}

/** A saved shape, 8 B: p1-p4, morph, rate (bit 3 triplet), 0, 0. */
export const shapeRecord = (s) => Uint8Array.from([...s.points, s.morph, s.rate | (s.triplet ? 8 : 0), 0, 0]);

/** Bytes 74-91 of block 0; every key optional (absent = the device's own). */
export function settingsBytes(s = {}) {
  const b = new Uint8Array(18);
  b[0] = s.snap === "loose" ? 3 : tri(s.snap); b[1] = pick(GRIDS, s.grid); b[2] = s.late_ms || 0;
  b[3] = pick(["chords", "arpeggiator"], s.rocker_hold);
  b[4] = pick(["song", "track select", "last touched"], s.chord_source);
  b[5] = tri(s.pickup_hint);
  dv(b).setUint32(6, Math.round((s.project_bpm || 0) * 65536), true);
  b[10] = pick(["stereo", "mono"], s.capture); b[11] = s.nudge_ms || 0; b[12] = s.led_pct || 0;
  b[13] = pick(["tap", "track"], s.live_tempo); b[14] = tri(s.charge_from_host); b[15] = tri(s.master_record);
  b[16] = s.live_key ? keyByte(s.live_key) | 0x40 : 0;
  b[17] = pick(SCENE_TRANSITIONS, s.scene_transition);
  return b;
}

/** A set-list item, 16 B: song (catalog extent + uid, role swap) | scene (index) | none. */
export function setItem(i) {
  const b = new Uint8Array(16), d = dv(b);
  b[0] = ITEM_KINDS.indexOf(i.kind);
  b[1] = i.kind === "scene" ? i.scene || 0 : (i.swap || []).reduce((a, r, n) => a | (ROLES.indexOf(r) << (2 * n)), 0);
  d.setUint32(4, i.uid || 0, true); d.setUint32(8, i.start || 0, true); d.setUint32(12, i.len || 0, true);
  return b;
}

const hex = (h) => Uint8Array.from(h.match(/../g).map((x) => parseInt(x, 16)));

/** A scene, one block (sprl_song.scene_record). */
export function sceneRecord(sc) {
  const b = new Uint8Array(BLOCK), d = dv(b);
  b.set(enc.encode("SP1LSCN1"));
  sc.slots.forEach((s, n) => {
    const o = 8 + 16 * n;
    d.setUint32(o, s.uid || 0, true); d.setUint32(o + 4, s.start || 0, true); d.setUint32(o + 8, s.len || 0, true);
    b[o + 12] = s.stem ?? n;
    b[o + 13] = (s.reverse ? 1 : 0) | (s.half ? 2 : 0) | (s.keep ? 4 : 0) | (s.chain ? 8 : 0);
    b[o + 14] = s.macro || 0;
    if (s.chain) b.set(hex(s.chain), 80 + 48 * n);
  });
  const lanes = sc.lanes || [null, null, null, null];
  d.setUint32(72, Math.round((sc.bpm || 0) * 65536), true);
  b[76] = sc.lead ?? 255; b[77] = sc.loop || 0;
  b[78] = lanes.reduce((a, x, i) => a | (x ? 1 << i : 0), 0);
  lanes.forEach((x, i) => x && b.set(laneRecord(x), 272 + 16 * i));
  d.setUint32(508, crc32(b.subarray(0, 508)), true);
  return b;
}

/** The set json -> the set record. No items and no scenes: one block. */
export function setRecord(j) {
  const items = j.items || [], scenes = j.scenes || [], shapes = j.shapes || [];
  if (items.length > ITEM_MAX || scenes.length > SCENES || shapes.length > SHAPES) throw new Error("set: at most 256 items, 16 scenes, 8 shapes");
  const raw = new Uint8Array(16 * items.length);
  items.forEach((x, i) => raw.set(setItem(x), 16 * i));
  const nb = scenes.length ? SET_SCENES + scenes.length : items.length ? 1 + Math.ceil(raw.length / BLOCK) : 1;
  const out = new Uint8Array(nb * BLOCK), d = dv(out);
  out.set(enc.encode("SP1LSET1"));
  for (let i = 0; i < 4; i++) out.set(laneRecord((j.lanes || [])[i] || { src: "off" }), 8 + 16 * i);
  out[72] = j.threshold ?? 12; out[73] = j.floor || 0;
  out.set(settingsBytes(j.settings), 74);
  d.setUint16(92, items.length, true); out[94] = scenes.length;
  out[95] = Math.max(0, KEY_ROUTINGS.indexOf(j.settings?.key_routing));
  const st = j.settings || {};
  out.set([opt(PAD_MODES, padMode(st.pads), "pads"), opt(ROCKER_TAPS, st.rocker_tap, "rocker_tap"),
    opt(ROCKER_ARMED_TAPS, st.rocker_armed_tap, "rocker_armed_tap"), opt(ROCKER_ARMED_HOLDS, st.rocker_armed_hold, "rocker_armed_hold"),
    opt(SWINGS, st.swing, "swing")], 164);
  out.set([opt(GRAIN_HOLDS, st.grain_hold, "grain_hold"), opt(GRAIN_BARS, st.grain_bars, "grain_bars")], 176);
  out[172] = opt(FN_BRAKES, st.fn_brake, "fn_brake");
  out[169] = optNew(CHORD_LAYOUTS, st.chord_layout, "chord_layout");
  out[170] = optNew(CHORD_REPLACES, st.chord_replaces, "chord_replaces");
  out[171] = optNew(CHORD_FADERS, st.chord_fader3, "chord_fader3");
  out.set(grainMapBytes(st.grain_map), 192);
  out.set(washBytes(st.wash), 173); out.set(washDevices(st.wash, 0), 178); out.set(washDevices(st.wash, 1), 479);
  { const nz = washDevices(st.wash, 2); out[497] = nz[0]; out[499] = nz[1] || 0; }
  out[500] = opt(WASH_ON, st.wash?.on, "wash.on"); out.set(washMovers(st.wash), 501);
  shapes.forEach((s, i) => out.set(shapeRecord(s), 96 + 8 * i));
  d.setUint32(160, crc32(raw), true);
  d.setUint32(508, crc32(out.subarray(0, 508)), true);
  out.set(raw, BLOCK);
  scenes.forEach((s, k) => out.set(sceneRecord(s), (SET_SCENES + k) * BLOCK));
  return out;
}
