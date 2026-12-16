// SPDX-License-Identifier: Apache-2.0
// Runs the mirrored solderless JS (unmodified) under node and prints its output as JSON so
// test_te_flash.py can compare byte-for-byte. Browser globals are stubbed; serialWrite,
// readUntilZero and sleep are replaced by a fake bootloader that mirrors te_flash.FakePort.
// stdin: {"js_dir", "crc": [hex], "cobs": [hex], "decode": [hex], "packets": [[cmd, hex, seq]],
//         "flashes": [{"fw": path, "state": [ints]}]}
const fs = require('fs'), vm = require('vm'), path = require('path');
const req = JSON.parse(fs.readFileSync(0, 'utf8'));

const el = new Proxy({}, { get: (t, k) => (k in t ? t[k] : (k === 'style' ? (t[k] = {}) :
  (k === 'classList' ? { toggle() {} } : (typeof k === 'string' && /^[a-z]/.test(k) && !['textContent', 'innerHTML', 'value'].includes(k) ? () => el : ''))))});
const ctx = vm.createContext({
  document: { getElementById: () => el, querySelectorAll: () => [], createElement: () => el },
  navigator: { serial: { addEventListener() {} } },
  console, Uint8Array, Promise, setTimeout, Date, Math, Array,
});
for (const f of ['protocol.js', 'firmware.js'])
  vm.runInContext(fs.readFileSync(path.join(req.js_dir, f), 'utf8'), ctx, { filename: f });

const hex = b => Buffer.from(b).toString('hex');
const unhex = h => new Uint8Array(Buffer.from(h, 'hex'));

vm.runInContext(`
  var __writes = [], __sleeps = [], __rx = [], __state = null;
  serialWrite = async d => {
    __writes.push(new Uint8Array(d));
    const r = parseResponse(d);
    if (!r) return;
    if (r.cmd === 0x51) __state = new Uint8Array([0, 0, 1, 0, 0]);
    if (r.cmd === 0x52) __rx.push(buildPacket(0x53, __state, r.seq));
    if (r.cmd === 0x46) __rx.push(buildPacket(0x47, new Uint8Array(), r.seq));
    // the real bootloader answers H with 0 here (Adafruit measurement), not a chunk count
    if (r.cmd === 0x48) __rx.push(buildPacket(0x49, le32(0), r.seq));
  };
  readUntilZero = async () => __rx.shift() || null;
  sleep = async ms => { __sleeps.push(ms); deviceEnumerated = true; };
`, ctx);

(async () => {
  const out = {
    crc: req.crc.map(h => ctx.crc8(unhex(h))),
    cobs: req.cobs.map(h => hex(ctx.cobsEncode(unhex(h)))),
    decode: req.decode.map(h => hex(ctx.cobsDecode(unhex(h)))),
    packets: req.packets.map(([c, p, s]) => hex(ctx.buildPacket(c, unhex(p), s))),
    flashes: [],
  };
  for (const f of req.flashes) {
    vm.runInContext('__writes = []; __sleeps = []; __rx = [];', ctx);
    ctx.__state = new Uint8Array(f.state);
    const ok = await ctx.flashFirmware(new Uint8Array(fs.readFileSync(f.fw)));
    out.flashes.push({ ok, writes: ctx.__writes.map(hex), sleeps: ctx.__sleeps });
  }
  process.stdout.write(JSON.stringify(out));
})();
