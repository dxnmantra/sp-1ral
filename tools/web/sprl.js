/*
 * sp-1ral installer protocol + .sprl inspect, for the browser installer (index.html) and node
 * tests. No DOM. A port of tools/sprl_install.py (protocol) and tools/sprl_pack.py parse()
 * (header checks). Spec: docs/CONTRACTS.md §3 (image header) and §6 (installer protocol).
 *
 * Classic script, not an ES module: module scripts don't load from file:// in Chromium.
 * Browser: window.SPRL. Node: require("./sprl.js").
 *
 * Used on hardware through the studio's device page (slot push/COMMIT, install from the menu).
 * SPDX-License-Identifier: Apache-2.0
 */
(function (root) {
  "use strict";

  // ---- CONTRACTS §6 / sprl_install.py constants ------------------------------------------
  const USB_VID = 0x1209, USB_PID = 0x5370; // CONTRACTS §6 "1209:5370"; apps/installer/prj.conf; sprl_install.py:33
  // CONTRACTS §6 command table; sprl_install.py:34
  const INFO = 1, LIST = 2, WRITE = 3, COMMIT = 4, ERASE = 5, BOOT = 6, EXIT = 7, STAT = 8; // STAT = 0x08 STATUS
  // proto 3 (installer 0.4.0+): the §9 mod slots; sprl_install.py MOD_*
  const MOD_LIST = 9, MOD_WRITE = 10, MOD_COMMIT = 11, MOD_ERASE = 12;
  const MOD_SLOTS = 15, MOD_HDR = 96, MOD_MAX = 32768, MOD_MAGIC = "SPRLMOD1"; // CONTRACTS §9; sprl_mod.py
  const MOD_PERMS = ["led", "input", "fader", "store"];                         // header perms bit 0..3
  // proto 4 (installer 0.5.0+): the sp-1ll song region and its catalog (sprl/song.h, tools/sprl_song.py)
  const SONG_INFO = 0x0D, SONG_WRITE = 0x0E, SONG_CRC = 0x0F, CAT_WRITE = 0x10, CAT_COMMIT = 0x11, REGION_READ = 0x12;
  const SONG_MAX = 16384;  // SONG_WRITE / CAT_WRITE data per request (32 blocks)
  const CRC_MAX = 4096;    // SONG_CRC blocks per request
  const READ_MAX = 32;     // REGION_READ blocks per request
  const CAT_BLOCKS = 33;   // catalog copy: header block + 32 entry blocks
  // proto 5 (installer 0.6.0+): sp-1ll's app-store window (CONTRACTS §11), its tuning record
  const STORE_READ = 0x13, STORE_WRITE = 0x14, STORE_BLOCKS = 64;
  // proto 6 (installer 0.7.0+): transfer timing counters, in CONTRACTS §6 order (sprl_install.py STATS_FIELDS)
  const STATS = 0x15;
  // proto 9 (installer 0.10.0+): a jam sent back into sp-1ll's jam pool (CONTRACTS §12.5)
  const JAM_COMMIT = 0x16;
  const STATS_FIELDS = ["frames", "rx_bytes", "rx_us", "rx_wait_us", "handle_us", "write_us", "card_us",
    "write_blocks", "tx_us", "gap_us", "crc_errors", "timeouts", "burst_aborts", "fallbacks"];
  const STATS_CPU = ["cpu_main_us", "cpu_other_us", "cpu_idle_us"]; // + flag bit 1 (proto 7)
  const STATS_PHASE = ["decode_us", "crc_us", "handle_main_us", "rx_reads"]; // + flag bit 2 (proto 8)
  const STATUS = { // CONTRACTS §6 "Status"; sprl_install.py:35
    1: "bad packet", 2: "unknown command", 3: "bad argument", 4: "write guard refused",
    5: "eMMC I/O error", 6: "no usable eMMC", 7: "bad header", 8: "sha256 mismatch",
    9: "slot is empty", 10: "no valid app tag",
  };
  const SLOTS = 64, BLOCK = 512, MAX_DATA = 4096; // CONTRACTS §4 64 slots, §6 max_data 4096; sprl_install.py:38
  // CONTRACTS §2a/§6 BOOT: GPREGRET2 code of a slot (sprl/abi.h; sprl_install.py boot_slot_code)
  const bootSlotCode = (slot) => (slot < 32 ? 0x80 + slot : 0xD0 + slot - 32);
  const LIST_REC = 1 + 256;    // CONTRACTS §6 LIST: 64 × (u8 valid, 256 B header); sprl_install.py:223
  // CONTRACTS §6 "Device time bounds" (ms); sprl_install.py:83 WRITE_BLOCK_S, READ_BLOCK_S, MARGIN_S
  const WRITE_BLOCK_MS = 1500, READ_BLOCK_MS = 800, MARGIN_MS = 5000;
  const RESYNC_DRAIN_MS = 300; // CONTRACTS §6 Host rules "0.3 s"; sprl_install.py:108
  const POLL_MS = 200;         // one read() wait, = the Python serial timeout / select (sprl_install.py:174, :202)

  // ---- CONTRACTS §3 / sprl_pack.py constants ----------------------------------------------
  const MAGIC = "SPRLIMG1";     // CONTRACTS §3 off 0; sprl_pack.py:20
  const ABI = 1;                // CONTRACTS §3 off 8; sprl_pack.py:21
  const HEADER_SIZE = 256;      // CONTRACTS §3 off 10; sprl_pack.py:22
  const APP_ADDR = 0x30000;     // CONTRACTS §3 load_addr; sprl_pack.py:23
  const APP_SIZE_MAX = 0xCD000; // CONTRACTS §3 "image size ≤ 0xCD000"; sprl_pack.py:24
  const RAM_START = 0x20000000; // CONTRACTS §3 "0x20000000 < sp"; sprl_pack.py:25
  const SP_MAX = 0x2003FF00;    // CONTRACTS §3 "sp ≤ 0x2003FF00"; sprl_pack.py:26
  const FIXED_END = 105;        // CONTRACTS §3 reserved starts at 105; sprl_pack.py:31
  const CRC_OFF = 252;          // CONTRACTS §3 crc32 of [0, 252); sprl_pack.py:28
  const TAG_OFF = 0x100, TAG_MAGIC = 0x4C525053, TAG_SIZE = 16; // CONTRACTS §3a app tag; sprl_pack.py TAG_*

  class SprlError extends Error {}   // bad .sprl (sprl_pack.py SprlError)
  class InstallError extends Error {} // protocol / device (sprl_install.py InstallError)

  // ---- crc32 (IEEE, = zlib.crc32; CONTRACTS §6 Packet) ------------------------------------
  const CRC_TABLE = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1;
    CRC_TABLE[n] = c >>> 0;
  }
  function crc32(buf, crc = 0) { // crc: running value, as zlib.crc32(buf, crc)
    let c = ~crc;
    for (let i = 0; i < buf.length; i++) c = CRC_TABLE[(c ^ buf[i]) & 0xFF] ^ (c >>> 8);
    return (c ^ 0xFFFFFFFF) >>> 0;
  }

  // ---- COBS (CONTRACTS §6 Frame; sprl_install.py:48 cobs_encode, :67 cobs_decode) ----------
  function cobsEncode(data) {
    const out = new Uint8Array(data.length + Math.ceil(data.length / 254) + 1);
    let n = 1, codeAt = 0, code = 1;
    for (const b of data) {
      if (b === 0) {
        out[codeAt] = code; codeAt = n++; code = 1;
        continue;
      }
      out[n++] = b;
      if (++code === 0xFF) {
        out[codeAt] = code; codeAt = n++; code = 1;
      }
    }
    out[codeAt] = code;
    return out.slice(0, n);
  }

  function cobsDecode(data) {
    const out = [];
    let i = 0;
    while (i < data.length) {
      const code = data[i++];
      if (code === 0 || i + code - 1 > data.length || data.subarray(i, i + code - 1).includes(0)) {
        throw new InstallError("bad COBS frame");
      }
      for (let k = 0; k < code - 1; k++) out.push(data[i + k]);
      i += code - 1;
      if (code !== 0xFF && i < data.length) out.push(0);
    }
    return Uint8Array.from(out);
  }

  function concat(...parts) {
    const out = new Uint8Array(parts.reduce((a, p) => a + p.length, 0));
    let o = 0;
    for (const p of parts) { out.set(p, o); o += p.length; }
    return out;
  }

  const dv = (b) => new DataView(b.buffer, b.byteOffset, b.byteLength);

  /** Device bound for one request (CONTRACTS §6 "Device time bounds") + margin, in ms.
   *  sprl_install.py:86 timeout_for. */
  function timeoutFor(cmd, imageSize = 0) {
    let bound;
    // proto 4: imageSize = blocks in the request (SONG_WRITE, CAT_WRITE) or counted (SONG_CRC)
    // SONG_INFO, CAT_WRITE and CAT_COMMIT read both catalog copies first (sprl_install.py timeout_for)
    const catReads = 2 * CAT_BLOCKS * READ_BLOCK_MS;
    if (cmd === SONG_INFO) bound = catReads;
    else if (cmd === SONG_WRITE || cmd === STORE_WRITE) bound = 2 * imageSize * WRITE_BLOCK_MS;
    else if (cmd === STORE_READ) bound = READ_MAX * READ_BLOCK_MS;
    else if (cmd === CAT_WRITE) bound = catReads + imageSize * WRITE_BLOCK_MS;
    else if (cmd === SONG_CRC) bound = imageSize * READ_BLOCK_MS;
    else if (cmd === REGION_READ) bound = READ_MAX * READ_BLOCK_MS;
    else if (cmd === CAT_COMMIT) bound = catReads + (CAT_BLOCKS - 1) * READ_BLOCK_MS + WRITE_BLOCK_MS + READ_BLOCK_MS;
    // JAM_COMMIT: imageSize = the jam's blocks; + the active copy again, 2 pool headers, both index copies
    else if (cmd === JAM_COMMIT) bound = catReads + (CAT_BLOCKS + 2 + 2 * READ_MAX + imageSize) * READ_BLOCK_MS + WRITE_BLOCK_MS + READ_BLOCK_MS;
    else if (cmd === WRITE || cmd === MOD_WRITE) bound = (1 + MAX_DATA / BLOCK) * WRITE_BLOCK_MS + READ_BLOCK_MS; // 14.3 s
    else if (cmd === ERASE || cmd === MOD_ERASE) bound = WRITE_BLOCK_MS + READ_BLOCK_MS;                     // 2.3 s
    else if (cmd === COMMIT || cmd === MOD_COMMIT) bound = Math.ceil(imageSize / BLOCK) * READ_BLOCK_MS + WRITE_BLOCK_MS + READ_BLOCK_MS;
    else if (cmd === LIST) bound = SLOTS * READ_BLOCK_MS;                                // 51.2 s
    else if (cmd === MOD_LIST) bound = MOD_SLOTS * READ_BLOCK_MS;                        // 12 s
    else bound = READ_BLOCK_MS;                                                          // INFO, STATUS, BOOT, EXIT ≤ 0.8 s
    return bound + MARGIN_MS;
  }

  /** One request frame: COBS(cmd, 0, seq, payload, crc32) + 0x00 (CONTRACTS §6; sprl_install.py:122-123). */
  function encodeRequest(cmd, seq, payload = new Uint8Array(0)) {
    const pkt = new Uint8Array(4 + payload.length);
    pkt[0] = cmd; pkt[1] = 0; dv(pkt).setUint16(2, seq, true); pkt.set(payload, 4);
    const crc = new Uint8Array(4);
    dv(crc).setUint32(0, crc32(pkt), true);
    return concat(cobsEncode(concat(pkt, crc)), new Uint8Array([0]));
  }

  /** slot = u8 + 3 pad bytes [+ u32 offset] (CONTRACTS §6 Commands; sprl_install.py struct "<B3x[I]"). */
  function slotArg(slot, offset) {
    if (!(Number.isInteger(slot) && slot >= 0 && slot < SLOTS)) throw new InstallError(`slot must be 0..${SLOTS - 1}`);
    const b = new Uint8Array(offset === undefined ? 4 : 8);
    b[0] = slot;
    if (offset !== undefined) dv(b).setUint32(4, offset, true);
    return b;
  }

  /**
   * Request/response over a byte transport (sprl_install.py:97 Link):
   *   transport.write(Uint8Array) -> Promise
   *   transport.read(ms) -> Promise<Uint8Array>: empty = nothing within ms; null = closed.
   * A response is the frame whose cmd and seq answer the request in flight; every other frame
   * (late answer, seq-0 answer to junk, bad COBS/crc32) is discarded (CONTRACTS §6 Host rules).
   */
  class Link {
    constructor(transport) {
      this.t = transport;
      this.seq = 0;
      this.rx = new Uint8Array(0);
      this.window = 1;    // requests in flight: 2 once INFO says proto >= 7 (info() sets it)
      this.inflight = []; // [{cmd, seq, timeoutMs}] sent by send(), answers not read yet
    }

    /** Send 0x00 (ends any partial frame on the device), then drain for a bounded time
     *  (CONTRACTS §6 Host rules; sprl_install.py:108). */
    async resync(drainMs = RESYNC_DRAIN_MS) {
      this.inflight = [];
      await this.write(new Uint8Array([0]), timeoutFor(INFO));
      const end = Date.now() + drainMs;
      for (let left; (left = end - Date.now()) > 0;) {
        if ((await this.t.read(Math.min(left, POLL_MS))) === null) throw new InstallError("device closed the connection");
      }
      this.rx = new Uint8Array(0);
    }

    async post(cmd, payload, timeoutMs = timeoutFor(cmd)) {
      this.seq = (this.seq % 0xFFFF) + 1; // 1..65535: seq 0 is the device's "unknown" (CONTRACTS §6; sprl_install.py:121)
      let f = encodeRequest(cmd, this.seq, payload);
      // proto 8: end on a short USB packet (one more 0x00 = an empty frame, ignored)
      if ((this.proto || 0) >= 8 && f.length % 64 === 0) f = concat(f, new Uint8Array([0]));
      // the device may not read while it works on what is in flight: allow for that too
      await this.write(f, timeoutMs + this.inflight.reduce((ms, r) => ms + r.timeoutMs, 0));
      return this.seq;
    }

    /** transport.write, bounded: a port that went away or stopped taking data (unplugged, the
     *  device moved to another port) fails the request instead of hanging it forever. */
    async write(b, ms) {
      let timer;
      try {
        await Promise.race([this.t.write(b), new Promise((_, no) => {
          timer = setTimeout(no, ms, new InstallError(`the device took no data in ${Math.ceil(ms / 1000)} s (unplugged, or on another port?)`));
        })]);
      } finally { clearTimeout(timer); }
    }

    /** Read answers to what send() left in flight until at most `keep` remain; the first
     *  failure throws (the rest is dropped: its late answers are discarded by seq). */
    async flush(keep = 0) {
      while (this.inflight.length > keep) {
        const { cmd, seq, timeoutMs } = this.inflight[0];
        try {
          await this.wait(cmd, seq, timeoutMs);
        } catch (e) {
          this.inflight = [];
          throw e;
        }
        this.inflight.shift();
      }
    }

    /** A write whose answer may come later (CONTRACTS §6, proto 7: two requests in flight).
     *  Resolves once sent with room in the window; its error, if any, throws from a later
     *  send(), call() or flush(). Window 1 = call(). */
    async send(cmd, payload = new Uint8Array(0), timeoutMs = timeoutFor(cmd)) {
      if (this.window < 2) {
        await this.call(cmd, payload, timeoutMs);
        return;
      }
      await this.flush(this.window - 1);
      this.inflight.push({ cmd, seq: await this.post(cmd, payload, timeoutMs), timeoutMs });
    }

    /** One request, its answer awaited (after every answer still in flight). */
    async call(cmd, payload = new Uint8Array(0), timeoutMs = timeoutFor(cmd)) {
      await this.flush();
      return this.wait(cmd, await this.post(cmd, payload, timeoutMs), timeoutMs);
    }

    async wait(cmd, seq, timeoutMs) {
      const deadline = Date.now() + timeoutMs;
      let dropped = 0;
      for (;;) {
        let z;
        while ((z = this.rx.indexOf(0)) >= 0) {
          const frame = this.rx.subarray(0, z);
          this.rx = this.rx.slice(z + 1);
          if (!frame.length) continue;
          let r;
          try { r = cobsDecode(frame); } catch { r = new Uint8Array(0); }
          if (r.length < 8 || dv(r).getUint32(r.length - 4, true) !== crc32(r.subarray(0, r.length - 4))) {
            dropped++; // corrupt (bad COBS / crc32)
            continue;
          }
          if (r[0] !== (cmd | 0x80) || dv(r).getUint16(2, true) !== seq) {
            dropped++; // stale or unmatched
            continue;
          }
          if (r[1]) {
            const e = new InstallError(`device: ${STATUS[r[1]] || `status ${r[1]}`}`);
            e.status = r[1];
            throw e;
          }
          return r.slice(4, r.length - 4);
        }
        const left = deadline - Date.now();
        if (left < 0) {
          throw new InstallError(`no response to command 0x${cmd.toString(16).padStart(2, "0")} in ` +
            `${Math.round(timeoutMs / 1000)} s` + (dropped ? ` (${dropped} stale/corrupt frames dropped)` : ""));
        }
        const chunk = await this.t.read(Math.max(1, Math.min(left, POLL_MS)));
        if (chunk === null) throw new InstallError("device closed the connection");
        if (chunk.length) this.rx = concat(this.rx, chunk);
      }
    }
  }

  // NUL-padded string: rstrip(b"\0") then decode with replacement, like sprl_pack.py:137
  function text(b) {
    let n = b.length;
    while (n && !b[n - 1]) n--;
    return new TextDecoder().decode(b.subarray(0, n));
  }

  /** INFO response (CONTRACTS §6; sprl_install.py:213, struct "<HHIIBBH16s"). */
  async function info(link) {
    const r = await link.call(INFO);
    if (r.length !== 32) throw new InstallError(`INFO payload is ${r.length} bytes, expected 32`);
    const d = dv(r);
    link.proto = d.getUint16(2, true);
    link.window = link.proto >= 7 ? 2 : 1; // proto 7: writes may overlap (CONTRACTS §6)
    return {
      abi: d.getUint16(0, true), proto: d.getUint16(2, true), capacity_blocks: d.getUint32(4, true),
      lib_start: d.getUint32(8, true), slots: r[12], mod_slots: r[13], max_data: d.getUint16(14, true), version: text(r.subarray(16, 32)),
    };
  }

  /** STATUS response (CONTRACTS §6, installer 0.3.0+; sprl_install.py status, struct "<IIIIBB2x").
   *  An older installer rejects it with status 2 (unknown command): the error's .status. */
  async function status(link) {
    const r = await link.call(STAT);
    if (r.length !== 20) throw new InstallError(`STATUS payload is ${r.length} bytes, expected 20`);
    const d = dv(r);
    return {
      boot_reason: d.getUint32(0, true), image_slot: d.getUint32(4, true), selected_slot: d.getUint32(8, true),
      swap_count: d.getUint32(12, true), lstate_valid: !!r[16], handoff_valid: !!r[17],
    };
  }

  /** Header fields without validation (LIST shows what is stored; the device already judged it). */
  function headerFields(h) {
    const d = dv(h);
    return {
      abi: d.getUint16(8, true), header_size: d.getUint16(10, true), flags: d.getUint32(12, true),
      load_addr: d.getUint32(16, true), size: d.getUint32(20, true), sha256: hex(h.subarray(24, 56)),
      name: text(h.subarray(56, 88)), version: text(h.subarray(88, 104)), led_icon: h[104],
      crc32: d.getUint32(CRC_OFF, true),
    };
  }

  /** LIST: 32 entries, null = empty/invalid (CONTRACTS §6; sprl_install.py:219). */
  async function listing(link) {
    const r = await link.call(LIST);
    if (r.length !== SLOTS * LIST_REC) throw new InstallError(`LIST payload is ${r.length} bytes, expected ${SLOTS * LIST_REC}`);
    const out = [];
    for (let s = 0; s < SLOTS; s++) {
      const rec = r.subarray(s * LIST_REC, (s + 1) * LIST_REC);
      out.push(rec[0] ? Object.assign({ slot: s }, headerFields(rec.subarray(1))) : null);
    }
    return out;
  }

  const hex = (b) => Array.from(b, (x) => x.toString(16).padStart(2, "0")).join("");
  const h32 = (v) => "0x" + (v >>> 0).toString(16);

  async function sha256(b) {
    return new Uint8Array(await root.crypto.subtle.digest("SHA-256", b));
  }

  /** CONTRACTS §3 size + vector sanity (sprl_pack.py:39 check_vectors). */
  function checkVectors(img, loadAddr) {
    if (img.length <= 8) throw new SprlError(`image is ${img.length} bytes; must be more than 8 (vector table + code)`);
    if (img.length > APP_SIZE_MAX) throw new SprlError(`image is ${h32(img.length)} bytes; max is ${h32(APP_SIZE_MAX)}`);
    const sp = dv(img).getUint32(0, true), reset = dv(img).getUint32(4, true);
    if (!(RAM_START < sp && sp <= SP_MAX)) {
      throw new SprlError(`initial SP ${h32(sp)} not in (${h32(RAM_START)}, ${h32(SP_MAX)}]; is this really a zephyr.bin for this chip?`);
    }
    if (!(reset & 1)) throw new SprlError(`reset vector ${h32(reset)} has no Thumb bit`);
    const r = (reset & ~1) >>> 0;
    if (!(loadAddr <= r && r < loadAddr + img.length)) {
      throw new SprlError(`reset vector ${h32(reset)} outside image [${h32(loadAddr)}, ${h32(loadAddr + img.length)}); linked elsewhere?`);
    }
  }

  /** CONTRACTS §3a: sealed app tag for exactly these bytes (sprl_pack.py check_tag). */
  function checkTag(img) {
    const d = dv(img);
    if (img.length <= TAG_OFF + TAG_SIZE || d.getUint32(TAG_OFF, true) !== TAG_MAGIC ||
        d.getUint16(TAG_OFF + 4, true) !== ABI || d.getUint16(TAG_OFF + 6, true) !== TAG_SIZE) {
      throw new SprlError(`no sp-1ral app tag at offset ${h32(TAG_OFF)}: not built against the sp-1ral SDK`);
    }
    const c = TAG_OFF + 12;
    const crc = crc32(img.subarray(c + 4), crc32(new Uint8Array(4), crc32(img.subarray(0, c))));
    if (d.getUint32(TAG_OFF + 8, true) !== img.length || d.getUint32(c, true) !== crc) {
      throw new SprlError("app tag not sealed for this image (image_size/crc32); run `sprl_pack.py seal`");
    }
  }

  /** Parse and validate a .sprl like `sprl_pack.py inspect` / the launcher (sprl_pack.py:108
   *  parse, same order of checks). Returns the header fields. Async: sha256 via crypto.subtle. */
  async function parseSprl(blob) {
    if (blob.length < HEADER_SIZE) throw new SprlError(`file is ${blob.length} bytes; shorter than the ${HEADER_SIZE}-byte header`);
    if (new TextDecoder("latin1").decode(blob.subarray(0, 8)) !== MAGIC) throw new SprlError("bad magic; not a .sprl");
    const f = headerFields(blob.subarray(0, HEADER_SIZE));
    const calc = crc32(blob.subarray(0, CRC_OFF));
    if (calc !== f.crc32) throw new SprlError(`header crc32 mismatch (stored ${h32(f.crc32)}, computed ${h32(calc)})`);
    if (f.abi !== ABI) throw new SprlError(`abi ${f.abi}; this tool knows abi ${ABI}`);
    if (f.header_size !== HEADER_SIZE) throw new SprlError(`header size ${f.header_size}; expected ${HEADER_SIZE}`);
    if (f.load_addr !== APP_ADDR) throw new SprlError(`load_addr ${h32(f.load_addr)}; the launcher only loads ${h32(APP_ADDR)}`);
    // Strict (CONTRACTS §3): flags 0 and reserved [105, 252) all zero.
    if (f.flags !== 0 || blob.subarray(FIXED_END, CRC_OFF).some((x) => x)) throw new SprlError("flags/reserved bytes are not zero");
    const img = blob.subarray(HEADER_SIZE);
    if (img.length !== f.size) throw new SprlError(`header says ${f.size} image bytes, file has ${img.length}`);
    if (hex(await sha256(img)) !== f.sha256) throw new SprlError("sha256 of image bytes does not match header");
    checkVectors(img, f.load_addr);
    checkTag(img);
    return f;
  }

  /** Body (slot bytes 512..) in MAX_DATA chunks, then COMMIT with block 0: the device checks
   *  the sha256 and writes the header last (CONTRACTS §4, §6; sprl_install.py:232 push).
   *  progress(done, total) after each request. Throws with .wrote = true once any WRITE was sent. */
  async function push(link, blob, slot, progress) {
    await parseSprl(blob);
    if (blob.length < BLOCK) blob = concat(blob, new Uint8Array(BLOCK - blob.length).fill(0xFF));
    const total = blob.length;
    let wrote = false;
    try {
      for (let off = BLOCK; off < total; off += MAX_DATA) {
        wrote = true;
        await link.send(WRITE, concat(slotArg(slot, off), blob.subarray(off, off + MAX_DATA)));
        if (progress) progress(Math.min(off + MAX_DATA, total), total);
      }
      wrote = true;
      await link.call(COMMIT, concat(slotArg(slot), blob.subarray(0, BLOCK)), timeoutFor(COMMIT, total));
    } catch (e) {
      e.wrote = wrote;
      throw e;
    }
    if (progress) progress(total, total);
  }

  // ---- mod slots (proto 3; CONTRACTS §6 MOD_*, §9; sprl_install.py mod_*) ---------------------

  /** An INFO result without proto 3 can't take mods: the error says to update the installer. */
  function needMods(inf) {
    if (inf.proto < 3) throw new InstallError(`installer ${inf.version} has no mod slots; update the installer (0.4.0 or later)`);
  }

  /** Header fields of a .sprlmod (no validation). */
  function modFields(h) {
    const d = dv(h), perms = d.getUint16(12, true);
    return {
      api: d.getUint16(8, true), header_size: d.getUint16(10, true), perms, icon: h[14], reserved: h[15],
      manifest_len: d.getUint32(16, true), body_len: d.getUint32(20, true), sha256: hex(h.subarray(24, 56)),
      name: text(h.subarray(56, 88)), body_crc: d.getUint32(88, true), crc32: d.getUint32(92, true),
      permissions: MOD_PERMS.filter((_, i) => (perms >> i) & 1),
    };
  }

  /** Validate a .sprlmod like `sprl_mod.py check` (header, hashes, manifest; same order). Returns
   *  the header fields + manifest + size. Async: sha256 via crypto.subtle. */
  async function parseMod(blob) {
    if (blob.length < MOD_HDR) throw new SprlError(`file is ${blob.length} bytes; shorter than the header`);
    if (blob.length > MOD_MAX) throw new SprlError(`file is ${blob.length} bytes; the limit is ${MOD_MAX}`);
    if (new TextDecoder("latin1").decode(blob.subarray(0, 8)) !== MOD_MAGIC) throw new SprlError("bad magic; not a .sprlmod");
    const f = modFields(blob.subarray(0, MOD_HDR));
    if (crc32(blob.subarray(0, 92)) !== f.crc32) throw new SprlError("header crc32 mismatch");
    if (f.api !== 1) throw new SprlError(`api ${f.api}; this tool knows api 1`);
    if (f.header_size !== MOD_HDR || f.reserved || f.perms >> MOD_PERMS.length) throw new SprlError("bad header size, reserved byte or permission bits");
    if (blob[87]) throw new SprlError("header name is not NUL-terminated");
    const body = blob.subarray(MOD_HDR);
    if (body.length !== f.body_len || !(f.manifest_len < f.body_len)) {
      throw new SprlError(`header says ${f.body_len} body bytes (${f.manifest_len} manifest), file has ${body.length}`);
    }
    if (crc32(body) !== f.body_crc) throw new SprlError("body crc32 mismatch");
    if (hex(await sha256(body)) !== f.sha256) throw new SprlError("body sha256 mismatch");
    let m;
    try { m = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(body.subarray(0, f.manifest_len))); } catch (e) { throw new SprlError(`manifest: ${e.message}`); }
    if (!m || typeof m !== "object" || m.name !== f.name || m.icon !== f.icon || m.api !== f.api ||
        !Array.isArray(m.permissions) || m.permissions.slice().sort().join() !== f.permissions.slice().sort().join()) {
      throw new SprlError("header name/icon/permissions/api do not match the manifest");
    }
    return Object.assign(f, { version: String(m.version), size: blob.length, manifest: m });
  }

  /** MOD_LIST: 15 entries, null = empty/invalid. */
  async function modListing(link) {
    const r = await link.call(MOD_LIST), rec = 1 + MOD_HDR;
    if (r.length !== MOD_SLOTS * rec) throw new InstallError(`MOD_LIST payload is ${r.length} bytes, expected ${MOD_SLOTS * rec}`);
    const out = [];
    for (let s = 0; s < MOD_SLOTS; s++) {
      const e = r.subarray(s * rec, (s + 1) * rec);
      out.push(e[0] ? Object.assign({ slot: s }, modFields(e.subarray(1)), { size: MOD_HDR + dv(e).getUint32(21, true) }) : null);
    }
    return out;
  }

  const modArg = (slot, offset) => {
    if (!(Number.isInteger(slot) && slot >= 0 && slot < MOD_SLOTS)) throw new InstallError(`mod slot must be 0..${MOD_SLOTS - 1}`);
    return slotArg(slot, offset);
  };

  /** As push(), for a mod slot: MOD_WRITE chunks from byte 512, then MOD_COMMIT with block 0. */
  async function modPush(link, blob, slot, progress) {
    await parseMod(blob);
    modArg(slot);
    if (blob.length < BLOCK) blob = concat(blob, new Uint8Array(BLOCK - blob.length).fill(0xFF));
    const total = blob.length;
    let wrote = false;
    try {
      for (let off = BLOCK; off < total; off += MAX_DATA) {
        wrote = true;
        await link.send(MOD_WRITE, concat(modArg(slot, off), blob.subarray(off, off + MAX_DATA)));
        if (progress) progress(Math.min(off + MAX_DATA, total), total);
      }
      wrote = true;
      await link.call(MOD_COMMIT, concat(modArg(slot), blob.subarray(0, BLOCK)), timeoutFor(MOD_COMMIT, total));
    } catch (e) {
      e.wrote = wrote;
      throw e;
    }
    if (progress) progress(total, total);
  }

  // ---- sp-1ll song region (proto 4) ------------------------------------------------------------

  /** An INFO result without proto 4 can't take songs. */
  function needSongs(inf) {
    if (inf.proto < 4) throw new InstallError(`installer ${inf.version} has no song region; update the installer (0.5.0 or later)`);
  }

  const u32 = (...v) => { const b = new Uint8Array(4 * v.length); v.forEach((x, i) => dv(b).setUint32(4 * i, x, true)); return b; };
  const blocksOf = (data) => {
    if (!data.length || data.length % BLOCK || data.length > SONG_MAX) throw new InstallError(`data must be 1..${SONG_MAX / BLOCK} whole blocks`);
    return data.length / BLOCK;
  };
  const copyArg = (copy) => {
    if (copy !== 0 && copy !== 1) throw new InstallError("catalog copy must be 0 or 1");
    return new Uint8Array([copy, 0, 0, 0]);
  };

  /** SONG_INFO: the song region and the device's view of its catalog (active null = none valid). */
  async function songInfo(link) {
    const r = await link.call(SONG_INFO);
    if (r.length !== 24) throw new InstallError(`SONG_INFO payload is ${r.length} bytes, expected 24`);
    const d = dv(r);
    return {
      cat_start: d.getUint32(0, true), data_start: d.getUint32(4, true), data_end: d.getUint32(8, true),
      seq: d.getUint32(12, true), count: d.getUint16(16, true), active: r[18] === 0xFF ? null : r[18], max_data: d.getUint32(20, true),
    };
  }

  /** SONG_WRITE: whole blocks at a song-data block (the device refuses outside the data range).
   *  Proto 7: resolves once sent (Link.send); a failure throws from the next request. */
  const songWrite = (link, block, data) => link.send(SONG_WRITE, concat(u32(block), data), timeoutFor(SONG_WRITE, blocksOf(data)));

  /** SONG_CRC: crc32 (zlib) of `count` blocks from `block`, as the device reads them back. */
  async function songCrc(link, block, count) {
    if (!(count >= 1 && count <= CRC_MAX)) throw new InstallError(`crc count must be 1..${CRC_MAX}`);
    const r = await link.call(SONG_CRC, u32(block, count), timeoutFor(SONG_CRC, count));
    if (r.length !== 4) throw new InstallError(`SONG_CRC payload is ${r.length} bytes, expected 4`);
    return dv(r).getUint32(0, true);
  }

  /** CAT_WRITE: entry blocks into the INACTIVE catalog copy, at block offset 1..32. */
  const catWrite = (link, copy, offset, data) =>
    link.send(CAT_WRITE, concat(copyArg(copy), u32(offset), data), timeoutFor(CAT_WRITE, blocksOf(data)));

  /** CAT_COMMIT: the header block of the inactive copy; the device checks it and its entries, then
   *  writes it last. From then on that copy is the catalog. */
  function catCommit(link, copy, header) {
    if (header.length !== BLOCK) throw new InstallError("catalog header must be one block");
    return link.call(CAT_COMMIT, concat(copyArg(copy), header), timeoutFor(CAT_COMMIT));
  }

  /** JAM_COMMIT (proto 9): the new jam-pool header, after the jam (songWrite at the pool's free tail)
   *  and the full index (songWrite into index copy `copy`, the inactive one). The device checks the
   *  jam and the index, then writes the header last. blocks: the jam's length (timeout only). */
  function jamCommit(link, copy, header, blocks = READ_MAX) {
    if (header.length !== BLOCK) throw new InstallError("jam pool header must be one block");
    return link.call(JAM_COMMIT, concat(copyArg(copy), header), timeoutFor(JAM_COMMIT, blocks));
  }

  /** REGION_READ: `count` (1..32) blocks from the catalog or the song data. */
  async function regionRead(link, block, count) {
    if (!(count >= 1 && count <= READ_MAX)) throw new InstallError(`read count must be 1..${READ_MAX}`);
    const p = new Uint8Array(6);
    dv(p).setUint32(0, block, true); dv(p).setUint16(4, count, true);
    const r = await link.call(REGION_READ, p, timeoutFor(REGION_READ));
    if (r.length !== count * BLOCK) throw new InstallError(`REGION_READ payload is ${r.length} bytes, expected ${count * BLOCK}`);
    return r;
  }

  // ---- sp-1ll's app-store window (proto 5) ---------------------------------------------------

  /** An INFO result without proto 5 can't reach sp-1ll's tuning record. */
  function needStore(inf) {
    if (inf.proto < 5) throw new InstallError(`installer ${inf.version} has no tuning access; update the installer (0.6.0 or later)`);
  }

  /** STORE_READ: `count` (1..32) blocks at block `offset` of sp-1ll's 64-block window. */
  async function storeRead(link, offset, count) {
    if (!(count >= 1 && count <= READ_MAX && offset >= 0 && offset + count <= STORE_BLOCKS)) throw new InstallError(`store read must stay in blocks 0..${STORE_BLOCKS - 1}`);
    const p = new Uint8Array(6);
    dv(p).setUint32(0, offset, true); dv(p).setUint16(4, count, true);
    const r = await link.call(STORE_READ, p, timeoutFor(STORE_READ));
    if (r.length !== count * BLOCK) throw new InstallError(`STORE_READ payload is ${r.length} bytes, expected ${count * BLOCK}`);
    return r;
  }

  /** STORE_WRITE: whole blocks at block `offset` of sp-1ll's window, written as sent. */
  const storeWrite = (link, offset, data) =>
    link.call(STORE_WRITE, concat(u32(offset), data), timeoutFor(STORE_WRITE, blocksOf(data)));

  /** STATS (installer 0.7.0+): where the device's time went since the last clear (CONTRACTS §6).
   *  An older installer rejects it with status 2 (unknown command): the error's .status. */
  async function stats(link, clear = false) {
    const cpu = (link.proto || 0) >= 7; // flag bit 1 (info() first; an 0.7.0 would take it as clear)
    const phase = (link.proto || 0) >= 8; // flag bit 2
    const names = STATS_FIELDS.concat(cpu ? STATS_CPU : [], phase ? STATS_PHASE : []);
    const r = await link.call(STATS, new Uint8Array([(clear ? 1 : 0) | (cpu ? 2 : 0) | (phase ? 4 : 0), 0, 0, 0]));
    if (r.length !== 4 * names.length) throw new InstallError(`STATS payload is ${r.length} bytes, expected ${4 * names.length}`);
    return Object.fromEntries(names.map((k, i) => [k, dv(r).getUint32(4 * i, true)]));
  }

  const modErase = async (link, slot) => link.call(MOD_ERASE, modArg(slot));
  const erase = (link, slot) => link.call(ERASE, slotArg(slot));
  const boot = (link, slot) => link.call(BOOT, slotArg(slot));
  const exit = (link) => link.call(EXIT);

  /** Web Serial port -> transport (read(ms)/write/close). The pending read survives a timeout
   *  and is reused by the next read(), so no byte is lost. Port must already be open. */
  function serialTransport(port) {
    const reader = port.readable.getReader(), writer = port.writable.getWriter();
    let pending = null, closed = false;
    return {
      async write(b) { await writer.write(b); },
      async read(ms) {
        if (closed) return null;
        if (!pending) pending = reader.read().then((r) => r, () => ({ done: true }));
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

  const SPRL = {
    USB_VID, USB_PID, INFO, LIST, WRITE, COMMIT, ERASE, BOOT, EXIT, STAT, STATUS, SLOTS, BLOCK, MAX_DATA,
    bootSlotCode, APP_ADDR, APP_SIZE_MAX, SprlError, InstallError, crc32, cobsEncode, cobsDecode,
    timeoutFor, encodeRequest, slotArg, Link, info, status, listing, headerFields, parseSprl, push, erase,
    boot, exit, serialTransport, concat, hex,
    MOD_LIST, MOD_WRITE, MOD_COMMIT, MOD_ERASE, MOD_SLOTS, needMods, parseMod, modListing, modPush, modErase,
    SONG_INFO, SONG_WRITE, SONG_CRC, CAT_WRITE, CAT_COMMIT, REGION_READ, SONG_MAX, CRC_MAX, READ_MAX,
    needSongs, songInfo, songWrite, songCrc, catWrite, catCommit, regionRead, JAM_COMMIT, jamCommit,
    STORE_READ, STORE_WRITE, STORE_BLOCKS, needStore, storeRead, storeWrite,
    STATS, STATS_FIELDS, STATS_CPU, STATS_PHASE, stats,
  };
  if (typeof module === "object" && module.exports) module.exports = SPRL;
  else root.SPRL = SPRL;
})(typeof globalThis !== "undefined" ? globalThis : this);
