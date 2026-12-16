// SPDX-License-Identifier: Apache-2.0
// Device page studio panels: the USB status strip, device information (INFO) and the launcher
// slot list (LIST). Read-only: the installer protocol is ../sprl.js (window.SPRL, loaded first),
// as the installer page (tools/web/index.html, app.js) uses it; pushing, erasing and booting a
// slot stay on that page. Opens only the installer's USB id, 1209:5370.
import { usbMode, usbStrip, slotPage } from "./studio.mjs";

const S = globalThis.SPRL;
const $ = (id) => document.getElementById(id);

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

function say(msg, error = false) {
  $("lib-status").textContent = msg;
  $("lib-status").classList.toggle("error", error);
}

function controls() {
  $("lib-connect").disabled = busy || !!port || !("serial" in navigator);
  $("lib-refresh").disabled = busy || !link;
  const p = slotPage(slots, page);
  $("lib-prev").disabled = p.page === 0;
  $("lib-next").disabled = p.page === p.pages - 1;
}

function renderSlots() {
  const p = slotPage(slots, page);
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
  say(e ? `slot ${sel}: ${e.name} ${e.version}, ${e.size.toLocaleString()} B, led_icon 0b${e.led_icon.toString(2).padStart(8, "0")}`
    : `slot ${sel}: empty`);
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
  rows($("dev-info"), [["product", "sp-1"], ["chip", "nrf52840 (cortex-m4f @ 64 mhz)"], ["internal flash", "1 mb"],
    ["storage", i.capacity_blocks ? `${(i.capacity_blocks / 2048).toFixed(0)} MiB eMMC` : "no usable eMMC"],
    ["installer", `${i.version} · abi ${i.abi} · protocol ${i.proto}`], ["library", `block ${i.lib_start} · ${i.slots} slots`]]);
  strip();
  if (!i.capacity_blocks) return say("Connected, but the installer has no usable eMMC.", true);
  await loadList();
}));
$("lib-refresh").addEventListener("click", () => run(loadList));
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
