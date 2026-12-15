// SPDX-License-Identifier: Apache-2.0
// Device page glue: Web Serial, tabs, the flash flow and the spike runner. Logic lives in
// flash.mjs and spike.mjs. Only ports whose USB id is 2367:1701 (Flash) or 1209:0005 (spike)
// are ever opened; the pickers are filtered to them and isPort() checks again.
import * as F from "./flash.mjs";
import * as K from "./spike.mjs";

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
  port ??= await navigator.serial.requestPort({ filters: [usb] });
  if (!K.isPort(port, usb)) throw new Error("that is not the expected USB device; nothing was sent");
  await port.open({ baudRate });
  try { await port.setSignals({ dataTerminalReady: true }); } catch { /* not every driver */ }
  return port;
}

const confirmDialog = (title, text, ok) => new Promise((resolve) => {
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
    if (!await confirmDialog("Erase the stock TE firmware for good?",
      "Flashing REPLACES THE STOCK TE FIRMWARE FOR GOOD; there is no TE image to restore. This flasher " +
      "is UNTESTED ON HARDWARE. Recovery afterwards: Track 1 + Track 4 + USB-C, then flash again.", "Erase and flash")) {
      return status(fst, "Cancelled. Nothing was sent.");
    }
    status(fst, "Pick the SP-1 bootloader (2367:1701)…");
    const port = await openPort(F.USB, F.BAUD, false);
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
    status(fst, "Done. The device reboots into the new firmware.");
  } catch (e) {
    status(fst, `Error: ${e.message}`, true);
  } finally {
    if (t) await t.close();
  }
});

// ---- Console + spike tests tab ------------------------------------------------------------------
const kst = $("k-status"), con = $("k-out");
let kt = null, kport = null, rx = "", closed = true;
const captures = {};

function show(text) {
  con.textContent += K.clean(text);
  con.scrollTop = con.scrollHeight;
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
    status(kst, "Device gone (reset, off or unplugged). Reconnect when it is back.");
  }
}

function setConnected(on) {
  for (const id of ["k-send", "k-line", "k-disconnect"]) $(id).disabled = !on;
  for (const b of document.querySelectorAll(".act")) b.disabled = !on && !b.dataset.note;
}

async function connect(reuse) {
  try {
    if (kt) await kt.close();
    kport = await openPort(K.USB, 115200, reuse);
    kt = F.serialTransport(kport);
    closed = false;
    rx = "";
    setConnected(true);
    status(kst, "Connected to the spike (1209:0005).");
    pump(kt);
  } catch (e) {
    status(kst, e.name === "NotFoundError" ? "No port picked." : `Error: ${e.message}`, true);
  }
}
$("k-connect").addEventListener("click", () => connect(false));
$("k-reconnect").addEventListener("click", () => connect(true));
$("k-disconnect").addEventListener("click", async () => { const t = kt; kt = null; closed = true; setConnected(false); await t?.close(); });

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

$("k-send").addEventListener("click", async () => {
  const line = $("k-line").value;
  $("k-line").value = "";
  await kt.write(enc.encode(line + "\r"));
});
$("k-line").addEventListener("keydown", (e) => { if (e.key === "Enter") $("k-send").click(); });

function refreshLog() {
  $("k-log").value = K.logEntry({ date: $("m-date").value, unit: $("m-unit").value, sha: $("m-sha").value,
    via: $("m-via").value, stock: $("m-stock").value, result: $("m-result").value }, captures);
}
const capture = (part, text) => { captures[part] = (captures[part] ? captures[part] + "\n" : "") + text.trim(); refreshLog(); };

for (const step of K.STEPS) {
  const sec = document.createElement("section");
  sec.innerHTML = `<h3>Step ${step.n}: ${step.title}</h3><ol></ol>`;
  for (const a of step.actions) {
    const li = document.createElement("li");
    if (a.say) li.append(Object.assign(document.createElement("p"), { textContent: a.say }));
    const b = Object.assign(document.createElement("button"), { type: "button", className: "act",
      textContent: a.note ? `Record: "${a.note}"` : `Send: ${a.cmds.join(", then ")}`, disabled: !a.note });
    if (a.note) b.dataset.note = "1";
    const done = Object.assign(document.createElement("span"), { className: "done" });
    b.addEventListener("click", async () => {
      if (a.note) return capture(a.part, a.note), (done.textContent = `recorded under "${a.part}"`);
      if (a.confirm && !await confirmDialog("Write the spike's own flash?", a.confirm, "Run selfwrite")) return;
      b.disabled = true;
      for (const [i, cmd] of a.cmds.entries()) {
        if (closed) break;
        capture(a.part, K.PROMPT + await run(cmd, a.resets && i === a.cmds.length - 1)); // output starts with the echo
      }
      done.textContent = `captured under "${a.part}"` + (a.resets ? "; device resets now, Reconnect when it is back" : "");
      b.disabled = closed;
    });
    li.append(b, done);
    sec.querySelector("ol").append(li);
  }
  $("k-steps").append(sec);
}

$("m-date").value = new Date().toISOString().slice(0, 10);
for (const id of ["m-date", "m-unit", "m-sha", "m-via", "m-stock", "m-result"]) $(id).addEventListener("input", refreshLog);
refreshLog();
$("k-copy").addEventListener("click", async () => {
  refreshLog();
  try {
    await navigator.clipboard.writeText($("k-log").value);
    status(kst, "Log entry copied. Paste it at the bottom of docs/HARDWARE-LOG.md.");
  } catch {
    $("k-log").select();
    status(kst, "Clipboard refused; the entry is selected, copy it with Ctrl+C.", true);
  }
});
$("k-download").addEventListener("click", () => {
  refreshLog();
  const a = document.createElement("a");
  a.href = URL.createObjectURL(new Blob([$("k-log").value], { type: "text/markdown" }));
  a.download = `hardware-log-spike-${$("m-date").value || "entry"}.md`;
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
});
