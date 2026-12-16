// SPDX-License-Identifier: Apache-2.0
// The command palette on a studio page: commands.json with the page's handlers, the navigation
// handlers every page shares (run.browser.page "*"), the palette itself and its hint.
//   const reg = await studioPalette("device", { spikeStep, spikeSelfwrite });
// The handler map stays a flat object literal: tools/web/test/palette.mjs reads it per page.
import { createRegistry } from "./palette/registry.mjs";
import { mountPalette, confirmCommand, keyLabel } from "./palette/palette.mjs";
import { POTATO_KEY, rememberPotato } from "./device.mjs";

const at = (rel) => new URL(rel, import.meta.url).href;
const go = (url) => () => {
  const u = at(url);
  if (u === location.href) dispatchEvent(new HashChangeEvent("hashchange")); // same tab link again
  else location.assign(u);
};

/** sprl.go.<page> handlers (commands.json run.browser.handler) -> URL. Device tabs use #flash /
 * #spike (device/page.mjs). The CLI twin is `sprl studio --page <page>` (tools/desktop/lib.js PAGES). */
export const NAV = {
  "go.device": "../device/",
  "go.flash": "../device/#flash",
  "go.spike": "../device/#spike",
  "go.editors": "../editors/",
  "go.led": "../editors/led.html",
  "go.input": "../editors/input.html",
  "go.manifest": "../editors/manifest.html",
  "go.catalog": "../catalog/",
  "go.preview": "../preview/",
  "go.agent": "../agent/",
};

/** The other every-page handlers. studio.potato: the CLI twin is `sprl studio --potato <mode>`,
 * which the page stores from ?potato= (rememberPotato). */
export const SHARED = {
  "studio.potato": ({ mode }) => { localStorage.setItem(POTATO_KEY, mode); },
};

/**
 * The host route for run.host commands: POST {id, args} to the agent server's /agent/run through
 * the studio's proxy (app://sprl/agent-api/, tools/desktop/main.js adds the token). The server
 * runs it on its "studio" channel: a human at the keyboard. Device commands get here only after
 * the palette's confirm dialog, so they carry confirm: true; a destructive one needs `typed`, the
 * word typed in a typed confirm. -> a palette result, or null when no agent server answers (no
 * studio, no server, or a plain browser): the caller then copies the CLI command.
 */
export async function hostRun(def, args, { fetch = globalThis.fetch, url = at("../agent-api/run"), typed } = {}) {
  const body = { id: def.id, args: def.effect === "device" || def.effect === "destructive" ? { ...args, confirm: true } : args };
  if (typed !== undefined) body.typed = typed;
  let r, o;
  try {
    r = await fetch(url, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
    if (!r.ok) return null;
    o = (await r.json()).structuredContent || {};
  } catch {
    return null;
  }
  if (o.ok === false) return { ok: false, text: `${def.title}: ${o.error || o.stderr?.split("\n").at(-1) || "failed"} (agent server)` };
  const last = (o.text || "").trim().split("\n").at(-1);
  return { ok: true, text: `${def.title}: ran on the agent server (${o.decision || "ok"})${last ? `. ${last}` : ""}` };
}

/** true when an agent server answers through the studio's proxy, so hostRun() will run commands. */
export async function hostReady({ fetch = globalThis.fetch, url = at("../agent-api/state") } = {}) {
  try {
    return (await fetch(url)).ok;
  } catch {
    return false;
  }
}

/** The agent server's /agent/state through the studio's proxy, or null when no server answers. */
export async function agentState({ fetch = globalThis.fetch, url = at("../agent-api/state") } = {}) {
  try {
    const r = await fetch(url, { cache: "no-store" });
    return r.ok ? await r.json() : null;
  } catch {
    return null;
  }
}

/**
 * /agent/state (null: no server, or it went away) -> what the agent banner shows, or null to hide
 * it. DOM-free. held: the agent may open the device's serial port (target usb, not stopped), so a
 * Web Serial connect on this page may fail or conflict.
 */
export function agentBanner(state) {
  if (!state || typeof state !== "object") return null;
  const target = String(state.target);
  const held = target === "usb" && !state.stopped;
  return {
    title: state.stopped ? "Agent stopped." : `Agent server running (target: ${target}).`,
    note: state.stopped ? "New agent calls fail until you resume it." : held ? "It holds the device's serial port." : "",
    button: state.stopped ? "Resume" : "Stop",
    action: state.stopped ? "resume" : "stop",
    held,
  };
}

/** The "agent active" banner on a studio page: polls every 2 s while the page is visible. */
function agentBannerMount(root) {
  const title = document.createElement("strong");
  const note = document.createTextNode("");
  const open = Object.assign(document.createElement("a"), { href: at("../agent/"), textContent: "Open Agent window" });
  const btn = Object.assign(document.createElement("button"), { type: "button" });
  const p = Object.assign(document.createElement("p"), { className: "banner", id: "agent-banner", hidden: true });
  p.setAttribute("role", "status");
  p.append(title, " ", note, " ", open, " ", btn);
  const tabs = document.querySelector("nav.tabs");
  if (tabs) tabs.after(p);
  else root.prepend(p);
  let view = null, timer = 0;
  const show = (v) => {
    view = v;
    p.hidden = !v;
    if (v) {
      title.textContent = v.title;
      note.textContent = v.note;
      btn.textContent = v.button;
    }
    for (const w of document.querySelectorAll("[data-agent-port]")) w.hidden = !v?.held;
  };
  const poll = async () => show(agentBanner(await agentState()));
  btn.addEventListener("click", async () => {
    if (!view) return;
    btn.disabled = true;
    try {
      await fetch(at(`../agent-api/${view.action}`), { method: "POST", headers: { "Content-Type": "application/json" }, body: "{}" });
    } catch { /* server gone: the poll hides the banner */ }
    btn.disabled = false;
    poll();
  });
  const run = () => {
    clearInterval(timer);
    if (document.hidden) return;
    poll();
    timer = setInterval(poll, 2000);
  };
  document.addEventListener("visibilitychange", run);
  run();
}

const mac = () =>/mac/i.test(navigator.userAgentData?.platform || navigator.platform || "");

/**
 * The native file input draws "Choose File" / "No file chosen" itself, and no CSS can lowercase it.
 * Each input[type=file] under root stays (visually hidden; the page still reads it and its label
 * still opens it) behind a button of ours and the chosen file's name.
 */
export function fileButtons(root = document) {
  for (const input of root.querySelectorAll("input[type=file]:not([data-wrapped])")) {
    input.dataset.wrapped = "";
    const label = input.labels?.[0]?.textContent.trim();
    const btn = Object.assign(document.createElement("button"), { type: "button", textContent: "choose file" });
    if (label) btn.setAttribute("aria-label", `${label}: choose file`);
    const name = Object.assign(document.createElement("span"), { className: "file-name muted", textContent: "no file chosen" });
    btn.addEventListener("click", () => input.click());
    input.addEventListener("change", () => { name.textContent = [...input.files].map((f) => f.name).join(", ") || "no file chosen"; });
    input.classList.add("sr");
    input.tabIndex = -1;
    input.after(btn, name);
  }
}

/**
 * Registry + palette for `page` (device | editors | catalog | preview). handlers: run.browser
 * handler name -> function.
 * -> the registry; the page keeps `when` current with reg.setContext().
 */
export async function studioPalette(page, handlers) {
  // after theme.css, so `.pal-confirm button` wins over `.studio button` at equal specificity
  document.head.append(Object.assign(document.createElement("link"), { rel: "stylesheet", href: at("palette/palette.css") }));
  rememberPotato(); // `sprl studio --potato <mode>` opens the first page with ?potato=<mode>
  fileButtons();
  const reg = createRegistry({ confirm: confirmCommand });
  const nav = Object.fromEntries(Object.entries(NAV).map(([h, url]) => [h, go(url)]));
  await reg.load(at("commands.json"), { page, handlers: { ...nav, ...SHARED, ...handlers }, host: (def, args) => hostRun(def, args) });
  reg.setContext({ serial: "serial" in navigator, [`page.${page}`]: true });
  reg.seal();
  const root = document.querySelector(".studio") || document.body;
  const pal = mountPalette(reg, { root, page, hostReady: () => hostReady() });
  const tabs = document.querySelector("nav.tabs");
  if (tabs) {
    const hint = Object.assign(document.createElement("span"), { className: "hint mono",
      textContent: `${keyLabel("mod+shift+p", mac() ? "mac" : "")}: commands`, title: "Open the command palette" });
    hint.addEventListener("click", () => pal.open());
    tabs.append(hint);
  }
  if (page !== "agent") agentBannerMount(root); // the agent page shows the server itself
  return reg;
}
