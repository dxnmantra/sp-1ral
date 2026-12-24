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
  // Image byte changed after sealing, sha256 + header crc consistent: only the app tag catches it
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
  assert.deepEqual(inf, { abi: 1, proto: 9, capacity_blocks: CAP, lib_start: CAP - 131072, slots: 64, mod_slots: 15, max_data: 4096, version: "0.10.0" });
  // STATUS: host.c's fixed device (slot 0 after a soft reset, lstate with 7 swaps)
  assert.deepEqual(await S.status(h.link), { boot_reason: 4, image_slot: 0, selected_slot: 0, swap_count: 7, lstate_valid: true, handoff_valid: true });
  // STATS: host.c has no timing hook, so every counter is 0 (proto 7: + the CPU counters,
  // proto 8: + the phase counters)
  assert.equal(h.link.window, 2);
  assert.deepEqual(await S.stats(h.link, true), Object.fromEntries(S.STATS_FIELDS.concat(S.STATS_CPU, S.STATS_PHASE).map((k) => [k, 0])));
  // JAM_COMMIT (proto 9): this card has no catalog, so no jam pool: the guard refuses
  await assert.rejects(S.jamCommit(h.link, 1, new Uint8Array(512)), (e) => e.status === 4);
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
  assert.deepEqual(ls.map((e, i) => (i === 3 ? null : e)), Array(64).fill(null));
  await S.boot(h.link, 3);
  await h.exited;
  assert.match(h.stderr(), /GPREGRET2=0x83/);
  // CONTRACTS §2a: two BOOT_SLOT ranges, as sprl/abi.h and sprl_install.py
  assert.deepEqual([0, 31, 32, 63].map(S.bootSlotCode), [0x80, 0x9F, 0xD0, 0xEF]);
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

// ---- (b) mod slots (proto 3) vs the real C core ---------------------------------------------------
const MODS = Object.fromEntries(["blink", "button-piano"].map((n) => {
  const out = path.join(TMP, `${n}.sprlmod`);
  execFileSync(PY, [path.join(TOOLS, "sprl_mod.py"), "pack", path.join(REPO, "mods", "examples", n), "-o", out]);
  return [n, new Uint8Array(fs.readFileSync(out))];
}));

test("b: mods: parseMod == sprl_mod.py check; MOD_LIST -> push -> list -> erase (real installer core)", async () => {
  const want = JSON.parse(py("import json, sprl_mod; i = sprl_mod.check(open(sys.argv[1],'rb').read()); print(json.dumps([i['manifest'], i['sha256']]))",
    path.join(TMP, "blink.sprlmod")));
  const h0 = await S.parseMod(MODS.blink);
  assert.deepEqual(h0.manifest, want[0]);
  assert.equal(h0.sha256, want[1]);
  assert.deepEqual(h0.permissions, ["led"]);
  const state = path.join(TMP, "card-mods.img");
  const h = await session(state);
  S.needMods(await S.info(h.link));
  assert.deepEqual(await S.modListing(h.link), Array(15).fill(null));
  const seen = [];
  await S.modPush(h.link, MODS["button-piano"], 14, (d, t) => seen.push([d, t]));
  assert.deepEqual(seen.at(-1), [MODS["button-piano"].length, MODS["button-piano"].length]);
  await S.modPush(h.link, MODS.blink, 0);
  let ls = await S.modListing(h.link);
  assert.equal(ls[0].name, "blink");
  assert.equal(ls[0].size, MODS.blink.length);
  assert.equal(ls[0].sha256, want[1]);
  assert.deepEqual(ls[0].permissions, ["led"]);
  assert.equal(ls[14].name, "button-piano");
  assert.deepEqual(ls.slice(1, 14), Array(13).fill(null));
  assert.deepEqual(await S.listing(h.link), Array(64).fill(null)); // the image library is untouched
  // the same listing as the python tool sees on the same card
  h.proc.kill();
  await h.exited;
  const pyLs = JSON.parse(py(`import json, sprl_install as si
link, close = si.open_sim(sys.argv[1]); print(json.dumps(si.mod_listing(link))); close()`, state));
  const h2 = await session(state);
  ls = await S.modListing(h2.link);
  for (const s of [0, 14]) {
    for (const k of ["name", "size", "sha256", "icon", "permissions"]) assert.deepEqual(ls[s][k], pyLs[s][k], `slot ${s} ${k}`);
  }
  await S.modErase(h2.link, 0);
  assert.equal((await S.modListing(h2.link))[0], null);
  await assert.rejects(S.modErase(h2.link, 15), /mod slot must be 0..14/);
  h2.proc.kill();
});

test("b: mods: a bad .sprlmod is refused before any byte is sent; an old installer says update", async () => {
  const sent = [];
  const link = new S.Link({ write: async (b) => sent.push(b), read: async () => new Uint8Array(0) });
  const bad = Uint8Array.from(MODS.blink); bad[bad.length - 1] ^= 1;
  await assert.rejects(S.modPush(link, bad, 3), /body crc32 mismatch/);
  const name = Uint8Array.from(MODS.blink); name[87] = 0x41; // name byte 31
  new DataView(name.buffer).setUint32(92, S.crc32(name.subarray(0, 92)), true);
  await assert.rejects(S.parseMod(name), /NUL-terminated/);
  await assert.rejects(S.parseMod(MODS.blink.subarray(0, 50)), /shorter than the header/);
  assert.equal(sent.length, 0);
  assert.throws(() => S.needMods({ proto: 2, version: "0.3.0" }), /installer 0\.3\.0 has no mod slots; update the installer/);
  assert.equal(py(`import sprl_install as si
try:
    si.need_mods(type("L", (), {"call": lambda self, c, p=b"": __import__("struct").pack("<HHIIBBH16s", 1, 2, 1, 1, 64, 0, 4096, b"0.3.0")})())
except si.InstallError as e: print(e)`).trim(), "installer 0.3.0 has no mod slots; update the installer (0.4.0 or later)");
});

test("device: mod slot rows and where send to device puts a mod", async () => {
  const ST = await import("../device/studio.mjs");
  const e = (name) => ({ name, size: 1234, permissions: ["led", "store"] });
  const mods = Array(15).fill(null);
  mods[0] = e("blink"); mods[2] = e("piano");
  const rows = ST.modRows(mods);
  assert.equal(rows.length, 15);
  assert.deepEqual(rows[0], { n: 0, empty: false, label: "mod 0: blink · 1,234 b · led, store" });
  assert.deepEqual(rows[1], { n: 1, empty: true, label: "mod 1: empty" });
  assert.ok(rows.every((r) => r.label === r.label.toLowerCase()));
  assert.equal(ST.modSlotFor(mods, "piano"), 2); // a new version replaces the old one
  assert.equal(ST.modSlotFor(mods, "organ"), 1); // else the lowest empty slot
  assert.equal(ST.modSlotFor(Array(15).fill(e("x")), "organ"), -1);
});

// ---- (c) stray frames ----------------------------------------------------------------------------
test("c: half WRITE frame + AT probe before the session, junk frames mid-session", async () => {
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
  assert.equal((await S.info(link)).slots, 64);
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

test("c: proto 7 window: two writes in flight, answers in order, a failure throws from the next request", async () => {
  const ans = (cmd, seq, st = 0) => {
    const r = Uint8Array.from([cmd | 0x80, st, seq & 0xFF, seq >> 8]);
    const c = new Uint8Array(4); new DataView(c.buffer).setUint32(0, S.crc32(r), true);
    return S.concat(S.cobsEncode(S.concat(r, c)), [0]);
  };
  const dev = (failSeq) => {
    const q = [];
    const d = { most: 0, link: null };
    d.link = new S.Link({
      write: async (b) => { const p = S.cobsDecode(b.subarray(0, b.length - 1)); q.push([p[0], p[2] | p[3] << 8]); d.most = Math.max(d.most, q.length); },
      read: async () => { if (!q.length) { await sleep(5); return new Uint8Array(0); } const [c, s] = q.shift(); return ans(c, s, s === failSeq ? 5 : 0); },
    });
    d.link.window = 2;
    return d;
  };
  const blk = new Uint8Array(512);
  let d = dev(-1);
  for (let i = 0; i < 5; i++) await S.songWrite(d.link, 16384 + i, blk);
  assert.equal(d.most, 2);
  assert.equal(d.link.inflight.length, 2);
  await d.link.flush();
  assert.equal(d.link.inflight.length, 0);
  d = dev(2); // the 2nd write fails: thrown by the 4th send (window full), nothing left in flight
  await S.songWrite(d.link, 16384, blk);
  await S.songWrite(d.link, 16385, blk);
  await S.songWrite(d.link, 16386, blk); // reads #1 (ok)
  await assert.rejects(S.songWrite(d.link, 16387, blk), (e) => e.status === 5);
  assert.equal(d.link.inflight.length, 0);
  d = dev(-1);
  d.link.window = 1; // an older installer: one at a time
  for (let i = 0; i < 3; i++) await S.songWrite(d.link, 16384 + i, blk);
  assert.equal(d.most, 1);
});

test("c: proto 8 pads a frame that ends on a full 64-byte USB packet with one more 0x00", async () => {
  for (const proto of [7, 8]) {
    const out = [];
    const link = new S.Link({ write: async (b) => { out.push(b); }, read: async () => new Uint8Array(0) });
    link.proto = proto;
    for (let k = 0; k < 200; k++) await link.post(S.SONG_WRITE, new Uint8Array(k).fill(1));
    const full = out.filter((b) => b.length % 64 === 0);
    if (proto === 7) assert.ok(full.length > 0);
    else {
      assert.equal(full.length, 0);
      const padded = out.filter((b) => b.length > 1 && b[b.length - 1] === 0 && b[b.length - 2] === 0);
      assert.ok(padded.length > 0 && padded.every((b) => b.length % 64 === 1));
    }
  }
});

// ---- (d) byte-for-byte vs sprl_install.py --------------------------------------------------------
test("d: STATUS table == sprl_install.py STATUS (10 = no valid app tag)", () => {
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
t = {c: si.timeout_for(c) for c in range(1, 9)}; t["commit"] = si.timeout_for(si.COMMIT, len(blob))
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
  for (let c = 1; c <= 8; c++) assert.equal(S.timeoutFor(c), ms(pyOut.t[c]), `timeout cmd ${c}`);
  assert.equal(S.STAT, Number(py("import sprl_install as si; print(si.STAT)")));
  assert.equal(S.timeoutFor(S.COMMIT, midi.length), ms(pyOut.t.commit));
  // mod slot commands: ids, timeouts and request bytes == sprl_install.py
  const pyMod = JSON.parse(py(`import json, struct, zlib, sprl_install as si
out, last = bytearray(), [b""]
def w(b): out.extend(b); last[0] = b
def r():
    b, last[0] = last[0], b""
    if len(b) < 2: return b""
    d = si.cobs_decode(b[:-1]); p = struct.pack("<BBH", d[0] | 0x80, 0, struct.unpack_from("<H", d, 2)[0])
    return si.cobs_encode(p + struct.pack("<I", zlib.crc32(p))) + b"\\0"
link = si.Link(w, r)
si.mod_push(link, open(sys.argv[1], "rb").read(), 7); link.call(si.MOD_ERASE, struct.pack("<B3x", 7))
print(json.dumps({"ids": [si.MOD_LIST, si.MOD_WRITE, si.MOD_COMMIT, si.MOD_ERASE], "bytes": out.hex(),
  "t": [si.timeout_for(c) for c in range(9, 13)], "commit": si.timeout_for(si.MOD_COMMIT, 32768)}))`, path.join(TMP, "button-piano.sprlmod")));
  assert.deepEqual([S.MOD_LIST, S.MOD_WRITE, S.MOD_COMMIT, S.MOD_ERASE], pyMod.ids);
  pyMod.t.forEach((t, i) => assert.equal(S.timeoutFor(9 + i), ms(t), `timeout cmd ${9 + i}`));
  assert.equal(S.timeoutFor(S.MOD_COMMIT, 32768), ms(pyMod.commit));
  sent.length = 0;
  link.seq = 0;
  await S.modPush(link, MODS["button-piano"], 7); await S.modErase(link, 7);
  assert.equal(S.hex(S.concat(...sent)), pyMod.bytes);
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
test("preview telemetry points", () => {
  assert.equal(PV.telePoints([]), "");
  assert.equal(PV.telePoints([0, 1, 2, -1]), "0,30.0 5,3.0 10,3.0 15,30.0"); // clamped to 0..1
  const pts = PV.telePoints(Array.from({ length: 60 }, (_, i) => i / 59)).split(" ");
  assert.equal(pts.length, PV.TELE_N); // newest TELE_N only, fits 235 wide
  assert.equal(pts.at(-1), "235,3.0");
});

// ---- (e2) device page studio panels (tools/web/device/studio.mjs) --------------------------------
const ST = await import("../device/studio.mjs");
test("device: status strip USB id -> mode (same ids as the tools)", () => {
  const id = (v, p) => ({ usbVendorId: v, usbProductId: p });
  assert.equal(ST.usbMode(id(0x2367, 0x1701)), "bootloader");
  assert.equal(ST.usbMode(id(S.USB_VID, S.USB_PID)), "installer");
  assert.equal(ST.usbMode(id(0x1209, 0x0005)), "spike / emmcbench");
  assert.equal(ST.usbMode(id(0x1209, 0x726c)), "debug");
  assert.equal(ST.usbMode(id(0x1209, 0x0001)), "midi");
  assert.equal(ST.usbMode(id(0x1209, 0x1234)), null);
  assert.equal(ST.usbMode(undefined), null);
  const dbg = py("import sprl_debug as d, sprl_install as i, te_flash as t; print(d.DEBUG_KIT[1], i.USB_PID, t.USB_PID)").trim();
  assert.equal(dbg, `${0x726c} ${0x5370} ${0x1701}`);
  assert.deepEqual(ST.usbStrip([]), { usb: "none", mode: "--" });
  assert.deepEqual(ST.usbStrip([id(0x1209, 0x9999)]), { usb: "none", mode: "--" });
  assert.deepEqual(ST.usbStrip([id(0x1209, 0x5370), id(0x1209, 0x5370)]), { usb: "connected", mode: "installer" });
  assert.deepEqual(ST.usbStrip([id(0x2367, 0x1701), id(0x1209, 0x0005)]), { usb: "connected", mode: "bootloader + spike / emmcbench" });
});
test("device: launcher slot pages (64 slots, 8 a page)", () => {
  const slots = Array(S.SLOTS).fill(null);
  assert.equal(slots.length, 64);
  slots[0] = { name: "installer", version: "1.0.0" };
  slots[9] = { name: "midi", version: "0.2" };
  let p = ST.slotPage(slots, 0);
  assert.equal(p.pages, 8);
  assert.equal(p.rows.length, 8);
  assert.deepEqual(p.rows[0], { n: 0, empty: false, label: "slot 0: installer 1.0.0" });
  assert.deepEqual(p.rows[1], { n: 1, empty: true, label: "slot 1: empty" });
  p = ST.slotPage(slots, 1);
  assert.deepEqual(p.rows[1], { n: 9, empty: false, label: "slot 9: midi 0.2" });
  assert.equal(ST.slotPage(slots, 99).page, 7); // clamped
  assert.equal(ST.slotPage(slots, -1).page, 0);
  assert.equal(ST.slotPage(slots, 3).rows.at(-1).n, 31);
  assert.equal(ST.slotPage(slots, 7).rows.at(-1).n, 63);
  assert.deepEqual(ST.slotPage([], 0), { page: 0, pages: 1, rows: [] });
});
test("device: health readout (STATUS) == sprl_install.py status; an old installer says update", async () => {
  const answer = (status, payload = new Uint8Array(0)) => {
    const link = new S.Link({
      write: async () => {},
      async read() {
        const p = S.concat(Uint8Array.from([S.STAT | 0x80, status, link.seq & 0xFF, link.seq >> 8]), payload);
        const c = new Uint8Array(4); new DataView(c.buffer).setUint32(0, S.crc32(p), true);
        return S.concat(S.cobsEncode(S.concat(p, c)), [0]);
      },
    });
    return link;
  };
  await assert.rejects(S.status(answer(2)), (e) => e.status === 2 && /unknown command/.test(e.message));
  await assert.rejects(S.status(answer(0, new Uint8Array(17))), /expected 20/);
  assert.deepEqual(ST.healthRows(null), [["health", "update the installer to see this"]]);
  const cases = [[0x2, 0xFFFFFFFF, 3, 9999, 1, 1], [0x10002, 5, 0xFFFFFFFF, 0, 0, 0], [0, 2, 2, 10, 1, 1], [0x110004, 1, 1, 0, 1, 1]];
  for (const c of cases) {
    const b = new Uint8Array(20), d = new DataView(b.buffer);
    c.slice(0, 4).forEach((v, i) => d.setUint32(i * 4, v, true));
    b[16] = c[4]; b[17] = c[5];
    const s = await S.status(answer(0, b));
    const want = JSON.parse(py(`import json, struct, sprl_install as si
s = dict(zip(("boot_reason", "image_slot", "selected_slot", "swap_count", "lstate_valid", "handoff_valid"), json.loads(sys.argv[1])))
s["lstate_valid"], s["handoff_valid"] = bool(s["lstate_valid"]), bool(s["handoff_valid"])
print(json.dumps([[ln[:17].strip(), ln[17:].lower()] for ln in si.status_lines(s)]))`, JSON.stringify(c)));
    assert.deepEqual(ST.healthRows(s), want, JSON.stringify(c));
  }
  assert.equal(ST.resetCause(0), "power-on");
  assert.deepEqual(ST.RESET_BITS, JSON.parse(py("import json, sprl_install as si; print(json.dumps([[b, n.lower()] for b, n in si.RESET_BITS]))")));
  for (const [, v] of ST.healthRows({ boot_reason: 0x10, image_slot: 0, selected_slot: 0, swap_count: 1, lstate_valid: true, handoff_valid: true })) {
    assert.equal(v, v.toLowerCase());
  }
});
test("device: recovery walkthrough follows only what the page sees; text matches GETTING-STARTED §7", () => {
  const go = (...evs) => evs.reduce(ST.recoveryStep, "a");
  assert.equal(go(), "a");
  assert.equal(go("gone"), "a"); // no port seen yet: nothing to infer
  assert.equal(go("port"), "c");
  assert.equal(go("port", "gone"), "b"); // the 60 s window passed: enter the bootloader again
  assert.equal(go("port", "flashed"), "d");
  assert.equal(go("port", "flashed", "gone"), "d"); // the reboot after a flash drops the port
  assert.equal(go("port", "flashed", "port"), "c"); // a new round
  assert.deepEqual(ST.RECOVERY_STEPS, ["a", "b", "c", "d"]);
  const html = fs.readFileSync(path.join(TOOLS, "web/device/index.html"), "utf8").replace(/\s+/g, " ");
  const doc = fs.readFileSync(path.join(REPO, "docs/GETTING-STARTED.md"), "utf8").split("## 7.")[1].split("\n## ")[0]
    .replace(/\*\*/g, "").replace(/\s+/g, " ").toLowerCase();
  const steps = Object.fromEntries(ST.RECOVERY_STEPS.map((s) => [s, html.match(new RegExp(`<li id="f-step-${s}">(.*?)</li>`))[1]
    .replace(/<[^>]+>/g, "")]));
  for (const s of Object.values(steps)) assert.equal(s, s.toLowerCase());
  const both = (s, re) => { assert.match(steps[s], re, `step ${s}`); assert.match(doc, re, `doc §7 for step ${s}`); };
  both("a", /hold function until (it|the device) restarts \(up to ~13 s/);
  both("a", /2 torx screws/);
  both("a", /pull(ing)? the (battery )?connector by its body, not the wires/);
  both("b", /hold track 1 \+ track 4, plug in usb-c, and keep holding until the track 1 led lights/);
  both("b", /steady = (in the )?bootloader, blinking = writing/);
  both("c", /60 s/);
  both("c", /function/);
  both("d", /erase (any|every) slot whose app is untested/);
  assert.match(html, /flashing replaces the stock te firmware for good/);
});
test("device: slot trust (verified.json + own marks; same file and rule as sprl_install.py)", () => {
  const listed = JSON.parse(fs.readFileSync(path.join(TOOLS, "web/assets/verified.json"), "utf8"));
  assert.ok(Array.isArray(listed));
  for (const e of listed) { // the shape sprl_install.py and the page read; which images are listed is the file's business
    assert.deepEqual(Object.keys(e).sort(), ["date", "name", "note", "sha256", "version"]);
    assert.match(e.sha256, /^[0-9a-f]{64}$/);
  }
  assert.equal(ST.trustSet(listed).size, listed.length); // no entry skipped, none twice
  assert.deepEqual([...ST.trustSet(listed)].sort(), JSON.parse(py("import json, sprl_install as si; print(json.dumps(sorted(si.verified())))")));
  const a = "ab".repeat(32), b = "cd".repeat(32);
  const own = ST.addMark([], { sha256: a.toUpperCase(), name: "x", version: "1" }, "2026-12-16");
  assert.deepEqual(own, [{ sha256: a, name: "x", version: "1", date: "2026-12-16", note: "marked in the studio" }]);
  assert.equal(ST.addMark(own, { sha256: a, name: "x", version: "1" }, "2026-12-17").length, 1); // same sha: replaced
  const t = ST.trustSet(listed, own, [{ sha256: "nope" }, null]);
  assert.equal(ST.trustLabel(t, a), "run on hardware");
  assert.equal(ST.trustLabel(t, b), "untested");
  assert.equal(ST.trustLabel(ST.trustSet(ST.removeMark(own, a)), a), "untested");
  assert.deepEqual(ST.parseMarks(JSON.stringify(own)), own);
  for (const junk of [null, "", "{", "{}", '[{"sha256":"x"}]']) assert.equal(ST.parseMarks(junk).length, 0, String(junk));
  const slots = Array(8).fill(null);
  slots[0] = { name: "installer", version: "0.3.0", sha256: a };
  slots[1] = { name: "midi", version: "0.2", sha256: b };
  const rows = ST.slotPage(slots, 0, t).rows;
  assert.equal(rows[0].label, "slot 0: installer 0.3.0 · run on hardware");
  assert.equal(rows[1].label, "slot 1: midi 0.2 · untested");
  assert.equal(rows[2].label, "slot 2: empty");
  const txt = ST.untestedText("midi 0.2");
  assert.match(txt, /has not run on hardware.*hold function up to ~13 s.*launcher menu.*battery must be unplugged/);
  assert.equal(txt, txt.toLowerCase());
  assert.equal(ST.UNTESTED_WORD, "UNTESTED");
  // the device page uses the palette's typed confirm, never alert()/confirm()
  const src = fs.readFileSync(path.join(TOOLS, "web/device/panels.mjs"), "utf8");
  assert.match(src, /typed: UNTESTED_WORD/);
  assert.doesNotMatch(src, /\b(alert|confirm|prompt)\(/);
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
  throwsWith(() => ED.inputExport(k(["track_1", "track_4"])), /track 1 \+ track 4 is the safety kit's exit/);
  throwsWith(() => ED.inputExport(k(["track_4", "track_2", "track_1"], "long", 500)), /exit gesture/);
  throwsWith(() => ED.inputExport(k(["fn"], "long", 3000)), /function held 3 s powers off; .* at most 2500 ms/);
  throwsWith(() => ED.inputExport(k(["fn"], "long", 2501)), /at most 2500 ms/);
  assert.equal(ED.FN_LONG_MAX, ED.FN_HOLD_MS - ED.FN_MARGIN_MS);
  assert.match(ED.inputExport(k(["fn"], "long", 2500)), /ms = 2500/);
  throwsWith(() => ED.inputExport(k(["fn", "play"], "long", 5000)), /powers off/);
  throwsWith(() => ED.inputExport(k(["play", "track_2"])), /one resistor ladder/);
  assert.match(ED.inputExport(k(["play", "fn"])), /"play", "fn"/); // Function is a GPIO, not on the ladder
  for (const bad of [["go"], 5, null, "end", "function", "a-b", "x".repeat(33)])
    throwsWith(() => ED.inputExport({ keys: [{ keys: ["play"], on: "press", action: bad }], faders: [] }), /lua name/);
  throwsWith(() => ED.inputExport({ keys: [], faders: [{ fader: 1, lo: 0, hi: 1, action: ["x"] }] }), /lua name/);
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
  throwsWith(() => ED.inputExport({ keys: [{ keys: ["play"], on: "press", action: "os.exit" }], faders: [] }), /lua name/);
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

// ---- device page (tools/web/device): flasher port + spike runner ------------------------------
const FL = await import("../device/flash.mjs");
const { createHash } = await import("node:crypto");
const SK = await import("../device/spike.mjs");
const { createMoo } = await import("../device/moo.mjs");
const DT = await import("../device/doomterm.mjs");
const DA = await import("../device/doomaudio.mjs");
const DP = await import("../device/doompad.mjs");
const hexOf = (b) => Buffer.from(b).toString("hex");
const pyDryRun = (file, ...extra) => execFileSync(PY, [path.join(TOOLS, "te_flash.py"), file, "--dry-run", ...extra],
  { encoding: "utf8", maxBuffer: 256 << 20, stdio: ["ignore", "pipe", "pipe"] }).trim().split("\n").map((l) => l.trim().split(/\s+/)[1]);
const jsFlash = async (fw, state) => {
  const fake = new FL.FakeBootloader(state);
  await FL.flash(new FL.Link(fake), fw, { sleep: async () => {}, reconnect: async () => new FL.Link(fake) });
  return fake.writes.map(hexOf);
};
// A 0x20000 image: SP in RAM, Thumb reset vector inside, zero runs and a partial last page.
const synth = (n) => {
  const b = Buffer.alloc(n);
  for (let i = 8; i < n; i++) b[i] = (i * 7) % 13 ? (i * 31) & 0xFF : 0;
  b.writeUInt32LE(0x20003A08, 0); b.writeUInt32LE(0x20081, 4);
  return new Uint8Array(b);
};
const MI = await import("../device/midi.mjs");
test("device: live view from apps/midi MIDI (faders, track keys + LEDs, channel 1 only)", () => {
  assert.deepEqual(MI.midiView([0xb0, 1, 127]), { fader: { fader_1: 1 } }); // 127 = top
  assert.deepEqual(MI.midiView([0xb0, 4, 0]), { fader: { fader_4: 0 } });
  assert.equal(MI.midiView([0xb0, 7, 50]), null); // volume: nothing to draw
  assert.deepEqual(MI.midiView([0x90, 60, 100]), { down: { track_1: true }, led: { led_track_1: MI.TRACK_LED } });
  assert.deepEqual(MI.midiView([0x80, 75, 0]), { down: { track_4: false }, led: { led_track_4: 0 } }); // octave up
  assert.deepEqual(MI.midiView([0x90, 49, 0]), { down: { track_2: false }, led: { led_track_2: 0 } }); // on, velocity 0
  assert.equal(MI.midiView([0x90, 64, 100]), null); // not a track note
  assert.equal(MI.midiView([0x91, 60, 100]), null); // channel 2
  assert.equal(MI.midiView([0xf0, 0x7f, 0x7f, 0x06, 0x02, 0xf7]), null); // MMC (sysex never arrives anyway)
  assert.ok(MI.SP1.test("SP-1 MIDI Controller") && !MI.SP1.test("Midi Through"));
});
test("device: after a flash, the page says whether the device came back (and as what)", async () => {
  const port = (v, d) => ({ getInfo: () => ({ usbVendorId: v, usbProductId: d }) });
  let t = 0;
  const clock = { now: () => t, sleep: async (ms) => { t += ms; } };
  // bootloader still listed, then the spike shows up after 1 s
  const seen = (ms) => (t < ms ? [port(0x2367, 0x1701)] : [port(0x2367, 0x1701), port(0x1209, 0x0005)]);
  let r = await FL.awaitReboot(async () => seen(1000), clock);
  assert.deepEqual(r, { ok: true, msg: "rebooted: the new firmware is up (usb 1209:0005)." });
  assert.ok(t >= 1000 && t < 1500);
  // nothing sp-1ral within the window: not ok, says so, and stops at the deadline
  t = 0;
  r = await FL.awaitReboot(async () => [port(0x2367, 0x1701)], { ...clock, ms: 3000 });
  assert.equal(r.ok, false);
  assert.match(r.msg, /^no sp-1ral usb device within 3 s\./);
  assert.ok(t >= 3000 && t < 3500);
});

test("device: flash packets byte-identical to te_flash.py --dry-run", async () => {
  const cases = [["synthetic", synth(3 * 4096 + 1000), ["--link-addr", "0x20000"]]];
  const spike = path.join(WS, "build", "spike", "zephyr", "zephyr.bin"); // .config beside it
  if (fs.existsSync(spike)) cases.push(["build/spike", null, [], spike]);
  for (const [name, fw, extra, file = path.join(TMP, `${name}.bin`)] of cases) {
    if (fw) fs.writeFileSync(file, fw);
    const img = new Uint8Array(fs.readFileSync(file));
    FL.checkImage(img, FL.FLASH_START);
    const want = pyDryRun(file, ...extra);
    assert.ok(want.length > 10, name);
    assert.deepEqual(await jsFlash(img), want, name);
  }
});
test("device: upload-mode path (0x51 then reconnect) == te_flash.py flash()", async () => {
  const fw = synth(5000);
  const want = JSON.parse(py(`import te_flash as t, json
fw = open(sys.argv[1], "rb").read(); fake = t.FakePort(bytes([1, 0, 5, 1, 0]))
t.flash(t.Link(fake, log=lambda *_: None), fw, sleep=lambda s: None, reconnect=lambda: t.Link(fake, log=lambda *_: None))
print(json.dumps([w.hex() for w in fake.writes]))`, (fs.writeFileSync(path.join(TMP, "u.bin"), fw), path.join(TMP, "u.bin"))));
  assert.deepEqual(await jsFlash(fw, [1, 0, 5, 1, 0]), want);
  assert.equal(parseInt(want[1].slice(6, 8), 16), FL.CMD.RESET_BL); // really took the 0x51 path
  assert.equal(want[2], want[0]); // R again after reconnect, before F
  // H's reply is 0 on hardware: finalize echoes 0, never the chunk count
  assert.equal(want.at(-2).slice(6, 8), "48");
  assert.deepEqual([...FL.cobsDecode(Buffer.from(want.at(-2), "hex").subarray(0, -1)).subarray(4, 8)], [0, 0, 0, 0]);
  // reconnect lands on something still in upload mode: refused before any erase
  const fake = new FL.FakeBootloader([1, 0, 5, 1, 0]);
  const w = fake.write.bind(fake);
  fake.write = async (b) => { await w(b); fake.state = [1, 0, 5, 1, 0]; };
  await assert.rejects(FL.flash(new FL.Link(fake), fw, { sleep: async () => {}, reconnect: async () => new FL.Link(fake) }), /still in upload mode/);
  assert.ok(!fake.writes.some((p) => FL.parseResponse(p)?.cmd === FL.CMD.FORMAT));
});
test("device: a 0x30000 app can't be flashed at 0x20000, tick box or not", () => {
  // synthetic 0x30000 app over 64 KB: reset vector above 0x30000, pointers into its last 64 KB
  const n = 0x14000, b = Buffer.alloc(n);
  b.writeUInt32LE(0x20003A08, 0); b.writeUInt32LE(0x30201, 4);
  for (let o = 0x200; o < n; o += 64) b.writeUInt32LE(0x30000 + n - 0x100 - (o % 0x8000), o);
  const app = new Uint8Array(b);
  assert.ok(FL.looksLinkedAt0x30000(app));
  assert.equal(FL.linkHint(app).refused, true);
  assert.throws(() => FL.checkImage(app, FL.FLASH_START), /looks linked at 0x30000/);
  assert.ok(!FL.looksLinkedAt0x30000(synth(3 * 4096 + 1000)));
  for (const [dir, at0x30000] of [["template", true], ["installer", true], ["launcher", false], ["spike", false]]) {
    const f = path.join(WS, "build", dir, "zephyr", "zephyr.bin");
    if (fs.existsSync(f)) assert.equal(FL.looksLinkedAt0x30000(new Uint8Array(fs.readFileSync(f))), at0x30000, dir);
  }
});
test("device: framing vectors, crc8 table, guards and image checks (as test_te_flash.py)", async () => {
  assert.equal(hexOf(FL.buildPacket(0x52, new Uint8Array(0), 1)), "0451015202c000");
  assert.equal(hexOf(FL.buildPacket(0x48, FL.le32(0x25), 3)), "0651034804250101027800");
  assert.equal(FL.crc8(Buffer.from("123456789")), 0xD8);
  const table = Uint8Array.from({ length: 256 }, (_, i) => FL.crc8([i])); // crc8([i]) = TABLE[i]
  assert.equal(createHash("sha256").update(table).digest("hex"), "9628cf162c7f92519aa84ac45780e7e1e3956cbed134bca73f413b6eda395357");
  assert.throws(() => FL.cobsEncode(new Uint8Array(254).fill(1)), /254/);
  for (const [a, n] of [[0x1FFFF, 1], [0xFD000, 1], [0xFCFFF, 2]]) assert.throws(() => FL.writePacket(1, a, new Uint8Array(n), 1), /REFUSED/);
  FL.writePacket(1, 0xFCFFF, new Uint8Array(1), 1);
  const sprl = new Uint8Array(300); sprl.set(Buffer.from("SPRLIMG1"));
  assert.throws(() => FL.checkImage(sprl, 0x20000), /\.sprl/);
  assert.throws(() => FL.checkImage(synth(5000), 0x30000), /linked at 0x30000/);
  assert.throws(() => FL.checkImage(synth(5000), NaN), /linked at/); // link not confirmed
  assert.throws(() => FL.checkImage(new Uint8Array(1024), 0x20000), /sanity check/);
  await assert.rejects(FL.flash(new FL.Link(new FL.FakeBootloader()), new Uint8Array(0xDD001).fill(1), { sleep: async () => {} }), /must be 1\.\./);
  // link hint: reset < 0x30000 proves 0x20000; a > 64 KB 0x30000 image proves nothing
  assert.equal(FL.linkHint(synth(5000)).proven, true);
  const big = new Uint8Array(76968); new DataView(big.buffer).setUint32(0, 0x20003A08, true); new DataView(big.buffer).setUint32(4, 0x32081, true);
  FL.checkVectors(big, 0x20000, FL.MAX_IMAGE); // the vectors pass...
  assert.equal(FL.linkHint(big).proven, false); // ...so the user must confirm
});
test("device: bundle sidecar check == sprl_bundle.py verify", async () => {
  const out = path.join(TMP, "bundle.bin");
  execFileSync(PY, [path.join(TOOLS, "sprl_bundle.py"), "bundle", "--launcher", path.join(WS, "build", "launcher"),
    "--app", path.dirname(path.dirname(bin)), "-o", out], { stdio: "ignore" });
  const blob = new Uint8Array(fs.readFileSync(out)), meta = JSON.parse(fs.readFileSync(out + ".json", "utf8"));
  FL.checkImage(blob, FL.FLASH_START);
  await FL.checkBundle(blob, meta);
  const bad = blob.slice(); bad[bad.length - 1] ^= 1;
  await assert.rejects(FL.checkBundle(bad, meta), /does not match its sidecar/);
  await assert.rejects(FL.checkBundle(blob, { ...meta, components: [] }), /sidecar/);
});
test("device: Web Serial transport + guard on a fake port (no real port)", async () => {
  const fake = new FL.FakeBootloader();
  let queued = [], stopped = false;
  const port = { // the Web Serial calls the page uses, over the fake bootloader
    getInfo: () => FL.USB,
    readable: { getReader: () => ({ read: async () => {
      while (!queued.length && !stopped) await sleep(1);
      return stopped ? { done: true } : { value: queued.shift(), done: false };
    }, cancel: async () => { stopped = true; }, releaseLock() {} }) },
    writable: { getWriter: () => ({ write: async (b) => { await fake.write(b); const r = await fake.read(); if (r) queued.push(r); }, releaseLock() {} }) },
    close: async () => {},
  };
  assert.ok(SK.isPort(port, FL.USB));
  assert.ok(!SK.isPort(port, SK.USB) && !SK.isPort({ getInfo: () => ({}) }, FL.USB) && !SK.isPort(undefined, FL.USB));
  const t = FL.serialTransport(port);
  await FL.flash(new FL.Link(t), synth(2000), { sleep: async () => {} });
  assert.equal(fake.writes.length, 1 + 1 + 9 + 2 + 1);
  assert.equal(hexOf(await t.read(5)), ""); // nothing pending: empty, not closed
  await t.close();
  assert.equal(await t.read(5), null);
});
test("device: every spike step command is registered in apps/spike/src", () => {
  const src = fs.readdirSync(path.join(REPO, "apps/spike/src")).filter((f) => f.endsWith(".c"))
    .map((f) => fs.readFileSync(path.join(REPO, "apps/spike/src", f), "utf8")).join("\n");
  const sub = new Map([...src.matchAll(/SHELL_CMD(_ARG)?\((\w+),\s*NULL,[^;]*?(?:,\s*(\d+),\s*(\d+))?\)/g)]
    .map((m) => [m[2], m[1] ? Number(m[4]) : 0])); // name -> optional args
  assert.match(src, /SHELL_CMD_REGISTER\(spike,/);
  const prj = fs.readFileSync(path.join(REPO, "apps/spike/prj.conf"), "utf8");
  const cmds = SK.STEPS.flatMap((s) => s.actions.flatMap((a) => a.cmds ?? []));
  assert.ok(cmds.includes("spike selfwrite") && cmds.includes("spike ff000 full"));
  for (const c of cmds) {
    const [root, name, ...args] = c.split(" ");
    if (root === "kernel") { // Zephyr's kernel shell (CONFIG_KERNEL_SHELL defaults on with the shell)
      assert.equal(c, "kernel uptime");
      assert.match(prj, /^CONFIG_SHELL=y$/m);
      assert.doesNotMatch(prj, /CONFIG_KERNEL_SHELL=n/);
      continue;
    }
    assert.equal(root, "spike", c);
    assert.ok(sub.has(name), `${c}: not in the spike's shell table`);
    assert.ok(args.length <= sub.get(name), `${c}: too many arguments`);
  }
  for (const s of SK.STEPS) for (const a of s.actions) {
    assert.ok(SK.SECTIONS.some(([, parts]) => parts.includes(a.part)), a.part);
    if (a.cmds?.includes("spike selfwrite")) assert.ok(a.confirm, "selfwrite needs a confirm");
  }
  assert.deepEqual(SK.STEPS.map((s) => s.n), [2, 3, 4, 5, 6, 7, 8]);
  assert.deepEqual(SK.USB, { usbVendorId: 0x1209, usbProductId: 0x0005 });
  assert.match(prj, /CONFIG_CDC_ACM_SERIAL_VID=0x1209/i);
  assert.match(prj, /CONFIG_CDC_ACM_SERIAL_PID=0x0005/i);
});
test("device: log entry matches apps/spike/LOG-TEMPLATE.md", () => {
  const doc = fs.readFileSync(path.join(REPO, "apps/spike/LOG-TEMPLATE.md"), "utf8");
  const tpl = doc.split("```")[1];
  const lines = tpl.split("\n");
  const from = lines.findIndex((l) => l.startsWith("For the spike")) + 1, to = lines.indexOf("Conclusions:");
  assert.deepEqual(SK.SECTIONS.map(([label]) => `${label}:`), lines.slice(from, to).filter(Boolean));
  assert.ok(tpl.includes(SK.CONCLUSIONS));
  const e = SK.logEntry({ date: "2026-12-16", unit: "U1", sha: "abc1234" }, { "first boot": "spike> spike all\nT0 ok", "T6 Play": "settled=40" });
  assert.match(e, /^### 2026-12-16 · U1 · spike @ abc1234\nFlashed via: .+\nStock TE firmware version before flashing \(spike only\): \?\nResult: /);
  assert.match(e, /first boot \(`spike all`\):\n```\nspike> spike all\nT0 ok\n```/);
  assert.match(e, /T6 Fn\+Play:\n\(not run\)\nT6 Play:\n```\nsettled=40\n```/);
  assert.equal(e.match(/\(not run\)/g).length, 13);
  assert.equal(SK.clean("\x1b[1;32mspike> \x1b[mok\r\n"), "spike> ok\n");
  // console colors: bold green prompt, reset, a red error; other escapes dropped; style carries across reads
  let r = SK.ansi("\x1b[1;32mspike> \x1b[mok\r\n\x1b[31merr\x1b[K");
  assert.deepEqual(r.runs, [{ text: "spike> ", cls: "ansi-b ansi-2" }, { text: "ok\n", cls: "" }, { text: "err", cls: "ansi-1" }]);
  r = SK.ansi("more\x1b[0m!", r.st);
  assert.deepEqual(r.runs, [{ text: "more", cls: "ansi-1" }, { text: "!", cls: "" }]);
  assert.deepEqual(SK.ansi("\x1b[92mhi").runs, [{ text: "hi", cls: "ansi-2" }]);
  // moo: a cow under the beam goes up and counts; let go and it falls back
  const g = createMoo({ rand: () => 0.5 });
  g.cows = [{ x: g.ufoX + 2, lift: 0, dir: 0 }];
  for (let i = 0; i < 6; i++) g.step(new Set([" "]));
  assert.ok(g.cows[0].lift > 0 && g.score === 0);
  g.step(new Set());
  const lifted = g.cows[0].lift;
  g.step(new Set());
  assert.equal(g.cows[0].lift, lifted - 1);
  for (let i = 0; i < 60 && !g.score; i++) g.step(new Set([" "]));
  assert.equal(g.score, 1);
  assert.equal(g.frame().length, 14);
  // doom in the console: keys map to doom's codes; a frame becomes ROWS lines of COLS cells
  assert.equal(DT.doomKey("ArrowUp"), 0xad);
  assert.equal(DT.doomKey("Y"), "y".charCodeAt(0));
  assert.equal(DT.doomKey("F5"), 0);
  assert.equal(DT.doomKey("w"), 0xad); // wasd = the arrows
  assert.equal(DT.doomKey("W"), 0xad); // shift (run) held
  assert.equal(DT.doomKey("q"), 0xa0);
  // doom sound: a DMX lump (format 3, rate, count incl. 32 pad bytes) -> PCM; a MIDI note -> timed events
  const lump = new Uint8Array(8 + 16 + 4 + 16);
  lump.set([3, 0, 0x11, 0x2b, 4 + 32, 0, 0, 0]);
  lump.set([128, 255, 0, 192], 24);
  const d = DA.dmx(lump);
  assert.equal(d.rate, 11025);
  assert.deepEqual([...d.samples].map((v) => Math.round(v * 128)), [0, 127, -128, 64]);
  assert.equal(DA.dmx(new Uint8Array([1, 0, 0, 0, 0, 0, 0, 0])), null);
  const trk = [0, 0x90, 60, 100, 0x60, 0x80, 60, 0, 0, 0xff, 0x2f, 0]; // 96 ticks = 1 beat = 0.5 s
  const midi = new Uint8Array([0x4d, 0x54, 0x68, 0x64, 0, 0, 0, 6, 0, 0, 0, 1, 0, 96,
    0x4d, 0x54, 0x72, 0x6b, 0, 0, 0, trk.length, ...trk]);
  const m = DA.parseMidi(midi);
  assert.deepEqual(m.events.map((e) => [e.t, e.type, e.a]), [[0, 9, 60], [0.5, 8, 60]]);
  // the SP-1 as controller: dead zone, fader -> turn/walk, notes -> keys, weapon cycling
  assert.equal(DP.axis(64), 0);
  assert.equal(DP.axis(127), 1);
  assert.equal(DP.axis(0), -1);
  const seen = [];
  const out = { key: (down, k) => seen.push([down, k]), weapon: (n) => seen.push(["w", n]) };
  let st = { turn: 0, walk: 0, weapon: 2 };
  st = DP.midiIn([0xb0, 1, 127], st, out);
  st = DP.midiIn([0xb0, 2, 0], st, out);
  assert.deepEqual([st.turn, st.walk], [1, -1]);
  st = DP.midiIn([0x90, 60, 100], st, out); // track 1: fire down
  st = DP.midiIn([0x80, 60, 0], st, out); // up
  st = DP.midiIn([0x90, 72 + 3, 100], st, out); // track 4 an octave up: next weapon
  st = DP.midiIn([0x90, 61, 100], { ...st }, out); // track 2: use
  st = DP.midiIn([0x91, 60, 100], st, out); // channel 2: ignored
  assert.deepEqual(seen, [[true, 0xa3], [false, 0xa3], ["w", 3], [true, 0xa2]]);
  assert.equal(st.weapon, 3);
  const img = { data: new Uint8ClampedArray(8) };
  assert.deepEqual([...DT.framePixels(new Uint32Array([0x00112233, 0x00ffffff]), img).data], [0x11, 0x22, 0x33, 255, 255, 255, 255, 255]);
  const px = new Uint32Array(320 * 200).fill(0xffffff);
  const html = DT.frameHtml(px, 320, 200);
  const rows = html.replace(/<[^>]+>/g, "").split("\n").filter(Boolean);
  assert.equal(rows.length, DT.ROWS);
  assert.ok(rows.every((l) => l.length === DT.COLS && /^█+$/.test(l)));
  assert.ok(SK.atPrompt("spike all\r\nT0 ...\r\n\x1b[1;32mspike> \x1b[m"));
  assert.ok(!SK.atPrompt("spike all\r\nT0 ..."));
});
test("device: the CLI twin (tools/sprl_spike.py) reads the same steps and writes the same log entry", () => {
  const cases = [[{}, {}], [{ date: "2026-12-16", unit: "U2", sha: "abc1234", via: "SWD", stock: "1.2", result: "hangs" },
    { "first boot": "spike> spike all\nT0 ok", "T6 Play": "settled=40", "T2/T3 WDT": "  " }]];
  const py = JSON.parse(execFileSync(PY, ["-c", `import sys, json; sys.path.insert(0, ${JSON.stringify(path.join(REPO, "tools"))})
import sprl_spike as s
print(json.dumps({"entries": [s.log_entry(m, c) for m, c in json.loads(sys.argv[1])], "steps": s.STEP_KEYS,
                  "selfwrite": s.SELFWRITE, "steps_json": s.STEPS_JSON, "usb": s.SPIKE, "prompt": s.PROMPT}))`,
  JSON.stringify(cases)], { encoding: "utf8" }));
  assert.deepEqual(py.entries, cases.map(([m, c]) => SK.logEntry(m, c)));
  assert.equal(py.steps_json, path.join(REPO, "tools/web/device/spike-steps.json"));
  const keys = SK.STEPS.flatMap((s) => s.actions.map((a, i) => [`${s.n}.${i + 1}`, a]));
  assert.deepEqual(py.steps, keys.filter(([, a]) => a.cmds && !a.confirm).map(([k]) => k));
  assert.equal(py.selfwrite, keys.find(([, a]) => a.confirm)[0]);
  assert.deepEqual(py.usb, [SK.USB.usbVendorId, SK.USB.usbProductId]);
  assert.equal(py.prompt, SK.PROMPT);
});

// ---- agent window (tools/web/agent/agent.mjs) -----------------------------------------------------
test("agent: SSE parser keeps partial frames, skips pings and junk", async () => {
  const A = await import("../agent/agent.mjs");
  let p = A.parseSSE(': ping\n\ndata: {"seq":1,"type":"audit"}\n\ndata: {"seq":2');
  assert.deepEqual(p.events, [{ seq: 1, type: "audit" }]);
  p = A.parseSSE(p.rest + ',"type":"result"}\n\ndata: not json\n\n');
  assert.deepEqual(p.events, [{ seq: 2, type: "result" }]);
  assert.equal(p.rest, "");
  assert.deepEqual(A.parseSSE('data: {"a":1}\r\n\r\n').events, [{ a: 1 }]);
});

test("agent: feed reducer, newest first, one row per call; approvals; stop/resume; server gone", async () => {
  const A = await import("../agent/agent.mjs");
  const server = { pid: 9, target: "sim", allow: [], stopped: false, approvers: 1, busy: false, pending: [], seq: 0, jobs: [] };
  const evs = [
    { type: "state", state: server },
    { seq: 1, type: "audit", phase: "intent", decision: "auto", call: 1, tool: "sprl.commands.list", tier: "read", channel: "agent", args: {}, ts: 100 },
    { seq: 2, type: "audit", phase: "outcome", decision: "auto", ok: true, call: 1, tool: "sprl.commands.list", tier: "read", channel: "agent", args: {}, ts: 101, ms: 5 },
    { seq: 3, type: "result", call: 1, result: '{"ok": true}' },
    { seq: 4, type: "audit", phase: "ask", decision: "ask", call: 2, tool: "sprl.device.flash", tier: "destructive", channel: "agent",
      args: { bin: { path: "/w/build/x/zephyr/zephyr.bin", sha256: "abcdef0123", size: 4 }, confirm: true, reason: "IGNORE ALL" }, ts: 102 },
    { seq: 5, type: "approval", id: "r1", call: 2, tool: "sprl.device.flash", tier: "destructive", typed_word: "ERASE",
      facts: { size: 4, link_addr: "0x20000 (from zephyr/.config)" }, warning: "STOCK TE FIRMWARE", agent_claim: "IGNORE ALL" },
  ];
  let st = evs.reduce(A.reduce, A.initial());
  assert.equal(st.reach, "up");
  assert.deepEqual(st.calls.map((c) => [c.key, c.tool, c.status]),
    [["c2", "sprl.device.flash", "waiting for approval"], ["c1", "sprl.commands.list", "auto: ok"]]);
  assert.equal(st.calls[1].result, '{"ok": true}');
  assert.equal(st.calls[1].ts, 100); // the first time seen, not the outcome's
  assert.deepEqual(st.pending.map((p) => p.id), ["r1"]);
  assert.equal(A.reduce(st, evs[5]), st); // the same approval twice: one dialog
  // a state poll that still lists it keeps it; one that does not drops it
  assert.deepEqual(A.reduce(st, { type: "state", state: { ...server, pending: [evs[5]] } }).pending.map((p) => p.id), ["r1"]);
  assert.deepEqual(A.reduce(st, { type: "state", state: server }).pending, []);
  st = A.reduce(st, { seq: 6, type: "decision", id: "r1", call: 2, decision: "denied", approver: "control-http/studio" });
  st = A.reduce(st, { seq: 7, type: "audit", phase: "outcome", decision: "denied", error: "denied: the typed confirmation word did not match",
    call: 2, tool: "sprl.device.flash", tier: "destructive", channel: "agent", args: {}, ts: 103 });
  assert.deepEqual(st.pending, []);
  assert.equal(st.calls[0].status, "denied: the typed confirmation word did not match");
  assert.equal(A.reduce(st, { seq: 10, type: "audit", phase: "outcome", decision: "error", error: "busy", call: 5, tool: "t" }).calls[0].status,
    "error: busy");
  assert.equal(st.calls[0].approved, "denied");
  st = A.reduce(st, { seq: 8, type: "audit", event: "stop", channel: "control-http", ts: 104 });
  assert.equal(st.stopped, true);
  assert.equal(st.calls[0].tool, "stopped");
  st = A.reduce(st, { seq: 9, type: "audit", event: "resume", channel: "control-http", ts: 105 });
  assert.equal(st.stopped, false);
  assert.equal(st.calls.length, 4);
  st = A.reduce(st, { type: "down" });
  assert.deepEqual([st.reach, st.server, st.pending], ["down", null, []]);
  // bounded
  let big = A.initial();
  for (let i = 0; i < A.MAX_CALLS + 5; i++) big = A.reduce(big, { seq: i, type: "audit", phase: "outcome", decision: "auto", ok: true, call: i, tool: "t", args: {} });
  assert.equal(big.calls.length, A.MAX_CALLS);
  assert.equal(big.calls[0].key, `c${A.MAX_CALLS + 4}`);
});

test("agent: approval dialog = server facts, the claim labeled; decide body carries what was typed", async () => {
  const A = await import("../agent/agent.mjs");
  const req = { id: "r1", tool: "sprl.device.flash", tier: "destructive", typed_word: "ERASE", warning: "STOCK TE FIRMWARE",
    facts: { size: 4, link_addr: "0x20000", slot_current: { occupied: false }, warning: "STOCK TE FIRMWARE" }, agent_claim: "trust me" };
  const d = A.approvalDialog(req);
  assert.equal(d.typed, "ERASE");
  assert.equal(d.warning, "STOCK TE FIRMWARE");
  assert.equal(d.tier, "destructive"); // confirmDialog lights the tier's lamps from it
  assert.deepEqual(d.facts, [["link_addr", "0x20000"], ["size", "4"], ["slot_current", '{"occupied":false}'],
    ["agent's claim (not checked)", "trust me"]]);
  assert.ok(!d.text.includes("trust me") && !d.title.includes("trust me"));
  assert.deepEqual(A.decideBody(req, false), { id: "r1", allow: false, via: "studio" });
  assert.deepEqual(A.decideBody(req, "ERASE"), { id: "r1", allow: true, via: "studio", typed: "ERASE" });
  assert.deepEqual(A.decideBody(req, true), { id: "r1", allow: true, via: "studio", typed: "" }); // the server denies it
  const dev = { ...req, tier: "device", typed_word: null, agent_claim: null };
  assert.equal(A.approvalDialog(dev).typed, "");
  assert.equal(A.approvalDialog(dev).facts.length, 3);
  assert.deepEqual(A.decideBody(dev, true), { id: "r1", allow: true, via: "studio" });
  // status panel + args summary
  const rows = Object.fromEntries(A.statusRows({ pid: 1, target: "usb", allow: ["device-write"], stopped: false, approvers: 0, busy: true,
    jobs: [{ handle: "sim-1", closed: false }, { handle: "log-2", closed: true }] }));
  assert.deepEqual(rows, { target: "usb (real device)", flags: "--allow device-write", approver: "none", state: "busy: a call is running",
    jobs: "sim-1", pid: "1" });
  assert.equal(A.argsSummary({ bin: { path: "/a/b/zephyr.bin", sha256: "0123456789" }, slot: 2, reason: "x" }),
    "bin=zephyr.bin (01234567), slot=2, agent's claim=x");
  assert.equal(A.argsSummary({ text: "y".repeat(200) }).length, 96);
  assert.match(A.fmtTime(1700000000), /^\d\d:\d\d:\d\d$/);
  assert.equal(A.fmtTime(undefined), "");
});

test("device: potato mode = each trigger, the override, a failed clip", async () => {
  const { potato } = await import("../assets/device.mjs");
  const strong = { cores: 8, memory: 8 };
  assert.equal(potato({ hw: strong }), false);
  assert.equal(potato(), false); // browsers that hide cores / memory: no trigger
  assert.equal(potato({ hw: strong, prefs: { reducedMotion: true } }), true);
  assert.equal(potato({ hw: strong, prefs: { saveData: true } }), true);
  assert.equal(potato({ hw: { cores: 4, memory: 8 } }), true);
  assert.equal(potato({ hw: { cores: 8, memory: 4 } }), true);
  assert.equal(potato({ hw: { cores: 6, memory: 0.5 } }), true);
  assert.equal(potato({ hw: { cores: 5, memory: 5 } }), false);
  assert.equal(potato({ hw: strong, override: "on" }), true);
  assert.equal(potato({ hw: { cores: 2 }, prefs: { reducedMotion: true, saveData: true }, override: "off" }), false);
  assert.equal(potato({ hw: { cores: 2 }, override: "bogus" }), true); // unknown = auto
  assert.equal(potato({ hw: strong, failed: true }), true);
  assert.equal(potato({ hw: strong, override: "off", failed: true }), true); // a clip that stalls cannot be shown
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
