// SPDX-License-Identifier: Apache-2.0
// The agent window's DOM: polls /agent/state, reads /agent/events (SSE over fetch, so a plain
// browser can send the token as a header), renders, and answers approvals with the palette's
// confirm dialog. The logic is agent.mjs.
import * as A from "./agent.mjs";
import { confirmDialog } from "../assets/palette/palette.mjs";
import { studioPalette } from "../assets/commands.mjs";

studioPalette("agent", {}); // navigation + host commands; no agent-page commands

// Studio: app://sprl/agent-api/ (main.js adds the token). Plain browser: this server's /agent/,
// the token from the #fragment `sprl agent mcp --open-url` printed (never sent as part of a URL).
const studio = location.protocol === "app:";
const token = /(?:^#|&)t=([\w-]+)/.exec(location.hash)?.[1];
const BASE = studio ? "/agent-api/" : "/agent/";
const HDR = token ? { Authorization: `Bearer ${token}` } : {};
const api = (name, body) => fetch(BASE + name, body === undefined ? { headers: HDR, cache: "no-store" }
  : { method: "POST", headers: { ...HDR, "Content-Type": "application/json" }, body: JSON.stringify(body) });

const $ = (id) => document.getElementById(id);
const el = (tag, props = {}, ...kids) => {
  const e = Object.assign(document.createElement(tag), props);
  e.append(...kids);
  return e;
};

let st = A.initial(), showing = null;
const dispatch = (ev) => { st = A.reduce(st, ev); render(); };

async function poll() {
  try {
    const r = await api("state");
    dispatch(r.ok ? { type: "state", state: await r.json() } : { type: "down" });
  } catch {
    dispatch({ type: "down" });
  }
}

async function stream() {
  for (;;) {
    try {
      const r = await api("events");
      if (r.ok && r.body) {
        poll();
        const rd = r.body.pipeThrough(new TextDecoderStream()).getReader();
        let buf = "";
        for (let c; !(c = await rd.read()).done;) {
          const p = A.parseSSE(buf + c.value);
          buf = p.rest;
          for (const ev of p.events) dispatch(ev);
        }
      }
    } catch { /* server gone: retry */ }
    await poll();
    await new Promise((res) => setTimeout(res, 2000));
  }
}

// The status column's lamp: blinks while waiting for approval, lit while running, dim when it
// went through, dark when denied, failed or stopped.
const lamp = (s = "") => s === "waiting for approval" ? "blink" : s === "running" ? "on"
  : s === "dry run done" || s.endsWith(": ok") ? "dim" : "off";

function render() {
  const up = st.reach === "up";
  $("start").hidden = st.reach !== "down";
  $("server").hidden = st.reach === "down";
  $("stopped").hidden = !(up && st.stopped);
  $("facts").replaceChildren(...A.statusRows(st.server).flatMap(([k, v]) => [el("dt", { textContent: k }), el("dd", { textContent: v })]));
  const kill = $("kill");
  kill.disabled = !up;
  kill.textContent = st.stopped ? "resume agent" : "stop agent";
  kill.setAttribute("aria-pressed", String(!!st.stopped));
  $("feed-n").textContent = st.calls.length ? `(${st.calls.length}, newest first)` : "";
  const rows = st.calls.map((c) => {
    const tr = el("tr");
    const state = el("td");
    state.dataset.lamp = lamp(c.status);
    const res =c.result ? el("details", {}, el("summary", { textContent: c.status }), el("pre", { textContent: c.result }))
      : document.createTextNode(c.status || "");
    tr.append(el("td", { className: "mono", textContent: A.fmtTime(c.ts) }), el("td", { className: "mono", textContent: c.tool || "" }),
      el("td", {}, c.tier ? el("span", { className: `tier t-${c.tier}`, textContent: c.tier }) : ""),
      el("td", { className: "mono", textContent: A.argsSummary(c.args), title: JSON.stringify(c.args || {}) }),
      state, el("td", { textContent: c.channel || "" }));
    state.append(res);
    return tr;
  });
  $("feed").replaceChildren(...(rows.length ? rows : [el("tr", { className: "empty" }, el("td", { colSpan: 6, textContent: "no calls yet" }))]));
  approvals();
}

// One approval dialog at a time, oldest first. A request answered elsewhere (the terminal
// approver, a timeout, Stop) closes its dialog.
function approvals() {
  if (showing && !st.pending.some((p) => p.id === showing.id)) {
    document.querySelector("dialog.pal-confirm[open]")?.close();
    return;
  }
  if (showing || !st.pending.length) return;
  const req = (showing = st.pending[0]);
  confirmDialog(A.approvalDialog(req)).then(async (answer) => {
    try {
      if (st.pending.some((p) => p.id === req.id)) await api("decide", A.decideBody(req, answer));
    } finally {
      showing = null;
      render();
    }
  });
}

$("kill").addEventListener("click", async () => {
  await api(st.stopped ? "resume" : "stop", {});
  poll();
});

render();
stream();
setInterval(poll, 2000);
