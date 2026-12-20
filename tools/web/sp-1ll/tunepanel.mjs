// SPDX-License-Identifier: Apache-2.0
// sp-1ll's device tuning drawn as what it sets (tunepanel.css): the key ladder as a voltage ladder with a
// draggable cap per threshold, the rocker as four windows, the cpu as one frame budget, the rest as knobs,
// lamps, lit selectors and keys. One readout + hint line shows the hovered or selected field.
// Everything is derived from tune.mjs FIELDS / GROUPS: a field no part claims falls back to a knob,
// selector or key in its group's plate. Each field keeps a hidden input#tune-<name> (page.mjs reads and
// writes those, panel.mjs redraws on .value); a control edits it and fires "input". The DOM is built
// once, a change only redraws, so keyboard focus stays on the control being stepped.
import * as T from "./tune.mjs";

const F = T.FIELDS;
const el = (tag, cls, parent, text) => { const e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = text; parent?.appendChild(e); return e; };
const sv = (tag, a, parent, text) => {
  const e = document.createElementNS("http://www.w3.org/2000/svg", tag);
  for (const k in a) e.setAttribute(k, a[k]);
  if (text != null) e.textContent = text;
  parent?.appendChild(e); return e;
};
const UNIT = /^(mV|ms|us|%|cycles\/frame|raw counts|1e-5|of 1023|blocks\/s)/;
const words = (name) => name.replace(/^cy_/, "").replaceAll("_", " ");
const unused = (i) => /^unused/.test(F[i][4]);
/** [unit, hint] from a field's units text. */
function meta(i) {
  const t = F[i][4], m = t.match(UNIT);
  return [m ? m[1].toLowerCase() : "", t.slice(m ? m[1].length : 0).replace(/^[\s:,]+/, "").toLowerCase()];
}
/** A hint like "0 tape, 1 crush, 2 wash (others: tape)" -> ["tape", "crush", "wash"], else null. */
function choices(i) {
  const m = F[i][4].replace(/\(.*?\)/g, "").split(",").map((s) => s.trim().match(/^(\d+) (.+)$/));
  return m.length > 1 && m.every((x, k) => x && +x[1] === k) ? m.map((x) => x[2].toLowerCase()) : null;
}
const toggleLabel = (i) => (F[i][4].match(/^1 = ([^(]+)/)?.[1].trim().toLowerCase() ?? words(F[i][0]));
const ledLabel = (i) => { const m = F[i][4].match(/^(track|play) (\d)/i); return m ? m[1][0].toLowerCase() + m[2] : words(F[i][0]); };

/** Draw the tuning into box; onEdit runs on every edit (the hidden inputs' "input"). */
export function tunePanel(box, onEdit) {
  const inputs = F.map(([name, def, lo, hi]) => Object.assign(document.createElement("input"), { type: "number", id: `tune-${name}`, min: lo, max: hi, step: 1, value: def, tabIndex: -1 }));
  const val = (i) => (inputs[i].value === "" ? F[i][1] : +inputs[i].value);
  const set = (i, v) => {
    v = Math.min(F[i][3], Math.max(F[i][2], Math.round(v)));
    if (v === val(i)) return;
    inputs[i].value = v; // redraws (panel.mjs)
    inputs[i].dispatchEvent(new Event("input"));
  };
  let sel = 0, hov = null;
  const draws = [], ctl = F.map(() => []), claimed = new Set();
  const draw = () => {
    const v = F.map((_, i) => val(i));
    for (const d of draws) d(v);
    ctl.forEach((els, i) => els.forEach((e) => e.classList.toggle("sel", i === sel)));
    show(hov ?? sel, v);
  };

  // one control of field i: hover shows it, focus selects it; keys / wheel step it, drag moves it.
  // drag: (e, v0, x0, y0) -> the new value. span: the value range one step is a 300th of (shift: 1).
  function bind(e, i, { drag, span = F[i][3] - F[i][2], keys = true } = {}) {
    claimed.add(i); ctl[i].push(e); e.dataset.i = i;
    if (unused(i)) e.classList.add("unused");
    if (keys) {
      if (!e.matches("button")) e.tabIndex = 0;
      e.setAttribute("role", "slider"); e.setAttribute("aria-label", F[i][0]);
      e.setAttribute("aria-valuemin", F[i][2]); e.setAttribute("aria-valuemax", F[i][3]);
      draws.push((v) => e.setAttribute("aria-valuenow", v[i]));
      e.addEventListener("keydown", (ev) => {
        const big = Math.max(1, Math.round(span / 20));
        const d = { ArrowUp: 1, ArrowRight: 1, ArrowDown: -1, ArrowLeft: -1, PageUp: big, PageDown: -big }[ev.key];
        if (!d) return;
        ev.preventDefault();
        set(i, val(i) + (ev.shiftKey || Math.abs(d) > 1 ? d : d * Math.max(1, Math.round(span / 300))));
      });
      e.addEventListener("wheel", (ev) => { ev.preventDefault(); set(i, val(i) + (ev.deltaY < 0 ? 1 : -1) * (ev.shiftKey ? 1 : Math.max(1, Math.round(span / 100)))); }, { passive: false });
    }
    e.addEventListener("mouseenter", () => { hov = i; draw(); });
    e.addEventListener("mouseleave", () => { hov = null; draw(); });
    e.addEventListener("focus", () => { if (sel !== i) { sel = i; draw(); } });
    if (drag) {
      let v0 = 0, x0 = 0, y0 = 0;
      e.addEventListener("pointerdown", (ev) => {
        if (ev.button) return;
        ev.preventDefault(); e.focus(); e.setPointerCapture(ev.pointerId);
        v0 = val(i); x0 = ev.clientX; y0 = ev.clientY;
      });
      e.addEventListener("pointermove", (ev) => { if (e.hasPointerCapture(ev.pointerId)) set(i, drag(ev, v0, x0, y0)); });
    }
    return e;
  }
  const knobDrag = (i) => (ev, v0, x0, y0) => v0 + (y0 - ev.clientY) * (F[i][3] - F[i][2]) / (ev.shiftKey ? 900 : 150);

  // ---- head: the readout and its hint line
  const head = el("div", "hd");
  const seg = el("div", "seg", head), ro = el("s", "", seg), roU = el("em", "", seg);
  seg.id = "tune-ro";
  const hint = el("div", "line", head);
  hint.id = "tune-hint";
  function show(i, v) {
    const [name, def, lo, hi] = F[i], [unit, h] = meta(i), d = String(hi).length;
    ro.textContent = String(v[i]).padStart(d, " "); ro.dataset.ghost = "8".repeat(d);
    roU.textContent = unit || "value";
    hint.replaceChildren(el("b", "", null, name), ` · ${lo} to ${hi}${unit ? " " + unit : ""} · default ${def}${h ? " · " + h : ""}`);
  }

  // ---- ladders: the track + play ladder and the rocker windows on one mV axis
  const TP = [], ROCK = new Map();
  let pair = null;
  F.forEach(([name], i) => {
    let m;
    if ((m = name.match(/^(track|play)_mv_(\d+)$/))) TP.push([m[1][0] + m[2], i]);
    else if ((m = name.match(/^(\w+)_mv_(lo|hi)$/))) { if (!ROCK.has(m[1])) ROCK.set(m[1], {}); ROCK.get(m[1])[m[2]] = i; }
    else if (name === "pair_mv") pair = i;
  });
  for (const [k, w] of ROCK) if (w.lo == null || w.hi == null) ROCK.delete(k); // half a window: a knob
  const ladIdx = [...TP.map(([, i]) => i), ...[...ROCK.values()].flatMap((w) => [w.lo, w.hi])];
  const AX = Math.ceil(Math.max(...ladIdx.map((i) => F[i][3])) / 100) * 100, W = 1256, X0 = 30, PX = (W - 66) / AX;
  const x = (v) => X0 + Math.min(v, AX) * PX;
  const svg = sv("svg", { class: "dia", viewBox: `0 0 ${W} 300` });
  const absX = (ev) => { const r = svg.getBoundingClientRect(); return ((ev.clientX - r.left) * (W / r.width) - X0) / PX; };
  const ax = sv("g", { class: "axis" }, svg);
  for (let v = 0; v <= AX; v += 50) {
    const maj = v % 500 === 0;
    sv("line", { class: maj ? "maj" : "", x1: x(v), x2: x(v), y1: 276, y2: maj ? 286 : 281 }, ax);
    if (maj) sv("text", { class: "n", x: x(v), y: 299, "text-anchor": "middle" }, ax, v);
  }
  sv("text", { x: x(AX) + 8, y: 285 }, ax, "mv");
  const groove = sv("rect", { class: "groove", y: 40, height: 40, rx: 3 }, svg);
  draws.push(() => {
    const on = TP.some(([, i]) => i === sel);
    groove.style.display = on ? "" : "none";
    if (on) { groove.setAttribute("x", x(F[sel][2])); groove.setAttribute("width", (F[sel][3] - F[sel][2]) * PX); }
  });
  // a handle: a rung between y1..y2, a cap under it, its value printed; drag = absolute on the axis
  const handle = (i, y1, y2, extra) => {
    const g = sv("g", { class: "h" }, svg), rung = sv("line", { class: "rung", y1, y2 }, g), cap = sv("rect", { class: "cap", y: y2 + 6, width: 12, height: 18, rx: 2 }, g);
    bind(g, i, { drag: absX });
    const more = extra(g);
    draws.push((v) => { const px = x(v[i]); rung.setAttribute("x1", px); rung.setAttribute("x2", px); cap.setAttribute("x", px - 6); more(px, v); });
    return g;
  };
  if (TP.length) {
    sv("text", { x: X0 - 8, y: 20 }, svg, "track + play ladder");
    sv("line", { class: "stile", x1: x(0), x2: x(AX), y1: 46, y2: 46 }, svg);
    sv("line", { class: "stile", x1: x(0), x2: x(AX), y1: 74, y2: 74 }, svg);
    TP.forEach(([lab, i], k) => {
      const up = k % 2;
      const g = handle(i, 46, 74, (g) => {
        const t = sv("text", { y: 37, "text-anchor": "middle" }, g, lab), n = sv("text", { class: "n", y: up ? 128 : 114, "text-anchor": "middle" }, g);
        const lamp = sv("circle", { class: "lampc", cy: up ? 137 : 123, r: 2 }, g);
        return (px, v) => { t.setAttribute("x", px); n.setAttribute("x", px); n.textContent = v[i]; lamp.setAttribute("cx", px); lamp.style.display = v[i] === F[i][1] ? "none" : ""; };
      });
      if (lab[0] === "p") g.querySelector(".rung").classList.add("p");
    });
  }
  if (ROCK.size || pair != null) {
    sv("text", { x: X0 - 8, y: 168 }, svg, "rocker + volume windows");
    sv("rect", { class: "win", x: x(0), y: 180, width: AX * PX, height: 34, rx: 4 }, svg);
    const NAME = { vdn: "vol -", vup: "vol +" };
    for (const [k, { lo, hi }] of ROCK) {
      const lit = sv("rect", { class: "winlit", y: 184, height: 26, rx: 2 }, svg), t = sv("text", { class: "wl", y: 201, "text-anchor": "middle" }, svg, NAME[k] ?? k);
      draws.push((v) => { lit.setAttribute("x", x(v[lo])); lit.setAttribute("width", Math.max(0, (v[hi] - v[lo]) * PX)); t.setAttribute("x", (x(v[lo]) + x(v[hi])) / 2); });
      [lo, hi].forEach((i, e) => handle(i, 180, 214, (g) => {
        const n = sv("text", { class: "n", y: 234, "text-anchor": e ? "start" : "end" }, g);
        return (px, v) => { n.setAttribute("x", px + (e ? 9 : -9)); n.textContent = v[i]; };
      }));
    }
    if (pair != null) handle(pair, 180, 214, (g) => {
      const n = sv("text", { class: "n", y: 258 }, g);
      return (px, v) => { n.setAttribute("x", px + 10); n.textContent = `pair ${v[pair] || "off"}`; };
    });
  }

  // ---- cpu: every cost (cy_*) on one frame budget; lit costs are in the load, a count each
  const COST = F.map((_, i) => i).filter((i) => F[i][0].startsWith("cy_") && !unused(i));
  const FRAME = Math.max(...COST.map((i) => F[i][3]));
  const inLoad = new Map([["cy_overhead", 1], ["cy_voice", 4], ["cy_filter", 1], ["cy_color", 1], ["cy_wah", 1]].filter(([n]) => n in T.I).map(([n, c]) => [T.I[n], c]));
  const bud = el("div", "bud"), budax = el("div", "budax");
  for (const v of [...Array(Math.floor(FRAME / 200) + 1).keys()].map((k) => k * 200).concat(FRAME % 200 ? [FRAME] : [])) {
    el("i", "", budax).style.left = `${(v / FRAME) * 100}%`;
    el("span", "", budax, v).style.left = `${(v / FRAME) * 100}%`;
  }
  const pct = T.I.budget_pct;
  const sum = el("div", "sum");
  el("span", "engr", sum, "load");
  const sseg = el("div", "seg sm", sum), sv0 = el("s", "", sseg);
  sv0.dataset.ghost = "8".repeat(String(FRAME).length); el("em", "", sseg, "cycles");
  const sumT = el("span", "engr", sum);
  el("span", "engr hint2", sum, "light a cost to put it in the load · drag or scroll a block to retune it");
  const load = el("div", "load");
  const blocks = COST.map((i) => bind(el("div", "blk", bud), i, { span: 300, drag: (ev, v0, x0) => v0 + (ev.clientX - x0) * (ev.shiftKey ? .2 : 1.15) }));
  if (pct != null) {
    const lim = bind(el("div", "lim", bud), pct, { drag: (ev) => { const r = bud.getBoundingClientRect(); return ((ev.clientX - r.left) / r.width) * 100; } });
    const lab = el("span", "engr", lim);
    draws.push((v) => { lim.style.left = `${v[pct]}%`; lab.textContent = `budget ${v[pct]}%`; });
  }
  COST.forEach((i) => {
    const b = bind(el("button", "", load), i, { keys: false });
    b.type = "button"; b.dataset.load = "";
    el("i", "lamp", b); b.append(words(F[i][0]));
    const xn = el("span", "x", b), num = el("span", "mono", b);
    b.onclick = () => { if (inLoad.has(i)) inLoad.delete(i); else inLoad.set(i, 1); draw(); };
    b.addEventListener("wheel", (ev) => { if (!inLoad.has(i)) return; ev.preventDefault(); inLoad.set(i, Math.max(1, Math.min(8, inLoad.get(i) + (ev.deltaY < 0 ? 1 : -1)))); draw(); }, { passive: false });
    draws.push((v) => { const n = inLoad.get(i); b.setAttribute("aria-pressed", !!n); xn.textContent = n > 1 ? `×${n}` : ""; num.textContent = v[i]; });
  });
  draws.push((v) => {
    const lim = pct != null ? (v[pct] / 100) * FRAME : FRAME;
    let at = 0;
    COST.forEach((i, k) => {
      const b = blocks[k], n = inLoad.get(i) ?? 0, w = v[i] * n, vis = Math.min(w, FRAME - at);
      b.hidden = !n || vis <= 0; // past the frame's end: in the total, not drawn
      if (!b.hidden) {
        b.style.left = `calc(${(at / FRAME) * 100}% + 1px)`; b.style.width = `calc(${(vis / FRAME) * 100}% - 2px)`;
        b.textContent = w / FRAME > .04 ? words(F[i][0]) + (n > 1 ? ` ×${n}` : "") : "";
        b.classList.toggle("over", at + w > lim);
      }
      at += w;
    });
    sv0.textContent = String(at).padStart(sv0.dataset.ghost.length, " ");
    sumT.textContent = at > lim ? `over the budget by ${Math.round(at - lim)}` : `${Math.round(lim - at)} under the budget`;
  });

  // ---- the rest: each group's unclaimed fields as its parts
  const rest = el("div", "rest");
  const knob = (i, parent) => {
    const k = bind(el("div", "knob", parent), i, { drag: knobDrag(i) });
    el("div", "dial", k).append(el("b"));
    el("span", "", k, words(F[i][0]));
    const em = el("em", "", k);
    draws.push((v) => { k.style.setProperty("--v", (v[i] - F[i][2]) / (F[i][3] - F[i][2])); em.textContent = v[i]; });
  };
  const groups = T.GROUPS.map(([title, a, b]) => [title, T.I[a], T.I[b]]);
  const last = Math.max(...groups.map((g) => g[2]));
  if (last < F.length - 1) groups.push(["other", last + 1, F.length - 1]); // fields no group names yet
  for (const [title, a, b] of groups) {
    const idx = [...Array(b - a + 1).keys()].map((k) => a + k).filter((i) => !claimed.has(i));
    if (!idx.length) continue;
    const p = el("div", "grp", rest);
    el("h3", "sub", p, title);
    const leds = idx.filter((i) => /^led_\d+$/.test(F[i][0]));
    if (leds.length) {
      const row = el("div", "ledrow", p);
      for (const i of leds) {
        const d = bind(el("div", "", row), i, { drag: knobDrag(i) });
        const lamp = el("i", "lamp", d);
        el("span", "engr", d, ledLabel(i));
        const s = el("s", "", el("div", "seg sm", d));
        s.dataset.ghost = "8".repeat(String(F[i][3]).length);
        d.addEventListener("click", () => set(i, val(i) >= F[i][3] ? F[i][2] : val(i) + 1));
        draws.push((v) => { s.textContent = v[i]; lamp.classList.toggle("on", i === sel); lamp.classList.toggle("dim", i !== sel); });
      }
    }
    const kn = el("div", "knobs"), ks = el("div", "keys");
    for (const i of idx.filter((i) => !leds.includes(i))) {
      const c = choices(i), lo = F[i][2], hi = F[i][3];
      if (c && c.length <= hi - lo + 1) {
        const box = el("div", "choice vchoice", p);
        box.setAttribute("role", "group"); box.setAttribute("aria-label", F[i][0]);
        c.forEach((l, k) => {
          const b = bind(el("button", "", box, l), i, { keys: false });
          b.type = "button"; b.onclick = () => set(i, k);
          draws.push((v) => b.setAttribute("aria-pressed", v[i] === k));
        });
      } else if (lo === 0 && hi === 1) {
        const b = bind(el("button", "k flat", ks), i, { keys: false });
        b.type = "button"; b.setAttribute("aria-label", F[i][0]);
        el("i", "", b); el("b", "", b); el("span", "", b, toggleLabel(i));
        b.onclick = () => set(i, val(i) ? 0 : 1);
        draws.push((v) => b.setAttribute("aria-pressed", !!v[i]));
      } else knob(i, kn);
    }
    p.append(kn, ks);
    if (!kn.children.length) kn.remove();
    if (!ks.children.length) ks.remove();
  }

  // ---- the hidden inputs page.mjs reads; every field got a control above
  const store = el("div");
  store.hidden = true; store.append(...inputs);
  inputs.forEach((x) => { x.oninput = onEdit; x._hw = draw; });
  box.replaceChildren(head, el("h3", "sub", null, "ladders · key voltage, adc in"), svg,
    el("h3", "sub", null, `cpu · one 48 khz frame, ${FRAME} cycles`), bud, budax, sum, load, el("h3", "sub", null, "the rest"), rest, store);
  draw();
}
