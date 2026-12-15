// SPDX-License-Identifier: Apache-2.0
// Tests for tools/web/sprl.js. Node built-ins only; no hardware, no browser.
//   node tools/web/test/run.mjs
// (a) COBS / crc32 / .sprl header checks vs fixtures packed by tools/sprl_pack.py
// (b) end to end against the installer's REAL C core (apps/installer/tests/host.c, fake eMMC)
// (c) stray frames / AT probe injection (as tools/tests/test_sprl_install.py)
// (d) request bytes + timeouts == tools/sprl_install.py
// Needs: cc (for the harness), python (the workspace .venv, else python3), and a built
// build/midi (or build/template) zephyr.bin beside the repo. Missing any of them = FAIL.
import { createRequire } from "node:module";
import { spawn, execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";

const require = createRequire(import.meta.url);
const S = require("../sprl.js");

const HERE = path.dirname(fileURLToPath(import.meta.url));
const REPO = path.resolve(HERE, "../../..");
const TOOLS = path.join(REPO, "tools");
const WS = path.dirname(REPO); // workspace root: build/, .venv
const PY = fs.existsSync(path.join(WS, ".venv/bin/python")) ? path.join(WS, ".venv/bin/python") : "python3";
const TMP = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-web-"));
const CAP = 7733248; // host.c default capacity = measured SEC_COUNT (CONTRACTS §4)

const tests = [];
const test = (name, fn) => tests.push([name, fn]);
const py = (code, ...args) =>
  execFileSync(PY, ["-c", `import sys; sys.path.insert(0, ${JSON.stringify(TOOLS)})\n${code}`, ...args],
    { encoding: "utf8", maxBuffer: 64 << 20 });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// ---- fixtures ---------------------------------------------------------------------------------
const bin = ["midi", "template"].map((a) => path.join(WS, "build", a, "zephyr", "zephyr.bin")).find((p) => fs.existsSync(p));
if (!bin) throw new Error(`no build/midi or build/template zephyr.bin under ${WS}/build`);
const MIDI = path.join(TMP, "midi.sprl");
execFileSync(PY, [path.join(TOOLS, "sprl_pack.py"), "pack", bin, "-o", MIDI, "--name", "midi", "--version", "0.1", "--icon", "0x0f"]);
const midi = new Uint8Array(fs.readFileSync(MIDI));
const HOST = execFileSync("sh", [path.join(REPO, "apps/installer/tests/run.sh"), "--host", TMP], { encoding: "utf8" }).trim();

const recrc = (b) => { new DataView(b.buffer).setUint32(252, S.crc32(b.subarray(0, 252)), true); return b; };

/** The C harness behind the same transport interface sprl.js uses for Web Serial. */
function harness(state) {
  const p = spawn(HOST, [state], { stdio: ["pipe", "pipe", "pipe"] });
  const q = [], waiters = [];
  let ended = false, err = "";
  const wake = () => { while (waiters.length) waiters.shift()(); };
  p.stdout.on("data", (d) => { q.push(new Uint8Array(d)); wake(); });
  p.stdout.on("end", () => { ended = true; wake(); });
  p.stderr.on("data", (d) => { err += d; });
  p.stdin.on("error", () => {}); // EPIPE after BOOT/EXIT/kill: the read side reports the close
  const exited = new Promise((r) => p.on("exit", r));
  return {
    proc: p, exited, stderr: () => err,
    transport: {
      write: (b) => new Promise((r) => (p.stdin.writable ? p.stdin.write(b, () => r()) : r())),
      async read(ms) {
        if (!q.length && !ended) {
          let t;
          await new Promise((r) => { waiters.push(r); t = setTimeout(r, ms); });
          clearTimeout(t);
        }
        if (q.length) return q.shift();
        return ended ? null : new Uint8Array(0);
      },
    },
  };
}

async function session(state) {
  const h = harness(state);
  h.link = new S.Link(h.transport);
  await h.link.resync();
  return h;
}

// ---- (a) units vs sprl_pack.py ----------------------------------------------------------------
test("a: crc32 = zlib.crc32", () => {
  assert.equal(S.crc32(new TextEncoder().encode("123456789")), 0xCBF43926);
  assert.equal(S.crc32(midi), Number(py("import zlib; print(zlib.crc32(open(sys.argv[1],'rb').read()))", MIDI)));
});

test("a: COBS roundtrip + known vectors (test_sprl_install.py Cobs)", () => {
  const rnd = new Uint8Array(9000).map(() => Math.random() * 256);
  const cases = [[], [0], [0, 0], [0x11, 0x22, 0, 0x33], Array(3).fill([...Array(255).keys()].slice(1)).flat(),
    Array(254).fill(0), Array(254).fill(1), [...Array(253).fill(1), 0], [...rnd]];
  for (const c of cases) {
    const d = Uint8Array.from(c), e = S.cobsEncode(d);
    assert.ok(!e.includes(0));
    assert.deepEqual(S.cobsDecode(e), d);
  }
  assert.deepEqual(S.cobsEncode(Uint8Array.from([0x11, 0x22, 0, 0x33])), Uint8Array.from([3, 0x11, 0x22, 2, 0x33]));
  for (const bad of [[3, 1, 0], [5, 1, 2]]) assert.throws(() => S.cobsDecode(Uint8Array.from(bad)), S.InstallError);
  const pyEnc = py("import sprl_install as si; print(si.cobs_encode(bytes.fromhex(sys.argv[1])).hex())", S.hex(rnd)).trim();
  assert.equal(S.hex(S.cobsEncode(rnd)), pyEnc);
});

test("a: parseSprl == sprl_pack.parse on the packed fixture", async () => {
  const js = await S.parseSprl(midi);
  const pyh = JSON.parse(py("import json, sprl_pack; print(json.dumps(sprl_pack.parse(open(sys.argv[1],'rb').read())))", MIDI));
  assert.deepEqual(js, pyh);
  assert.equal(js.load_addr, 0x30000);
});

test("a: parseSprl rejects what sprl_pack.parse rejects", async () => {
  const m = (f) => { const b = Uint8Array.from(midi); f(b, new DataView(b.buffer)); return b; };
  const cases = [
    [midi.slice(0, 100), /shorter than/],
    [m((b) => { b[0] ^= 1; }), /bad magic/],
    [m((b) => { b[252] ^= 1; }), /crc32 mismatch/],
    [recrc(m((b, d) => d.setUint16(8, 2, true))), /^abi 2/],
    [recrc(m((b, d) => d.setUint16(10, 255, true))), /header size 255/],
    [recrc(m((b, d) => d.setUint32(16, 0x20000, true))), /load_addr 0x20000/],
    [recrc(m((b, d) => d.setUint32(12, 1, true))), /flags\/reserved/],
    [recrc(m((b) => { b[200] = 1; })), /flags\/reserved/],
    [S.concat(midi, [0]), /image bytes, file has/],
    [m((b) => { b[b.length - 1] ^= 1; }), /sha256/],
  ];
  // bad initial SP with a consistent sha256 + crc32: only check_vectors catches it
  const sp = m((b, d) => d.setUint32(256, 0x10000000, true));
  sp.set(new Uint8Array(await crypto.subtle.digest("SHA-256", sp.subarray(256))), 24);
  cases.push([recrc(sp), /initial SP/]);
  // D-025: image byte changed after sealing, sha256 + header crc consistent: only the app tag catches it
  const tg = m((b) => { b[256 + 2000] ^= 1; });
  tg.set(new Uint8Array(await crypto.subtle.digest("SHA-256", tg.subarray(256))), 24);
  cases.push([recrc(tg), /not sealed/]);
  const nt = m((b) => { b.fill(0, 256 + 0x100, 256 + 0x110); }); // no tag at all
  nt.set(new Uint8Array(await crypto.subtle.digest("SHA-256", nt.subarray(256))), 24);
  cases.push([recrc(nt), /no sp-1ral app tag/]);
  const files = cases.map(([b], i) => { const f = path.join(TMP, `bad${i}.sprl`); fs.writeFileSync(f, b); return f; });
  const pyOk = JSON.parse(py(`import json, sprl_pack
r = []
for f in sys.argv[1:]:
    try: sprl_pack.parse(open(f,'rb').read()); r.append(True)
    except sprl_pack.SprlError: r.append(False)
print(json.dumps(r))`, ...files));
  for (const [i, [b, re]] of cases.entries()) {
    await assert.rejects(S.parseSprl(b), (e) => e instanceof S.SprlError && re.test(e.message), `case ${i}`);
    assert.equal(pyOk[i], false, `python accepted case ${i}`);
  }
});

// ---- (b) end to end vs the real C core ---------------------------------------------------------
test("b: INFO -> push slot 3 -> LIST -> BOOT 3 -> ERASE 3 -> LIST (real installer core)", async () => {
  const state = path.join(TMP, "card-e2e.img");
  let h = await session(state);
  const inf = await S.info(h.link);
  assert.deepEqual(inf, { abi: 1, proto: 1, capacity_blocks: CAP, lib_start: CAP - 131072, slots: 32, max_data: 4096, version: "0.1.0" });
  const seen = [];
  await S.push(h.link, midi, 3, (d, t) => seen.push([d, t]));
  assert.ok(seen.length > 2 && seen.every(([d], i) => i === 0 || d >= seen[i - 1][0]));
  assert.deepEqual(seen.at(-1), [midi.length, midi.length]);
  let ls = await S.listing(h.link);
  const hdr = await S.parseSprl(midi);
  assert.equal(ls[3].name, "midi");
  assert.equal(ls[3].version, "0.1");
  assert.equal(ls[3].size, hdr.size);
  assert.equal(ls[3].sha256, hdr.sha256);
  assert.equal(ls[3].led_icon, 0x0f);
  assert.deepEqual(ls.map((e, i) => (i === 3 ? null : e)), Array(32).fill(null));
  await S.boot(h.link, 3);
  await h.exited;
  assert.match(h.stderr(), /GPREGRET2=0x83/);
  assert.equal(await h.transport.read(100), null); // reboot = port gone

  h = await session(state); // "after the reboot": same card
  ls = await S.listing(h.link);
  assert.equal(ls[3].name, "midi");
  await S.erase(h.link, 3);
  ls = await S.listing(h.link);
  assert.equal(ls[3], null);
  await assert.rejects(S.boot(h.link, 3), (e) => e.status === 9 && /slot is empty/.test(e.message));
  await S.exit(h.link);
  await h.exited;
  assert.match(h.stderr(), /GPREGRET2=0x5A/);
});

test("b: disconnect mid-push leaves the slot invalid until a re-push", async () => {
  const state = path.join(TMP, "card-cut.img");
  let h = await session(state);
  await S.push(h.link, midi, 5);
  assert.equal((await S.listing(h.link))[5].name, "midi");
  let calls = 0;
  await assert.rejects(S.push(h.link, midi, 5, () => { if (++calls === 2) h.proc.kill(); }),
    (e) => e.wrote === true && /closed/.test(e.message));
  await h.exited;
  h = await session(state);
  assert.equal((await S.listing(h.link))[5], null);
  await S.push(h.link, midi, 5);
  assert.equal((await S.listing(h.link))[5].name, "midi");
  h.proc.kill();
});

test("b: bad .sprl refused before any byte is sent", async () => {
  const sent = [];
  const link = new S.Link({ write: async (b) => sent.push(b), read: async () => new Uint8Array(0) });
  const bad = Uint8Array.from(midi); bad[bad.length - 1] ^= 1;
  await assert.rejects(S.push(link, bad, 3), /sha256/);
  assert.equal(sent.length, 0);
});

// ---- (c) stray frames ----------------------------------------------------------------------------
test("c: half WRITE frame + AT probe before the session, junk frames mid-session (R2-02)", async () => {
  const h = harness(path.join(TMP, "card-stray.img"));
  const link = new S.Link(h.transport);
  const half = S.encodeRequest(S.WRITE, 77, S.concat(S.slotArg(3, 512), new Uint8Array(4096))).slice(0, 2000);
  await h.transport.write(half);
  await h.transport.write(new TextEncoder().encode("AT\r"));
  await link.resync();
  assert.equal((await S.info(link)).capacity_blocks, CAP);
  await h.transport.write(new TextEncoder().encode("AT\r\0ATE0\r\0")); // answered with seq 0
  await S.push(link, midi, 3);
  assert.equal((await S.listing(link))[3].size, midi.length - 256);
  assert.equal((await S.info(link)).slots, 32);
  h.proc.kill();
});

test("c: Link drops corrupt / stale / seq-0 / wrong-cmd / junk frames (test_link_drops_bad_crc_and_unmatched)", async () => {
  const ans = (cmd, seq, x = 0, st = 0) => {
    const r = Uint8Array.from([cmd | 0x80, st, seq & 0xFF, seq >> 8]);
    const c = new Uint8Array(4); new DataView(c.buffer).setUint32(0, (S.crc32(r) ^ x) >>> 0, true);
    return S.concat(S.cobsEncode(S.concat(r, c)), [0]);
  };
  const canned = (q) => new S.Link({ write: async () => {}, read: async () => (q.length ? q.pop() : (await sleep(5), new Uint8Array(0))) });
  const enc = (s) => new TextEncoder().encode(s);
  for (const reply of [ans(1, 1, 1), ans(1, 7), ans(0, 0, 0, 1), ans(2, 1), Uint8Array.from([3, 1, 0]), enc("AT\r\0")]) {
    await assert.rejects(canned([reply]).call(S.INFO, undefined, 200), /no response.*1 stale\/corrupt/);
  }
  const link = canned([ans(1, 1), S.concat(enc("AT\r\0"), ans(0, 0, 0, 1), ans(1, 9), ans(1, 1, 1))]);
  assert.deepEqual(await link.call(S.INFO, undefined, 1000), new Uint8Array(0));
  const l2 = canned([]);
  l2.seq = 0xFFFF; // wraps past 0 (the device's "unknown")
  await assert.rejects(l2.call(S.INFO, undefined, 50), /no response/);
  assert.equal(l2.seq, 1);
});

// ---- (d) byte-for-byte vs sprl_install.py --------------------------------------------------------
test("d: STATUS table == sprl_install.py STATUS (R3-02: 10 no valid app tag)", () => {
  const want = JSON.parse(py("import json, sprl_install as si; print(json.dumps(si.STATUS))"));
  assert.deepEqual(Object.fromEntries(Object.entries(S.STATUS).map(([k, v]) => [String(k), v])), want);
  assert.equal(S.STATUS[10], "no valid app tag");
});

test("d: request bytes and timeouts == sprl_install.py", async () => {
  // Both sides: a Link whose peer echoes an OK answer to each request; record what was sent.
  const pyOut = JSON.parse(py(`import json, struct, zlib, sprl_install as si
out, last = bytearray(), [b""]
def w(b): out.extend(b); last[0] = b
def r():
    b, last[0] = last[0], b""
    if len(b) < 2: return b""
    d = si.cobs_decode(b[:-1]); p = struct.pack("<BBH", d[0] | 0x80, 0, struct.unpack_from("<H", d, 2)[0])
    return si.cobs_encode(p + struct.pack("<I", zlib.crc32(p))) + b"\\0"
link = si.Link(w, r)
blob = open(sys.argv[1], "rb").read()
link.resync(); link.call(si.INFO); link.call(si.LIST); si.push(link, blob, 3)
link.call(si.ERASE, struct.pack("<B3x", 3)); link.call(si.BOOT, struct.pack("<B3x", 31)); link.call(si.EXIT)
link.seq = 0xFFFE; link.call(si.INFO); link.call(si.INFO)
t = {c: si.timeout_for(c) for c in range(1, 8)}; t["commit"] = si.timeout_for(si.COMMIT, len(blob))
print(json.dumps({"bytes": out.hex(), "t": t}))`, MIDI));
  const sent = [];
  let last = new Uint8Array(0);
  const link = new S.Link({
    write: async (b) => { sent.push(b); last = b; },
    async read() {
      const b = last; last = new Uint8Array(0);
      if (b.length < 2) return new Uint8Array(0);
      const d = S.cobsDecode(b.subarray(0, -1));
      const p = Uint8Array.from([d[0] | 0x80, 0, d[2], d[3]]);
      const c = new Uint8Array(4); new DataView(c.buffer).setUint32(0, S.crc32(p), true);
      return S.concat(S.cobsEncode(S.concat(p, c)), [0]);
    },
  });
  await link.resync(); await link.call(S.INFO); await link.call(S.LIST); await S.push(link, midi, 3);
  await S.erase(link, 3); await S.boot(link, 31); await S.exit(link);
  link.seq = 0xFFFE; await link.call(S.INFO); await link.call(S.INFO);
  assert.equal(S.hex(S.concat(...sent)), pyOut.bytes);
  const ms = (s) => Math.round(s * 1000); // python seconds (floats) -> ms
  for (let c = 1; c <= 7; c++) assert.equal(S.timeoutFor(c), ms(pyOut.t[c]), `timeout cmd ${c}`);
  assert.equal(S.timeoutFor(S.COMMIT, midi.length), ms(pyOut.t.commit));
});

// ---- (e) preview page logic (tools/web/preview/preview.js) ---------------------------------------
const PV = require("../preview/preview.js");
test("preview key map", () => {
  assert.deepEqual(PV.keyInput("1", true), { key: "track_1", down: true });
  assert.deepEqual(PV.keyInput(" ", false), { key: "play", down: false });
  assert.deepEqual(PV.keyInput("f", true), { key: "fn", down: true });
  assert.equal(PV.keyInput("1", true, true), null); // auto-repeat sends nothing
  assert.equal(PV.keyInput("x", true), null);
  for (const k of Object.values(PV.KEYMAP)) assert.ok(PV.KEYS.includes(k), k); // only §7 key names
  assert.deepEqual(PV.faderInput(2, "0.5"), { fader: 2, v: 0.5 });
  assert.deepEqual(PV.faderInput(1, 7), { fader: 1, v: 1 });
});
test("preview LED frame diff", () => {
  const s = {};
  assert.deepEqual(PV.applyLine(s, { t: 0, led: "play_1", pulse: 2048, period: 16384 }), ["play_1"]);
  assert.equal(s.play_1, 0.125);
  assert.deepEqual(PV.applyLine(s, { t: 5, led: "play_1", pulse: 2048, period: 16384 }), []); // repeat
  assert.deepEqual(PV.applyLine(s, { t: 9, led: "play_1", pulse: 0, period: 16384 }), ["play_1"]);
  assert.deepEqual(PV.applyLine(s, { t: 9, led: "bogus", pulse: 1, period: 1 }), []);
  assert.deepEqual(PV.applyLine(s, { t: 9, input: 2, v: 1 }), []);
  assert.ok(PV.ledOpacity(0) < PV.ledOpacity(0.01) && PV.ledOpacity(1) === 1);
});

// ---- (f) mod editors (tools/web/editors/editors.mjs): golden exports, refusals --------------------
const ED = await import("../editors/editors.mjs");
const GOLD = path.join(HERE, "editors");
const gold = (f) => fs.readFileSync(path.join(GOLD, f), "utf8");
const fixture = (f) => JSON.parse(gold(f));
const throwsWith = (fn, re) => assert.throws(fn, (e) => re.test(e.message), String(re));
test("editors: golden exports (leds.lua, inputs.lua, manifest.json)", () => {
  assert.equal(ED.ledExport(fixture("led-design.json")), gold("leds.lua"));
  assert.equal(ED.inputExport(fixture("input-map.json")), gold("inputs.lua"));
  assert.equal(ED.manifestExport(fixture("manifest-draft.json")), gold("manifest.json"));
  // the CLI the tutorial uses prints the same bytes
  const cli = execFileSync("node", [path.join(HERE, "../editors/export.mjs"), "led", path.join(GOLD, "led-design.json")], { encoding: "utf8" });
  assert.equal(cli, gold("leds.lua"));
  // sprl mod pack accepts the exported manifest (python is the authority on §9)
  py(`import json, sprl_mod; sprl_mod._check_manifest(json.load(open(sys.argv[1])))`, path.join(GOLD, "manifest.json"));
});
test("editors: LED design limits and playback", () => {
  const d = fixture("led-design.json");
  assert.deepEqual([0, 199, 200, 599, 600, 999, 1000].map((t) => ED.ledFrameAt(d, t)), [0, 0, 1, 2, 3, 3, 0]);
  assert.equal(ED.ledFrameAt({ ...d, loop: false }, 1000), -1);
  throwsWith(() => ED.ledExport({ loop: true, frames: [] }), /frames: want 1\.\.128/);
  throwsWith(() => ED.ledExport({ loop: true, frames: [{ ms: 5, duty: [0, 0, 0, 0, 0, 0, 0, 0] }] }), /ms must be/);
  throwsWith(() => ED.ledExport({ loop: true, frames: [{ ms: 15, duty: [0, 0, 0, 0, 0, 0, 0, 0] }] }), /steps of 10/);
  // compact frames: one 10-byte string per frame (ms/10 big-endian, duty x 100)
  assert.match(ED.ledExport({ loop: false, frames: [{ ms: 60000, duty: [1, 0.5, 0.01, 0, 0, 0, 0, 0.25] }] }),
    /n = 1, frames = table\.concat\{\n  "\\x17\\x70\\x64\\x32\\x01\\x00\\x00\\x00\\x00\\x19",\n\}\}/);
  assert.match(gold("leds.lua"), /function A\.play\(\)\n  A\.stop\(\)/); // a restart never leaks a timer
  throwsWith(() => ED.ledExport({ loop: true, frames: [{ ms: 10, duty: [2, 0, 0, 0, 0, 0, 0, 0] }] }), /duty must be/);
  throwsWith(() => ED.ledExport({ loop: true, frames: [{ ms: 10, duty: [0] }] }), /duty must be/);
  const big = { loop: true, frames: Array.from({ length: 128 }, () => ({ ms: 60000, duty: Array(8).fill(0.99) })) };
  assert.ok(ED.ledExport(big).length < 32768 - 96 - 2048, "128 frames leave room for main.lua in a mod");
});
test("editors: input map refuses the safety kit's gestures", () => {
  const k = (keys, on = "press", ms) => ({ keys: [{ keys, on, ms, action: "a" }], faders: [] });
  throwsWith(() => ED.inputExport(k(["track_1", "track_4"])), /Track 1 \+ Track 4 is the safety kit's exit/);
  throwsWith(() => ED.inputExport(k(["track_4", "track_2", "track_1"], "long", 500)), /exit gesture/);
  throwsWith(() => ED.inputExport(k(["fn"], "long", 3000)), /Function held 3 s powers off; .* at most 2500 ms/);
  throwsWith(() => ED.inputExport(k(["fn"], "long", 2501)), /at most 2500 ms/);
  assert.equal(ED.FN_LONG_MAX, ED.FN_HOLD_MS - ED.FN_MARGIN_MS);
  assert.match(ED.inputExport(k(["fn"], "long", 2500)), /ms = 2500/);
  throwsWith(() => ED.inputExport(k(["fn", "play"], "long", 5000)), /powers off/);
  throwsWith(() => ED.inputExport(k(["play", "track_2"])), /one resistor ladder/);
  assert.match(ED.inputExport(k(["play", "fn"])), /"play", "fn"/); // Function is a GPIO, not on the ladder
  for (const bad of [["go"], 5, null, "end", "function", "a-b", "x".repeat(33)])
    throwsWith(() => ED.inputExport({ keys: [{ keys: ["play"], on: "press", action: bad }], faders: [] }), /Lua name/);
  throwsWith(() => ED.inputExport({ keys: [], faders: [{ fader: 1, lo: 0, hi: 1, action: ["x"] }] }), /Lua name/);
  const many = (n) => ({ keys: Array.from({ length: n }, () => ({ keys: ["play"], on: "press", action: "a" })), faders: [] });
  ED.inputExport(many(ED.MAPS_MAX));
  throwsWith(() => ED.inputExport(many(ED.MAPS_MAX + 1)), /at most 16 mappings/);
  assert.deepEqual(ED.inputWarnings({ keys: [{ keys: ["track_1"], on: "press" }, { keys: ["track_4"], on: "long" },
    { keys: ["track_1", "track_2"], on: "press" }, { keys: ["track_2"], on: "press" }] }).map((w) => w.slice(0, 13)),
  ["key mapping 1", "key mapping 2"]);
  assert.match(ED.inputExport(k(["play"])), /local poll = false/); // no long/fader: no timer
  assert.match(gold("inputs.lua"), /local poll = true/);
  assert.match(gold("inputs.lua"), /if bound then return end/); // a second call adds no poller
  assert.match(ED.inputExport(k(["fn"], "long", 2000)), /ms = 2000, action = "a", "fn"/);
  assert.match(ED.inputExport(k(["track_1"])), /"track_1"/);
  throwsWith(() => ED.inputExport(k(["rwd"])), /keys must be/); // input.on has no rwd/fwd/vol
  throwsWith(() => ED.inputExport(k(["track_2", "track_3"], "release")), /single key/);
  throwsWith(() => ED.inputExport({ keys: [{ keys: ["play"], on: "press", action: "os.exit" }], faders: [] }), /Lua name/);
  throwsWith(() => ED.inputExport({ keys: [], faders: [{ fader: 5, lo: 0.6, hi: 0.2, action: "x" }] }), /fader must be 1\.\.4\n.*lo <= hi/);
  assert.deepEqual(ED.inputPerms({ keys: [], faders: [] }), ["input"]);
});
test("editors: manifest checks match CONTRACTS §9", () => {
  const m = fixture("manifest-draft.json");
  assert.deepEqual(ED.manifestCheck(m), []);
  for (const [bad, re] of [
    [{ ...m, name: "x".repeat(32) }, /name: 1\.\.31/], [{ ...m, name: "é".repeat(16) }, /name/], // 32 bytes
    [{ ...m, name: "" }, /name/], [{ ...m, version: "1".repeat(16) }, /version/], [{ ...m, author: "a\0b" }, /author/],
    [{ ...m, api: 2 }, /api must be 1/], [{ ...m, icon: 256 }, /icon/], [{ ...m, icon: 1.5 }, /icon/],
    [{ ...m, permissions: ["led", "led"] }, /permissions/], [{ ...m, permissions: ["net"] }, /permissions/],
    [{ ...m, extra: 1 }, /keys must be exactly/], [{ ...m, name: "a\ud800" }, /broken characters/],
    [{ ...m, author: "\udc00x" }, /author/]]) {
    throwsWith(() => ED.manifestExport(bad), re);
  }
  assert.deepEqual(ED.iconBits(0b10000001), [true, false, false, false, false, false, false, true]);
  assert.equal(ED.iconValue(ED.iconBits(241)), 241);
  assert.deepEqual(ED.manifestCheck({ ...m, name: "\u{1F600}x" }), []); // a valid pair is fine
});

// ---- run -------------------------------------------------------------------------------------------
let fail = 0;
for (const [name, fn] of tests) {
  try {
    await fn();
    console.log(`ok   ${name}`);
  } catch (e) {
    fail++;
    console.log(`FAIL ${name}\n${e.stack}`);
  }
}
fs.rmSync(TMP, { recursive: true, force: true });
console.log(`${tests.length - fail}/${tests.length} passed (fixture ${path.relative(WS, bin)}; harness = real apps/installer core)`);
process.exit(fail ? 1 : 0);
