// SPDX-License-Identifier: Apache-2.0
// Tests for the studio's sp-1ll page modules (tools/web/sp-1ll/) and sprl.js proto 4.
//   node tools/web/test/sp-1ll.mjs
// (a) ADPCM == apps/sp-1ll/engine/tests/vectors (the C codec's and sprl_song.py's vectors)
// (b) song image, catalog header/entries byte-equal to tools/sprl_song.py; its parser reads ours
// (c) catalog rules: newer with wrap, inactive copy, first-fit 16-aligned allocation, read_catalog
// (d) detection on synthetic signals: click tracks (bpm within 1 %, downbeat), a chord progression (key in top 2)
// (e) upload / library / delete end to end against the installer's REAL C core (host.c, fake card),
//     refusals, an interrupted upload keeping the previous catalog, timeouts == sprl_install.py
// (f) device tuning record (tune.mjs) == tools/sprl_tune.py: fields, load, json, store copies; read /
//     write / reset against the real C core (STORE_READ / STORE_WRITE, proto 5)
// Needs: cc and python (the workspace .venv, else python3).
import { createRequire } from "node:module";
import { spawn, execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import * as A from "../sp-1ll/adpcm.mjs";
import * as G from "../sp-1ll/song.mjs";
import * as D from "../sp-1ll/detect.mjs";
import * as T from "../sp-1ll/tune.mjs";

const require = createRequire(import.meta.url);
const S = require("../sprl.js");
const HERE = path.dirname(fileURLToPath(import.meta.url));
const REPO = path.resolve(HERE, "../../..");
const TOOLS = path.join(REPO, "tools");
const WS = path.dirname(REPO);
const PY = fs.existsSync(path.join(WS, ".venv/bin/python")) ? path.join(WS, ".venv/bin/python") : "python3";
const TMP = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-sp1ll-"));
const VEC = path.join(REPO, "apps/sp-1ll/engine/tests/vectors");
const CAP = 7733248, END = G.dataEnd(CAP);
const py = (code, ...args) => execFileSync(PY, ["-c", `import sys; sys.path.insert(0, ${JSON.stringify(TOOLS)})\n${code}`, ...args],
  { encoding: "utf8", maxBuffer: 64 << 20 });

const tests = [];
const test = (name, fn) => tests.push([name, fn]);
const eqBytes = (a, b, what) => assert.ok(Buffer.from(a).equals(Buffer.from(b)), what);

// ---- (a) ADPCM --------------------------------------------------------------------------------
function signal() { // gen_vectors.py signal()
  const out = [];
  let x = 2463534242;
  for (let f = 0; f < 1133; f++) {
    x = (x ^ (x << 13)) >>> 0; x = (x ^ (x >>> 17)) >>> 0; x = (x ^ (x << 5)) >>> 0;
    const left = Math.max(-32768, Math.min(32767, ((f * 97) % 2000 - 1000) * 30 + ((x >>> 20) & 1023) - 512));
    const right = f < 300 ? (Math.floor(f / 7) % 2 === 0 ? 32767 : -32768) : ((x >>> 16) << 16) >> 16;
    out.push(left, right);
  }
  return Int16Array.from(out);
}
test("a: encodeStem == vectors/adpcm_enc.bin", () => {
  eqBytes(A.encodeStem(signal()), fs.readFileSync(path.join(VEC, "adpcm_enc.bin")), "enc");
});
test("a: decodeStem == vectors/adpcm_dec.bin", () => {
  const dec = A.decodeStem(new Uint8Array(fs.readFileSync(path.join(VEC, "adpcm_enc.bin"))));
  eqBytes(new Uint8Array(dec.buffer), fs.readFileSync(path.join(VEC, "adpcm_dec.bin")), "dec");
});
test("a: bad step index refused", () => {
  const b = new Uint8Array(512); b[2] = 89;
  assert.throws(() => A.decodeBlock(b), /step index/);
});

// ---- (b) formats vs sprl_song.py ----------------------------------------------------------------
const stem = (n, seed) => Int16Array.from({ length: 2 * n }, (_, i) => Math.round(12000 * Math.sin(i * 0.013 * seed) + 300 * Math.sin(i * seed)));
const raw = (a) => { const f = path.join(TMP, `s${Math.random().toString(16).slice(2)}.raw`); fs.writeFileSync(f, Buffer.from(a.buffer)); return f; };
const PYPACK = `import array, json, sprl_song as s
o = json.loads(sys.argv[1]); st = []
for f in sys.argv[3:]:
    a = array.array("h"); a.frombytes(open(f, "rb").read()); st.append(a)
img = s.pack(st, title=o["title"], artist=o["artist"], bpm=o["bpm"], downbeat=o["downbeat"], beats_per_bar=o["bpb"],
             key=o["key"], key_hand=o["key_hand"], roles=o.get("roles"), names=o.get("names"), trims=o.get("trims"))
open(sys.argv[2], "wb").write(img)`;

test("b: packSong == sprl_song.pack (4 stems, grid, key by hand, trims, utf-8 title)", () => {
  const pcm = [stem(1200, 1), stem(1100, 2), stem(1300, 3), stem(20, 4)];
  const o = { title: "fünf fünf fünf fünf fünf fünf", artist: "nobody", bpm: 123.45, downbeat: 4321, bpb: 3, key: G.keyByte("F#m"), key_hand: true,
    roles: [0, 1, 2, 3], names: ["drums", "bass", "other", "vocals"], trims: [-8, 0, 4, 127] };
  const js = G.packSong(pcm, { title: o.title, artist: o.artist, bpm: o.bpm, downbeat: o.downbeat, beats_per_bar: o.bpb, key: o.key,
    key_conf: 255, tflags: G.T_GRID | G.T_KEYHAND, roles: o.roles, names: o.names, trims: o.trims });
  const out = path.join(TMP, "p.sp1l");
  py(PYPACK, JSON.stringify(o), out, ...pcm.map(raw));
  eqBytes(js, fs.readFileSync(out), "image bytes");
  const h = JSON.parse(py("import json, sprl_song as s; h = s.check(open(sys.argv[1],'rb').read()); print(json.dumps({k: h[k] for k in ('frames','bpm','key','tflags','title','uid')}))", out));
  assert.deepEqual(h, { frames: 1300, bpm: G.parseSongHeader(js).bpm, key: 0x86, tflags: 9, title: G.parseSongHeader(js).title, uid: G.crc32(js.subarray(0, 512)) });
});

test("b: one mix, no grid == sprl_song.pack; entry_for and cat_header equal", () => {
  const pcm = [stem(2000, 5)];
  const js = G.packSong(pcm, { title: "mix" });
  const out = path.join(TMP, "m.sp1l");
  py(PYPACK, JSON.stringify({ title: "mix", artist: "", bpm: 0, downbeat: 0, bpb: 4, key: 0, key_hand: false }), out, raw(pcm[0]));
  eqBytes(js, fs.readFileSync(out), "image bytes");
  assert.equal(G.parseSongHeader(js).stems[0].name, "mix");
  const e = G.entryFor(js, 16384);
  assert.equal(e.flags, G.F_NOGRID);
  const ents = [e, { ...e, start: 16400, title: "zwei", bpm: 99.5, key: 0x89, flags: 0 }];
  const pyOut = JSON.parse(py(`import json, sprl_song as s
song = open(sys.argv[1], "rb").read(); e = s.entry_for(song, 16384)
ents = [e, dict(e, start=16400, title="zwei", bpm=99.5, key=0x89, flags=0)]
print(json.dumps([s.cat_entries_bytes(ents).hex(), s.cat_header(7, ents, s.data_end(${CAP})).hex(), e]))`, out));
  assert.equal(Buffer.from(G.catEntriesBytes(ents)).toString("hex"), pyOut[0]);
  assert.equal(Buffer.from(G.catHeader(7, ents, END)).toString("hex"), pyOut[1]);
  assert.deepEqual(e, pyOut[2]);
});

test("b: song header refusals", () => {
  const img = G.packSong([stem(600, 1)]);
  const h = img.slice(0, 512); h[0] ^= 1;
  assert.throws(() => G.parseSongHeader(h), /not an sp-1ll/);
  const c = img.slice(0, 512); c[300] ^= 1;
  assert.throws(() => G.parseSongHeader(c), /crc32/);
  assert.throws(() => G.parseSongHeader(img.subarray(0, 512), 2), /extent outside/);
  assert.throws(() => G.packSong([]), /1 to 4/);
  assert.equal(G.keyByte("Bbm"), 10 | 0x80); assert.equal(G.keyName(0x89), "am"); assert.throws(() => G.keyByte("h"));
});

// ---- (c) catalog rules -------------------------------------------------------------------------
test("c: dataEnd, newer (wrap), inactive", () => {
  assert.equal(END, Number(py(`import sprl_song as s; print(s.data_end(${CAP}))`)));
  assert.equal(END, 7561216);
  assert.equal(G.dataEnd(262144), 0);
  assert.ok(G.newer(2, 1) && !G.newer(1, 2) && !G.newer(5, 5) && G.newer(0, 0xFFFFFFFF) && !G.newer(0xFFFFFFFF, 0));
  assert.deepEqual([G.inactive(null), G.inactive(0), G.inactive(1)], [0, 1, 0]);
});

test("c: allocate == sprl_song.allocate (first fit, 16-aligned, no room)", () => {
  const cases = [[[], 5], [[{ start: 16384, len: 17 }], 10], [[{ start: 16384, len: 16 }, { start: 16432, len: 3 }], 32],
    [[{ start: 16384, len: 16 }, { start: 16432, len: 3 }], 33], [[{ start: 16400, len: 1 }], 16], [[{ start: 16400, len: 1 }], 17]];
  const want = JSON.parse(py(`import json, sprl_song as s; print(json.dumps([s.allocate(e, n, ${END}) for e, n in json.loads(sys.argv[1])]))`, JSON.stringify(cases)));
  assert.deepEqual(cases.map(([e, n]) => G.allocate(e, n, END)), want);
  assert.deepEqual(want, [16384, 16416, 16400, 16448, 16384, 16416]);
  assert.throws(() => G.allocate([], END - 16384 + 1, END), /no room/);
  assert.equal(G.allocate([], END - 16384, END), 16384);
});

test("c: readCatalog picks the newer valid copy; bad entries crc or header don't count", async () => {
  const card = new Map(), read = async (lba, n) => {
    const b = new Uint8Array(n * 512);
    for (let i = 0; i < n; i++) if (card.has(lba + i)) b.set(card.get(lba + i), i * 512);
    return b;
  };
  const put = (copy, seq, ents) => {
    const raw = G.catEntriesBytes(ents), base = 8192 + 64 * copy;
    card.set(base, G.catHeader(seq, ents, END));
    for (let i = 0; i < raw.length; i += 512) { const b = new Uint8Array(512); b.set(raw.subarray(i, i + 512)); card.set(base + 1 + i / 512, b); }
  };
  const e = (t) => ({ start: 16384, len: 3, uid: 1, bpm: 120, key: 0, flags: 0, duration: 1, title: t, artist: "" });
  assert.deepEqual(await G.readCatalog(read, END), { active: null, seq: 0, entries: [] });
  put(0, 0xFFFFFFFF, [e("a")]); put(1, 0, [e("b"), e("c")]);
  let c = await G.readCatalog(read, END);
  assert.equal(c.active, 1); assert.equal(c.seq, 0); assert.deepEqual(c.entries.map((x) => x.title), ["b", "c"]);
  card.get(8256 + 1)[70] ^= 1; // copy B entries no longer match its header crc
  c = await G.readCatalog(read, END);
  assert.equal(c.active, 0); assert.equal(c.entries[0].title, "a");
  assert.equal((await G.readCatalog(read, END + 16)).active, null); // data_end of another card size
});

// ---- (d) detection -----------------------------------------------------------------------------
const SR = 48000;
function clicks(bpm, secs, off, accent) {
  const x = new Float32Array(SR * secs), P = 60 / bpm;
  for (let i = 0, t = off; t < secs - 0.1; i++, t += P) {
    const s = Math.round(t * SR), acc = i % 4 === accent;
    for (let k = 0; k < 2400; k++)
      x[s + k] += Math.exp(-k / 300) * 0.5 * Math.sin(2 * Math.PI * 3000 * k / SR) + (acc ? Math.exp(-k / 2000) * 0.8 * Math.sin(2 * Math.PI * 60 * k / SR) : 0);
  }
  return x;
}
function chords(secs, prog) { // triads + root two octaves down, 2 s each
  const x = new Float32Array(SR * secs);
  for (let i = 0; i < x.length; i++) {
    const ch = prog[Math.floor(i / SR / 2) % prog.length];
    for (const m of [...ch, ch[0] - 24]) x[i] += 0.1 * Math.sin(2 * Math.PI * 440 * 2 ** ((m - 69) / 12) * i / SR);
  }
  return x;
}
test("d: click tracks: bpm within 1 %, downbeat on the accented beat (±25 ms)", () => {
  for (const [bpm, off, acc] of [[87, 0.3, 0], [123, 0.1, 2], [140, 0.5, 1], [174.5, 0.2, 3], [64, 0.7, 0]]) {
    const r = D.detect(clicks(bpm, 30, off, acc), new Float32Array(SR));
    assert.ok(Math.abs(r.bpm / bpm - 1) < 0.01, `${bpm} -> ${r.bpm}`);
    const want = off + acc * 60 / bpm;
    assert.ok(Math.abs(r.downbeat / SR - want) < 0.025, `${bpm}: downbeat ${r.downbeat / SR} s, want ${want}`);
  }
});
test("d: chord progressions: the key in the top 2", () => {
  const C = [[60, 64, 67], [65, 69, 72], [67, 71, 74], [60, 64, 67]];      // c f g c
  const Am = [[57, 60, 64], [62, 65, 69], [64, 68, 71], [57, 60, 64]];     // am dm e am
  const Eb = [[63, 67, 70], [68, 72, 75], [70, 74, 77], [63, 67, 70]];     // eb ab bb eb
  for (const [prog, key] of [[C, 0], [Am, 9 | 0x80], [Eb, 3]]) {
    const r = D.detect(new Float32Array(SR), chords(16, prog));
    assert.ok(r.keys.some((k) => k.key === key), `want ${G.keyName(key)}, got ${r.keys.map((k) => G.keyName(k.key))}`);
    assert.ok(r.key_conf > 0 && r.key_conf <= 254);
  }
});
test("d: silence: no tempo, no beats", () => {
  const r = D.detect(new Float32Array(SR * 5), new Float32Array(SR * 5));
  assert.equal(r.bpm, 0); assert.deepEqual(r.beats, []);
});

// ---- (e) protocol vs the installer's C core ----------------------------------------------------
const HOST = execFileSync("sh", [path.join(REPO, "apps/installer/tests/run.sh"), "--host", TMP], { encoding: "utf8" }).trim();
function harness(state) {
  const p = spawn(HOST, [state], { stdio: ["pipe", "pipe", "pipe"] });
  const q = [], waiters = [];
  let ended = false;
  const wake = () => { while (waiters.length) waiters.shift()(); };
  p.stdout.on("data", (d) => { q.push(new Uint8Array(d)); wake(); });
  p.stdout.on("end", () => { ended = true; wake(); });
  p.stdin.on("error", () => {});
  return {
    proc: p, exited: new Promise((r) => p.on("exit", r)),
    transport: {
      write: (b) => new Promise((r) => (p.stdin.writable ? p.stdin.write(b, () => r()) : r())),
      async read(ms) {
        if (!q.length && !ended) { let t; await new Promise((r) => { waiters.push(r); t = setTimeout(r, ms); }); clearTimeout(t); }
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
const end = async (h) => { h.proc.kill(); await h.exited; };
const status = async (p) => { try { await p; } catch (e) { return e.status; } return 0; };

test("e: timeouts == sprl_install.timeout_for", () => {
  const want = JSON.parse(py(`import json, sprl_install as i
print(json.dumps([i.timeout_for(i.SONG_INFO), i.timeout_for(i.SONG_WRITE, 16384), i.timeout_for(i.SONG_WRITE, 512), i.timeout_for(i.CAT_WRITE, 16384),
  i.timeout_for(i.SONG_CRC, 2048), i.timeout_for(i.REGION_READ), i.timeout_for(i.CAT_COMMIT)]))`));
  const got = [S.timeoutFor(S.SONG_INFO), S.timeoutFor(S.SONG_WRITE, 32), S.timeoutFor(S.SONG_WRITE, 1), S.timeoutFor(S.CAT_WRITE, 32),
    S.timeoutFor(S.SONG_CRC, 2048), S.timeoutFor(S.REGION_READ), S.timeoutFor(S.CAT_COMMIT)];
  assert.deepEqual(got.map((ms) => Math.round(ms)), want.map((s) => Math.round(s * 1000)));
});

test("e: INFO proto 4; empty card: no catalog; upload two songs, verify, list, delete", async () => {
  const state = path.join(TMP, "e1.state");
  const h = await session(state);
  try {
    const inf = await S.info(h.link);
    assert.ok(inf.proto >= 4, `proto ${inf.proto}`);
    S.needSongs(inf);
    assert.throws(() => S.needSongs({ proto: 3, version: "0.4.0" }), /0\.5\.0 or later/);
    const si = await S.songInfo(h.link);
    assert.deepEqual([si.cat_start, si.data_start, si.data_end, si.active, si.count, si.max_data], [8192, 16384, END, null, 0, 16384]);
    let lib = await G.library(S, h.link);
    assert.equal(lib.active, null);
    const one = G.packSong([stem(40000, 1), stem(40000, 2)], { title: "one", bpm: 120, tflags: G.T_GRID }); // 80 blocks + header: 3 SONG_WRITEs
    const stages = new Set();
    const e1 = await G.upload(S, h.link, one, (s) => stages.add(s));
    assert.deepEqual([...stages], ["write", "verify", "catalog"]);
    assert.equal(e1.start, 16384);
    const two = G.packSong([stem(3000, 3)], { title: "two" });
    const e2 = await G.upload(S, h.link, two);
    assert.equal(e2.start, 16384 + Math.ceil(one.length / 512 / 16) * 16);
    lib = await G.library(S, h.link);
    assert.deepEqual([lib.active, lib.seq, lib.entries.map((e) => e.title)], [1, 2, ["one", "two"]]);
    assert.equal((await S.songInfo(h.link)).count, 2);
    eqBytes(await S.regionRead(h.link, e2.start, e2.len), two, "read back");
    assert.equal(await S.songCrc(h.link, e1.start, e1.len), G.crc32(one));
    await G.remove(S, h.link, 0);
    lib = await G.library(S, h.link);
    assert.deepEqual([lib.active, lib.seq, lib.entries.map((e) => e.title)], [0, 3, ["two"]]);
    assert.equal((await G.upload(S, h.link, two)).start, 16384); // first fit reuses the freed space
    await G.remove(S, h.link, 0); await G.remove(S, h.link, 0);
    lib = await G.library(S, h.link);
    assert.deepEqual([lib.seq, lib.entries.length], [6, 0]); // an empty catalog is still a catalog
  } finally { await end(h); }
});

test("e: device refusals (range, active copy, seq, payload)", async () => {
  const h = await session(path.join(TMP, "e2.state"));
  try {
    const b = new Uint8Array(512);
    assert.equal(await status(S.songWrite(h.link, 16383, b)), 4);
    assert.equal(await status(S.songWrite(h.link, END - 1, new Uint8Array(1024))), 4);
    assert.equal(await status(S.songCrc(h.link, 8191, 1)), 3);
    assert.equal(await status(S.regionRead(h.link, END, 1)), 3);
    assert.equal(await status(h.link.call(S.REGION_READ, new Uint8Array(7))), 3);
    assert.equal(await status(S.catWrite(h.link, 1, 1, b)), 4);           // none valid: only copy A is inactive
    assert.equal(await status(S.catWrite(h.link, 0, 33, b)), 3);          // offset + n > 33: bad argument
    assert.equal(await status(S.catCommit(h.link, 0, G.catHeader(5, [], END - 16))), 7); // wrong data_end
    await S.catCommit(h.link, 0, G.catHeader(1, [], END));
    assert.equal(await status(S.catWrite(h.link, 0, 1, b)), 4);           // A is now active
    assert.equal(await status(S.catCommit(h.link, 1, G.catHeader(3, [], END))), 7); // seq must be active + 1
    const bad = [{ start: 100, len: 1, uid: 0, title: "x" }];               // entry outside the data range
    await S.catWrite(h.link, 1, 1, Object.assign(new Uint8Array(512), G.catEntriesBytes(bad)));
    assert.equal(await status(S.catCommit(h.link, 1, G.catHeader(2, bad, END))), 7);
    assert.throws(() => S.songWrite(h.link, 16384, new Uint8Array(100)), /whole blocks/);
    assert.equal((await G.library(S, h.link)).seq, 1);
  } finally { await end(h); }
});

test("e: interrupted upload keeps the previous catalog", async () => {
  const state = path.join(TMP, "e3.state");
  let h = await session(state);
  const first = G.packSong([stem(3000, 1)], { title: "kept" });
  await G.upload(S, h.link, first);
  // a link that dies on the second SONG_WRITE
  let writes = 0;
  const dying = { call: (cmd, ...a) => (cmd === S.SONG_WRITE && ++writes === 2 ? Promise.reject(new S.InstallError("device closed the connection")) : h.link.call(cmd, ...a)) };
  const big = G.packSong([stem(30000, 2)], { title: "lost" });
  await assert.rejects(G.upload(S, dying, big), (e) => e.catalogKept === true);
  await end(h);
  h = await session(state); // reconnect: same card
  try {
    const lib = await G.library(S, h.link);
    assert.deepEqual([lib.seq, lib.entries.map((e) => e.title)], [1, ["kept"]]);
  } finally { await end(h); }
});

// ---- (f) device tuning record (tune.mjs) == tools/sprl_tune.py (itself checked against tune.c) ----
const hexOf = (b) => Buffer.from(b).toString("hex");
const unhex = (h) => new Uint8Array(Buffer.from(h, "hex"));

test("f: fields, defaults, pack == sprl_tune.py", () => {
  const [fields, def, owner, win] = JSON.parse(py("import json, sprl_tune as t; print(json.dumps([t.FIELDS, t.pack(t.defaults()).hex(), t.OWNER, t.window(7733248)]))"));
  assert.deepEqual(T.FIELDS, fields);
  assert.equal(hexOf(T.pack(T.defaults())), def);
  assert.deepEqual([T.OWNER, T.storeWindow(CAP), T.storeWindow(262144)], [owner, win, 0]);
  assert.equal(win, 7569600);
  assert.deepEqual(T.GROUPS.flatMap(([, a, b]) => [T.I[a], T.I[b]]), [0, 27, 28, 38, 39, 56, 57, 58, 59, 68, 69, 74, 75, 78, 79, 80]); // every field, in order
  assert.equal(T.N, 79);
});

test("f: load == sprl_tune.load (ok, clamped, insane, corrupt, short, long, empty)", () => {
  const d = T.defaults(), set = (o) => { const v = d.slice(); for (const [k, x] of Object.entries(o)) v[T.I[k]] = x; return v; };
  const raw = (v, { version = 1, count = v.length, xor = 0 } = {}) => {
    const b = new Uint8Array(8 + 2 * v.length), dv = new DataView(b.buffer);
    dv.setUint16(0, version, true); dv.setUint16(2, count, true);
    v.forEach((x, i) => dv.setUint16(4 + 2 * i, x, true));
    dv.setUint32(4 + 2 * v.length, (G.crc32(b.subarray(0, 4 + 2 * v.length)) ^ xor) >>> 0, true);
    return b;
  };
  const custom = set({ fader_full: 3500, pair_mv: 2200, led_1: 1, led_2: 0 });
  const recs = [
    T.pack(custom), T.pack(set({ budget_pct: 99, deadband: 0 })), T.pack(set({ track_mv_3: 383 })),
    T.pack(set({ play_mv_1: 1547 })), T.pack(set({ pair_mv: 1400 })), T.pack(set({ pair_mv: 50 })),
    T.pack(set({ sag_a: 2000, sag_r_rwd: 2000 })), T.pack(set({ led_8: 0 })), T.pack(set({ vup_mv_lo: 1990 })),
    raw(custom, { version: 2 }), raw(custom, { count: 0 }), raw(custom, { xor: 1 }), raw(custom.slice(0, 10)),
    raw([...custom, 5, 6]), new Uint8Array(0), new Uint8Array(3),
  ];
  const want = JSON.parse(py(`import json, sprl_tune as t
out = []
for h in sys.argv[1:]:
    s, v, why = t.load(bytes.fromhex(h))
    out.append([s, t.pack(v).hex(), why])
print(json.dumps(out))`, ...recs.map(hexOf)));
  const got = recs.map((b) => { const r = T.load(b); return [r.status, hexOf(T.pack(r.values)), r.why]; });
  assert.deepEqual(got, want);
  assert.deepEqual([...new Set(got.map((g) => g[0]))].sort(), [0, 1, 2, 3]);
});

test("f: json round trip, refusals, problem() like sprl_tune.check", () => {
  const v = T.defaults();
  v[T.I.late_ms] = 12;
  assert.deepEqual(T.fromJson(JSON.parse(JSON.stringify(T.toJson(v)))), v);
  assert.deepEqual(T.fromJson({ version: 1, fields: { late_ms: 12 } }), v);
  assert.deepEqual(T.toJson(v), JSON.parse(py("import json, sprl_tune as t; print(json.dumps(t.to_json(t.from_json(json.loads(sys.argv[1])))))", JSON.stringify(T.toJson(v)))));
  for (const bad of [{ version: 1, fields: { nope: 1 } }, { version: 2, fields: {} }, { fields: {} }, { version: 1, fields: { late_ms: 1.5 } },
    { version: 1, fields: { late_ms: -1 } }, { version: 1, fields: { late_ms: true } }, null, { version: 1, fields: [] }])
    assert.throws(() => T.fromJson(bad), T.TuneError);
  assert.equal(T.problem(v), "");
  v[T.I.late_ms] = 61;
  assert.equal(T.problem(v), "late_ms = 61 is outside 0..60 (ms: snap late window)");
  v[T.I.late_ms] = 30; v[T.I.led_3] = 0;
  assert.match(T.problem(v), /led_1\.\.led_8/);
});

test("f: store copies == sprl_tune.save_plan (alternate, header last, fallback, wrap, delete)", () => {
  const apply = (w, plan) => { w = w.slice(); for (const [off, data] of plan) w.set(data, off * 512); return w; };
  const recs = [T.pack(T.defaults()), T.pack(T.defaults().map((x, i) => (i === T.I.cy_lr4 ? 150 : x))), new Uint8Array([1, 2, 3])];
  let w = new Uint8Array(64 * 512);
  assert.equal(T.record(w).length, 0);
  for (const r of recs) {
    const plan = T.savePlan(w, r);
    assert.equal(plan[1][1].length, 512);
    assert.ok(plan[0][0] === plan[1][0] + 1);                       // data first, header last
    eqBytes(T.record(apply(w, plan.slice(0, 1))), T.record(w), "a save cut before its header keeps the previous record");
    w = apply(w, plan);
    eqBytes(T.record(w), r, "newest");
  }
  assert.deepEqual([T.newest(w).copy, T.newest(w).h.seq], [0, 3]);
  const want = py(`import sprl_tune as t
w = bytes(64 * 512)
for h in sys.argv[1:]:
    for off, d in t.save_plan(w, bytes.fromhex(h)):
        w = w[:off * 512] + d + w[off * 512 + len(d):]
print(w.hex())`, ...recs.map(hexOf)).trim();
  assert.equal(hexOf(w), want);
  const bad = w.slice(); bad[1 * 512] ^= 1;                          // newest copy's data corrupt
  eqBytes(T.record(bad), recs[1], "falls back to the other copy");
  assert.equal(T.record(apply(w, T.DELETE_PLAN)).length, 0);
  const seqs = (a, b) => { // copy 0 seq a, copy 1 seq b, empty records
    let x = new Uint8Array(64 * 512);
    x = apply(x, T.savePlan(x, new Uint8Array(0)));
    new DataView(x.buffer).setUint32(12, a, true); new DataView(x.buffer).setUint32(24, G.crc32(x.subarray(0, 24)), true);
    x.copyWithin(32 * 512, 0, 512);
    new DataView(x.buffer).setUint32(32 * 512 + 12, b, true); new DataView(x.buffer).setUint32(32 * 512 + 24, G.crc32(x.subarray(32 * 512, 32 * 512 + 24)), true);
    return T.newest(x).copy;
  };
  assert.deepEqual([seqs(0xFFFFFFFF, 0), seqs(5, 4), seqs(4, 5)], [1, 0, 1]); // 0 is newer than 0xFFFFFFFF
});

test("f: timeouts, needStore == sprl_install", () => {
  const want = JSON.parse(py("import json, sprl_install as i; print(json.dumps([i.timeout_for(i.STORE_READ), i.timeout_for(i.STORE_WRITE, 16384), i.timeout_for(i.STORE_WRITE, 512), i.STORE_READ, i.STORE_WRITE]))"));
  assert.deepEqual([S.timeoutFor(S.STORE_READ), S.timeoutFor(S.STORE_WRITE, 32), S.timeoutFor(S.STORE_WRITE, 1)].map(Math.round), want.slice(0, 3).map((s) => Math.round(s * 1000)));
  assert.deepEqual([S.STORE_READ, S.STORE_WRITE], want.slice(3));
  assert.throws(() => S.needStore({ proto: 4, version: "0.5.0" }), /0\.6\.0 or later/);
  S.needStore({ proto: 5, version: "0.6.0" });
});

test("f: read, write, reset against the real installer core; refusals; sprl_tune.py reads it", async () => {
  const state = path.join(TMP, "f1.state");
  const h = await session(state);
  try {
    S.needStore(await S.info(h.link));
    assert.deepEqual(await T.read(S, h.link), { status: T.NONE, values: T.defaults(), why: "" });
    const v = T.defaults();
    v[T.I.scan_ms] = 10; v[T.I.led_1] = 1; v[T.I.led_2] = 0;
    await T.write(S, h.link, v);
    await T.write(S, h.link, v);                                      // second save: copy 1, seq 2
    assert.deepEqual(await T.read(S, h.link), { status: T.OK, values: v, why: "" });
    // host.c keeps the mod area at file offset 64 MiB: sprl_tune.py reads the same window
    const got = JSON.parse(py(`import json, sprl_tune as t
f = open(sys.argv[1], 'rb'); f.seek((131072 + 192) * 512); w = f.read(64 * 512)
print(json.dumps([t.newest(w)[0], t.newest(w)[1]['seq'], t.load(t.record(w))[1]]))`, state));
    assert.deepEqual(got, [1, 2, v]);
    const bad = v.slice(); bad[T.I.led_3] = 0;
    await assert.rejects(T.write(S, h.link, bad), /led_1\.\.led_8/);  // refused before the device
    assert.equal(await status(h.link.call(S.STORE_READ, Uint8Array.of(64, 0, 0, 0, 1, 0))), 3);
    assert.equal(await status(h.link.call(S.STORE_READ, Uint8Array.of(63, 0, 0, 0, 2, 0))), 3);
    assert.equal(await status(S.storeWrite(h.link, 64, new Uint8Array(512))), 3);
    assert.equal(await status(S.storeWrite(h.link, 63, new Uint8Array(1024))), 3);
    await assert.rejects(S.storeRead(h.link, 63, 2), /blocks 0\.\.63/);
    await T.reset(S, h.link);
    assert.deepEqual(await T.read(S, h.link), { status: T.NONE, values: T.defaults(), why: "" });
  } finally { await end(h); }
});

// ---- run ---------------------------------------------------------------------------------------
let fail = 0;
for (const [name, fn] of tests) {
  try { await fn(); console.log(`ok   ${name}`); } catch (e) { fail++; console.log(`FAIL ${name}\n     ${e.stack.split("\n").slice(0, 3).join("\n     ")}`); }
}
fs.rmSync(TMP, { recursive: true, force: true });
console.log(fail ? `FAIL (${fail} of ${tests.length})` : `PASS (${tests.length} tests)`);
process.exit(fail ? 1 : 0);
