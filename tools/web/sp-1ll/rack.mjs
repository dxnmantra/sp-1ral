// SPDX-License-Identifier: Apache-2.0
// sp-1ll's device zone and rack: the song plate, the rendered SP-1 (its faders = the stems' trims, the cpu
// meter at the song's start from chains.mjs admit(), printed on the face), the flavor macro plate, and one
// column per fader: its switches (lo-fi, mono, the bake readout), the stem's macro (preset picked on
// the macro plate), the set lanes bound to its slot, its chain as modules (on at start,
// params, filter mode, split / crossover / blend) written into the stem's 48 B record. The page (page.mjs)
// owns the state and hands it in through init(ctx); draw() redraws from it.
import * as C from "./chains.mjs";
import * as T from "./tune.mjs";
import { chainRecord, CROSSOVERS } from "./song.mjs";
import * as ME from "./macedit.mjs";
import { readout as pickOf, closeMenu, focusPick, keepOpen } from "./panel.mjs";
import { loadManifest } from "../assets/device.mjs";
import * as PV from "./preview.mjs";
import { K, nackText } from "./live.mjs";

const LABEL = { space: "echo-verb", color: "tape color" };
const label = (t) => LABEL[t] || t;
const RATE_BARS = [4, 2, 1, 1 / 2, 1 / 4, 1 / 8, 1 / 16, 1 / 32]; // set lane / shape rates
const pct = (k) => `${Math.round(k / 2.55)}%`;
const FMT = {};
const hz = (k) => { const f = 40 * 50 ** (k / 255); return f >= 1000 ? `${(f / 1000).toFixed(1)} khz` : `${Math.round(f)} hz`; };

let ctx = null, R = null, HB = null, dev = null, selMacro = 0, readout = -1;
let live = false, nacks = 0; const liveF = [1, 1, 1, 1], keyHits = []; // the preview: faders 0..1 (engine levels), key hit areas
const open = new Set(); // columns whose chain sheet is open
const caps = [], hits = [], trackLeds = [], playLeds = [], laneBoxes = [], free = [0, 0, 0, 0]; // free: a fader with no stem, 0..1
const $ = (id) => document.getElementById(id);
const el = (tag, cls, parent, text) => { const e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = text; parent?.appendChild(e); return e; };
const X = (x) => (x - R.x0) * R.s, Y = (y) => (y - R.y0) * R.s;
const place = (e, x, y, w, h) => Object.assign(e.style, { left: X(x) + "px", top: Y(y) + "px", ...(w != null && { width: w * R.s + "px" }), ...(h != null && { height: h * R.s + "px" }) });
const curvePath = (pts, W, H, pad = 2) => pts.map(([x, y], j) => `${j ? "L" : "M"}${(pad + x * (W - 2 * pad)).toFixed(1)} ${(H - pad - y * (H - 2 * pad)).toFixed(1)}`).join(" ");
const fader = (s) => Math.min(1, Math.max(0, (s.trim + 32) / 63.75)); // the trim, -32 .. +31.75 db
const dbOf = (v) => Math.round((v * 63.75 - 32) * 4) / 4;
const record = (c) => chainRecord({ ...c, tag: 0 }); // an edit drops the preset tag
const db = (t) => `${t >= 0 ? "+" : ""}${t.toFixed(2)} db`;

// ---- controls: a key with its LED (toggle), a knob (continuous), a lit selector (choice) ----
function key(text, on, cb, cls = "", disabled = false) {
  const b = el("button", `k ${cls}`); b.type = "button";
  b.append(el("i"), el("b"));
  if (text) el("span", "", b, text);
  b.setAttribute("aria-pressed", on);
  if (disabled) b.setAttribute("aria-disabled", "true");
  b.addEventListener("click", () => { if (!disabled) cb(!on); });
  return b;
}
/** k: 0..255 (a record byte); fmt shows it; onv(k) while it moves. */
function knob(name, k, onv, fmt = pct) {
  const w = el("div", "knob"); w.tabIndex = 0; w.setAttribute("role", "slider"); w.setAttribute("aria-label", name);
  w.setAttribute("aria-valuemin", 0); w.setAttribute("aria-valuemax", 255);
  el("div", "dial", w).append(el("b"));
  el("span", "", w, name);
  const val = el("em", "", w);
  const draw = () => { w.style.setProperty("--v", k / 255); val.textContent = fmt(k); w.setAttribute("aria-valuenow", k); };
  const set = (x) => { x = Math.min(255, Math.max(0, Math.round(x))); if (x !== k) { k = x; draw(); onv(k); } };
  let y0 = 0, k0 = 0;
  w.addEventListener("pointerdown", (e) => { w.setPointerCapture(e.pointerId); y0 = e.clientY; k0 = k; });
  w.addEventListener("pointermove", (e) => { if (w.hasPointerCapture(e.pointerId)) set(k0 + (y0 - e.clientY) * 255 / 150); });
  w.addEventListener("keydown", (e) => { const d = { ArrowUp: 5, ArrowRight: 5, ArrowDown: -5, ArrowLeft: -5, PageUp: 32, PageDown: -32 }[e.key]; if (d) { set(k + d); e.preventDefault(); } });
  draw();
  return w;
}
function choice(opts, i, cb, name) {
  const w = el("span", "choice"); w.setAttribute("role", "group"); w.setAttribute("aria-label", name);
  opts.forEach((o, j) => { const b = el("button", "", w, o); b.type = "button"; b.setAttribute("aria-pressed", j === i); b.addEventListener("click", () => cb(j)); });
  return w;
}
const select = (opts, v, cb, name) => {
  const s = el("select"); s.ariaLabel = name;
  for (const [k, t] of opts) s.add(new Option(t, k, false, k === v));
  s.onchange = () => cb(isNaN(+s.value) || s.value === "" ? s.value : +s.value);
  return s;
};
const button = (t, fn, name) => { const b = el("button", "", null, t); b.type = "button"; b.onclick = fn; if (name) b.ariaLabel = name; return b; };

// ---- the device zone ----
async function mountDevice() {
  dev = $("dev");
  const m = await loadManifest();
  const [w, h] = m?.size || [960, 1344];
  R = { s: 0.6, x0: 110, y0: 100, w, h }; // the window (.dev, rack.css): the whole device, x 110..930, y 100..1260 of the render
  HB = m?.home_boxes || null;
  const img = $("devimg");
  Object.assign(img.style, { width: R.w * R.s + "px", height: R.h * R.s + "px", left: -R.x0 * R.s + "px", top: -R.y0 * R.s + "px" });
  // the cpu meter and the brake style, printed on the device
  const meter = el("div", "o ink meter", dev); meter.id = "meter";
  place(meter, 168, 300, 470);
  const hd = el("div", "", meter); hd.style.cssText = "display:flex; justify-content:space-between";
  el("span", "", hd, "cpu at song start").id = "cpu-label"; el("span", "mono", hd).id = "cpu-num";
  const holes = el("div", "holes", meter); holes.id = "holes";
  for (let i = 0; i < 24; i++) el("i", "", holes);
  el("div", "stems mono", meter).id = "cpu-stems";
  const warn = el("div", "warn", meter); warn.id = "cpu-warn"; warn.hidden = true;
  el("i", "", warn); el("span", "", warn).id = "cpu-warn-t";
  const brk = el("div", "o ink brake", dev); brk.id = "brake";
  place(brk, 704, 505);
  el("span", "", brk, "brake");
  for (const b of ["tape", "crush", "wash"]) { const x = el("button", "", brk, b); x.type = "button"; x.disabled = true; x.setAttribute("aria-pressed", b === "tape"); }
  el("span", "soon", brk, "set in device tuning"); // one style for every song (tune.mjs), shown here, not switched here
  if (!HB) return;
  for (let i = 0; i < 4; i++) {
    caps[i] = el("div", "o cap", dev);
    const [x, y, , hh] = HB[`fader_${i + 1}`], cx = x + HB[`fader_${i + 1}`][2] / 2 + 7.5; // the knob face sits left of the slot center
    const hit = el("div", "o fhit", dev); hits[i] = hit;
    place(hit, cx - 26, y - 30, 52, hh + 60);
    hit.tabIndex = 0; hit.setAttribute("role", "slider"); hit.setAttribute("aria-valuemin", -32); hit.setAttribute("aria-valuemax", 31.75);
    const [lx, ly, lw, lh] = HB[`led_track_${i + 1}`];
    trackLeds[i] = el("div", "o glow", dev); place(trackLeds[i], lx + lw / 2, ly + lh / 2);
    const stem = () => ctx.slots()[i]?.s;
    const set = (ev) => { // with no stem the cap still follows the hand; nothing is written. previewing: the engine's fader
      const s = stem(), r = hit.getBoundingClientRect(), pad = 30 * R.s;
      const v = Math.min(1, Math.max(0, 1 - (ev.clientY - r.top - pad) / (r.height - 2 * pad)));
      if (live) { liveF[i] = v; PV.fader(i, v * 1023); } else if (s) ctx.trim(s, dbOf(v)); else free[i] = v;
      drawFaders();
    };
    hit.addEventListener("pointerdown", (ev) => { hit.setPointerCapture(ev.pointerId); readout = i; set(ev); });
    hit.addEventListener("pointermove", (ev) => { if (hit.hasPointerCapture(ev.pointerId)) set(ev); });
    hit.addEventListener("pointerup", () => { readout = -1; drawFaders(); });
    hit.addEventListener("keydown", (ev) => {
      const d = { ArrowUp: 0.25, ArrowDown: -0.25, PageUp: 3, PageDown: -3 }[ev.key], s = stem();
      if (!d) return;
      if (live) { liveF[i] = Math.min(1, Math.max(0, liveF[i] + d / 63.75)); PV.fader(i, liveF[i] * 1023); } else if (s) ctx.trim(s, Math.min(31.75, Math.max(-32, s.trim + d))); else free[i] = Math.min(1, Math.max(0, free[i] + d / 63.75));
      drawFaders(); ev.preventDefault();
    });
  }
  { // what the faders are here: printed above the slots
    const [x1, y1] = HB.fader_1, [x4, , w4] = HB.fader_4, lv = el("div", "o ink lvl", dev, "level · stem trim");
    lv.id = "fader-legend"; place(lv, x1, y1 - 46, x4 + w4 - x1);
  }
  for (let p = 1; p <= 4; p++) { const [x, y, ww, hh] = HB[`led_play_${p}`]; playLeds.push(el("div", "o glow", dev)); place(playLeds.at(-1), x + ww / 2, y + hh / 2); }
  // previewing, the keys play the engine: Track n held = its key down (a tap cuts / uncuts the stem), Function latches
  for (const [id, k, latch] of [["track_1", K.t1], ["track_2", K.t2], ["track_3", K.t3], ["track_4", K.t4], ["fn", K.fn, true]]) {
    if (!HB[id]) continue;
    const [x, y, w, h] = HB[id], b = el("button", "o khit", dev); b.type = "button"; b.hidden = true; b.dataset.key = id;
    b.setAttribute("aria-label", latch ? "function: held while lit (+ a fader plays its stem's macro)" : `track ${k + 1}`);
    if (latch) b.setAttribute("aria-pressed", "false");
    place(b, x, y, w, h);
    const down = (v) => {
      if (latch) { if (!v) return; v = b.getAttribute("aria-pressed") !== "true"; b.setAttribute("aria-pressed", v); } else b.classList.toggle("down", v);
      PV.key(k, v);
    };
    b.addEventListener("pointerdown", (e) => { if (e.isPrimary) b.setPointerCapture(e.pointerId); down(true); });
    b.addEventListener("pointerup", () => down(false));
    b.addEventListener("pointercancel", () => down(false));
    b.addEventListener("keydown", (e) => { if ((e.key === " " || e.key === "Enter") && !e.repeat) { down(true); e.preventDefault(); } });
    b.addEventListener("keyup", (e) => { if (e.key === " " || e.key === "Enter") { down(false); e.preventDefault(); } });
    b.kd = down; keyHits.push(b);
  }
  { // the rocker is on the far side, out of this view: its two sides printed beside the play key while previewing
    const rk = el("div", "o ink brake", dev); rk.id = "rocker"; rk.hidden = true;
    place(rk, 704, 495); rk.style.transform = "translateY(-100%)"; // (it ends just above the brake)
    el("span", "", rk, "rocker");
    for (const id of ["rwd", "fwd"]) {
      const b = el("button", "", rk, id); b.type = "button"; b.dataset.key = id; b.style.cursor = "pointer"; b.style.touchAction = "none"; b.setAttribute("aria-pressed", "false");
      const down = (v) => { if ((b.getAttribute("aria-pressed") === "true") === v) return; b.setAttribute("aria-pressed", v); PV.key(K[id], v); };
      b.addEventListener("pointerdown", (e) => { if (e.isPrimary) b.setPointerCapture(e.pointerId); down(true); });
      b.addEventListener("pointerup", () => down(false));
      b.addEventListener("pointercancel", () => down(false));
      b.addEventListener("keydown", (e) => { if ((e.key === " " || e.key === "Enter") && !e.repeat) { down(true); e.preventDefault(); } });
      b.addEventListener("keyup", (e) => { if (e.key === " " || e.key === "Enter") { down(false); e.preventDefault(); } });
      b.kd = down; keyHits.push(b);
    }
  }
  // previewing, the keyboard plays the keys too: 1-4 the track keys, f function (as a click: it latches), , and . the rocker's rwd and fwd
  // (a chord set: f then , or . plays chords with no track key first)
  const kb = (e, v) => {
    const id = { 1: "track_1", 2: "track_2", 3: "track_3", 4: "track_4", f: "fn", ",": "rwd", ".": "fwd" }[e.key], b = id && keyHits.find((x) => x.dataset.key === id);
    if (!live || !b || e.repeat || e.ctrlKey || e.metaKey || e.altKey || e.target.closest?.("input, select, textarea, [contenteditable]")) return;
    b.kd(v); e.preventDefault();
  };
  document.addEventListener("keydown", (e) => kb(e, true));
  document.addEventListener("keyup", (e) => kb(e, false));
  el("div", "o readout", dev).id = "readout";
}

function drawFaders() {
  if (!HB) return;
  const slots = ctx.slots(), ro = $("readout");
  for (let i = 0; i < 4; i++) {
    const s = slots[i]?.s, [x, y, w, h] = HB[`fader_${i + 1}`], v = live ? liveF[i] : s ? fader(s) : free[i], cx = x + w / 2 + 7.5, cy = y + (1 - v) * h;
    place(caps[i], cx, cy);
    caps[i].dataset.v = v.toFixed(3);
    hits[i].setAttribute("aria-label", live ? `fader ${i + 1}, live` : s ? `${slots[i].name} level` : `fader ${i + 1}, no stem`);
    hits[i].setAttribute("aria-valuenow", live ? Math.round(v * 1023) : s ? s.trim : 0);
    hits[i].setAttribute("aria-valuetext", live ? `${Math.round(v * 100)}%` : s ? db(s.trim) : "no stem");
    if (!live) trackLeds[i].classList.toggle("on", !!s);
    if (readout === i) { place(ro, cx, cy); ro.textContent = live ? `fader ${i + 1} · ${Math.round(v * 100)}%` : s ? `${slots[i].name} ${db(s.trim)}` : `fader ${i + 1} · drop a stem here`; }
  }
  ro.hidden = readout < 0;
}

// ---- the cpu meter: the song's start as the device admits it ----
let adm = null, P = []; // P: the slots as the device plays them (ctx.played: macro, bake)
function drawCpu() {
  const slots = ctx.slots(), v = ctx.cost(), o = ctx.opts();
  P = slots.map(ctx.played);
  adm = C.admit(P.map((p) => p.chain), v, { ...o, names: slots.map((x) => x.name) }); // a baked node is in the audio: free
  const a = adm, lit = slots.length ? Math.min(24, Math.round(24 * a.model / a.budget)) : 0, want = Math.min(24, Math.round(24 * a.wanted / a.budget));
  $("holes").querySelectorAll("i").forEach((h, i) => { h.className = i < lit ? "on" : i < want ? "over" : ""; });
  const num = $("cpu-num");
  num.replaceChildren(el("b", "", null, slots.length ? String(a.model) : "0"), ` / ${a.budget} · ${slots.length ? a.room : a.budget} left`);
  num.dataset.model = slots.length ? a.model : 0;
  $("cpu-stems").replaceChildren(...[`base ${slots.length ? a.base : 0}`, ...[0, 1, 2, 3].map((i) => (slots[i] ? `${slots[i].name} ${a.per[i]}` : `${i + 1} ·`))].map((t) => el("span", "", null, t)));
  const lines = [];
  slots.forEach((x, i) => {
    a.nodes[i].forEach((n) => { if (n.state === "refused") lines.push(`${x.name}: ${n.why}`); });
    if (a.split[i].state === "refused") lines.push(`${x.name} split: ${a.split[i].why}`);
  });
  const brep = v[T.I.cy_brep];
  if (slots.length && !lines.length && a.room < brep) lines.push(`${a.room} left: beat repeat (${brep}) and big macros will be refused`);
  $("cpu-warn").hidden = !lines.length;
  $("cpu-warn-t").textContent = lines.slice(0, 2).join(" · ");
  for (const c of document.querySelectorAll("[data-cost]")) {
    const [i, k] = c.dataset.cost.split(" ").map(Number), n = nodeAdm(i, k);
    if (n) c.textContent = n.baked ? "baked" : `${n.cost} cy`;
  }
  for (const b of document.querySelectorAll("[data-bake]")) { // a knob can make a node static or moving: the keys follow
    const [i, k] = b.dataset.bake.split(" ").map(Number), p = P[i];
    if (!p) continue;
    b.setAttribute("aria-pressed", k < p.m);
    if (k >= p.max) b.setAttribute("aria-disabled", "true"); else b.removeAttribute("aria-disabled");
  }
  slots.forEach((x, i) => {
    const c = $(`cost-${i}`); if (c) c.textContent = `${a.per[i]} cy`;
    const r = $(`bake-${i}`), p = P[i];
    if (!r) return;
    const save = p.m ? C.songCost([x.s.chain], v, o).model - C.songCost([p.chain], v, o).model : 0;
    r.textContent = p.m ? `bake saves ${save} cy` : p.max ? `bake: ${p.max} node${p.max > 1 ? "s" : ""} can bake` : "nothing to bake";
    r.dataset.save = save;
  });
}
/** Node k of slot i as admitted: a baked one is free, the rest sit m lower in the played chain. */
function nodeAdm(i, k) {
  const m = P[i]?.m || 0;
  return k < m ? { state: "on", cost: 0, why: "", baked: true } : adm.nodes[i]?.[k - m];
}

// ---- the plates: song and macro ----
function drawSong() {
  const g = ctx.song(), slots = ctx.slots();
  const kv = $("song-kv");
  kv.replaceChildren();
  for (const [k, v] of [["title", g.title || "untitled"], ["tempo", g.bpm ? `${g.bpm.toFixed(2)} bpm` : "--"], ["key", g.key], ["stems", slots.map((x) => x.name).join(" · ") || "none yet"]]) {
    kv.append(el("dt", "", null, k));
    const d = el("dd", "", kv, v); if (k === "title") d.dataset.case = "";
  }
  $("song-len").textContent = g.secs ? g.len : "no stems";
  const line = $("song-line");
  line.replaceChildren("sp-1ll studio · ", el("b", "", null, g.title || "untitled"), ` · ${g.bpm ? `${Math.round(g.bpm)} bpm` : "no tempo"} · ${g.key} · ${slots.length} stem${slots.length === 1 ? "" : "s"}`);
  line.querySelector("b").dataset.case = "";
}

function macroOf(i) {
  const x = ctx.slots()[i];
  return x ? C.macroTargets(ctx.played(x).mac.rec, C.fromRecord(x.s.chain)) : [];
}
/** Stem x's macro choice; "custom" copies the record it shows now (a preset or the role default) into the stem's
 *  own, as v2 targets the editor holds (a v1 default's ends move to the nearest zone). */
function setMacro(x, name) {
  if (name === "custom") x.s.macRec = ME.recordOf(ME.targetsOf(ctx.played(x).mac.rec));
  x.s.macro = name;
  draw(); ctx.edited();
}
const SHADES = [0.78, 0.6, 0.45, 0.34, 0.25, 0.18]; // a v2 macro has up to 6 targets
function drawBigMacro() {
  const slots = ctx.slots(), x = slots[selMacro], W = 258, H = 132;
  $("mac-stem").textContent = x ? x.name : "no stem";
  $("mac-name").textContent = x ? x.s.macro : "";
  const pk = $("mac-pick");
  pk.replaceChildren(...(x ? [choice(C.MACRO_CHOICES, C.MACRO_CHOICES.indexOf(x.s.macro), (j) => setMacro(x, C.MACRO_CHOICES[j]), `${x.name} macro preset`)] : []));
  let g = "";
  for (let b = 1; b < 4; b++) g += `<line x1="${b * W / 4}" x2="${b * W / 4}" y1="0" y2="${H}" stroke="rgb(255 238 214 / .06)"/>`;
  g += `<rect x="0" y="0" width="${0.02 * W}" height="${H}" fill="rgb(255 238 214 / .05)"/>`;
  const t = macroOf(selMacro);
  t.forEach((m, j) => { g += `<path d="${curvePath(m.pts, W, H, 6)}" fill="none" stroke="rgb(255 238 214 / ${SHADES[j]})" stroke-width="1.6"/>`; });
  $("mac-big").innerHTML = g;
  const lg = $("mac-legend");
  lg.replaceChildren();
  t.forEach((m, j) => {
    const dt = el("dt", "", lg);
    dt.innerHTML = `<svg width="18" height="6" aria-hidden="true"><line x1="0" x2="18" y1="3" y2="3" stroke="rgb(255 238 214 / ${SHADES[j]})" stroke-width="1.6"/></svg>`;
    el("dd", "", lg, m.label).style.fontFamily = "Inter, sans-serif";
  });
  if (x && !t.length) el("dd", "", lg, "no target on this chain: the preset's nodes are not in it");
  for (const b of document.querySelectorAll(".macbtn")) b.setAttribute("aria-pressed", +b.dataset.i === selMacro);
  drawMacEdit(x);
}

/** The custom macro's targets, edited on the macro plate: node, param, curve, zone (lit menus), from / to (knobs). */
function drawMacEdit(x) {
  const box = $("mac-edit");
  if (!box) return;
  box.replaceChildren();
  if (!x || x.s.macro !== "custom" || !x.s.macRec) return;
  const c = C.fromRecord(x.s.chain), ts = ME.targetsOf(x.s.macRec);
  const put = (redraw = true) => { x.s.macRec = ME.recordOf(ts); if (redraw) draw(); ctx.edited(); };
  const menu = (lab, text, entries, cols = 0) => pickOf({ label: lab, text, spec: () => ({ cols, entries }) });
  ts.forEach((t, j) => {
    const n = j + 1, row = el("div", "mt", box), r1 = el("div", "r", row), r2 = el("div", "r", row), r3 = el("span", "knobs", r2);
    el("span", "mono", r1, String(n));
    const where = (q) => (q.kind === 2 ? "beat repeat" : q.kind === 1 ? "the stem" : `slot ${q.node + 1} · ${label(c.nodes[q.node].type)}`);
    r1.append(menu(`macro target ${n} node`, where(t), [
      ...c.nodes.map((nd, k) => ({ text: `slot ${k + 1}`, note: nd.type === "empty" ? "empty" : label(nd.type), disabled: nd.type === "empty",
        on: t.kind === 0 && t.node === k, act: () => { ts[j] = ME.retarget(t, 0, k, c); put(); } })),
      { text: "the stem", note: "blend, send, dj filter, pan", on: t.kind === 1, act: () => { ts[j] = ME.retarget(t, 1, 0, c); put(); } },
      { text: "beat repeat", note: "", on: t.kind === 2, act: () => { ts[j] = ME.retarget(t, 2, 0, c); put(); } }]));
    const ps = ME.paramsOf(t, c);
    if (t.kind !== 2) r1.append(menu(`macro target ${n} param`, ps.find(([p]) => p === t.param)?.[1] || `param ${t.param + 1}`,
      ps.map(([p, nm]) => ({ text: nm, on: p === t.param, act: () => { t.param = p; put(); } })), ps.length > 4 ? 2 : 0));
    const rm = el("button", "clr", r1, "take out"); rm.type = "button"; rm.ariaLabel = `macro target ${n} take out`;
    rm.onclick = () => { ts.splice(j, 1); put(); };
    r2.prepend(menu(`macro target ${n} curve`, ME.CURVES[t.curve], ME.CURVES.map((cv, k) => ({ text: cv, note: cv === "exp" ? "plays as lin" : "", on: k === t.curve, act: () => { t.curve = k; put(); } })), 3),
      menu(`macro target ${n} zone`, ME.zoneLabel(t.zone), ME.ZONES.map((_, z) => ({ text: ME.zoneLabel(z), on: z === t.zone, act: () => { t.zone = z; put(); } })), 2));
    r3.append(knob("from", t.from, (v) => { t.from = v; put(false); }), knob("to", t.to, (v) => { t.to = v; put(false); }));
  });
  const add = el("button", "ck", box, "add target"); add.type = "button"; add.ariaLabel = "macro add target";
  add.disabled = ts.length >= ME.MAX;
  add.onclick = () => { ts.push(ME.fresh(c)); put(); };
}

// ---- the rack ----
function editChain(s, f) { const c = C.fromRecord(s.chain); f(c); ctx.setChain(s, c); }

/** A knob's writer: param j of node k into the stem's record (no rebuild: the meter follows). */
const write = (s, k, j) => (v) => { const cc = C.fromRecord(s.chain); cc.nodes[k].params[j] = v; s.chain = record(cc); drawCpu(); ctx.edited(); };
const page2 = (n) => [4, 5, 6, 7].filter((j) => C.PARAMS[n.type][j] && !(n.type === "filter" && j === 4)); // filter p2 f1 = its mode

function moduleOf(i, x, c, k) {
  const n = c.nodes[k], a = nodeAdm(i, k), st = a.state, s = x.s, p = P[i];
  const m = el("div", `mod ${st === "on" ? "" : "off"}`); m.dataset.node = k;
  el("i", "screw l", m); el("i", "screw r", m);
  const mh = el("div", "mh", m);
  const on = key("", n.on, (v) => editChain(s, (cc) => { cc.nodes[k].on = v; }), `flat${st === "refused" ? " refused" : ""}`);
  on.setAttribute("aria-label", `${x.name} ${label(n.type)} on at start`);
  mh.append(on, typePick(i, x, c, k, m));
  el("span", "mono", mh, a.baked ? "baked" : `${a.cost} cy`).dataset.cost = `${i} ${k}`;
  const ks = el("div", "knobs", m);
  for (const j of [0, 1, 2, 3, 8]) if (C.PARAMS[n.type][j]) ks.append(knob(C.PARAMS[n.type][j], n.params[j], write(s, k, j), FMT[n.type]?.[j] || pct));
  const f = el("div", "foot", m);
  if (n.type === "filter") f.append(choice(C.FILTER_MODES, Math.min(2, n.params[4]), (v) => editChain(s, (cc) => { cc.nodes[k].params[4] = v; }), `${x.name} filter mode`));
  else el("span", "engr", f, n.on ? "on at start" : "off at start");
  // bake: this node and the ones before it rendered into the stem at upload (a prefix: the engine bakes leading nodes)
  const why = k < p.max ? "" : !n.on ? "off at start" : !C.staticNode(n) ? "it moves while playing" : k >= c.split ? "after the split"
    : C.macroList(p.mac.rec).some((t) => t.kind === 0 && t.node === k) ? "a macro target" : "a node before it stays live";
  const bk = key("bake", k < p.m, () => {}, "flat", !!why);
  bk.dataset.bake = `${i} ${k}`;
  bk.setAttribute("aria-label", `${x.name} ${label(n.type)} bake${why ? `: no, ${why}` : ""}`);
  bk.title = why ? `can't bake: ${why}` : "render into the stem at upload: costs nothing on the device, its knobs fixed";
  bk.addEventListener("click", () => { if (bk.getAttribute("aria-disabled") === "true") return; s.bake = k < P[i].m ? k : k + 1; draw(); ctx.edited(); });
  f.append(bk);
  if (st === "refused") el("div", "note", m, a.why);
  return m;
}

// ---- the type menu, the preset menu (panel.mjs readout): every choice with its cost as the device would admit it ----
// one line each, from the engine's own headers (apps/sp-1ll/engine/fx.h); the instance limits are admit()'s
const DESC = {
  filter: "state-variable filter: lp/hp sweep, scoop or mids, an lfo",
  color: "wow and flutter, soft clip, bitcrush, tone",
  space: "an echo whose repeats smear into a long tail",
  "auto-wah": "a follower wah, 300 hz to 3 khz",
  whammy: "pitch shifter, a 2nd interval as harmony",
};
const POOL = { filter: "one a stem", color: "two on the device", whammy: "two on the device" };
const pool = (t) => POOL[t] || "one on the device";
/** The song's start with stem i's chain edited by f (a copy): { a (admit), m (its baked nodes) }. */
function tryAdm(i, x, f) {
  const cc = C.fromRecord(x.s.chain); f(cc);
  const rec = record(cc), slots = ctx.slots(), p = slots.map((y, j) => ctx.played(j === i ? { ...y, s: { ...y.s, chain: rec } } : y));
  return { a: C.admit(p.map((q) => q.chain), ctx.cost(), { ...ctx.opts(), names: slots.map((y) => y.name) }), m: p[i].m };
}
const nodeAt = (r, i, k) => (k < r.m ? { state: "on", cost: 0, why: "", baked: true } : r.a.nodes[i][k - r.m]);

/** Slot k's type as a readout; its menu: every effect, take out, the position row. host: what the menu spans. */
function typePick(i, x, c, k, host) {
  const n = c.nodes[k], name = `${x.name} node ${k + 1} type`;
  const spec = () => ({
    title: `slot ${k + 1} · pick an effect`, aside: `${tryAdm(i, x, (cc) => { cc.nodes[k] = C.node(); }).a.room} cy left for it`, cols: 2,
    entries: [...C.NODE_MENU.map((t) => {
      const q = nodeAt(tryAdm(i, x, (cc) => { cc.nodes[k] = C.node(t, true); }), i, k), bad = q.state === "refused";
      return { text: label(t), note: q.baked ? "baked" : `${q.cost} cy`, sub: DESC[t], why: bad ? `${q.why} · ${pool(t)}` : pool(t), on: n.type === t, refused: bad,
        act: () => { if (t !== n.type) editChain(x.s, (cc) => { cc.nodes[k] = C.node(t, n.on && !bad); }); } };
    }), { text: "take out", note: "0 cy", on: n.type === "empty", span: true, act: () => { if (n.type !== "empty") editChain(x.s, (cc) => { cc.nodes[k] = C.node(); }); } }],
    foot: () => [el("span", "engr", null, "position"), choice(["1", "2", "3", "4"], k, (j) => {
      if (j === k) return;
      closeMenu();
      editChain(x.s, (cc) => { const [y] = cc.nodes.splice(k, 1); cc.nodes.splice(j, 0, y); });
      focusPick(`${x.name} node ${j + 1} type`, true); // the menu follows the module
    }, `${x.name} node ${k + 1} position`)],
  });
  return pickOf({ label: name, text: n.type === "empty" ? "add an effect" : label(n.type), spec, host, fill: true });
}

/** The column's preset bar: the preset its chain is (or default / custom); its menu lists every preset, applies one,
 *  saves the chain as one, resets it. */
let applyAll = false;
function presetBar(i, x) {
  const s = x.s, tag = !C.isDefault(s.chain) && (s.chain[46] | s.chain[47] << 8), cur = tag && ctx.presets().find((q) => C.crc16(q.name) === tag);
  const pb = el("div", "presetbar");
  el("span", "engr", pb, "preset");
  const spec = () => ({
    title: `presets · press one to load it into ${applyAll ? "every stem" : x.name}`, aside: String(ctx.presets().length),
    entries: ctx.presets().map((q) => {
      const r = tryAdm(i, x, (cc) => Object.assign(cc, C.fromRecord(C.apply(q)))), why = [...r.a.nodes[i], r.a.split[i]].find((y) => y?.state === "refused")?.why;
      return { text: q.name, note: `${r.a.per[i]} cy`, sub: C.summary(C.apply(q)), why: why ? `not all of it on at start: ${why}` : "", on: q === cur, refused: !!why,
        act: () => ctx.applyPreset(q, applyAll ? ctx.slots().map((y) => y.s) : [s]) };
    }),
    foot: () => {
      const tape = el("label", "tape"), nm = el("input", "", tape);
      Object.assign(nm, { type: "text", maxLength: 40, placeholder: "name this chain" }); nm.ariaLabel = `${x.name} preset name`;
      const save = button("save as preset", async () => { closeMenu(); const q = await ctx.savePreset(nm.value, s.chain); if (q) ctx.applyPreset(q, [s]); }, `${x.name} save as preset`);
      const row = el("div", "keyrow");
      const to = el("span", "choice"); to.append(el("span", "engr", null, "load into"), choice(["this stem", "all stems"], +applyAll, (v) => {
        applyAll = !!v; closeMenu(); focusPick(`${x.name} preset`, true); }, `${x.name} apply to`));
      row.append(to, button("reset to default", () => { closeMenu(); ctx.resetChain(s); }, `${x.name} reset to default`));
      save.className = "ck"; row.lastChild.className = "ck";
      return [tape, save, row];
    },
  });
  pb.append(pickOf({ label: `${x.name} preset`, text: cur ? cur.name : C.isDefault(s.chain) ? "default" : "custom", tag: C.summary(s.chain), wide: true, up: true, fill: true, host: pb, spec }));
  pb.querySelector(".pick .ro").dataset.case = "";
  return pb;
}

function sheet(i, x, c) { // the chain sheet: everything the modules don't show
  const s = x.s, d = el("details", "more"); d.open = open.has(i);
  d.ontoggle = () => (d.open ? open.add(i) : open.delete(i));
  const tag = !C.isDefault(s.chain) && (s.chain[46] | s.chain[47] << 8), p = tag && ctx.presets().find((q) => C.crc16(q.name) === tag);
  const sum = el("summary", "", d, `chain · ${C.summary(s.chain)}${p ? ` (${p.name})` : ""}`); sum.dataset.case = "";
  el("p", "muted mono", d, C.costLine(s.chain, ctx.cost()));
  c.nodes.forEach((n, k) => {
    if (!page2(n).length) return;
    const row = el("div", "row", d);
    el("span", "mono", row, `${k + 1} ${label(n.type)}`);
    {
      const ks = el("div", "row knobs", d); ks.setAttribute("aria-label", `${x.name} node ${k + 1} page 2`);
      for (const j of page2(n)) ks.append(knob(C.PARAMS[n.type][j], n.params[j], write(s, k, j)));
    }
  });
  return d;
}

function laneFor(i) { // the set lanes that drive this slot (or all slots)
  return (ctx.set()?.lanes || []).map((l, j) => ({ l, j })).filter(({ l }) => l.src !== "off" && (l.slot === i || l.slot === 4));
}
function drawLane(i) {
  const box = laneBoxes[i]; if (!box) return;
  const W = 300, H = 44, found = laneFor(i)[0];
  let s = `<svg viewBox="0 0 ${W} ${H}" preserveAspectRatio="none" aria-hidden="true">`;
  for (let b = 1; b < 4; b++) s += `<line class="grid" x1="${b * W / 4}" x2="${b * W / 4}" y1="0" y2="${H}"/>`;
  if (found?.l.src === "shape") {
    const l = found.l, cyc = Math.min(32, 4 / RATE_BARS[l.rate & 7]), inv = l.depth < 0, pts = [];
    for (let c = 0; c < cyc; c++) for (let q = 0; q < 4; q++) pts.push([(c + q / 4) / cyc, (inv ? 255 - l.points[q] : l.points[q]) / 255]);
    pts.push([1, (inv ? 255 - l.points[0] : l.points[0]) / 255]);
    const d = curvePath(pts, W, H, 3);
    s += `<path class="fill" d="${d} L${W - 3} ${H} L3 ${H} Z"/><path class="curve" d="${d}"/>`;
  }
  s += `<line class="head-line" x1="-9" x2="-9" y1="0" y2="${H}"/></svg>`;
  box.innerHTML = s;
  if (!found) el("span", "engr empty", box, `no lane on fader ${i + 1}: add one under performance`);
  else if (found.l.src !== "shape") el("span", "engr empty", box, `${found.l.src}, follows the device`);
}

function column(i) {
  const slots = ctx.slots(), x = slots[i], col = el("div", "col4"); col.dataset.i = i;
  const h = el("div", "head", col);
  const nm = el("div", "name", h);
  el("h2", "", nm, x ? x.name : `fader ${i + 1}`);
  const cy = el("span", "mono", nm, `fader ${i + 1} · `);
  if (!x) { cy.textContent = "no stem"; el("p", "engr", h, "drop a stem here, or load stems under the device: one per fader, drums to vocals."); return col; }
  el("span", "", cy).id = `cost-${i}`;
  const sw = el("div", "sw", h);
  const lo = el("span", "lofi");
  el("span", "engr", lo, "lo-fi");
  lo.append(choice(["off", "24k", "12k"], x.s.lofi, (v) => ctx.setStemLofi(x.s, v), `${x.name} lo-fi`));
  const mo = key("mono", x.s.mono, (v) => { x.s.mono = v; draw(); ctx.edited(); }, x.s.monoSrc ? "held" : "", x.s.monoSrc);
  mo.setAttribute("aria-label", `${x.name} mono${x.s.monoSrc ? ": its channels are equal" : ""}`);
  if (x.s.monoSrc) mo.title = "its channels are equal: stored mono anyway";
  // pan: -1 .. 1 in the header's 31 steps a side (song.mjs panBytes); a knob of 0..255, 128 = center
  const pn = knob("pan", Math.round(128 + (x.s.pan || 0) * 127), (k) => { x.s.pan = Math.round(Math.max(-1, (k - 128) / 127) * 31) / 31; ctx.edited(); },
    (k) => { const p = Math.round(Math.max(-1, (k - 128) / 127) * 31); return p ? `${p < 0 ? "l" : "r"} ${Math.abs(p)}` : "c"; });
  pn.setAttribute("aria-label", `${x.name} pan`);
  sw.append(lo, mo, pn);
  el("span", "mono bake", sw).id = `bake-${i}`;
  const m = el("button", "macbtn macro", h); m.type = "button"; m.style.display = "grid"; m.dataset.i = i;
  m.setAttribute("aria-label", `${x.name} macro: show it`);
  el("span", "engr", m, "macro");
  m.insertAdjacentHTML("beforeend", `<svg viewBox="0 0 120 30" preserveAspectRatio="none" aria-hidden="true">${macroOf(i).map((t) => `<path d="${curvePath(t.pts, 120, 30)}"/>`).join("")}</svg>`);
  el("b", "", el("span", "engr", m)).textContent = x.s.macro;
  m.addEventListener("click", () => { selMacro = i; drawBigMacro(); });
  const lane = el("div", "lane", h), lf = laneFor(i)[0];
  const cap = el("div", "cap", lane);
  el("span", "engr", cap, lf ? `lane ${lf.j + 1} · ${lf.l.src} → ${lf.l.bind}` : "lane · none");
  if (lf) { const clr = el("button", "clr", cap, "clear"); clr.type = "button"; clr.ariaLabel = `clear lane ${lf.j + 1}`; clr.onclick = () => { lf.l.src = "off"; ctx.setChanged(); }; }
  laneBoxes[i] = el("div", "", lane);
  drawLane(i);
  // the signal path
  const c = C.fromRecord(x.s.chain), path = el("div", "path", col), rows = [];
  const term = (t, cls) => { const r = el("div", `row4 term ${cls}`, path); el("span", "engr", r, t); rows.push(r); };
  term(`${x.name} in`, "first");
  const custom = !C.isDefault(x.s.chain), split = custom && c.split < 4;
  for (let k = 0; k < 4; k++) {
    if (split && k === c.split) {
      const r = el("div", "row4", path); rows.push(r); r.dataset.split = "start"; el("i", "fork", r);
      const j = el("div", "joint", r); el("span", "engr", j, "split · clean path runs beside");
      j.append(choice(CROSSOVERS, CROSSOVERS.indexOf(c.crossover), (v) => editChain(x.s, (cc) => { cc.crossover = CROSSOVERS[v]; }), `${x.name} crossover`));
    }
    const r = el("div", "row4", path); rows.push(r);
    if (c.nodes[k].type !== "empty") r.append(moduleOf(i, x, c, k));
    else { const v = el("div", "vacant", r); el("span", "engr", v, `slot ${k + 1} · empty`); v.append(typePick(i, x, c, k, v)); }
    // the split: a notch on the groove before the slot
    const sp = el("button", "notch", r); sp.type = "button"; sp.ariaLabel = `${x.name} split before slot ${k + 1}`; sp.title = `split before slot ${k + 1}`;
    sp.setAttribute("aria-pressed", split && c.split === k);
    sp.onclick = () => editChain(x.s, (cc) => { cc.split = split && c.split === k ? 4 : k; });
  }
  if (split) {
    const r = el("div", "row4", path); rows.push(r); r.dataset.split = "end"; el("i", "fork", r);
    const j = el("div", "joint", r);
    el("span", "engr", j, "blend");
    const sv = (f) => (v) => { const cc = C.fromRecord(x.s.chain); f(cc, v); x.s.chain = record(cc); drawCpu(); ctx.edited(); };
    j.append(knob("clean ↔ dirty", c.blend, sv((cc, v) => { cc.blend = v; })));
    if (c.crossover !== "off") j.append(knob("crossover", c.freq, sv((cc, v) => { cc.freq = v; }), hz));
    if (adm.split[i].state === "refused") el("div", "note", j, `${adm.split[i].why}: all dirty`);
  }
  term("to the mix", "last");
  let inSplit = false;
  for (const r of rows) {
    if (r.dataset.split === "start") { inSplit = true; r.classList.add("two", "split-start"); continue; }
    if (r.dataset.split === "end") { r.classList.add("two", "split-end"); inSplit = false; continue; }
    if (inSplit) r.classList.add("two");
  }
  col.append(presetBar(i, x), sheet(i, x, c));
  return col;
}

function drawFan() {
  const fan = $("fan"), rack = $("rack");
  if (!HB) return;
  const fr = fan.getBoundingClientRect(), dr = dev.getBoundingClientRect();
  fan.setAttribute("viewBox", `0 0 ${fr.width} ${fr.height}`);
  let s = "";
  [...rack.children].forEach((c, i) => {
    const [x, , w] = HB[`track_${i + 1}`];
    const x1 = dr.left - fr.left + X(x + w / 2), y1 = -2, cr = c.getBoundingClientRect(), x2 = cr.left - fr.left + 40, y2 = fr.height + 2;
    const d = `M${x1} ${y1} C${x1} ${y1 + 40} ${x2} ${y2 - 40} ${x2} ${y2}`;
    s += `<path d="${d}"/><path class="lip" d="${d}"/>`;
  });
  fan.innerHTML = s;
}

/** Redraw everything from the page's state. */
export function draw() {
  if (!ctx || !R) return;
  const slots = ctx.slots();
  if (selMacro >= slots.length) selMacro = 0;
  drawCpu();
  $("rack").replaceChildren(...[0, 1, 2, 3].map(column));
  drawCpu();
  drawSong(); drawFaders(); drawBigMacro(); drawFan();
  const w = C.conflicts(slots.map((x) => x.s.chain));
  const cw = $("chain-warn");
  cw.textContent = w.join(" "); cw.classList.toggle("error", !!w.length);
  keepOpen(); // a menu open in the rack stays open across a redraw
}
/** The meter alone (an edit that changes no structure). */
export const meter = () => ctx && R && drawCpu();
export const faders = () => ctx && R && drawFaders();
/** The admission the meter shows (tests). */
export const admission = () => adm;

// ---- the preview (preview.mjs): the device face plays the engine ----
/** Previewing or not: the faders become the engine's (where they were left), the keys live, the LEDs and the meter the engine's. */
export function preview(on) {
  if (!R || live === on) return;
  live = on;
  for (const b of keyHits) { if (b.classList.contains("khit")) b.hidden = !on; if (b.getAttribute("aria-pressed") === "true") { b.setAttribute("aria-pressed", "false"); PV.key(K[b.dataset.key] ?? K.fn, false); } }
  if ($("rocker")) $("rocker").hidden = !on;
  for (const l of [...trackLeds, ...playLeds]) l.style.opacity = "";
  $("fader-legend").textContent = on ? "level · live, as on the device" : "level · stem trim";
  $("meter").classList.toggle("live", on);
  $("cpu-label").textContent = on ? "cpu live, the device's model" : "cpu at song start";
  if (!on) drawCpu();
  drawFaders();
}
/** The faders' engine values (0..1023) the preview starts with. */
export const liveFaders = () => liveF.map((v) => Math.round(v * 1023));
/** A report of the engine (live.mjs stat): its LEDs, its cycle model, its refusals (a double flash on the meter and
 *  on the module the load left bypassed). */
export function liveStat(s) {
  if (!R || !live) return;
  s.leds.forEach((v, i) => { const l = i < 4 ? trackLeds[i] : playLeds[i - 4]; if (l) l.style.opacity = (v / 1023).toFixed(3); });
  const lit = Math.min(24, Math.round(24 * s.model / s.cap));
  $("holes").querySelectorAll("i").forEach((h, i) => { h.className = i < lit ? "on" : ""; });
  const num = $("cpu-num");
  num.replaceChildren(el("b", "", null, String(s.model)), ` / ${s.cap} · live${s.hs ? " · 24 khz mix" : ""}`);
  num.dataset.model = s.model;
  // the baked wash: the level each stem's slot plays (0: the stem), "2>3" while it crossfades to another
  const wl = (s.wash || []).map((v, i) => (v < 0 ? "-" : s.washTo[i] >= 0 && s.washTo[i] !== v ? `${v}>${s.washTo[i]}` : String(v)));
  const wash = wl.some((t) => t !== "0" && t !== "-") ? [`wash ${wl.join(" ")}`] : [];
  $("cpu-stems").replaceChildren(...[`mean ${s.mean}`, `room ${s.cap - s.model}`, `said no ${s.nacks}`, `refused ${s.refusals}`, s.hs ? "24 khz mix" : "48 khz mix", ...wash, ...whyNot(s)].map((t) => el("span", "", null, t)));
  $("cpu-stems").dataset.wash = wl.join(" ");
  if (s.nacks !== nacks) { nacks = s.nacks; flash($("meter")); }
  for (let i = 0; i < 4; i++) for (let k = 0; k <= 4; k++) {
    if (!(s.refused >> (5 * i + k) & 1)) continue;
    const col = document.querySelector(`.col4[data-i="${i}"]`), m = P[i]?.m || 0; // the engine's node k sits m lower than the rack's
    flash(k === 4 ? col?.querySelector("[data-split=end] .joint") : col?.querySelector(`.mod[data-node="${k + m}"]`));
  }
}
// the preview's refusals in words, the newest first and the last 4 kept (two inside one stat: the later one)
const said = [];
function whyNot(s) {
  if (s.nacks < nacks) said.length = 0; // a new preview
  if (s.nacks > nacks && s.nack?.why) { said.unshift(`no: ${nackText(s.nack, s.cap, s.model)}`); said.length = Math.min(said.length, 4); }
  return said;
}
function flash(e) { if (!e) return; e.classList.remove("nack"); void e.offsetWidth; e.classList.add("nack"); setTimeout(() => e.classList.remove("nack"), 700); }

// ---- the clock: bar and beat, the lanes' playhead; previewing, the engine's position, else stopped ----
function tick() {
  const g = ctx.song(), pv = PV.state(), on = pv.on && g.bpm > 0, beatF = 60 / (g.bpm || 120) * 48000;
  const k = on ? Math.floor((pv.pos - (g.downbeat || 0)) / beatF) : 0, bpb = g.bpb || 4, ph = on ? (((pv.pos - (g.downbeat || 0)) / (16 * beatF)) % 1 + 1) % 1 : 0;
  if (pv.on) $("bar").textContent = on ? `bar ${Math.floor(k / bpb) + 1} · beat ${((k % bpb) + bpb) % bpb + 1}` : "playing";
  for (const l of document.querySelectorAll(".lane .head-line")) { const x = pv.on ? ph * 300 : -9; l.setAttribute("x1", x); l.setAttribute("x2", x); }
  requestAnimationFrame(tick);
}

export async function init(c) {
  ctx = c;
  await mountDevice();
  $("rec").setAttribute("aria-disabled", "true");
  addEventListener("resize", drawFan);
  draw();
  requestAnimationFrame(tick);
}
