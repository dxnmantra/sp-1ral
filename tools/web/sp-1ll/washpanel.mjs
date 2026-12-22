// SPDX-License-Identifier: Apache-2.0
// The wash plate: a song's baked wash, heard before it is baked. The audition runs the wash's own code live on the
// group's stems (wash-worklet.js), the other stems and the devices on top, one device's controls on the plate at a
// time; the sand view shows what the chain does to a grain (wash.mjs sandFrame). The page (page.mjs) owns the state.
// The plate's rows: the audition's transport (play, stop, a bar back / on, the position on the song's grid, the speed's
// steps) over its position strip; the presets, bake into the upload, the levels; the group (a column a stem: in the
// wash, muted for the listener); the wash fader over its stops, which are the level picker; the pages over the knobs.
import * as WA from "./wash.mjs";

const $ = (id) => document.getElementById(id);
const el = (tag, props = {}, ...kids) => { const e = Object.assign(document.createElement(tag), props); e.append(...kids); return e; };
const HOLD_MS = 300; // a scene key held past this is momentary
const TRACK = { 1: "space", 3: "color", 4: "ring" }; // a device's fader is its Track key's: the keyboard's 1, 3, 4 while the audition plays
const SPEEDS = [[0.5, "0.5"], [2 / 3, "0.67"], [0.75, "0.75"], [1, "1"], [4 / 3, "1.33"], [1.5, "1.5"], [2, "2"]]; // the device's steps (engine.c spd_tab)
/** The wash page's knobs, a named group a block: what the grains are, how they read the song, what stays, their pitch, how many clouds, the level's trim. */
const KNOBS = [["grains", ["size", "density", "spread"]], ["how it reads the song", ["scan", "head", "drift", "reverse"]], ["memory", ["feedback", "keep", "memory"]],
  ["pitch", ["octaves", "pitch", "tone"]], ["thickness", ["layers"]], ["level trim", ["gain"]]];

let ctx = null, ac = null, node = null, wasm = null;
/** at: the position, 0..1 of the song (kept while stopped); spd: the speed's step (SPEEDS); mute: the stems muted for the
 *  listener (a mask); only: "wash only", no dry part. The last three are the audition's alone: nothing of them is baked. */
const pv = { on: false, busy: false, page: "wash", level: 0, pos: 0, frames: 0, at: 0, spd: 3, mute: 0, only: false, hs: 1, t: 0, runs: 0, peak: [0, 0], held: {}, key: 0x40, error: "" };
export const state = () => pv;
const W = () => ctx.get();
const say = (t, error = false) => { const s = $("wash-status"); s.textContent = t; s.classList.toggle("error", error); };
/** The make-up's gains as the audio thread gets them: those of the washed stems, in their order. */
function washedGains() {
  const w = W(), none = new Uint8Array(WA.LEVELS);
  return mk.gains.map((g, i) => [g || none, WA.share(w.group, w.amt, i)]).filter(([, a]) => a > 0).map(([g]) => g);
}
const par = () => WA.washPar(W(), pv.key, undefined, pv.only, washedGains()); // (the key: the song's, as it was when the audition began)
const post = (m) => { if (pv.on) node.port.postMessage(m); };
const tell = () => { if (pv.on) node.port.postMessage({ op: "par", par: par() }); regain(); };

// ---- the make-up (wash.mjs measureGains), measured by a worker (wash-gains.js) -------------------
// What a gain depends on changed (a level's knobs, the cut curve, a stem's share): measured again once the
// knobs have rested MK_WAIT ms; until the answer is there the gains are the last ones, and the audio
// thread ramps to the new ones. One measure at a time: a change during one is measured after it.
const MK_WAIT = 150;
const mk = { worker: null, mark: "", stems: 0, gains: [], asked: "", id: 0, busy: false, again: false, timer: 0, waiting: null };

/** What the gains are measured from, as the worker gets it (and as a text: changed or not). */
function gainQuery() {
  const w = W(), levels = w.levels.map((l) => ({ ...l, gain: 0 })); // (a level's gain knob is on top of the make-up)
  const shares = [...Array(mk.stems).keys()].map((i) => WA.share(w.group, w.amt, i));
  return { wash: { levels, cut: WA.cutOf(w) }, shares };
}

function measureNow() {
  if (mk.busy) { mk.again = true; return; }
  const q = gainQuery();
  mk.asked = JSON.stringify(q);
  mk.busy = true;
  mk.worker.postMessage({ op: "gains", id: ++mk.id, ...q });
}

function gainsBack({ data: m }) {
  mk.busy = false;
  if (m.error) {
    mk.asked = ""; // (nothing measured: asked again at the next change or play; meanwhile no make-up)
    failed(m.error);
  } else {
    mk.gains = m.gains;
    pv.gainMs = m.ms; // (how long the measure took)
    if (pv.on) node.port.postMessage({ op: "par", par: par() });
  }
  mk.waiting?.(); mk.waiting = null;
  if (mk.again) { mk.again = false; regain(); }
}

/** After a change: measure again if what the gains depend on is not what was last asked. */
function regain() {
  if (!mk.worker || !pv.on) return;
  clearTimeout(mk.timer);
  mk.timer = setTimeout(() => { if (pv.on && JSON.stringify(gainQuery()) !== mk.asked) measureNow(); }, MK_WAIT);
}

/** A number that tells one set of pieces from another (the same stems played again: nothing to measure). */
function piecesMark(segs, hs) {
  let h = hs + 1;
  for (const seg of segs.flat()) for (let i = 0; i < seg.length; i++) h = (Math.imul(h, 31) + seg[i]) | 0;
  return `${segs.map((x) => x.length)}:${h}`;
}

/** The stems about to play (at the engine's rate): their pieces to the worker, and the gains measured before the
 *  first frame, as a bake has them from its first frame. */
async function firstGains(pcm, hs, wasmBytes) {
  const fresh = !mk.worker;
  if (fresh) {
    mk.worker = new Worker(new URL("./wash-gains.js", import.meta.url), { type: "module" });
    mk.worker.onmessage = gainsBack;
    mk.worker.onerror = (e) => gainsBack({ data: { error: e.message || "the levels' measure stopped" } });
  }
  const answer = () => new Promise((res) => { mk.waiting = res; });
  if (mk.busy) await answer(); // (a measure of the stems before is on its way: its answer first)
  const segs = pcm.map((p) => WA.gainSegments(p, hs)), mark = piecesMark(segs, hs);
  if (mark === mk.mark && JSON.stringify(gainQuery()) === mk.asked) return;
  mk.mark = mark;
  mk.worker.postMessage({ op: "stems", wasm: fresh ? wasmBytes.slice(0) : undefined, segs, hs }, segs.flat().map((s) => s.buffer));
  mk.stems = pcm.length;
  mk.gains = []; mk.again = false;
  const done = answer();
  measureNow();
  await done;
}
// a change: heard at once (a few bytes to the audio thread, nothing made or reset there); kept a moment later
let keep = 0;
const washed = () => { const m = W().group & ctx.mask(); return (m & 1) + (m >> 1 & 1) + (m >> 2 & 1) + (m >> 3 & 1); };
// The settings' store is written a moment after the last change, and that write is not done when it returns: a
// reload inside the wait, or while it is on its way, would lose the change. So every change is also put down at
// once in PENDING (a write that is done when it returns); the store's write takes it away when it has landed, and
// a page that finds one at its start (kept()) has the change.
const PENDING = "sp-1ll.wash.pending";
let stamp = 0;
function putDown() {
  try { localStorage.setItem(PENDING, JSON.stringify(W())); } catch { /* no room, or no storage: the store's write is all there is */ }
}
async function store() {
  const mine = ++stamp;
  keep = 0;
  await ctx.changed();
  if (mine === stamp) { try { localStorage.removeItem(PENDING); } catch { /* as above */ } }
}
/** The wash as it is to be at the page's start: stored (the store's), or the change a reload cut off. */
export function kept(stored) {
  let w = null;
  try { w = JSON.parse(localStorage.getItem(PENDING) || "null"); } catch { /* not ours */ }
  if (!w?.levels?.length || !w.devices) return stored;
  keep = setTimeout(store, 0); // (into the store now)
  return w;
}
const changed = () => { tell(); info(); stamp++; putDown(); clearTimeout(keep); keep = setTimeout(store, 400); };

// Another page of this browser changed the wash: what it put down comes with the storage event and is taken here at
// once, whole, so the next change made here is on top of it and the store's last write has both. What remains: two
// pages changed within the same moment, before the event is there; then the later write stands alone.
function fromOtherPage(e) {
  if (e.key !== PENDING || !e.newValue) return;
  let theirs = null;
  try { theirs = JSON.parse(e.newValue); } catch { /* not ours */ }
  if (!theirs?.levels?.length || !theirs.devices) return;
  const mine = W();
  for (const k of Object.keys(mine)) delete mine[k];
  Object.assign(mine, theirs);
  pv.level = Math.min(pv.level, mine.levels.length - 1);
  show();
  sendMix();
}
addEventListener("storage", fromOtherPage);

/** The song's size changed outside the plate (a stem's lo-fi, the card read): the size line again. */
export function sized() { if ($("wash-info")) { pv.size = ctx.size?.(); info(); } }
function info() {
  const w = W(), n = w.levels.length, fr = pv.size?.frames ?? ctx.frames(), f = fr >> (pv.size?.hs ?? pv.hs), ws = washed(), mib = (b) => (b / 1048576).toFixed(1), box = $("wash-info");
  // what the bakes cost: a track a washed stem and level; the song with them, the card's set with it, and what is left at this song's rate
  const bakes = Math.ceil(f / 505) * n * ws * 512, z = pv.size, song = (z?.stems || 0) + bakes + 1024, min = fr / 48000 / 60, left = z ? z.total - z.used - song : 0;
  const cap = n >= WA.maxLevels(ws) && n < WA.LEVELS ? ` · ${n} levels at most with ${ws} washed stems (${WA.TRACKS} tracks a song)` : "";
  box.classList.toggle("error", !!(w.on && ws && z && left < 0));
  box.textContent = !w.on ? "not baked" : !ws ? "no stem in the wash" : `${n} level${n > 1 ? "s" : ""} x ${ws} stem${ws > 1 ? "s" : ""} · bakes ${mib(bakes)} mib` +
    (z ? ` · song ${mib(song)} mib · ${z.known ? "set" : "an empty card"} ${mib(z.used + song)} of ${mib(z.total)} mib · ${left < 0 ? "more than the card's song region holds" : `${Math.floor(left / (song / min))} min left at this rate`}` : "") + cap;
}

/** The audition's audio died: said on the plate, and the next audition starts on a new one. */
function failed(why) {
  pv.error = String(why); pv.on = false;
  node?.disconnect(); node = null;
  show();
  say(`the audition stopped: ${pv.error}`.toLowerCase(), true);
}

/** why: said on the plate when the audition was playing and something else stopped it. */
/** The sand view n frames on at once (the tests do not wait for a grain's 40 s). */
export const fast = (n) => { pv.t += n; };
/** The wash's devices (the tests read them). */
export const devices = () => W().devices;
/** The wash (the tests read it). */
export const wash = () => W();

export async function stop(why = "") {
  if (!pv.on) return;
  pv.on = false; pv.note = why ? `the audition stopped: ${why}.` : "";
  node?.port.postMessage({ op: "stop" });
  await ac?.suspend();
  show();
}

/** Play from the position: the stems as the upload packs them, the group through the wash. */
export async function play() {
  if (pv.busy || !ctx.ready()) return;
  pv.busy = true; pv.note = ""; show();
  try {
    ctx.stopOther();
    say("getting the stems as the device plays them…");
    const { pcm, hs } = await ctx.inputs(), rate = 48000 >> hs;
    if (!ac || ac.sampleRate !== rate) {
      await ac?.close();
      ac = new AudioContext({ sampleRate: rate, latencyHint: "interactive" }); // the engine's rate: the browser brings it to the output's
      await ac.audioWorklet.addModule(new URL("./wash-worklet.js", import.meta.url));
      node = null;
    }
    wasm ||= await (await fetch(new URL("./render.wasm", import.meta.url))).arrayBuffer();
    const first = !node;
    if (first) {
      node = new AudioWorkletNode(ac, "sp1ll-wash", { numberOfInputs: 0, outputChannelCount: [2] });
      node.port.onmessage = ({ data: m }) => { if (m.error) return failed(m.error); pv.peak = m.peak; pv.runs++; if (!moving && pv.on) { pv.pos = m.pos; pv.at = m.pos / pv.frames; where(); } };
      node.onprocessorerror = (e) => failed(e.message || "the audio thread stopped");
      node.connect(ac.destination);
    }
    say("measuring the levels…");
    await firstGains(pcm, hs, wasm);
    pv.hs = hs; pv.frames = Math.max(...pcm.map((x) => x.length)) >> 1; pv.runs = 0; pv.error = ""; pv.key = ctx.key();
    pv.pos = Math.min(pv.frames - 1, Math.round(pv.at * pv.frames));
    node.port.postMessage({ op: "load", wasm: first ? wasm.slice(0) : undefined, stems: pcm, group: W().group, amt: W().amt, mute: pv.mute, hs, par: par(), at: pv.pos }, pcm.map((x) => x.buffer));
    node.port.postMessage({ op: "speed", r: SPEEDS[pv.spd][0] });
    await ac.resume();
    pv.on = true;
    say("playing: the group through the wash, the other stems and the devices on top.");
  } catch (e) {
    say(`can't play: ${e.message}`.toLowerCase(), true);
  } finally {
    pv.busy = false; show();
  }
}

/** A device's scene key: down swaps the scene at once; let go after a hold, it swaps back. */
function sceneKey(d, down) {
  const x = W().devices[d];
  if (down) { if (pv.held[d]) return; pv.held[d] = performance.now(); x.scene = x.scene ? 0 : 1; } else {
    const t0 = pv.held[d]; pv.held[d] = 0;
    if (!t0) return;
    if (performance.now() - t0 >= HOLD_MS) x.scene = x.scene ? 0 : 1;
  }
  changed();
  if (drag) for (const [inp, dd, k] of live) if (dd === d) { inp.value = x.scenes[x.scene ? 1 : 0][k]; inp._hw?.(); }
  show();
}
function trackKey(e, down) {
  if (!pv.on || !TRACK[e.key] || e.repeat || e.target.closest?.("input, select, textarea, [contenteditable]")) return;
  sceneKey(TRACK[e.key], down); e.preventDefault();
}

const hot = { key: "", until: 0 }; // the knob in the hand: its property in the picture a step brighter for half a second
const warm = (key) => { hot.key = `${pv.page}.${key}`; hot.until = performance.now() + 500; };
// a knob of the sound moved: the preset in use is marked as edited (its name in the menu, drawn at the next show)
const edited = () => { const w = W(); if (!w.edited) { w.edited = true; const o = $("wash-preset")?.selectedOptions[0]; if (o && !o.textContent.endsWith(" · edited")) { o.textContent += " · edited"; $("wash-preset")._hw?.(); } } };
/** The presets: the built-in ones, then the owner's (ctx.presets(): { name: preset }). */
const presets = () => new Map([...Object.entries(WA.PRESETS).map(([k, f]) => [k, f()]), ...Object.entries(ctx.presets?.() || {})]);
let over = ""; // the name a second "save as" may replace
/** What the audio thread mixes: the group, the amounts, the mutes. */
const sendMix = () => { const w = W(); pv.sent = { group: w.group, amt: w.amt && [...w.amt] }; post({ op: "mix", group: w.group, amt: w.amt, mute: pv.mute }); tell(); }; // (tell: the gains in the washed stems' order as it is now)
function presetRow() {
  const w = W(), all = presets(), own = ctx.presets?.() || {}, cur = all.has(w.preset) ? w.preset : "";
  // (the plate anew first: a fresh wash gets its stems' amounts there; then everything to the audio thread)
  const again = (levels) => { show(); changed(); sendMix(); if (levels) refill(); };
  const menu = ctx.sel([...(cur ? [] : [["", "no preset"]]), ...[...all.keys()].map((k) => [k, k === cur && w.edited ? `${k} · edited` : k])], cur,
    (k) => { if (!all.has(k)) return; const n = w.levels.length; WA.applyPreset(w, all.get(k), k); again(w.levels.length !== n); });
  menu.id = "wash-preset"; menu.ariaLabel = "wash preset";
  const tape = el("label", { className: "tape" }), nm = el("input", { type: "text", id: "wash-preset-name", maxLength: 24, placeholder: "name this wash", ariaLabel: "wash preset name" });
  tape.append(nm);
  const save = el("button", { type: "button", id: "wash-preset-save", textContent: "save as", onclick: () => {
    const k = nm.value.trim().toLowerCase();
    if (!k || Object.hasOwn(WA.PRESETS, k)) return say(k ? `"${k}" is a built-in preset: pick another name.` : "name the preset first.", true);
    if (Object.hasOwn(own, k) && over !== k) { over = k; return say(`"${k}" is there already: press save as again to replace it.`, true); }
    over = "";
    ctx.savePresets(Object.fromEntries([...Object.entries(own).filter(([n]) => n !== k), [k, WA.presetOf(w)]])); w.preset = k; w.edited = false; again(false); say(`saved as "${k}".`);
  } });
  const del = el("button", { type: "button", id: "wash-preset-del", textContent: "delete", disabled: !Object.hasOwn(own, cur), onclick: () => {
    ctx.savePresets(Object.fromEntries(Object.entries(own).filter(([n]) => n !== cur))); w.preset = ""; again(false); say(`"${cur}" deleted: the wash stays as it is.`);
  } });
  const reset = el("button", { type: "button", id: "wash-reset", textContent: "reset", ariaLabel: pv.page === "wash" ? "reset this level to the preset's" : `reset this ${pv.page} scene to the preset's`,
    onclick: () => { WA.resetPage(w, pv.page, pv.level, all.get(cur)); again(false); } });
  const all0 = el("button", { type: "button", id: "wash-reset-all", textContent: "reset all", ariaLabel: "reset the whole wash: levels, scenes, group",
    onclick: () => { const n = w.levels.length; for (const k of Object.keys(w)) delete w[k]; Object.assign(w, WA.washDef(4)); pv.level = 0; again(n !== 4); } });
  return [el("span", { className: "engr", textContent: "preset" }), menu, tape, save, del, reset, all0];
}

// ---- the transport: the position on the song's grid (ctx.grid(), in the loaded song's 48 kHz frames, as ctx.frames()) ----
let moving = false; // the strip is in the hand: the head is the pointer's, not the audio's
const bar = (g) => g.beat * g.bpb;
/** The audio thread starts again where it is, the grains' windows filled (a level more, a preset): a short fade, no new stems. */
const refill = () => post({ op: "seek", at: pv.pos });
/** The readouts: bar.beat (no grid: the time), the strip's head, the grid plate's marker, the speed's step. */
function where() {
  const g = ctx.grid(), L = ctx.frames(), o = pv.at * L, k = g ? Math.floor((o - g.down) / g.beat + 1e-6) : 0, s = o / 48000;
  $("wash-pos").textContent = !L ? "--" : g && o >= g.down - 1 ? `bar ${Math.floor(k / g.bpb) + 1}.${k % g.bpb + 1}` : // (before the first bar: the time)
    `${Math.floor(s / 60)}:${(s % 60).toFixed(1).padStart(4, "0")}`;
  const st = $("wash-strip");
  st.style.setProperty("--at", pv.at); st.setAttribute("aria-valuenow", Math.round(1000 * pv.at)); st.setAttribute("aria-valuetext", $("wash-pos").textContent);
  $("wash-play").setAttribute("aria-pressed", String(pv.on || pv.busy));
  for (const id of ["wash-play", "wash-stop", "wash-back", "wash-fwd"]) $(id).disabled = !ctx.ready() || (id === "wash-play" && pv.busy);
  if (g && g.down + (Math.floor((o - g.down) / bar(g) + 1e-6) + 1) * bar(g) > L - 1) $("wash-fwd").disabled = true; // the last bar: none to go on to
  $("wash-back").disabled ||= o <= 0;
  $("wash-speed").textContent = `speed x ${SPEEDS[pv.spd][1]}${pv.spd === 3 ? "" : " · listening only"}`;
  $("wash-slower").disabled = pv.spd === 0; $("wash-faster").disabled = pv.spd === SPEEDS.length - 1;
  ctx.mark?.(L ? pv.at : -1);
}
/** To x (0..1 of the song), on the bar nearest to it where the song has a grid (snap); playing: a short fade, the move, the wash there at once. */
export function seek(x, snap = true, tell = true) {
  const g = ctx.grid(), L = ctx.frames();
  if (!L) return;
  let o = Math.max(0, Math.min(1, x)) * L;
  if (g && snap) { o = g.down + Math.round((o - g.down) / bar(g)) * bar(g); while (o < 0) o += bar(g); while (o > L - 1 && o >= bar(g)) o -= bar(g); }
  pv.at = Math.max(0, Math.min(L - 1, o)) / L;
  if (pv.frames) pv.pos = Math.min(pv.frames - 1, Math.round(pv.at * pv.frames));
  if (tell) refill();
  where();
}
/** A bar back (from past a bar's first beat: to that bar's start) or on; with no grid, 4 s. */
function step(d) {
  const g = ctx.grid(), L = ctx.frames(), o = pv.at * L;
  if (!g) return seek((o + d * 4 * 48000) / L, false);
  const b = Math.floor((o - g.down) / bar(g) + 1e-6), into = o - g.down - b * bar(g);
  seek((g.down + (d > 0 ? b + 1 : into > g.beat ? b : b - 1) * bar(g)) / L);
}
function speed(d) {
  pv.spd = Math.max(0, Math.min(SPEEDS.length - 1, pv.spd + d));
  post({ op: "speed", r: SPEEDS[pv.spd][0] });
  where();
}
/** A strip under the pointer: on(x 0..1, the last) as it is dragged; the arrow keys call key(d). */
function strip(s, on, key) {
  const at = (e) => { const r = s.getBoundingClientRect(); return Math.max(0, Math.min(1, (e.clientX - r.left) / r.width)); };
  s.addEventListener("pointerdown", (e) => { if (e.button) return; s.setPointerCapture(e.pointerId); on(at(e), false); });
  s.addEventListener("pointermove", (e) => { if (s.hasPointerCapture(e.pointerId)) on(at(e), false); });
  for (const ev of ["pointerup", "pointercancel"]) s.addEventListener(ev, (e) => { if (s.hasPointerCapture(e.pointerId)) { s.releasePointerCapture(e.pointerId); on(at(e), true); } });
  s.addEventListener("keydown", (e) => { const d = { ArrowLeft: -1, ArrowDown: -1, ArrowRight: 1, ArrowUp: 1 }[e.key]; if (d) { key(d); e.preventDefault(); } });
}

// ---- the wash fader and its stops: dry at the bottom, level k at k / n (wash.h wash_xf); the stops are the level picker ----
/** The fader's place among the stops: [lower, upper] (0: dry), the same twice on a stop. */
function stops(w) {
  const n = w.levels.length, x = w.fader / 255 * n, near = Math.round(x);
  return Math.abs(x - near) < 0.02 ? [near, near] : [Math.floor(x), Math.ceil(x)];
}
/** The fader drawn: the strip's head, the stops lit (between two: the upper full, the lower dim), the level on the plate the upper one. */
function fader() {
  const w = W(), n = w.levels.length, [lo, hi] = stops(w), s = $("wash-fstrip"), box = $("wash-stops");
  s.style.setProperty("--at", w.fader / 255); s.setAttribute("aria-valuenow", w.fader);
  s.setAttribute("aria-valuetext", lo === hi ? (hi ? `level ${hi}` : "dry") : `${lo ? `level ${lo}` : "dry"} into level ${hi}`);
  if ($("wash-fader").value !== String(w.fader)) $("wash-fader").value = w.fader;
  if (box.childElementCount !== n + 1) box.replaceChildren(...[...Array(n + 1).keys()].map((k) => {
    const b = el("button", { type: "button", textContent: k ? String(k) : "dry", ariaLabel: k ? `level ${k}: the fader to it` : "dry: the fader to its bottom",
      onclick: () => { W().fader = Math.round(255 * k / W().levels.length); changed(); fader(); } });
    b.style.setProperty("--k", k / n);
    return b;
  }));
  [...box.children].forEach((b, k) => b.setAttribute("aria-pressed", k === hi ? "true" : k === lo ? "mixed" : "false"));
  const lv = Math.max(0, hi - 1);
  if (lv !== pv.level) { pv.level = lv; if (pv.page === "wash" && !drag) fields(); }
}
function setFader(v) { W().fader = Math.max(0, Math.min(255, Math.round(v))); changed(); fader(); }


const knob = (label, v, on, id) => { const x = ctx.num(v, 255, on); if (id) x.id = id; return ctx.field(label, x); };
/** The layers picker, laid out as the level picker: a dot a choice, its number under it; a cell of two columns, its name under it as a knob's. */
function layers(l, put) {
  const pick = el("span", { className: "choice dots", id: "wash-layers", role: "group", ariaLabel: "layers" }, ...[1, 2, 3, 4].map((n) => {
    const b = el("button", { type: "button", textContent: String(n), ariaLabel: `${n} layer${n > 1 ? "s" : ""}`, onclick: () => { put(n); fields(); } });
    b.setAttribute("aria-pressed", String(l.layers === n));
    return b;
  }));
  return el("div", { className: "row w2" }, el("label", { textContent: "layers" }), pick);
}
const kg = (...rows) => el("div", { className: "kg" }, ...rows);
const named = (name, ...rows) => el("div", { className: "kgn" }, el("span", { className: "engr", textContent: name }), kg(...rows));
function fields() {
  const w = W(), box = $("wash-fields"), d = pv.page;
  box.replaceChildren(); live = [];
  if (d === "wash") {
    pv.level = Math.min(pv.level, w.levels.length - 1);
    const l = w.levels[pv.level], put = (k) => (v) => { l[k] = v; l.ed = true; warm(k); edited(); changed(); };
    box.setAttribute("aria-label", `level ${pv.level + 1}`);
    $("wash-sound").textContent = `4 · the sound of level ${pv.level + 1} (the level the fader is on)`;
    box.append(...KNOBS.map(([name, ks]) => named(name, ...ks.map((k) => (k === "layers" ? layers(l, put(k)) : knob(k, l[k], put(k)))))));
    return;
  }
  const x = w.devices[d], sc = x.scenes[x.scene ? 1 : 0];
  box.setAttribute("aria-label", d);
  $("wash-sound").textContent = `4 · the sound of the ${d} (on the device: fader ${Object.keys(TRACK).find((k) => TRACK[k] === d)} with function held)`;
  const key = el("button", { type: "button", id: "wash-scene", textContent: "scene 2", ariaLabel: `${d}: scene 2 (hold: only while held)` });
  key.setAttribute("aria-pressed", String(!!x.scene));
  key.addEventListener("pointerdown", (e) => { key.setPointerCapture(e.pointerId); sceneKey(d, true); });
  for (const ev of ["pointerup", "pointercancel"]) key.addEventListener(ev, () => sceneKey(d, false));
  key.addEventListener("keydown", (e) => { if ((e.key === " " || e.key === "Enter") && !e.repeat) { sceneKey(d, true); e.preventDefault(); } });
  key.addEventListener("keyup", (e) => { if (e.key === " " || e.key === "Enter") { sceneKey(d, false); e.preventDefault(); } });
  const sk = el("div", { className: "row w2" }, el("label", { textContent: "tap: swap · hold: while held" }), el("div", { className: "keys" }, key));
  // (a knob writes the scene that sounds: a scene key in the middle of a drag moves the knobs to the other scene's values)
  live = WA.DEVICES[d].map((k) => { const f = knob(k, sc[k] ?? 0, (v) => { x.scenes[x.scene ? 1 : 0][k] = v; warm(k); edited(); changed(); }); return [f.querySelector("input"), d, k, f]; });
  box.append(kg(knob("amount", x.amount, (v) => { x.amount = v; changed(); }, "wash-amount"), sk), kg(...live.map((r) => r[3])));
}

/** Draw the plate from the state. */
export function show() {
  if (!ctx) return;
  if (drag) { late = true; return; } // a knob is held: the plate is drawn when it is let go (the control in the hand is not rebuilt)
  const w = W(), names = ctx.names(), top = $("wash-top");
  if (pv.len !== ctx.frames()) { pv.len = ctx.frames(); pv.at = 0; pv.pos = 0; } // another song: from its start
  const on = el("input", { type: "checkbox", id: "wash-on", checked: !!w.on, onchange: (e) => { w.on = e.target.checked; changed();
    // a baked wash is played from the granular layer: the set's pad mode goes there with it (the set plate changes it back)
    if (w.on && ctx.baked?.()) { pv.note = "bake on: the set's function + track is now granular, the wash's layer (the set plate changes it back). upload the set with the song."; say(pv.note); } } });
  const lv = ctx.sel([1, 2, 3, 4, 5, 6, 7, 8].slice(0, WA.maxLevels(washed())).map((n) => [n, String(n)]), w.levels.length, (n) => { w.levels = WA.relevel(w.levels, n); edited(); changed(); refill(); show(); });
  lv.id = "wash-levels";
  // bake: a setting (the next upload carries the wash's tracks), shown as a choice of two so it is not read as a key
  on.hidden = true;
  const bake = el("span", { className: "choice", id: "wash-bake", role: "group", ariaLabel: "bake the wash into the next upload" }, ...["off", "on"].map((t, i) => {
    const b = el("button", { type: "button", textContent: t, onclick: () => { if (!!w.on !== !!i) on.click(); show(); } });
    b.setAttribute("aria-pressed", String(!!w.on === !!i));
    return b;
  }));
  top.replaceChildren(el("div", { className: "keys" }, ...presetRow(), el("span", { className: "grp" }, el("span", { className: "engr", textContent: "bake" }), on, bake)));
  $("wash-depth").replaceChildren(el("span", { className: "grp" }, el("label", { htmlFor: "wash-levels", textContent: "levels" }), lv));
  // the group: a column a stem, named once; in the wash (baked so), muted for the listener (the audition's alone), and "wash only"
  const tick = (id, label, checked, f) => el("input", { type: "checkbox", id, ariaLabel: label, checked, onchange: (e) => f(e.target.checked) });
  const bit = (m, i, v) => (m & ~(1 << i)) | (v ? 1 << i : 0);
  const mix = sendMix;
  // a stem's amount: how much of it goes into the wash (the rest of it stays as it is). A wash that has none yet: drums and bass out, the others all in
  // (an amount goes by the stem's place and is kept with the wash: those of places with no stem now stay as they are, so
  // a page that starts with no stems, or a song of fewer, does not put them back to the default)
  if (!w.amt || names.some((_, i) => w.amt[i] === undefined)) {
    const first = (n, i) => (w.group ? (w.group >> i & 1) * 255 : /drum|bass/.test(n) ? 0 : 255);
    w.amt = [...Array(Math.max(names.length, w.amt?.length || 0)).keys()].map((i) => w.amt?.[i] ?? first(names[i], i));
    w.group = WA.groupOf(w.amt);
  }
  // (a stem more in the wash: the levels it leaves room for, 28 tracks a song)
  const fit = () => { const m = WA.maxLevels(washed()); if (w.levels.length > m) { w.levels = WA.relevel(w.levels, m); pv.level = Math.min(pv.level, m - 1); edited(); refill(); } };
  const amount = (n, i) => { const x = ctx.num(w.amt[i], 255, (v) => { const g = w.group; w.amt[i] = v; w.group = WA.groupOf(w.amt); if (w.group !== g) { fit(); if (drag) late = true; else queueMicrotask(() => { const id = document.activeElement?.id; show(); if (id) $(id)?.focus(); }); } changed(); mix(); tell(); }); x.id = `wash-g${i}`; x.dataset.knob = "amount"; x.ariaLabel = `${n}: its amount in the wash`; return x; };
  fit();
  pv.size = ctx.size?.(); // (read when the plate is drawn, not at every knob's step)
  const grp = $("wash-group");
  // (no stems: no rows named for columns that are not there, but their room kept: the group is as wide and as tall with nothing loaded)
  const row = (t) => el("span", { className: "engr rl", textContent: t, style: names.length ? "" : "visibility: hidden" });
  grp.replaceChildren(names.length ? el("span", { className: "rl" }) : el("span", { className: "muted", textContent: "a column a stem, once stems are loaded", style: "grid-column: 1 / -1" }), ...names.map((n) => el("span", { className: "engr", textContent: n })),
    row("in the wash"), ...names.map(amount),
    row("mute · listening only"), ...names.map((n, i) => tick(`wash-m${i}`, `${n}: muted in the audition (listening only, not baked)`, !!(pv.mute >> i & 1), (v) => { pv.mute = bit(pv.mute, i, v); mix(); })));
  cutShow();
  $("wash-only-slot").replaceChildren(tick("wash-only", "wash only: no dry part in the audition (listening only, not baked)", pv.only, (v) => { pv.only = v; tell(); }), el("label", { htmlFor: "wash-only", textContent: "wash only · listening only" }));
  const pages = el("span", { className: "choice", role: "group", ariaLabel: "device" }, ...WA.ORDER.map((d) => {
    const b = el("button", { type: "button", textContent: d, onclick: () => { pv.page = d; show(); } });
    b.setAttribute("aria-pressed", String(d === pv.page));
    return b;
  }));
  $("wash-pages").replaceChildren(pages);
  fader(); fields(); info(); where();
  if (!pv.on && !pv.busy && !$("wash-status").classList.contains("error")) say(pv.note || (ctx.ready() ? "play hears the wash live, before anything is baked." : "load stems first."));
}

let drag = false, late = false, live = [];
addEventListener("pointerdown", (e) => { drag = !!e.target.closest?.("#wash .knob"); }, true);
for (const ev of ["pointerup", "pointercancel"]) addEventListener(ev, () => { drag = false; if (late) { late = false; show(); } }, true);

// ---- the cut curve: what is taken out of what goes into the wash (wash.mjs CUT; render.h: the filter) ----
// A graph over the stems' columns, as wide as they are: frequency along it (20 Hz .. 20 kHz, by octaves), the cut
// down it (0 dB at the top, the floor at the bottom). The line is the filter's own response (cutDb of the numbers
// the renderer made of the points and the join: fitted to them, it passes through the points). A point is held and
// moved (the pointer; focused: the arrows, a semitone or a dB a step, delete takes it away); a double click on the
// graph adds one where the line is, on a point takes it away (2 .. 6 points). Under it the join.
const CUT_H = 96, CUT_PAD = 5; // the graph's height; the rows left above 0 dB and under the floor, and the columns left of 20 Hz and right of 20 kHz (rack.css: the ticks' places)
let cutEng = null, cutHeld = -1; // the renderer kept for the line (made at the first draw); the point in the hand or in focus
const cutX = (hz) => Math.log(hz / WA.CUT.LO) / Math.log(WA.CUT.HI / WA.CUT.LO);
const cutHz = (x) => WA.CUT.LO * (WA.CUT.HI / WA.CUT.LO) ** Math.max(0, Math.min(1, x));
const cutY = (db) => CUT_PAD + Math.max(0, Math.min(1, db / WA.CUT.FLOOR)) * (CUT_H - 1 - 2 * CUT_PAD);
const cutHs = () => pv.size?.hs ?? pv.hs;
const cutText = (p) => `${p.hz < 1000 ? Math.round(p.hz) : `${(p.hz / 1000).toFixed(p.hz < 10000 ? 2 : 1)} k`} hz · ${p.db <= WA.CUT.FLOOR ? "the floor" : `${p.db.toFixed(1)} db`}`;

/** The curve changed by f (the wash's own from now on: one kept before the curve had a low cut knob). */
function cutEdit(f) {
  const w = W(), cut = WA.cutOf(w);
  f(cut);
  w.cut = cut; delete w.lowcut;
  hot.key = "wash.cut"; hot.until = performance.now() + 500;
  edited(); changed(); tell();
  cutPlace();
}
/** Point i to hz and db: between its neighbors (CUT.APART apart), on the graph; near the top it is 0 dB, near the
 *  bottom the floor; and no further up or down from a neighbor than the filter follows (wash.mjs cutReach): the point
 *  stops there, it is not put where the line can't come. */
function cutMove(i, hz, db) {
  cutEdit((cut) => {
    const p = cut.pts, lo = i ? p[i - 1].hz * WA.CUT.APART : WA.CUT.LO, hi = i + 1 < p.length ? p[i + 1].hz / WA.CUT.APART : WA.CUT.HI;
    const half = Math.round(2 * db) / 2, at = { hz: Math.max(lo, Math.min(hi, hz)), db: half > -0.75 ? 0 : half < WA.CUT.FLOOR + 0.75 ? WA.CUT.FLOOR : half };
    for (const near of [p[i - 1], p[i + 1]]) if (near) at.db = Math.max(near.db - WA.cutReach(near, at), Math.min(near.db + WA.cutReach(near, at), at.db));
    p[i] = { hz: at.hz, db: Math.max(WA.CUT.FLOOR, Math.min(0, at.db)) };
  });
}
/** A point more at hz, where the line is; false: no room for one there, or there are 6. */
function cutAdd(hz) {
  const cut = WA.cutOf(W()), p = cut.pts, i = p.findIndex((q) => q.hz > hz), at = i < 0 ? p.length : i;
  const room = (!at || hz >= p[at - 1].hz * WA.CUT.APART) && (at === p.length || hz <= p[at].hz / WA.CUT.APART);
  if (p.length >= WA.CUT.MAX || !room || !cutEng) return false;
  const db = Math.max(WA.CUT.FLOOR, Math.min(0, Math.round(WA.cutDb(WA.cutFilter(cutEng, cut, cutHs()), hz, cutHs()))));
  cutEdit((c) => c.pts.splice(at, 0, { hz, db }));
  cutHeld = at; cutShow(); $("wash-cut-box").children[at + 1]?.focus();
  return true;
}
function cutRemove(i) {
  if (WA.cutOf(W()).pts.length <= WA.CUT.MIN) return;
  cutEdit((c) => c.pts.splice(i, 1));
  cutHeld = -1; cutShow();
}

/** The graph drawn: the grid (100 Hz, 1 kHz, 10 kHz; 12 dB a line), the filter's line up to what the song's rate holds, the points. */
function cutDraw() {
  const c = $("wash-cut"), g = c.getContext("2d"), wd = c.width, cut = WA.cutOf(W()), hs = cutHs();
  const led = getComputedStyle(c).getPropertyValue("--led-rgb").trim().split(/\s+/).map(Number);
  const ink = (k) => { g.fillStyle = `rgb(${led.map((v) => Math.round(v * k)).join(" ")})`; }; // (the sand view's: black and the LED at four strengths)
  const span = wd - 1 - 2 * CUT_PAD, col = (hz) => CUT_PAD + Math.round(cutX(hz) * span);
  g.fillStyle = "#000"; g.fillRect(0, 0, wd, CUT_H);
  ink(0.25);
  for (const hz of [100, 1000, 10000]) g.fillRect(col(hz), 0, 1, CUT_H);
  for (const db of [0, -12, -24, -36, -48]) for (let x = 0; x < wd; x += 4) g.fillRect(x, Math.round(cutY(db)), 1, 1);
  if (cutEng) {
    const f = WA.cutFilter(cutEng, cut, hs), top = (48000 >> hs) / 2;
    ink(1);
    for (let x = CUT_PAD, last = null; x <= CUT_PAD + span && cutHz((x - CUT_PAD) / span) < top; x++) {
      const db = WA.cutDb(f, cutHz((x - CUT_PAD) / span), hs), y = db < WA.CUT.FLOOR ? CUT_H - 1 : Math.round(cutY(db)); // (under the floor: the graph's last row)
      const from = last === null ? y : Math.min(y, last + Math.sign(y - last)), to = last === null ? y : Math.max(y, last + Math.sign(y - last));
      g.fillRect(x, Math.min(from, to), 1, Math.abs(to - from) + 1);
      last = y;
    }
  }
  cut.pts.forEach((p, i) => { // a point: a square at half strength with the graph's black in it; the one in the hand or in focus larger, full and whole
    const x = col(p.hz), y = Math.round(cutY(p.db)), held = i === cutHeld;
    g.fillStyle = "#000"; g.fillRect(x - 5, y - 5, 11, 11); // (the line and the grid kept off it)
    ink(held ? 1 : 0.5); g.fillRect(x - (held ? 4 : 3), y - (held ? 4 : 3), held ? 9 : 7, held ? 9 : 7);
    if (!held) { g.fillStyle = "#000"; g.fillRect(x - 2, y - 2, 5, 5); }
  });
}
/** The points' places to hold put where the points are, each saying its point; the readout; the graph drawn. */
function cutPlace() {
  const cut = WA.cutOf(W()), box = $("wash-cut-box");
  cut.pts.forEach((p, i) => {
    const h = box.children[i + 1];
    if (!h) return;
    h.style.left = `calc(${CUT_PAD}px + (100% - ${2 * CUT_PAD + 1}px) * ${cutX(p.hz)})`; h.style.top = `${cutY(p.db)}px`;
    h.setAttribute("aria-valuetext", cutText(p));
  });
  $("wash-cut-read").textContent = cut.pts[cutHeld] ? `point ${cutHeld + 1}: ${cutText(cut.pts[cutHeld])}` : `${cut.pts.length} points`;
  cutDraw();
}
/** A point's place to hold: dragged, moved by the arrows, taken away by a double click or delete. */
function cutHandle(i) {
  const box = $("wash-cut-box"), h = el("i", { className: "cp", tabIndex: 0, role: "slider", ariaLabel: `cut point ${i + 1}: drag, or the arrows; delete takes it away` });
  const to = (e) => { const r = box.getBoundingClientRect(); cutMove(i, cutHz((e.clientX - r.left - CUT_PAD) / (r.width - 1 - 2 * CUT_PAD)), WA.CUT.FLOOR * (e.clientY - r.top - CUT_PAD) / (CUT_H - 1 - 2 * CUT_PAD)); };
  h.addEventListener("pointerdown", (e) => { if (e.button) return; h.setPointerCapture(e.pointerId); drag = true; cutHeld = i; h.focus(); cutPlace(); });
  h.addEventListener("pointermove", (e) => { if (h.hasPointerCapture(e.pointerId)) to(e); });
  h.addEventListener("dblclick", (e) => { e.stopPropagation(); cutRemove(i); });
  h.addEventListener("focus", () => { cutHeld = i; cutPlace(); });
  h.addEventListener("blur", () => { if (cutHeld === i) { cutHeld = -1; cutPlace(); } });
  h.addEventListener("keydown", (e) => {
    const p = WA.cutOf(W()).pts[i], semis = { ArrowLeft: -1, ArrowRight: 1 }[e.key], dbs = { ArrowDown: -1, ArrowUp: 1 }[e.key];
    if (semis) cutMove(i, p.hz * 2 ** (semis / 12), p.db);
    else if (dbs) cutMove(i, p.hz, p.db + dbs);
    else if (e.key === "Delete" || e.key === "Backspace") cutRemove(i);
    else return;
    e.preventDefault();
  });
  return h;
}
/** The curve's part of the plate made: the graph as wide as the stems' columns, a place to hold a point, the join. */
function cutShow() {
  const w = W(), cut = WA.cutOf(w), box = $("wash-cut-box"), c = $("wash-cut");
  c.width = Math.max(64, Math.round(box.getBoundingClientRect().width)); c.height = CUT_H; // (rack.css: as wide as the stems' columns)
  for (const h of box.querySelectorAll(".cp")) h.remove(); // (the graph stays in place: a point in focus loses it here and draws)
  box.append(...cut.pts.map((_, i) => cutHandle(i)));
  const join = el("span", { className: "choice", id: "wash-cut-join", role: "group", ariaLabel: "how the curve goes from a point to the next" }, ...WA.CUT.JOINS.map((j) => {
    const b = el("button", { type: "button", textContent: j, onclick: () => { cutEdit((x) => { x.join = j; }); cutShow(); } });
    b.setAttribute("aria-pressed", String(j === cut.join));
    return b;
  }));
  $("wash-cut-keys").replaceChildren(el("span", { className: "grp" }, el("span", { className: "engr", textContent: "cut · join" }), join), el("span", { className: "engr mono", id: "wash-cut-read" }));
  cutPlace();
  if (!cutEng) cutEngine();
}
/** The renderer for the line: made once, then the graph drawn with it. */
let cutMaking = null;
function cutEngine() {
  cutMaking ||= fetch(new URL("./render.wasm", import.meta.url)).then((r) => r.arrayBuffer()).then((b) => WA.washEngine(b)).then((e) => { cutEng = e; cutDraw(); }).catch((e) => say(`the cut curve's line can't be drawn: ${e.message}`.toLowerCase(), true));
}

// the sand view: a cell a CSS pixel (2 on a narrow plate), over the plate's width; one putImageData a frame
let px = null, img = null, u32 = null;
function size() {
  const c = $("wash-sand"), cw = c.parentElement.clientWidth - 36, cell = cw < 480 ? 2 : 1, w = Math.max(64, Math.floor(cw / cell)), h = cell === 2 ? 224 : 448; // (36: the plate's padding)
  if (px && c.width === w && c.height === h) return;
  c.width = w; c.height = h; c.style.height = `${h * cell}px`;
  px = new Uint8Array(w * h); img = c.getContext("2d").createImageData(w, h); u32 = new Uint32Array(img.data.buffer);
}
function draw() {
  const c = $("wash-sand");
  size();
  const led = getComputedStyle(c).getPropertyValue("--led-rgb").trim().split(/\s+/).map(Number);
  const rgba = (k) => (255 << 24 | Math.round(led[2] * k) << 16 | Math.round(led[1] * k) << 8 | Math.round(led[0] * k)) >>> 0; // (little-endian)
  const pal = [0, 0.25, 0.5, 0.75, 1].map(rgba); // black and the LED at four strengths
  WA.sandFrame(WA.sandOf(W()), ++pv.t, c.width, c.height, pv.page, performance.now() < hot.until ? hot.key : "", px);
  for (let i = 0; i < px.length; i++) u32[i] = pal[px[i]];
  c.getContext("2d").putImageData(img, 0, 0);
  requestAnimationFrame(draw);
}

/** c: { get (the wash), changed (it was edited: keep it), key (the song's key byte), frames (the loaded song's, 48 kHz), grid: -> { beat, down (frames,
 *  as frames), bpb } or null, mark(x 0..1 or -1: the position, for the grid plate's marker), mask (bits of the stems
 *  there are), names (the stems in the upload's order), ready, stopOther, presets: -> the owner's presets { name: preset }, savePresets(them), inputs: async -> { pcm (the stems at the
 *  engine's rate), hs }, field, num, sel (the page's controls) }. */
export function init(c) {
  ctx = c;
  document.addEventListener("keydown", (e) => trackKey(e, true));
  document.addEventListener("keyup", (e) => trackKey(e, false));
  $("wash-play").onclick = () => (pv.on ? stop() : play());
  $("wash-stop").onclick = async () => { await stop(); pv.at = 0; pv.pos = 0; where(); };
  $("wash-back").onclick = () => step(-1); $("wash-fwd").onclick = () => step(1);
  $("wash-slower").onclick = () => speed(-1); $("wash-faster").onclick = () => speed(1);
  strip($("wash-strip"), (x, last) => { moving = !last; seek(x, true, last); }, step); // the head follows the pointer bar by bar; the audio moves once, at the drop
  strip($("wash-fstrip"), (x) => setFader(255 * x), (d) => setFader(W().fader + 8 * d));
  $("wash-fader").onchange = (e) => setFader(+e.target.value || 0);
  $("wash-cut").addEventListener("dblclick", (e) => { const r = e.target.getBoundingClientRect(); cutAdd(cutHz((e.clientX - r.left - CUT_PAD) / (r.width - 1 - 2 * CUT_PAD))); });
  // the graph follows the stems' columns' width (other stems, a narrower window, the plate's font arriving)
  new ResizeObserver(() => { const c = $("wash-cut"), wide = Math.max(64, Math.round($("wash-cut-box").getBoundingClientRect().width)); if (c.width !== wide) { c.width = wide; cutPlace(); } }).observe($("wash-cut-box"));
  show();
  requestAnimationFrame(draw);
}
