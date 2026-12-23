// SPDX-License-Identifier: Apache-2.0
// sp-1ll's panels speak the rack's hardware language: every native control the page makes (page.mjs,
// rack.mjs) stays in the DOM, so the page still reads and writes it, and is shown as a control of ours:
// a select as a row of lit selectors (few short choices) or a readout that opens a lit menu, a file
// input as a key, an input[data-knob] as a knob with a value arc. Checkboxes, number readouts and label
// strips are CSS (rack.css). New controls are picked up as the page draws them.
const el = (tag, cls, parent, text) => { const e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = text; parent?.appendChild(e); return e; };
const nameOf = (x) => x.ariaLabel || x.labels?.[0]?.textContent.trim() || "";
const fire = (x) => { x.dispatchEvent(new Event("input", { bubbles: true })); x.dispatchEvent(new Event("change", { bubbles: true })); };

// a value set from code redraws the control that shows it
for (const [P, keys] of [[HTMLSelectElement.prototype, ["value", "selectedIndex"]], [HTMLInputElement.prototype, ["value"]]]) {
  for (const k of keys) {
    const d = Object.getOwnPropertyDescriptor(P, k);
    Object.defineProperty(P, k, { ...d, set(v) { d.set.call(this, v); this._hw?.(); } });
  }
}

const LED_MAX = 6, LED_CHARS = 40; // more, or longer, choices than this get a readout and a lit menu

// ---- the lit menu: a readout you press lays out every choice as a lit entry on a plate ----
let cur = null; // the open menu: { b (its readout), m }
/** Close the open menu; refocus: give the focus back to its readout. */
export function closeMenu(refocus = false) {
  if (!cur) return;
  const { b, m } = cur;
  cur = null;
  m.remove(); b.setAttribute("aria-expanded", "false");
  if (refocus) { if (b.isConnected) b.focus(); else focusPick(b.ariaLabel); }
}
/** Focus the readout named label (a redraw may have made it anew); open: press it too. */
export function focusPick(label, open = false) {
  const b = [...document.querySelectorAll("button.pick")].find((x) => x.ariaLabel === label);
  if (!b) return;
  b.focus();
  if (open) b.click();
}
/** After a redraw: a menu whose readout was drawn anew opens again on the new one. */
export function keepOpen() {
  if (!cur || cur.b.isConnected) return;
  const l = cur.b.ariaLabel;
  cur.m.remove(); cur = null;
  focusPick(l, true);
}
// nothing on the page is dragged away: a press that the browser turns into a drag would take the pointer from its control
addEventListener("dragstart", (e) => e.preventDefault());
// a knob is turned by the main button only, and while one is held no other pointer presses anything
let held = null;
addEventListener("pointerdown", (e) => {
  const k = e.target.closest?.(".knob");
  if (held ? e.pointerId !== held.id : k && e.button !== 0) { e.stopImmediatePropagation(); e.preventDefault(); return; }
  if (k) held = { id: e.pointerId };
}, true);
for (const ev of ["pointerup", "pointercancel"]) addEventListener(ev, (e) => { if (held && e.pointerId === held.id) held = null; else if (held) e.stopImmediatePropagation(); }, true);
addEventListener("click", (e) => { if (held) { e.stopImmediatePropagation(); e.preventDefault(); } }, true);
addEventListener("pointerdown", (e) => { if (cur && !cur.m.contains(e.target) && !cur.b.contains(e.target)) closeMenu(); }, true);

/** Lay the menu spec() out for readout b in host (a positioned box; o.fill: the menu spans it, o.up: opens above).
 *  spec() -> { title, aside, cols (grid columns; 0 = a list), entries: [{ text, note (cost, bpm), sub (one line),
 *  why (a refusal or a limit), on (lit), refused (a double flash), span, disabled, act }], foot: () => [nodes] }. */
function openMenu(b, spec, host, o) {
  closeMenu();
  const s = spec(), m = el("div", `menu${o.fill ? " fill" : ""}${o.up ? " up" : ""}`);
  m.ariaLabel = b.ariaLabel;
  if (s.title || s.aside) { const hd = el("div", "mhd", m); el("span", "engr", hd, s.title || ""); el("span", "mono", hd, s.aside || ""); }
  const cols = s.cols || 1, g = el("div", s.cols ? "grid" : "list", m), label = b.ariaLabel;
  if (s.cols) g.style.setProperty("--cols", s.cols);
  for (const x of s.entries) {
    const e = el("button", `entry${x.span ? " span" : ""}`, g); e.type = "button";
    e.setAttribute("aria-pressed", !!x.on); e.disabled = !!x.disabled;
    el("span", `led${x.on ? " on" : x.refused ? " refused" : ""}`, e);
    el("b", "", e, x.text); el("span", "mono", e, x.note ?? "");
    if (x.sub) el("p", "", e, x.sub);
    if (x.why) el("p", "why", e, x.why);
    e.onclick = () => { closeMenu(); x.act(); if (b.isConnected) b.focus(); else focusPick(label); };
  }
  if (s.foot) el("div", "mft", m).append(...s.foot());
  m.addEventListener("keydown", (e) => {
    if (e.key === "Escape") { e.preventDefault(); e.stopPropagation(); closeMenu(true); return; }
    const d = { ArrowRight: 1, ArrowLeft: -1, ArrowDown: cols, ArrowUp: -cols }[e.key], es = [...g.children], i = es.indexOf(e.target);
    if (!d || i < 0) return;
    e.preventDefault();
    es[Math.min(es.length - 1, Math.max(0, i + (cols === 1 ? Math.sign(d) : d)))].focus();
  });
  host.classList.add("anchor");
  host.append(m);
  b.setAttribute("aria-expanded", "true");
  cur = { b, m };
  const r = m.getBoundingClientRect(), over = r.right - (document.documentElement.clientWidth - 8);
  if (over > 0 && !o.fill) m.style.left = `${-Math.min(over, r.left - 8)}px`; // kept on the page
  (g.querySelector("[aria-pressed=true]:not([disabled])") || g.querySelector(".entry:not([disabled])") || m.querySelector("button, input"))?.focus();
}

/** A readout you press. o: { label, text, tag (engraved beside it), wide, fill, up, host (default: the readout's
 *  parent), spec (openMenu's) }. Enter or Space opens the menu, arrows move, Enter picks, Escape closes; the focus
 *  comes back to the readout. */
export function readout(o) {
  const b = el("button", `pick${o.wide ? " wide" : ""}`); b.type = "button";
  b.ariaLabel = o.label; b.setAttribute("aria-haspopup", "true"); b.setAttribute("aria-expanded", "false");
  b.onclick = (e) => { e.stopPropagation(); if (cur?.b === b) closeMenu(); else openMenu(b, o.spec, o.host || b.parentElement, o); };
  pickText(b, o.text, o.tag);
  return b;
}
const pickText = (b, text, tag) => { b.replaceChildren(el("span", "ro", null, text)); if (tag) el("span", "engr", b, tag); };

function upSelect(s) {
  const w = el("span", "hw-sel");
  s.after(w);
  s.classList.add("sr"); s.tabIndex = -1;
  const pick = (i) => { if (i < 0 || i >= s.options.length || i === s.selectedIndex) return; s.selectedIndex = i; fire(s); };
  // option data-short (the entry's text), data-note, data-sub, data-span; select data-cols, data-tag, data-menu (always a menu)
  const spec = () => {
    const opts = [...s.options];
    return { cols: +s.dataset.cols || (opts.every((o) => (o.dataset.short || o.text).length <= 12) ? 3 : 0),
      entries: opts.map((o, j) => ({ text: o.dataset.short || o.text, note: o.dataset.note, sub: o.dataset.sub, span: o.hasAttribute("data-span"),
        on: j === s.selectedIndex, disabled: s.disabled || o.disabled, act: () => pick(j) })) };
  };
  let b = null;
  const draw = () => {
    const opts = [...s.options], i = s.selectedIndex, name = nameOf(s);
    w.hidden = s.hidden;
    const led = !s.hasAttribute("data-menu") && opts.length <= LED_MAX && opts.reduce((n, o) => n + o.text.length, 0) <= LED_CHARS;
    w.className = led ? "hw-sel choice" : "hw-sel menu-sel";
    w.setAttribute("role", "group"); w.setAttribute("aria-label", name);
    if (led) {
      if (b && cur?.b === b) closeMenu();
      b = null;
      w.replaceChildren(...opts.map((o, j) => {
        const x = el("button", "", null, o.text); x.type = "button";
        x.setAttribute("aria-pressed", j === i); x.disabled = s.disabled || o.disabled;
        x.onclick = () => pick(j);
        return x;
      }));
      return;
    }
    if (!b) { b = readout({ label: name, spec, host: w }); w.replaceChildren(b); }
    b.ariaLabel = name; b.disabled = s.disabled;
    pickText(b, opts[i]?.text ?? "--", s.dataset.tag);
    if (cur?.b === b) openMenu(b, spec, w, {}); // its choices changed while it was open
  };
  s._hw = draw;
  new MutationObserver(draw).observe(s, { childList: true, subtree: true, attributes: true, attributeFilter: ["hidden", "disabled"] });
  draw();
}

function upFile(f) {
  const label = f.labels?.[0], b = el("button", "hw-file", null, label?.textContent.trim() || "choose file");
  b.type = "button";
  b.onclick = () => f.click();
  if (label) label.hidden = true;
  f.classList.add("sr"); f.tabIndex = -1;
  f.after(b);
}

/** input[type=number][data-knob]: a knob over min..max. */
function upKnob(x) {
  const lo = +x.min, hi = +x.max, w = el("div", "knob");
  w.tabIndex = 0; w.setAttribute("role", "slider"); w.setAttribute("aria-label", nameOf(x));
  w.setAttribute("aria-valuemin", lo); w.setAttribute("aria-valuemax", hi);
  el("div", "dial", w).append(el("b"));
  el("span", "", w, x.dataset.knob || nameOf(x));
  const val = el("em", "", w);
  const draw = () => { const v = +x.value; w.style.setProperty("--v", (v - lo) / (hi - lo)); val.textContent = v === lo && x.dataset.zero ? x.dataset.zero : x._say ? x._say(v) : String(v); w.setAttribute("aria-valuenow", v); if (x._say) w.setAttribute("aria-valuetext", x._say(v)); }; // (x._say: the value in its own unit)
  const set = (v) => { v = Math.min(hi, Math.max(lo, Math.round(v))); if (v !== +x.value) { x.value = v; fire(x); } };
  let y0 = 0, acc = 0; // the drag moves the value from where it is (a value set from outside in the middle of one is where it goes on from)
  w.addEventListener("pointerdown", (e) => { w.setPointerCapture(e.pointerId); y0 = e.clientY; acc = 0; });
  w.addEventListener("pointermove", (e) => {
    if (!w.hasPointerCapture(e.pointerId)) return;
    acc += (y0 - e.clientY) * (hi - lo) / 150; y0 = e.clientY;
    const d = Math.trunc(acc);
    if (d) { acc -= d; set(+x.value + d); }
  });
  w.addEventListener("keydown", (e) => { const d = { ArrowUp: 1, ArrowRight: 1, ArrowDown: -1, ArrowLeft: -1, PageUp: 10, PageDown: -10 }[e.key]; if (d) { set(+x.value + d); e.preventDefault(); } });
  x._hw = draw;
  x.classList.add("sr"); x.tabIndex = -1;
  const lab = x.labels?.[0]; if (lab) lab.hidden = true;
  x.after(w);
  draw();
}

function up(root) {
  for (const s of root.querySelectorAll("select:not([data-hw])")) { s.dataset.hw = ""; upSelect(s); }
  for (const f of root.querySelectorAll("input[type=file]:not([data-hw])")) { f.dataset.hw = ""; upFile(f); }
  for (const x of root.querySelectorAll("input[data-knob]:not([data-hw])")) { x.dataset.hw = ""; upKnob(x); }
}

/** Upgrade every control under root now and as the page adds more. */
export function hardware(root = document.body) {
  up(root);
  new MutationObserver((ms) => { if (ms.some((m) => m.addedNodes.length)) up(root); }).observe(root, { childList: true, subtree: true });
}
