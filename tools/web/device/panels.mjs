// SPDX-License-Identifier: Apache-2.0
// Device page studio panels: the USB status strip, device information (INFO) and the launcher
// slot list (LIST), and install / start / erase on the selected slot; the mod slots (MOD_LIST,
// erase; installer 0.4.0+). Mods are sent from the mod library page (../catalog/). The installer protocol is
// ../sprl.js (window.SPRL, loaded first), as the installer page (tools/web/index.html, app.js) uses
// it. Opens only the installer's USB id, 1209:5370.
import { usbMode, usbStrip, slotPage, healthRows, MARKS_KEY, UNTESTED_WORD, trustSet, trustLabel, addMark, removeMark,
  parseMarks, untestedText, modRows } from "./studio.mjs";
import { confirmDialog } from "./page.mjs";
import { confirmDialog as typedConfirm } from "../assets/palette/palette.mjs";

const S = globalThis.SPRL;
const $ = (id) => document.getElementById(id);

// ---- slot trust: verified.json (tracked) + the user's own marks ---------------------------------
const stored = () => { try { return localStorage.getItem(MARKS_KEY); } catch { return null; } };
let listed = [], marks = parseMarks(stored()), trusted = trustSet(marks);
fetch("../assets/verified.json").then((r) => r.json()).then((v) => {
  listed = Array.isArray(v) ? v : [];
  setMarks(marks);
}, () => {});
function setMarks(m) {
  marks = m;
  try { localStorage.setItem(MARKS_KEY, JSON.stringify(m)); } catch { /* storage off: this session only */ }
  trusted = trustSet(listed, marks);
  renderSlots();
}
if (!document.querySelector('link[href$="palette/palette.css"]')) { // the typed confirm's sheet, if the palette hasn't loaded it
  document.head.append(Object.assign(document.createElement("link"), { rel: "stylesheet", href: "../assets/palette/palette.css" }));
}
/** Installing or starting an image that has not run on hardware: the palette's typed confirm. */
const confirmUntested = (title, text, what, ok) =>
  typedConfirm({ title, text, warning: untestedText(what), typed: UNTESTED_WORD, ok });

// ---- USB status strip ---------------------------------------------------------------------------
async function strip() {
  // Only ports this page was allowed to use show up (Web Serial); `connected` is false once unplugged.
  const ports = "serial" in navigator ? await navigator.serial.getPorts() : [];
  const infos = ports.filter((p) => p.connected !== false).map((p) => p.getInfo());
  const s = usbStrip(infos);
  $("usb-state").textContent = s.usb;
  $("usb-mode").textContent = s.mode;
}
if ("serial" in navigator) {
  navigator.serial.addEventListener("connect", strip);
  navigator.serial.addEventListener("disconnect", strip);
}
strip();

// ---- installer: INFO + LIST ---------------------------------------------------------------------
let port = null, link = null, busy = false, slots = Array(S.SLOTS).fill(null), page = 0, sel = null;
let mods = null, modSel = null; // MOD_LIST (null = not read: no installer, or one before 0.4.0)

function say(msg, error = false) {
  $("lib-status").textContent = msg;
  $("lib-status").classList.toggle("error", error);
}

function controls() {
  // one row: "connect installer…" until connected, then the slot actions in its place
  $("lib-connect").hidden = !!link;
  $("lib-connect").disabled = busy || !!port || !("serial" in navigator);
  for (const id of ["lib-push", "lib-boot", "lib-erase", "lib-refresh", "lib-mark"]) $(id).hidden = !link;
  $("lib-refresh").disabled = busy;
  const none = busy || sel === null;
  $("lib-push").disabled = none;
  $("lib-boot").disabled = none || !slots[sel];
  $("lib-erase").disabled = none || !slots[sel];
  $("lib-push").title = sel === null ? "pick a slot first" : `install a .sprl into slot ${sel}`;
  // the user's own mark toggles; an entry in verified.json can't be removed from here
  const e = sel === null ? null : slots[sel], sha = e?.sha256;
  const mine = !!sha && marks.some((m) => m.sha256 === sha), fixed = !!sha && !mine && trusted.has(sha);
  $("lib-mark").textContent = mine ? "remove run-on-hardware mark" : "mark as run on hardware";
  $("lib-mark").disabled = none || !e || fixed;
  $("lib-mark").title = fixed ? "listed in tools/web/assets/verified.json" : "only for an image you have run on this device yourself";
  const p = slotPage(slots, page, trusted);
  $("lib-prev").disabled = p.page === 0;
  $("lib-next").disabled = p.page === p.pages - 1;
  $("mod-erase").hidden = !link || !mods;
  $("mod-erase").disabled = busy || modSel === null || !mods?.[modSel];
}

function renderMods() {
  $("mod-list").replaceChildren(...(mods ? modRows(mods) : []).map((r) => {
    const li = document.createElement("li"), b = document.createElement("button");
    b.type = "button";
    b.className = "mono" + (r.n === modSel ? " sel" : "") + (r.empty ? " muted" : "");
    if (r.n === modSel) b.setAttribute("aria-current", "true");
    b.textContent = r.label;
    b.addEventListener("click", () => { modSel = r.n; renderMods(); });
    li.append(b);
    return li;
  }));
  controls();
}

function modSay(msg, error = false) {
  $("mod-status").textContent = msg;
  $("mod-status").classList.toggle("error", error);
}

async function loadMods(inf) {
  try {
    S.needMods(inf);
  } catch (e) {
    mods = null; renderMods();
    return modSay(e.message);
  }
  mods = await S.modListing(link);
  renderMods();
  modSay(`${mods.filter(Boolean).length} of ${S.MOD_SLOTS} mod slots in use. the engine reads them when it starts.`);
}

function renderSlots() {
  const p = slotPage(slots, page, trusted);
  page = p.page;
  $("lib-list").replaceChildren(...p.rows.map((r) => {
    const li = document.createElement("li"), b = document.createElement("button");
    b.type = "button";
    b.className = "mono" + (r.n === sel ? " sel" : "") + (r.empty ? " muted" : "");
    if (r.n === sel) b.setAttribute("aria-current", "true");
    b.textContent = r.label;
    b.addEventListener("click", () => { sel = r.n; renderSlots(); showSlot(); });
    li.append(b);
    return li;
  }));
  $("lib-page").textContent = `page ${p.page + 1}/${p.pages}`;
  controls();
}

function rows(el, kv) {
  el.replaceChildren(...kv.flatMap(([k, v]) => {
    const dt = document.createElement("dt"), dd = document.createElement("dd");
    dt.textContent = k; dd.textContent = v;
    return [dt, dd];
  }));
}

function showSlot() {
  const e = slots[sel];
  say(e ? `slot ${sel}: ${e.name} ${e.version}, ${e.size.toLocaleString()} B, led_icon 0b${e.led_icon.toString(2).padStart(8, "0")}, ` +
    trustLabel(trusted, e.sha256) : `slot ${sel}: empty`);
}

async function drop() {
  const p = port;
  port = link = null;
  if (p) try { await p.close(); } catch { /* unplugged */ }
  controls();
}

async function run(fn) {
  if (busy) return;
  busy = true; controls();
  try {
    await fn();
  } catch (e) {
    say(`Error: ${e.message}`, true);
    if (/closed the connection|device has been lost|NetworkError/i.test(e.message)) await drop();
  } finally {
    busy = false; controls();
  }
}

async function loadList() {
  say("Reading the library (LIST)…");
  slots = await S.listing(link);
  renderSlots();
  say(`Library read: ${slots.filter(Boolean).length} of ${S.SLOTS} slots in use.`);
}

$("lib-connect").addEventListener("click", () => run(async () => {
  const usb = { usbVendorId: S.USB_VID, usbProductId: S.USB_PID };
  try {
    port = (await navigator.serial.getPorts()).find((p) => usbMode(p.getInfo()) === "installer")
      ?? await navigator.serial.requestPort({ filters: [usb] });
  } catch {
    say("No device chosen. Is the installer running (launcher menu → slot 0)?");
    return;
  }
  if (usbMode(port.getInfo()) !== "installer") { port = null; throw new Error("that is not the installer (1209:5370); nothing was sent"); }
  await port.open({ baudRate: 115200 });
  link = new S.Link(S.serialTransport(port));
  let i;
  try {
    await link.resync();
    i = await S.info(link);
  } catch (e) {
    await drop();
    throw e;
  }
  let health;
  try {
    health = await S.status(link);
  } catch (e) {
    if (e.status !== 2) throw e; // 2 = unknown command: an installer older than 0.3.0
    health = null;
  }
  rows($("dev-info"), [["product", "sp-1"], ["chip", "nrf52840 (cortex-m4f @ 64 mhz)"], ["internal flash", "1 mb"],
    ["storage", i.capacity_blocks ? `${(i.capacity_blocks / 2048).toFixed(0)} MiB eMMC` : "no usable eMMC"],
    ["installer", `${i.version} · abi ${i.abi} · protocol ${i.proto}`], ["library", `block ${i.lib_start} · ${i.slots} slots`],
    ...healthRows(health)]);
  strip();
  if (!i.capacity_blocks) return say("Connected, but the installer has no usable eMMC.", true);
  await loadList();
  await loadMods(i);
}));
$("mod-erase").addEventListener("click", () => run(async () => {
  const s = modSel, cur = mods?.[s];
  if (!cur) return;
  if (!(await confirmDialog(`erase mod slot ${s}?`,
    `"${cur.name}" is removed from mod slot ${s}. its saved values stay on the card and come back if the same mod is ` +
    "sent to this slot again (from the mod library) before another mod saves values there.", `erase mod slot ${s}`))) return;
  await S.modErase(link, s);
  mods = await S.modListing(link);
  renderMods();
  modSay(`mod slot ${s} erased.`);
}));
$("lib-refresh").addEventListener("click", () => run(loadList));

// ---- install / start / erase (same flow and wording as app.js) -----------------------------------
const picker = Object.assign(document.createElement("input"), { type: "file", accept: ".sprl" }); // never in the page
$("lib-push").addEventListener("click", () => picker.click());
picker.addEventListener("change", () => run(async () => {
  const f = picker.files[0], s = sel;
  picker.value = "";
  if (!f || s === null) return;
  const blob = new Uint8Array(await f.arrayBuffer());
  const h = await S.parseSprl(blob); // same checks as sprl_pack.py inspect, before anything is sent
  const cur = slots[s], trust = trustLabel(trusted, h.sha256);
  say(`${h.name} ${h.version}: ${trust}`);
  const title = `install ${h.name} into slot ${s}?`, ok = `install into slot ${s}`;
  const text = (cur ? `Slot ${s} holds "${cur.name}" ${cur.version}; it is invalid from the first write until this install completes. `
    : "") + "This writes the SP-1's eMMC library (the last 64 MiB, away from the stock albums). An interrupted " +
    "install leaves the slot empty, never half-written.";
  if (!(await (trust === "untested" ? confirmUntested(title, text, `${h.name} ${h.version}`, ok)
    : confirmDialog(title, `${h.name} ${h.version}: run on hardware. ${text}`, ok)))) return say("Canceled. Nothing was sent.");
  const note = s === 0 && !h.name.toLowerCase().includes("installer") ? " Note: slot 0 holds the installer by convention." : "";
  const bar = $("lib-progress");
  bar.hidden = false; bar.value = 0;
  say(`Installing ${h.name} into slot ${s}…${note}`);
  try {
    await S.push(link, blob, s, (done, total) => { bar.max = total; bar.value = done; });
  } catch (e) {
    throw new Error(e.wrote ? `${e.message}. Install interrupted: slot ${s} is empty until it is installed again.` : e.message);
  } finally {
    bar.hidden = true;
  }
  await loadList();
  say(`Slot ${s}: ${h.name} ${h.version} installed.${note}`);
}));
$("lib-boot").addEventListener("click", () => run(async () => {
  const s = sel, cur = slots[s], title = `start slot ${s}?`, ok = `start slot ${s}`;
  const text = `The SP-1 restarts into the launcher, which copies "${cur.name}" ${cur.version} into the app flash, checks it and ` +
    "runs it. That replaces the installer in flash (its copy in slot 0 stays). The connection drops; to come back: " +
    "launcher menu (power off, then function + play while powering on) → slot 0.";
  if (!(await (trustLabel(trusted, cur.sha256) === "untested" ? confirmUntested(title, text, `${cur.name} ${cur.version}`, ok)
    : confirmDialog(title, text, ok)))) return;
  await S.boot(link, s);
  await drop();
  say(`Slot ${s}: restarting into ${cur.name}. Disconnected.`);
}));
$("lib-erase").addEventListener("click", () => run(async () => {
  const s = sel, cur = slots[s];
  if (!(await confirmDialog(`erase slot ${s}?`,
    `"${cur.name}" ${cur.version} is removed from the library; install the .sprl again to get it back.`, `erase slot ${s}`))) return;
  await S.erase(link, s);
  await loadList();
  say(`Slot ${s} erased.`);
}));
$("lib-mark").addEventListener("click", () => {
  const e = slots[sel];
  if (!e) return;
  const mine = marks.some((m) => m.sha256 === e.sha256);
  setMarks(mine ? removeMark(marks, e.sha256) : addMark(marks, e, new Date().toISOString().slice(0, 10)));
  say(`${e.name} ${e.version}: ${mine ? "your mark removed" : "marked as run on hardware (this browser only)"}, now ${trustLabel(trusted, e.sha256)}.`);
});
$("lib-prev").addEventListener("click", () => { page--; renderSlots(); });
$("lib-next").addEventListener("click", () => { page++; renderSlots(); });
if ("serial" in navigator) {
  navigator.serial.addEventListener("disconnect", (ev) => {
    if (ev.target !== port || busy) return;
    drop();
    say("The installer disconnected.", true);
  });
}
renderSlots();
