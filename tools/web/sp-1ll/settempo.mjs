// SPDX-License-Identifier: Apache-2.0
// sp-1ll set tempo: one tempo for the set, each song counted at a musical ratio of it and stored stretched
// (key kept) by the difference; and the key check between neighbors of the set list, with the smallest baked
// pitch shift that fits. Pure functions first (node tests call them), the studio's plate and rows after.
import { keyName, T_BPMHAND, T_KEYHAND, T_STRETCH, F_NOGRID, F_JAM, parseSongHeader } from "./song.mjs";

// ---- tempo ---------------------------------------------------------------------------------------
/** A song's beats to the set's: 2:1 = the song runs two beats to one of the set. The first three are tried by
 *  "auto"; the others are picked by hand. */
export const RATIOS = [[1, "1:1"], [2, "2:1"], [0.5, "1:2"], [1.5, "3:2"], [2 / 3, "2:3"], [4 / 3, "4:3"], [0.75, "3:4"]];
const AUTO = 3;
export const STRETCH_MIN = 0.5, STRETCH_MAX = 2; // the stretcher's range (output length / input length)

/** The speed change, in percent, that brings a song of `own` bpm to `ratio` of the set tempo. */
export const stretchPct = (own, set, ratio) => (set * ratio / own - 1) * 100;
export const fmtPct = (p) => `${p >= 0 ? "+" : "−"}${Math.abs(p).toFixed(1)} %`;

/** Every ratio for a song: { ratio, name, pct }. */
export const candidates = (own, set) => RATIOS.map(([ratio, name]) => ({ ratio, name, pct: stretchPct(own, set, ratio) }));

/** The ratio "auto" stands for: the least stretch of 1:1, 2:1, 1:2. */
export const autoRatio = (own, set) => candidates(own, set).slice(0, AUTO).reduce((a, b) => (Math.abs(b.pct) < Math.abs(a.pct) ? b : a)).ratio;

/** A pre-stretched song's header says which ratio it was counted at: the place in RATIOS, in bits 5-7 of its tempo
 *  flags (0, and every song packed before: 1:1). The device does not read them. */
export const ratioFlags = (ratio) => Math.max(0, RATIOS.findIndex(([r]) => r === ratio)) << 5;
/** The ratio a stored song was counted at; 0 when it is not pre-stretched. */
export const storedRatio = (tflags) => (tflags & T_STRETCH ? RATIOS[tflags >> 5]?.[0] ?? 1 : 0);
/** The tempo a pre-stretched song had before, from its header's tempo before the stretch (the counted one). */
export const ownTempo = (h) => h.orig_bpm * (storedRatio(h.tflags) || 1);

/** The ratio a song is counted at: its own choice, else auto. */
export const ratioOf = (own, set, choice) => (RATIOS.some(([r]) => r === choice) ? choice : autoRatio(own, set));

/** Split the difference: the set tempo whose worst stretch over the songs is the least, each at the ratio it is
 *  counted at there. songs: [{ bpm, ratio (a choice, or none: auto) }]. Of tempos as good (an octave apart, with
 *  every song on auto), the one nearest the songs at their ratios. -> bpm, 0 with no song. */
export function splitTempo(songs, min = 30, max = 300) {
  const list = songs.filter((s) => s.bpm > 0);
  if (!list.length) return 0;
  const chosen = (s) => (RATIOS.some(([r]) => r === s.ratio) ? s.ratio : 1);
  const center = Math.exp(list.reduce((a, s) => a + Math.log(s.bpm / chosen(s)), 0) / list.length);
  const worst = (set) => Math.max(...list.map((s) => Math.abs(Math.log(set * ratioOf(s.bpm, set, s.ratio) / s.bpm))));
  const far = (set) => Math.abs(Math.log(set / center));
  // a plain scan in 0.01 bpm steps over the tempos a set can have: the dips of the worst stretch, and of those as
  // deep as the deepest (within what a step changes at the slowest tempo) the one nearest the songs
  const steps = Array.from({ length: (max - min) * 100 + 1 }, (_, i) => min + i / 100), w = steps.map(worst), least = Math.min(...w);
  const dips = steps.filter((_, i) => w[i] <= least + 4e-4 && w[i] <= (w[i - 1] ?? Infinity) && w[i] <= (w[i + 1] ?? Infinity));
  return +dips.reduce((a, b) => (far(b) < far(a) ? b : a)).toFixed(2);
}

// ---- key -----------------------------------------------------------------------------------------
const tonic = (key) => key & 15, minor = (key) => !!(key & 0x80);
/** A key byte (song.mjs keyByte) moved by semitones. */
export const transpose = (key, semis) => (key & 0x80) | (((tonic(key) + semis) % 12 + 12) % 12);
export const keyLabel = (key) => keyName(key).replace(/m$/, " minor").replace(/^([a-g]#?)$/, "$1 major");

/** Two keys that mix: the same, a fifth apart (same mode), or relative major / minor. */
export function compatible(a, b) {
  const d = ((tonic(b) - tonic(a)) % 12 + 12) % 12;
  if (minor(a) === minor(b)) return d === 0 || d === 5 || d === 7;
  return d === (minor(a) ? 3 : 9); // a minor's relative major is 3 semitones up
}

export const SHIFTS = [0, 1, -1, 2, -2, 3, -3, 4, -4, 5, -5, 6, -6]; // smallest first, up before down

/** The smallest shift (semitones) that makes `key` fit every neighbor; null when none does. */
export const keyShift = (key, neighbors) => SHIFTS.find((n) => neighbors.every((k) => compatible(k, transpose(key, n)))) ?? null;

/** A note track (song.mjs noteEntry bytes) moved by semitones: its pitch classes are absolute. */
export const transposeNotes = (track, semis) => track && track.map((x) => ((x & 15) === 15 ? x : (x & 0xF0) | (((x & 15) + semis) % 12 + 12) % 12));

// ---- the bake ------------------------------------------------------------------------------------
const TAPS = 32, PHASES = 512;
let sincTable = null;
/** Windowed-sinc rows, a row a fractional position (PHASES + 1 of them), TAPS wide, cut at `cutoff` of Nyquist. */
function sincRows(cutoff) {
  const t = new Float32Array((PHASES + 1) * TAPS);
  for (let p = 0; p <= PHASES; p++) {
    let sum = 0;
    for (let k = 0; k < TAPS; k++) {
      const x = k - TAPS / 2 + 1 - p / PHASES, w = 0.5 + 0.5 * Math.cos(Math.PI * x / (TAPS / 2));
      const v = (x === 0 ? 1 : Math.sin(Math.PI * cutoff * x) / (Math.PI * cutoff * x)) * w;
      t[p * TAPS + k] = v; sum += v;
    }
    for (let k = 0; k < TAPS; k++) t[p * TAPS + k] /= sum;
  }
  return t;
}
/** x read at `step` input frames an output frame (its pitch times step), outLen frames. */
export function resample(x, step, outLen) {
  const cutoff = Math.min(1, 1 / step) * 0.96;
  if (sincTable?.cutoff !== cutoff) sincTable = { cutoff, rows: sincRows(cutoff) };
  const rows = sincTable.rows, out = new Float32Array(outLen), n = x.length;
  for (let i = 0; i < outLen; i++) {
    const pos = i * step, i0 = Math.floor(pos), f = (pos - i0) * PHASES, p = Math.floor(f), g = f - p;
    const a = p * TAPS, b = a + TAPS, base = i0 - TAPS / 2 + 1;
    let s = 0;
    for (let k = 0; k < TAPS; k++) {
      const j = base + k;
      if (j >= 0 && j < n) s += x[j] * (rows[a + k] + g * (rows[b + k] - rows[a + k]));
    }
    out[i] = s;
  }
  return out;
}

/** What a stretcher that cannot shift is asked for, and how its output is read, to get `alpha` and `semis` together. */
export function shiftPlan(alpha, semis) {
  const step = 2 ** (semis / 12);
  return { alpha: alpha * step, step };
}
/** The stretch and the pitch shift of one stem: `stretch` (stretch.mjs) to alpha's length, its pitch moved by semis. */
export function bake(stretch, channels, alpha, semis, mode, progress) {
  const { alpha: longer, step } = shiftPlan(alpha, semis), out = stretch(channels, longer, mode, progress);
  return step === 1 ? out : out.map((c) => resample(c, step, Math.round(channels[0].length * alpha)));
}
/** Whether a song can be baked: the stretcher's range holds the stretch and the shift together. */
export const inRange = (alpha, semis) => { const a = shiftPlan(alpha, semis).alpha; return a >= STRETCH_MIN && a <= STRETCH_MAX; };
/** Whether a song of `own` bpm can be baked at `ratio` of the set tempo with a shift. */
export const reaches = (own, set, ratio, semis) => inRange(own / (set * ratio), semis);
/** What to do about a song that cannot. */
export const tooFar = (name, semis) => `${name} cannot be stretched this far: pick another ratio${semis ? " or a smaller shift" : ""}.`;

// ---- the studio: the song's ratio and shift, the set tempo plate ----------------------------------------
// The plan is kept with the set (set.plan, by song title; never uploaded): { bpm, key (by hand), ratio, shift }.
// A song's plan is used when its stems are uploaded, and dropped then: the stored song carries it from there.
let H = null; // page.mjs's hooks (init)
const headers = new Map(); // uid -> the song's header, as read from the card
/** A card song's header as read with the catalog (read()), or undefined. */
export const header = (uid) => headers.get(uid);
const $ = (id) => document.getElementById(id);
const el = (tag, props = {}) => Object.assign(document.createElement(tag), props);
const signed = (n) => `${n > 0 ? "+" : n < 0 ? "−" : ""}${Math.abs(n)}`;

const plans = () => (H.set().plan ||= {});
export const planned = (title) => plans()[title] || {};
function plan(title, change) {
  const p = { ...planned(title), ...change };
  for (const k of Object.keys(p)) if (p[k] === undefined || p[k] === "" || (k === "shift" && !p[k])) delete p[k];
  if (Object.keys(p).length) plans()[title] = p; else delete plans()[title];
  H.save(); H.replan(); H.changed();
}

let lent = {}; // what a plan last put into the song panel by hand: { bpm, key }
/** The song panel's by-hand tempo and key under a song's plan. hand: { bpm (0: detected), key ("auto" or a key byte's
 *  string) } as the panel has them. What the plan of the song before put there goes with that song (unless changed by
 *  hand since); what this plan has by hand goes in where the panel has nothing by hand. -> { bpm, key } */
export function byHand(plan, hand) {
  let { bpm, key } = hand;
  if (lent.bpm && bpm === lent.bpm) bpm = 0;
  if (lent.key !== undefined && key === String(lent.key)) key = "auto";
  lent = {};
  if (plan.bpm && !bpm) bpm = lent.bpm = plan.bpm;
  if (plan.key !== undefined && key === "auto") key = String(lent.key = plan.key);
  return { bpm, key };
}

/** The loaded song's ratio and shift as the upload bakes them (1 and 0 for a song stored as it is). */
export function ratio() { const s = H?.loaded(); return s?.stretched ? ratioOf(s.bpm, H.project(), planned(s.title).ratio ?? kept(s.title)) : 1; }
/** The ratio a card's song is stored at for this set tempo; 0: not stretched to it (its header unread: not known). */
const keptBy = (e) => { const h = headers.get(e.uid); return h && Math.abs(e.bpm - H.project()) < 0.005 ? storedRatio(h.tflags) : 0; };
/** The same for the card's song of a title (the last uploaded); 0 with none. */
function kept(title) { const e = H.songs().findLast((x) => x.title === title); return e ? keptBy(e) : 0; }
export function shift() { const s = H?.loaded(); return s?.stretched ? planned(s.title).shift || 0 : 0; }

/** Why the loaded song cannot be uploaded as planned ("": it can): the stretch and the shift are beyond the stretcher. */
export function blocked() {
  const s = H?.loaded();
  return s?.stretched && s.bpm > 0 && !reaches(s.bpm, H.project(), ratio(), shift()) ? tooFar(s.title || "the song", shift()) : "";
}

/** A select's choices: opts [{ value, text, note (beside it in the lit menu, panel.mjs), disabled }], `value` chosen. */
function fill(select, opts, value) {
  select.replaceChildren(...opts.map((o) => {
    const x = new Option(o.text, o.value);
    if (o.note) x.dataset.note = o.note;
    x.disabled = !!o.disabled;
    return x;
  }));
  select.value = String(value);
}
/** A select drawn as a lit menu. */
function menu(label, opts, value, on) {
  const s = el("select", { ariaLabel: label });
  s.dataset.menu = "";
  fill(s, opts, value);
  s.onchange = () => on(s.value);
  return s;
}
const ratioName = (ratio) => RATIOS.find(([r]) => r === ratio)[1];
/** A song's ratios; the first is what it has with none chosen: the one it is stored at (`stored`, 0: none), else auto. */
const ratioOpts = (own, set, semis, stored) => [
  { value: "", text: `${stored ? "as stored" : "auto"}: ${ratioName(stored || autoRatio(own, set))}`, note: fmtPct(stretchPct(own, set, stored || autoRatio(own, set))) },
  ...candidates(own, set).map((c) => ({ value: c.ratio, text: c.name, note: fmtPct(c.pct), disabled: !reaches(own, set, c.ratio, semis) }))];
const shiftOpts = (key, own, set, ratio) => SHIFTS.toSorted((a, b) => a - b).map((n) => ({ value: n, text: n ? `${signed(n)} st` : "no shift",
  note: key === null ? "" : keyLabel(transpose(key, n)), disabled: !reaches(own, set, ratio, n) }));
const keyOpts = (stored) => [{ value: "", text: `as stored: ${keyLabel(stored)}` },
  ...[0, 0x80].flatMap((mode) => Array.from({ length: 12 }, (_, t) => ({ value: t | mode, text: keyLabel(t | mode) })))];
/** A shift on top of the one chosen, as the menu has it (-6 .. 6). */
const shiftSum = (a, b) => ((a + b + 18) % 12 + 12) % 12 - 6;

/** The set list's songs as the plan sees them, in order. */
function rows() {
  const set = H.project();
  return H.set().items.filter((it) => it.kind === "song").map((it) => {
    const e = H.songs().find((x) => x.uid === it.uid);
    if (!e) return null;
    const h = headers.get(e.uid), p = planned(e.title), grid = !(e.flags & F_NOGRID);
    const stored = keptBy(e), own = p.bpm || (h && storedRatio(h.tflags) ? ownTempo(h) : e.bpm), key = p.key ?? e.key;
    const r = grid && set > 0 && own > 0 ? ratioOf(own, set, p.ratio ?? stored) : 1;
    return { e, p, grid, own, key, ratio: r, stored, sounding: transpose(key, p.shift || 0),
      bpmSrc: p.bpm ? "by hand" : !h ? "stored" : h.tflags & T_BPMHAND ? "by hand" : "detected",
      keySrc: p.key !== undefined ? "by hand" : !h ? "stored" : h.tflags & T_KEYHAND ? "by hand" : "detected",
      baked: stored === r && !p.bpm && !p.shift,
      far: grid && set > 0 && own > 0 && !reaches(own, set, r, p.shift || 0) };
  }).filter(Boolean);
}

/** The first of the neighbors (rows) that `key` clashes with, and the shift that fits them all (failing that, that one). */
function clash(key, neighbors) {
  const near = neighbors.filter(Boolean), bad = near.find((x) => !compatible(x.sounding, key));
  return bad ? { with: bad, shift: keyShift(key, near.map((x) => x.sounding)) ?? keyShift(key, [bad.sounding]) } : null;
}

function songRow(x, i, list) {
  const set = H.project(), t = x.e.title, li = el("li", { className: "row" }), name = el("span", { textContent: t || "untitled" });
  name.dataset.case = "";
  li.append(name);
  if (x.grid) {
    const bpm = el("input", { type: "number", min: 30, max: 300, step: 0.01, value: x.own.toFixed(2), ariaLabel: `tempo of ${t}` });
    bpm.onchange = () => plan(t, { bpm: +bpm.value >= 30 && +bpm.value <= 300 ? Math.round(+bpm.value * 100) / 100 : undefined });
    const lcd = el("span", { className: "lcd" });
    lcd.append(bpm, el("em", { textContent: "bpm" }));
    li.append(lcd);
    if (set > 0) li.append(menu(`ratio of ${t}`, ratioOpts(x.own, set, x.p.shift || 0, x.stored), x.p.ratio ?? "", (v) => plan(t, { ratio: v === "" ? undefined : +v })),
      menu(`shift of ${t}`, shiftOpts(x.key, x.own, set, x.ratio), x.p.shift || 0, (v) => plan(t, { shift: +v })));
  }
  li.append(menu(`key of ${t}`, keyOpts(x.e.key), x.p.key ?? "", (v) => plan(t, { key: v === "" ? undefined : +v })));
  const c = clash(x.sounding, [list[i - 1], list[i + 1]]), tempo = !x.grid ? "no grid: plays at its own tempo"
    : `tempo ${x.bpmSrc}${set > 0 ? `, ${ratioName(x.ratio)} ${fmtPct(stretchPct(x.own, set, x.ratio))}` : ""}`;
  const state = !x.grid || !(set > 0) ? "" : x.baked ? " · stored this way" : x.far ? ` · ${tooFar("it", x.p.shift)}` : " · to store it this way, drop its stems again and upload";
  li.append(el("span", { className: "muted", textContent: `${tempo} · key ${x.keySrc}: ${keyLabel(x.sounding)}${state}` }));
  if (list.some((y) => y.e.title === t && y.e.uid !== x.e.uid)) li.append(el("span", { className: "muted", textContent:
    "another song of this title is in the set: the two share what is set here, and an upload takes the place of both." }));
  if (c && c.with === list[i - 1]) li.append(el("span", { className: "muted", textContent: // (said once, under the later song)
    `key clash with ${c.with.e.title || "untitled"} (${keyLabel(c.with.sounding)}) before it.${x.grid && set > 0 ? ` shift ${signed(shiftSum(x.p.shift || 0, c.shift))} st (${keyLabel(transpose(x.sounding, c.shift))}) fits.` : ""}` }));
  return li;
}

/** The loaded song among the set's: in its own row's place when the set has its title, else after the last. */
function loadedClash(s, list) {
  if (s.key === null) return null;
  const i = list.findIndex((x) => x.e.title === s.title);
  return clash(transpose(s.key, shift()), i < 0 ? [list.at(-1)] : [list[i - 1], list[i + 1]]);
}

/** Draw the song's ratio and shift (the song panel) and the set tempo plate. */
export function show() {
  if (!H) return;
  const s = H.loaded(), set = H.project(), list = rows(), p = planned(s.title);
  if (s.stretched) {
    fill($("ratio"), ratioOpts(s.bpm, set, p.shift || 0, kept(s.title)), p.ratio ?? "");
    fill($("shift"), shiftOpts(s.key, s.bpm, set, ratio()), p.shift || 0);
    const c = loadedClash(s, list), far = blocked();
    $("shift-note").classList.toggle("error", !!far);
    $("shift-note").textContent = far || (!c ? "" : `key clash with ${c.with.e.title || "untitled"} (${keyLabel(c.with.sounding)}) in the set: shift ${signed(shiftSum(shift(), c.shift))} st (${keyLabel(transpose(s.key, shift() + c.shift))}) fits.`);
  }
  $("st-bpm").value = set || "";
  $("st-songs").replaceChildren(...list.map(songRow));
  const far = list.filter((x) => x.far), stretches = list.filter((x) => x.grid && set > 0).map((x) => Math.abs(stretchPct(x.own, set, x.ratio)));
  $("st-status").textContent = !list.length ? "add songs to the set list to plan its tempo."
    : !(set > 0) ? "no set tempo: every song plays at the lead song's tempo, and its pitch follows."
      : far.length ? far.map((x) => tooFar(x.e.title || "untitled", x.p.shift)).join(" ")
        : stretches.length ? `the most a song is stretched: ${Math.max(...stretches).toFixed(1)} %.` : "";
  $("st-status").classList.toggle("error", set > 0 && far.length > 0);
}

/** The song headers the plan reads its tempos from (the tempo before the stretch, what was set by hand). */
export async function read() {
  for (const e of H.songs()) {
    if (headers.has(e.uid) || e.flags & F_JAM) continue;
    try { headers.set(e.uid, parseSongHeader(await H.read(e.start))); } catch { /* not a song header: the catalog's values stand */ }
  }
  show();
}

/** A song went to the card (e: its catalog entry): its plan is in its header now, and where the set list has a song
 *  of its title, it has this upload from here on. */
export function uploaded(e) {
  const old = new Set(H.songs().filter((x) => x.title === e.title).map((x) => x.uid));
  for (const it of H.set().items) if (it.kind === "song" && old.has(it.uid)) it.uid = e.uid;
  delete plans()[e.title];
  H.save();
}

function split() {
  const s = H.loaded(), counted = rows().filter((x) => x.grid), list = counted.map((x) => ({ bpm: x.own, ratio: x.p.ratio ?? x.stored }));
  if (s.bpm > 0 && !counted.some((x) => x.e.title === s.title)) list.push({ bpm: s.bpm, ratio: planned(s.title).ratio ?? kept(s.title) });
  const bpm = splitTempo(list);
  if (!bpm) return;
  // a ratio a song has from the card stays its ratio at the new tempo: it goes into the plan
  for (const x of counted) if (x.p.ratio === undefined && x.stored && x.stored !== autoRatio(x.own, bpm)) (plans()[x.e.title] ||= {}).ratio = x.stored;
  H.save();
  H.setProject(bpm);
}

/** hooks: set() (the studio's set), save(), songs() (the card's catalog songs), read(start) (a song's first block),
 *  project() / setProject(bpm), loaded() ({ title, bpm, key (byte or null), stretched }), changed() (redraw the page),
 *  replan() (the loaded song's plan may be another: its title or the plan changed). */
export function init(hooks) {
  H = hooks;
  $("ratio").onchange = () => plan(H.loaded().title, { ratio: $("ratio").value === "" ? undefined : +$("ratio").value });
  $("shift").onchange = () => plan(H.loaded().title, { shift: +$("shift").value });
  $("st-bpm").onchange = () => H.setProject(+$("st-bpm").value || 0);
  $("st-split").onclick = split;
  $("title").addEventListener("change", () => { H.replan(); H.changed(); });
  show();
}
