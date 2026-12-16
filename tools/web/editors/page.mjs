// SPDX-License-Identifier: Apache-2.0
// Browser glue shared by the editor pages: an 8-LED face, the optional live link to a
// running sim (`sprl run`: GET /events, POST /input, docs/CONTRACTS.md §7) and file
// download/open. LED logic comes from ../preview/preview.js (window.PREVIEW), loaded first.
const P = globalThis.PREVIEW;
const NS = "http://www.w3.org/2000/svg";

/**
 * Draw the 8 LEDs (Track 1..4 row above Play 1..4, as the preview face's order) into `host`.
 * Returns set(duties[8]). onClick(i) makes the LEDs clickable (keyboard too).
 */
export function face(host, onClick) {
  const svg = document.createElementNS(NS, "svg");
  svg.setAttribute("viewBox", "0 0 200 90");
  svg.setAttribute("class", "face");
  const dots = P.LEDS.map((name, i) => {
    const c = document.createElementNS(NS, "circle");
    const row = i < 4 ? 0 : 1;
    c.setAttribute("cx", 30 + (i % 4) * 46);
    c.setAttribute("cy", 22 + row * 44);
    c.setAttribute("r", 13);
    c.setAttribute("class", "led");
    const t = document.createElementNS(NS, "title");
    t.textContent = name.replace("_", " ");
    c.appendChild(t);
    if (onClick) {
      c.setAttribute("tabindex", 0);
      c.setAttribute("role", "button");
      c.setAttribute("aria-label", name.replace("_", " "));
      c.addEventListener("click", () => onClick(i));
      c.addEventListener("keydown", (e) => { if (e.key === "Enter" || e.key === " ") { e.preventDefault(); onClick(i); } });
    }
    svg.appendChild(c);
    return c;
  });
  host.appendChild(svg);
  return (duty) => dots.forEach((c, i) => c.setAttribute("fill-opacity", P.ledOpacity(duty[i] || 0)));
}

/** Live sim LEDs into setFace; status text into statusEl. Offline (no sim) is fine. */
export function connectSim(setFace, statusEl, onLine) {
  if (typeof EventSource === "undefined" || location.protocol === "file:") {
    statusEl.textContent = "sim: offline (open this page through `sprl run` to preview live)";
    return;
  }
  const state = {}, es = new EventSource("/events");
  es.onopen = () => { statusEl.textContent = "sim: connected (LEDs below are the running sim's)"; };
  es.onmessage = (m) => {
    const line = JSON.parse(m.data);
    if (P.applyLine(state, line).length) setFace(P.LEDS.map((n) => state[n] || 0));
    if (onLine) onLine(line);
  };
  es.addEventListener("end", () => { es.close(); statusEl.textContent = "sim: ended"; });
  es.onerror = () => { es.close(); statusEl.textContent = "sim: offline (no `sprl run` behind this page)"; };
}

/** POST one §7 input to the sim; resolves to null or an error text. */
export function send(o) {
  return fetch("/input", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(o) })
    .then((r) => (r.ok ? null : r.text()), () => "sim not reachable");
}

export function download(name, text) {
  const a = document.createElement("a");
  a.href = URL.createObjectURL(new Blob([text], { type: "text/plain" }));
  a.download = name;
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
}

/**
 * sprl.editors.export's handler on an editor page: this page's kind runs `own` (the Export
 * button's function); another kind opens that editor with the command preselected.
 */
export const exportFile = (mine, own) => ({ kind }) => {
  if (kind === mine) return own();
  location.assign(`${kind}.html#palette=sprl.editors.export`);
};

/** Read a user-picked file as JSON. */
export const openJson = (input) => input.files[0].text().then(JSON.parse);

/** Show the problems (or "ok") in el; returns true if there were none. */
export function report(el, errs) {
  el.textContent = errs.length ? errs.join("\n") : "ok";
  el.className = errs.length ? "bad" : "good";
  return !errs.length;
}
