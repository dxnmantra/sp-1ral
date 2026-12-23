// SPDX-License-Identifier: Apache-2.0
// sp-1ll page glue: stems -> 48 kHz PCM, detection + overrides, pack in the worker, upload and the
// library over ../sprl.js (window.SPRL, loaded first). Formats and flows: song.mjs.
import * as G from "./song.mjs";
import * as T from "./tune.mjs";
import { tunePanel } from "./tunepanel.mjs";
import * as C from "./chains.mjs";
import * as N from "./notes.mjs";
import * as SET from "./set.mjs";
import * as J from "./jam.mjs";
import * as X from "./jamedit.mjs";
import * as SP from "./split.mjs";
import * as B from "./batch.mjs";
import * as RK from "./rack.mjs";
import * as ME from "./macedit.mjs";
import * as PV from "./preview.mjs";
import * as WA from "./wash.mjs";
import * as WP from "./washpanel.mjs";
import * as SM from "./summary.mjs";
import * as ST from "./settempo.mjs";
import * as SPD from "./speeds.mjs";
import { hardware } from "./panel.mjs";

const S = globalThis.SPRL;
const $ = (id) => document.getElementById(id);
const RATE = G.RATE;
const fmtMiB = (b) => (b / 1048576).toFixed(1) + " mib";
const fmtTime = (s) => `${Math.floor(s / 60)}:${String(Math.round(s % 60)).padStart(2, "0")}`;
const say = (id, msg, error = false) => { const el = $(id); el.textContent = msg; el.classList.toggle("error", error); };

// ---- settings and chain presets (IndexedDB "sp-1ll": stores "settings", "chains" by name) --------
function db() {
  return new Promise((res, rej) => {
    const r = indexedDB.open("sp-1ll", 2);
    r.onupgradeneeded = () => { for (const n of ["settings", "chains"]) if (!r.result.objectStoreNames.contains(n)) r.result.createObjectStore(n); };
    r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error);
  });
}
/** get (value undefined), put, or delete (value null) in a store; "chains" with no key: every preset. */
async function idb(store, key, value) {
  const d = await db(), tx = d.transaction(store, value === undefined ? "readonly" : "readwrite"), o = tx.objectStore(store);
  const r = key === undefined ? o.getAll() : value === undefined ? o.get(key) : value === null ? o.delete(key) : o.put(value, key);
  return new Promise((res, rej) => { r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
}
const setting = (key, value) => idb("settings", key, value);
// A small setting a reload right after the change must not lose (a typed tempo, lo-fi, bits): the store's write is
// not done when it returns, so the value is kept in localStorage too (a write that is done when it returns) and is
// read from there first.
const quick = (key) => `sp1ll-${key}`;
function keepQuick(key, value) {
  try { localStorage.setItem(quick(key), JSON.stringify(value)); } catch { /* no storage: the store's write is all there is */ }
  return setting(key, value).catch(() => {});
}
async function keptQuick(key) {
  try { const s = localStorage.getItem(quick(key)); if (s !== null) return JSON.parse(s); } catch { /* not ours: the store's */ }
  return setting(key);
}

// ---- worker ------------------------------------------------------------------------------------
const worker = new Worker(new URL("./worker.mjs", import.meta.url), { type: "module" });
const calls = new Map();
let callId = 0;
worker.onmessage = ({ data: m }) => {
  const c = calls.get(m.id);
  if (!c) return;
  if (m.progress !== undefined) return c.progress?.(m.progress);
  calls.delete(m.id);
  if (m.error) c.rej(new Error(m.error)); else c.res(m);
};
const work = (msg, transfer = [], progress) => new Promise((res, rej) => {
  const id = ++callId;
  calls.set(id, { res, rej, progress });
  worker.postMessage({ ...msg, id }, transfer);
});

// ---- state -------------------------------------------------------------------------------------
const st = {
  stems: [],            // { name, buf (AudioBuffer, 48 kHz), role, trim (dB), chain (48 B record), an (pyin) }
  det: null,            // detection result
  bpm: 0, bpmHand: false, downbeat: 0, dbHand: false, bpb: 4, key: "auto", match: true,
  link: null, transport: null, lib: null, busy: false, taps: [],
  tune: false,          // the installer reaches the tuning record (proto 5)
  speeds: SPD.plan(null), speedPlans: {}, // the loaded song's baked speeds (speeds.mjs plan), and every song's by its stems (speedsKey)
  project: 0, stretch: "original", // the project tempo (studio setting), this song stored original / pre-stretched
  chord: 0, cp: new Uint8Array(15), // chord sound type (the header has no "none": 0 = pad), its params
  ntMode: "pitched", presets: [],
  queue: [],             // the folder queue (batch.mjs songs)
  wash: WA.washDef(4),   // the baked wash (wash.mjs), kept in this browser: the same for the next song
  washPresets: {},       // the owner's wash presets (wash.mjs presetOf), kept in this browser
};

// ---- stems -------------------------------------------------------------------------------------
const ROLE_RE = [/drum|perc|beat|kit/, /bass/, /other|inst|melod|music|accomp|keys|piano|guitar|synth/, /voc|vox|voice|acap|sing/];
function guessRole(name, taken) {
  const n = name.toLowerCase(), i = ROLE_RE.findIndex((re) => re.test(n));
  return i >= 0 && !taken.includes(i) ? i : [0, 1, 2, 3].find((r) => !taken.includes(r)) ?? 0;
}

async function to48k(buf) {
  if (buf.sampleRate === RATE) return buf;
  const ctx = new OfflineAudioContext(2, Math.ceil(buf.duration * RATE), RATE), src = ctx.createBufferSource();
  src.buffer = buf; src.connect(ctx.destination); src.start();
  return ctx.startRendering();
}

/** roles given (the folder queue): those roles, and a file that won't decode throws. Dropped by hand: a file that
 *  won't decode is left out and said, the others are loaded and shown.
 *  Resolves once detection and the note track are done. */
async function addFiles(files, roles) {
  const list = [...files].filter((f) => f.size), bad = [];
  if (st.stems.length + list.length > 4) return say("stem-status", "at most 4 stems.", true);
  const had = st.stems.length > 0; // (stems more for the song that is loaded: it keeps the baked speeds it has)
  say("stem-status", "decoding…");
  for (const [i, f] of list.entries()) {
    let buf;
    try {
      // decodeAudioData on a 48 kHz context resamples; to48k() covers a browser that doesn't
      buf = await to48k(await new OfflineAudioContext(2, 1, RATE).decodeAudioData(await f.arrayBuffer()));
    } catch (e) {
      const msg = `can't decode ${f.name}: ${e.message || e}`.toLowerCase();
      if (!roles) { bad.push(msg); continue; }
      say("stem-status", msg, true);
      throw new Error(msg);
    }
    const l = buf.getChannelData(0), r = buf.numberOfChannels > 1 ? buf.getChannelData(1) : l, same = l.every((v, k) => v === r[k]);
    st.stems.push({ name: f.name, buf, role: roles ? roles[i] : guessRole(f.name, st.stems.map((s) => s.role)), trim: 0, chain: new Uint8Array(48), an: null, file: f,
      mono: same, monoSrc: same, macro: "default", macRec: null, bake: 0, pan: 0, lofi: $("lofi").value === "mix" ? 0 : +$("lofi").value }); // monoSrc: equal channels, packed mono anyway
  }
  if (!$("title").value && list.length) $("title").value = list[0].name.replace(/\.[^.]+$/, "").replace(/[-_ ]*(drums?|bass|other|vocals?)$/i, "").slice(0, 28);
  speedsFor(had);
  const done = stemsChanged(); // (the list and its line first, then what was left out after it)
  if (bad.length) say("stem-status", `${$("stem-status").textContent} ${bad.join("; ")}.`, true);
  return done;
}

function stemsChanged() {
  const ul = $("stems");
  ul.replaceChildren(...st.stems.map((s, i) => {
    const li = document.createElement("li");
    li.className = "row";
    const name = Object.assign(document.createElement("span"), { textContent: s.name, className: "mono" });
    name.dataset.case = "";
    const role = Object.assign(document.createElement("select"), { ariaLabel: `role of ${s.name}` });
    G.ROLES.forEach((r, k) => role.add(new Option(r, k, false, k === s.role)));
    role.onchange = () => { s.role = +role.value; s.an = null; stemsChanged(); };
    role.hidden = $("mix").checked;
    const trim = Object.assign(document.createElement("input"), { type: "number", step: "0.25", min: "-32", max: "31.75", value: s.trim, ariaLabel: `trim of ${s.name}, db` });
    trim.onchange = () => { s.trim = Math.max(-32, Math.min(31.75, Math.round(+trim.value * 4) / 4 || 0)); trim.value = s.trim; RK.faders(); };
    const db = Object.assign(document.createElement("span"), { textContent: "db", className: "muted" });
    const rm = Object.assign(document.createElement("button"), { type: "button", textContent: "remove", className: "rm" });
    rm.onclick = () => { st.stems.splice(i, 1); stemsChanged(); };
    li.append(name, role, trim, db, rm);
    return li;
  }));
  $("mix").disabled = st.stems.length !== 1;
  if (st.stems.length !== 1) $("mix").checked = false;
  if (!splitting) $("split").hidden = !SP.canSplit(st.stems, $("mix").checked, location.protocol === "app:");
  const err = stemError();
  const secs = st.stems.length ? Math.max(...st.stems.map((s) => s.buf.length)) / RATE : 0;
  say("stem-status", err || (st.stems.length ? `${st.stems.length} stem${st.stems.length > 1 ? "s" : ""}, ${fmtTime(secs)} at 48 khz.` : "no stems yet."), !!err);
  const detected = !err && st.stems.length ? runDetect() : (st.det = null, draw());
  st.stretch = st.project && st.match ? "stretched" : "original";
  showChains();
  WP.stop("the stems changed"); WP.show();
  const notes = runNotes();
  update();
  return Promise.all([detected, notes]);
}

function stemError() {
  if (!st.stems.length) return "";
  if ($("mix").checked) return "";
  const roles = st.stems.map((s) => s.role);
  return new Set(roles).size !== roles.length ? "two stems have the same role; fix one." : "";
}

const mono = (buf) => {
  const l = buf.getChannelData(0), r = buf.numberOfChannels > 1 ? buf.getChannelData(1) : l, out = new Float32Array(buf.length);
  for (let i = 0; i < out.length; i++) out[i] = (l[i] + r[i]) * 0.5;
  return out;
};
const sum = (bufs) => {
  const out = new Float32Array(Math.max(0, ...bufs.map((b) => b.length)));
  for (const b of bufs) { const m = mono(b); for (let i = 0; i < m.length; i++) out[i] += m[i]; }
  return out;
};

// One detection at a time, and of those asked for meanwhile only the last: each takes two copies of the song to
// the worker, and stems put in and taken out quickly (four removals: four changes) left a queue of them there.
/** The set plan's by-hand tempo and key for the song of this title (settempo.mjs), over what was detected; the plan
 *  of the song loaded before goes with it. */
function applyPlan() {
  const hand = ST.byHand(ST.planned($("title").value), { bpm: st.bpmHand ? st.bpm : 0, key: st.key });
  if (hand.bpm) st.bpm = hand.bpm;
  else if (st.bpmHand && st.det) { st.bpm = st.det.bpm; st.downbeat = st.det.downbeat; st.dbHand = false; }
  st.bpmHand = hand.bpm > 0; st.key = hand.key;
}
let detectAsked = 0, detectRun = Promise.resolve();
function runDetect() {
  const asked = ++detectAsked;
  say("detect-status", "detecting…");
  detectRun = detectRun.catch(() => {}).then(() => (asked === detectAsked && st.stems.length ? detectNow() : undefined));
  return detectRun;
}
async function detectNow() {
  const mix = $("mix").checked, all = st.stems.map((s) => s.buf);
  const drums = !mix && st.stems.find((s) => s.role === 0);
  const harm = mix ? all : st.stems.filter((s) => s.role !== 0).map((s) => s.buf);
  const rhythm = drums ? mono(drums.buf) : sum(all), h = harm.length ? sum(harm) : sum(all);
  const snapshot = st.stems.slice();
  try {
    const { result } = await work({ op: "detect", rhythm, harm: h, bpb: st.bpb }, [rhythm.buffer, h.buffer]);
    if (snapshot.length !== st.stems.length || snapshot.some((s, i) => s !== st.stems[i])) return; // stems changed meanwhile
    st.det = result;
    if (!st.bpmHand) { st.bpm = result.bpm; st.downbeat = result.downbeat; st.dbHand = false; }
    applyPlan();
    say("detect-status", result.bpm ? "detected. check the grid and the key; fix them here if they're off." : "no steady beat found; type the bpm or tap it.");
  } catch (e) {
    say("detect-status", `detection failed: ${e.message}`.toLowerCase(), true);
  }
  show();
}

// ---- detection display + overrides -----------------------------------------------------------
const keyLabel = (k) => G.keyName(k).replace(/m$/, " minor").replace(/^([a-g]#?)$/, "$1 major");
function fillKeys() {
  const sel = $("key");
  // the menu (panel.mjs): auto across the top, then a row of majors and of minors, 6 a row
  const auto = new Option("auto", "auto");
  Object.assign(auto.dataset, { span: "", short: "auto: as detected" });
  sel.add(auto);
  for (const m of [0, 0x80]) for (let t = 0; t < 12; t++) { const o = new Option(keyLabel(t | m), t | m); o.dataset.short = G.keyName(t | m); sel.add(o); }
}

function show() {
  showSpeeds();
  const d = st.det;
  $("bpm").value = st.bpm ? st.bpm.toFixed(2) : "";
  $("bpm-src").textContent = st.bpmHand ? "by hand" : d?.bpm ? "detected" : "";
  $("downbeat").textContent = st.bpm ? `${(st.downbeat / RATE).toFixed(3)} s` : "--";
  $("db-src").textContent = !st.bpm ? "" : st.dbHand ? "by hand" : d?.bpm ? "detected" : "";
  $("bpb").value = st.bpb;
  $("key").value = String(st.key);
  $("key-src").textContent = d ? `detected: ${d.keys.map((k) => keyLabel(k.key)).join(", ")} (${Math.round(d.key_conf / 2.54)}%)` : "";
  $("match").checked = st.match;
  const pre = st.project > 0 && st.match && st.bpm > 0;
  $("stretch-row").hidden = !pre;
  $("stretch").value = st.stretch;
  const target = st.project * ST.ratio(), pct = pre ? (target / st.bpm - 1) * 100 : 0; // (the ratio: 1 for a song stored original)
  $("stretch-note").textContent = !pre ? "" : st.stretch === "original" ? `the device plays it ${pct >= 0 ? "+" : ""}${pct.toFixed(1)} % at ${st.project} bpm`
    : `${st.bpm.toFixed(2)} -> ${+target.toFixed(2)} bpm (${pct >= 0 ? "+" : ""}${pct.toFixed(1)} %)${Math.abs(pct) > 15 ? ": beyond 15 %, listen for artifacts" : ""}`;
  $("stretch-note").classList.toggle("error", pre && st.stretch !== "original" && Math.abs(pct) > 15);
  $("ratio-row").hidden = !pre || st.stretch === "original";
  ST.show();
  draw();
  drawLanes();
  RK.draw();
  update();
}

function setBpm(v, hand = true) {
  if (!(v >= 30 && v <= 300)) return;
  st.bpm = Math.round(v * 100) / 100; st.bpmHand = hand;
  show();
}

function nudge(frames) {
  if (!st.bpm) return;
  const bar = Math.round(60 / st.bpm * RATE * st.bpb), end = Math.max(bar, ...st.stems.map((s) => s.buf.length));
  let d = st.downbeat + frames;
  while (d < 0) d += bar;
  while (d >= end) d -= bar; // (past the song's end: the same grid, a bar back)
  st.downbeat = Math.round(d); st.dbHand = true;
  show();
}

function tap() {
  const t = performance.now();
  if (st.taps.length && t - st.taps.at(-1) > 2000) st.taps = [];
  st.taps = [...st.taps, t].slice(-9);
  if (st.taps.length >= 3) setBpm(60000 * (st.taps.length - 1) / (st.taps.at(-1) - st.taps[0]));
}

// the grid plate's picture is kept, and the wash audition's position drawn over it as a line (waveMark: 0..1, -1 none);
// a click on it moves the audition there (washpanel.mjs seek: to the bar nearest)
let waveImg = null, waveAt = -1;
const waveCtx = () => $("wave").getContext("2d", { willReadFrequently: true }); // (its picture is read back at every draw)
function waveMark(x = waveAt) {
  const c = $("wave"), g = waveCtx();
  waveAt = x; c.dataset.at = x < 0 ? "" : x.toFixed(4);
  if (!waveImg) return;
  g.putImageData(waveImg, 0, 0);
  if (x < 0) return;
  g.fillStyle = `rgb(${getComputedStyle(c).getPropertyValue("--led-rgb")})`;
  g.fillRect(Math.round(x * (c.width - 3)), 0, 3, c.height);
}
function draw() {
  drawWave();
  const c = $("wave");
  waveImg = st.stems.length ? waveCtx().getImageData(0, 0, c.width, c.height) : null;
  waveMark();
}
function drawWave() {
  const c = $("wave"), g = waveCtx(), w = c.width, h = c.height;
  g.clearRect(0, 0, w, h);
  if (!st.stems.length) return;
  const len = Math.max(...st.stems.map((s) => s.buf.length)), col = getComputedStyle(c).color;
  g.fillStyle = col; g.globalAlpha = 0.8;
  const chans = st.stems.map((s) => s.buf.getChannelData(0)), step = Math.max(1, Math.floor(len / w));
  for (let x = 0; x < w; x++) {
    let peak = 0;
    const a = Math.floor(x * len / w);
    for (const ch of chans) for (let i = a; i < Math.min(ch.length, a + step); i += 16) peak = Math.max(peak, Math.abs(ch[i]));
    const y = Math.min(1, peak) * (h / 2 - 2);
    g.fillRect(x, h / 2 - y, 1, 2 * y || 1);
  }
  if (!st.match || !st.bpm) return;
  const P = 60 / st.bpm * RATE;
  g.strokeStyle = col;
  for (let k = Math.ceil(-st.downbeat / P), f; (f = st.downbeat + k * P) < len; k++) {
    const x = Math.round(f / len * w) + 0.5, bar = ((k % st.bpb) + st.bpb) % st.bpb === 0;
    g.globalAlpha = bar ? 0.9 : 0.3; g.lineWidth = bar ? 2 : 1;
    g.beginPath(); g.moveTo(x, 0); g.lineTo(x, h); g.stroke();
  }
  g.globalAlpha = 1;
}

// ---- pack + upload -----------------------------------------------------------------------------
function packOptions() {
  const mix = $("mix").checked, order = mix ? st.stems : st.stems.slice().sort((a, b) => a.role - b.role);
  const keyHand = st.key !== "auto", shift = ST.shift();
  const key = ST.transpose(keyHand ? +st.key : st.det ? st.det.key : 0, shift);
  let tflags = keyHand ? G.T_KEYHAND : 0, bpm = 0, downbeat = 0, bpb = 4;
  if (st.match && st.bpm) {
    tflags |= G.T_GRID | (st.bpmHand ? G.T_BPMHAND : 0);
    bpm = st.bpm / ST.ratio(); downbeat = st.downbeat; bpb = st.bpb; // (counted at its ratio of the set tempo)
  } else if (!st.match && st.bpmHand && st.bpm) {
    tflags |= G.T_MANUAL; bpm = st.bpm; // no grid; a typed tempo for display/sync only
  }
  const chord = st.chord === null ? null : { type: st.chord, params: chordParams() };
  const P = order.map((s) => played({ s, role: mix ? 0 : s.role }));
  return {
    order,
    opts: { title: $("title").value, artist: $("artist").value, bpm, downbeat, beats_per_bar: bpb, key,
      key_conf: keyHand ? 255 : st.det?.key_conf || 0, tflags,
      roles: mix ? [0] : order.map((s) => s.role), names: mix ? ["mix"] : order.map((s) => G.ROLES[s.role]),
      trims: order.map((s) => Math.round(s.trim * 4)), chord, chains: order.map((s) => s.chain.slice()), // (a copy: a chain edited while the song is packed is the next upload's)
      notes: noteTracks(order, bpm, downbeat, tflags)?.map((t) => ST.transposeNotes(t, shift)) ?? null, notes_cents: noteCents(order),
      lofi: lofiOf(order), bits: +$("bits").value,
      hot_cues: tflags & G.T_GRID ? hotCues($("hotcues").value, bpb) : undefined,
      pan: mix ? undefined : order.map((s) => s.pan || 0),
      macros: P.map((x) => x.mac.packed), mono: monoMask(order), bake: P.map((x) => x.m) }, // bake: nodes, packImage renders them
  };
}

/** "9 17 33.3" (bar, or bar.beat, 1-based) -> up to 7 beats from the downbeat, snapped to the beat. */
export function hotCues(text, bpb = 4) {
  return text.split(/[\s,]+/).filter(Boolean).slice(0, 7).map((t) => {
    const [bar, beat = 1] = t.split(".").map(Number);
    const b = (Math.round(bar) - 1) * bpb + Math.round(beat) - 1;
    return b >= 0 && b < 8191 ? b : null;
  });
}

// ---- note track (notes.mjs): pyin per analyzed stem in the worker; segments on the song's grid ---------
const grid = (bpm, downbeat, tflags) => ({ bpm: Math.round(bpm * 65536), downbeat, grid: !!(tflags & G.T_GRID) && bpm > 0 });
function analyzed(s) { // the stems the note track covers (drums never)
  if (st.ntMode === "off" || (s.role === 0 && !$("mix").checked)) return false;
  return st.ntMode === "pitched" || $("mix").checked || s.role + 1 === (st.cp[11] || 4);
}
const noteCents = (order) => N.tuning(order.filter((s) => s.an && analyzed(s)).map((s) => s.an));
function noteTracks(order, bpm, downbeat, tflags) {
  if (!ch_stem() || !order.some((s) => s.an && analyzed(s))) return null;
  const g = grid(bpm, downbeat, tflags), cents = noteCents(order), frames = Math.max(...order.map((s) => s.buf.length));
  return order.map((s) => (s.an && analyzed(s) ? N.segments(s.an, cents, g, frames) : null));
}
const ch_stem = () => st.chord === 3 || st.chord === 4;

// One analysis at a time, the next stem looked for when the one before is done: a stem taken out meanwhile is not
// analyzed (calls that each went on with the stems they began with kept those stems, and their copies in the
// worker's queue, long after they were removed).
let notesRun = Promise.resolve();
function runNotes() {
  notesRun = notesRun.catch(() => {}).then(notesNow);
  return notesRun;
}
async function notesNow() {
  for (let s; (s = st.stems.find((x) => !x.an && analyzed(x)));) {
    say("nt-status", "analyzing pitch…");
    const x = mono(s.buf);
    try {
      const { an } = await work({ op: "pyin", x }, [x.buffer]);
      if (st.stems.includes(s)) s.an = an;
    } catch (e) {
      return say("nt-status", `pitch analysis failed: ${e.message}`.toLowerCase(), true);
    }
  }
  showNotes();
}

function showNotes() {
  const a = st.stems.filter((s) => s.an && analyzed(s));
  say("nt-status", st.ntMode === "off" ? "note track off: the copies move in parallel with the stem." : !a.length ? (st.stems.length ? "nothing to analyze." : "load stems to analyze.")
    : `${a.length} stem${a.length > 1 ? "s" : ""} analyzed, tuning ${N.tuning(a.map((s) => s.an))} cents. ${ch_stem() ? "" : "the note track is stored with a stem harmonizer or stem arpeggio sound."}`);
  drawLanes();
}

function drawLanes() {
  const c = $("lanes"), g = c.getContext("2d"), w = c.width, rows = st.stems.filter((s) => s.an && analyzed(s));
  g.clearRect(0, 0, w, c.height);
  if (!rows.length) return;
  const { order, opts } = packOptions(), tr = noteTracks(order, opts.bpm, opts.downbeat, opts.tflags) || [];
  const lh = c.height / rows.length, col = getComputedStyle(c).color, thr = +$("nt-thr").value || 4;
  g.fillStyle = col; g.font = `${Math.min(11, lh - 2)}px monospace`;
  rows.forEach((s, r) => {
    const t = tr[order.indexOf(s)];
    if (!t) return;
    g.globalAlpha = 1; g.fillText(G.ROLES[s.role], 2, r * lh + lh - 3);
    let last = -1;
    for (let k = 0; k < t.length; k++) {
      const pc = t[k] & 15, conf = t[k] >> 4, x = Math.floor(k * w / t.length);
      if (pc > 11) continue;
      g.globalAlpha = conf >= thr ? 0.25 + 0.75 * conf / 7 : 0.12; // confidence as shade
      g.fillRect(x, r * lh + (11 - pc) * (lh - 2) / 12 + 1, Math.max(1, Math.ceil(w / t.length)), Math.max(1, (lh - 2) / 12));
      if (conf >= thr && pc !== last && x > 50 && w / t.length * 8 > 14) { g.globalAlpha = 0.9; g.fillText(G.NOTES[pc], x, r * lh + 9); }
      last = conf >= thr ? pc : -1;
    }
  });
  g.globalAlpha = 1;
}

// ---- chord sound (song header offset 120; CONTRACTS chord params) ----------------------------------------
const CH_NUM = [[0, "tone", 255, "0 = 128"], [1, "attack", 255, "x 4 ms, 0 = default"], [2, "release", 255, "x 8 ms, 0 = default"],
  [3, "detune / decay", 255, "pad: / 8 cents; pluck: x 16 ms; 0 = default"], [4, "level", 255, "0 = 180"], [5, "voicing center", 127, "midi note, 0 = 60"],
  [6, "strum spacing", 40, "ms, 0 = 15"], [13, "bend range", 12, "semitones, 0 = 2"]];
const CH_SEL = [[11, "source", [[4, "vocals"], [3, "other"], [2, "bass"], [1, "drums"]]],
  [9, "vol+", ["sus4", "sus2", "add9", "6th", "power"].map((t, i) => [i, t])], [10, "vol-", ["flip major / minor", "dim", "power"].map((t, i) => [i, t])],
  [12, "rocker hold", [[0, "the set's default"], [1, "chords"], [2, "arpeggiator"], [3, "ratchet"]]]];
const ARP_RATES = ["1/16", "4 bars", "2 bars", "1 bar", "1/2", "1/4", "1/8", "1/16", "1/32"];
const CHORD_COST = { 0: "cy_pad", 1: "cy_pluck", 3: "cy_harm", 4: "cy_sarp" };

function chordParams() { // params 14: the note-track threshold and off bit from the note track panel
  const p = st.cp.slice();
  p[14] = (Math.max(1, Math.min(7, +$("nt-thr").value || 4)) & 7) | (st.ntMode === "off" ? 8 : 0);
  if (p[14] === 4) p[14] = 0;
  return p;
}
const field = (label, input, hint) => {
  const row = Object.assign(document.createElement("div"), { className: "row" });
  input.id ||= `f-${Math.random().toString(36).slice(2)}`;
  row.append(Object.assign(document.createElement("label"), { htmlFor: input.id, textContent: label }), input);
  if (hint) row.append(Object.assign(document.createElement("span"), { className: "muted", textContent: hint }));
  return row;
};
const num = (v, max, on, knob = "") => { // shown as a knob (panel.mjs), named by its field's label unless knob names it
  const x = Object.assign(document.createElement("input"), { type: "number", min: 0, max, step: 1, value: v,
    onchange: (e) => { const x = Math.max(0, Math.min(max, Math.round(+e.target.value) || 0)); e.target.value = x; on(x); } });
  x.dataset.knob = knob;
  return x;
};
const sel = (opts, v, on) => {
  const el = document.createElement("select");
  for (const [k, t] of opts) el.add(new Option(t, k, false, k === v));
  el.onchange = () => on(el.value === "" || isNaN(+el.value) ? el.value : +el.value); // ("": the empty default, not 0)
  return el;
};

function chordFields() {
  const box = $("chord-fields");
  box.replaceChildren();
  $("chord-type").value = String(st.chord); // what the header carries: there is no "none"
  const p = st.cp, set = (i) => (v) => { p[i] = v; chordShow(); };
  for (const [i, label, max, hint] of CH_NUM) box.append(field(label, num(p[i], max, set(i)), hint));
  for (const [i, label, opts] of CH_SEL) if (i !== 11 || ch_stem()) box.append(field(label, sel(opts, i === 11 ? p[11] || 4 : p[i], set(i))));
  const tri = Object.assign(document.createElement("input"), { type: "checkbox", checked: !!(p[7] & 16), onchange: (e) => { p[7] = (p[7] & 15) | (e.target.checked ? 16 : 0); } });
  const rate = field("arp rate", sel(ARP_RATES.map((t, i) => [i, i ? t : "1/16 (default)"]), p[7] & 15, (v) => { p[7] = (p[7] & 16) | v; }));
  rate.append(tri, Object.assign(document.createElement("label"), { htmlFor: (tri.id = "arp-tri"), textContent: "triplet" }));
  box.append(rate,
    field("arp pattern", sel(["up", "down", "up-down", "random"].map((t, i) => [i, t]), p[8] & 3, (v) => { p[8] = (p[8] & 12) | v; })),
    field("arp octaves", sel([1, 2, 3, 4].map((o) => [o - 1, String(o)]), p[8] >> 2 & 3, (v) => { p[8] = (p[8] & 3) | v << 2; })));
  chordShow();
}

function chordShow() {
  const v = costTable();
  $("chord-cost").textContent = st.chord === null ? "" : `${v[T.I[CHORD_COST[st.chord]]]} cycles a frame while it sounds`;
  const src = st.cp[11] || 4, smear = ch_stem() && ($("mix").checked || src === 3);
  $("chord-warn").hidden = !smear;
  $("chord-warn").textContent = smear ? "chordal sources smear; best on vocal or bass." : "";
  if (ch_stem()) runNotes(); else showNotes();
}

// ---- chains (chains.mjs): one line per stem, the editor inline under it ------------------------------------
const costTable = () => (T.problem(tuneValues()) ? T.defaults() : tuneValues()); // the record shown below, else the defaults
function chainOf(s) { return C.fromRecord(s.chain); }
function setChain(s, c, tag = 0) { s.chain = G.chainRecord({ ...c, tag }); showChains(); }

function showChains() { lofiRow(); RK.draw(); heavyShow(); }

/** The rack's slots: the stems in the order they are packed (slot = fader), each with its role and name. */
function slots() {
  const mix = $("mix").checked;
  return mix ? st.stems.slice(0, 1).map((s) => ({ s, role: 0, name: "mix" }))
    : st.stems.slice().sort((a, b) => a.role - b.role).map((s) => ({ s, role: s.role, name: G.ROLES[s.role] }));
}
const resampled = () => st.project > 0 && st.match && st.bpm > 0 && st.stretch === "original" && Math.abs(st.project - st.bpm) > 0.005;
/** A slot as the device plays it: its macro (chains.mjs stemMacro) and its chain after the bake (stemBake). */
function played(x) {
  const mac = C.stemMacro(x.s.macro, x.s.chain, x.role, x.s.macRec);
  const { max, m, chain } = C.stemBake(x.s.chain, mac.rec, x.s.bake);
  return { mac, max, m, chain };
}
const monoMask = (stems) => stems.reduce((a, s, i) => a | (s.mono ? 1 << i : 0), 0);
/** Stems' lo-fi (0 off, 1 24k, 2 12k) as packSong / songCost take it: one number when every stem agrees, else per stem. */
const lofiOf = (stems) => (stems.every((s) => s.lofi === stems[0]?.lofi) ? stems[0]?.lofi || 0 : stems.map((s) => s.lofi));
const costOpts = () => ({ resample: resampled(), lofi: lofiOf(slots().map((x) => x.s)), mono: monoMask(slots().map((x) => x.s)), pan: slots().map((x) => x.s.pan || 0) });
function lofiRow() { // the upload's lo-fi row sets every stem; stems set apart show it as mixed
  const sl = slots(), l = lofiOf(sl.map((x) => x.s));
  if (sl.length) $("lofi").value = Array.isArray(l) ? "mix" : l;
}
function setStemLofi(s, v) { s.lofi = v; lofiRow(); RK.draw(); update(); sized(); }
const applyPreset = (p, stems) => { for (const x of stems) x.chain = C.apply(p); showChains(); };
function songInfo() {
  const secs = st.stems.length ? Math.max(...st.stems.map((s) => s.buf.length)) / RATE : 0;
  const key = st.key !== "auto" ? keyLabel(+st.key) : st.det ? keyLabel(st.det.key) : "--";
  return { title: $("title").value, bpm: st.match ? st.bpm : 0, key, secs, len: fmtTime(secs), downbeat: st.downbeat, bpb: st.bpb };
}
function setTrim(s, v) {
  s.trim = v;
  const i = st.stems.indexOf(s), input = $("stems").children[i]?.querySelector("input[type=number]");
  if (input) input.value = s.trim;
}

// ---- performance: the set record (set.mjs; CONTRACTS §12.4) ------------------------------------------------
const RATES = ["4 bars", "2 bars", "1 bar", "1/2", "1/4", "1/8", "1/16", "1/32"];
const TRI = [["", "device default"], ["on", "on"], ["off", "off"]];
const triGet = (v) => (v === "on" ? true : v === "off" ? false : undefined);
const triOf = (v) => (v === true ? "on" : v === false ? "off" : "");
const lane0 = () => ({ src: "off", rate: 2, triplet: false, depth: 8, bind: "vol", slot: 0, node: 0, param: 0, points: [0, 85, 170, 255], morph: 255 });
const shape0 = () => ({ points: [0, 85, 170, 255], morph: 255, rate: 2, triplet: false });
const slot0 = (n) => ({ uid: 0, stem: n, reverse: false, half: false, keep: false, macro: 0, chain: "" });
const set0 = () => ({ settings: {}, lanes: [...Array(4)].map(lane0), shapes: [...Array(8)].map(shape0), scenes: [], items: [] });
st.set = set0();
const songs = () => (st.lib?.entries || []).filter((e) => !(e.flags & G.F_SET));
const songName = (uid) => { const e = songs().find((x) => x.uid === uid); return e ? e.title || "untitled" : "missing song"; };
const btn = (t, fn, label) => Object.assign(document.createElement("button"), { type: "button", textContent: t, onclick: fn, ...(label ? { ariaLabel: label } : {}) });
const saveSet = () => { SM.show(); return setting("set", st.set).catch(() => {}); };
const setChanged = () => { saveSet(); showSet(); };
const preStretched = () => st.stretch === "stretched" && st.project > 0 && st.match && st.bpm > 0;
ST.init({ set: () => st.set, save: saveSet, songs, read: (start) => S.regionRead(st.link, start, 1), project: () => st.project,
  setProject: (bpm) => { $("project").value = bpm; $("project").onchange(); },
  loaded: () => ({ title: $("title").value, bpm: st.bpm, key: st.key !== "auto" ? +st.key : st.det ? st.det.key : null, stretched: preStretched() }),
  changed: () => { show(); sized(); }, replan: applyPlan });

/** The editor's set -> the set json (set.mjs): songs resolved on the device's catalog, presets to chain bytes. */
/** The set's wash settings as the record takes them: "the wash plate's" scenes are the plate's devices as they are now. */
function washSet(w) {
  if (!w) return undefined;
  const { plate, ...o } = w;
  if (plate) o.scenes = Object.fromEntries(Object.entries(SET.WASH_KEYS).map(([d, ks]) => [d, st.wash.devices[d].scenes.map((sc) => ks.map((k) => sc[k] ?? 0))]));
  return o;
}
function setJson() {
  const ref = (uid) => {
    const e = songs().find((x) => x.uid === uid);
    if (!e) throw new Error("a song in the set is not on the device");
    return { uid, start: e.start, len: e.len };
  };
  const chainHex = (name) => {
    const p = allPresets().find((x) => x.name === name);
    return p ? [...C.apply(p)].map((b) => b.toString(16).padStart(2, "0")).join("") : null;
  };
  const s = st.set;
  return {
    settings: { ...s.settings, project_bpm: st.project, wash: washSet(s.settings.wash) },
    lanes: s.lanes, shapes: s.shapes,
    scenes: s.scenes.map((sc) => ({
      slots: sc.slots.map((x) => ({ ...(x.uid && !x.keep ? ref(x.uid) : {}), stem: x.stem, reverse: x.reverse, half: x.half, keep: x.keep,
        macro: x.macro, chain: x.chain ? chainHex(x.chain) : null })),
      bpm: sc.bpm, lead: sc.lead < 0 ? null : sc.lead, loop: sc.loop,
      lanes: sc.lanes.map((k, i) => (k < 0 ? null : { ...s.lanes[i], ...s.shapes[k] })),
    })),
    items: s.items.map((it) => (it.kind === "song" ? { kind: "song", ...ref(it.uid), swap: it.swap }
      : it.kind === "scene" ? { kind: "scene", scene: it.scene } : it.kind === "jam" ? { kind: "jam", uid: it.id } : { kind: "none" })),
  };
}

function laneRow(l, i) {
  const li = Object.assign(document.createElement("li"), { className: "stack" }), redo = setChanged;
  const row = Object.assign(document.createElement("div"), { className: "row" });
  row.append(Object.assign(document.createElement("span"), { className: "mono", textContent: String(i + 1) }),
    sel(SET.LANE_SRC.map((t) => [t, t]), l.src, (v) => { l.src = v; redo(); }));
  li.append(row);
  if (l.src === "off") return li;
  li.append(field("rate", sel(RATES.map((t, k) => [k, t]), l.rate, (v) => { l.rate = v; redo(); })),
    field("triplet", Object.assign(document.createElement("input"), { type: "checkbox", checked: l.triplet, onchange: (e) => { l.triplet = e.target.checked; redo(); } })),
    field("depth", Object.assign(document.createElement("input"), { type: "number", min: -8, max: 8, step: 1, value: l.depth,
      onchange: (e) => { l.depth = Math.max(-8, Math.min(8, Math.round(+e.target.value) || 0)); redo(); } }), "eighths, - = inverted"),
    field("binding", sel(SET.LANE_BIND.slice(1).map((t) => [t, t]), l.bind, (v) => { l.bind = v; redo(); })),
    field("slot", sel([[0, "1"], [1, "2"], [2, "3"], [3, "4"], [4, "all"]], l.slot, (v) => { l.slot = v; redo(); }),
      l.bind === "node" && l.slot === 4 ? "all + node: that effect on the master" : ""),
    field(l.bind === "node" && l.slot === 4 ? "effect" : "node", l.bind === "node" && l.slot === 4
      ? sel(C.NODE_TYPES.map((t, k) => [k, t]).filter(([, t]) => C.NODE_MENU.includes(t)), l.node || 1, (v) => { l.node = v; redo(); })
      : num(l.node, 3, (v) => { l.node = v; redo(); })),
    field("param", l.bind === "chord" ? sel([[0, "level"], [1, "tone"]], l.param & 1, (v) => { l.param = v; redo(); }) : num(l.param, 8, (v) => { l.param = v; redo(); })));
  if (l.src === "shape") li.append(field("shape", sel([["", "shape…"], ...st.set.shapes.map((_, k) => [k, `shape ${k + 1}`])], "", (k) => {
    if (k === "") return;
    Object.assign(l, { points: [...st.set.shapes[k].points], morph: st.set.shapes[k].morph }); redo(); }), `points ${l.points.join(" ")}, morph ${l.morph}`));
  return li;
}

function shapeRow(s, k) {
  const li = Object.assign(document.createElement("li"), { className: "row" });
  li.append(Object.assign(document.createElement("span"), { className: "mono", textContent: String(k + 1) }),
    ...s.points.map((p, j) => { const x = num(p, 255, (v) => { s.points[j] = v; saveSet(); }, `point ${j + 1}`); x.ariaLabel = `shape ${k + 1} point ${j + 1}`; return x; }));
  const m = num(s.morph, 255, (v) => { s.morph = v; saveSet(); }, "morph"); m.ariaLabel = `shape ${k + 1} morph`;
  const r = sel(RATES.map((t, j) => [j, t]), s.rate, (v) => { s.rate = v; saveSet(); }); r.ariaLabel = `shape ${k + 1} rate`;
  li.append(m, r);
  return li;
}

/** A song menu's entries print each song's tempo and length (panel.mjs data-note). */
function songNotes(s) {
  for (const o of s.options) {
    const e = songs().find((x) => String(x.uid) === o.value);
    if (e) o.dataset.note = `${e.bpm ? `${e.bpm.toFixed(1)} bpm · ` : ""}${fmtTime(e.duration)}`;
  }
}

function sceneRow(sc, k) {
  const li = Object.assign(document.createElement("li"), { className: "stack" }), redo = setChanged;
  const head = Object.assign(document.createElement("div"), { className: "row" });
  head.append(Object.assign(document.createElement("span"), { textContent: `scene ${k + 1}` }),
    btn("add to set list", () => { st.set.items.push({ kind: "scene", scene: k }); redo(); }),
    btn("delete", () => {
      st.set.scenes.splice(k, 1);
      st.set.items = st.set.items.filter((i) => !(i.kind === "scene" && i.scene === k)).map((i) => (i.kind === "scene" && i.scene > k ? { ...i, scene: i.scene - 1 } : i));
      redo();
    }, `delete scene ${k + 1}`));
  li.append(head);
  sc.slots.forEach((x, n) => {
    const row = Object.assign(document.createElement("div"), { className: "row" });
    const cb = (key, label) => {
      const c = Object.assign(document.createElement("input"), { type: "checkbox", checked: x[key], id: `sc-${k}-${n}-${key}`, onchange: (e) => { x[key] = e.target.checked; redo(); } });
      return [c, Object.assign(document.createElement("label"), { htmlFor: c.id, textContent: label })];
    };
    const song = sel([[0, "empty (keeps what plays)"], ...songs().map((e) => [e.uid, e.title || "untitled"])], x.uid, (v) => { x.uid = v; redo(); });
    song.ariaLabel = `scene ${k + 1} slot ${n + 1} song`;
    song.setAttribute("data-menu", ""); // songs come and go: a menu, not a row of lights
    songNotes(song);
    const stem = sel(G.ROLES.map((t, j) => [j, t]), x.stem, (v) => { x.stem = v; redo(); });
    stem.ariaLabel = `scene ${k + 1} slot ${n + 1} stem`;
    const mac = num(x.macro, 255, (v) => { x.macro = v; saveSet(); }, "macro");
    mac.ariaLabel = `scene ${k + 1} slot ${n + 1} macro`;
    const ch = sel([["", "its own chain"], ...allPresets().map((p) => [p.name, p.name])], x.chain, (v) => { x.chain = v; redo(); });
    ch.ariaLabel = `scene ${k + 1} slot ${n + 1} chain`;
    for (const o of ch.options) { const p = allPresets().find((q) => q.name === o.value); if (p) o.dataset.sub = C.summary(C.apply(p)); }
    row.append(Object.assign(document.createElement("span"), { className: "mono", textContent: String(n + 1) }), ...cb("keep", "keep"));
    if (!x.keep) row.append(song, stem, ...cb("reverse", "reverse"), ...cb("half", "half speed"), mac, ch);
    li.append(row);
  });
  li.append(field("bpm", Object.assign(document.createElement("input"), { type: "number", min: 0, max: 300, step: 0.01, value: sc.bpm,
    onchange: (e) => { sc.bpm = Math.max(0, Math.min(300, +e.target.value || 0)); saveSet(); } }), "0 = the lead's; none under a project tempo"),
  field("lead", sel([[-1, "by majority"], [0, "slot 1"], [1, "slot 2"], [2, "slot 3"], [3, "slot 4"]], sc.lead, (v) => { sc.lead = v; saveSet(); })),
  field("loop", sel([[0, "keep"], [1, "off"], ...[1, 2, 4, 8, 16].map((b) => [7 + Math.log2(b), `${b} beat${b > 1 ? "s" : ""}`])], sc.loop, (v) => { sc.loop = v; saveSet(); })));
  sc.lanes.forEach((v, i) => li.append(field(`lane ${i + 1}`, sel([[-1, "as the set"], ...st.set.shapes.map((_, j) => [j, `shape ${j + 1}`])], v,
    (x) => { sc.lanes[i] = x; saveSet(); }))));
  return li;
}

function itemRow(it, i) {
  const li = Object.assign(document.createElement("li"), { className: "row" }), redo = setChanged, items = st.set.items;
  const t = Object.assign(document.createElement("span"), { textContent: `${Math.floor(i / 4) + 1}.${i % 4 + 1} · ${it.kind === "song" ? songName(it.uid) : it.kind === "scene" ? `scene ${it.scene + 1}` : it.kind === "jam" ? `jam ${String(it.id).padStart(3, "0")}` : "separator"}` });
  t.dataset.case = "";
  li.append(t);
  if (it.kind === "song") G.ROLES.forEach((_, n) => {
    const s = sel(G.ROLES.map((r) => [r, r]), (it.swap || G.ROLES)[n], (v) => { it.swap = [...(it.swap || G.ROLES)]; it.swap[n] = v; if (it.swap.every((r, j) => r === G.ROLES[j])) delete it.swap; saveSet(); });
    s.ariaLabel = `item ${i + 1} slot ${n + 1} role`;
    li.append(s);
  });
  const mv = (d) => btn(d < 0 ? "<" : ">", () => { [items[i], items[i + d]] = [items[i + d], items[i]]; redo(); }, `move item ${i + 1} ${d < 0 ? "earlier" : "later"}`);
  const up = mv(-1), down = mv(1);
  up.disabled = i === 0; down.disabled = i === items.length - 1;
  li.append(up, down, btn("remove", () => { items.splice(i, 1); redo(); }, `remove item ${i + 1}`));
  return li;
}

/** The granular mode's map (set.mjs GRAIN_MAP_DEF): a row a control, the device's default or the set's own
 *  targets (the flavor macro editor's: param, from, to, curve, zone). */
function grainMapFields(s) {
  const map = s.settings.grain_map || [], out = [];
  const put = () => { s.settings.grain_map = map.some(Boolean) ? Array.from({ length: 7 }, (_, i) => map[i] || null) : undefined; saveSet(); };
  SET.GRAIN_CONTROLS.forEach((name, i) => {
    const m = map[i], def = SET.GRAIN_MAP_DEF[i], act = i >= 4;
    out.push(field(`granular ${name}`, sel([["", `default: ${def.name}`], ["own", "set here"]], m ? "own" : "",
      (v) => { map[i] = v ? { flag: !!def.flag, targets: def.targets.map((t) => ({ ...t })) } : null; put(); showSet(); }),
      i === 0 ? "granular mode, under function (or latched: two function taps): what each fader moves and what track 1-3 do while held. a target runs from .. to over its part of the fader; a track's target jumps to its to" : ""));
    if (!m) return;
    out.push(field(`${name} ${act ? "latched" : "bipolar"}`, Object.assign(document.createElement("input"), { type: "checkbox", checked: !!m.flag,
      onchange: (e) => { m.flag = e.target.checked; put(); } }), act ? "a press turns it on, the next one off" : "from at the center, to at the top, mirrored below"));
    for (let k = 0; k < SET.GRAIN_TARGETS && k <= m.targets.length; k++) {
      const t = m.targets[k], tag = `${name} target ${k + 1}`;
      out.push(field(tag, sel([["", "none"], ...SET.GRAIN_PARAMS.map((p) => [p, p])], t?.param || "", (v) => {
        if (v) m.targets[k] = { curve: "lin", zone: 0, from: 0, to: 255, ...t, param: v }; else m.targets.splice(k, 1);
        put(); showSet();
      })));
      if (!t) continue;
      if (!act) out.push(field(`${tag} from`, num(t.from, 255, (v) => { t.from = v; put(); })));
      out.push(field(`${tag} to`, num(t.to, 255, (v) => { t.to = v; put(); })));
      if (!act) out.push(field(`${tag} curve`, sel(SET.GRAIN_CURVES.map((c) => [c, c]), t.curve || "lin", (v) => { t.curve = v; put(); })),
        field(`${tag} part`, sel(C.ZONES.map((_, z) => [z, ME.zoneLabel(z)]), t.zone || 0, (v) => { t.zone = +v; put(); })));
    }
  });
  return out;
}

function washOpt(k, v) {
  const w = { ...(st.set.settings.wash || {}), [k]: v };
  if (v === undefined) delete w[k];
  st.set.settings.wash = Object.keys(w).length ? w : undefined;
  saveSet();
}
function showSet() {
  const s = st.set, box = $("set-settings");
  box.replaceChildren(
    field("snap", sel([TRI[0], TRI[1], ["loose", "loose"], TRI[2]], s.settings.snap === "loose" ? "loose" : triOf(s.settings.snap),
      (v) => { s.settings.snap = v === "loose" ? v : triGet(v); saveSet(); }),
      "on: an action waits for the next grid point, unless pressed within the late window after one; loose: a press within the window before a point stays where you played it too; off: every press as played"),
    field("grid", sel([["", "device default"], ...SET.GRIDS.map((g) => [g, g])], s.settings.grid || "", (v) => { s.settings.grid = v || undefined; saveSet(); })),
    field("late window", num(s.settings.late_ms || 0, 255, (v) => { s.settings.late_ms = v; saveSet(); }), "ms, 0 = device default"),
    field("swing", sel([["", "device default"], ...SET.SWINGS.map((t) => [t, t])], s.settings.swing || "", (v) => { s.settings.swing = v || undefined; saveSet(); }),
      "the 1/16 snap grid's off points, later: 66% = a triplet feel; default straight"),
    field("rocker hold", sel([["", "device default"], ["chords", "chords"], ["arpeggiator", "arpeggiator"], ["ratchet", "ratchet"]],
      s.settings.rocker_armed_hold === "ratchet" ? "ratchet" : s.settings.rocker_hold || "",
      (v) => { s.settings.rocker_armed_hold = v === "ratchet" ? v : undefined; s.settings.rocker_hold = v === "ratchet" ? undefined : v || undefined; saveSet(); }),
      "after a strike: chords = sustain (default); arpeggiator = one tone a step; ratchet = the whole chord again every step. while it steps, fader 1 = the rate (1/4 .. 1/32), fader 2 = the gate"),
    field("chord source", sel([["", "device default"], ["song", "song"], ["track select", "track select"], ["last touched", "last touched"]], s.settings.chord_source || "",
      (v) => { s.settings.chord_source = v || undefined; saveSet(); })),
    field("pickup hint", sel(TRI, triOf(s.settings.pickup_hint), (v) => { s.settings.pickup_hint = triGet(v); saveSet(); })),
    field("capture", sel([["", "device default"], ["stereo", "stereo"], ["mono", "mono"]], s.settings.capture || "", (v) => { s.settings.capture = v || undefined; saveSet(); })),
    field("master record", sel(TRI, triOf(s.settings.master_record), (v) => { s.settings.master_record = triGet(v); saveSet(); }),
      "a jam records what is heard too: max 6 voices, ~175 MB an hour; default off"),
    field("scene take", sel([["", "device default"], ...SET.SCENE_TRANSITIONS.map((t) => [t, t])], s.settings.scene_transition || "",
      (v) => { s.settings.scene_transition = v || undefined; saveSet(); }),
      "from the next bar: roll = one slot a bar (default); all on the bar = every slot's 1-beat crossfade; cut = every slot at once, no crossfade"),
    field("key routing", sel(SET.KEY_ROUTINGS.map((t) => [t, t]), s.settings.key_routing || "stock",
      (v) => { s.settings.key_routing = v === "stock" ? undefined : v; saveSet(); }),
      "a broken vol key: the other one taps its own action and holds the broken one's; restart = track 2 + track 3 + the working vol key, 2 s"),
    field("function + track", sel([["", "device default"], ...["chords", "hot cues", "loop rolls", "punch pads", "granular"].map((t) => [t, t])], SET.padMode(s.settings.pads) || "",
      (v) => { s.settings.pads = v || undefined; saveSet(); WP.show(); }), // (the wash plate: its line about the set bake chose)
      "one at a time: chords (default); hot cues = the song jumps to cue n on the snap grid (pairs 1+2, 3+4, 2+3 = cues 5-7); loop rolls = 1/4 .. 1/32 while held, the song slips on; punch pads = slot n's macro at its stored depth while held (a macro that is up: out while held); granular = the master mix in grains under function (faders: playhead, macro, size, pitch; track 1-3 actions, track 4 the hold)"),
    field("granular hold", sel([["", "device default"], ...SET.GRAIN_HOLDS.map((t) => [t, t])], s.settings.grain_hold || "",
      (v) => { s.settings.grain_hold = v || undefined; saveSet(); }),
      "granular mode, track 4: hold the song (default) = the songs loop from the next bar line, again lets the loop go at its end; leave the song = freeze: the window holds, the stems stop, off returns to the bar it began in"),
    field("wash entry", sel([["", "device default"], [0, "deepest"], ...[1, 2, 3, 4, 5, 6, 7, 8].map((n) => [n, `level ${n}`])], s.settings.wash?.entry ?? "",
      (v) => { washOpt("entry", v === "" ? undefined : +v); }),
      "a song with a baked wash, function + fwd held with fader 2 at its bottom: the bake that comes in (default the deepest); the fader takes over when it reaches it"),
    field("wash ramp", sel([["", "device default"], [1, "1/4 beat"], [2, "1/2 beat"], [4, "1 beat"], [8, "2 beats"], [16, "1 bar"]], s.settings.wash?.ramp ?? "",
      (v) => { washOpt("ramp", v === "" ? undefined : +v); }),
      "how long that entry takes (default 1 beat)"),
    field("wash devices", sel([["", "device default"], ["plate", "the wash plate's"]], s.settings.wash?.plate ? "plate" : "",
      (v) => { washOpt("plate", v ? true : undefined); }),
      "the two scenes of space, color and ring in the wash's layer: the device's own, or the ones on the wash plate as they are when the set is uploaded"),
    field("wash devices on", sel([["", "device default"], ["mix", "the whole mix"], ["group", "the wash only"]], s.settings.wash?.on || "",
      (v) => { washOpt("on", v || undefined); }),
      "what color and space act on in the wash's layer: everything that plays (default), or the wash alone, the other stems left as they are (the ring is always on the wash alone)"),
    field("granular loop", sel([["", "device default"], ...SET.GRAIN_BARS.map((t) => [t, t])], s.settings.grain_bars || "",
      (v) => { s.settings.grain_bars = v || undefined; saveSet(); }),
      "the held loop's length: 4 bars (default), 2 or 1"),
    ...grainMapFields(s),
    field("rocker tap", sel([["", "device default"], ["nothing", "nothing"], ["cue", "cue next / previous"]], s.settings.rocker_tap || "",
      (v) => { s.settings.rocker_tap = v || undefined; saveSet(); })),
    field("function + rwd held", sel([["", "device default"], ["off", "nothing"], ["brake", "brake"]], s.settings.fn_brake || "",
      (v) => { s.settings.fn_brake = v || undefined; saveSet(); })),
    field("rocker after a chord", sel([["", "device default"], ...["strum", "voicing walk", "octave"].map((t) => [t, t])], s.settings.rocker_armed_tap || "",
      (v) => { s.settings.rocker_armed_tap = v || undefined; saveSet(); }),
      "strum (default); voicing walk = inversion up (fwd) / down (rwd); octave = up / down"),
    field("chord layout", sel(SET.CHORD_LAYOUTS.toReversed().map((t) => [t, t]), s.settings.chord_layout || "wide",
      (v) => { s.settings.chord_layout = v === "wide" ? undefined : v; saveSet(); }),
      "function + track 1 2 3 4: wide (default) = chords 1 4 5 6 of the key, pairs 1+2 / 3+4 / 2+3 = chords 2 / 3 / 7; steps = chords 1 2 3 4, the pairs 5 / 6 / 7"),
    field("chord replaces", sel(SET.CHORD_REPLACES.map((t) => [t, t]), s.settings.chord_replaces || "other",
      (v) => { s.settings.chord_replaces = v === "other" ? undefined : v; saveSet(); }),
      "other (default) = while a chord sounds the song's other stem is cut, and its cpu is the chord's: a pad over 4 stems needs it; off = the chord plays over all 4, when there is room"),
    field("chord fader 3", sel(SET.CHORD_FADERS.toReversed().map((t) => [t, t]), s.settings.chord_fader3 || "filter",
      (v) => { s.settings.chord_fader3 = v === "filter" ? undefined : v; saveSet(); }),
      "fader 3 with function held after a strike: filter (default) = a resonant low-pass on the chord alone, top = open, bottom = closed; bend = pitch bend"));
  $("set-lanes").replaceChildren(...s.lanes.map(laneRow));
  $("set-shapes").replaceChildren(...s.shapes.map(shapeRow));
  $("set-scenes").replaceChildren(...s.scenes.map(sceneRow));
  $("set-items").replaceChildren(...s.items.map(itemRow));
  ST.show();
  $("scene-add").disabled = s.scenes.length >= SET.SCENES;
  $("item-pick").replaceChildren(...[["", "add a song…"], ...songs().map((e) => [e.uid, e.title || "untitled"])].map(([v, t]) => new Option(t, v)));
  songNotes($("item-pick"));
  RK.draw(); // the lanes bound to each fader
  update();
}

async function setUpload() {
  if (!st.link || busyNote("set-status")) return;
  st.busy = "set upload"; update();
  try {
    const rec = SET.setRecord(setJson());
    // a granular set of songs with and without a baked wash: said with the result (each song's header is read for it)
    let mix = "";
    if (SET.padMode(st.set.settings.pads) === "granular") {
      const es = [...new Set(st.set.items.filter((it) => it.kind === "song").map((it) => it.uid))].map((uid) => songs().find((x) => x.uid === uid)).filter(Boolean), bakes = [];
      for (const x of es) bakes.push((await S.regionRead(st.link, x.start, 1))[499] & 15);
      mix = SET.washMixNote(bakes);
    }
    const e = await G.upload(S, st.link, rec, (stage) => say("set-status", stage === "catalog" ? "updating the catalog…" : `${stage === "write" ? "writing" : "verifying"}…`), true);
    say("set-status", `set uploaded (${e.len} blocks): sp-1ll reads it at its next start.${mix ? ` ${mix}` : ""}`);
    await refresh();
  } catch (e) {
    say("set-status", `set upload stopped: ${e.message}. ${e.catalogKept ? "the set on the device is unchanged." : ""}`.toLowerCase(), true);
    await lost(e);
  } finally { st.busy = false; update(); }
}

function setExport() {
  const a = Object.assign(document.createElement("a"), { download: "sp-1ll-set.json",
    href: URL.createObjectURL(new Blob([JSON.stringify(st.set, null, 1)], { type: "application/json" })) });
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
}
async function setImport(file) {
  try {
    const j = JSON.parse(await file.text());
    if (!Array.isArray(j.lanes) || j.lanes.length !== 4 || !Array.isArray(j.shapes) || j.shapes.length !== 8 || !Array.isArray(j.scenes) || !Array.isArray(j.items)) throw new Error("not a set file");
    st.set = { ...set0(), ...j };
    say("set-status", "set imported.");
    setChanged();
  } catch (e) { say("set-status", `can't import that file: ${e.message}.`.toLowerCase(), true); }
}

// ---- presets (IndexedDB "chains", json export / import) --------------------------------------------------
/** The built-in presets, then the user's (a user preset of the same name wins). */
const allPresets = () => [...C.BUILTIN.filter((b) => !st.presets.some((p) => p.name === b.name)), ...st.presets];
async function loadPresets() {
  try { st.presets = ((await idb("chains")) || []).sort((a, b) => a.name.localeCompare(b.name)); } catch { st.presets = []; }
  showPresets();
}
async function savePreset(name, rec) {
  try {
    const p = C.preset(name, rec);
    await idb("chains", p.name, p);
    say("preset-status", `saved "${p.name}".`);
    await loadPresets();
    return p;
  } catch (e) { say("preset-status", `can't save: ${e.message}.`.toLowerCase(), true); }
}
function showPresets() {
  $("presets").replaceChildren(...st.presets.map((p) => {
    const li = Object.assign(document.createElement("li"), { className: "row" });
    const del = Object.assign(document.createElement("button"), { type: "button", textContent: "delete" });
    del.onclick = async () => {
      if (del.dataset.armed !== "1") { del.dataset.armed = "1"; del.textContent = "delete: sure?"; return; }
      await idb("chains", p.name, null); await loadPresets();
    };
    const name = Object.assign(document.createElement("span"), { textContent: p.name });
    name.dataset.case = "";
    li.append(name, Object.assign(document.createElement("span"), { className: "muted", textContent: C.summary(C.apply(p)) }), del);
    return li;
  }));
  if (!st.presets.length) $("presets").append(Object.assign(document.createElement("li"), { className: "muted", textContent: "no presets yet: save one from a stem's chain." }));
  showChains();
}
function presetExport() {
  const a = Object.assign(document.createElement("a"), { download: "sp-1ll-chains.json",
    href: URL.createObjectURL(new Blob([C.exportJson(st.presets)], { type: "application/json" })) });
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
}
async function presetImport(file) {
  try {
    const list = C.importJson(await file.text());
    for (const p of list) await idb("chains", p.name, p);
    say("preset-status", `imported ${list.length} preset${list.length === 1 ? "" : "s"}.`);
  } catch (e) { say("preset-status", `can't import that file: ${e.message}.`.toLowerCase(), true); }
  await loadPresets();
}

function pcmOf(buf, frames) {
  const out = new Int16Array(2 * frames), l = buf.getChannelData(0), r = buf.numberOfChannels > 1 ? buf.getChannelData(1) : l;
  for (let i = 0; i < buf.length; i++) {
    out[2 * i] = Math.max(-32768, Math.min(32767, Math.round(l[i] * 32767)));
    out[2 * i + 1] = Math.max(-32768, Math.min(32767, Math.round(r[i] * 32767)));
  }
  return out;
}

/** The wash's inputs: the stems as the device plays them, at the engine's rate (wash.mjs atRate). */
function washStems(pcm, po) {
  const hs = G.lofiList(po.lofi).slice(0, pcm.length).every((s) => s) ? 1 : 0; // the bakes' rate: 24 kHz when every stem is lo-fi
  return { hs, pcm: pcm.map((x, i) => WA.atRate(G.lofi(po.mono >> i & 1 ? G.toMono(x) : x, G.lofiList(po.lofi)[i], po.bits), G.lofiList(po.lofi)[i], hs)) };
}
const washMask = () => (1 << slots().length) - 1;
const washKey = () => { const { opts } = packOptions(); return opts.tflags & G.T_KEYHAND || st.det ? opts.key & 0x8F : 0x40; };

/** The wash as a song is baked with it, a copy taken now: the stems in it (of those loaded now), each one's amount,
 *  the levels, the cut curve, the key; null when the song gets no bakes. What is turned on the page later is not in it. */
function washNow() {
  const w = st.wash, group = w.group & washMask();
  if (!w.on || !group) return null;
  return { group, amt: w.amt ? [...w.amt] : null, levels: w.levels.map((l) => ({ ...l })), cut: WA.cutOf(w), key: washKey() };
}

/** The song's stems as packed (bytes), and the card's song region. */
function washSize() { const { opts } = packOptions(), lo = G.lofiList(opts.lofi), sp = st.lib ? G.space(st.lib.entries, st.lib.info.data_end) : null;
    let f = st.stems.length ? Math.max(...st.stems.map((s) => s.buf.length)) : 0;
    if (st.stretch === "stretched" && st.project > 0 && opts.tflags & G.T_GRID) f = Math.round(f * opts.bpm / st.project); // (as songPcm stretches them)
    return { stems: slots().reduce((a, _, i) => a + Math.ceil((f >> lo[i]) / 505) * 512, 512), used: sp ? sp.used : 0, total: sp ? sp.total : 3684 * 1048576, known: !!sp, frames: f,
      entries: st.lib ? st.lib.entries : [], end: st.lib ? st.lib.info.data_end : 0, // (the catalog the room was read from: a song's place is found in it)
      hs: slots().length && lo.slice(0, slots().length).every((s) => s) ? 1 : 0 }; } // (hs: the bakes' rate, 24 kHz when every stem is lo-fi)
// ---- baked speeds (speeds.mjs): the song plate's keys, what they add on the card, the pitch-kept tracks ----
function sized() { WP.sized(); showSpeeds(); }
/** What the plan's size is counted from: each stem's stored frames and each wash track's (levels x washed stems, where
 *  a wash is baked), at x 1; the song's blocks without the speeds (its header, its stems, a baked wash's tracks and
 *  their table's block); and the card's catalog, where the upload finds the song's place (null: no card read). */
function speedFacts() {
  const z = washSize(), card = WP.state().size || z, w = washNow(), lo = G.lofiList(packOptions().opts.lofi), n = slots().length; // (the song as it is now; the card as the wash plate's line has it)
  const washed = w ? [0, 1, 2, 3].filter((i) => w.group >> i & 1).length : 0;
  const stems = [...Array(n).keys()].map((i) => Math.ceil(z.frames / (1 << lo[i]))), wash = Array(washed * (w ? w.levels.length : 0)).fill((z.frames + z.hs) >> z.hs); // (as the packer counts them)
  // the image without the speeds, as the packer lays it out: the header, the stems, the note track, a baked wash's tracks and their table's block
  const o = packOptions().opts, notes = o.notes?.some(Boolean) ? G.noteTrack(o.notes, o.notes_cents || 0).length : 0;
  const song = 512 + [...stems, ...wash].reduce((a, f) => a + SPD.trackBytes(f), 0) + notes + (wash.length ? 512 : 0);
  return { stems, wash, blocks: song / 512, room: card.known ? { entries: card.entries, end: card.end } : null };
}
/** Why the loaded song's baked speeds cannot be uploaded ("": they can), and what they add. */
function speedState() {
  const f = speedFacts(), z = SPD.sizes(st.speeds, f.stems, f.wash);
  return { f, z, why: st.stems.length ? SPD.refusal(st.speeds, z, f.blocks, f.room) : "" };
}
function showSpeeds() {
  const p = st.speeds, box = $("spd-keys");
  if (!box.children.length) box.append(...SPD.STEPS.map((k) => { // a key a step, its LED lit where the step is baked
    const b = Object.assign(document.createElement("button"), { className: "k", type: "button", id: `spd-k${k}`, ariaLabel: `bake the song at speed ${SPD.NAMES[k]}`, onclick: () => setSpeeds(SPD.toggled(st.speeds, k)) });
    b.append(document.createElement("i"), document.createElement("b"), Object.assign(document.createElement("span"), { textContent: SPD.NAMES[k] }));
    return b;
  }));
  for (const k of SPD.STEPS) $(`spd-k${k}`).setAttribute("aria-pressed", String(p.steps.includes(k)));
  $("spd-pitch").value = p.pitch ? "kept" : "tape"; $("spd-pitch")._hw?.();
  $("spd-method").value = p.method; $("spd-method")._hw?.();
  $("spd-method-row").hidden = !p.pitch;
  const { z, f, why } = speedState();
  $("spd-note").textContent = !st.stems.length ? "" : `${SPD.sizeLine(p, z)}${why ? `. ${why}` : ""}`; // (the size first; then why it cannot go up as it is)
  $("spd-note").classList.toggle("error", !!why);
}
// (a wash control turned: its tracks may be other ones; the line is drawn once the hand has stopped, not at every change)
let speedsTimer = 0;
const speedsSoon = () => { clearTimeout(speedsTimer); speedsTimer = setTimeout(showSpeeds, 200); };
/** What a song's plan is kept by: its stems as loaded, their names and lengths, whatever their order (a title may come
 *  later, or never: the owner's stems are drums.wav and so on in a folder). "": no stems, no song. */
const speedsKey = () => st.stems.map((s) => `${s.name}:${s.buf.length}`).sort().join("|");
/** A plan stored for the loaded song: by its stems, else (a plan stored before, by its title) by the title. */
const speedsKept = () => st.speedPlans[speedsKey()] ?? ($("title").value ? st.speedPlans[$("title").value] : undefined);
/** Stems were loaded: the song's stored plan; with none, a song that had stems keeps the plan it has (it grew). */
function speedsFor(had) {
  const kept = speedsKept();
  if (kept || !had) st.speeds = SPD.plan(kept);
}
// The stored plans are read once, at the page's start. A key pressed before they are in is the loaded song's plan and
// is stored when they are (stored at once, it was all that was stored: every other song's plan gone).
let speedsSet = false;
const speedsRead = keptQuick("speeds").catch(() => null).then((all) => {
  if (all && typeof all === "object") st.speedPlans = all;
  if (!speedsSet) { st.speeds = SPD.plan(speedsKept()); showSpeeds(); }
});
function setSpeeds(p) {
  st.speeds = p; speedsSet = true;
  const key = speedsKey(), plain = !(p.steps.length || p.pitch || p.method !== SPD.METHODS[0]);
  if (key) speedsRead.then(() => {
    if (plain) { delete st.speedPlans[key]; delete st.speedPlans[$("title").value]; } else st.speedPlans[key] = p; // (plain: nothing to keep, the title's old one neither)
    keepQuick("speeds", st.speedPlans);
  });
  showSpeeds(); WP.speedsChanged(); PV.touch(); // (a preview that plays is packed again: its image carries the speeds)
}
/** The last stems made pitch kept, kept (one step's): a stop and a play, a seek, the upload after a listen do not wait
 *  for them again. key: the step, each stem's stretcher and the stems as the packer gets them (stemsMark). */
let keptLast = null;
/** What tells a song's stems as packed from others: each one's length and a sum over samples taken through it. */
function stemsMark(pcm) {
  return pcm.map((x) => { let h = x.length | 0; for (let k = 0; k < x.length; k += 499) h = (Math.imul(h, 31) + x[k]) | 0; return h; }).join(",");
}
/** The stems at a step, pitch kept, made off the page's thread: a stem each (48 kHz). They are the kept ones: a caller
 *  that hands one on to another thread hands on a copy. tell: the line, with how far the stem on its way is. */
async function keptStems(pcm, po, step, method, tell) {
  const modes = pcm.map((_, i) => SPD.modeOf(method, po.roles[i] === 0)), key = `${step} ${modes} ${stemsMark(pcm)}`;
  if (keptLast?.key === key) return keptLast.stems;
  const stems = [];
  for (const [i, x] of pcm.entries()) {
    const line = (f) => tell(`stretching ${po.names[i]} to ${SPD.NAMES[step]}, pitch kept: stem ${i + 1} of ${pcm.length}, ${Math.round(100 * f)} %…`);
    line(0);
    const copy = x.slice();
    stems.push((await work({ op: "speed", pcm: copy, step, mode: modes[i] }, [copy.buffer], line)).pcm);
  }
  keptLast = { key, stems };
  return stems;
}
/** The wash's input stems from stretched ones (washStems), none of them a kept array itself (they go to another thread). */
function keptWashStems(kept, po) {
  const w = washStems(kept, po);
  return { hs: w.hs, pcm: w.pcm.map((x, i) => (x.buffer === kept[i].buffer ? x.slice() : x)) };
}
/** A pitch-kept plan's tracks for the packer: each step's stems stretched and stored as their x 1 tracks are (SPD.storedAt),
 *  and the wash at that step rendered from the stretched stems (its grains follow the stretched song), not a stretched wash. */
async function speedTracks(plan, pcm, po, wash, tell) {
  const made = [], frames = Math.max(...pcm.map((x) => x.length)) >> 1;
  for (const step of plan.steps) {
    const kept = await keptStems(pcm, po, step, plan.method, tell);
    let tracks = null;
    if (wash) {
      const wasm = await (await fetch(new URL("./render.wasm", import.meta.url))).arrayBuffer(), w = keptWashStems(kept, po);
      tell(`baking the wash at ${SPD.NAMES[step]}: ${wash.levels.length} level${wash.levels.length > 1 ? "s" : ""} of each washed stem…`);
      const wp = w.pcm.map((x) => SPD.fit(x, SPD.framesAt((frames + w.hs) >> w.hs, step))); // (the frames the player counts for a wash track there)
      tracks = (await work({ op: "wash", wasm, pcm: wp, mask: wash.group, amt: wash.amt, levels: wash.levels, cut: wash.cut, hs: w.hs, key: wash.key }, wp.map((x) => x.buffer))).tracks;
    }
    made.push({ step, stems: kept.map((x, i) => SPD.storedAt(x, step, frames, po, i)), wash: tracks });
  }
  return made;
}

/** The loaded song, packed (pre-stretched to the project tempo where it says so): progress 0..0.4; tell(status).
 *  The song is the one on the page when this is called: its options and its wash are copied before the first wait
 *  (songPcm takes the stems and the options at once too), and the tracks and their table are both made from that
 *  copy, so a control moved while it bakes changes the next upload, not this one. */
async function packImage(p, tell = (t) => say("up-status", t)) {
  const wash = washNow(), speeds = SPD.plan(st.speeds);
  const { pcm, po } = await songPcm(p, tell);
  if (wash) { // the baked wash: every level's track of the group, by the wash's own code
    const wasm = await (await fetch(new URL("./render.wasm", import.meta.url))).arrayBuffer(), w = washStems(pcm, po);
    tell(`baking the wash: ${wash.levels.length} level${wash.levels.length > 1 ? "s" : ""} of each washed stem…`);
    const wp = w.pcm.map((x, i) => (x.buffer === pcm[i].buffer ? x.slice() : x)); // (a stem the packer gets as it is goes to both workers: a copy to this one)
    const { tracks } = await work({ op: "wash", wasm, pcm: wp, mask: wash.group, amt: wash.amt, levels: wash.levels, cut: wash.cut, hs: w.hs, key: wash.key }, wp.map((x) => x.buffer));
    po.wash = { group: wash.group, amt: wash.amt, shift: w.hs, tracks };
  }
  // the baked speeds: the packer makes tape-style tracks from the steps; pitch-kept tracks (and the wash at such a step) are made here and handed over
  if (speeds.steps.length) Object.assign(po, SPD.forPack(speeds, speeds.pitch ? await speedTracks(speeds, pcm, po, wash, tell) : null));
  tell("encoding…");
  const p0 = p.value;
  const { image } = await work({ op: "pack", pcm, opts: po }, pcm.map((x) => x.buffer), (f) => { p.value = p0 + f * (0.4 - p0); });
  return image;
}

/** The loaded song's stems as the packer gets them (stretched, the static nodes baked in): { pcm, po (its options) }. */
async function songPcm(p, tell) {
  const { order, opts } = packOptions();
  let bufs = order.map((s) => s.buf);
  if (st.stretch === "stretched" && st.project > 0 && opts.tflags & G.T_GRID) { // pre-stretch to the project tempo
    const alpha = opts.bpm / st.project;
    bufs = [];
    for (const [i, s] of order.entries()) {
      tell(`stretching ${opts.names[i]} to ${st.project} bpm…`);
      const ch = [...Array(s.buf.numberOfChannels).keys()].map((c) => s.buf.getChannelData(c).slice());
      const drums = s.role === 0 && !$("mix").checked; // (drums have no pitch: a key shift leaves them as the stretch made them, every hit a copy)
      const { channels } = await work({ op: "stretch", channels: ch, alpha, semis: drums ? 0 : ST.shift(), mode: drums ? "wsola" : "pv" }, ch.map((x) => x.buffer),
        (f) => { p.value = 0.2 * (i + f) / order.length; });
      bufs.push({ length: channels[0].length, numberOfChannels: channels.length, getChannelData: (c) => channels[c] });
    }
    Object.assign(opts, { orig_bpm: opts.bpm, bpm: st.project, downbeat: Math.round(opts.downbeat * alpha), tflags: opts.tflags | G.T_STRETCH | ST.ratioFlags(ST.ratio()) });
  }
  const frames = Math.max(...bufs.map((b) => b.length)); // aligned: every stem padded to the longest
  const pcm = bufs.map((b) => pcmOf(b, frames));
  const { bake, ...po } = opts;
  if (bake.some(Boolean)) { // the baked nodes rendered into their stems by the engine's code, taken out of the records
    const wasm = await (await fetch(new URL("./render.wasm", import.meta.url))).arrayBuffer();
    for (const [i, m] of bake.entries()) {
      if (!m) continue;
      const hs = C.songCost([], costTable(), { lofi: order[i].lofi }).hs; // the engine's rate for this stem
      tell(`baking ${po.names[i]}: ${m} node${m > 1 ? "s" : ""} into the audio…`);
      const { result: r } = await work({ op: "bake", wasm, pcm: [pcm[i]], opts: { chains: [po.chains[i]], macros: [po.macros[i]], roles: [po.roles[i]],
        lofi: hs, mono: po.mono >> i & 1, bake: [m] } }, [pcm[i].buffer]);
      pcm[i] = r.pcm[0]; po.chains[i] = r.chains[0]; po.macros[i] = r.macros[0];
      if (!(r.mono & 1)) po.mono &= ~(1 << i);
    }
  }
  return { pcm, po };
}

/** Write a packed song to the card: progress 0.4..1. -> its catalog entry. */
async function sendImage(image, p) {
  say("up-status", `uploading ${fmtMiB(image.length)}…`);
  const e = await G.upload(S, st.link, image, (stage, done, total) => {
    p.value = stage === "write" ? 0.4 + 0.5 * done / total : stage === "verify" ? 0.9 + 0.08 * done / total : 0.98 + 0.02 * done;
    say("up-status", stage === "write" ? `writing ${fmtMiB(done * 512)} of ${fmtMiB(total * 512)}…` : stage === "verify" ? "verifying…" : "updating the catalog…");
  });
  p.value = 1;
  ST.uploaded(e);
  return e;
}

/** The upload's line states the upload (st.up.done); its note on the wash is what the card says now, from the function
 *  the card's line uses: a song with a baked wash that is on the card, and a set there that does not reach it (the set
 *  is not sent with a song). Drawn again at every read of the card, so it never holds a reason of before; none once the
 *  song is no longer on the card. just: the upload is this moment's (the catalog is read after it; the set is as it was). */
function upNote(just = false) {
  if (!st.up) return;
  if (!$("up-status").textContent.startsWith(st.up.done)) { st.up = null; return; } // (the line is another's now)
  const there = just || songs().some((x) => x.uid === st.up.uid);
  const note = st.up.baked && there ? SET.washReachNote(st.cardPads) : "";
  say("up-status", note ? `${st.up.done} ${note}` : st.up.done);
}

async function doUpload() {
  if (!st.link || busyNote("up-status")) return;
  { const { why } = speedState(); if (why) { say("up-status", `not uploaded: ${why}`, true); return; } }
  st.busy = "upload"; update();
  const p = $("progress");
  p.hidden = false; p.value = 0;
  try {
    const image = await packImage(p), e = await sendImage(image, p);
    st.up = { done: `uploaded "${e.title || "untitled"}" (${fmtMiB(e.len * 512)}).`, uid: e.uid, baked: !!(image[499] & 15) };
    say("up-status", st.up.done);
    upNote(true);
    $("first-ok").checked = false;
    await refresh();
  } catch (e) {
    say("up-status", `upload stopped: ${e.message}. ${e.catalogKept ? "the song list on the device is unchanged (the previous catalog is still in place)." : "check the song list after reconnecting."}`.toLowerCase(), true);
    await lost(e);
  } finally {
    st.busy = false; update();
  }
}

// ---- device ------------------------------------------------------------------------------------
/** The link carries one exchange at a time, so device work takes turns (st.busy = what runs).
 *  A click meanwhile says what it waits on: true = busy, the click is not taken. */
function busyNote(id) {
  if (st.busy) say(id, `still busy (${st.busy}): try again when it's done.`, true);
  return !!st.busy;
}
async function task(id, what, fn) {
  if (busyNote(id)) return;
  st.busy = what; update();
  try { await fn(); } finally { st.busy = false; update(); }
}

/** After a failed exchange: no device status = the link itself failed (timed out, closed, the port
 *  stopped taking data). Drop it so connect is offered again. true = dropped. */
async function lost(e) {
  if (!st.link || !(e instanceof S.InstallError) || e.status !== undefined) return false;
  await disconnect();
  await showLib();
  return true;
}

async function connect() {
  if (busyNote("lib-status")) return;
  st.busy = "connecting"; update();
  try {
    const usb = { usbVendorId: S.USB_VID, usbProductId: S.USB_PID };
    const port = (await navigator.serial.getPorts()).find((p) => { const i = p.getInfo(); return i.usbVendorId === usb.usbVendorId && i.usbProductId === usb.usbProductId; })
      ?? await navigator.serial.requestPort({ filters: [usb] });
    await port.open({ baudRate: 115200, bufferSize: 65536 });
    st.transport = S.serialTransport(port);
    st.link = new S.Link(st.transport);
    await st.link.resync();
    const inf = await S.info(st.link);
    S.needSongs(inf);
    st.tune = inf.proto >= 5;
    say("lib-status", `installer ${inf.version} connected.`);
    if (!st.tune) say("tune-status", `installer ${inf.version} can't reach the tuning record; update it (0.6.0 or later).`, true);
  } catch (e) {
    await disconnect();
    say("lib-status", `can't connect: ${e.message}`.toLowerCase(), true);
  } finally {
    st.busy = false; update();
  }
  if (st.link) await task("lib-status", "library read", refresh);
  if (st.link && st.tune) await tuneRead();
}

async function disconnect() {
  // a port with a write stuck in it may never finish closing: don't wait on it for long
  try { await Promise.race([st.transport?.close(), new Promise((r) => setTimeout(r, 1000))]); } catch { /* gone */ }
  st.link = st.transport = st.lib = null;
  st.tune = false;
  sized();
}

// ---- device tuning (tune.mjs) ---------------------------------------------------------------------
const tuneId = (name) => `tune-${name}`;
const tuneValues = () => T.FIELDS.map(([name]) => { const s = $(tuneId(name)).value; return s === "" ? NaN : +s; });

// drawn as what each field sets (tunepanel.mjs), over a hidden input#tune-<name> per field
const tuneFields = () => tunePanel($("tune-fields"), tuneCheck);

function tuneShow(v) {
  T.FIELDS.forEach(([name], i) => { $(tuneId(name)).value = v[i]; });
}

/** After an edit: say why the device would refuse the values, if it would. */
function tuneCheck() {
  const why = T.problem(tuneValues());
  say("tune-status", why ? `can't write: ${why}.` : "edited. write to device to keep it.", !!why);
  update();
}

async function tuneRun(what, fn) {
  if (!st.link || busyNote("tune-status")) return;
  st.busy = `tuning ${what}`; update();
  try { await fn(); } catch (e) {
    say("tune-status", `${what} failed: ${e.message}.`, true);
    await lost(e);
  } finally { st.busy = false; update(); }
}

const tuneRead = () => tuneRun("read", async () => {
  const r = await T.read(S, st.link);
  tuneShow(r.values);
  say("tune-status", r.status === T.OK ? "the record on the device." : r.status === T.NONE ? "no record on the device: sp-1ll runs these defaults."
    : r.status === T.CLAMPED ? "the record had values out of range: shown clamped, as sp-1ll uses them (it double-flashes at its start)."
      : `the record on the device is refused (${r.why}): sp-1ll runs these defaults and double-flashes at its start.`, r.status === T.BAD);
});

const tuneWrite = () => tuneRun("write", async () => {
  await T.write(S, st.link, tuneValues());
  say("tune-status", "written and read back. sp-1ll uses it from its next start.");
});

const tuneReset = () => tuneRun("reset", async () => {
  await T.reset(S, st.link);
  tuneShow(T.defaults());
  say("tune-status", "record deleted: sp-1ll runs the defaults from its next start.");
});

function tuneExport() {
  const v = tuneValues();
  if (v.some((x) => !Number.isInteger(x))) return say("tune-status", "can't export: every field needs a whole number.", true);
  const a = Object.assign(document.createElement("a"), { download: "sp-1ll-tuning.json",
    href: URL.createObjectURL(new Blob([JSON.stringify(T.toJson(v), null, 1) + "\n"], { type: "application/json" })) });
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
}

async function tuneImport(file) {
  try {
    const v = T.fromJson(JSON.parse(await file.text()));
    tuneShow(v);
    const why = T.problem(v);
    say("tune-status", why ? `imported, but can't write: ${why}.` : "imported. write to device to keep it.", !!why);
  } catch (e) {
    say("tune-status", `can't import that file: ${e.message}.`, true);
  }
  update();
}

async function refresh() {
  if (!st.link) return;
  try {
    st.lib = await G.library(S, st.link);
    say("lib-status", st.lib.active === null ? "no song catalog on this card yet." : `${st.lib.entries.length} song${st.lib.entries.length === 1 ? "" : "s"} on the card.`);
  } catch (e) {
    st.lib = null;
    say("lib-status", (e.status === 6 ? "no usable card or song region." : `can't read the library: ${e.message}`).toLowerCase(), true);
    if (e.status === undefined) await disconnect();
  }
  sized(); // (the card's song region, as read)
  await showLib();
  if (st.lib) await ST.read();
  if (st.lib) await readCardSet();
}

/** The card's set, read with the catalog (its first block; the songs' headers are read there too, ST.read): its
 *  function + track mode in st.cardPads (undefined: no set on the card; null: it could not be read). With songs on the
 *  card that have a baked wash and a set that does not reach it, the card's status says so. */
async function readCardSet() {
  const e = st.lib.entries.find((x) => x.flags & G.F_SET);
  st.cardPads = undefined;
  if (e) { try { st.cardPads = SET.recordPads(await S.regionRead(st.link, e.start, 1)); } catch { st.cardPads = null; } }
  upNote();
  const baked = songs().filter((x) => ST.header(x.uid)?.bakes).length, note = baked ? SET.washReachNote(st.cardPads, baked) : "";
  if (note && !$("lib-status").classList.contains("error")) say("lib-status", `${$("lib-status").textContent} ${note}`);
}

/** Draws the library; resolves once the jams are read too (they use the link). */
function showLib() {
  const lib = st.lib;
  $("space").replaceChildren();
  $("songs").replaceChildren();
  if (!lib) return update();
  const sp = G.space(lib.entries, lib.info.data_end);
  for (const [k, v] of [["used", fmtMiB(sp.used)], ["free", fmtMiB(sp.free)], ["region", fmtMiB(sp.total)]])
    $("space").append(Object.assign(document.createElement("dt"), { textContent: k }), Object.assign(document.createElement("dd"), { textContent: v }));
  $("songs").replaceChildren(...lib.entries.map((e, i) => {
    const li = document.createElement("li");
    li.className = "row";
    const t = document.createElement("span");
    t.textContent = e.flags & G.F_SET ? `the set · ${e.len} blocks` : e.flags & G.F_JAM ? `the jam pool · ${fmtMiB(e.len * 512)}` : `${e.title || "untitled"}${e.artist ? " · " + e.artist : ""} · ${e.flags & G.F_NOGRID ? (e.bpm ? `${e.bpm.toFixed(1)} bpm, no grid` : "no grid") : `${e.bpm.toFixed(1)} bpm`} · ${G.keyName(e.key)} · ${fmtTime(e.duration)} · ${fmtMiB(e.len * 512)}`;
    t.dataset.case = "";
    const del = Object.assign(document.createElement("button"), { type: "button", textContent: "delete" });
    del.onclick = () => {
      if (del.dataset.armed !== "1") { del.dataset.armed = "1"; del.textContent = "delete: sure?"; return; }
      return task("lib-status", "delete", async () => {
        let err = null;
        try { await G.remove(S, st.link, i); } catch (x) { err = x; }
        if (!err) return refresh();
        if (!(await lost(err))) await refresh(); // the list as it is now; the error goes last so it stays
        say("lib-status", `delete failed: ${err.message}. ${err.status ? "the previous catalog is still in place." : st.link ? "" : "disconnected: connect again."}`.toLowerCase(), true);
      });
    };
    li.append(t, del);
    return li;
  }));
  showStale();
  showSet();
  return showJams();
}

// ---- jams (jam.mjs) ------------------------------------------------------------------------------
async function jamRun(what, fn) {
  if (!st.link || busyNote("jam-status")) return;
  st.busy = what; update();
  try { await fn(); } catch (e) {
    say("jam-status", `${what} failed: ${e.message}.`.toLowerCase(), true);
    await lost(e);
  } finally { st.busy = false; update(); }
}

const save = (name, bytes, type) => {
  const a = Object.assign(document.createElement("a"), { download: name, href: URL.createObjectURL(new Blob([bytes], { type })) });
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
};

async function showJams() {
  $("jams").replaceChildren();
  st.jams = null;
  if (!st.lib || !st.link) return update();
  try {
    st.jams = await J.jams(S, st.link);
  } catch (e) {
    say("jam-status", `can't read the jams: ${e.message}.`.toLowerCase(), true);
    return update();
  }
  const { pool, jams, read } = st.jams;
  say("jam-status", !pool ? "no jam pool on this card: make it to record jams." : jams.length ? `${jams.length} jam${jams.length === 1 ? "" : "s"} in the pool (${fmtMiB(pool.len * 512)}).` : "the pool is empty (sp-1ll formats it at its next start).");
  $("jams").replaceChildren(...[...jams].reverse().map((j) => {
    const li = Object.assign(document.createElement("li"), { className: "row" }), t = document.createElement("span");
    const lba = pool.start + j.start;
    const audio = !!(j.flags & J.J_AUDIO), file = `sp-1ll-${j.name.replace(/ /g, "-")}`;
    const other = j.ver !== J.PLAY_VER, otherNote = " recorded on another engine version: it may sound different now (on sp-1ll and here).";
    t.textContent = `${j.name} · ${j.flags & 1 ? "recovered" : fmtTime(j.dur * 0.002)}${j.flags & X.J_EDITED ? " · edited" : j.flags & J.J_OVERDUB ? " · overdub" : ""}${audio ? " · recording" : ""} · ${fmtMiB(j.len * 512)}${other ? " · other engine version" : ""}`;
    if (other) t.title = otherNote.trim();
    t.dataset.case = "";
    const dl = Object.assign(document.createElement("button"), { type: "button", textContent: "download" });
    dl.onclick = () => jamRun("download", async () => {
      save(`${file}.sp1ljam`, await read(lba, j.len), "application/octet-stream");
    });
    const wav = Object.assign(document.createElement("button"), { type: "button", textContent: "render wav" });
    wav.onclick = () => jamRun("render", async () => {
      say("jam-status", `reading ${j.name} and its songs…`);
      const blocks = await J.jamBlocks(read, lba, j.len);
      say("jam-status", `rendering ${j.name}…`);
      const wasm = await (await fetch(new URL("./render.wasm", import.meta.url))).arrayBuffer();
      const { pcm, adpcm, stats } = await J.renderJam(wasm, blocks, lba, j.len);
      save(`${file}.wav`, J.wavBytes(pcm), "audio/wav");
      let same = "";
      if (audio) { // the device's recording against the render, through the same encoder
        const d = J.firstDiff(J.jamAudio((i) => blocks.get(lba + i), j.len), adpcm);
        same = d < 0 ? " the recording is the render, byte for byte." : ` the recording differs from the render from ${fmtTime(d * 505 / 48000)}.`;
      }
      say("jam-status", (stats.bad ? `rendered, but ${stats.bad} of ${stats.checkpoints} checkpoints differ from the device's (it stepped the set list, or another tuning): the wav drifts from the first at ${fmtTime(stats.firstBad * 0.002)}.`
        : `rendered: ${stats.checkpoints} checkpoints match the device's.`) + same + (other ? otherNote : ""), !!stats.bad || other);
    });
    const ed = Object.assign(document.createElement("button"), { type: "button", textContent: "edit" });
    ed.onclick = () => jamRun("opening", async () => {
      say("jam-status", `reading ${j.name} and its songs…`);
      const blocks = await J.jamBlocks(read, lba, j.len), bytes = new Uint8Array(j.len * 512);
      for (let i = 0; i < j.len; i++) bytes.set(blocks.get(lba + i), i * 512);
      say("jam-status", `opening ${j.name}…`);
      const wasm = await (await fetch(new URL("./render.wasm", import.meta.url))).arrayBuffer();
      jeStop();
      st.je = { j, file, orig: bytes, hist: [], cur: (await work({ op: "jam-open", wasm, blocks, bytes })).result };
      say("jam-status", `${j.name} is open in the jam editor.`);
      say("je-status", `${j.name}: ${st.je.cur.stats.checkpoints} checkpoints, ${st.je.cur.stats.bad} differ.${other ? otherNote : ""}`, !!st.je.cur.stats.bad || other);
      say("je-warn", "");
      showEditor();
      $("jam-edit").scrollIntoView();
    });
    li.append(t, dl, wav, ed);
    if (audio) {
      const rec = Object.assign(document.createElement("button"), { type: "button", textContent: "recording wav" });
      rec.onclick = () => jamRun("recording", async () => {
        say("jam-status", `reading ${j.name}'s recording…`);
        const b = await read(lba, j.len), a = J.jamAudio((i) => b.subarray(i * 512, (i + 1) * 512), j.len);
        save(`${file}-recording.wav`, J.wavBytes(J.recordingPcm(a, j.dur * 96)), "audio/wav");
        say("jam-status", `${j.name}: ${fmtTime(a.length / 512 * 505 / 48000)} recorded.`);
      });
      li.append(rec);
    }
    return li;
  }));
  $("jam-pick").replaceChildren(...[["", "add a jam…"], ...[...jams].reverse().map((j) => [j.id, j.name])].map(([v, t]) => new Option(t, v)));
  for (const o of $("jam-pick").options) { const j = jams.find((x) => String(x.id) === o.value); if (j && !(j.flags & 1)) o.dataset.note = fmtTime(j.dur * 0.002); }
  update();
}

// ---- jam editor (jamedit.mjs, its session in the worker) ------------------------------------------
const BEAT0 = 24000; // frames a beat where the jam has no tempo (120 bpm)

/** "bar.beat" of jam block t (1-based), or the time where there is no tempo. */
function jeWhere(c, t) {
  const b = X.barAt(c, t);
  return b < 0 ? fmtTime(t * 0.002) : `${b + 1}.${Math.floor((c.M[t] - c.g0[t]) / c.beat[t] - b * c.bpb[t]) + 1}`;
}

function showEditor() {
  const je = st.je;
  $("jam-edit").hidden = !je;
  if (!je) return;
  const { gestures: gs, clock: c, events } = je.cur;
  $("je-title").textContent = `jam editor · ${je.j.name}${je.hist.length ? ` · ${je.hist.length} edit${je.hist.length === 1 ? "" : "s"}` : ""}`;
  $("je-gestures").replaceChildren(...gs.map((g, i) => {
    const li = Object.assign(document.createElement("li"), { className: "row" }), id = `je-g${i}`;
    const box = Object.assign(document.createElement("input"), { type: "checkbox", id });
    box.dataset.g = i;
    const l = Object.assign(document.createElement("label"), { htmlFor: id, textContent: `${jeWhere(c, events[g.first].t)} · ${g.label}${g.fader === undefined ? "" : " (no key held)"}` });
    li.append(box, l);
    return li;
  }));
  const names = ["mix (24-bit)", ...["slot 1", "slot 2", "slot 3", "slot 4", "chord", "send return", "master fx"]];
  if (!$("je-export").options.length) $("je-export").replaceChildren(...names.map((n, i) => new Option(n, i - 1)));
  $("je-undo").disabled = !je.hist.length;
}

const jeSel = () => [...document.querySelectorAll("#je-gestures input:checked")].map((b) => +b.dataset.g);

/** One editor step at a time; the worker re-performs and re-opens the jam. */
async function jeRun(what, fn) {
  if (!st.je) return;
  if (st.je.busy) return say("je-status", `still busy (${st.je.busy}): try again when it's done.`, true);
  st.je.busy = what;
  try { await fn(); } catch (e) { say("je-status", `${what} failed: ${e.message}.`.toLowerCase(), true); } finally { if (st.je) st.je.busy = false; }
}

/** An edit: the new events saved (re-recorded by the engine) and opened; undo keeps the last. */
const jeEdit = (what, f) => jeRun(what, async () => {
  const je = st.je, sel = jeSel(), before = je.cur.events, events = f(je.cur, sel);
  if (!events) return;
  say("je-status", `${what}: re-performing…`);
  const cur = (await work({ op: "jam-edit", events })).result;
  je.hist.push(je.cur.bytes);
  je.cur = cur;
  const lost = X.joined(before, events);
  say("je-warn", lost ? `${lost} gesture${lost === 1 ? " now runs" : "s now run"} into another: the device reads them as one, with another meaning (see the labels).` : "");
  say("je-status", `${what}: done. ${cur.stats.checkpoints} checkpoints.`);
  showEditor();
});

const jeNeed = (sel) => { if (!sel.length) say("je-status", "select gestures first.", true); return sel.length > 0; };
/** blocks for a number of beats at gesture g's place */
const jeBeats = (c, t, beats) => Math.round(beats * (c.beat[t] || BEAT0) / 96);

function jeStop() {
  if (st.jeSrc) { try { st.jeSrc.stop(); } catch { /* ended */ } st.jeSrc = null; }
}

const jePlay = () => jeRun("play", async () => {
  jeStop();
  const c = st.je.cur.clock, bar = Math.max(1, +$("je-bar").value || 1), bars = Math.max(1, +$("je-bars").value || 1);
  const at = X.barStart(c, bar - 1);
  if (at < 0) return say("je-status", `the jam has no bar ${bar}.`, true);
  const n = Math.ceil(bars * (c.bpb[at] || 4) * (c.beat[at] || BEAT0) / 96);
  const { pcm } = await work({ op: "jam-play", at, n });
  const ctx = st.jeCtx ??= new AudioContext({ sampleRate: RATE }), buf = ctx.createBuffer(2, pcm.length / 2, RATE);
  for (let ch = 0; ch < 2; ch++) { const d = buf.getChannelData(ch); for (let i = 0; i < d.length; i++) d[i] = pcm[2 * i + ch] / 32768; }
  const src = Object.assign(ctx.createBufferSource(), { buffer: buf, loop: $("je-loop").checked });
  src.connect(ctx.destination);
  src.start();
  st.jeSrc = src;
  say("je-status", `playing from bar ${bar}${src.loop ? `, ${bars} bars looped` : ""}.`);
});

function jeWire() {
  $("je-play").onclick = jePlay;
  $("je-stop").onclick = jeStop;
  $("je-close").onclick = () => { jeStop(); st.je = null; showEditor(); };
  $("je-quantize").onclick = () => jeEdit("quantize", ({ events, gestures: gs, clock }, sel) => {
    const g = $("je-grid").value, all = sel.length ? sel : gs.map((_, i) => i);
    return X.quantize(events, gs, all, clock, { div: parseInt(g, 10), triplet: g.endsWith("t"),
      strength: Math.min(100, Math.max(0, +$("je-strength").value)) / 100, swing: Math.min(75, Math.max(50, +$("je-swing").value)) / 100 });
  });
  $("je-move").onclick = () => jeEdit("move", ({ events, gestures: gs, clock }, sel) =>
    jeNeed(sel) && X.moveGestures(events, gs, sel, sel.map((i) => jeBeats(clock, events[gs[i].first].t, +$("je-beats").value))));
  $("je-dup").onclick = () => jeEdit("duplicate", ({ events, gestures: gs, clock }, sel) =>
    jeNeed(sel) && X.duplicateGestures(events, gs, sel, jeBeats(clock, events[gs[sel[0]].first].t, +$("je-beats").value)));
  $("je-delete").onclick = () => jeEdit("delete", ({ events, gestures: gs }, sel) => jeNeed(sel) && X.deleteGestures(events, gs, sel));
  $("je-trim").onclick = () => jeEdit("trim end", ({ events, clock }) => {
    const b = +$("je-end").value, t = b >= 1 ? X.barStart(clock, b - 1) : -1;
    if (t < 0) { say("je-status", "the end needs a bar of the jam.", true); return null; }
    return X.trimEnd(events, t);
  });
  $("je-undo").onclick = () => jeRun("undo", async () => {
    const je = st.je;
    if (!je.hist.length) return;
    je.cur = (await work({ op: "jam-open", bytes: je.hist.pop() })).result;
    say("je-warn", "");
    say("je-status", "undone.");
    showEditor();
  });
  $("je-save").onclick = () => save(`${st.je.file}${st.je.hist.length ? "-edited" : ""}.sp1ljam`, st.je.cur.bytes, "application/octet-stream");
  $("je-wav").onclick = () => jeRun("export", async () => {
    say("je-status", "rendering the tracks…");
    const { tracks } = await work({ op: "jam-tracks" }), k = +$("je-export").value;
    const name = k < 0 ? "mix" : tracks.names[k].replace(/ /g, "-");
    save(`${st.je.file}-${name}.wav`, X.wav24(k < 0 ? tracks.mix : tracks.tracks[k]), "audio/wav");
    say("je-status", `exported ${k < 0 ? "the mix" : tracks.names[k]} (48 khz, 24-bit).`);
  });
  $("je-send").onclick = () => jeRun("send back", async () => {
    const je = st.je;
    if (!je.hist.length) return say("je-status", "nothing edited: the jam is on the device already.", true);
    if (!st.jams?.pool) return say("je-status", "connect the installer first.", true);
    await jamRun("send back", async () => {
      const r = await X.sendBack(S, st.link, st.jams.pool, st.jams.read, je.cur.bytes, (d, n) => say("je-status", `sending: ${d} of ${n} blocks…`));
      say("je-status", `sent back as ${r.name}: select it on sp-1ll and play.`);
      await showJams();
    });
  });
}
jeWire();

const poolCreate = () => jamRun("making the pool", async () => {
  await J.createPool(S, st.link);
  say("jam-status", `jam pool made (${fmtMiB(J.POOL_DEFAULT * 512)}): sp-1ll records from its next start.`);
});

/** Pre-stretched songs on the device whose stretch tempo is not the project tempo. */
function showStale() {
  const stale = (st.lib?.entries || []).filter((e) => e.flags & G.F_STRETCH && Math.abs(e.bpm - st.project) > 0.005);
  $("stale").replaceChildren(...stale.map((e) => {
    const li = Object.assign(document.createElement("li"), { className: "row" }), t = document.createElement("span");
    t.textContent = `${e.title || "untitled"}: stretched to ${e.bpm.toFixed(2)} bpm. the device resamples it; to re-stretch, drop its stems again and upload.`;
    t.dataset.case = "";
    li.append(t);
    return li;
  }));
}

const SET_IDLE = ["connect the installer to upload the set.", "ready to upload the set."]; // the set's status with nothing done yet
function update() {
  const first = !!st.lib && st.lib.active === null;
  $("first").hidden = !first;
  $("refresh").hidden = !st.link;
  $("connect").textContent = st.link ? "connected" : "connect installer…";
  $("link-line").textContent = st.link ? "installer connected" : "no device link";
  $("connect").disabled = st.busy || !!st.link;
  const ready = st.stems.length && !stemError() && st.lib && !st.busy && (!first || $("first-ok").checked) && !ST.blocked();
  $("upload").disabled = !ready;
  const todo = st.queue.filter((s) => s.state !== "done" && !s.bad);
  $("batch-run").disabled = !todo.length || !st.lib || !!st.busy || (first && !$("first-ok").checked);
  $("batch-run").textContent = todo.length && todo.every((s) => s.state === "failed") ? "retry failed" : "upload the queue";
  $("batch-cancel").disabled = st.busy !== "folder";
  heavyShow();
  $("set-upload").disabled = !st.lib || st.busy || (first && !$("first-ok").checked);
  if (SET_IDLE.includes($("set-status").textContent)) say("set-status", SET_IDLE[st.lib ? 1 : 0]);
  $("item-add").disabled = !songs().length;
  $("jam-add").disabled = !st.jams?.jams.length;
  $("pool-create").disabled = !st.jams || !!st.jams.pool || st.busy;
  const tuneReady = !!st.link && st.tune && !st.busy;
  $("tune-read").disabled = $("tune-reset").disabled = !tuneReady;
  $("tune-write").disabled = !tuneReady || !!T.problem(tuneValues());
  if (!tuneReady) { $("tune-reset").dataset.armed = ""; $("tune-reset").textContent = "reset"; }
  for (const id of ["tap", "x2", "half", "bpm"]) $(id).disabled = !st.stems.length;
  for (const id of ["db-beat-", "db-beat+", "db-ms-", "db-ms+", "bpb"]) $(id).disabled = !st.stems.length || !st.match || !st.bpm;
  if (!st.busy && !$("up-status").classList.contains("error") && !/^uploaded/.test($("up-status").textContent))
    say("up-status", ready ? "ready." : !st.lib ? "connect the installer first." : !st.stems.length ? "load stems first." : first && !$("first-ok").checked ? "acknowledge the warning above first." : "fix the stems first.");
}

// ---- heavy song (chains.mjs songCost: the device's cost table at the song's start) ---------------
function heavyShow() {
  const sl = slots();
  const w = sl.length ? C.heavyLine(C.songCost(sl.map((x) => played(x).chain), costTable(), costOpts()), costTable()) : "";
  RK.meter();
  PV.touch(); // previewing: the edit reaches the engine
  SM.show();
  say("heavy", w, !!w);
  $("heavy").hidden = !w;
  return w;
}

// ---- a folder of songs (batch.mjs): each one through the steps above, in turn -------------------
const desktop = location.protocol === "app:";
let qCancel = false;

function showQueue() {
  $("batch").replaceChildren(...st.queue.map((s) => {
    const li = Object.assign(document.createElement("li"), { className: "row" });
    const what = s.kind === "stems" ? s.files.map((f) => G.ROLES[f.role]).join(", ") : s.split ? "mix, split first" : "mix";
    const name = Object.assign(document.createElement("span"), { textContent: `${s.name} · ${what}` });
    const state = Object.assign(document.createElement("span"), { className: s.state === "failed" ? "mono" : "muted mono", textContent: s.why ? `${s.state}: ${s.why}` : s.state });
    name.dataset.case = state.dataset.case = "";
    li.append(name, state);
    return li;
  }));
  update();
}

const splitChoice = () => { for (const s of st.queue) if (s.kind === "mix" && s.state !== "done") s.split = desktop && $("batch-split").checked; };

function loadFolder(entries) {
  if (st.busy === "folder") return say("batch-status", "still busy (folder): cancel it first.", true);
  st.queue = B.group(entries);
  splitChoice();
  say("batch-status", st.queue.length ? `${st.queue.length} song${st.queue.length === 1 ? "" : "s"} found.` : "no audio files in that folder.", !st.queue.length);
  showQueue();
}

/** A device step of the queue: a lost link stops the queue. */
async function dev(fn) {
  try { return await fn(); } catch (e) { if (await lost(e)) e.stop = true; throw e; }
}

async function runQueue() {
  if (!st.link || busyNote("batch-status")) return;
  st.busy = "folder"; qCancel = false; update();
  const p = $("progress");
  p.hidden = false;
  say("batch-status", "running…");
  let out;
  try {
    out = await B.run(st.queue, {
      split: async (s) => {
        const files = await SP.split(s.files[0].file, (l) => say("stem-status", `splitting ${s.name}: ${l}`.toLowerCase()));
        return files.map((file, role) => ({ file, role })); // drums, bass, other, vocals
      },
      prepare: async (s, files) => { // as a person would: load, detect, the defaults and the lo-fi row above, pack
        st.stems.length = 0;
        Object.assign(st, { bpm: 0, bpmHand: false, downbeat: 0, dbHand: false, key: "auto", match: $("match-default").checked });
        $("mix").checked = files.length === 1 && s.kind === "mix";
        $("title").value = s.name.slice(0, 28);
        await addFiles(files.map((f) => f.file), files.map((f) => f.role));
        p.value = 0;
        return { image: await packImage(p), heavy: heavyShow() };
      },
      library: () => dev(() => G.library(S, st.link)),
      upload: (image) => dev(() => sendImage(image, p)),
      changed: showQueue,
      cancelled: () => qCancel,
    });
  } finally { st.busy = false; update(); }
  const n = (f) => st.queue.filter(f).length, failed = n((s) => s.state === "failed");
  const tally = `${n((s) => s.state === "done" && s.why !== "already on the card")} uploaded, ${n((s) => s.why === "already on the card")} already on the card, ${failed} failed.`;
  say("batch-status", out === "card full" ? `the card is full: stopped. ${tally} delete songs, then retry.` : out === "cancelled" ? `cancelled. ${tally}`
    : out === "stopped" ? `the link is gone: connect again, then retry. ${tally}` : tally, out !== "done" || failed > 0);
  if (n((s) => s.state === "done")) $("first-ok").checked = false;
  if (st.link) await task("lib-status", "library read", refresh);
}

function queueCancel() {
  qCancel = true;
  if (desktop && st.queue.some((s) => s.state === "splitting")) SP.cancel().catch(() => {});
  say("batch-status", "cancelling after this step…");
}

// ---- wiring ------------------------------------------------------------------------------------
hardware();
tuneFields();
fillKeys();
// the view: simple hides the advanced containers (rack.css [data-view=simple]) and unsets nothing; kept in this browser.
// a warning hidden with its container lights the key by the switch, which opens advanced
function setView(v) {
  document.body.dataset.view = v;
  try { localStorage.setItem("sp1ll-view", v); } catch { /* no storage: not kept */ }
  for (const b of $("view").children) b.setAttribute("aria-pressed", b.dataset.v === v);
  viewWarn();
}
function viewWarn() {
  const cpu = $("cpu-warn"), m = $("view-warn");
  const e = document.body.dataset.view !== "simple" ? null : cpu && !cpu.hidden ? cpu
    : [...document.querySelectorAll(".adv .status.error")].find((x) => x.textContent.trim() && !x.closest("[hidden]"));
  const what = !e ? "" : e === cpu ? "cpu budget" : e.id === "chain-warn" ? "chain warning" : `${e.closest("[aria-label]")?.ariaLabel || "advanced"} warning`;
  m.title = e ? e.textContent.trim() : "";
  if (m.hidden === !what && m.lastChild.textContent === what) return; // the observer below sees these writes too
  m.hidden = !what; m.lastChild.textContent = what;
}
for (const b of $("view").children) b.onclick = () => setView(b.dataset.v);
$("view-warn").onclick = () => { setView("advanced"); $("view").lastChild.focus(); };
setView((() => { try { return localStorage.getItem("sp1ll-view"); } catch { return null; } })() === "advanced" ? "advanced" : "simple");
new MutationObserver(viewWarn).observe(document.body, { subtree: true, childList: true, characterData: true, attributes: true, attributeFilter: ["class", "hidden"] });
$("tune-read").onclick = tuneRead;
$("tune-write").onclick = tuneWrite;
$("tune-reset").onclick = () => {
  const b = $("tune-reset");
  if (b.dataset.armed !== "1") { b.dataset.armed = "1"; b.textContent = "reset: sure?"; return; }
  b.dataset.armed = ""; b.textContent = "reset";
  tuneReset();
};
$("tune-export").onclick = tuneExport;
$("tune-import").onchange = (e) => { if (e.target.files[0]) tuneImport(e.target.files[0]); e.target.value = ""; };
if (!("serial" in navigator)) { $("unsupported").hidden = false; $("connect").disabled = true; }
const queueBusy = () => st.busy === "folder" && (say("stem-status", "the folder queue is running: cancel it first.", true), true);
$("files").onchange = (e) => { if (!queueBusy()) addFiles(e.target.files); e.target.value = ""; };
// a drop anywhere: a folder goes to the queue, files to the stems; one file on a column's stem replaces that stem in its role
const drop = document.body;
drop.addEventListener("dragover", (e) => { e.preventDefault(); drop.classList.add("dragging"); });
drop.addEventListener("dragleave", (e) => { if (!e.relatedTarget) drop.classList.remove("dragging"); });
drop.addEventListener("drop", async (e) => {
  e.preventDefault();
  drop.classList.remove("dragging");
  const dirs = [...e.dataTransfer.items].map((i) => i.webkitGetAsEntry?.()).filter((x) => x?.isDirectory);
  if (!dirs.length && !e.dataTransfer.files.length) return; // a drop that carries no file is not a load
  if (!dirs.length) {
    if (queueBusy()) return;
    const col = e.target.closest?.("#rack .col4"), x = col && !$("mix").checked && slots()[+col.dataset.i];
    if (x && e.dataTransfer.files.length === 1) { st.stems.splice(st.stems.indexOf(x.s), 1); addFiles(e.dataTransfer.files, [x.role]).catch(() => {}); return; }
    addFiles(e.dataTransfer.files);
    return;
  }
  const entries = [];
  for (const d of dirs) await B.walk(d, entries);
  loadFolder(entries);
});
$("folder").onchange = (e) => { loadFolder([...e.target.files].map((file) => ({ path: file.webkitRelativePath || file.name, file }))); e.target.value = ""; };
$("batch-split-row").hidden = !desktop;
$("batch-split").onchange = () => { splitChoice(); showQueue(); };
$("batch-run").onclick = runQueue;
$("batch-cancel").onclick = queueCancel;
$("mix").onchange = stemsChanged;
// split into stems (split.mjs, desktop studio only): the button turns into cancel while the host runs
let splitting = false;
$("split").onclick = async () => {
  if (splitting) return SP.cancel();
  splitting = true;
  $("split").textContent = "cancel split";
  say("stem-status", "splitting…");
  let files = null;
  try {
    files = await SP.split(st.stems[0].file, (l) => say("stem-status", `splitting: ${l}`.toLowerCase()));
  } catch (e) {
    say("stem-status", String(e.message || e).toLowerCase(), true);
  }
  splitting = false;
  $("split").textContent = "split into stems";
  if (files) { st.stems.length = 0; await addFiles(files); } // the 4 stems replace the mix
};
$("match").onchange = () => { st.match = $("match").checked; show(); };
$("match-default").onchange = () => setting("tempoMatch", $("match-default").checked).catch(() => {});
$("bpm").onchange = () => {
  const v = +$("bpm").value;
  if (v) setBpm(v); else { st.bpm = 0; st.bpmHand = false; show(); }
  $("bpm").value = st.bpm ? st.bpm.toFixed(2) : ""; // (a tempo out of 30..300 is not taken: the field shows the one in use)
};
$("tap").onclick = tap;
$("x2").onclick = () => setBpm(st.bpm * 2);
$("half").onclick = () => setBpm(st.bpm / 2);
$("db-beat-").onclick = () => nudge(-60 / st.bpm * RATE);
$("db-beat+").onclick = () => nudge(60 / st.bpm * RATE);
$("db-ms-").onclick = () => nudge(-RATE / 100);
$("db-ms+").onclick = () => nudge(RATE / 100);
$("bpb").onchange = () => { st.bpb = Math.max(1, Math.min(16, Math.round(+$("bpb").value) || 4)); show(); };
$("key").onchange = () => { st.key = $("key").value; show(); };
$("spd-pitch").onchange = () => setSpeeds(SPD.plan({ ...st.speeds, pitch: $("spd-pitch").value === "kept" }));
$("spd-method").onchange = () => setSpeeds(SPD.plan({ ...st.speeds, method: $("spd-method").value }));
$("stretch").onchange = () => { st.stretch = $("stretch").value; show(); sized(); };
$("project").onchange = () => {
  st.project = Math.max(0, Math.min(300, Math.round(+$("project").value * 100) / 100 || 0));
  $("project").value = st.project;
  st.stretch = st.project && st.match ? "stretched" : "original";
  keepQuick("projectTempo", st.project);
  showStale(); show(); sized();
};
$("chord-type").onchange = () => { st.chord = +$("chord-type").value; chordFields(); };
$("nt-mode").onchange = () => { st.ntMode = $("nt-mode").value; chordShow(); runNotes(); };
$("nt-thr").onchange = () => { $("nt-thr").value = Math.max(1, Math.min(7, Math.round(+$("nt-thr").value) || 4)); drawLanes(); };
$("nt-run").onclick = () => { for (const s of st.stems) s.an = null; runNotes(); };
$("preset-export").onclick = presetExport;
$("preset-import").onchange = (e) => { if (e.target.files[0]) presetImport(e.target.files[0]); e.target.value = ""; };
$("first-ok").onchange = update;
const keepQuality = () => { if ($("lofi").value !== "mix") keepQuick("quality", { lofi: $("lofi").value, bits: $("bits").value }); }; // (stems set apart are a song's own, not a setting)
$("lofi").onchange = () => { if ($("lofi").value !== "mix") for (const s of st.stems) s.lofi = +$("lofi").value; keepQuality(); RK.draw(); update(); sized(); }; // all stems
$("bits").addEventListener("change", keepQuality);
$("upload").onclick = doUpload;
$("connect").onclick = connect;
$("refresh").onclick = () => task("lib-status", "library read", refresh);
$("scene-add").onclick = () => { st.set.scenes.push({ slots: [0, 1, 2, 3].map(slot0), bpm: 0, lead: -1, loop: 0, lanes: [-1, -1, -1, -1] }); setChanged(); };
$("item-add").onclick = () => { const uid = +$("item-pick").value; if (uid) { st.set.items.push({ kind: "song", uid }); setChanged(); } };
$("sep-add").onclick = () => { st.set.items.push({ kind: "none" }); setChanged(); };
$("jam-add").onclick = () => { const id = +$("jam-pick").value; if (id) { st.set.items.push({ kind: "jam", id }); setChanged(); } };
$("set-upload").onclick = setUpload;
$("pool-create").onclick = async () => { await poolCreate(); if (st.link) await task("jam-status", "library read", refresh); };
$("set-export").onclick = setExport;
$("set-import").onchange = (e) => { if (e.target.files[0]) setImport(e.target.files[0]); e.target.value = ""; };
setting("set").then((v) => { if (v && Array.isArray(v.lanes)) st.set = { ...set0(), ...v }; showSet(); }).catch(() => showSet());
$("title").oninput = () => RK.draw();
RK.init({ slots, cost: costTable, opts: costOpts, played, setStemLofi, set: () => st.set, setChanged,
  setChain: (s, c) => setChain(s, c), resetChain: (s) => { s.chain = new Uint8Array(48); showChains(); }, presets: allPresets,
  savePreset, applyPreset, song: songInfo, trim: setTrim, edited: heavyShow });
// ---- the preview (preview.mjs): the upload's image through the device's engine ----
/** What the stems' audio in the image depends on (all of the packing but the chains and macros of unbaked stems): the
 *  same key, an edit is a new header; another, a repack. */
/** The preview's keys: sound, what the stems' and the bakes' encoded audio depends on; key, that and the note track
 *  (a stem's analysis lands when it is done, long after the song is there: it changes the notes alone); notes, the
 *  note track as song.mjs withNotes takes it. */
function previewKeys() {
  const { order, opts } = packOptions(), { chains, macros, notes, notes_cents, ...rest } = opts;
  const sound = JSON.stringify({ ...rest, stems: order.map((s) => [s.buf.length, s.buf.numberOfChannels, s.name]),
    wash: st.wash.on && st.wash.group & washMask() ? [st.wash.group, st.wash.amt, WA.cutOf(st.wash), st.wash.levels] : null,
    speeds: st.speeds.steps.length ? [st.speeds.steps, st.speeds.pitch, st.speeds.pitch ? st.speeds.method : null] : null, // (the baked speeds are in the image)
    stretch: st.stretch, project: st.project, baked: rest.bake.map((m, i) => (m ? [[...chains[i]], macros[i] ? [...macros[i]] : null] : null)) });
  return { sound, key: sound + JSON.stringify([(notes || []).map((t) => (t ? [...t] : null)), notes_cents]), notes: { notes, notes_cents, bpm: opts.bpm, tflags: opts.tflags } };
}
const audioKey = () => previewKeys().key;
/** The image's header with the unbaked stems' chains and macros as they are now (a baked stem's are the bake's). */
function previewHeader(image) {
  const { opts } = packOptions(), h = image.slice(0, G.BLOCK), z = new Uint8Array(48);
  opts.bake.forEach((m, i) => {
    if (m || i > 3) return;
    h.set(opts.chains[i] || z, 200 + 48 * i);
    h.set([...(opts.macros[i] || z)].slice(0, 25), 392 + 25 * i);
  });
  new DataView(h.buffer).setUint32(508, G.crc32(h.subarray(0, 508)), true);
  return h;
}
/** The preview's image, kept while nothing that feeds it has changed (the same stems, the same audio key, the same
 *  wash key): a play after a stop is the kept one, and a press while it packs waits for that pack, not a second one.
 *  A pack can't be stopped; one whose song has changed since is left to end unheard. */
let previewPack = null; // { key, sound, stems, wash, made: a promise of { image, key, frames } }
let previewSay = () => {}; // the line of the preview start that waits for the pack (the last one to ask)
function previewImage(say = () => {}) {
  previewSay = say;
  const { key, sound, notes } = previewKeys(), stems = st.stems.map((s) => s.buf), wash = washKey(), kept = previewPack;
  const same = kept && kept.sound === sound && kept.wash === wash && kept.stems.length === stems.length && kept.stems.every((b, i) => b === stems[i]);
  if (same && kept.key === key) return kept.made;
  // only the note track is another (an analysis landed): the kept image with the new one put in, nothing baked or encoded again
  const made = same ? kept.made.then(({ image, frames }) => ({ image: G.withNotes(image, notes), key, frames }))
    : packImage({ value: 0 }, (t) => previewSay(t)).then((image) => ({ image, key, frames: G.parseSongHeader(image).frames }));
  previewPack = { key, sound, stems, wash, made };
  made.catch(() => { if (previewPack?.made === made) previewPack = null; }); // (a pack that failed is not kept)
  return made;
}
PV.init({
  pack: previewImage,
  audioKey, header: previewHeader, tune: () => T.pack(costTable()), faders: RK.liveFaders,
  // the wash's layer as the set has it: the entry, what the devices are on, and the plate's scenes when the set says so
  wash: () => { try { return SET.setRecord({ settings: { wash: washSet(st.set.settings.wash) } }).slice(0, 512); } catch { return null; } },
  // the set's settings as the device takes them (Function + Track's mode, the brake, the rocker); no lanes, and not the
  // project tempo. A song with a baked wash stays a granular set here whatever the set says: its layer is what is auditioned
  set: () => { try { const baked = st.wash.on && st.wash.group & washMask();
    return SET.setRecord({ settings: { ...st.set.settings, wash: washSet(st.set.settings.wash), ...(baked ? { pads: "granular" } : {}) } }).slice(0, 512); } catch { return null; } },
  frames: () => (st.stems.length ? Math.max(...st.stems.map((s) => s.buf.length)) : 0),
  barFrames: () => (st.match && st.bpm ? 60 / st.bpm * RATE * st.bpb : 0),
  ready: () => st.stems.length > 0 && !stemError(),
  onStat: RK.liveStat, onState: (on) => { if (on) WP.stop("the engine preview plays"); RK.preview(on); },
});
WP.init({
  granular: () => SET.padMode(st.set.settings.pads) === "granular", pads: () => SET.padMode(st.set.settings.pads) || "the device's default, chords",
  baked: () => { if (SET.padMode(st.set.settings.pads) === "granular") return false; st.set.settings.pads = "granular"; saveSet(); showSet(); return true; },
  get: () => st.wash, changed: () => { SM.show(); speedsSoon(); return setting("wash", st.wash).catch(() => {}); }, key: washKey, mask: washMask,
  frames: () => (st.stems.length ? Math.max(...st.stems.map((s) => s.buf.length)) : 0),
  grid: () => (st.match && st.bpm ? { beat: 60 / st.bpm * RATE, down: st.downbeat, bpb: st.bpb } : null), mark: (x) => { if (x !== waveAt) waveMark(x); },
  names: () => slots().map((x) => x.name), ready: () => st.stems.length > 0 && !stemError(),
  // the song's stems as packed (bytes), and the card's song region: what its catalog holds (read: known) of what it has room for
  size: washSize,
  cy: () => Object.fromEntries(T.FIELDS.map((f, i) => [f[0], costTable()[i]])), // the cost table by name (a mover's line counts from it)
  stopOther: () => PV.stop(),
  movers: () => st.set.settings.wash?.movers || [], setMovers: (list) => washOpt("movers", list.length ? list : undefined),
  presets: () => st.washPresets, savePresets: (p) => { st.washPresets = p; setting("washPresets", p).catch(() => {}); },
  inputs: async () => { const { pcm, po } = await songPcm({ value: 0 }, () => {}); return washStems(pcm, po); },
  // the baked speeds: the loaded song's plan, and the audition's stems at a pitch-kept step (as the upload makes them)
  speeds: () => st.speeds,
  keptInputs: async (step, tell) => { const { pcm, po } = await songPcm({ value: 0 }, () => {}); return keptWashStems(await keptStems(pcm, po, step, st.speeds.method, tell), po); },
  field, num, sel,
});
// ---- the summary (summary.mjs): the signal chain in words and the processor check, from what would be uploaded now ----
SM.init({
  ready: () => st.stems.length > 0 && !stemError(),
  song: () => {
    const { order, opts } = packOptions(), stretched = st.stretch === "stretched" && st.project > 0 && opts.tflags & G.T_GRID;
    const wash = st.wash.on && st.wash.group & washMask() ? { group: st.wash.group & washMask(), amt: st.wash.amt, levels: st.wash.levels.length } : null;
    return { opts, files: order.map((s) => s.name), bpm: stretched ? st.project : opts.bpm, wash };
  },
  set: () => ({ settings: { ...st.set.settings, project_bpm: st.project, wash: washSet(st.set.settings.wash) }, lanes: st.set.lanes }),
  tune: () => T.pack(costTable()),
});
$("wave").addEventListener("pointerdown", (e) => { const r = e.currentTarget.getBoundingClientRect(); if (!e.button && st.stems.length) WP.seek((e.clientX - r.left) / r.width); });
setting("wash").then((w) => { w = WP.kept(w); if (w?.levels?.length && w.devices) { st.wash = w; WP.show(); SM.show(); } }).catch(() => {});
setting("washPresets").then((p) => { if (p && typeof p === "object") { st.washPresets = p; WP.show(); } }).catch(() => {});
chordFields();
loadPresets();
Promise.all([setting("tempoMatch"), keptQuick("projectTempo"), keptQuick("quality")]).then(([v, pt, q]) => {
  if (typeof v === "boolean") { $("match-default").checked = v; st.match = v; }
  if (pt > 0) { st.project = pt; $("project").value = pt; }
  // the upload's lo-fi and bits as they were left (a song loaded before this is there keeps its own)
  if (q && !st.stems.length && ["0", "1", "2"].includes(String(q.lofi)) && ["16", "12", "8"].includes(String(q.bits))) { $("lofi").value = q.lofi; $("bits").value = q.bits; }
  show();
}).catch(() => show());
