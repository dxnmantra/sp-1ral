// SPDX-License-Identifier: Apache-2.0
// The wash plate: a song's baked wash, heard before it is baked. The audition runs the wash's own code live on the
// group's stems (wash-worklet.js), the other stems and the devices on top, one device's controls on the plate at a
// time; the sand view shows what the chain does to a grain (wash.mjs sandFrame). The page (page.mjs) owns the state.
import * as WA from "./wash.mjs";

const $ = (id) => document.getElementById(id);
const el = (tag, props = {}, ...kids) => { const e = Object.assign(document.createElement(tag), props); e.append(...kids); return e; };
const HOLD_MS = 300; // a scene key held past this is momentary
const TRACK = { 1: "space", 3: "color", 4: "ring" }; // a device's fader is its Track key's: the keyboard's 1, 3, 4 while the audition plays

let ctx = null, ac = null, node = null, wasm = null;
const pv = { on: false, busy: false, page: "wash", level: 0, pos: 0, frames: 0, hs: 1, t: 0, runs: 0, peak: [0, 0], held: {}, key: 0x40, error: "" };
export const state = () => pv;
const W = () => ctx.get();
const say = (t, error = false) => { const s = $("wash-status"); s.textContent = t; s.classList.toggle("error", error); };
const par = () => WA.washPar(W(), pv.key); // (the key: the song's, as it was when the audition began)
const tell = () => { if (pv.on) node.port.postMessage({ op: "par", par: par() }); };
// a change: heard at once (a few bytes to the audio thread, nothing made or reset there); kept a moment later
let keep = 0;
const changed = () => { tell(); info(); clearTimeout(keep); keep = setTimeout(ctx.changed, 400); };

function info() {
  const w = W(), n = w.levels.length, f = ctx.frames() >> pv.hs;
  $("wash-info").textContent = !w.on ? "not baked" : !(w.group & ctx.mask()) ? "no stem in the group" : `${n} bake${n > 1 ? "s" : ""} · ${(Math.ceil(f / 505) * n * 512 / 1048576).toFixed(1)} mib`;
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
export const fast = (n) => { for (let i = 0; sand && i < n; i++) sand.step(WA.sandOf(W())); };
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

/** Play from frame at (engine rate): the stems as the upload packs them, the group through the wash. */
export async function play(at = 0) {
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
      node.port.onmessage = ({ data: m }) => { if (m.error) return failed(m.error); pv.pos = m.pos; pv.peak = m.peak; pv.runs++; };
      node.onprocessorerror = (e) => failed(e.message || "the audio thread stopped");
      node.connect(ac.destination);
    }
    const { group, rest } = WA.sums(pcm, W().group);
    pv.hs = hs; pv.frames = group.length >> 1; pv.runs = 0; pv.error = ""; pv.key = ctx.key();
    node.port.postMessage({ op: "load", wasm: first ? wasm.slice(0) : undefined, group, rest, hs, par: par(), at }, [group.buffer, rest.buffer]);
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

// a knob of the sound moved: the preset in use is marked as edited (its name in the menu, drawn at the next show)
const edited = () => { const w = W(); if (!w.edited) { w.edited = true; const o = $("wash-preset")?.selectedOptions[0]; if (o && !o.textContent.endsWith(" · edited")) { o.textContent += " · edited"; $("wash-preset")._hw?.(); } } };
/** The presets: the built-in ones, then the owner's (ctx.presets(): { name: preset }). */
const presets = () => ({ ...Object.fromEntries(Object.entries(WA.PRESETS).map(([k, f]) => [k, f()])), ...(ctx.presets?.() || {}) });
function presetRow() {
  const w = W(), all = presets(), own = ctx.presets?.() || {}, cur = w.preset in all ? w.preset : "";
  const again = (stopped) => { changed(); if (pv.on && stopped) play(pv.pos); show(); };
  const menu = ctx.sel([...(cur ? [] : [["", "no preset"]]), ...Object.keys(all).map((k) => [k, k === cur && w.edited ? `${k} · edited` : k])], cur,
    (k) => { if (!all[k]) return; const n = w.levels.length; WA.applyPreset(w, all[k], k); again(w.levels.length !== n); });
  menu.id = "wash-preset"; menu.ariaLabel = "wash preset";
  const tape = el("label", { className: "tape" }), nm = el("input", { type: "text", id: "wash-preset-name", maxLength: 24, placeholder: "name this wash", ariaLabel: "wash preset name" });
  tape.append(nm);
  const save = el("button", { type: "button", id: "wash-preset-save", textContent: "save as", onclick: () => {
    const k = nm.value.trim().toLowerCase();
    if (!k || k in WA.PRESETS) return say(k ? `"${k}" is a built-in preset: pick another name.` : "name the preset first.", true);
    ctx.savePresets({ ...own, [k]: WA.presetOf(w) }); w.preset = k; w.edited = false; again(false); say(`saved as "${k}".`);
  } });
  const del = el("button", { type: "button", id: "wash-preset-del", textContent: "delete", disabled: !(cur in own), onclick: () => {
    const { [cur]: _gone, ...left } = own; ctx.savePresets(left); w.preset = ""; again(false); say(`"${cur}" deleted: the wash stays as it is.`);
  } });
  const reset = el("button", { type: "button", id: "wash-reset", textContent: "reset", ariaLabel: pv.page === "wash" ? "reset this level to its default" : `reset this ${pv.page} scene to its default`,
    onclick: () => { WA.resetPage(w, pv.page, pv.level); again(false); } });
  const all0 = el("button", { type: "button", id: "wash-reset-all", textContent: "reset all", ariaLabel: "reset the whole wash: levels, scenes, group",
    onclick: () => { const n = w.levels.length; for (const k of Object.keys(w)) delete w[k]; Object.assign(w, WA.washDef(4)); pv.level = 0; again(n !== 4); } });
  return el("div", { className: "keys", id: "wash-presets" }, el("span", { className: "engr", textContent: "preset" }), menu, tape, save, del, reset, all0);
}

const knob = (label, v, on, id) => { const x = ctx.num(v, 255, on); if (id) x.id = id; return ctx.field(label, x); };
function fields() {
  const w = W(), box = $("wash-fields"), d = pv.page;
  box.replaceChildren(); live = [];
  if (d === "wash") {
    pv.level = Math.min(pv.level, w.levels.length - 1);
    const l = w.levels[pv.level];
    box.append(ctx.field("level", ctx.sel(w.levels.map((_, k) => [k, String(k + 1)]), pv.level, (v) => { pv.level = v; fields(); })));
    for (const k of WA.LEVEL_KEYS) {
      if (k === "texture") continue;
      if (k === "layers") box.append(ctx.field("layers", ctx.sel([1, 2, 3, 4].map((n) => [n, String(n)]), l.layers, (v) => { l.layers = v; l.ed = true; edited(); changed(); })));
      else box.append(knob(k, l[k], (v) => { l[k] = v; l.ed = true; edited(); changed(); }));
    }
    return;
  }
  const x = w.devices[d], sc = x.scenes[x.scene ? 1 : 0];
  const key = el("button", { type: "button", id: "wash-scene", textContent: "scene 2", ariaLabel: `${d}: scene 2 (hold: only while held)` });
  key.setAttribute("aria-pressed", String(!!x.scene));
  key.addEventListener("pointerdown", (e) => { key.setPointerCapture(e.pointerId); sceneKey(d, true); });
  for (const ev of ["pointerup", "pointercancel"]) key.addEventListener(ev, () => sceneKey(d, false));
  key.addEventListener("keydown", (e) => { if ((e.key === " " || e.key === "Enter") && !e.repeat) { sceneKey(d, true); e.preventDefault(); } });
  key.addEventListener("keyup", (e) => { if (e.key === " " || e.key === "Enter") { sceneKey(d, false); e.preventDefault(); } });
  box.append(el("div", { className: "keys" }, key), knob("amount", x.amount, (v) => { x.amount = v; changed(); }, "wash-amount"));
  // (a knob writes the scene that sounds: a scene key in the middle of a drag moves the knobs to the other scene's values)
  live = WA.DEVICES[d].map((k) => { const f = knob(k, sc[k] ?? 0, (v) => { x.scenes[x.scene ? 1 : 0][k] = v; edited(); changed(); }); box.append(f); return [f.querySelector("input"), d, k]; });
}

/** Draw the plate from the state. */
export function show() {
  if (!ctx) return;
  if (drag) { late = true; return; } // a knob is held: the plate is drawn when it is let go (the control in the hand is not rebuilt)
  const w = W(), names = ctx.names(), top = $("wash-top");
  const on = el("input", { type: "checkbox", id: "wash-on", checked: !!w.on, onchange: (e) => { w.on = e.target.checked; changed(); } });
  const group = el("span", { className: "grp" }, ...names.flatMap((n, i) => {
    const c = el("input", { type: "checkbox", id: `wash-g${i}`, checked: !!(w.group >> i & 1), onchange: (e) => { w.group = (w.group & ~(1 << i)) | (e.target.checked ? 1 << i : 0); changed(); if (pv.on) play(pv.pos); } });
    return [c, el("label", { htmlFor: c.id, textContent: n })];
  }));
  const go = el("button", { type: "button", id: "wash-play", textContent: pv.on ? "stop" : "audition", disabled: pv.busy || !ctx.ready(), onclick: () => (pv.on ? stop() : play(0)) });
  top.replaceChildren(el("div", { className: "keys" }, on, el("label", { htmlFor: "wash-on", textContent: "bake into the upload" }), el("span", { className: "engr", textContent: "group" }), group),
    el("div", { className: "fields" },
      ctx.field("bakes", ctx.sel([1, 2, 3, 4, 5, 6, 7, 8].map((n) => [n, String(n)]), w.levels.length, (n) => { w.levels = WA.relevel(w.levels, n); edited(); changed(); if (pv.on) play(pv.pos); show(); })),
      knob("wash fader", w.fader, (v) => { w.fader = v; changed(); }, "wash-fader")),
    el("div", { className: "keys" }, go), presetRow());
  const pages = el("span", { className: "choice", role: "group", ariaLabel: "device" }, ...WA.ORDER.map((d) => {
    const b = el("button", { type: "button", textContent: d, onclick: () => { pv.page = d; show(); } });
    b.setAttribute("aria-pressed", String(d === pv.page));
    return b;
  }));
  $("wash-pages").replaceChildren(pages);
  fields(); info();
  if (!pv.on && !pv.busy && !$("wash-status").classList.contains("error")) say(pv.note || (ctx.ready() ? "audition plays the wash live, before anything is baked." : "load stems first."));
}

let drag = false, late = false, live = [];
addEventListener("pointerdown", (e) => { drag = !!e.target.closest?.("#wash .knob"); }, true);
for (const ev of ["pointerup", "pointercancel"]) addEventListener(ev, () => { drag = false; if (late) { late = false; show(); } }, true);

// the sand view: a cell a CSS pixel (2 on a narrow plate), over the plate's width; one putImageData a frame
let sand = null, img = null, u32 = null;
function size() {
  const c = $("wash-sand"), cw = c.parentElement.clientWidth - 36, cell = cw < 480 ? 2 : 1, w = Math.max(64, Math.floor(cw / cell)), h = cell === 2 ? 224 : 448; // (36: the plate's padding)
  if (sand && c.width === w && c.height === h) return;
  c.width = w; c.height = h; c.style.height = `${h * cell}px`;
  sand = new WA.Sand(w, h); img = c.getContext("2d").createImageData(w, h); u32 = new Uint32Array(img.data.buffer);
}
function draw() {
  const c = $("wash-sand");
  size();
  const led = getComputedStyle(c).getPropertyValue("--led-rgb").trim().split(/\s+/).map(Number);
  const rgba = (k) => (255 << 24 | Math.round(led[2] * k) << 16 | Math.round(led[1] * k) << 8 | Math.round(led[0] * k)) >>> 0; // (little-endian)
  const pal = [rgba(0), rgba(0.5), rgba(1)]; // black, the LED dim (the theme's dim lamp: half), the LED full
  sand.step(WA.sandOf(W())); pv.t++;
  const px = sand.frame(pv.page);
  for (let i = 0; i < px.length; i++) u32[i] = pal[px[i]];
  c.getContext("2d").putImageData(img, 0, 0);
  requestAnimationFrame(draw);
}

/** c: { get (the wash), changed (it was edited: keep it), key (the song's key byte), frames, mask (bits of the stems
 *  there are), names (the stems in the upload's order), ready, stopOther, presets: -> the owner's presets { name: preset }, savePresets(them), inputs: async -> { pcm (the stems at the
 *  engine's rate), hs }, field, num, sel (the page's controls) }. */
export function init(c) {
  ctx = c;
  document.addEventListener("keydown", (e) => trackKey(e, true));
  document.addEventListener("keyup", (e) => trackKey(e, false));
  show();
  requestAnimationFrame(draw);
}
