// SPDX-License-Identifier: Apache-2.0
// Device page glue: Web Serial, tabs, the flash flow and the spike runner. Logic lives in
// flash.mjs and spike.mjs. Only ports whose USB id is 2367:1701 (Flash) or 1209:0005 (spike)
// are ever opened; the pickers are filtered to them and isPort() checks again.
import * as F from "./flash.mjs";
import * as K from "./spike.mjs";
import { RECOVERY_STEPS, recoveryStep } from "./studio.mjs";
import { createMoo } from "./moo.mjs";
import { startDoom } from "./doomterm.mjs";

const $ = (id) => document.getElementById(id);
const enc = new TextEncoder();

// ---- tabs ---------------------------------------------------------------------------------------
for (const tab of document.querySelectorAll("[role=tab]")) {
  tab.addEventListener("click", () => {
    for (const t of document.querySelectorAll("[role=tab]")) {
      t.setAttribute("aria-selected", String(t === tab));
      $(t.getAttribute("aria-controls")).hidden = t !== tab;
    }
  });
}
if (!("serial" in navigator)) $("unsupported").hidden = false;

function status(el, msg, error = false) {
  el.textContent = msg;
  el.classList.toggle("error", error);
}

/** Open a port with this USB id: an already-permitted one if `reuse`, else the filtered picker. */
async function openPort(usb, baudRate, reuse) {
  let port = reuse ? (await navigator.serial.getPorts()).find((p) => K.isPort(p, usb)) : null;
  if (!port) { // another sp-1 app is plugged in: say so instead of an empty port picker
    const other = (await navigator.serial.getPorts()).find((p) => p.connected !== false && p.getInfo().usbVendorId === 0x1209);
    if (other) {
      const pid = other.getInfo().usbProductId.toString(16).padStart(4, "0");
      throw new Error(`the sp-1 is running another app (1209:${pid}), not this one (1209:${usb.usbProductId.toString(16).padStart(4, "0")})`);
    }
  }
  port ??= await navigator.serial.requestPort({ filters: [usb] });
  if (!K.isPort(port, usb)) throw new Error("that is not the expected USB device; nothing was sent");
  // bufferSize: Web Serial's default is 255 bytes, so a 16 KiB request crosses it in ~65 steps
  await port.open({ baudRate, bufferSize: 65536 });
  try { await port.setSignals({ dataTerminalReady: true }); } catch { /* not every driver */ }
  return port;
}

export const confirmDialog = (title, text, ok) => new Promise((resolve) => {
  const d = $("confirm");
  $("confirm-title").textContent = title;
  $("confirm-text").textContent = text;
  $("confirm-ok").textContent = ok;
  d.returnValue = "";
  d.onclose = () => resolve(d.returnValue === "ok");
  d.showModal();
});

// ---- Flash tab ----------------------------------------------------------------------------------
let fw = null, sidecar = null;
const fst = $("f-status");

// Recovery walkthrough (section 2): the lit step follows what the page can see (studio.mjs recoveryStep).
let rstep = "a", flashing = false;
function recovery(event) {
  if (event) rstep = recoveryStep(rstep, event);
  const at = RECOVERY_STEPS.indexOf(rstep);
  RECOVERY_STEPS.forEach((s, i) => {
    const li = $(`f-step-${s}`);
    li.classList.toggle("done", i < at);
    if (i === at) { li.dataset.lamp = "on"; li.setAttribute("aria-current", "step"); } else { delete li.dataset.lamp; li.removeAttribute("aria-current"); }
  });
}
recovery();
if ("serial" in navigator) { // only ports this page may already use show up; the first time, the flash's port pick is the sign
  navigator.serial.addEventListener("connect", (ev) => { if (!flashing && K.isPort(ev.target, F.USB)) recovery("port"); });
  navigator.serial.addEventListener("disconnect", (ev) => { if (!flashing && K.isPort(ev.target, F.USB)) recovery("gone"); });
  navigator.serial.getPorts().then((ps) => { if (ps.some((p) => p.connected !== false && K.isPort(p, F.USB))) recovery("port"); });
}

async function readFile(input) {
  const f = input.files[0];
  return f ? new Uint8Array(await f.arrayBuffer()) : null;
}

function flashReady() {
  $("f-go").disabled = !(fw && $("f-link").checked);
}

$("f-bin").addEventListener("change", async () => {
  fw = await readFile($("f-bin"));
  if (!fw) return flashReady();
  const hint = F.linkHint(fw);
  $("f-hint").textContent = hint.text;
  $("f-link").checked = hint.proven;
  $("f-link").disabled = !!hint.refused; // a 0x30000 app: no tick box can make it a 0x20000 image
  status(fst, `${$("f-bin").files[0].name}: ${fw.length} bytes.`);
  flashReady();
});
$("f-side").addEventListener("change", async () => {
  const b = await readFile($("f-side"));
  sidecar = null;
  if (!b) return;
  try {
    sidecar = JSON.parse(new TextDecoder().decode(b));
  } catch (e) {
    status(fst, `sidecar: not JSON (${e.message})`, true);
  }
});
$("f-link").addEventListener("change", flashReady);

$("f-go").addEventListener("click", async () => {
  const log = $("f-log");
  log.textContent = "";
  const say = (m) => { log.textContent += m + "\n"; };
  let t = null;
  try {
    F.checkImage(fw, $("f-link").checked ? F.FLASH_START : NaN);
    if (sidecar) {
      await F.checkBundle(fw, sidecar);
      say(`bundle: launcher @ 0x20000 + app @ 0x30000, end 0x${(F.FLASH_START + fw.length).toString(16)}; sidecar verified`);
    }
    if (!await confirmDialog("replace the firmware at 0x20000?",
      "the stock te firmware, if it is still there, is lost for good: there is no te image to restore. " +
      F.REFLASH_HINT, "erase and flash")) {
      return status(fst, "Canceled. Nothing was sent.");
    }
    status(fst, "Pick the SP-1 bootloader (2367:1701)…");
    flashing = true;
    const port = await openPort(F.USB, F.BAUD, false);
    recovery("port");
    t = F.serialTransport(port);
    const reconnect = async () => {
      await t.close();
      const end = Date.now() + 15000;
      while (Date.now() < end) { // te_flash.py: 15 s for the device to re-enumerate
        const p = (await navigator.serial.getPorts()).find((x) => K.isPort(x, F.USB));
        if (p) {
          try {
            await p.open({ baudRate: F.BAUD });
            t = F.serialTransport(p);
            return new F.Link(t, say);
          } catch { /* not ready yet */ }
        }
        await new Promise((r) => setTimeout(r, 100));
      }
      throw new F.FlashError("device did not re-enumerate within 15 s; click Flash again (it is in the bootloader now)");
    };
    status(fst, "Flashing… keep the cable in.");
    await F.flash(new F.Link(t, say), fw, { reconnect, progress: (n, total) => { $("f-progress").value = n / total; } });
    recovery("flashed");
    status(fst, "Flashed. Waiting for the device to restart…");
    try { await t.close(); } catch { /* the bootloader's port is gone after the reboot */ }
    t = { close: async () => {} };
    const back = await F.awaitReboot(() => navigator.serial.getPorts());
    say(back.msg);
    status(fst, back.ok ? "Done: flashed, and the device restarted into the new firmware." : `Flashed. ${back.msg}`, !back.ok);
  } catch (e) {
    // the TE bootloader's serial port lives 60 s, then the stock firmware boots (same USB id, no port)
    const gone = !t && /Failed to open serial port/.test(e.message); // !t: the first open, before any packet
    status(fst, gone ? "Couldn't open the bootloader's serial port. Nothing was written. Its port exists for 60 s "
      + "after entering the bootloader; if that passed, enter it again and click Flash." : `Error: ${e.message}`, true);
  } finally {
    flashing = false;
    if (t) await t.close();
  }
});

// ---- Console + spike tests tab ------------------------------------------------------------------
const kst = $("k-status"), con = $("k-out");
let kt = null, kport = null, rx = "", closed = true, busy = false, watch = 0;
const captures = {};
let reg = null; // the command palette's registry, once commands.json is loaded
const ctx = (patch) => reg?.setContext(patch);

/** Select a tab by its panel id (the tab's own click handler does the work). */
function showTab(id) {
  document.querySelector(`[role=tab][aria-controls=${id}]`).click();
  if (id === "tab-spike") focusAfterPalette($("k-line")); // the console tab: ready to type
}
/** Focus `el` now, or once the command palette (if it ran this) has closed. */
function focusAfterPalette(el) {
  const pal = document.querySelector("dialog.pal[open]");
  if (pal) pal.addEventListener("close", () => el.focus(), { once: true });
  else el.focus();
}
const TAB_HASH = { "#flash": "tab-flash", "#spike": "tab-spike" };
const tabFromHash = () => { if (TAB_HASH[location.hash]) showTab(TAB_HASH[location.hash]); };
addEventListener("hashchange", tabFromHash);
tabFromHash();

/**
 * sprl.device.flash is a hand-off: open the Flash tab and focus the image picker. Flashing only
 * ever starts from the #f-go button above (its checks and its erase dialog).
 */
function flashHandoff() {
  showTab("tab-flash");
  focusAfterPalette($("f-bin"));
}

let escTail = "", ansiSt; // an ANSI code split across two reads waits for its end; ansiSt: the color in effect
function show(text) {
  text = escTail + text;
  const cut = text.search(/\x1b[^A-Za-z]*$/);
  escTail = cut < 0 ? "" : text.slice(cut);
  const out = K.ansi(cut < 0 ? text : text.slice(0, cut), ansiSt);
  ansiSt = out.st;
  for (const r of out.runs)
    $("k-line").before(r.cls ? Object.assign(document.createElement("span"), { className: r.cls, textContent: r.text }) : r.text);
  con.scrollTop = con.scrollHeight;
  // the spike's eMMC probe (T7) fills the device information panel
  const m = /T7 init=0 SEC_COUNT=(\d+) \((\d+) MiB\)/.exec(rx);
  if (m) $("dev-storage").textContent = `emmc ${(m[2] / 1024).toFixed(1)} gib (${m[1]} sectors, read by the spike)`;
}

async function pump(t) { // one reader loop per connection; feeds the console and `rx`
  const dec = new TextDecoder();
  for (let c; (c = await t.read(250)) !== null;) {
    if (!c.length) continue;
    const s = dec.decode(c, { stream: true });
    rx += s;
    show(s);
  }
  if (t === kt) {
    closed = true;
    setConnected(false);
    status(kst, "Device gone (reset, off or unplugged). Reconnects by itself when it is back.");
    autoReconnect(t);
  }
}

/** After the spike drops (reset, off, unplug): watch the permitted ports and reconnect as soon as it
 *  is back. Stops on a manual connect/disconnect or after 10 min. */
async function autoReconnect(gone, { ms = 600000, step = 500 } = {}) {
  const w = ++watch; // a manual connect/disconnect or a newer watch ends this one
  for (const end = Date.now() + ms; Date.now() < end; await new Promise((r) => setTimeout(r, step))) {
    if (kt !== gone || w !== watch) return;
    const back = (await navigator.serial.getPorts()).some((p) => K.isPort(p, K.USB));
    if (back && (await connect(true, true))) return;
  }
  if (gone && kt === gone && w === watch) status(kst, "Not back within 10 min. Click reconnect when it is.");
}

function setConnected(on) {
  $("k-disconnect").disabled = !on; // the command line stays live: it says so when nothing is connected
  for (const b of document.querySelectorAll(".act")) b.disabled = !on && !b.dataset.note;
  ctx({ spikeConnected: on });
}

async function connect(reuse, quiet = false) {
  try {
    if (kt) try { await kt.close(); } catch { /* the old port may be gone */ }
    kport = await openPort(K.USB, 115200, reuse);
    kt = F.serialTransport(kport);
    closed = false;
    rx = "";
    setConnected(true);
    status(kst, "Connected to the spike (1209:0005).");
    pump(kt);
    return true;
  } catch (e) {
    if (!quiet) status(kst, e.name === "NotFoundError" ? "No port picked." : `Error: ${e.message}`, true);
    return false;
  }
}
// Buttons and palette commands share these.
const spikeConnect = () => (watch++, showTab("tab-spike"), connect(false));
const spikeReconnect = () => (watch++, showTab("tab-spike"), connect(true));
async function spikeDisconnect() { watch++; const t = kt; kt = null; closed = true; setConnected(false); await t?.close(); }
/** Hold Track 1 + Track 4, then a soft reset: the TE bootloader comes up (no replug; U1). */
async function enterBootloader() {
  if (!kt && !(await connect(true, true))) {
    const msg = "No spike to reset (not plugged in, off, or another firmware). Use the steps above: unplug, "
      + "hold Track 1 + Track 4, plug in.";
    status(kst, msg, true);
    return status($("f-status"), msg, true);
  }
  for (let n = 3; n > 0; n--) {
    status(kst, `Hold Track 1 + Track 4 now. Reset in ${n}…`);
    status($("f-status"), `Hold Track 1 + Track 4 now. Reset in ${n}…`);
    await new Promise((r) => setTimeout(r, 1000));
  }
  await kt.write(enc.encode("spike reboot\r"));
  showTab("tab-flash");
  status($("f-status"), "Reset sent. Track 1 LED lit = bootloader: let go of the keys and flash within 60 s.");
}
$("k-boot").addEventListener("click", enterBootloader);
$("f-boot").addEventListener("click", enterBootloader);
// Studio opened with the spike already plugged in (a port permitted before): connect without a click.
if ("serial" in navigator) autoReconnect(null, { ms: 5000 });
$("k-connect").addEventListener("click", spikeConnect);
$("k-reconnect").addEventListener("click", spikeReconnect);
$("k-disconnect").addEventListener("click", spikeDisconnect);

/** Send one line; resolve with its output once the prompt is back (or the device goes away). */
async function run(cmd, resets) {
  rx = "";
  await kt.write(enc.encode(cmd + "\r"));
  const end = Date.now() + (resets ? 12000 : 30000);
  while (Date.now() < end && !closed) {
    if (!resets && rx.length > cmd.length && K.atPrompt(rx)) break;
    await new Promise((r) => setTimeout(r, 100));
  }
  return K.clean(rx).trimEnd().replace(/spike>$/, ""); // drop the next prompt
}

// Up/Down walk the sent commands like a terminal; the half-typed line comes back past the newest.
const hist = [];
let hi = 0, draft = "";
/** The console's easter egg (moo.mjs): runs in the console itself; esc ends it early. */
let moo = null;
function startMoo() {
  const g = createMoo(), held = new Set(), el = document.createElement("span");
  $("k-line").before(el);
  const draw = () => el.replaceChildren(...g.frame().map((row) => {
    const line = document.createElement("span");
    for (const [ch, cls] of row) {
      const last = line.lastChild;
      if (last && (last.className || "") === cls) last.textContent += ch;
      else line.append(Object.assign(document.createElement("span"), { className: cls, textContent: ch }));
    }
    line.append("\n");
    return line;
  }));
  const stop = () => {
    clearInterval(tick);
    moo = null;
    el.replaceChildren(`moo: ${g.score} cow${g.score === 1 ? "" : "s"} abducted.\n`);
    con.scrollTop = con.scrollHeight;
  };
  const tick = setInterval(() => { g.step(held); draw(); if (g.over) stop(); }, 1000 / 15);
  draw();
  con.scrollTop = con.scrollHeight;
  moo = { held, stop };
}
/** `doom` / `doompx`: the game takes over the console until it ends (ctrl+c, or quit from its menu). */
let doom = null;
async function runDoom(opts) {
  const el = document.createElement("span");
  $("k-line").before(el);
  con.classList.add("doom");
  // real fullscreen (top layer: no transformed ancestor can trap it); hold esc to leave it,
  // a tap of esc goes to the game's menu
  con.requestFullscreen?.().then(() => navigator.keyboard?.lock?.(["Escape"])).catch(() => {});
  // keys from anywhere in the window (fullscreen moves focus off the command line)
  const onKey = (e) => {
    if (!doom) return;
    e.preventDefault();
    e.stopPropagation();
    doom.key(e, e.type === "keydown");
  };
  addEventListener("keydown", onKey, true);
  addEventListener("keyup", onKey, true);
  const onBlur = () => doom && doom.releaseAll();
  addEventListener("blur", onBlur);
  const end = (msg) => {
    doom = null;
    removeEventListener("keydown", onKey, true);
    removeEventListener("keyup", onKey, true);
    removeEventListener("blur", onBlur);
    con.classList.remove("doom");
    if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
    el.replaceChildren(msg + "\n");
    con.scrollTop = con.scrollHeight;
    $("k-line").focus();
  };
  try {
    doom = await startDoom(el, end, opts);
  } catch (e) {
    end(`doom: ${e.message}`);
  }
}
async function sendLine() {
  const line = $("k-line").value;
  if (line.trim().toLowerCase() === "moo") { $("k-line").value = ""; hist.push(line); hi = hist.length; return startMoo(); }
  const cmd = line.trim().toLowerCase();
  if (cmd === "doom" || cmd === "doompx") {
    $("k-line").value = ""; hist.push(line); hi = hist.length;
    return runDoom({ pixels: cmd === "doompx" });
  }
  if (!kt) return status(kst, "Not connected.", true);
  $("k-line").value = "";
  if (line.trim() && hist[hist.length - 1] !== line) hist.push(line);
  hi = hist.length;
  draft = "";
  await kt.write(enc.encode(line + "\r"));
}
// click anywhere in the terminal types into it (a drag still selects text)
con.addEventListener("click", () => { if (!getSelection().toString()) $("k-line").focus(); });
$("k-line").addEventListener("keyup", (e) => moo && moo.held.delete(e.key));
$("k-line").addEventListener("keydown", (e) => {
  if (doom) return; // the window-level listeners in runDoom() have it
  if (moo) {
    e.preventDefault();
    if (e.key === "Escape") return moo.stop();
    return moo.held.add(e.key);
  }
  if (e.key === "Enter") return sendLine();
  if (e.ctrlKey && !e.shiftKey && e.key.toLowerCase() === "l") { e.preventDefault(); return $("k-out-clear").click(); }
  if (e.ctrlKey && e.shiftKey && e.key.toLowerCase() === "c" && !getSelection().toString()) {
    e.preventDefault(); return copyConsole(); // nothing selected: the whole console
  }
  if (e.key !== "ArrowUp" && e.key !== "ArrowDown") return;
  e.preventDefault();
  if (hi === hist.length) draft = $("k-line").value;
  hi = Math.max(0, Math.min(hist.length, hi + (e.key === "ArrowUp" ? -1 : 1)));
  const v = hi === hist.length ? draft : hist[hi];
  $("k-line").value = v;
  $("k-line").setSelectionRange(v.length, v.length);
});
async function copyConsole() {
  try {
    await navigator.clipboard.writeText(con.textContent);
    status(kst, "Console copied.");
  } catch {
    getSelection().selectAllChildren(con);
    status(kst, "Clipboard refused; the console is selected, copy it with Ctrl+C.", true);
  }
}
$("k-out-copy").addEventListener("click", copyConsole);
$("k-out-clear").addEventListener("click", () => { con.replaceChildren($("k-line")); $("k-line").focus(); });

function refreshLog() {
  $("k-log").value = K.logEntry({ date: $("m-date").value, unit: $("m-unit").value, sha: $("m-sha").value,
    via: $("m-via").value, stock: $("m-stock").value, result: $("m-result").value }, captures);
}
const capture = (part, text) => { captures[part] = (captures[part] ? captures[part] + "\n" : "") + text.trim(); refreshLog(); };

/** Day-1 actions by "step.action" (the palette's sprl.spike.step enum) -> { a, b, done }. */
const acts = {};

/** Send one action's commands in order, output captured under its part. Button and palette. */
async function sendAction(key) {
  const { a, b, done } = acts[key];
  b.disabled = true;
  busy = true;
  ctx({ busy });
  try {
    for (const [i, cmd] of a.cmds.entries()) {
      if (closed) break;
      capture(a.part, K.PROMPT + await run(cmd, a.resets && i === a.cmds.length - 1)); // output starts with the echo
    }
    done.textContent = `captured under "${a.part}"` + (a.resets ? "; device resets now, Reconnect when it is back" : "");
  } finally {
    busy = false;
    ctx({ busy });
    b.disabled = closed;
  }
}
async function spikeStep({ step }) { showTab("tab-spike"); await sendAction(step); }
const SELFWRITE = () => Object.keys(acts).find((k) => acts[k].a.confirm);
async function spikeSelfwrite() { showTab("tab-spike"); await sendAction(SELFWRITE()); }

for (const step of K.STEPS) {
  const sec = document.createElement("section");
  sec.innerHTML = `<h3>Step ${step.n}: ${step.title}</h3><ol></ol>`;
  for (const [ai, a] of step.actions.entries()) {
    const li = document.createElement("li");
    if (a.say) li.append(Object.assign(document.createElement("p"), { textContent: a.say }));
    const b = Object.assign(document.createElement("button"), { type: "button", className: "act",
      textContent: a.note ? `Record: "${a.note}"` : `Send: ${a.cmds.join(", then ")}`, disabled: !a.note });
    if (a.note) b.dataset.note = "1";
    const done = Object.assign(document.createElement("span"), { className: "done" });
    // `then`: what to do after the command, in order (a reset, a replug, keys to hold)
    const then = a.then && Object.assign(document.createElement("ol"), { className: "then" });
    for (const t of a.then || []) then.append(Object.assign(document.createElement("li"), { textContent: t }));
    const key = `${step.n}.${ai + 1}`;
    acts[key] = { a, b, done };
    b.addEventListener("click", async () => {
      if (a.note) return capture(a.part, a.note), (done.textContent = `recorded under "${a.part}"`);
      if (!a.confirm) return sendAction(key);
      // selfwrite: the palette's command, so the button shows the same confirm dialog
      if (reg) return reg.execute("sprl.spike.selfwrite").catch((e) => status(kst, `Error: ${e.message}`, true));
      if (await confirmDialog("Write the spike's own flash?", a.confirm, "Run selfwrite")) await sendAction(key); // no palette loaded
    });
    li.append(b, done);
    if (then) li.append(then);
    sec.querySelector("ol").append(li);
  }
  $("k-steps").append(sec);
}

$("m-date").value = new Date().toISOString().slice(0, 10);
for (const id of ["m-date", "m-unit", "m-sha", "m-via", "m-stock", "m-result"]) $(id).addEventListener("input", refreshLog);
refreshLog();
async function copyLog() {
  showTab("tab-spike");
  refreshLog();
  try {
    await navigator.clipboard.writeText($("k-log").value);
    status(kst, "Log entry copied. Paste it into your hardware log.");
  } catch {
    $("k-log").select();
    status(kst, "Clipboard refused; the entry is selected, copy it with Ctrl+C.", true);
  }
}
function downloadLog() {
  showTab("tab-spike");
  refreshLog();
  const a = document.createElement("a");
  a.href = URL.createObjectURL(new Blob([$("k-log").value], { type: "text/markdown" }));
  a.download = `hardware-log-spike-${$("m-date").value || "entry"}.md`;
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
}
$("k-copy").addEventListener("click", copyLog);
$("k-download").addEventListener("click", downloadLog);

// ---- command palette (Ctrl/Cmd+Shift+P, F1) -----------------------------------------------------
// (a dynamic import keeps the lines above, the flash flow included, exactly as they were)
import("../assets/commands.mjs").then(({ studioPalette }) =>
studioPalette("device", { spikeStep, spikeSelfwrite, "handoff:flash": flashHandoff, spikeConnect, spikeReconnect,
  spikeDisconnect, copyLog, downloadLog })).then((r) => { reg = r; r.setContext({ spikeConnected: !closed, busy }); },(e) => console.warn(`command palette: ${e.message}`));

// ---- usb strip lamp: lit while a device is connected, dark otherwise (panels.mjs writes the word) --
{
  const usb = $("usb-state");
  const lamp = () => { usb.dataset.lamp = usb.textContent.trim() === "connected" ? "on" : "off"; };
  new MutationObserver(lamp).observe(usb, { childList: true, characterData: true, subtree: true });
  lamp();
}
