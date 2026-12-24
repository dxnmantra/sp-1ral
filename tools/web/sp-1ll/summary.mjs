// SPDX-License-Identifier: Apache-2.0
// The studio's summary plate: what the song and the set as they are now will play on the device.
//   describe(): the signal chain in words, a card a fader, then the wash and the master. No engine.
//   check(): the processor check. The device's engine (render.wasm, live.mjs) plays a short silent song packed
//     with the song's and the set's own options, the controls are played one at a time and in pairs with the
//     engine at the device's cap and with the cap lifted (sp1ll_live_set): where the two differ the device has
//     refused something, and the lifted one's cost model says what the combination reads. No cost is computed here.
//   init() / show(): the plate (index.html #summary).
import * as G from "./song.mjs";
import * as C from "./chains.mjs";
import * as SET from "./set.mjs";
import { encodeStem } from "./adpcm.mjs";
import { Live, K, BLOCK_FRAMES } from "./live.mjs";

const FRAME = 1333; // engine.h ENG_CPU_FRAME: cycles a 48 kHz frame
const LIFT = 255;   // the cap in percent for the asking runs: nothing is refused below 3399 cycles
const ROWS = 8;     // refused combinations listed (and searched for a change that admits them)

// ---- the song and the set as the device gets them ----------------------------------------------------
/** song: { opts (the packer's options before the bake: page.mjs packOptions), files: [a name a stem], bpm (as
 *  stored: the project tempo when stretched to it), wash: null | { group, amt, levels (a count) } };
 *  set: { settings (set.mjs; wash resolved, project_bpm), lanes }. */
const MODES = ["hot cues", "loop rolls", "punch pads", "granular"];
export const modeOf = (set) => { const m = SET.padMode(set.settings.pads); return MODES.includes(m) ? m : "chords"; };
const washed = (song) => (song.wash ? [0, 1, 2, 3].filter((i) => song.wash.group >> i & 1) : []);
const washPlays = (song, set) => washed(song).length > 0 && modeOf(set) === "granular";
// (a chord set has no brake whatever the setting says: function + rocker is the chords')
const brakeOn = (set) => modeOf(set) === "granular" || (set.settings.fn_brake === "brake" && modeOf(set) !== "chords");

/** The stems as the device plays them: the chain and the macro after the bake (chains.mjs stemBake). */
function slotsOf(song) {
  const o = song.opts;
  return o.roles.map((role, i) => {
    const own = o.macros?.[i], rec = own || Uint8Array.from(C.MAC_DEF[role < 4 ? role : 2]);
    const b = C.stemBake(o.chains[i] || new Uint8Array(48), rec, o.bake?.[i]);
    return { role, name: o.names[i], file: song.files[i], chain: b.chain, mac: b.mac, own, baked: b.m,
      before: C.fromRecord(o.chains[i] || new Uint8Array(48)), lofi: G.lofiList(o.lofi)[i], mono: !!(o.mono >> i & 1) };
  });
}

// ---- the signal chain in words -----------------------------------------------------------------------
const nodeName = (t) => (t === "space" ? "echo-verb" : t === "color" ? "tape color" : t);
const uniq = (list) => [...new Set(list)];
const pct = (v) => `${Math.round(v * 100)} %`;

function chainText(s) {
  const baked = s.baked ? ` (in the audio already: ${s.before.nodes.slice(0, s.baked).map((n) => nodeName(n.type)).join(", ")})` : "";
  if (C.isDefault(s.chain)) return `filter > tape color > echo-verb, all off until a macro turns one on${baked}`;
  const c = C.fromRecord(s.chain), parts = [];
  c.nodes.forEach((n, i) => {
    if (i === c.split) parts.push("|");
    if (n.type !== "empty") parts.push(`${nodeName(n.type)}${n.on ? " (on)" : ""}`);
  });
  const text = parts.map((p, i) => (!i ? p : p === "|" || parts[i - 1] === "|" ? ` ${p}` : ` > ${p}`)).join("") || "empty";
  return `${text}${parts.includes("|") ? "; after | the dirty path only" : ""}${baked}`;
}

function macroText(s) {
  const id = s.own ? s.own[0] >> 3 : 0, preset = C.MACRO_PRESETS.find((p) => p.id === id);
  const name = !s.own ? `default (${G.ROLES[s.role] || "other"})` : preset ? preset.name : "custom";
  const targets = uniq(C.macroTargets(s.mac, C.fromRecord(s.chain)).map((t) => t.label));
  return `macro ${name}: ${targets.join(", ") || "no targets"}`;
}

function sendText(s, i, set) {
  const sends = C.macroList(s.mac).filter((t) => t.kind === 1 && t.param === 1);
  const lanes = set.lanes.map((l, k) => (l.src !== "off" && l.bind === "send" && (l.slot === i || l.slot === 4) ? `lane ${k + 1}` : "")).filter(Boolean);
  const parts = [...(sends.length && modeOf(set) !== "granular" ? [`function + fader ${i + 1}: up to ${pct(Math.max(...sends.map((t) => Math.max(t.from, t.to))) / 255)}`] : []), ...lanes];
  return parts.length ? `to the echo-verb's bus, ${parts.join(", ")}` : "none";
}

function panText(s, i, song, set) {
  const p = song.opts.pan?.[i] || 0;
  const lane = set.lanes.some((l) => l.src !== "off" && l.bind === "pan" && (l.slot === i || l.slot === 4));
  return `${p ? `${pct(Math.abs(p))} ${p < 0 ? "left" : "right"}` : "center"}${lane ? ", moved by a lane" : ""}`;
}

function sourceText(s, i, song) {
  const trim = (song.opts.trims?.[i] || 0) / 4;
  return `${s.file} (${s.name}), ${["48", "24", "12"][s.lofi]} khz${s.mono ? ", mono" : ""}${trim ? `, trim ${trim > 0 ? "+" : ""}${trim} db` : ""}`;
}

const grainText = (entry, def, held) => {
  const params = uniq((entry || def).targets.map((t) => t.param)).join(", ");
  return `${entry ? "the set's" : `${def.name} (default)`}${held ? ", while held" : ""}: ${params}`;
};

/** What Function + fader n and Function + Track n do in the set's pad mode: [fader, track]. */
function functionText(i, s, song, set) {
  const mode = modeOf(set), st = set.settings, macro = s ? macroText(s) : "no stem";
  if (washPlays(song, set)) {
    return [["space: its amount", "the wash's level: at the bottom the stems, then the nearest level", "color: its amount", "ring: its amount"][i],
      i === 1 ? "tap: a bar loop; held 2 s: the lift (the stems dry again)" : `${["space", "", "color", "ring"][i]}: its other scene`];
  }
  if (mode === "granular") {
    const map = st.grain_map || [];
    return [grainText(map[i], SET.GRAIN_MAP_DEF[i]),
      i < 3 ? grainText(map[4 + i], SET.GRAIN_MAP_DEF[4 + i], true) : st.grain_hold === "leave the song" ? "the freeze" : "the hold: the songs loop from the next bar line"];
  }
  if (mode === "hot cues") return [macro, `the song jumps to hot cue ${i + 1}${song.opts.hot_cues?.[i] == null ? " (not set: the double flash)" : ""}`];
  if (mode === "loop rolls") return [macro, `a roll of ${["1/4", "1/8", "1/16", "1/32"][i]} while held`];
  if (mode === "punch pads") return [macro, s ? `the ${s.name} macro punched in while held` : "no stem"];
  return [macro, `chord ${(st.chord_layout === "steps" ? [1, 2, 3, 4] : [1, 4, 5, 6])[i]} of the song's key`];
}

function faderCard(i, s, song, set) {
  const [fader, track] = functionText(i, s, song, set);
  const inWash = s && washPlays(song, set) && song.wash.group >> i & 1;
  const rows = s ? [["source", sourceText(s, i, song)],
    ...(inWash ? [["wash", `its bake plays here in the stem's place (${pct((song.wash.amt?.[i] ?? 255) / 255)} of the stem in the wash)`]] : []),
    ["chain", chainText(s)], ["pan", panText(s, i, song, set)], ["send", sendText(s, i, set)],
    ["fader", "this slot's volume"], ["track key", "tap: cut on / off; hold: cut while held; held + rwd / fwd: half speed / reverse"]] : [["source", "no stem"]];
  return { title: `fader ${i + 1}${s ? `: ${s.name}` : ""}`, rows: [...rows, ["function + fader", fader], ["function + track", track]] };
}

function washCard(song, set, slots) {
  const mode = modeOf(set), w = set.settings.wash || {}, ws = washed(song);
  if (!ws.length) {
    return { title: "wash", rows: [mode === "granular"
      ? ["grains", "live: one granular voice on the whole mix, after the cuts and the slots' chains; a cut stem stays out of them"]
      : ["wash", "none: no baked wash in this song"]] };
  }
  const stems = ws.map((i) => `${slots[i]?.name || `stem ${i + 1}`} ${pct((song.wash.amt?.[i] ?? 255) / 255)}`).join(", ");
  return { title: "wash", rows: [
    ["baked", `${song.wash.levels} level${song.wash.levels > 1 ? "s" : ""} of each washed stem: ${stems}`],
    ["sits", "a washed stem's bake is its dry share and its wash in one track: it plays in the stem's slot, through that slot's chain, pan and send"],
    ["played", mode === "granular" ? "function + fader 2 picks the level; the washed stems move there one at a time" : `not played: this set's function + track mode is ${mode}, not granular`],
    ["ring", "on the wash only"],
    ["color, space", `${w.on === "group" ? "on the wash only" : "on the whole mix"}`], // (set byte 500)
    ["devices' sound", w.devices || w.scenes ? "the wash plate's" : "the device's own"],
    ["entry", `function + fwd held: ${w.entry ? `level ${w.entry}` : "the deepest level"}, over ${w.ramp ? `${w.ramp / 4} beat${w.ramp === 4 ? "" : "s"}` : "a beat"}`]] };
}

const laneTarget = (l) => (l.bind === "node" && l.slot === 4 ? "an effect on the master" : `${l.bind}, ${l.slot === 4 ? "all slots" : `slot ${l.slot + 1}`}`);

function masterCard(song, set, slots) {
  const mode = modeOf(set), st = set.settings, lofi = slots.some((s) => s.lofi), hs = slots.length > 0 && slots.every((s) => s.lofi);
  const lanes = set.lanes.map((l, k) => (l.src !== "off" && l.bind !== "none" ? `lane ${k + 1}: ${l.src} on ${laneTarget(l)}` : "")).filter(Boolean);
  const routed = st.key_routing && st.key_routing !== "stock" ? ` (key routing: ${st.key_routing})` : "";
  return { title: "master", rows: [
    ["mix", "the slots after their chains, and the echo-verb's send bus"],
    ...(washPlays(song, set) ? [["wash devices", (st.wash || {}).on === "group" ? "none here: ring, color and space are on the wash only" : "color and space on the whole mix; the ring on the wash only"]]
      : mode === "granular" ? [["grains", "granular on the whole mix, then what its map turns on: the band bank, the echo-verb, tape color"]] : []),
    ...(mode === "chords" ? [["chords", `function + track: the chord sound over the mix${st.chord_replaces === "off" ? "" : "; while it sounds the other stem is cut"}`]] : []),
    ...(lanes.length ? [["lanes", lanes.join("; ")]] : []),
    ["brake", brakeOn(set) ? "function + rwd held: the whole mix, braked as device tuning's brake style says (tape, crush or wash)" : mode === "chords" ? "off in a chord set: function + rocker is the chords'" : "off in this set"],
    ["tape bed", lofi ? "on (a lo-fi song): brown noise added to the finished mix, under the master volume" : "off: no lo-fi stem"],
    ...(hs ? [["rate", "every stem is lo-fi: the mix runs at 24 khz and goes to 48 khz before the master volume"]] : []),
    ["volume keys", `vol+ / vol-: the master volume, 16 steps, on the whole mix after all of the above${routed}; the same with track or function held`],
    ["limiter", `always on, after the master volume${st.master_record === true ? "; a jam's master record takes what comes out of it" : ""}`]] };
}

/** The cards: [{ title, rows: [[what, text]] }], faders 1-4, the wash, the master. */
export function describe(song, set) {
  const slots = slotsOf(song);
  return [...[0, 1, 2, 3].map((i) => faderCard(i, slots[i], song, set)), washCard(song, set, slots), masterCard(song, set, slots)];
}

// ---- the processor check: the controls a player has that can cost cycles ----------------------------------
// A move: { label, home (played before Function goes down), len (blocks until it has settled), ev: [[block, type
// (1 key, 2 fader), a, v]] }. Keys held and macros raised stay so to the end of a run.
const setup = (list, rocker, label) => ({ label, ids: list.map((n) => `t${n + 1}+${rocker}`), home: true, len: 30 * list.length + 30,
  ev: list.flatMap((n, k) => [[30 * k, 1, n, 1], [30 * k + 4, 1, K[rocker], 1], [30 * k + 8, 1, K[rocker], 0], [30 * k + 12, 1, n, 0]]) });
const faderUp = (n, label, len = 150) => ({ label, ids: [`fn+f${n + 1}`], len, ev: [[0, 2, n, 0], [4, 2, n, 600], [8, 2, n, 1023]] }); // (a macro waits for a move)
const trackHeld = (n, label) => ({ label, ids: [`fn+t${n + 1}`], len: 150, ev: [[0, 1, n, 1]] });
const rockerHeld = (k, label, len = 150) => ({ label, ids: [`fn+${k} held`], len, ev: [[0, 1, K[k], 1]] });
const rockerTap = (k, label, len) => ({ label, ids: [`fn+${k} tap`], len, ev: [[0, 1, K[k], 1], [6, 1, K[k], 0]] });

/** What Function + Track n is asked as in the set's mode (the card's words, short). */
function trackLabel(i, s, song, set) {
  const mode = modeOf(set), n = i + 1;
  if (washPlays(song, set)) return i === 1 ? "function + track 2: the bar loop" : `function + track ${n}: ${["space", "", "color", "ring"][i]}'s other scene`;
  if (mode === "granular") {
    const map = set.settings.grain_map || [];
    return i < 3 ? `function + track ${n} held: ${map[4 + i] ? "the set's" : SET.GRAIN_MAP_DEF[4 + i].name}` : "function + track 4: the hold";
  }
  if (mode === "hot cues") return `function + track ${n}: hot cue ${n}`;
  if (mode === "loop rolls") return `function + track ${n} held: a roll of ${["1/4", "1/8", "1/16", "1/32"][i]}`;
  if (mode === "punch pads") return s ? `function + track ${n} held: the ${s.name} macro punched in` : "";
  return `function + track ${n}: a chord`;
}

/** The moves of this song in this set, in the order a run plays them: every control the set's mode gives a player
 *  that the engine can refuse for its cost. Home: a Track held with either side of the rocker. Under Function: each
 *  fader, each Track key, the rocker's two sides tapped and held. A control that does nothing in the mode is left out
 *  (function + fwd held outside a wash, function + rwd held with no brake). ids: the controls a move plays, as the
 *  walk in the tests names them. */
export function moves(song, set) {
  const slots = slotsOf(song), mode = modeOf(set), tempo = Math.min(song.bpm || 120, set.settings.project_bpm || 999);
  const beat = Math.ceil(60 / tempo * 48000 / BLOCK_FRAMES), wash = washPlays(song, set);
  const others = slots.slice(1).map((_, k) => k + 1), many = others.length > 1;
  const out = [];
  for (const [rocker, what] of [["rwd", "at half speed"], ["fwd", "reversed"]]) {
    if (slots.length) out.push(setup([0], rocker, `track 1 held + ${rocker}: ${slots[0].name} ${what}`));
    if (others.length) out.push(setup(others, rocker, `track${many ? `s 2-${slots.length}` : " 2"} held + ${rocker}: the other stem${many ? "s" : ""} ${what}`));
  }
  for (let i = 0; i < 4; i++) {
    const map = set.settings.grain_map || [];
    if (wash) out.push(faderUp(i, `function + fader ${i + 1}: ${["space", "the wash's level", "color", "ring"][i]}`, i === 1 ? 350 : 150));
    else if (mode === "granular") out.push(faderUp(i, `function + fader ${i + 1}: ${map[i] ? "the set's" : SET.GRAIN_MAP_DEF[i].name}`));
    else if (slots[i]) out.push(faderUp(i, `function + fader ${i + 1}: the ${slots[i].name} macro`));
  }
  for (let i = 0; i < 4; i++) { const label = trackLabel(i, slots[i], song, set); if (label) out.push(trackHeld(i, label)); }
  if (mode === "chords") {
    out.push(rockerTap("fwd", "function + fwd: the chords' rocker, a strum", 150), rockerTap("rwd", "function + rwd: the chords' rocker, a strum", 150));
    out.push(rockerHeld("fwd", "function + fwd held: the chords' rocker, held"), rockerHeld("rwd", "function + rwd held: the chords' rocker, held"));
  } else {
    out.push(rockerTap("fwd", "function + fwd tap: the song speed a step up", beat + 100), rockerTap("rwd", "function + rwd tap: the song speed a step down", beat + 100));
    if (wash) out.push(rockerHeld("fwd", "function + fwd held: the wash's entry"));
    if (brakeOn(set)) out.push(rockerHeld("rwd", "function + rwd held: the brake", 2 * beat + 150));
  }
  return out;
}

/** A run's events in time, and its length in blocks: the home moves, then Function down and the rest under it. */
function schedule(list) {
  const ev = [];
  let t = 20;
  const put = (m) => { for (const [dt, ...e] of m.ev) ev.push([t + dt, ...e]); t += m.len; };
  list.filter((m) => m.home).forEach(put);
  const under = list.filter((m) => !m.home);
  if (under.length) { ev.push([t, 1, K.fn, 1]); t += 10; under.forEach(put); }
  return { ev: ev.sort((a, b) => a[0] - b[0]), blocks: t + 60 };
}

// ---- the probe: the song's header and layout over silence ----------------------------------------------------
/** A change to try: { label, off: [slot, node] | unwash: slot | lofi: true }. */
function changes(song, set) {
  const slots = slotsOf(song), out = [];
  slots.forEach((s, i) => C.fromRecord(s.chain).nodes.forEach((n, k) => {
    if (!C.isDefault(s.chain) && n.on && n.type !== "empty") out.push({ label: `${nodeName(n.type)} off at the start on ${s.name}`, off: [i, k] });
  }));
  if (washPlays(song, set)) for (const i of washed(song)) out.push({ label: `${slots[i].name} out of the wash`, unwash: i });
  if (slots.some((s) => !s.lofi)) out.push({ label: "every stem stored at 24 khz", lofi: true });
  return out;
}

const silence = new Map(); // an encoded silent track by its length
const silentTrack = (frames) => silence.get(frames) || silence.set(frames, encodeStem(new Int16Array(2 * frames))).get(frames);

/** The song image the engine is asked with: `frames` of silence a stem, everything else the upload's, one change made. */
export function probe(song, frames, change = {}) {
  const { bake, notes, ...o } = song.opts, slots = slotsOf(song);
  const lofi = slots.map((s) => (change.lofi ? Math.max(1, s.lofi) : s.lofi)), hs = lofi.every(Boolean) ? 1 : 0;
  const chains = slots.map((s, i) => {
    if (change.off?.[0] !== i) return s.chain;
    const c = C.fromRecord(s.chain);
    c.nodes[change.off[1]].on = false;
    return G.chainRecord(c);
  });
  const pcm = slots.map((s) => {
    const x = new Int16Array(2 * frames);
    if (!s.mono) for (let k = 1; k < 64; k += 2) x[k] = 16384; // a stereo stem must not pack as a mono one: a mono stem costs less
    return x;
  });
  const group = (song.wash?.group || 0) & ~(change.unwash === undefined ? 0 : 1 << change.unwash) & (1 << slots.length) - 1;
  const n = [0, 1, 2, 3].filter((i) => group >> i & 1).length;
  const wash = n ? { group, amt: song.wash.amt, shift: hs, tracks: Array(n * song.wash.levels).fill(silentTrack(frames >> hs)) } : undefined;
  return G.packSong(pcm, { ...o, bpm: song.bpm, chains, macros: slots.map((s) => (s.own || s.baked ? s.mac : null)), lofi, wash });
}

// ---- the processor check ----------------------------------------------------------------------------------
/** `list` played on `live`: { peak (the most the engine's model reads, cycles a frame), nacks }. */
export function ask(live, list) {
  const { ev, blocks } = schedule(list);
  if (live.begin(0)) throw new Error("the engine does not take the song");
  let peak = 0, i = 0;
  for (let b = 0; b < blocks; b++) {
    for (; i < ev.length && ev[i][0] === b; i++) { if (ev[i][1] === 1) live.key(ev[i][2], ev[i][3]); else live.fader(ev[i][2], ev[i][3]); }
    live.step();
    peak = Math.max(peak, live.stat().model);
  }
  return { peak, nacks: live.stat().nacks };
}

/** The same moves on the engine at the device's cap and on one with the cap lifted: { reads (the lifted one's
 *  peak), refused (the device nacked where the lifted one did not, or ended up playing less) }. The engine at
 *  its cap is asked, not the lifted reading compared with the cap: what the device refuses is its admission's
 *  call (the cap, the card's read rate, a free voice), and the reading alone does not say which. */
function plays(pair, list) {
  const free = ask(pair.lifted, list), dev = ask(pair.device, list);
  return { reads: free.peak, refused: dev.nacks > free.nacks || dev.peak < free.peak };
}

/** The change that admits a refused combination while giving up the least, else the one that reads lowest:
 *  { label, reads, fits }, or null with no change to try. */
function cheapest(tries) {
  const fits = tries.filter((t) => !t.refused).sort((a, b) => b.reads - a.reads)[0];
  const best = fits || tries.slice().sort((a, b) => a.reads - b.reads)[0];
  return best ? { label: best.label, reads: best.reads, fits: !!fits } : null;
}

/** mod: render.wasm compiled; tune: the tuning record's bytes or null; pause(): awaited between runs.
 *  -> { cap (the device's, cycles a frame), rest (the model at rest), refused: [{ labels, reads, fix }] (every single
 *  control, then pairs whose two controls are each admitted alone), more (refused pairs not listed), all
 *  (everything at once, the cap lifted), runs }. */
export async function check(mod, song, set, tune = null, pause = async () => {}) {
  const list = moves(song, set), block = SET.setRecord({ settings: set.settings, lanes: set.lanes }).slice(0, 512);
  const frames = 2 * (schedule(list).blocks + 60) * BLOCK_FRAMES; // (twice: a song a step faster reads more of it)
  let runs = 0;
  const engine = (image, lift) => { const l = new Live(mod, image, tune); l.set = block; l.pct = lift; return l; };
  const pairOf = (change) => { const image = probe(song, frames, change); return { device: engine(image, 0), lifted: engine(image, LIFT) }; };
  const played = async (pair, ms) => { await pause(); runs += 2; return plays(pair, ms); };

  const now = pairOf({});
  if (now.device.begin(0)) throw new Error("the engine does not take the song");
  const cap = now.device.stat().cap;
  const rest = await played(now, []), alone = [], over = [];
  for (const m of list) alone.push(await played(now, [m]));
  if (rest.refused) over.push({ ms: [], labels: ["at rest: the stems and what their chains have on"], reads: rest.reads });
  else list.forEach((m, i) => { if (alone[i].refused) over.push({ ms: [m], labels: [m.label], reads: alone[i].reads }); });
  for (let i = 0; i < list.length; i++) for (let j = i + 1; j < list.length; j++) {
    if (rest.refused || alone[i].refused || alone[j].refused) continue;
    const both = await played(now, [list[i], list[j]]);
    if (both.refused) over.push({ ms: [list[i], list[j]], labels: [list[i].label, list[j].label], reads: both.reads });
  }
  await pause();
  const all = ask(now.lifted, list).peak;

  const tried = changes(song, set).map((c) => ({ ...c, pair: null }));
  const refused = [];
  const singles = over.filter((r) => r.ms.length < 2).length; // every single control is listed, then pairs up to ROWS rows
  for (const r of over.slice(0, Math.max(ROWS, singles))) {
    const tries = [];
    for (const c of tried) { c.pair ||= pairOf(c); tries.push({ label: c.label, ...await played(c.pair, r.ms) }); }
    refused.push({ labels: r.labels, reads: r.reads, fix: cheapest(tries) });
  }
  return { cap, rest: rest.reads, refused, more: over.length - refused.length, all, runs: runs + 1 };
}

// ---- the plate ---------------------------------------------------------------------------------------------
const $ = (id) => document.getElementById(id);
const el = (tag, cls, parent, text) => { const e = document.createElement(tag); if (cls) e.className = cls; if (text) e.textContent = text; parent?.append(e); return e; };
const num = (v) => v.toLocaleString("en-US");

let ctx = null, timer = 0, wasm = null;
/** gen: the newest run; done: the checks finished; result: the last check's (null while one runs); error; asked: the
 *  changes told (show); at: the count of them the last finished check had seen (at === asked: it is the page's now). */
const sm = { gen: 0, done: 0, result: null, error: "", asked: 0, at: -1 };
export const state = () => sm;

function drawCards(cards) {
  $("sum-chain").replaceChildren(...cards.map((c) => {
    const li = el("li"), box = el("div", "", li), dl = (el("h3", "sub", box, c.title), el("dl", "", box));
    box.style.flex = "1 1 100%"; box.style.minWidth = "0"; // (a card's one column, as the page's own flex rows are sized)
    for (const [k, v] of c.rows) { el("dt", "", dl, k); const dd = el("dd", "", dl, v); if (k === "source") dd.dataset.case = ""; } // (a file's name as it is)
    return li;
  }));
}

const fixText = (f) => (!f ? "no single change to try." : f.fits ? `admitted with ${f.label} (then ${num(f.reads)}).`
  : `no single change admits it; the lowest is ${f.label} (${num(f.reads)}).`);

function drawCheck(r) {
  const n = r.refused.length + r.more;
  $("sum-cpu").textContent = `the model at rest: ${num(r.rest)} of ${num(r.cap)} cycles a frame (the cap; a frame has ${num(FRAME)}). `
    + `${n ? `${n} combination${n > 1 ? "s" : ""} a player can reach ${n > 1 ? "are" : "is"} refused (the double flash), listed below` : "no single control and no pair of them is refused"}. `
    + `everything at once, the cap lifted: ${num(r.all)}.`;
  $("sum-refused").replaceChildren(...r.refused.map((x) => el("li", "", null, `${x.labels.join(" + ")}: refused. with the cap lifted the model reads ${num(x.reads)} of ${num(r.cap)}. ${fixText(x.fix)}`)),
    ...(r.more ? [el("li", "muted", null, `and ${r.more} more pair${r.more > 1 ? "s" : ""}.`)] : []));
}

async function run() {
  const gen = ++sm.gen, asked = sm.asked;
  sm.result = null; sm.error = "";
  if (!ctx.ready()) { $("sum-chain").replaceChildren(); $("sum-refused").replaceChildren(); $("sum-cpu").textContent = "load stems first."; return; }
  try {
    const song = ctx.song(), set = ctx.set();
    drawCards(describe(song, set));
    $("sum-cpu").textContent = "asking the engine…";
    wasm ||= fetch(new URL("./render.wasm", import.meta.url)).then((r) => r.arrayBuffer()).then((b) => WebAssembly.compile(b));
    const stale = new Error("stale");
    const r = await check(await wasm, song, set, ctx.tune(), async () => { await new Promise((res) => setTimeout(res)); if (gen !== sm.gen) throw stale; });
    sm.result = r; sm.done++; sm.at = asked;
    drawCheck(r);
  } catch (e) {
    if (gen !== sm.gen) return; // a newer request runs
    sm.error = e.message; sm.done++; sm.at = asked;
    $("sum-refused").replaceChildren();
    $("sum-cpu").textContent = `no check: ${e.message}`.toLowerCase();
  }
}

/** Something the summary reads has changed: drawn again shortly. */
export function show() {
  if (!ctx) return;
  sm.asked++;
  clearTimeout(timer);
  timer = setTimeout(run, 300);
}

/** c: { ready(), song() -> describe()'s song, set() -> its set, tune() -> the tuning record's bytes } */
export function init(c) { ctx = c; show(); }
