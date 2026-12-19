// SPDX-License-Identifier: Apache-2.0
// sp-1ll's panels speak the rack's hardware language: every native control the page makes (page.mjs,
// rack.mjs) stays in the DOM, so the page still reads and writes it, and is shown as a control of ours:
// a select as a row of lit selectors (few short choices) or a stepped encoder with a readout, a file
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

const LED_MAX = 6, LED_CHARS = 40; // more, or longer, choices than this get an encoder

function upSelect(s) {
  const w = el("span", "hw-sel");
  s.after(w);
  s.classList.add("sr"); s.tabIndex = -1;
  const pick = (i) => { if (i < 0 || i >= s.options.length || i === s.selectedIndex) return; s.selectedIndex = i; fire(s); };
  const draw = () => {
    const opts = [...s.options], i = s.selectedIndex, name = nameOf(s);
    w.hidden = s.hidden;
    const led = !s.hasAttribute("data-enc") && opts.length <= LED_MAX && opts.reduce((n, o) => n + o.text.length, 0) <= LED_CHARS;
    w.className = led ? "hw-sel choice" : "hw-sel enc";
    w.setAttribute("role", "group"); w.setAttribute("aria-label", name);
    if (led) {
      w.replaceChildren(...opts.map((o, j) => {
        const b = el("button", "", null, o.text); b.type = "button";
        b.setAttribute("aria-pressed", j === i); b.disabled = s.disabled || o.disabled;
        b.onclick = () => pick(j);
        return b;
      }));
      return;
    }
    const step = (d, t) => { const b = el("button", "cap", null, d < 0 ? "−" : "+"); b.type = "button"; b.ariaLabel = `${name} ${t}`; b.disabled = s.disabled || i + d < 0 || i + d >= opts.length; b.onclick = () => pick(i + d); return b; };
    const ro = el("output", "ro", null, opts[i]?.text ?? "--");
    ro.onwheel = (e) => { if (s.disabled) return; e.preventDefault(); pick(s.selectedIndex + Math.sign(e.deltaY)); };
    w.replaceChildren(step(-1, "previous"), ro, step(1, "next"));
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
  const draw = () => { const v = +x.value; w.style.setProperty("--v", (v - lo) / (hi - lo)); val.textContent = v === lo && x.dataset.zero ? x.dataset.zero : String(v); w.setAttribute("aria-valuenow", v); };
  const set = (v) => { v = Math.min(hi, Math.max(lo, Math.round(v))); if (v !== +x.value) { x.value = v; fire(x); } };
  let y0 = 0, v0 = 0;
  w.addEventListener("pointerdown", (e) => { w.setPointerCapture(e.pointerId); y0 = e.clientY; v0 = +x.value; });
  w.addEventListener("pointermove", (e) => { if (w.hasPointerCapture(e.pointerId)) set(v0 + (y0 - e.clientY) * (hi - lo) / 150); });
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
