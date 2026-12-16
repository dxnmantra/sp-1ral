// SPDX-License-Identifier: Apache-2.0
// TE bootloader flasher: a port of OUR tools/te_flash.py (same packets, same checks, same
// guards), for the device page. No DOM. Tested byte for byte against `te_flash.py --dry-run`
// by tools/web/test/run.mjs.
//
// Used on hardware (U1, 2026-12-16: spike and launcher + installer bundles). Flashing REPLACES
// THE STOCK TE FIRMWARE FOR GOOD.
//
// Gap vs te_flash.py: a browser can't read the build's zephyr/.config, so the link address is
// what the user confirms (linkHint() tells what the vector table can prove; it can't tell
// 0x20000 from 0x30000 for images > 64 KB whose reset vector sits at or above 0x30000).
// confirmLink() refuses the one case the image itself gives away: a launcher-slot app.
//
// The bootloader acks no 0x45 chunk and H's reply is no chunk count, so a dropped chunk can't
// be seen here: when the device doesn't come back, the hint says to flash again.
// Self-contained (no ../sprl.js): the page is served from device/ alone and is meant to run
// from a packaged app too. The image checks below are ports of tools/sprl_pack.py.
const RAM_START = 0x20000000, SP_MAX = 0x2003FF00, APP_SIZE_MAX = 0xCD000; // sprl_pack.py
const TAG_OFF = 0x100, TAG_MAGIC = 0x4C525053, TAG_SIZE = 16, ABI = 1;  // sprl_pack.py TAG_*, ABI

export function concat(...parts) {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  let o = 0;
  for (const p of parts) { out.set(p, o); o += p.length; }
  return out;
}
const hex = (b) => Array.from(b, (x) => x.toString(16).padStart(2, "0")).join("");
const sha256 = async (b) => hex(new Uint8Array(await globalThis.crypto.subtle.digest("SHA-256", b)));
const dv = (b) => new DataView(b.buffer, b.byteOffset, b.byteLength);

const CRC32_TABLE = Uint32Array.from({ length: 256 }, (_, i) => {
  let c = i;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1;
  return c >>> 0;
});
function crc32(buf, crc = 0) { // as zlib.crc32(buf, crc)
  crc = ~crc >>> 0;
  for (const b of buf) crc = CRC32_TABLE[(crc ^ b) & 0xFF] ^ (crc >>> 8);
  return ~crc >>> 0;
}

/** sprl_pack.py check_vectors. Throws Error. */
export function checkVectors(img, loadAddr, maxSize) {
  if (img.length <= 8) throw new Error(`image is ${img.length} bytes; must be more than 8 (vector table + code)`);
  if (img.length > maxSize) throw new Error(`image is ${h(img.length)} bytes; max is ${h(maxSize)}`);
  const sp = dv(img).getUint32(0, true), reset = dv(img).getUint32(4, true);
  if (!(RAM_START < sp && sp <= SP_MAX)) {
    throw new Error(`initial SP ${h(sp)} not in (${h(RAM_START)}, ${h(SP_MAX)}]; is this really a zephyr.bin for this chip?`);
  }
  if (!(reset & 1)) throw new Error(`reset vector ${h(reset)} has no Thumb bit`);
  const r = (reset & ~1) >>> 0;
  if (!(loadAddr <= r && r < loadAddr + img.length)) {
    throw new Error(`reset vector ${h(reset)} outside image [${h(loadAddr)}, ${h(loadAddr + img.length)}); linked elsewhere?`);
  }
}

/** sprl_pack.py check_tag: a sealed app tag for exactly these bytes. */
function checkTag(img) {
  const d = dv(img), c = TAG_OFF + 12;
  if (img.length <= TAG_OFF + TAG_SIZE || d.getUint32(TAG_OFF, true) !== TAG_MAGIC ||
      d.getUint16(TAG_OFF + 4, true) !== ABI || d.getUint16(TAG_OFF + 6, true) !== TAG_SIZE) {
    throw new Error(`no sp-1ral app tag at offset ${h(TAG_OFF)}: not built against the sp-1ral SDK`);
  }
  const crc = crc32(img.subarray(c + 4), crc32(new Uint8Array(4), crc32(img.subarray(0, c))));
  if (d.getUint32(TAG_OFF + 8, true) !== img.length || d.getUint32(c, true) !== crc) {
    throw new Error("app tag not sealed for this image (image_size/crc32); run `sprl_pack.py seal`");
  }
}

/** Web Serial port (already open) -> transport: write(bytes), read(ms) -> bytes (empty = nothing
 *  within ms, null = closed), close(). A pending read survives a timeout, so no byte is lost. */
export function serialTransport(port) {
  const reader = port.readable.getReader(), writer = port.writable.getWriter();
  let pending = null, closed = false;
  return {
    async write(b) { await writer.write(b); },
    async read(ms) {
      if (closed) return null;
      pending ??= reader.read().then((r) => r, () => ({ done: true }));
      let timer;
      const r = await Promise.race([pending, new Promise((res) => { timer = setTimeout(res, ms, null); })]);
      clearTimeout(timer);
      if (r === null) return new Uint8Array(0);
      pending = null;
      if (r.done) { closed = true; return null; }
      return r.value;
    },
    async close() {
      closed = true;
      try { await reader.cancel(); } catch { /* already gone */ }
      try { reader.releaseLock(); writer.releaseLock(); } catch { /* already gone */ }
      try { await port.close(); } catch { /* unplugged */ }
    },
  };
}

export const USB = { usbVendorId: 0x2367, usbProductId: 0x1701 }; // te_flash.py USB_VID/USB_PID
export const BAUD = 115200;
export const FW_PAGE_SIZE = 4096, FW_CHUNK_SIZE = 240, FLASH_START = 0x20000, FIRST_PAGE = 0x20;
export const MAX_IMAGE = 0xFD000 - FLASH_START; // stop at the app-settings page
const PKT_MAGIC = 0x51;
export const CMD = { STATE: 0x52, RSP_STATE: 0x53, RESET_BL: 0x51, FORMAT: 0x46, RSP_FORMAT: 0x47,
  WRITE: 0x45, COMMIT: 0x48, RSP_COMMIT: 0x49, REBOOT: 0x50 };
const STATE_UPLOAD_MODE = [1, 0, 5, 1, 0]; // exact raw bytes, as te_flash.py
const BOOT_STATE = [0, 0, 1, 0, 0];
const SPRL_MAGIC = "SPRLIMG1";
// sprl_bundle.py layout
const LAUNCHER_ADDR = 0x20000, APP_ADDR = 0x30000, LAUNCHER_SIZE = APP_ADDR - LAUNCHER_ADDR;
const LAUNCHER_MAX = 0xF000; // sprl_bundle.py: launcher image cap, its state page is 0x2F000

export class FlashError extends Error {}
const h = (v) => "0x" + (v >>> 0).toString(16);
const empty = () => new Uint8Array(0);

const CRC8_TABLE = Uint8Array.from({ length: 256 }, (_, i) => {
  let r = i;
  for (let k = 0; k < 8; k++) r = r & 1 ? (r >> 1) ^ 0xB2 : r >> 1;
  return r ^ 0xEA;
});

export function crc8(data) {
  let crc = 0;
  for (const b of data) crc = CRC8_TABLE[crc ^ b];
  return crc;
}

export function cobsEncode(data) { // te_flash.py cobs_encode: refuses runs >= 254
  const out = [];
  let idx = 0;
  for (;;) {
    let end = idx;
    while (end < data.length && data[end] !== 0) end++;
    if (end - idx >= 254) throw new Error("COBS: run of >= 254 non-zero bytes");
    out.push(end - idx + 1, ...data.subarray(idx, end));
    if (end < data.length) idx = end + 1;
    else break;
  }
  out.push(0);
  return Uint8Array.from(out);
}

export function cobsDecode(raw) {
  let data = raw;
  if (data.length && data[data.length - 1] === 0) data = data.subarray(0, -1);
  const out = [];
  let idx = 0;
  while (idx < data.length) {
    const code = data[idx++];
    if (code === 0) break;
    for (let k = 0; k < code - 1; k++) if (idx < data.length) out.push(data[idx++]);
    if (code < 0xFF && idx < data.length) out.push(0);
  }
  return Uint8Array.from(out);
}

export function le32(v) {
  const b = new Uint8Array(4);
  new DataView(b.buffer).setUint32(0, v >>> 0, true);
  return b;
}
const readLe32 = (b, o = 0) => new DataView(b.buffer, b.byteOffset).getUint32(o, true);

export function buildPacket(cmd, payload = empty(), seq = 1) {
  if (payload.length > 0xFF) throw new Error("payload > 255 bytes (plen is one byte)");
  const body = concat(Uint8Array.of(PKT_MAGIC, seq & 0xFF, cmd, payload.length), payload);
  return cobsEncode(concat(body, Uint8Array.of(crc8(body))));
}

/** {cmd, seq, payload, ok} or null (te_flash.py parse_response). */
export function parseResponse(data) {
  if (!data || data.length < 3) return null;
  const d = cobsDecode(data);
  if (d.length < 5) return null;
  const plen = d[3];
  if (d.length < 5 + plen) return null;
  return { cmd: d[2], seq: d[1], payload: d.slice(4, 4 + plen), ok: d[4 + plen] === crc8(d.subarray(0, 4 + plen)) };
}

/** 0x45 chunk packet. Every flash write goes through here: hard address guard. */
export function writePacket(eSeq, addr, data, seq) {
  if (addr < FLASH_START || addr + data.length > FLASH_START + MAX_IMAGE) {
    throw new FlashError(`REFUSED: write ${h(addr)}+${data.length} outside [${h(FLASH_START)}, ${h(FLASH_START + MAX_IMAGE)})`);
  }
  return buildPacket(CMD.WRITE, concat(le32(eSeq), le32(addr), data), seq);
}

// ---- image checks ---------------------------------------------------------------------------
/** Shown after a flash that didn't come back, and before every flash (te_flash.py REFLASH_HINT). */
export const REFLASH_HINT = "if nothing lights, the image may be corrupt (the bootloader confirms no chunk): " +
  "unplug, power off, hold track 1 + track 4, plug in usb-c and keep holding until track 1 lights, then flash again.";

/** Pointer census: a 0x30000 app is full of pointers into its last 64 KB, [0x20000+size,
 *  0x30000+size), which point past the end of a 0x20000 image; a 0x20000 image points into
 *  [0x20000, 0x30000) instead. Every local build separates by >= 30x; 4x is the cut. */
export function looksLinkedAt0x30000(fw) {
  const v = dv(fw), end = FLASH_START + fw.length;
  let lo = 0, hi = 0;
  for (let o = 0; o + 4 <= fw.length; o += 4) {
    const w = v.getUint32(o, true);
    if (w >= FLASH_START && w < Math.min(APP_ADDR, end)) lo++;
    else if (w >= end && w < APP_ADDR + fw.length) hi++;
  }
  return hi > 4 * lo;
}

const APP_REFUSED = "this image looks linked at 0x30000 (a launcher-slot app). the te bootloader would run it " +
  "at 0x20000 and it would fault. pack it as a .sprl and install it with the installer, or rebuild with -S sp1-standalone.";

/** What the vector table proves about the link address (no .config in a browser).
 *  refused: the image gives away a 0x30000 link; no confirmation can flash it. */
export function linkHint(fw) {
  if (fw.length < 8) return { proven: false, text: "too short to be a firmware image" };
  const reset = (readLe32(fw, 4) & ~1) >>> 0;
  if (reset >= FLASH_START && reset < APP_ADDR) {
    return { proven: true, text: `reset vector ${h(reset)} is below 0x30000: linked at 0x20000` };
  }
  if (looksLinkedAt0x30000(fw)) return { proven: false, refused: true, text: APP_REFUSED };
  return { proven: false, text: `reset vector ${h(reset)}: the vector table can't prove 0x20000 ` +
    "(a 0x30000 app looks the same). Confirm only if you built it for 0x20000: the launcher, " +
    "an app with -S sp1-standalone, or a sprl_bundle.py bundle." };
}

/** te_flash.py check_image. `link` = the confirmed link address. */
export function checkImage(fw, link) {
  if (new TextDecoder("latin1").decode(fw.subarray(0, 8)) === SPRL_MAGIC) {
    throw new FlashError("this is a .sprl; the TE bootloader needs the raw zephyr.bin linked at 0x20000");
  }
  if (link !== FLASH_START) {
    throw new FlashError(`image is linked at ${h(link)}, but the TE bootloader runs whatever sits at ` +
      `${h(FLASH_START)}. Flash the launcher, or rebuild the app with -S sp1-standalone. ` +
      "(0x30000 images go through the launcher.)");
  }
  if (linkHint(fw).refused) throw new FlashError(APP_REFUSED); // the tick box is the user's word, not proof
  try {
    checkVectors(fw, FLASH_START, MAX_IMAGE);
  } catch (e) {
    throw new FlashError(`image sanity check failed (must be linked at ${h(FLASH_START)}): ${e.message}`);
  }
}

/** sprl_bundle.py verify: the image must match its `<bin>.json` sidecar. Async (sha256). */
export async function checkBundle(blob, meta) {
  let launcher, app;
  try {
    if (meta.kind !== "sprl-bundle" || meta.format !== 1) throw new FlashError("sidecar is not a sprl-bundle v1");
    if (meta.base !== LAUNCHER_ADDR || meta.size !== blob.length || meta.sha256 !== await sha256(blob)) {
      throw new FlashError("bundle does not match its sidecar (size/sha256/base); rebuild it");
    }
    const parts = Object.fromEntries(meta.components.map((c) => [c.role, c]));
    const lc = parts.launcher, ac = parts.app;
    if (lc.offset !== 0 || lc.link_addr !== LAUNCHER_ADDR || ac.offset !== LAUNCHER_SIZE ||
        ac.link_addr !== APP_ADDR || meta.components.length !== 2) {
      throw new FlashError("sidecar layout is not launcher@0x20000 + app@0x30000");
    }
    if (!(Number.isInteger(lc.size) && lc.size > 8 && lc.size <= LAUNCHER_MAX)) {
      throw new FlashError(`sidecar launcher size ${lc.size} out of range`);
    }
    launcher = blob.subarray(0, lc.size);
    const pad = blob.subarray(lc.size, LAUNCHER_SIZE);
    app = blob.subarray(LAUNCHER_SIZE);
    if (pad.some((b) => b !== 0xFF) || ac.size !== app.length) throw new FlashError("bundle layout broken (0xFF padding or app size)");
    for (const [c, data] of [[lc, launcher], [ac, app]]) {
      if (c.sha256 !== await sha256(data)) throw new FlashError(`${c.role} sha256 does not match the sidecar`);
    }
  } catch (e) {
    if (e instanceof FlashError) throw e;
    throw new FlashError(`malformed sidecar: ${e.message}`);
  }
  try {
    checkVectors(launcher, LAUNCHER_ADDR, LAUNCHER_MAX);
    checkVectors(app, APP_ADDR, APP_SIZE_MAX);
    checkTag(app);
  } catch (e) {
    throw new FlashError(`sidecar: ${e.message}`);
  }
}

// ---- packet I/O -----------------------------------------------------------------------------
/** Packet I/O over a transport: write(Uint8Array), read(ms) -> bytes (empty = nothing yet,
 *  null = closed / nothing more), as sprl.js serialTransport. */
export class Link {
  constructor(t, log = () => {}) { this.t = t; this.log = log; this.rx = empty(); }

  async readUntilZero(ms) {
    const end = Date.now() + ms;
    while (Date.now() < end) {
      const zi = this.rx.indexOf(0);
      if (zi >= 0) {
        const pkt = this.rx.slice(0, zi + 1);
        this.rx = this.rx.slice(zi + 1);
        return pkt;
      }
      const c = await this.t.read(Math.max(1, end - Date.now()));
      if (c === null) break;
      this.rx = concat(this.rx, c);
    }
    return null;
  }

  async sendCmd(cmd, payload = empty(), seq = 1, ms = 3000) {
    this.rx = empty();
    await this.t.write(buildPacket(cmd, payload, seq));
    const raw = await this.readUntilZero(ms);
    return raw ? parseResponse(raw) : null;
  }

  sendRaw(pkt) { return this.t.write(pkt); }
}

/** Fake bootloader (te_flash.py FakePort): replies like the device; records every write.
 *  H (0x48) answers le32(0), as the real bootloader does (Adafruit measured it on two good
 *  flashes): that field is no chunk count, so nothing may compare it with the chunks sent. */
export class FakeBootloader {
  constructor(state = BOOT_STATE) { this.state = state; this.writes = []; this.pending = empty(); }
  async write(b) {
    this.writes.push(Uint8Array.from(b));
    const r = parseResponse(b);
    if (!r) return;
    const reply = { [CMD.STATE]: [CMD.RSP_STATE, Uint8Array.from(this.state)], [CMD.FORMAT]: [CMD.RSP_FORMAT, empty()],
      [CMD.COMMIT]: [CMD.RSP_COMMIT, le32(0)] }[r.cmd];
    if (r.cmd === CMD.RESET_BL) this.state = BOOT_STATE;
    if (reply) this.pending = concat(this.pending, buildPacket(reply[0], reply[1], r.seq));
  }
  async read() {
    if (!this.pending.length) return null;
    const out = this.pending;
    this.pending = empty();
    return out;
  }
}

const realSleep = (ms) => new Promise((r) => setTimeout(r, ms));
const same = (a, b) => a.length === b.length && a.every((x, i) => x === b[i]);

/** te_flash.py flash(). `reconnect()` -> a fresh Link after the device re-enumerates (only if
 *  it starts in upload mode). progress(chunksSent, chunksTotal). Throws FlashError. */
export async function flash(link, fw, { sleep = realSleep, reconnect = null, progress = () => {} } = {}) {
  if (!fw.length || fw.length > MAX_IMAGE) throw new FlashError(`image is ${fw.length} bytes; must be 1..${h(MAX_IMAGE)}`);
  const numPages = Math.ceil(fw.length / FW_PAGE_SIZE);
  const total = Math.floor(fw.length / FW_PAGE_SIZE) * Math.ceil(FW_PAGE_SIZE / FW_CHUNK_SIZE) +
    Math.ceil((fw.length % FW_PAGE_SIZE) / FW_CHUNK_SIZE);
  let seq = 1;

  link.log("phase 0: status (R)");
  const r0 = await link.sendCmd(CMD.STATE, empty(), seq++, 3000);
  if (!r0 || !r0.ok || r0.cmd !== CMD.RSP_STATE) throw new FlashError("device did not respond to R (0x52)");
  if (r0.payload.length >= 4) {
    link.log(`  pages: ${readLe32(r0.payload)}  state bytes: [${Array.from(r0.payload).join(", ")}]`);
    if (same(r0.payload, STATE_UPLOAD_MODE)) {
      link.log("  device in upload mode: 0x51 reset to bootloader, waiting to re-enumerate");
      await link.sendCmd(CMD.RESET_BL);
      if (!reconnect) throw new FlashError("device is in upload mode and needs a reconnect");
      link = await reconnect();
      // A port that opens is not yet proof of the bootloader: ask R again before erasing.
      // Same seq as 0x51 (fixed 1), so every later packet matches the solderless sequence.
      const rr = await link.sendCmd(CMD.STATE, empty(), 1, 3000);
      if (!rr || !rr.ok || rr.cmd !== CMD.RSP_STATE) throw new FlashError("no bootloader status (R) after reconnect; nothing erased");
      if (same(rr.payload, STATE_UPLOAD_MODE)) throw new FlashError("still in upload mode after reconnect; nothing erased");
    }
  }

  link.log("phase 1: format (F)");
  const r1 = await link.sendCmd(CMD.FORMAT, empty(), seq++, 5000);
  if (!r1 || !r1.ok || r1.cmd !== CMD.RSP_FORMAT) throw new FlashError("format (0x46) failed");

  link.log(`phase 2: writing ${fw.length} bytes, ${numPages} pages`);
  let eSeq = 0;
  for (let pg = 0; pg < numPages; pg++) {
    const base = pg * FW_PAGE_SIZE;
    const pageLen = Math.min(FW_PAGE_SIZE, fw.length - base);
    for (let off = 0; off < pageLen; off += FW_CHUNK_SIZE) {
      eSeq++;
      const n = Math.min(FW_CHUNK_SIZE, pageLen - off);
      await link.sendRaw(writePacket(eSeq, FLASH_START + base + off, fw.subarray(base + off, base + off + n), seq++));
      progress(eSeq, total);
      await sleep(off === 0 && pg > 0 ? 100 : 5);
    }
  }
  link.log(`  sent ${eSeq} chunks.`);

  link.log("phase 3: commit (H)");
  await sleep(150);
  const r3 = await link.sendCmd(CMD.COMMIT, le32(FIRST_PAGE + numPages - 1), seq++, 5000);
  if (!r3 || !r3.ok || r3.cmd !== CMD.RSP_COMMIT) throw new FlashError("commit (0x48 last_page) failed");
  // Echo this field into finalize, never check it: it reads 0 on hardware (no chunk count).
  const counter = r3.payload.length >= 4 ? readLe32(r3.payload) : eSeq;
  link.log(`  counter: ${counter}`);

  link.log("phase 4: finalize (H)");
  const r4 = await link.sendCmd(CMD.COMMIT, le32(counter), seq++, 5000);
  if (!r4 || !r4.ok) throw new FlashError(`finalize failed; retry with H(${counter})`);
  if (r4.cmd !== CMD.RSP_COMMIT) throw new FlashError(`unexpected finalize response 0x${r4.cmd.toString(16).padStart(2, "0")}`);
  link.log("firmware update complete; rebooting (P)");
  await link.sendCmd(CMD.REBOOT, empty(), seq, 3000);
  return true;
}

/**
 * After flash(): wait for the device to come back and say what it came back as. getPorts() ->
 * [{ getInfo() -> { usbVendorId, usbProductId } }] (navigator.serial.getPorts in the studio, which
 * lists every allowed SP-1 port). -> { ok, msg }: ok when an sp-1ral USB device (VID 0x1209) shows up
 * within ms; not ok on timeout, which is also what firmware without USB looks like.
 */
export async function awaitReboot(getPorts, { ms = 10000, step = 250, sleep = realSleep, now = Date.now } = {}) {
  const hex4 = (v) => (v >>> 0).toString(16).padStart(4, "0");
  for (const end = now() + ms; now() < end; await sleep(step)) {
    for (const p of await getPorts()) {
      const { usbVendorId: v, usbProductId: d } = p.getInfo();
      if (v === 0x1209) return { ok: true, msg: `rebooted: the new firmware is up (usb ${hex4(v)}:${hex4(d)}).` };
    }
  }
  return { ok: false, msg: `no sp-1ral usb device within ${ms / 1000} s. firmware without usb looks like this too: check the leds. `
    + REFLASH_HINT };
}
