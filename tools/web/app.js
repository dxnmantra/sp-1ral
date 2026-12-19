/*
 * sp-1ral browser installer UI. Protocol and checks live in sprl.js (window.SPRL).
 * Web Serial only; one request at a time (CONTRACTS §6), so every action holds `busy`.
 * This page: not yet used on hardware (sprl.js has been, through the studio's device page).
 * SPDX-License-Identifier: Apache-2.0
 */
(function () {
  "use strict";
  const S = window.SPRL;
  const $ = (id) => document.getElementById(id);
  const ui = {
    status: $("status"), connect: $("connect"), disconnect: $("disconnect"), exit: $("exit"),
    info: $("info"), file: $("file"), inspect: $("inspect"), slot: $("slot"), push: $("push"),
    erase: $("erase"), boot: $("boot"), progress: $("progress"), refresh: $("refresh"), list: $("list"),
    dialog: $("confirm"), dTitle: $("confirm-title"), dText: $("confirm-text"), dOk: $("confirm-ok"),
  };

  let port = null, transport = null, link = null, busy = false;
  let image = null, imageHdr = null; // validated .sprl bytes + header
  let slots = Array(S.SLOTS).fill(null);

  function say(msg, error = false) {
    ui.status.textContent = msg;
    ui.status.classList.toggle("error", error);
  }

  function refreshControls() {
    const on = !!link && !busy;
    ui.connect.disabled = !!port || busy || !("serial" in navigator);
    ui.disconnect.disabled = !port || busy;
    for (const b of [ui.exit, ui.refresh, ui.erase, ui.boot]) b.disabled = !on;
    ui.push.disabled = !on || !image;
    ui.file.disabled = busy;
    ui.slot.disabled = busy;
  }

  for (let s = 0; s < S.SLOTS; s++) ui.slot.add(new Option(String(s), String(s)));
  const slot = () => Number(ui.slot.value);

  function dl(el, rows) {
    el.replaceChildren(...rows.flatMap(([k, v]) => {
      const dt = document.createElement("dt"), dd = document.createElement("dd");
      dt.textContent = k; dd.textContent = v;
      return [dt, dd];
    }));
  }

  // bit0..3 = Track1..4, bit4..7 = Play1..4 (CONTRACTS §3 led_icon)
  function leds(icon) {
    const dots = (lo) => [0, 1, 2, 3].map((i) => (icon >> (lo + i)) & 1 ? "●" : "○").join("");
    const on = (lo, n) => [0, 1, 2, 3].filter((i) => (icon >> (lo + i)) & 1).map((i) => `${n} ${i + 1}`);
    const span = document.createElement("span");
    span.className = "leds";
    span.textContent = `${dots(0)} ${dots(4)}`;
    const lit = [...on(0, "Track"), ...on(4, "Play")];
    span.setAttribute("aria-label", lit.length ? `lit: ${lit.join(", ")}` : "no LEDs");
    span.title = span.getAttribute("aria-label");
    return span;
  }

  function renderList() {
    ui.list.replaceChildren(...slots.map((e, s) => {
      const tr = document.createElement("tr");
      const cells = e ? [s, e.name, e.version, `${e.size.toLocaleString()} B`] : [s, "(empty)", "", ""];
      if (!e) tr.className = "empty";
      cells.forEach((v, i) => {
        const td = document.createElement(i ? "td" : "th");
        if (!i) td.scope = "row";
        if (i === 0 || i === 3) td.className = "num";
        td.textContent = v;
        tr.append(td);
      });
      const td = document.createElement("td");
      if (e) td.append(leds(e.led_icon));
      tr.append(td);
      return tr;
    }));
  }

  /** Native <dialog>: Escape and Cancel = no; Cancel has initial focus. */
  function confirmDialog(title, text, ok) {
    ui.dTitle.textContent = title; ui.dText.textContent = text; ui.dOk.textContent = ok;
    ui.dialog.returnValue = "cancel";
    ui.dialog.showModal();
    return new Promise((res) => ui.dialog.addEventListener("close", () => res(ui.dialog.returnValue === "ok"), { once: true }));
  }

  /** Run one device action; any error ends the action with a message, never a hung UI. */
  async function run(fn) {
    if (busy) return;
    busy = true; refreshControls();
    try {
      await fn();
    } catch (e) {
      say(`Error: ${e.message}`, true);
      if (/closed the connection|device has been lost|NetworkError/i.test(e.message)) await drop();
    } finally {
      busy = false; refreshControls();
    }
  }

  async function drop() {
    const t = transport;
    port = transport = link = null;
    if (t) await t.close();
    refreshControls();
  }

  async function loadList() {
    say("Reading the library (LIST)…");
    slots = await S.listing(link);
    renderList();
    say(`Library read: ${slots.filter(Boolean).length} of ${S.SLOTS} slots in use.`);
  }

  ui.connect.addEventListener("click", () => run(async () => {
    try {
      // CONTRACTS §6: installer = USB CDC ACM 1209:5370
      port = await navigator.serial.requestPort({ filters: [{ usbVendorId: S.USB_VID, usbProductId: S.USB_PID }] });
    } catch {
      say("No device chosen. Is the installer running (launcher menu → slot 0)?");
      return;
    }
    say("Opening the port…");
    try {
      // CONTRACTS §6: baud and line settings are ignored; bufferSize: the default is 255 bytes
      await port.open({ baudRate: 115200, bufferSize: 65536 });
    } catch (e) {
      port = null;
      throw new Error(`can't open the port (${e.message}). On Linux: another program (ModemManager?) ` +
        "may hold it, or you lack permission; see tools/web/README.md");
    }
    transport = S.serialTransport(port);
    link = new S.Link(transport);
    let i;
    try {
      await link.resync(); // CONTRACTS §6 Host rules: 0x00, then a bounded drain
      i = await S.info(link);
    } catch (e) {
      await drop();
      throw e;
    }
    dl(ui.info, [["installer version", i.version], ["ABI / protocol", `${i.abi} / ${i.proto}`],
      ["eMMC", i.capacity_blocks ? `${i.capacity_blocks} blocks (${(i.capacity_blocks / 2048).toFixed(0)} MiB)` : "no usable card (0)"],
      ["library start", `block ${i.lib_start}`], ["slots", i.slots], ["max data / WRITE", `${i.max_data} B`]]);
    if (!i.capacity_blocks) {
      say("Connected, but the installer has no usable eMMC: pushes will fail (status 6).", true);
      return;
    }
    await loadList();
  }));

  ui.disconnect.addEventListener("click", () => run(async () => {
    await drop();
    say("Disconnected.");
  }));

  navigator.serial?.addEventListener("disconnect", (ev) => {
    if (ev.target !== port || busy) return; // mid-action: the action reports it
    drop();
    say("The installer disconnected.", true);
  });

  ui.file.addEventListener("change", async () => {
    image = imageHdr = null;
    ui.inspect.replaceChildren();
    ui.progress.value = 0;
    const f = ui.file.files[0];
    if (f) {
      try {
        const blob = new Uint8Array(await f.arrayBuffer());
        imageHdr = await S.parseSprl(blob); // same checks as sprl_pack.py inspect
        image = blob;
        dl(ui.inspect, [["name", imageHdr.name], ["version", imageHdr.version], ["size", `${imageHdr.size} B`],
          ["load_addr", "0x" + imageHdr.load_addr.toString(16)], ["sha256", imageHdr.sha256],
          ["led_icon", "0b" + imageHdr.led_icon.toString(2).padStart(8, "0")]]);
        say(`${f.name}: header OK (crc32, sha256, flags/reserved, load_addr, vectors).`);
      } catch (e) {
        say(`${f.name} rejected: ${e.message}`, true);
      }
    }
    refreshControls();
  });

  ui.push.addEventListener("click", () => run(async () => {
    const s = slot(), cur = slots[s];
    if (cur && !(await confirmDialog(`Overwrite slot ${s}?`,
      `Slot ${s} holds "${cur.name}" ${cur.version}. Pushing invalidates it first; it is valid again only after this push completes.`,
      `Overwrite slot ${s}`))) return;
    const note = s === 0 && !imageHdr.name.toLowerCase().includes("installer")
      ? " Note: slot 0 holds the installer by convention (CONTRACTS §4)." : "";
    ui.progress.value = 0;
    say(`Pushing ${imageHdr.name} to slot ${s}…${note}`);
    try {
      await S.push(link, image, s, (done, total) => { ui.progress.max = total; ui.progress.value = done; });
    } catch (e) {
      // e may be a DOMException (read-only message): wrap, don't mutate
      throw new Error(e.wrote ? `${e.message}. Push interrupted: slot ${s} is now invalid (empty) and stays so ` +
        "until a successful re-push." : e.message);
    }
    say(`Slot ${s}: ${imageHdr.name} ${imageHdr.version} committed.${note}`);
    await loadList();
  }));

  ui.erase.addEventListener("click", () => run(async () => {
    const s = slot(), cur = slots[s];
    if (!(await confirmDialog(`Erase slot ${s}?`,
      `${cur ? `"${cur.name}" ${cur.version}` : "Whatever is in it"} becomes invalid: its header is zeroed and the launcher ` +
      "will no longer list or install it. Re-push the .sprl to get it back.", `Erase slot ${s}`))) return;
    await S.erase(link, s);
    say(`Slot ${s} erased.`);
    await loadList();
  }));

  ui.boot.addEventListener("click", () => run(async () => {
    const s = slot(), cur = slots[s];
    if (!cur) throw new Error(`slot ${s} is empty; nothing to boot`);
    if (!(await confirmDialog(`Boot slot ${s}?`,
      `The installer reboots the SP-1 (GPREGRET2 = 0x${S.bootSlotCode(s).toString(16)}). The launcher then ` +
      `copies "${cur.name}" ${cur.version} from the eMMC into the app flash, checks its sha256 and runs it. ` +
      "This replaces the app in flash, the installer included (its copy in the library, slot 0 by convention, stays). " +
      "The USB connection drops. To come back: launcher menu (power off, then function + play while powering on) → slot 0.", `Boot slot ${s}`))) return;
    await S.boot(link, s);
    await drop();
    say(`Slot ${s}: rebooting into the launcher, which installs and runs it. Disconnected.`);
  }));

  ui.exit.addEventListener("click", () => run(async () => {
    if (!(await confirmDialog("Exit to the launcher menu?",
      "The installer stops and the SP-1 opens the launcher menu. The USB connection drops.", "Exit"))) return;
    await S.exit(link);
    await drop();
    say("Installer exited to the launcher menu. Disconnected.");
  }));

  ui.refresh.addEventListener("click", () => run(loadList));

  if (!("serial" in navigator)) $("unsupported").hidden = false;
  renderList();
  refreshControls();
})();
