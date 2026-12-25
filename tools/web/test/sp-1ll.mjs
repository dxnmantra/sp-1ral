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
// (g) chord sound, chains, note track, pre-stretch in the song: == vectors/song.bin (decoded by
//     test_engine.c), == sprl_song.pack, chain records through the engine's C parse + pack
// (h) chain presets: save -> export -> import -> apply byte-identical, cost line, warnings
// (i) note track: pitch classes on a synthetic melody, tuning, size, the device's segment math
// (j) pre-stretch: length, pitch kept, a click track re-detects at the new tempo
// (l) jam pool: made against the real C core; its index read == sprl_song.pool_jams
// (n) folder queue (batch.mjs): grouping; 10 songs, one failing, retry, re-import skipped, card full
// (o) the rack's meter (chains.mjs admit): songCost when nothing is refused, busy / no-room refusals, the split; mac_def
//     on the smallest card with a song region, cancel, lost link (real C core)
// (s) the summary (summary.mjs): the signal chain's cards from the song and the set; the processor check against the
//     engine at the device's cap (what it lists as refused nacks there, what it says fits does not); the preview's cap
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
import * as C from "../sp-1ll/chains.mjs";
import * as N from "../sp-1ll/notes.mjs";
import * as J from "../sp-1ll/jam.mjs";
import * as X from "../sp-1ll/jamedit.mjs";
import * as Z from "../sp-1ll/stretch.mjs";
import * as SETM from "../sp-1ll/set.mjs";
import * as BK from "../sp-1ll/bake.mjs";
import * as ME from "../sp-1ll/macedit.mjs";
import * as LV from "../sp-1ll/live.mjs";
import * as WA from "../sp-1ll/wash.mjs";
import * as SM from "../sp-1ll/summary.mjs";
import * as SPD from "../sp-1ll/speeds.mjs";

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
             key=o["key"], key_hand=o["key_hand"], roles=o.get("roles"), names=o.get("names"), trims=o.get("trims"), lofi=o.get("lofi", 0), pan=o.get("pan"), hot_cues=o.get("hot_cues"))
open(sys.argv[2], "wb").write(img)`;

test("w: the baked wash's tracks and table (header byte 499, the image's last block) == sprl_song.pack", () => {
  const pcm = [stem(1300, 1), stem(1300, 2)], b4 = stem(650, 4), bakes = [stem(650, 3), b4.map((v, i) => b4[i & ~1])];
  const js = G.packSong(pcm, { title: "bk", bpm: 120, tflags: G.T_GRID, lofi: 1, wash: { group: 3, amt: [128, 255], shift: 1, tracks: bakes } }), out = path.join(TMP, "bk.sp1l");
  py(`import array, sprl_song as s
st = []
for f in sys.argv[2:]:
    a = array.array("h"); a.frombytes(open(f, "rb").read()); st.append(a)
img = s.pack(st[:2], title="bk", bpm=120, lofi=1, bakes=st[2:], bake_group=3, bake_shift=1, bake_amounts=[128, 255, 9, 9])
assert s.parse_bake_table(img)["amounts"] == [128, 255, 0, 0]
assert s.parse_bake_table(s.pack(st[:2], bakes=st[2:], bake_group=1))["amounts"] == [255, 0, 0, 0]
assert [(x["stem"], x["level"]) for x in s.parse_bake_table(img)["bakes"]] == [(0, 1), (1, 1)] and s.parse_bake_table(img)["levels"] == 1
s.check(img)
open(sys.argv[1], "wb").write(img)`, out, ...pcm.map(raw), ...bakes.map(raw));
  eqBytes(js, fs.readFileSync(out), "image bytes (bakes)");
  const t = G.parseBakeTable(js), h = G.parseSongHeader(js, js.length / 512);
  assert.equal(h.bakes, 1); // (the levels: a track a washed stem and level)
  assert.deepEqual([t.group, t.amt, t.shift, t.levels, t.bakes.map((x) => [x.mono, x.stem, x.level])], [3, [128, 255, 0, 0], 1, 1, [[false, 0, 1], [true, 1, 1]]]); // (a stem's amount: its share in the wash; outside the group none, none given all of it)
  { const one = G.parseBakeTable(G.packSong(pcm, { lofi: 1, wash: { group: 1, shift: 1, tracks: bakes } })); assert.deepEqual([one.amt, one.levels, one.bakes.map((x) => [x.stem, x.level])], [[255, 0, 0, 0], 2, [[0, 1], [0, 2]]]); }
  assert.throws(() => G.packSong(pcm, { lofi: 1, wash: { group: 3, shift: 1, tracks: [bakes[0]] } }), /bake tracks/); // (a track short of a level)
  // tracks encoded already (the studio's worker) pack as their samples do
  eqBytes(G.packSong(pcm, { title: "bk", bpm: 120, tflags: G.T_GRID, lofi: 1, wash: { group: 3, amt: [128, 255], shift: 1, tracks: [A.encodeStem(bakes[0]), bakes[1]] } }), js, "an encoded track");
  assert.equal(t.bakes[1].start + t.bakes[1].len, js.length / 512 - 1);
  eqBytes(new Uint8Array(A.decodeStem(js.subarray(t.bakes[0].start * 512, (t.bakes[0].start + t.bakes[0].len) * 512)).buffer).subarray(0, 4 * 600),
    new Uint8Array(A.decodeStem(A.encodeStem(bakes[0])).buffer).subarray(0, 4 * 600), "bake 1's blocks");
  assert.equal(G.parseBakeTable(G.packSong(pcm, {})), null);
  // another note track put into a packed song (song.mjs withNotes: a stem's analysis that landed after the pack): the
  // image packSong makes with those notes, byte for byte, with bakes (their tracks move, the table says where to) and without
  { const few = [[G.noteEntry(2, 3), G.noteEntry(2, 3)], null], many = [[...Array(700)].map((_, i) => G.noteEntry(i % 12, 3 + i % 4)), [G.noteEntry(9, 7), G.noteEntry(null)]];
    const base = (wash) => ({ title: "bk", bpm: 120, tflags: G.T_GRID, lofi: 1, ...(wash ? { wash: { group: 3, amt: [128, 255], shift: 1, tracks: bakes } } : {}) });
    for (const wash of [true, false]) {
      const of = (notes, more = {}) => G.packSong(pcm, { ...base(wash), ...more, ...(notes ? { notes, notes_cents: -7 } : {}) }), put = (img, notes, more = {}) => G.withNotes(img, { ...base(wash), ...more, notes, notes_cents: -7 });
      const none = of(null), a = of(few), b = of(many);
      assert.ok(b.length > a.length && a.length > none.length, "a longer note track: more blocks");
      eqBytes(put(none, few), a, `no notes -> notes (bakes ${wash})`); eqBytes(put(a, many), b, `notes -> a longer track (bakes ${wash})`);
      eqBytes(put(b, few), a, `-> a shorter one (bakes ${wash})`); eqBytes(put(b, null), none, `-> none (bakes ${wash})`); eqBytes(put(a, few), a, "the same notes: the same image");
      eqBytes(put(of(null, { bpm: 0, tflags: 0 }), few, { bpm: 0, tflags: 0 }), of(few, { bpm: 0, tflags: 0 }), "a song with no grid: its 50 ms segments' bit");
      if (wash) assert.deepEqual(G.parseBakeTable(put(a, many)).bakes.map((x) => x.start - (b.length - a.length) / 512), G.parseBakeTable(a).bakes.map((x) => x.start), "the bake tracks moved by the note track's blocks");
    } }
  const bad = js.slice(); bad[bad.length - 500] ^= 1;
  assert.equal(G.parseBakeTable(bad), null);
  // a table from before a track a stem (its magic): no bakes, the studio bakes the song again
  { const old = js.slice(), b = old.subarray(old.length - 512); b[7] = 0x31; new DataView(b.buffer, b.byteOffset).setUint32(508, G.crc32(b.subarray(0, 508)), true); assert.equal(G.parseBakeTable(old), null); }
});

// The wash as a player from before byte 199 finds it (its parse rule, to the letter): all after the
// stems and the note track up to the table is the wash, one length a track; null: no wash.
function oldWash(img) {
  const d = new DataView(img.buffer, img.byteOffset), blocks = img.length / 512, frames = d.getUint32(16, true), sh = G.parseSongHeader(img).stems.map((x) => x.lofi);
  let end = 1, bsh = 1;
  for (let i = 0; i < 4; i++) {
    const start = d.getUint32(48 + 16 * i, true), len = d.getUint32(52 + 16 * i, true);
    if (len) { bsh = sh[i] ? bsh : 0; end = Math.max(end, start + len); }
  }
  const nst = d.getUint32(492, true), nlen = d.getUint16(496, true);
  if (nst >= 1 && nlen >= 2) end = Math.max(end, nst + nlen);
  const nb = img[499] & 15, nt = nb * [0, 1, 2, 3].filter((i) => img[499] >> 4 + i & 1).length, room = Math.max(0, blocks - 1 - end);
  const need = Math.floor((Math.floor((frames + bsh) / (1 << bsh)) + 504) / 505);
  if (!(nt && nb <= 8 && nt <= 28 && room && room % nt === 0 && room / nt >= need)) return null;
  return { bake: end, blen: room / nt, last: Math.floor((frames - 1) / (505 << bsh)) }; // last: the last block of a track it can read (a frame of the song)
}

test("w: a song with baked speeds and a wash on a player from before byte 199: no wash (2 tracks or more), or the wash itself (one track), never a speed track", () => {
  const pcm = [1, 2, 3, 4].map((k) => stem(1300, k)), bake = stem(650, 5), o = { bpm: 120, tflags: G.T_GRID, lofi: 1 };
  let pads = 0, plain = 0, packed = 0, long = 0;
  assert.deepEqual(oldWash(G.packSong(pcm, { ...o, wash: { group: 3, tracks: [bake, bake] } })), { bake: 9, blen: 2, last: 1 }); // (the rule finds a song without speeds' wash)
  for (let levels = 1; levels <= 8; levels++) for (let group = 1; group < 16; group++) for (const speeds of [[1], [-3], [-1, 2], [-3, -2, -1, 1, 2, 3]]) {
    const nt = levels * [0, 1, 2, 3].filter((i) => group >> i & 1).length, w = { group, tracks: Array(nt).fill(bake) };
    if (nt > 28) { assert.throws(() => G.packSong(pcm, { ...o, speeds, wash: w }), /tracks at most/); continue; }
    const img = G.packSong(pcm, { ...o, speeds, wash: w }), t = G.parseBakeTable(img), old = oldWash(img), sp = t.speeds.reduce((a, x) => a + x.len, 0);
    const tb = G.tableBlocks(nt + t.speeds.length), pad = img.length / 512 - tb - (t.speeds.at(-1).start + t.speeds.at(-1).len);
    assert.equal(t.speeds.length, speeds.length * (4 + nt)); // every stem and every wash track at every step
    assert.equal(pad, G.speedPad(sp, nt, tb)); pads += pad; plain += !pad; packed++; long += tb > 1;
    if (nt > 1) { assert.equal(old, null, `${levels} levels, group ${group}, speeds ${speeds}`); continue; }
    // one track: found where it is; every block the old player can read of it (a frame of the song) is the track's own
    assert.equal(old.bake, t.bakes[0].start); assert.ok(old.blen > t.bakes[0].len && old.last < t.bakes[0].len);
  }
  assert.ok(pads > 10 && plain > 10 && packed > 100 && long > 100);
  // what the old player sees past the wash's own blocks (the speed tracks, the pad, the table's blocks past its first) never divides
  for (let nt = 2; nt <= 28; nt++) for (let tb = 1; tb <= 7; tb++) for (let sp = 1; sp < 400; sp++) assert.notEqual((sp + G.speedPad(sp, nt, tb) + tb - 1) % nt, 0);
});

test("w: the baked speeds (header byte 199, every stem at a step in the table) == sprl_song.pack; a song with none: the bytes of before", () => {
  const pcm = [stem(1300, 1), stem(1300, 2)], bakes = [stem(650, 3), stem(650, 4)], o = { title: "sp", bpm: 120, tflags: G.T_GRID, lofi: 1 };
  const js = G.packSong(pcm, { ...o, speeds: [2, -1] }), jw = G.packSong(pcm, { ...o, speeds: [-2], speedPitch: true, wash: { group: 3, shift: 1, tracks: bakes } });
  const out = path.join(TMP, "sp.sp1l"), outw = path.join(TMP, "spw.sp1l");
  py(`import array, sprl_song as s
st = []
for f in sys.argv[3:]:
    a = array.array("h"); a.frombytes(open(f, "rb").read()); st.append(a)
img = s.pack(st[:2], title="sp", bpm=120, lofi=1, speeds=[2, -1])
s.check(img)
t = s.parse_bake_table(img)
assert img[199] == 0x14 and t["levels"] == 0 and t["bakes"] == [] and [(x["step"], x["stem"], x["level"]) for x in t["speeds"]] == [(-1, 0, 0), (-1, 1, 0), (2, 0, 0), (2, 1, 0)]
assert s.pack(st[:2], title="sp", bpm=120, lofi=1, speeds=[])[199] == 0
open(sys.argv[1], "wb").write(img)
img = s.pack(st[:2], title="sp", bpm=120, lofi=1, speeds=[-2], speed_pitch=True, bakes=st[2:], bake_group=3, bake_shift=1)
s.check(img)
assert [(x["step"], x["stem"], x["level"]) for x in s.parse_bake_table(img)["speeds"]] == [(-2, 0, 0), (-2, 1, 0), (-2, 0, 1), (-2, 1, 1)]
import struct, zlib
for at, v in ((15, 3), (16 + 16 * 5 + 10, 0), (16 + 16 * 3 + 11, -1 & 255)):  # a step short of a track; a wash track's level, a stem's step named wrong: refused
    bad = bytearray(img); tb = len(bad) - 512; bad[tb + at] = v
    struct.pack_into("<I", bad, tb + 508, zlib.crc32(bytes(bad[tb:tb + 508])))
    try:
        s.check(bytes(bad)); raise SystemExit("a song with an incomplete speed step passed")
    except s.SongError:
        pass
big = s.pack(st[:2], title="sp", bpm=120, lofi=1, speeds=[-3, -2, -1, 1, 2, 3], bakes=st[2:] + st[2:], bake_group=3, bake_shift=1)
s.check(big)
assert len(s.parse_bake_table(big)["speeds"]) == 36 and s.table_blocks(40) == 2 and s.table_blocks(28) == 1 and s.table_blocks(59) == 2 and s.table_blocks(60) == 3
open(sys.argv[2] + ".big", "wb").write(big)
for bad in ([0], [4], [1, 1]):
    try:
        s.pack(st[:2], speeds=bad); raise SystemExit("bad speeds passed")
    except s.SongError:
        pass
open(sys.argv[2], "wb").write(img)`, out, outw, ...pcm.map(raw), ...bakes.map(raw));
  eqBytes(js, fs.readFileSync(out), "image bytes (speeds)");
  eqBytes(jw, fs.readFileSync(outw), "image bytes (speeds and bakes)");
  // 2 levels of 2 washed stems at all six steps: 40 tracks, a table of 2 blocks; every wash track again at every step
  const big = G.packSong(pcm, { ...o, speeds: [-3, -2, -1, 1, 2, 3], wash: { group: 3, shift: 1, tracks: [...bakes, ...bakes] } }), tbig = G.parseBakeTable(big);
  eqBytes(big, fs.readFileSync(outw + ".big"), "image bytes (a table of 2 blocks)");
  assert.deepEqual([G.tableBlocks(28), G.tableBlocks(29), G.tableBlocks(59), G.tableBlocks(60), tbig.bakes.length, tbig.speeds.length], [1, 2, 2, 3, 4, 36]);
  assert.deepEqual(tbig.speeds.slice(0, 6).map((x) => [x.step, x.stem, x.level]), [[-3, 0, 0], [-3, 1, 0], [-3, 0, 1], [-3, 0, 2], [-3, 1, 1], [-3, 1, 2]]);
  { const bad = big.slice(), b = bad.subarray(bad.length - 512); b[10] ^= 1; new DataView(b.buffer, b.byteOffset).setUint32(508, G.crc32(b.subarray(0, 508)), true); assert.equal(G.parseBakeTable(bad), null, "a wash track's level in the table's second block"); }
  { const enc = G.packSong(pcm, { ...o, speeds: [2], wash: { group: 3, shift: 1, tracks: bakes.map((x) => A.encodeStem(x)) } }), raw2 = G.packSong(pcm, { ...o, speeds: [2], wash: { group: 3, shift: 1, tracks: bakes } });
    assert.deepEqual(G.parseBakeTable(enc).speeds.map((x) => x.len), G.parseBakeTable(raw2).speeds.map((x) => x.len)); } // (a wash track given encoded: decoded for its speeds)
  // the tracks: the steps up, the stems in order, a slowed one longer; after the stems
  const t = G.parseBakeTable(js), h = G.parseSongHeader(js), stored = 650;
  assert.deepEqual(t.speeds.map((x) => [x.step, x.stem, x.len]), [[-1, 0, 2], [-1, 1, 2], [2, 0, 1], [2, 1, 1]]);
  assert.equal(G.speedFrames(stored, -1), 867); assert.equal(G.speedFrames(stored, 2), 434); assert.equal(G.speedFrames(stored, -2), 975);
  assert.equal(t.speeds[0].start, Math.max(...h.stems.map((x) => x.start + x.len)));
  const tw = G.parseBakeTable(jw);
  assert.equal(jw[199], 0x82); assert.deepEqual([tw.levels, tw.bakes.length, tw.speeds.map((x) => [x.step, x.stem, x.level, x.len])], [1, 2, [[-2, 0, 0, 2], [-2, 1, 0, 2], [-2, 0, 1, 2], [-2, 1, 1, 2]]]);
  // after the wash's tracks; 8 blocks of them beside 2 wash tracks: the empty block before the table
  assert.ok(tw.bakes[1].start + tw.bakes[1].len === tw.speeds[0].start && tw.speeds[3].start + tw.speeds[3].len + 1 === jw.length / 512 - 1);
  assert.deepEqual([G.speedPad(4, 2), G.speedPad(5, 2), G.speedPad(4, 1), G.speedPad(0, 2), G.speedPad(4, 0), G.speedPad(5, 2, 2), G.speedPad(4, 2, 2)], [1, 0, 0, 0, 0, 1, 0]);
  // a step's track is the x 1 track through the player's Hermite at its Q16 ratio: at x 2 every other frame, to the sample
  const x = G.lofi(pcm[0], 1), up = G.speedTrack(x, 3);
  assert.equal(up.length, x.length / 2); for (let k = 0; k < up.length / 2; k++) assert.equal(up[2 * k], x[4 * k]);
  const dn = G.speedTrack(x, -3); assert.equal(dn.length, 2 * x.length); for (let k = 0; k < x.length / 2; k++) assert.equal(dn[4 * k], x[2 * k]);
  // none asked: the image of before, byte for byte; too many tracks: refused
  eqBytes(G.packSong(pcm, { ...o, speeds: [] }), G.packSong(pcm, o), "no speeds");
  assert.equal(G.packSong(pcm, o)[199], 0);
  assert.throws(() => G.packSong(pcm, { speeds: [0] }), /speeds/);
});

test("w: the wash: bakes from render.wasm, the same twice; the audition's samples are the baked track's; the fader's ends; a seek", async () => {
  const wasm = fs.readFileSync(new URL("../sp-1ll/render.wasm", import.meta.url));
  const F = 24000 * 3, sig = (seed) => Int16Array.from({ length: 2 * F }, (_, i) => Math.round(9000 * Math.sin(i * 0.011 * seed) * (0.6 + 0.4 * Math.sin(i * 0.00021 * seed))));
  const pcm = [sig(1), sig(2), sig(3)], { group, rest } = WA.sums(pcm, 0b011), wash = WA.washDef(3);
  assert.deepEqual([group[1000], rest[1000]], [Math.max(-32768, Math.min(32767, pcm[0][1000] + pcm[1][1000])), pcm[2][1000]]);
  const bakes = WA.renderBakes(await WA.washEngine(wasm), wash, group, 1), again = WA.renderBakes(await WA.washEngine(wasm), wash, group, 1);
  assert.equal(bakes.length, 3);
  bakes.forEach((b, k) => { eqBytes(new Uint8Array(b.buffer), new Uint8Array(again[k].buffer), `bake ${k + 1} twice`); assert.ok(b.subarray(2 * 24000).some((v) => Math.abs(v) > 500), `bake ${k + 1} sounds`); });
  assert.ok(bakes[0].some((v, i) => v !== bakes[2][i]), "the levels differ");
  bakes.forEach((b, k) => assert.ok(b.subarray(0, 2 * 960).some((v) => Math.abs(v) > 200), `bake ${k + 1} starts with sound (its windows filled from the song's first second)`));
  // the audition: the player at the fader's top, nothing else, is the last bake's track, sample for sample, through the
  // player's last step (M: the device's master at the volume a start has; its gain and soft limiter)
  const ME = await WA.washEngine(wasm), M = (v) => ME.sp1ll_wash_master(v);
  assert.deepEqual([M(0), M(16384), M(-16384), M(32767 * 4) < 32767, M(1e9) <= 32767], [0, 9216, -9216, true, true], "the master: 9/16 of a sample under the knee, bent and never over full scale above it");
  const play = async (fader, r, dev = {}) => {
    const p = new WA.WashPlayer(await WA.washEngine(wasm), group, r, 1), out = new Int16Array(2 * F), w = { ...wash, devices: { ...wash.devices, ...dev } };
    p.set(WA.washPar(w, 0, fader));
    while (p.pos < F) { const at = p.pos; out.set(p.run(), 2 * at); }
    return out;
  };
  eqBytes(new Uint8Array((await play(255, null)).buffer), new Uint8Array(Int16Array.from(bakes[2], M).buffer), "audition at the top == bake 3");
  const mid = await play(170, null); // 2 / 3 of the travel: bake 2 (the gains are sin, cos of floats: within a step)
  assert.ok(mid.every((v, i) => Math.abs(v - M(bakes[1][i])) <= 1), "audition at 2/3 == bake 2");
  const dry = await play(0, rest); // the bottom: the dry group and the rest
  assert.ok(dry.every((v, i) => v === M(group[i] + rest[i])), "the bottom is the dry mix");
  const half = await play(42, null); // between the dry group and bake 1: both
  assert.ok(half.some((v, i) => v !== M(group[i])) && half.some((v, i) => v !== M(bakes[0][i])));
  // a device at an amount changes the mix; at 0 it is not run
  const ring = await play(255, null, { ring: { ...wash.devices.ring, amount: 255 } }), space = await play(255, null, { space: { ...wash.devices.space, amount: 200 } });
  assert.ok(ring.some((v, i) => v !== M(bakes[2][i])) && space.some((v, i) => v !== M(bakes[2][i])));
  // the audition's own switches (listening only): the stems themselves in place of the two sums are the same mix; "wash only"
  // is the bake track at the sounding level, sample for sample, the dry group and the rest left out (devices at their minimum);
  // a muted stem is in neither sum
  // (the make-up's gains: measured as the bake measures them, a washed stem at a time)
  const gainsOf = async (mask, amt = null) => { const e = await WA.washEngine(wasm); return pcm.map((p, i) => [p, WA.share(mask, amt, i)]).filter(([, a]) => a > 0).map(([p, a]) => WA.measureGains(e, wash, WA.gainSegments(p, 1), a, 1)); };
  const live = async (mask, mute, fader, only) => {
    const q = new WA.WashPlayer(await WA.washEngine(wasm), null, null, 1), out = new Int16Array(2 * F);
    q.mix(pcm, mask, mute); q.set(WA.washPar(wash, 0, fader, only, await gainsOf(mask)));
    assert.equal(q.frames, F);
    while (q.pos < F) { const at = q.pos; out.set(q.run(), 2 * at); }
    return out;
  };
  // (a wash a washed stem, as the device has a track a stem: the mix at a level is the sum of the stems' tracks there)
  const both = await play(170, rest), tr = WA.renderStemBakes(await WA.washEngine(wasm), wash, pcm, 0b011, null, 1), c16 = (v) => Math.max(-32768, Math.min(32767, v));
  assert.equal(tr.length, 6);
  { const a = await live(0b011, 0, 170, false), d = a.reduce((m, v, i) => Math.max(m, Math.abs(v - M(tr[1][i] + tr[4][i] + pcm[2][i]))), 0);
    assert.ok(d <= 2, `the stems as they play == the stems' tracks at the level and the rest (${d})`); }
  eqBytes(new Uint8Array((await live(0b011, 0, 255, true)).buffer), new Uint8Array(Int16Array.from(tr[2], (v, i) => M(v + tr[5][i])).buffer), "wash only at the top == the stems' top tracks summed");
  assert.ok((await live(0b011, 0, 170, true)).every((v, i) => Math.abs(v - M(tr[1][i] + tr[4][i])) <= 2), "wash only at 2/3 == the stems' second tracks, the rest not in it");
  assert.ok((await live(0b011, 0, 0, true)).every((v) => v === 0), "wash only at the bottom: nothing (the dry group is a dry part)");
  { const m = await live(0b011, 0b100, 0, false), g1 = await live(0b011, 0b010, 0, false);
    assert.ok(m.every((v, i) => v === M(group[i])), "a muted stem outside the group: the group alone");
    assert.ok(g1.every((v, i) => v === M(pcm[0][i] + pcm[2][i])), "a muted stem of the group: not in the wash's input either"); }
  // a stem's amount: that share of it goes into the wash (and is what a bake replaces), the rest of it stays beside; at
  // the bottom the mix is whole whatever the amounts; the stems as they play == the two sums
  { const amt = [128, 255, 77], sm = WA.sums(pcm, 0b011, amt), a = 128 / 255;
    assert.ok(sm.group.every((v, i) => Math.abs(v - (a * pcm[0][i] + pcm[1][i])) <= 0.5) && sm.rest.every((v, i) => Math.abs(v - ((1 - a) * pcm[0][i] + pcm[2][i])) <= 0.5), "the two sums by the amounts (a stem outside the group: all beside)");
    assert.deepEqual([WA.groupOf([0, 3, 255, 0]), WA.share(0b01, null, 0), WA.share(0b01, [128], 1)], [0b0110, 1, 0]);
    const ga = await gainsOf(0b011, amt);
    const run = async (f, mk) => { const q = mk(await WA.washEngine(wasm)), out = new Int16Array(2 * F); q.set(WA.washPar(wash, 0, f, false, ga)); while (q.pos < F) { const at = q.pos; out.set(q.run(), 2 * at); } return out; };
    const viaStems = await run(170, (w) => { const q = new WA.WashPlayer(w, null, null, 1); q.mix(pcm, 0b011, 0, amt); return q; });
    const ta = WA.renderStemBakes(await WA.washEngine(wasm), wash, pcm, 0b011, amt, 1, 0), da = viaStems.reduce((m, v, i) => Math.max(m, Math.abs(v - M(ta[1][i] + ta[4][i] + pcm[2][i]))), 0);
    assert.ok(da <= 3, `amounts: the stems as they play == the stems' tracks (dry share and wash) at the level, and the stem beside (${da})`);
    assert.ok(viaStems.some((v, i) => v !== both[i]), "an amount under full: another mix");
    const dry0 = await run(0, (w) => { const q = new WA.WashPlayer(w, null, null, 1); q.mix(pcm, 0b011, 0, amt); return q; });
    assert.ok(dry0.every((v, i) => Math.abs(v - M(pcm[0][i] + pcm[1][i] + pcm[2][i])) <= 1), "at the bottom the whole mix, whatever the amounts"); }
  // a washed stem muted while it plays: cut at once, tail and all (its wash runs on unheard), and whole at once when it
  // is back, as the device's track under a cut
  { const g1 = await gainsOf(0b001);
    const mk = async () => { const q = new WA.WashPlayer(await WA.washEngine(wasm), null, null, 1); q.mix(pcm, 0b001, 0, null); q.set(WA.washPar(wash, 0, 255, true, g1)); while (q.pos < F / 2) q.run(); return q; };
    const q = await mk(), ref = await mk(), pk = (x) => x.reduce((m, v) => Math.max(m, Math.abs(v)), 0);
    q.mix(pcm, 0b001, 0b100, null);
    assert.ok(pk(q.run()) > 100, "a muted stem beside the wash: the wash plays on");
    q.mix(pcm, 0b001, 0b101, null);
    assert.equal(pk(q.run()), 0, "the washed stem muted: nothing of its wash from the next run (wash only)");
    q.mix(pcm, 0b001, 0, null); ref.run(); ref.run();
    eqBytes(new Uint8Array(Int16Array.from(q.run()).buffer), new Uint8Array(Int16Array.from(ref.run()).buffer), "back: its wash as if it had never been muted"); }
  // the make-up: one gain a washed stem and level, measured once on a fixed sample of the stem, the same bytes for the
  // bake and the audition; a stem's track is as loud as the stem at any amount (the gain within its 12 dB); a seek
  // does not move it (it is there from the first frame after one)
  { const eng = await WA.washEngine(wasm), rms = (x, a = 0, b = x.length) => { let e = 0; for (let i = a; i < b; i++) e += x[i] * x[i]; return Math.sqrt(e / (b - a)); };
    const dB = (x, y) => 20 * Math.log10(x / y), long = Int16Array.from({ length: 2 * 24000 * 20 }, (_, i) => pcm[0][i % pcm[0].length]);
    assert.deepEqual(WA.gainWindows(new Int16Array(48000), 1), [], "a silent stem: no windows");
    assert.deepEqual([...WA.measureGains(eng, wash, [], 1, 1)], [0, 0, 0, 0, 0, 0, 0, 0], "and no make-up");
    const segs = WA.gainSegments(long, 1), again = WA.gainSegments(long, 1);
    assert.ok(segs.length === WA.MK.windows && segs.every((x, i) => x.length === 2 * 24000 * (WA.MK.lead + WA.MK.seconds) && x.every((v, j) => v === again[i][j])), "the same pieces twice");
    for (const amount of [64, 128, 255]) {
      const a = amount / 255, g = WA.measureGains(eng, wash, segs, a, 1), g2 = WA.measureGains(await WA.washEngine(wasm), wash, WA.gainSegments(long, 1), a, 1);
      assert.deepEqual([...g], [...g2], "the same gains from another engine: the bake's are the audition's");
      const tr = WA.renderStemBakes(eng, wash, [long], 1, [amount], 1, 0), off = tr.map((t) => +dB(rms(t), rms(long)).toFixed(2));
      assert.ok(off.every((d, k) => Math.abs(d) <= 1 || g[k] === 255), `amount ${amount}: the tracks against the stem ${off} dB (gains ${[...g.subarray(0, 3)]} of 255 = 12 dB)`);
      if (amount !== 255) continue;
      // a seek: the gain is there from the first frame, the same number (the audition with it against without it)
      const afterSeek = async (gains) => {
        const q = new WA.WashPlayer(await WA.washEngine(wasm), null, null, 1), heard = new Int16Array(2 * 24000);
        q.mix([long], 1, 0, [amount]); q.set(WA.washPar(wash, 0, 255, true, gains)); q.seek(24000 * 12);
        for (let f = 0; f < 24000; f += WA.N) heard.set(q.run(Math.min(WA.N, 24000 - f)), 2 * f);
        return heard;
      };
      const made = await afterSeek([g]), plain = await afterSeek([]), want = g[2] * WA.MK.maxDb / 255;
      const first = dB(rms(made, 0, 960), rms(plain, 0, 960)), all = dB(rms(made), rms(plain));
      assert.ok(Math.abs(first - want) < 0.5 && Math.abs(all - want) < 0.5, `after a seek the make-up is ${want.toFixed(2)} dB at once (${first.toFixed(2)}) and stays (${all.toFixed(2)})`);
    } }
  // a seek: near the song's start the player comes as the bake came, from the start (the bake's samples); further in it
  // starts PRE.seek back with every level's scan where the bake's is there (a song loud and quiet by turns, the deepest
  // level: half a second after the seek the audition is the track's level; with 1.1 s and the scans at rest it was 5 to 8 dB under)
  { const turns = Int16Array.from({ length: 2 * 24000 * 20 }, (_, i) => Math.round(pcm[0][i % pcm[0].length] * ((i / 48000 | 0) % 2 ? 1 : 0.15)));
    const w4 = WA.washDef(4), eng = await WA.washEngine(wasm), g = WA.measureGains(eng, w4, WA.gainSegments(turns, 1), 1, 1);
    const track = WA.renderStemBakes(eng, w4, [turns], 1, null, 1, 0)[3], second = 2 * 24000;
    const rms = (x, a, b) => { let e = 0; for (let i = a; i < b; i++) e += x[i] * x[i]; return Math.sqrt(e / (b - a)); };
    const after = async (at) => { // the second after a seek to `at` seconds, the wash alone at the top
      const q = new WA.WashPlayer(await WA.washEngine(wasm), null, null, 1), out = new Int16Array(second);
      q.mix([turns], 1, 0, null); q.set(WA.washPar(w4, 0, 255, true, [g])); q.seek(24000 * at);
      for (let f = 0; f < 24000; f += WA.N) out.set(q.run(Math.min(WA.N, 24000 - f)), 2 * f);
      return out;
    };
    const there = (at) => Int16Array.from(track.subarray(second * at, second * (at + 1)), M);
    assert.ok(2 < WA.PRE.seek && WA.PRE.seek < 7);
    eqBytes(new Uint8Array((await after(2)).buffer), new Uint8Array(there(2).buffer), "a seek 2 s in == the bake there");
    for (const at of [7, 8, 12.5]) {
      const d = 20 * Math.log10(rms(await after(at), second / 2, second) / rms(there(at), second / 2, second));
      assert.ok(Math.abs(d) < 2.5, `a seek to ${at} s: half a second on the audition is ${d.toFixed(2)} dB from the track`);
    } }
  // a fader's stop is its level alone, with any count of levels: the byte the stop key sets (the level's place, rounded)
  // plays that bake and nothing of a neighbor; a place half way between two bytes (4 levels: 127.5) has both bytes
  { const at = async (w, f) => { const q = new WA.WashPlayer(await WA.washEngine(wasm), group, null, 1), out = new Int16Array(2 * F); q.set(WA.washPar(w, 0, f)); while (q.pos < F) { const p0 = q.pos; out.set(q.run(), 2 * p0); } return out; };
    for (const n of [2, 4, 6, 8]) {
      const w = WA.washDef(n), bakes = WA.renderBakes(await WA.washEngine(wasm), w, group, 1, 0);
      for (let k = 1; k <= n; k++) {
        const place = 255 * k / n, bytes = place % 1 === 0.5 ? [place - 0.5, place + 0.5] : [Math.round(place)];
        for (const f of bytes) eqBytes(new Uint8Array((await at(w, f)).buffer), new Uint8Array(Int16Array.from(bakes[k - 1], M).buffer), `${n} levels: the fader at ${f} == bake ${k}`);
      }
    } }
  // the low cut knob of before (a wash kept with one: its curve, wash.mjs cutOfKnob): on what the grains get (12 dB an octave), not on the dry group; baked so
  { const sine = (hz) => { const x = new Int16Array(2 * F); for (let i = 0; i < F; i++) x[2 * i] = x[2 * i + 1] = Math.round(8000 * Math.sin(2 * Math.PI * hz * i / 24000)); return x; };
    const rms = (x) => Math.sqrt(x.reduce((s, v) => s + v * v, 0) / x.length), eng = await WA.washEngine(wasm);
    const bk = (hz, lowcut) => rms(WA.renderBakes(eng, { levels: wash.levels, lowcut }, sine(hz), 1)[2]);
    const lo = [bk(60, 0), bk(60, 128), bk(60, 255)], hi = [bk(5000, 0), bk(5000, 255)];
    assert.ok(lo[0] > 1000 && lo[1] < lo[0] / 2 && lo[2] < lo[0] / 20, `60 Hz through the wash: ${lo.map((v) => v.toFixed(0))} (the cut at 0, 128 (88 Hz), 255 (400 Hz))`);
    assert.deepEqual(WA.washDef().cut, WA.cutOfKnob(153), "a fresh wash: the knob's 120 Hz as a curve");
    assert.ok(Math.abs(hi[1] / hi[0] - 1) < 0.1, `5 kHz: ${hi.map((v) => v.toFixed(0))}`);
    const q = new WA.WashPlayer(eng, sine(60), null, 1), dry = new Int16Array(2 * F); q.set(WA.washPar({ ...wash, lowcut: 255 }, 0, 0)); while (q.pos < F) { const at = q.pos; dry.set(q.run(), 2 * at); }
    assert.ok(Math.abs(rms(dry) / rms(sine(60).map(M)) - 1) < 0.01, "the dry group is not cut"); }
  // the cut curve (render.h): the knob of before against its curve (the two high-passes it was, where they are above
  // the floor); the line the plate draws (cutDb of the renderer's numbers) is what the filter does to a sine; the line
  // goes through the points and along the join's line between them, for every curve the plate lets be drawn (24 dB an
  // octave between neighbors); it never lifts; a bake's bytes change with the curve and with nothing else
  { const eng = await WA.washEngine(wasm), FREQ = [20, 31, 50, 80, 120, 200, 400, 1000, 3000, 9000];
    let knobOff = 0;
    for (const hs of [0, 1]) for (const v of [1, 100, 153, 255]) {
      const fc = 20 * 20 ** (v / 255), rate = 48000 >> hs, k = Math.tan(Math.PI * fc / rate), a = 1 / (1 + k), b = (1 - k) * a, f = WA.cutFilter(eng, WA.cutOfKnob(v), hs);
      const knob = (hz) => { const c = Math.cos(2 * Math.PI * hz / rate); return 20 * Math.log10(a * a * (2 - 2 * c) / (1 - 2 * b * c + b * b)); }; // (two one-pole high-passes at fc)
      for (const hz of FREQ) if (knob(hz) > WA.CUT.FLOOR) knobOff = Math.max(knobOff, Math.abs(WA.cutDb(f, hz, hs) - knob(hz)));
    }
    assert.ok(knobOff < 0.5, `the knob of before against its curve: ${knobOff.toFixed(2)} dB at most`);
    assert.ok(WA.cutDb(WA.cutFilter(eng, WA.cutOfKnob(255), 0), 1, 0) < -80, "a first point on the floor: on down to nothing (1 Hz: 80 dB under)");
    const through = (cut, hz, hs) => { // a sine through the cut alone: its level at the end, dB
      const rate = 48000 >> hs, n = Math.round(rate * Math.max(0.6, 30 / hz)), out = new Float64Array(n), per = Math.round(Math.round(n / 2 * hz / rate) * rate / hz);
      eng.sp1ll_wash_begin(hs); WA.cutFilter(eng, cut, hs);
      for (let at = 0; at < n; at += WA.N) {
        const m = Math.min(WA.N, n - at), io = new Int16Array(eng.memory.buffer, eng.sp1ll_wash_in(), 2 * WA.N);
        for (let i = 0; i < m; i++) io[2 * i] = io[2 * i + 1] = Math.round(30000 * Math.sin(2 * Math.PI * hz * (at + i) / rate));
        eng.sp1ll_wash_cut_run(m);
        for (let i = 0; i < m; i++) out[at + i] = io[2 * i];
      }
      let e = 0; for (let i = n - per; i < n; i++) e += out[i] * out[i];
      return 10 * Math.log10(e / per / (30000 * 30000 / 2));
    };
    let seed = 11; const rnd = () => (seed = (seed * 1103515245 + 12345) & 0x7fffffff) / 0x7fffffff;
    // (the points as the renderer has them: the par's bytes round them)
    const kept = (cut) => { const b = WA.cutBytes(cut); return { join: cut.join, pts: cut.pts.map((_, i) => ({ hz: 20 * 1000 ** ((b[2 + 3 * i] | b[3 + 3 * i] << 8) / 65535), db: -48 * b[4 + 3 * i] / 255 })) }; };
    const drawn = () => { // a curve as the plate lets one be drawn: 2 .. 6 points, CUT.APART apart, a neighbor within CUT.SLOPE dB an octave, often right at it
      for (;;) {
        const n = 2 + Math.floor(rnd() * 5), hz = [...Array(n)].map(() => 20 * 1000 ** rnd()).sort((a, b) => a - b), pts = [{ hz: hz[0], db: rnd() < 0.3 ? -48 : -Math.round(rnd() * 96) / 2 }];
        if (hz.some((f, i) => i && f / hz[i - 1] < WA.CUT.APART)) continue;
        for (let i = 1; i < n; i++) { const reach = WA.cutReach(pts[i - 1], { hz: hz[i] }), lo = Math.max(-48, pts[i - 1].db - reach), hi = Math.min(0, pts[i - 1].db + reach); pts.push({ hz: hz[i], db: rnd() < 0.5 ? (rnd() < 0.5 ? lo : hi) : lo + rnd() * (hi - lo) }); }
        return pts;
      }
    };
    const off = { points: 0, between: 0, over: -9 };
    for (const join of WA.CUT.JOINS) for (let t = 0; t < 40; t++) {
      const cut = kept({ join, pts: drawn() }), hs = t & 1, f = WA.cutFilter(eng, cut, hs), top = 0.4 * (48000 >> hs), highest = Math.max(...cut.pts.map((p) => p.db));
      // (a point on the floor, and the line there: the filter may be under it, it goes on down)
      for (const p of cut.pts) if (p.hz < top) { const d = WA.cutDb(f, p.hz, hs) - p.db; off.points = Math.max(off.points, p.db <= -48 ? d : Math.abs(d)); }
      for (let x = 20; x < Math.min(top, 20000); x *= 1.01) { const line = WA.cutLine(cut, x), d = WA.cutDb(f, x, hs) - line; off.between = Math.max(off.between, line > -47 ? Math.abs(d) : d); off.over = Math.max(off.over, WA.cutDb(f, x, hs) - highest); }
      if (t < 4) for (const x of [25, 150, 1000, 9000]) { const line = WA.cutDb(f, x, hs); if (line > -50) assert.ok(Math.abs(through(cut, x, hs) - line) < 0.1, `${join}: a sine at ${x} Hz comes out at ${through(cut, x, hs).toFixed(2)} dB, the line says ${line.toFixed(2)}: ${JSON.stringify(cut.pts)}`); }
    }
    assert.ok(off.points < 1 && off.between < 2 && off.over < 0.5, `the filter's line off the points, off the join's line between them, over the highest point: ${JSON.stringify(off)} dB`);
    // a corner at the top of what a 24 kHz song holds, come to at the full slope (the last point at 0 dB, 7.2 .. 7.5 kHz):
    // the line is at the point there too (the fit weighs the places next to a point: it rounded this corner 1.17 dB under)
    { const corners = [["linear", [35.8, -41.98, 49, -48, 78.2, -48, 195.8, -27.86, 1359.4, -48, 7191.3, 0]], ["linear", [448, -33.5, 1479, -48, 7405, 0]], ["stepped", [310, -48, 1861, -48, 7533, 0]]];
      for (const [join, flat] of corners) {
        const cut = kept({ join, pts: flat.flatMap((hz, i) => (i & 1 ? [] : [{ hz, db: flat[i + 1] }])) }), f = WA.cutFilter(eng, cut, 1), last = cut.pts.at(-1), at = WA.cutDb(f, last.hz, 1);
        let over = -9; for (let x = 20; x < 9600; x *= 1.01) over = Math.max(over, WA.cutDb(f, x, 1));
        assert.ok(Math.abs(at - last.db) < 1 && over < 0.5, `${join}, lo-fi, the last point at ${last.hz.toFixed(0)} Hz: ${at.toFixed(2)} dB there, ${over.toFixed(2)} dB over at most`);
      } }
    // the joins are three lines: half way between two points linear is half way down, stepped and curved too, but a quarter of the way stepped has not left yet and curved is well behind linear
    { const two = (join) => ({ join, pts: [{ hz: 100, db: 0 }, { hz: 1600, db: -24 }] }), quarter = (join) => WA.cutDb(WA.cutFilter(eng, two(join), 0), 200, 0);
      assert.ok(Math.abs(quarter("linear") + 6) < 0.5 && quarter("stepped") > -0.5 && Math.abs(quarter("curved") + 3.75) < 0.5, `an octave into four, 24 dB down: linear ${quarter("linear").toFixed(1)}, stepped ${quarter("stepped").toFixed(1)}, curved ${quarter("curved").toFixed(1)} dB`); }
    // a point lifted off the floor: the line stays where it was (under the floor it goes on down, above it nothing moves)
    { const at = (db) => WA.cutFilter(eng, kept({ join: "linear", pts: [{ hz: 60, db }, { hz: 240, db: 0 }] }), 0), on = at(-48), lifted = at(-48 + 48 / 255);
      for (const hz of [60, 85, 120, 240, 1000]) assert.ok(Math.abs(WA.cutDb(on, hz, 0) - WA.cutDb(lifted, hz, 0)) < 0.5, `off the floor, ${hz} Hz: ${WA.cutDb(on, hz, 0).toFixed(2)} to ${WA.cutDb(lifted, hz, 0).toFixed(2)} dB`);
      assert.ok(WA.cutDb(on, 60, 0) < -47.5 && WA.cutDb(on, 60, 0) > -51 && WA.cutDb(on, 1, 0) < -80 && WA.cutDb(lifted, 30, 0) > -49, "the floor point is the corner the line leaves the floor at; under it on down to nothing"); }
    // nothing under 20 Hz reaches the grains, whatever the curve (a high-pass under it all, a quarter of a dB at 20 Hz): with no cut drawn, and under a fresh wash's first point (which is off the floor)
    { const none = WA.cutFilter(eng, WA.cutOfKnob(0), 0), fresh = WA.cutFilter(eng, WA.cutDef(), 0);
      assert.ok(WA.cutDb(none, 20, 0) > -0.5 && WA.cutDb(none, 30, 0) > -0.1 && WA.cutDb(none, 10, 0) < -10 && WA.cutDb(none, 5, 0) < -30, `no cut drawn: ${[5, 10, 20, 30].map((hz) => WA.cutDb(none, hz, 0).toFixed(2))} dB at 5, 10, 20, 30 Hz`);
      assert.ok(WA.cutDb(fresh, 10, 0) < -40 && WA.cutDb(fresh, 5, 0) < -60 && WA.cutDb(fresh, 1, 0) < -100, `a fresh wash: ${[1, 5, 10].map((hz) => WA.cutDb(fresh, hz, 0).toFixed(1))} dB at 1, 5, 10 Hz`); }
    const bytes = (w) => WA.renderBakes(eng, { levels: wash.levels, ...w }, group, 1)[2], moved = WA.cutOfKnob(153); moved.pts[1].hz *= 2;
    const same = (a, b) => a.length === b.length && a.every((v, i) => v === b[i]);
    assert.ok(same(bytes({ lowcut: 153 }), bytes({ cut: WA.cutOfKnob(153) })), "a wash kept with the knob bakes as its curve");
    assert.ok(same(bytes({ cut: WA.cutOfKnob(153) }), bytes({ cut: WA.cutOfKnob(153) })) && !same(bytes({ cut: moved }), bytes({ cut: WA.cutDef() })), "a point moved: other bytes");
    assert.ok(!same(bytes({ cut: { ...moved, join: "stepped" } }), bytes({ cut: { ...moved, pts: [...moved.pts, { hz: 9000, db: -20 }] } })), "a point more: other bytes");
    // a kept wash or preset with only the knob loads as its curve; the par has the points
    assert.deepEqual(WA.cutOf({ lowcut: 153 }), WA.cutDef()); assert.deepEqual(WA.cutOf({}).pts.map((p) => p.db), [0, 0]);
    assert.deepEqual(WA.applyPreset(WA.washDef(4), { lowcut: 200, levels: WA.levelsDef(4) }, "old").cut, WA.cutOfKnob(200));
    assert.deepEqual([...WA.washPar(WA.washDef(4)).subarray(WA.PAR_CUT, WA.PAR_CUT + 20)], [...WA.cutBytes(WA.cutDef())]); assert.deepEqual([...WA.cutBytes(WA.cutDef()).subarray(0, 5)], [6, 1, 0, 0, 167]);
    // a curve kept steeper than the filter follows is brought within reach; one kept in the curve's first form (the knob's high-pass as two points) is the knob's curve
    assert.deepEqual(WA.cutOf({ cut: { join: "curved", pts: [{ hz: 100, db: 0 }, { hz: 200, db: -40 }, { hz: 400, db: -40 }] } }).pts.map((p) => p.db), [0, -24, -40]);
    assert.deepEqual(WA.cutOf({ cut: { join: "linear", pts: [{ hz: 20, db: -48 }, { hz: 250, db: 0 }] } }), WA.cutOfCorner(250));
    assert.deepEqual(WA.cutOf({ cut: { v: 2, join: "linear", pts: [{ hz: 20, db: -48 }, { hz: 250, db: 0 }] } }).pts.length, 2);
    assert.ok(WA.cutShare(WA.cutOf({})) === 0 && Math.abs(WA.cutShare(WA.cutDef()) - 0.105) < 0.01 && WA.cutShare({ pts: [{ hz: 20, db: -48 }, { hz: 20000, db: -48 }] }) === 1, "the share a curve takes"); }
  // a level's memory: the grains get the song's earlier moments too (1.9 s, 3.7 s, 5.3 s back); at 0 the bake is as without
  // it; a seek fills the memory from the seconds before, as the bake has it there
  { const n = 24000 * 9, burst = new Int16Array(2 * n); for (let i = 24000 * 3; i < 24000 * 3.5; i++) burst[2 * i] = burst[2 * i + 1] = Math.round(9000 * Math.sin(2 * Math.PI * 440 * i / 24000));
    const lv = (m) => [{ ...WA.levelDef(0), memory: m }], eng = await WA.washEngine(wasm), en = (x, a, b) => { let e = 0; for (let i = 2 * 24000 * a; i < 2 * 24000 * b; i++) e += x[i] * x[i]; return Math.sqrt(e / (2 * 24000 * (b - a))); };
    const plain = WA.renderBakes(eng, { levels: lv(0) }, burst, 1)[0], mem = WA.renderBakes(eng, { levels: lv(255) }, burst, 1)[0];
    assert.ok(en(plain, 3, 3.6) > 500 && en(plain, 5.2, 5.6) < 2 && en(plain, 6.9, 7.3) < 2, `no memory: the burst and then nothing (${[en(plain, 3, 3.6), en(plain, 5.2, 5.6), en(plain, 6.9, 7.3)].map((v) => v.toFixed(1))})`);
    assert.ok(en(mem, 5.2, 5.6) > 100 && en(mem, 6.9, 7.3) > 100 && en(mem, 8.5, 8.9) > 100, `memory: the burst again 1.9 s, 3.7 s and 5.3 s on (${[en(mem, 5.2, 5.6), en(mem, 6.9, 7.3), en(mem, 8.5, 8.9)].map((v) => v.toFixed(1))})`);
    const q = new WA.WashPlayer(eng, burst, null, 1), out = new Int16Array(2 * n); q.set(WA.washPar({ levels: lv(255) }, 0x40, 255)); q.seek(24000 * 6.8);
    while (q.pos < n) { const at = q.pos; out.set(q.run(Math.min(WA.N, n - at)), 2 * at); }
    assert.ok(en(out, 6.9, 7.3) > 100, `a seek to 6.8 s: the burst of 3.3 s before is in the memory (${en(out, 6.9, 7.3).toFixed(1)})`); }
  // a seek: the windows are filled from the second before, so the wash is there at once
  const p = new WA.WashPlayer(await WA.washEngine(wasm), group, null, 1);
  p.set(WA.washPar(wash, 0, 255)); p.seek(48000);
  assert.equal(p.pos, 48000);
  assert.ok(p.run().some((v) => Math.abs(v) > 500));
  // a stem at the engine's rate: stored at 24 kHz and held in a 48 kHz song
  const x = Int16Array.from({ length: 16 }, (_, i) => i * 100), y = WA.atRate(G.lofi(x, 1, 16), 1, 0);
  assert.equal(y.length, 16);
  assert.deepEqual([y[0], y[1], y[2], y[3]], [y[0], y[1], y[0], y[1]]);
  assert.equal(WA.atRate(G.lofi(x, 1, 16), 1, 1).length, 8);
  eqBytes(WA.levelRecord({ ...WA.levelDef(1), layers: 9 }).subarray(12, 13), [4], "layers clamp");
  // the depth curve: a wash's levels are filled from its two sounds and a curve between them along the fader (level k
  // of n at the fader's k / n); a fresh wash's are the ladder of before; the two built-in presets, kept as levels, load
  // as two sounds and a straight curve and fill to the same levels
  const apart = (a, b) => Math.max(...a.flatMap((l, i) => WA.LEVEL_KEYS.map((k) => Math.abs(l[k] - b[i][k]))));
  { const fresh = [1, 2, 3, 4, 5, 6, 7, 8].map((n) => apart(WA.fillLevels(WA.washDef(n)), WA.levelsDef(n)));
    assert.deepEqual(fresh, [0, 0, 0, 0, 0, 0, 1, 0], "a fresh wash's levels filled from its curve against the ladder of before (7 levels: a half rounds the other way, a step of one knob)");
    for (const name of ["default", "deep"]) {
      const w = WA.applyPreset(WA.washDef(4), WA.PRESETS[name](), name), kept = WA.PRESETS[name]().levels;
      assert.deepEqual([w.depth, w.hand, w.shallow, w.deep, w.levels], [{ join: "linear", pts: [{ x: 0.25, y: 0 }, { x: 1, y: 1 }] }, undefined, kept[0], kept[3], kept], `${name}: its first level the shallow sound, its last the deep one`);
      assert.equal(apart(WA.refill(w).levels, kept), 0, `${name}: filled again, the same levels`);
    } }
  // the curve's shape is the levels': a point, a join; another count of levels reads the same curve at its own places
  { const w = WA.washDef(4), sh = w.shallow.size, dp = w.deep.size, sizes = (depth, n = 4) => WA.fillLevels({ ...w, depth }, n).map((l) => l.size), part = (t) => Math.round(sh + (dp - sh) * Math.round(1e9 * t) / 1e9); // (wash.mjs fillLevels: to nine places)
    assert.deepEqual(sizes({ join: "linear", pts: [{ x: 0, y: 0 }, { x: 0.5, y: 1 }, { x: 1, y: 1 }] }), [part(0.5), dp, dp, dp]);
    assert.deepEqual(sizes({ join: "stepped", pts: [{ x: 0, y: 0 }, { x: 1, y: 1 }] }), [sh, dp, dp, dp], "stepped: the whole step half way");
    assert.deepEqual(sizes({ join: "curved", pts: [{ x: 0, y: 0 }, { x: 1, y: 1 }] }), [part(0.15625), part(0.5), part(0.84375), dp], "curved: flat at the points");
    assert.deepEqual(sizes(WA.depthDef(4), 8), [sh, sh, part(1 / 6), part(2 / 6), part(3 / 6), part(4 / 6), part(5 / 6), dp], "8 levels on a 4-level wash's curve: the fader's places, not a new ladder");
    assert.deepEqual(WA.refill(WA.washDef(4), 6).levels.length, 6); }
  // levels kept one by one (a wash from before the curve): on a way from the first to the last they are a curve that
  // fills to them; off it they are kept as they are (hand) until something is changed
  { const bent = WA.fillLevels({ shallow: WA.levelDef(0), deep: WA.levelDef(1), depth: { join: "linear", pts: [{ x: 0.25, y: 0 }, { x: 0.5, y: 0.7 }, { x: 1, y: 1 }] } }, 4), b = WA.depthOf(bent);
    assert.ok(!b.hand && b.depth.pts.length <= 4 && apart(WA.fillLevels(b, 4), bent) <= 1, `levels on a bent curve come back as one: ${JSON.stringify(b.depth.pts)}`);
    const old = { levels: WA.levelsDef(4).map((l, i) => (i === 1 ? { ...l, pitch: 39 } : l)) }, was = JSON.stringify(old.levels);
    WA.sounds(old);
    assert.ok(old.hand === true && JSON.stringify(old.levels) === was && old.depth.pts.length >= 2, "a level set by hand: the wash keeps its levels");
    WA.refill(old);
    assert.ok(old.hand === undefined && old.levels[1].pitch === 128, "a change fills them from the curve");
    const eight = WA.depthOf([...Array(8)].map((_, k) => WA.levelDef((k / 7) ** 3)));
    assert.ok(eight.depth.pts.length <= WA.DEPTH.MAX && eight.depth.pts.every((q, i, all) => !i || q.x > all[i - 1].x), `8 levels: no more points than a curve holds: ${eight.depth.pts.length}`); }
});
test("w: the wash's presets: a wash's sound round-trips through one; the built-in ones; reset puts the shown sound or scene back", () => {
  // presets: a wash's sound round-trips through one; the built-in ones; reset puts the shown level or scene back
  { const w = WA.refill(WA.washDef(4), 6); w.levels[2].pitch = 39; for (const k of ["shallow", "deep", "depth"]) delete w[k]; /* (kept before the curve, a level set by hand) */ w.devices.color.sound.noise = 7; w.group = 5; w.fader = 99; w.devices.ring.amount = 44; w.cut = { join: "curved", pts: [{ hz: 40, db: -30 }, { hz: 300, db: -6 }, { hz: 5000, db: 0 }] };
    const p = JSON.parse(JSON.stringify(WA.presetOf(w))), v = WA.applyPreset(WA.washDef(4), p, "mine");
    assert.deepEqual(WA.presetOf(v), WA.presetOf(w)); assert.deepEqual([v.levels.length, v.levels[2].pitch, v.devices.color.sound.noise, v.preset, v.edited, v.group, v.fader], [6, 39, 7, "mine", false, 0, 255]);
    WA.applyPreset(w, WA.PRESETS.default(), "default");
    assert.deepEqual([WA.presetOf(w), w.group, w.fader, w.devices.ring.amount], [WA.presetOf(WA.washDef(4)), 5, 99, 44], "the default preset is a fresh wash's sound; the group, the fader and the amounts stay");
    const deep = WA.PRESETS.deep().levels, def = WA.PRESETS.default().levels;
    assert.deepEqual(deep[0], WA.presetOf(WA.washDef(4)).levels[0]); assert.ok(deep[3].scan < def[3].scan && deep[3].size > def[3].size && deep[3].keep > def[3].keep && deep[3].layers === 4);
    w.shallow.octaves = 155; WA.refill(w); w.devices.space.scene = 1; w.devices.space.sound.decay = 3;
    { const v = WA.applyPreset(WA.washDef(4), WA.PRESETS.deep(), "deep"); v.deep.scan = 200; WA.refill(v); v.devices.ring.sound.decay = 1;
      assert.equal(v.levels[3].scan, 200); WA.resetPage(v, "wash", "deep", WA.PRESETS.deep()); WA.resetPage(v, "ring", 0, WA.PRESETS.deep());
      assert.deepEqual([v.levels, v.devices.ring.sound], [WA.PRESETS.deep().levels, WA.PRESETS.deep().devices.ring], "reset under a preset: the preset's sound and the device's");
      WA.refill(v, 6); v.deep.size = 1; WA.resetPage(v, "wash", "deep", WA.PRESETS.deep());
      assert.deepEqual(v.levels[5], WA.PRESETS.deep().levels[3], "another level count than the preset's: its deep sound all the same"); }
    assert.equal(w.levels[0].octaves, 155); WA.resetPage(w, "wash", "shallow"); WA.resetPage(w, "space", 0);
    assert.deepEqual([w.levels, w.devices.space.sound, w.devices.space.scene, w.edited], [WA.levelsDef(4), WA.washDef(4).devices.space.sound, 1, true]); }
  // a device's two scenes are the two halves of its one range: the fader to the amount, as the engine counts it
  assert.deepEqual([0, 1, 7, 8, 128, 254, 255].map((f) => [WA.amountOf(f, 0), WA.amountOf(f, 1)]), [[0, 0], [0, 0], [3, 0], [4, 128], [64, 189], [127, 254], [127, 255]]);
  { const w = WA.washDef(4), amt = (d) => WA.washPar(w)[{ space: 136, color: 144, ring: 152 }[d]];
    w.devices.ring.amount = 255; w.devices.space.amount = 255; w.devices.space.scene = 1; w.devices.color.amount = 5; w.devices.color.scene = 1;
    assert.deepEqual([amt("ring"), amt("space"), amt("color")], [127, 255, 0], "the renderer gets the amount: the first scene's top is half, the second's bottom nothing");
    assert.deepEqual([...WA.washPar(w).subarray(153, 160)], [128, 150, 128, 180, 80, 0, 128], "and the device's one sound, whichever scene");
    assert.deepEqual([WA.sandOf(w).ring.a, WA.sandOf(w).space.a], [127 / 255, 1]); }
  // a wash and a preset kept when a device had two scenes of its own: the first is its sound
  { const two = { ring: [{ ...WA.PRESETS.default().devices.ring, decay: 11 }, { ...WA.PRESETS.default().devices.ring, decay: 222 }] };
    const old = WA.washDef(4); old.devices.ring = { amount: 9, scene: 1, scenes: two.ring };
    assert.deepEqual(WA.oneSound(JSON.parse(JSON.stringify(old))).devices.ring, { amount: 9, scene: 1, sound: two.ring[0] });
    assert.equal(WA.applyPreset(WA.washDef(4), { ...WA.PRESETS.default(), devices: undefined, scenes: two }, "old").devices.ring.sound.decay, 11); }
  // "ring + color": the ring swell, the crush with half its hiss, the default space; every level at the most grains
  { const p = WA.PRESETS["ring + color"](), w = WA.applyPreset(WA.washDef(4), p, "ring + color");
    assert.deepEqual([w.devices.ring.sound, w.devices.color.sound, w.devices.space.sound],
      [{ pitch: 128, decay: 230, tone: 160, wet: 255, waves: 200, noise: 60, rate: 100 }, { drive: 200, wow: 0, crush: 140, tone: 128, noise: 45 }, WA.washDef(4).devices.space.sound]);
    assert.deepEqual([w.levels.map((l) => l.density), w.levels.map((l) => ({ ...l, density: 0 })), w.hand], [[255, 255, 255, 255], WA.levelsDef(4).map((l) => ({ ...l, density: 0 })), undefined], "the default ladder, 8 grains at once on every level, and still two sounds and a curve");
    assert.deepEqual([w.shallow.density, w.deep.density], [255, 255]); }
});

test("w: the sand view: a function of the settings and the time; five values; at the minimum a thin stream of single cells straight through; a device at 0 is its window doing nothing (the open page's: a dim ghost); every knob of every page changes a named measurable by a large factor between its bottom and its top; the knob in the hand a step brighter", () => {
  const W = 256, H = 448, G = WA.sandGeo(W, H), TS = [5000, 5137, 5411, 6003, 6650];
  const wash = (f) => { const w = WA.washDef(4); f?.(w); return w; };
  const full = (w) => { w.fader = 255; for (const d of Object.values(w.devices)) { d.amount = 255; d.scene = 1; } }; // (a device all the way up: its second scene's top)
  const frame = (w, t = 5000, sel = "", hot = "", wd = W, ht = H) => { const st = {}, px = WA.sandFrame(WA.sandOf(w), t, wd, ht, sel, hot, new Uint8Array(wd * ht), st); return { px, st }; };
  // per window k: the lit cells inside its rules [count, those over 2 cells off the center column, the sum of their values]
  const wins = (px, wd = W, g = G) => [0, 1, 2, 3].map((k) => { let n = 0, off = 0, sum = 0; for (let y = g.in0(k); y <= g.in1(k); y++) for (let x = 4; x < wd - 4; x++) { const v = px[y * wd + x]; if (v) { n++; off += Math.abs(x - g.cx) > 2; sum += v; } } return [n, off, sum]; });
  // the same settings, time and size: the same frame; another time: another; values 0..4 only
  const a = frame(wash(full)), b = frame(wash(full)), c = frame(wash(full), 5001);
  assert.deepEqual(a.px, b.px); assert.ok(a.px.some((v, i) => v !== c.px[i]));
  assert.deepEqual([...new Set(a.px)].sort(), [0, 1, 2, 3, 4], "five values, all in use with everything up");
  // everything at its minimum: the funnel, the rules, and a thin stream of single cells straight down the middle
  for (const t of TS) {
    const { px, st } = frame(wash((w) => { w.fader = 0; }), t), ws = wins(px);
    assert.ok(ws.every(([n, off]) => n >= 5 && n <= 40 && off === 0), `at the minimum a thin stream through every window: ${JSON.stringify(ws)}`);
    assert.ok(st.stream > 100 && st.grains === 0 && st.strings === 0 && st.tape === 0 && st.copies === 0 && st.specks === 0);
    let fun = 0; for (let i = 0; i < G.F * W; i++) fun += px[i] > 0;
    assert.ok(fun >= G.F, "the funnel");
  }
  // a device at amount 0 (the wash: the fader at dry) is its window doing nothing: the frame with it is the frame without, and its knobs change nothing
  for (const d of WA.ORDER) {
    const off = (w) => { full(w); if (d === "wash") w.fader = 0; else w.devices[d].amount = 0; };
    const x = frame(wash(off)), y = frame(wash((w) => { off(w); if (d === "wash") w.levels.forEach((l) => { l.size = 9; l.spread = 9; l.keep = 250; }); else for (const k of WA.DEVICES[d]) w.devices[d].sound[k] = 201; }));
    assert.deepEqual(x.px, y.px, `${d} at 0: its knobs change nothing`);
    // the open page's window then shows its settings as a ghost: only the dimmest value more, only inside that window
    const gh = frame(wash(off), 5000, d), k = WA.ORDER.indexOf(d), plain = frame(wash(off), 5000, "");
    let more = 0, bright = 0, out = 0;
    for (let yy = 0; yy < H; yy++) for (let xx = 0; xx < W; xx++) { const i = yy * W + xx, inw = yy >= G.in0(k) - 1 && yy <= G.in1(k) + 1; if (gh.px[i] !== plain.px[i] && Math.abs(yy - (G.top(k) + G.GAP)) > 2 && Math.abs(yy - (G.top(k) + G.WIN - 1 - G.GAP)) > 2) { more++; bright += gh.px[i] > 1 && plain.px[i] <= 1; out += !inw; } }
    assert.ok(more > 30 && out === 0 && (d === "color" || bright === 0), `${d}'s ghost: ${more} cells, ${bright} over the dimmest, ${out} outside its window`);
  }
  // the knobs, one by one: bottom vs top, the page open, the others as the deepest default level with every device up; the mean of 5 times
  const meas = (page, k, val, also) => { const sum = {};
    for (const t of TS) { const { px, st } = frame(wash((w) => { full(w); also?.(w); if (page === "wash") w.levels[3][k] = val; else w.devices[page].sound[k] = val; }), t, page);
      st.lit = wins(px)[WA.ORDER.indexOf(page)][0]; st.sum = wins(px)[WA.ORDER.indexOf(page)][2];
      const p = st.path || [], d = p.slice(1).map((x, i) => x - p[i]).filter((x) => Math.abs(x) < W / 2), med = [...d].sort((x, y) => x - y)[d.length >> 1] || 0;
      st.wander = d.reduce((s, x) => s + Math.abs(x - med), 0) / Math.max(1, d.length); st.stood = d.filter((x) => x === 0).length / Math.max(1, d.length);
      for (const [key, v] of Object.entries(st)) if (typeof v === "number") sum[key] = (sum[key] || 0) + v / TS.length; }
    return sum; };
  const straight = (w) => { w.levels[3].scan = 255; w.levels[3].drift = 0; }, noisy = (w) => { w.devices.ring.sound.noise = 255; }, fbUp = (w) => { w.levels[3].feedback = 255; };
  // [page, knob, the measurable, its name, the least factor top / bottom (below 1: it falls), settings beside]
  const KNOBS = [
    ["wash", "size", (s) => s.dash / s.grains, "a grain's mean dash, cells", 10], ["wash", "density", (s) => s.grains, "grains in the window", 5], ["wash", "spread", (s) => 1 + s.off / s.grains, "mean distance from the column, cells (+ 1)", 20],
    ["wash", "scan", (s) => 1 + s.lag, "the trail's length (the lag), cells (+ 1)", 1 / 20], ["wash", "scan", (s) => s.nowx - s.colx, "the column's distance from now, cells", 1 / 4, (w) => { w.levels[3].drift = 0; }],
    ["wash", "feedback", (s) => 1 + s.back, "grains back at the top (+ 1)", 20], ["wash", "feedback", (s) => (s.grains + s.back) / s.grains, "the window's population", 1.9], ["wash", "keep", (s) => 1 + s.kept, "kept tape cells (+ 1)", 50],
    ["wash", "reverse", (s) => 0.01 + s.left / s.grains, "the share leaning left", 50], ["wash", "octaves", (s) => 0.01 + s.other / s.grains, "the share on another note", 50], ["wash", "drift", (s) => 1 + s.band, "the band's lit cells a row (+ 1)", 20, straight],
    ["wash", "tone", (s) => 0.01 + s.dull / s.back, "the share of those come back that is dull (two wide)", 1 / 50, fbUp], ["wash", "tone", (s) => 0.01 + s.thin / s.back, "the share of those come back that is thin (dotted)", 50, fbUp], ["wash", "pitch", (s) => s.speed, "the fall, cells a frame", 3.9],
    ["wash", "layers", (s) => 1 + s.planes, "grains on planes behind the first (+ 1)", 20], ["wash", "head", (s) => 1 + s.nowx - s.colx, "the column's distance from now, cells (+ 1)", 1 / 50, straight], ["wash", "gain", (s) => s.outSum / s.out, "the mean value of a grain leaving", 2], ["wash", "memory", (s) => 1 + s.taps, "the columns of earlier moments (+ 1)", 4],
    ["ring", "pitch", (s) => s.stringRow, "the strings' mean row", (G.in1(1) - G.in0(1) - 2 * 9) / -400], ["ring", "decay", (s) => s.pluck, "plucked cells", 5], ["ring", "tone", (s) => s.stringTop / s.stringLow, "the upper strings' light over the lower ones'", 5],
    ["ring", "wet", (s) => 1 + s.stringSum, "the strings' light (+ 1)", 1000], ["ring", "waves", (s) => 1 + s.stringDark, "dark string cells (+ 1)", 200], ["ring", "noise", (s) => 1 + s.stringDark, "dark string cells (+ 1)", 200], ["ring", "rate", (s) => s.stringRuns, "changes of value along the strings", 4, noisy],
    ["color", "drive", (s) => s.hot / s.ccells, "the mean value of a grain's cell", 2.5], ["color", "wow", (s) => 0.1 + s.sway / s.ccells, "the mean sway, cells", 50], ["color", "crush", (s) => 0.01 + s.block / s.ccells, "the share in blocks", 50],
    ["color", "tone", (s) => 0.01 + s.dullc / s.ccells, "the share dull", 1 / 50], ["color", "noise", (s) => 1 + s.specks, "static cells (+ 1)", 100],
    ["space", "decay", (s) => s.copies, "copies", 2.5], ["space", "tone", (s) => 0.01 + s.copyWide / s.copies, "the share of copies dull", 1 / 30], ["space", "smear", (s) => s.copyParts / s.copies, "pieces a copy", 3],
    ["space", "time", (s) => s.copyGap, "the copies' gap, rows", 4], ["space", "wet", (s) => 1 + s.copySum, "the copies' light (+ 1)", 50]];
  // the wash's cut curve: the tape's cells lose their rows from the bottom up, as much of them as the curve takes of the song
  { const f = (db) => { const st = {}; WA.sandFrame(WA.sandOf(wash((w) => { full(w); w.cut = { join: "linear", pts: [{ hz: 20, db }, { hz: 20000, db }] }; })), 5000, W, H, "wash", "", new Uint8Array(W * H), st); return st.tapeCells; };
    assert.ok(f(0) >= 3.9 * f(-48) && f(-48) > 50 && f(-24) < f(0) && f(-24) > f(-48), `the cut: ${f(0)} tape cells with nothing cut, ${f(-24)} half way, ${f(-48)} all on the floor`); }
  const seen = new Set(), rows = [];
  for (const [page, k, f, name, least, also] of KNOBS) {
    const lo = k === "layers" || k === "gain" ? 1 : 0, hi = k === "layers" ? 4 : 255, x = f(meas(page, k, lo, also)), y = f(meas(page, k, hi, also)), r = y / x;
    seen.add(`${page}.${k}`); rows.push(`${page}.${k}: ${name}: ${x.toFixed(2)} -> ${y.toFixed(2)}`);
    if (k === "pitch" && page === "ring") assert.ok(x - y > 0.3 * (G.in1(1) - G.in0(1)), `ring.pitch: the stack moves up by ${(x - y).toFixed(0)} rows`);
    else assert.ok(least >= 1 ? r >= least : r <= least, `${page}.${k}: ${name}: ${x.toFixed(3)} at the bottom, ${y.toFixed(3)} at the top (x ${r.toFixed(2)}, wanted ${least >= 1 ? "at least" : "at most"} ${least})`);
    // and the picture itself differs in that knob's window
    const pa = frame(wash((w) => { full(w); also?.(w); if (page === "wash") w.levels[3][k] = lo; else w.devices[page].sound[k] = lo; }), 5000, page).px, pb = frame(wash((w) => { full(w); also?.(w); if (page === "wash") w.levels[3][k] = hi; else w.devices[page].sound[k] = hi; }), 5000, page).px;
    let diff = 0; const kw = WA.ORDER.indexOf(page);
    for (let i = G.top(kw) * W; i < Math.min(H, G.top(kw) + G.WIN + (k === "gain" ? G.WIN : 0)) * W; i++) diff += pa[i] !== pb[i];
    assert.ok(diff > 40, `${page}.${k}: ${diff} cells of its window differ`);
  }
  if (process.env.SAND_LOOK) console.log(rows.join("\n"));
  // every knob of every page is in that list
  for (const k of WA.LEVEL_KEYS) if (k !== "texture") assert.ok(seen.has(`wash.${k}`), `wash.${k}`);
  for (const [d, ks] of Object.entries(WA.DEVICES)) for (const k of ks) assert.ok(seen.has(`${d}.${k}`), `${d}.${k}`);
  // the knob in the hand: its property a step brighter (the window's light up, nothing darker), the others' not
  for (const hot of ["wash.size", "wash.keep", "wash.reverse", "wash.feedback", "wash.scan", "ring.tone", "ring.decay", "color.crush", "color.noise", "space.time"]) {
    const [page, k] = hot.split("."), set = (w) => { full(w); if (page === "wash") { w.levels[3].reverse = 128; w.levels[3].layers = 2; } else if (k === "noise") w.devices[page].sound.noise = 200; };
    const cold = frame(wash(set), 5000, page).px, warm = frame(wash(set), 5000, page, hot).px;
    let up = 0, down = 0; for (let i = 0; i < cold.length; i++) { up += warm[i] > cold[i]; down += warm[i] < cold[i]; }
    assert.ok(up > 8 && down === 0, `${hot} in the hand: ${up} cells a step brighter, ${down} darker`);
  }
  // any width, any height the plate gives: the funnel on whole cells, nothing outside the buffer
  for (const [wd, ht] of [[257, 448], [132, 224], [64, 224], [511, 448]]) {
    const g = WA.sandGeo(wd, ht), { px } = frame(wash(full), 5000, "ring", "", wd, ht);
    let fun = 0; for (let i = 0; i < g.F * wd; i++) fun += px[i] > 0;
    assert.ok(fun >= g.F && px.length === wd * ht && wins(px, wd, g).every(([n]) => n > 0), `${wd} x ${ht}`);
  }
  // the wash's tone is the filter in the feedback's way: with no feedback it changes nothing
  { const f = (v) => frame(wash((w) => { full(w); w.levels[3].feedback = 0; w.levels[3].tone = v; }), 5000, "wash").px; assert.deepEqual(f(0), f(128)); assert.deepEqual(f(255), f(128)); }
  // the fader between dry and the first level: the stream dims as the grains come up
  { const lo = frame(wash((w) => { w.fader = 20; })).st, hi = frame(wash((w) => { w.fader = 60; })).st; assert.ok(lo.grains > 0 && lo.grains === hi.grains && lo.stream > hi.stream - 1 && lo.outSum <= hi.outSum); }
});

test("n: hot cues (bytes 36-47, 7 x 13 bits) == sprl_song.pack; pad and rocker settings -> set 164-167", () => {
  const pcm = [stem(600, 1)];
  const o = { title: "hc", artist: "", bpm: 120, downbeat: 0, bpb: 4, key: 0, key_hand: false, hot_cues: [0, null, 16, null, 40, 8190, 3] };
  const js = G.packSong(pcm, { title: "hc", bpm: 120, tflags: G.T_GRID, hot_cues: o.hot_cues }), out = path.join(TMP, "hc.sp1l");
  py(PYPACK, JSON.stringify(o), out, ...pcm.map(raw));
  eqBytes(js, fs.readFileSync(out), "image bytes (hot cues)");
  assert.deepEqual(G.parseSongHeader(js).hot_cues, o.hot_cues);
  assert.deepEqual([js[36], js[37]], [1, 0]); // cue 1: beat 0 + 1 in bits 0-12
  assert.deepEqual(G.parseSongHeader(G.packSong(pcm)).hot_cues, Array(7).fill(null));
  assert.throws(() => G.packSong(pcm, { hot_cues: [8191] }), /hot cue/);
  const r = SETM.setRecord({ settings: { pads: "loop rolls", rocker_tap: "nothing", fn_brake: "brake", rocker_armed_tap: "voicing walk", rocker_armed_hold: "ratchet" } });
  assert.deepEqual([...r.subarray(164, 168)], [3, 1, 2, 2]);
  assert.deepEqual([r[172], SETM.setRecord({})[172]], [2, 0]); // Function + rwd held: the brake; default off
  assert.deepEqual([...SETM.setRecord({}).subarray(164, 169)], [0, 0, 0, 0, 0]);
  // bytes 169-171: a set packed now carries the new default (2); 0 is a set from before them
  assert.equal(SETM.setRecord({})[170], 2);
  assert.deepEqual([SETM.setRecord({})[169], SETM.setRecord({ settings: { chord_layout: "steps" } })[169]], [2, 1]);
  eqBytes(SETM.setRecord({ settings: { chord_layout: "steps" } }), pySet({ settings: { chord_layout: "steps" } }), "chord layout steps");
  assert.deepEqual([SETM.setRecord({})[171], SETM.setRecord({ settings: { chord_fader3: "bend" } })[171]], [2, 1]);
  eqBytes(SETM.setRecord({ settings: { chord_fader3: "bend" } }), pySet({ settings: { chord_fader3: "bend" } }), "chord fader 3 bend");
  assert.equal(SETM.setRecord({ settings: { chord_replaces: "off" } })[170], 1);
  eqBytes(SETM.setRecord({ settings: { chord_replaces: "off" } }), pySet({ settings: { chord_replaces: "off" } }), "chord replaces off");
  eqBytes(SETM.setRecord({}), pySet({}), "an empty set");
  assert.throws(() => SETM.setRecord({ settings: { chord_replaces: "bass" } }), /chord_replaces/);
  const sw = SETM.setRecord({ settings: { snap: "loose", swing: "66%" } });
  assert.deepEqual([sw[74], sw[168]], [3, 5]);
  eqBytes(sw, pySet({ settings: { snap: "loose", swing: "66%" } }), "loose snap, swing");
  assert.throws(() => SETM.setRecord({ settings: { swing: "70%" } }), /swing/);
  assert.throws(() => SETM.setRecord({ settings: { pads: "drums" } }), /pads/);
  assert.equal(SETM.setRecord({ settings: { pads: "fx throws" } })[164], 5); assert.equal(SETM.setRecord({ settings: { pads: "punch pads" } })[164], 5); // the 0.20.0 name loads as punch pads
  for (const p of SETM.PAD_MODES) eqBytes(SETM.setRecord({ settings: { pads: p } }), pySet({ settings: { pads: p } }), p);
  const gs = { pads: "granular", grain_hold: "leave the song", grain_bars: "1 bar" }, gr = SETM.setRecord({ settings: gs });
  assert.deepEqual([gr[164], gr[176], gr[177]], [7, 2, 3]); // the granular mode, its track 4 and its loop
  assert.deepEqual([...SETM.setRecord({ settings: { pads: "granular" } }).subarray(176, 178)], [0, 0]);
  eqBytes(gr, pySet({ settings: gs }), "granular set");
  assert.throws(() => SETM.setRecord({ settings: { grain_bars: "8 bars" } }), /grain_bars/);
  // the granular mode's map, bytes 192-478: none = all zero (the device's defaults); the studio's copy of those
  // defaults packs to the engine's table (engine.c gm_def); a set's own entry, == sprl_song
  assert.ok(gr.subarray(192, 479).every((x) => x === 0));
  const N = [255, 0, 0, 0];
  eqBytes(SETM.grainMapBytes(SETM.GRAIN_MAP_DEF), Uint8Array.from([
    1, 0, 0x00, 0, 255, ...N, ...N, ...N, ...N, ...N, ...N, ...N, ...N, ...N,
    1, 1, 0x10, 0, 255, 2, 0x00, 77, 242, 24, 0x00, 255, 46, 4, 0x00, 0, 199, 5, 0x20, 0, 128, 19, 0x20, 0, 166,
    25, 0x20, 0, 64, 27, 0x20, 0, 128, 21, 0x20, 149, 90, 29, 0xF0, 0, 217,
    3, 6, 0x00, 128, 255, ...N, ...N, ...N, ...N, ...N, ...N, ...N, ...N, ...N,
    1, 10, 0x10, 0, 230, 8, 0x00, 77, 242, 11, 0x20, 0, 204, ...N, ...N, ...N, ...N, ...N, ...N, ...N,
    1, 2, 0, 0, 38, 4, 0, 0, 0, 5, 0, 0, 217, 1, 0, 0, 255, 24, 0, 0, 255, 25, 0, 0, 0, 27, 0, 0, 0, 28, 0, 0, 109,
    26, 0, 0, 0, 29, 0, 0, 0,
    1, 10, 0, 0, 255, 8, 0, 0, 250, ...N, ...N, ...N, ...N, ...N, ...N, ...N, ...N,
    1, 15, 0, 0, 204, 17, 0, 0, 153, ...N, ...N, ...N, ...N, ...N, ...N, ...N, ...N]), "the default map");
  assert.equal(SETM.GRAIN_PARAMS.length, 30);
  const gm = [null, null, null, { flag: true, targets: [{ param: "pitch", curve: "sq", zone: 2, from: 128, to: 192 }] },
    { flag: true, targets: [{ param: "echo-verb mix", from: 0, to: 200 }, { param: "echo-verb decay", from: 0, to: 230 }] }];
  const gmr = SETM.setRecord({ settings: { pads: "granular", grain_map: gm } });
  assert.deepEqual([...gmr.subarray(192 + 123, 192 + 132)], [3, 3, 0x22, 128, 192, 255, 0, 0, 0]);
  assert.deepEqual([...gmr.subarray(192 + 164, 192 + 173)], [3, 19, 0, 0, 200, 20, 0, 0, 230]);
  assert.ok(gmr.subarray(192, 192 + 123).every((x) => x === 0) && gmr.subarray(192 + 205, 479).every((x) => x === 0));
  eqBytes(gmr, pySet({ settings: { pads: "granular", grain_map: gm } }), "a set's granular map");
  assert.throws(() => SETM.setRecord({ settings: { grain_map: [{ targets: [{ param: "reverb", from: 0, to: 1 }] }] } }), /grain_map fader 1/);
  assert.throws(() => SETM.setRecord({ settings: { grain_map: [{ targets: Array(11).fill({ param: "mix", from: 0, to: 1 }) }] } }), /at most 10/);
});

test("n: pan per stem (bytes 505-507), == sprl_song.pack; macro target and lane bind; its cost", () => {
  const pcm = [stem(600, 1), stem(600, 2), stem(600, 3), stem(600, 4)];
  const o = { title: "pan", artist: "", bpm: 0, downbeat: 0, bpb: 4, key: 0, key_hand: false, pan: [-1, -0.5, 0, 1] };
  const js = G.packSong(pcm, { title: "pan", names: G.ROLES, pan: o.pan }), out = path.join(TMP, "pan.sp1l");
  py(PYPACK, JSON.stringify(o), out, ...pcm.map(raw));
  eqBytes(js, fs.readFileSync(out), "image bytes (pan)");
  const u = js[505] | js[506] << 8 | js[507] << 16;
  assert.deepEqual([0, 1, 2, 3].map((i) => u >> 6 * i & 63), [33, 49, 0, 31]); // -31, -15 (6 bits), 0, 31: -0.5 x 31 rounds half up
  assert.deepEqual(G.parseSongHeader(js).pan.map((p) => Math.round(p * 31)), [-31, -15, 0, 31]);
  assert.deepEqual(G.parseSongHeader(G.packSong(pcm)).pan, [0, 0, 0, 0]);
  assert.throws(() => G.packSong(pcm, { pan: [2] }), /pan/);
  const m = C.macroList(C.macroRecord([{ kind: 1, param: 3, curve: 0, zone: 0, from: 128, to: 255 }]));
  assert.deepEqual(m.map((t) => [t.kind, t.param]), [[1, 3]]);
  assert.equal(SETM.LANE_BIND.indexOf("pan"), 8);
  const n4 = [null, null, null, null], a = C.songCost(n4), b = C.songCost(n4, undefined, { pan: o.pan });
  assert.equal(b.model - a.model, 3 * C.CY_PAN);
  assert.equal(C.admit(n4, undefined, { pan: o.pan }).model, b.model);
});

test("n: lo-fi per stem: packSong / parseSongHeader (a number or 4), == sprl_song.pack, cost per stem", () => {
  const pcm = [stem(1200, 1), stem(1100, 2), stem(1300, 3), stem(900, 4)];
  const o = { title: "lo", artist: "", bpm: 0, downbeat: 0, bpb: 4, key: 0, key_hand: false, lofi: [0, 1, 2, 1] };
  const js = G.packSong(pcm, { title: "lo", names: G.ROLES, lofi: o.lofi, bits: [16, 8, 16, 12] });
  const h = G.parseSongHeader(js), d = new DataView(js.buffer, js.byteOffset);
  assert.deepEqual([d.getUint16(8, true), d.getUint32(12, true), js[198], h.lofi, h.lofis], [2, 48000, 0b01100100, 0, [0, 1, 2, 1]]);
  assert.deepEqual(h.stems.map((x) => [x.lofi, x.len]), [[0, 3], [1, 2], [2, 1], [1, 2]]);
  const nb = G.packSong(pcm, { title: "lo", names: G.ROLES, lofi: o.lofi }), out = path.join(TMP, "lo.sp1l");
  py(PYPACK, JSON.stringify(o), out, ...pcm.map(raw));
  eqBytes(nb, fs.readFileSync(out), "image bytes (per stem lo-fi)");
  assert.deepEqual(JSON.parse(py("import json, sprl_song as s; h = s.check(open(sys.argv[1],'rb').read()); print(json.dumps(h['lofis']))", out)), [0, 1, 2, 1]);
  // one rate for all: version 1 (older firmware plays it), same as a number
  const one = G.packSong(pcm, { lofi: [1, 1, 1, 1] });
  assert.deepEqual([new DataView(one.buffer).getUint16(8, true), one[198]], [1, 0]);
  eqBytes(one, G.packSong(pcm, { lofi: 1 }), "lofi [1,1,1,1] == 1");
  assert.deepEqual(G.parseSongHeader(one).lofis, [1, 1, 1, 1]);
  const bad = js.slice(0, 512); bad[198] |= 3; new DataView(bad.buffer).setUint32(508, G.crc32(bad.subarray(0, 508)), true);
  assert.throws(() => G.parseSongHeader(bad), /not an sp-1ll/);
  // the mix rate: 24 kHz only when every stem is lo-fi; reads and mono savings per stem
  const n4 = [null, null, null, null], cy = Object.fromEntries(T.FIELDS.map((f, i) => [f[0], T.defaults()[i]]));
  assert.equal(C.songCost(n4, undefined, { lofi: [0, 1, 2, 1] }).hs, 0);
  assert.equal(C.songCost(n4, undefined, { lofi: [1, 2, 2, 1] }).hs, 1);
  assert.equal(C.songCost(n4, undefined, { lofi: [1, 1, 1, 1] }).room, C.songCost(n4, undefined, { lofi: 1 }).room);
  assert.equal(C.admit(n4, undefined, { lofi: [0, 1, 1, 1] }).model, C.songCost(n4, undefined, { lofi: [0, 1, 1, 1] }).model);
  assert.ok(C.readCost(4, cy, [0, 1, 2, 1]) < C.readCost(4, cy, 0) && C.readCost(4, cy, [0, 1, 2, 1]) > C.readCost(4, cy, 1));
  assert.equal(C.monoSave(0b0110, 4, cy, [0, 1, 2, 0]), (cy.cy_vdec >> 1) + (cy.cy_vdec >> 2));
});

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
  assert.deepEqual(h, { frames: 1300, bpm: G.parseSongHeader(js).bpm, key: 0x86, tflags: 9, title: G.parseSongHeader(js).title, uid: new DataView(js.buffer, js.byteOffset).getUint32(508, true) });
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

test("c: a catalog written before 0.18.0 (every uid the CRC residue): a read gives each song and set its header's crc32", async () => {
  const card = new Map(), read = async (lba, n) => {
    const b = new Uint8Array(n * 512);
    for (let i = 0; i < n; i++) if (card.has(lba + i)) b.set(card.get(lba + i), i * 512);
    return b;
  };
  const hdr = (x) => { const b = new Uint8Array(512); b[0] = x; new DataView(b.buffer).setUint32(508, G.crc32(b.subarray(0, 508)), true); return b; };
  card.set(16384, hdr(1)); card.set(16400, hdr(2)); card.set(16416, hdr(3));
  assert.equal(G.crc32(card.get(16384)), G.UID_OLD); // the residue: the old uid of every block
  const old = (start, flags) => ({ start, len: 3, uid: G.UID_OLD, bpm: 0, key: 0, flags, duration: 0, title: "t", artist: "" });
  const ents = [old(16384, 0), old(16400, G.F_SET), old(16416, G.F_JAM), { ...old(16432, 0), uid: 7 }];
  const raw = G.catEntriesBytes(ents);
  card.set(8192, G.catHeader(1, ents, END));
  const b = new Uint8Array(512); b.set(raw); card.set(8193, b);
  const c = await G.readCatalog(read, END), at = (k) => new DataView(card.get(k).buffer).getUint32(508, true);
  assert.deepEqual(c.entries.map((e) => e.uid), [at(16384), at(16400), G.UID_OLD, 7]); // a jam pool's uid is not a song's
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

// ---- (g) chord sound, chains, note track, pre-stretch in the song (Phase 6) ---------------------------
function vectorSong() { // gen_vectors.py song_vector()
  const pcm = [0, 1].map((n) => {
    const per = 300 + 70 * n, x = new Int16Array(2 * 18000);
    for (let f = 0; f < 18000; f++) { const v = Math.floor(((f % per) * 4000) / per) - 2000; x[2 * f] = v; x[2 * f + 1] = Math.floor(-v / 2); }
    return x;
  });
  const node = (type, on, grid, k) => ({ type, on, grid, params: Array.from({ length: 9 }, (_, j) => k + j) });
  const chains = [
    { nodes: [node("filter", true, 1, 10), node("color", false, 2, 30), node("auto-wah", false, 3, 50), node("space", false, 4, 70)], split: 2, crossover: "lr2", freq: 128, blend: 180, capture: 5, tag: 0x1D0F },
    { nodes: [node("whammy", false, 0, 90), node("auto-wah", false, 5, 110), node("empty", false, 1, 0), node("empty", false, 1, 0)], split: 4, crossover: "off", freq: 0, blend: 255, capture: 0, tag: 0 }];
  return G.packSong(pcm, { title: "vector", artist: "sp-1ll", bpm: 120, downbeat: 1234, key: G.keyByte("f#m"), key_conf: 255,
    tflags: G.T_GRID | G.T_KEYHAND | G.T_STRETCH, orig_bpm: 113.5, roles: [1, 3], names: ["bass", "vocals"], cue: [1, 0, 0, 0],
    chains: chains.map(G.chainRecord), chord: G.chordField("harmonizer", { 0: 40, 4: 200, 6: 12, 7: 0x13, 8: 0x06, 9: 2, 10: 1, 11: 4, 12: 2, 13: 5, 14: 0x05 }),
    notes: [[G.noteEntry(2, 3), G.noteEntry(2, 3)], [G.noteEntry(9, 7), G.noteEntry(9, 6), G.noteEntry(9, 5), G.noteEntry(null)]], notes_cents: -7 });
}
test("g: the studio's song == vectors/song.bin (the engine decodes it in test_engine.c)", () => {
  const js = vectorSong();
  eqBytes(js, fs.readFileSync(path.join(VEC, "song.bin")), "song image");
  const h = G.parseSongHeader(js, js.length / 512);
  assert.deepEqual([h.tflags, h.orig_bpm, h.bpm, h.notes, h.chord.type, h.chord.params[11]], [0x19, 113.5, 120, [73, 3, 3], 3, 4]);
  const nt = G.parseNoteTrack(js.subarray(73 * 512));
  assert.deepEqual([nt.segs, nt.cents, [...nt.tracks[1]]], [4, -7, [0x79, 0x69, 0x59, 15]]);
  assert.deepEqual([...nt.tracks[0]], [0x32, 0x32, 15, 15]);
  assert.equal(G.parseChainRecord(h.chains[2]), null);
});
const CHAIN_VECTOR = "0d56125405c810540102030405060708090b0c0d0e0f1011121315161718191a1b1c1d1f20212223242526270598efbe";
const CHAIN_PRESET = { nodes: [["color", true, 0], ["filter", false, 1], ["space", true, 4], ["auto-wah", false, 5]].map(([type, on, grid], i) =>
  ({ type, on, params: Array.from({ length: 9 }, (_, j) => 10 * i + j + 1), grid })), split: 1, crossover: "lr4", freq: 86, blend: 200, capture: 5, texture: 0x98, tag: 0xBEEF };
test("g: chain record == the shared vector (test_engine.c, test_sprl_song.py); parse round trip", () => {
  assert.equal(Buffer.from(G.chainRecord(CHAIN_PRESET)).toString("hex"), CHAIN_VECTOR);
  assert.deepEqual(G.parseChainRecord(Buffer.from(CHAIN_VECTOR, "hex")), CHAIN_PRESET);
  assert.equal(G.parseChainRecord(new Uint8Array(48)), null);
});
const rnd = (seed) => () => (seed = (seed * 1103515245 + 12345) >>> 0) >>> 8;
function randomChain(r) {
  return { nodes: [0, 1, 2, 3].map(() => ({ type: G.NODE_TYPES[r() % 7], on: !!(r() & 1), grid: r() % 6, params: Array.from({ length: 9 }, () => r() & 255) })),
    split: r() % 5, crossover: G.CROSSOVERS[r() % 3], freq: r() & 255, blend: r() & 255, capture: r() % 6, texture: r() & 255, tag: r() & 0xFFFF };
}
test("g: 300 random chain records: the engine's C parse + pack gives the same bytes and fields", () => {
  const r = rnd(7), recs = Array.from({ length: 300 }, () => G.chainRecord(randomChain(r)));
  const src = path.join(TMP, "chain.c"), exe = path.join(TMP, "chain"), eng = path.join(REPO, "apps/sp-1ll/engine");
  fs.writeFileSync(src, `#include <stdio.h>
#include "engine.h"
int main(void) {
	uint8_t r[48], o[48];
	struct eng_chain c;
	while (fread(r, 1, 48, stdin) == 48) {
		int custom = eng_chain_parse(r, &c);
		eng_chain_pack(&c, o);
		printf("%d ", custom);
		for (int i = 0; i < 48; i++) printf("%02x", o[i]);
		printf(" %d %d %d %d %d %d %d\\n", c.type[0] | c.type[1] << 4 | c.type[2] << 8 | c.type[3] << 12, c.on, c.xo, c.split, c.blend, c.grid[0] | c.grid[1] << 4 | c.grid[2] << 8 | c.grid[3] << 12, c.tag);
	}
	return 0;
}
`);
  execFileSync("cc", ["-std=c11", "-Wall", "-Werror", "-I" + eng, src, path.join(eng, "song.c"), "-o", exe]);
  const out = execFileSync(exe, { input: Buffer.concat(recs.map((x) => Buffer.from(x))), encoding: "utf8" }).trim().split("\n");
  assert.equal(out.length, recs.length);
  out.forEach((line, i) => {
    const [custom, hex, types, on, xo, split, blend, grid, tag] = line.split(" "), c = G.parseChainRecord(recs[i]);
    assert.equal(custom, "1");
    assert.equal(hex, Buffer.from(recs[i]).toString("hex"), `record ${i}`);
    assert.deepEqual([+types, +on, +xo, +split, +blend, +grid, +tag], [c.nodes.reduce((a, n, k) => a | G.NODE_TYPES.indexOf(n.type) << 4 * k, 0),
      c.nodes.reduce((a, n, k) => a | (n.on ? 1 << k : 0), 0), G.CROSSOVERS.indexOf(c.crossover), c.split, c.blend, c.nodes.reduce((a, n, k) => a | n.grid << 4 * k, 0), c.tag]);
  });
});
const PYPACK6 = `import json, sprl_song as s
o = json.loads(sys.argv[1])
st = [[(f * (7 + n)) % 3000 - 1500 for f in range(2 * o["frames"])] for n in range(o["stems"])]
img = s.pack(st, bpm=o["bpm"], downbeat=o["downbeat"], key=o["key"], key_hand=o["key_hand"], chains=[bytes.fromhex(c) if c else None for c in o["chains"]],
             chord=s.chord_field(o["chord"][0], {int(k): v for k, v in o["chord"][1].items()}), notes=[bytes(t) if t is not None else None for t in o["notes"]],
             notes_cents=o["cents"], orig_bpm=o["orig"])
open(sys.argv[2], "wb").write(img)`;
test("g: packSong == sprl_song.pack with chord sound, chains, note tracks, pre-stretch (grid and no grid)", () => {
  const r = rnd(11);
  for (const [bpm, orig, stems] of [[120, 113.5, 4], [97.25, 0, 3], [0, 0, 2]]) {
    const frames = 3000, chains = Array.from({ length: stems }, (_, i) => (i === 1 ? null : G.chainRecord(randomChain(r))));
    const notes = Array.from({ length: stems }, (_, i) => (i === 0 ? null : Array.from({ length: 20 + 7 * i }, () => G.noteEntry(r() % 13 === 12 ? null : r() % 12, r() % 8))));
    const chord = ["arpeggio", { 6: 20, 8: 7, 11: 2, 14: 9 }], key = G.keyByte("eb");
    const o = { frames, stems, bpm, downbeat: bpm ? 777 : 0, key, key_hand: true, orig, cents: -12, chord,
      chains: chains.map((c) => (c ? Buffer.from(c).toString("hex") : null)), notes };
    const pcm = Array.from({ length: stems }, (_, n) => Int16Array.from({ length: 2 * frames }, (_, f) => (f * (7 + n)) % 3000 - 1500));
    const js = G.packSong(pcm, { bpm, downbeat: o.downbeat, key, key_conf: 255, tflags: (bpm ? G.T_GRID : 0) | G.T_KEYHAND | (bpm && orig ? G.T_STRETCH : 0),
      orig_bpm: orig, chains, chord: G.chordField(...chord), notes, notes_cents: -12 });
    const out = path.join(TMP, "g.sp1l");
    py(PYPACK6, JSON.stringify(o), out);
    eqBytes(js, fs.readFileSync(out), `image bytes at ${bpm} bpm`);
    assert.equal(G.parseSongHeader(js).notes[2] & G.NOTES_SEG50, bpm ? 0 : G.NOTES_SEG50);
  }
  assert.throws(() => G.chordField("organ"), /chord type/);
  assert.throws(() => G.chordField("pad", { 15: 1 }), /0-14/);
  assert.throws(() => G.noteTrack([[0x80]]), /bit 7/);
});

// ---- (h) chain presets (chains.mjs) ---------------------------------------------------------------------
test("h: preset save -> export -> import -> apply is byte-identical; tag = crc16 of the name", () => {
  const r = rnd(3);
  const recs = Array.from({ length: 20 }, () => G.chainRecord(randomChain(r)));
  const saved = recs.map((x, i) => C.preset(`preset ${i} · ü`, x));
  const back = C.importJson(C.exportJson(saved));
  back.forEach((p, i) => {
    const want = recs[i].slice(); want[46] = C.crc16(p.name) & 255; want[47] = C.crc16(p.name) >> 8;
    eqBytes(C.apply(p), want, `preset ${i}`);
    eqBytes(C.apply(p), C.apply(saved[i]), `preset ${i} before export`);
  });
  assert.equal(C.crc16("123456789"), 0x29B1);
  assert.equal(C.apply(C.preset("x", new Uint8Array(48))).subarray(0, 46).toString(), C.apply({ name: "x", chain: C.defaultChain() }).subarray(0, 46).toString());
  assert.throws(() => C.importJson('{"format":2,"presets":[]}'), /format 1/);
  assert.throws(() => C.importJson(JSON.stringify({ format: 1, presets: [{ name: "a", chain: { ...saved[0].chain, blend: 256 } }] })), /0\.\.255/);
  assert.throws(() => C.preset(" ", recs[0]), /name/);
});
test("h: granular left the chains: record type 3 reads as an empty node, off; nothing writes it; no menu, preset or macro names it", () => {
  const r = G.chainRecord({ ...C.defaultChain(), nodes: [C.node("filter", true), C.node("color", true), C.node(), C.node("space")] });
  r[3] = r[3] & 0xF0 | 3; r[4] |= 4; // node 3: granular, on, as an older studio wrote it
  const c = G.parseChainRecord(r);
  assert.deepEqual(c.nodes.map((n) => [n.type, n.on]), [["filter", true], ["color", true], ["empty", false], ["space", false]]);
  assert.equal(G.chainRecord({ ...c, nodes: [{ type: "granular", on: false, params: [], grid: 1 }] })[2] & 15, 0);
  assert.deepEqual(C.NODE_MENU, ["filter", "color", "space", "auto-wah", "whammy"]);
  assert.deepEqual(C.defaultChain().nodes.map((n) => n.type), ["filter", "color", "empty", "space"]);
  assert.ok(C.MACRO_PRESETS.every((p) => p.t.every(([ty]) => ty !== "granular")));
  assert.equal(C.macroList(Uint8Array.from(C.MAC_DEF[2])).length, 3, "the other role's wash: blend, the echo send, wow");
  // the built-in presets: the echo-verb, valid, importable, and they fit a lo-fi song's start with 4 stems
  assert.deepEqual(C.BUILTIN.map((p) => p.name), ["dub echo", "echo wash"]);
  const back = C.importJson(C.exportJson(C.BUILTIN));
  C.BUILTIN.forEach((p, i) => {
    const rec = C.apply(p);
    eqBytes(C.apply(back[i]), rec, p.name);
    assert.ok(C.fromRecord(rec).nodes[0].type === "space" && C.fromRecord(rec).nodes[0].on, p.name);
    assert.ok(C.songCost([rec, null, null, null], undefined, { lofi: 1 }).room >= 0, p.name);
  });
});
test("h: heavy-song warning from the cost table; lo-fi pack: rate, held frames, bits, tape bed byte", () => {
  const plain = C.songCost([null, null, null, null]);
  assert.deepEqual(plain, { model: 339 + 4 * 95 + 77, budget: 1133, room: 337, hs: 0 });
  // U1's measured table: beat repeat (390) no longer fits next to 4 plain stems; with 3 it does
  assert.ok(/, 337 left: beat repeat \(390\)/.test(C.heavyLine(plain)));
  assert.equal(C.heavyLine(C.songCost([null, null, null])), "");
  const def = C.apply({ name: "d", chain: C.defaultChain() }), on = C.defaultChain();
  on.nodes.forEach((n) => { n.on = true; });
  const heavy = C.songCost([C.apply({ name: "o", chain: on }), def, def, def], undefined, { resample: true });
  assert.ok(heavy.room < 0 && /^heavy song: \d+ of 1133 cycles a frame at the start\. the device will refuse/.test(C.heavyLine(heavy)));
  // a lo-fi song runs at 24 kHz (engine.c eng_hs): a voice 95 -> (95 - 16) / 2 + 16 = 56, + the upsampler 16
  const lo = C.songCost([null, null, null, null], undefined, { lofi: 1 });
  assert.ok(lo.hs === 1 && lo.room === 337 + 77 - 38 + 4 * (95 - 56) - 16 - 6); // - the tape bed, 12 halved
  const v48 = T.defaults(); v48[T.I.lofi_24k] = 0;
  assert.ok(C.songCost([null, null, null, null], v48, { lofi: 1 }).room === 337 + 77 - 38 - 12);
  assert.equal(C.rc(165, 1), 83); assert.equal(C.voiceAt(225, { cy_vdec: 16 }, 1), 121);
  const x = new Int16Array(2 * 1010);
  for (let i = 0; i < x.length; i++) x[i] = (i * 2654435761 >>> 16) - 32768;
  const y = G.lofi(x, 1, 8);
  assert.equal(y.length, 1010);
  assert.equal(y[2], Math.max(-32768, Math.min(32767, Math.round((x[4] + x[6]) / 2 / 256) * 256)));
  assert.ok(y.every((v) => v % 256 === 0));
  assert.equal(G.lofi(x, 0, 16), x);
  const img = G.packSong([x, x], { lofi: 2 }), h = G.parseSongHeader(img); // a lo-fi song: the tape bed's byte is set
  assert.equal(G.parseSongHeader(G.packSong([x, x], {})).hiss, 0);
  assert.equal(G.parseSongHeader(G.packSong([x, x], { lofi: [0, 1] })).hiss, 1);
  assert.equal(new DataView(img.buffer).getUint32(12, true), 12000);
  assert.deepEqual([h.lofi, h.hiss, h.frames, h.stems[0].len], [2, 1, 1010, 1]);
});
test("o: macro presets: v2 records (6 x 4 B, zone index, curve), resolved to the chain's nodes, through the header", () => {
  const c = C.defaultChain();
  for (const p of C.MACRO_PRESETS) {
    const r = C.macroPreset(p.name, c), l = C.macroList(r);
    assert.equal(r.length, 25); assert.equal(r[0], 0x05 | p.id << 3);
    assert.equal(l.length, p.t.length, p.name); // the default chain has every node type a preset names
    l.forEach((t, i) => {
      const [ty, param, curve, zone, from, to] = p.t[i];
      assert.deepEqual([t.param, t.curve, t.from, t.to, t.t0, t.t1], [param, curve, from, to,
        Math.floor((C.ZONES[zone][0] * 255 + 4) / 8), Math.floor((C.ZONES[zone][1] * 255 + 4) / 8)], p.name);
      if (ty !== "slot") assert.equal(c.nodes[t.node].type, ty);
    });
    assert.equal(C.macroTargets(r, c).length, l.length);
  }
  // a chain without a space node: those targets drop
  const nos = { ...c, nodes: c.nodes.map((n) => (n.type === "space" ? { ...n, type: "empty" } : n)) };
  assert.equal(C.macroList(C.macroPreset("wash", nos)).length, 1);
  assert.equal(C.macroPreset("nope", c), null);
  // v1 records still read; through the song header byte for byte
  assert.equal(C.macroList(Uint8Array.from(C.MAC_DEF[0])).length, 4);
  const x = new Int16Array(2020), r = C.macroPreset("wash", c);
  const h = G.parseSongHeader(G.packSong([x, x], { macros: [r, null] }));
  assert.deepEqual([...h.macros[0]], [...r]); assert.ok(h.macros[1].every((b) => b === 0));
});
test("h: the macro target editor (macedit.mjs): a preset copied, edited, byte for byte through the song header and back", () => {
  const c = { ...C.defaultChain(), nodes: ["filter", "color", "auto-wah", "space"].map((t) => C.node(t, true)) };
  const wash = C.macroPreset("wash", c), ts = ME.targetsOf(wash);
  assert.deepEqual([...ME.recordOf(ts)].slice(1), [...wash].slice(1), "a v2 preset copies exactly (the flags: custom, id dropped)");
  // edit: a curve, a zone, a node moved, a param, from / to; one out, a stem param and beat repeat in
  ts[0].curve = 4; ts[1].zone = 9; ts[2] = ME.retarget(ts[2], 0, 1, c); ts[3].param = 2; ts[3].from = 17; ts[3].to = 230;
  ts.push(ME.retarget(ME.fresh(c), 1, 0, c));
  assert.equal(ts.length, 5);
  assert.deepEqual([ts[2].node, ts[2].param], [1, 0], "moved to color: the param index kept (drive)");
  const r = ME.recordOf(ts);
  assert.equal(r[0] & 5, 5);
  const x = new Int16Array(2020), h = G.parseSongHeader(G.packSong([x, x], { macros: [r, null] }));
  assert.deepEqual([...h.macros[0]], [...r]);
  assert.deepEqual(ME.targetsOf(h.macros[0]), ts, "the targets read back as edited");
  assert.deepEqual(C.macroList(h.macros[0]).map((t) => [t.kind, t.node, t.param, t.curve, t.t0, t.t1, t.from, t.to]),
    ts.map((t) => [t.kind, t.kind ? 0 : t.node, t.param, t.curve, ...C.ZONES[t.zone].map((k) => Math.floor((k * 255 + 4) / 8)), t.from, t.to]));
  assert.deepEqual(C.macroTargets(h.macros[0], c).map((t) => t.label),
    ["echo-verb mix", "echo-verb decay", "tape color drive", "echo-verb smear", "blend"]);
  assert.equal(C.macroTargets(h.macros[0], c)[0].pts[16][1], 2 / 3, "step4 at half travel");
  // a v1 role default copies to the nearest zones; 6 targets at most
  assert.equal(ME.targetsOf(Uint8Array.from(C.MAC_DEF[0])).length, 4);
  assert.equal(ME.recordOf([...ts, ME.fresh(c)])[0] & 5, 5);
  assert.equal(C.macroList(ME.recordOf([...ts, ME.fresh(c)])).length, 6);
  assert.equal(ME.zoneLabel(0), "whole travel"); assert.equal(ME.zoneLabel(1), "0 – 1/2"); assert.equal(ME.zoneLabel(15), "3/8 – 1");
});
test("h: bake: static nodes on at start before the split, off the macro, rendered by render.wasm, taken out of the chain", async () => {
  const nd = (type, on, p) => ({ ...C.node(type, on), ...(p ? { params: p } : {}) }), lfo = [128, 128, 128, 200, 0, 0, 0, 0, 255]; // a wah on its LFO moves
  const c = { ...C.defaultChain(), nodes: [nd("filter", true, [40, 0, 0, 128, 0, 133, 0, 0, 255]), nd("color", true), nd("auto-wah", true, lfo), nd("space", true)], split: 4 };
  const none = C.macroRecord([]), onColor = C.macroRecord([{ kind: 0, node: 1, param: 0, curve: 0, zone: 0, from: 0, to: 200 }]);
  assert.equal(C.bakeable(c, none), 2); // the moving wah stops it
  assert.equal(C.bakeable(c, onColor), 1); // the macro moves the color
  assert.equal(C.bakeable({ ...c, split: 1 }, none), 1);
  assert.equal(C.bakeable({ ...c, nodes: [nd("filter", true, [40, 0, 30, 128, 0, 133, 0, 0, 255]), ...c.nodes.slice(1)] }, none), 0); // an LFO
  assert.equal(C.bakeable(C.defaultChain(), none), 0); // nothing on
  const mac = C.macroRecord([{ kind: 0, node: 3, param: 8, curve: 0, zone: 0, from: 0, to: 255 }, { kind: 1, node: 0, param: 1, curve: 0, zone: 0, from: 0, to: 99 }]);
  const b = C.bakeChain(c, mac, 2), l = C.macroList(b.mac);
  assert.deepEqual(b.chain.nodes.map((x) => x.type), ["auto-wah", "space", "empty", "empty"]);
  assert.deepEqual([b.chain.split, l[0].node, l[1].kind, l[1].to, b.mac[0] & 5], [2, 1, 1, 99, 5]);
  // through render.wasm: the low-pass bakes into the audio (darker), deterministic; the record loses 2 nodes
  const w = await BK.bakeEngine(fs.readFileSync(new URL("../sp-1ll/render.wasm", import.meta.url)));
  let x = 1; const st = new Int16Array(2 * 20000).map(() => ((x = x * 1103515245 + 12345 >>> 0) >>> 16) % 16000 - 8000);
  const hf = (y) => { let a = 0; for (let k = 2; k < y.length; k += 2) a += (y[k] - y[k - 2]) ** 2; return a; };
  const r = G.chainRecord(c), o = BK.bakeStems(w, [st, st], { chains: [r, null], macros: [none, null], mono: 0b11 });
  assert.deepEqual(o.baked, [2, 0]);
  assert.ok(hf(o.pcm[0]) < 0.25 * hf(st), "the low-pass in the audio");
  assert.equal(o.pcm[1], st); assert.equal(o.mono, 0b11 & ~(G.isMono(o.pcm[0]) ? 0 : 1));
  assert.deepEqual(C.fromRecord(o.chains[0]).nodes.map((n) => n.type), ["auto-wah", "space", "empty", "empty"]);
  const again = BK.bakeStems(w, [st], { chains: [r], macros: [none] });
  assert.deepEqual(again.pcm[0], o.pcm[0]);
  // a lo-fi song: baked at 24 kHz, handed back held (packSong's lofi() stores the 24 kHz frames)
  const lo = BK.bakeStems(w, [st], { chains: [r], macros: [none], lofi: 1 }).pcm[0];
  for (let k = 0; k < lo.length; k += 4) assert.ok(lo[k] === lo[k + 2] && lo[k + 1] === lo[k + 3]);
  assert.throws(() => BK.bakeNode(w, nd("auto-wah", true, lfo), new Int16Array(8)), /not bakeable/);
});
test("h: the studio's stem choices: macro preset in the header, bake up to a node, the meter's cost of what the device plays", async () => {
  const nd = (type, on) => C.node(type, on), x = new Int16Array(2 * 3000).map((_, k) => (k * 911 % 3001) - 1500);
  const dark = { ...nd("filter", true), params: [40, 0, 0, 128, 0, 133, 0, 0, 255] };
  const c = { ...C.defaultChain(), nodes: [dark, nd("color", true), { ...nd("auto-wah", true), params: [128, 128, 128, 200, 0, 0, 0, 0, 255] }, nd("space")], split: 4 }, r = G.chainRecord(c);
  // default: the role's record plays, nothing packed; a preset resolves on the chain; custom is the stem's own record
  assert.deepEqual([...C.stemMacro("default", r, 1).rec], C.MAC_DEF[1]); assert.equal(C.stemMacro("default", r, 1).packed, null);
  const rip = C.stemMacro("throw", r, 0);
  assert.deepEqual([...rip.packed], [...C.macroPreset("throw", c)]);
  const own = Uint8Array.from(C.MAC_DEF[0]); own[0] |= 1;
  assert.equal(C.stemMacro("custom", r, 0, own).packed, own);
  assert.equal(C.MACRO_CHOICES.length, 7);
  const h = G.parseSongHeader(G.packSong([x, x], { chains: [r, null], macros: [rip.packed, null], mono: 0b10 }));
  assert.deepEqual([...h.macros[0]], [...rip.packed]); assert.equal(h.mono, 0b10);
  // throw moves the echo send only: filter and color can bake (the wah on its LFO cannot); the role default moves the filter: nothing can
  assert.equal(C.stemBake(r, C.stemMacro("default", r, 0).rec, 4).max, 0);
  const b1 = C.stemBake(r, rip.rec, 1), b2 = C.stemBake(r, rip.rec, 9);
  assert.deepEqual([b1.max, b1.m, b2.m], [2, 1, 2]);
  assert.deepEqual(C.fromRecord(b1.chain).nodes.map((n) => n.type), ["color", "auto-wah", "space", "empty"]);
  assert.equal(C.stemBake(r, rip.rec, 0).chain, r);
  // the meter: baked nodes cost nothing; mono saves; songCost = admit with nothing refused
  for (const o of [{}, { mono: 1 }, { lofi: 1, mono: 1 }]) {
    const k = C.songCost([b2.chain], undefined, o), a = C.admit([b2.chain], undefined, o);
    assert.equal(k.model, a.model);
    assert.ok(k.model < C.songCost([r], undefined, o).model);
  }
  assert.ok(C.songCost([r], undefined, { mono: 1 }).model < C.songCost([r]).model);
  // bake up to the cap: the audio changes, the record loses that many nodes, the macro follows
  const w = await BK.bakeEngine(fs.readFileSync(new URL("../sp-1ll/render.wasm", import.meta.url)));
  const o = BK.bakeStems(w, [x], { chains: [r], macros: [rip.packed], roles: [0], bake: [1] });
  assert.deepEqual(o.baked, [1]); assert.notDeepEqual(o.pcm[0], x);
  assert.deepEqual([...o.chains[0]], [...b1.chain]); assert.deepEqual([...o.macros[0]], [...b1.mac]);
});
// per-stem lo-fi: lofi a number or an array of 4 (header version 2, byte 198)
test("h: per-stem lo-fi: the cost of a mixed song sits between all off and all on; packSong takes the array", () => {
  const two = [null, null], at = (lofi) => C.songCost(two, undefined, { lofi }).model;
  assert.ok(at(0) > at([1, 0]) - 12 && at([1, 0]) > at(1), `${at(0)} ${at([1, 0])} ${at(1)}`); // (12: a lo-fi song's tape bed)
  assert.equal(at([1, 1]), at(1));
  assert.equal(C.admit(two, undefined, { lofi: [1, 0] }).model, at([1, 0]));
  const x = new Int16Array(2 * 4000).map((_, k) => (k * 37 % 2001) - 1000);
  assert.deepEqual(G.parseSongHeader(G.packSong([x, x], { lofi: [1, 0] })).lofis.slice(0, 2), [1, 0]);
});
test("h: mono stems: byte 197 bit n, L = R = the mid; equal channels are mono anyway; the cost saves half a decode", () => {
  const st = new Int16Array(2 * 1010).map((_, k) => (k * 37 % 2001) - 1000), eq = G.toMono(st);
  assert.ok(G.isMono(eq) && !G.isMono(st) && eq[0] === Math.round((st[0] + st[1]) / 2));
  const img = G.packSong([st, st, eq], { mono: 2 }), h = G.parseSongHeader(img);
  assert.equal(h.mono, 0b110);
  const dec = A.decodeStem ? A.decodeStem(img.subarray(512 * h.stems[1].start, 512 * (h.stems[1].start + h.stems[1].len))) : null;
  if (dec) for (let k = 0; k < 2020; k += 2) assert.equal(dec[k], dec[k + 1]);
  assert.equal(G.parseSongHeader(G.packSong([st])).mono, 0);
  const a = C.songCost([null, null, null, null], undefined, { lofi: 1 }), b = C.songCost([null, null, null, null], undefined, { lofi: 1, mono: 0b1011 });
  assert.equal(b.room - a.room, 3 * (16 >> 1));
  assert.equal(C.admit([null, null], undefined, { mono: 1 }).room - C.admit([null, null]).room, 16);
});
test("h: cost line, summary, single-instance warnings", () => {
  const def = C.apply({ name: "d", chain: C.defaultChain() });
  assert.equal(C.summary(new Uint8Array(48)), "default");
  assert.equal(C.summary(def), "filter > color > space");
  assert.equal(C.costLine(def), "440 / 337 at 4 voices; does not fit at 8");
  const split = C.defaultChain(); split.split = 2; split.crossover = "lr4"; split.nodes[2] = C.node(); split.nodes[3] = C.node();
  assert.equal(C.summary(C.apply({ name: "s", chain: split })), "filter > color |");
  assert.deepEqual(C.cost(C.apply({ name: "s", chain: split })), { cycles: 55 + 165 + 120, room4: 337, room8: -120 });
  const g = C.defaultChain(); g.nodes[3].on = true;
  const rec = C.apply({ name: "g", chain: g });
  assert.equal(C.conflicts([rec, new Uint8Array(48), rec, new Uint8Array(48)]).length, 1);
  assert.match(C.conflicts([rec, new Uint8Array(48), rec, rec])[0], /space on at start on stems 1 and 3 and 4/);
  assert.deepEqual(C.conflicts([rec, def, def, def]), []);
});

// ---- (i) note track (notes.mjs) -------------------------------------------------------------------------
function melody(notes, secs, cents = 0) { // harmonic tones, vibrato, a rest after each
  const x = new Float32Array(SR * secs), per = secs / notes.length;
  let ph = 0;
  for (let i = 0; i < x.length; i++) {
    const k = Math.floor(i / SR / per), t = i / SR - k * per;
    if (t > per * 0.75) continue;
    const f = 440 * 2 ** ((notes[k] - 69 + cents / 100) / 12 + 0.2 / 12 * Math.sin(2 * Math.PI * 5 * i / SR) / 10);
    ph += f / SR;
    for (let h = 1; h <= 8; h++) x[i] += 0.1 / h * Math.sin(2 * Math.PI * h * ph);
  }
  return x;
}
test("i: note track: pitch class right on >= 90 % of confident segments, rests = no note, tuning", () => {
  const notes = [40, 45, 52, 57, 60, 64, 67, 71, 74, 62, 55, 48], secs = 12;
  for (const cents of [0, 30]) {
    const an = N.pyin(melody(notes, secs, cents)), cts = N.tuning([an]);
    assert.ok(Math.abs(cts - cents) <= 3, `tuning ${cts}, want ${cents}`);
    const g = { bpm: 120 * 65536, downbeat: 0, grid: true }, seg = N.segments(an, cts, g, SR * secs);
    let ok = 0, n = 0, rest = 0, rests = 0;
    seg.forEach((b, k) => {
      const t = (k + 0.5) * 0.125, i = Math.floor(t), inNote = t - i > 0.05 && t - i < 0.7, inRest = t - i > 0.8 && t - i < 0.95;
      if (inNote && b !== 15 && b >> 4 >= 4) { n++; if ((b & 15) === notes[i] % 12) ok++; }
      if (inRest) { rests++; if (b === 15 || b >> 4 < 4) rest++; }
    });
    assert.ok(n >= 60 && ok / n >= 0.9, `${ok} of ${n} right at ${cents} cents`);
    assert.equal(rest, rests, "rests not confident");
  }
});
test("i: note track size within 10 % of 4 x bpm bytes per stem-minute; 50 ms without a grid; the device's segment math", () => {
  for (const bpm of [60, 97.3, 120, 174, 200]) {
    const g = { bpm: Math.round(bpm * 65536), downbeat: 4321, grid: true }, n = N.segCount(g, SR * 60);
    assert.ok(Math.abs(n / (4 * bpm) - 1) < 0.1, `${bpm}: ${n}`);
  }
  assert.equal(N.segCount({ bpm: 0, downbeat: 0, grid: false }, SR * 60), 1200);
  const r = rnd(5);
  for (let i = 0; i < 2000; i++) { // floordiv((s << 16) - db, l16) + ceil(db / l16), in BigInt
    const bpm = 30 * 65536 + (r() % (270 * 65536)), db = r() % 480000, s = r() * 7 % 57600000;
    const l16 = ((720000n * 65536n) << 16n) / BigInt(bpm), d = BigInt(db) << 16n, a = (BigInt(s) << 16n) - d;
    const want = (a >= 0n ? a / l16 : -((-a + l16 - 1n) / l16)) + (d + l16 - 1n) / l16;
    assert.equal(N.segOf({ bpm, downbeat: db, grid: true }, s), Number(want));
  }
});

// ---- (j) pre-stretch (stretch.mjs) ----------------------------------------------------------------------
test("j: stretch: exact length, pitch kept (pv), clicks re-detect at the new tempo (wsola)", () => {
  const x = new Float32Array(SR * 4).map((_, i) => 0.5 * Math.sin(2 * Math.PI * 440 * i / SR));
  for (const a of [0.9, 1.1]) {
    const [y] = Z.stretch([x], a, "pv");
    assert.equal(y.length, Math.round(x.length * a));
    let zc = 0; // zero crossings over the steady middle: the frequency
    const lo = Math.round(y.length * 0.25), hi = Math.round(y.length * 0.75);
    for (let i = lo + 1; i < hi; i++) if (y[i - 1] < 0 && y[i] >= 0) zc++;
    const f = zc / ((hi - lo) / SR);
    assert.ok(Math.abs(1200 * Math.log2(f / 440)) < 10, `${a}: ${f} Hz`);
  }
  const c = clicks(120, 20, 0.2, 0), [y] = Z.stretch([c], 120 / 126, "wsola");
  assert.equal(y.length, Math.round(c.length * 120 / 126));
  const r = D.detect(y, new Float32Array(SR));
  assert.ok(Math.abs(r.bpm / 126 - 1) < 0.01, `126 -> ${r.bpm}`);
  assert.throws(() => Z.stretch([x], 3, "pv"));
});

// ---- (e) protocol vs the installer's C core ----------------------------------------------------
const HOST = execFileSync("sh", [path.join(REPO, "apps/installer/tests/run.sh"), "--host", TMP], { encoding: "utf8" }).trim();
function harness(state, cap) { // cap: the card's capacity in blocks (default: the measured one)
  const p = spawn(HOST, cap ? [state, String(cap)] : [state], { stdio: ["pipe", "pipe", "pipe"] });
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
async function session(state, cap) {
  const h = harness(state, cap);
  h.link = new S.Link(h.transport);
  await h.link.resync();
  return h;
}
const end = async (h) => { h.proc.kill(); await h.exited; };
const status = async (p) => { try { await p; } catch (e) { return e.status; } return 0; };

test("e: timeouts == sprl_install.timeout_for", () => {
  const want = JSON.parse(py(`import json, sprl_install as i
print(json.dumps([i.timeout_for(i.SONG_INFO), i.timeout_for(i.SONG_WRITE, 16384), i.timeout_for(i.SONG_WRITE, 512), i.timeout_for(i.CAT_WRITE, 16384),
  i.timeout_for(i.SONG_CRC, 2048), i.timeout_for(i.REGION_READ), i.timeout_for(i.CAT_COMMIT), i.timeout_for(i.JAM_COMMIT, 40)]))`));
  const got = [S.timeoutFor(S.SONG_INFO), S.timeoutFor(S.SONG_WRITE, 32), S.timeoutFor(S.SONG_WRITE, 1), S.timeoutFor(S.CAT_WRITE, 32),
    S.timeoutFor(S.SONG_CRC, 2048), S.timeoutFor(S.REGION_READ), S.timeoutFor(S.CAT_COMMIT), S.timeoutFor(S.JAM_COMMIT, 40)];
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

test("e: a port that stops taking data, or closes mid-call: a link error in bounded time, never a hang", async () => {
  const within = (p, ms) => Promise.race([p.then(() => "resolved", (e) => e), new Promise((r) => setTimeout(r, ms, "hung"))]);
  // the device moved to another port: the old one's write never settles
  const stuck = new S.Link({ write: () => new Promise(() => {}), read: async () => new Uint8Array(0) });
  const e = await within(stuck.call(S.SONG_INFO, new Uint8Array(0), 300), 2000);
  assert.ok(e instanceof S.InstallError, String(e));
  assert.equal(e.status, undefined); // a link failure, not a device answer: the page drops the link
  assert.match(e.message, /took no data/);
  // the request goes out, then the port ends before the answer
  let reads = 0;
  const closing = new S.Link({ write: async () => {}, read: async () => (++reads < 3 ? new Uint8Array(0) : null) });
  const c = await within(G.remove(S, closing, 0), 2000);
  assert.ok(c instanceof S.InstallError && /closed the connection/.test(c.message), String(c));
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
  assert.deepEqual(T.GROUPS.flatMap(([, a, b]) => [T.I[a], T.I[b]]), [0, 27, 28, 38, 39, 56, 57, 58, 59, 68, 69, 74, 75, 78, 79, 80, 81, 81, 82, 85, 86, 88, 89, 89, 90, 90]); // every field, in order
  assert.equal(T.N, 91);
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

// ---- k: set record (set.mjs == sprl_song.set_from_json) ---------------------------------------
const SET = {
  settings: { snap: false, grid: "1/8t", late_ms: 12, rocker_hold: "arpeggiator", chord_source: "last touched",
    pickup_hint: true, project_bpm: 110.5, capture: "mono", live_key: "F#m", scene_transition: "all on the bar", key_routing: "vol+ out",
    pads: "hot cues", rocker_tap: "cue", rocker_armed_tap: "octave", rocker_armed_hold: "sustain" },
  lanes: [{ src: "shape", rate: 4, depth: -3, bind: "chord", param: 1, points: [1, 2, 3, 4], morph: 9 },
    { src: "follow", bind: "node", slot: 4, node: 2, param: 3 }],
  shapes: [...Array(8)].map((_, i) => ({ points: [10 * i, 1, 2, 3], morph: i, rate: i % 8, triplet: i === 3 })),
  items: [{ kind: "song", uid: 0x1234, start: 16384, len: 99, swap: ["vocals", "other", "bass", "drums"] },
    { kind: "none" }, { kind: "scene", scene: 15 }],
  scenes: [...Array(16)].map((_, k) => ({
    slots: [{ uid: k, start: 16384, len: 99, stem: 3, reverse: true, macro: 7, chain: "01" + "00".repeat(47) },
      { keep: true }, {}, { half: true }],
    bpm: 128, lead: 0, loop: 8, lanes: [null, { src: "random", depth: 2, bind: "vol", slot: 4 }, null, null] })),
};
const pySet = (j) => Buffer.from(py(`import json, sprl_song as s
sys.stdout.write(s.set_from_json(json.loads(sys.argv[1])).hex())`, JSON.stringify(j)), "hex");

test("k: set record == sprl_song.set_from_json (16 scenes, 8 shapes, settings, items); lanes only: one block", () => {
  const { setRecord } = SETM;
  eqBytes(setRecord(SET), pySet(SET), "full set");
  const few = { lanes: [SET.lanes[0]], items: SET.items };
  eqBytes(setRecord(few), pySet(few), "items, no scenes");
  assert.equal(setRecord({}).length, 512);
  eqBytes(setRecord({}), pySet({}), "empty");
  // the baked wash's layer: entry, ramp, the devices' sound, one record each (the bytes a second scene had stay 0;
  // byte 498 is not written: a set's old "stems" choice is no setting any more)
  const ws = { settings: { pads: "granular", wash: { entry: 3, ramp: 8, stems: "fade", on: "group", devices: { ring: [1, 2, 3, 4, 5, 6, 7], color: [21, 22, 23, 24, 51], space: [31, 32, 33, 34, 35] } } } };
  const wr = setRecord(ws);
  eqBytes(wr, pySet(ws), "wash settings");
  assert.deepEqual([[...wr.subarray(173, 176)], [...wr.subarray(178, 192)], [...wr.subarray(479, 497)], wr[498], wr[497], wr[499], wr[500]],
    [[1, 8, 3], [1, 2, 3, 4, 5, 6, 7, 0, 0, 0, 0, 0, 0, 0], [21, 22, 23, 24, 31, 32, 33, 34, 35, 0, 0, 0, 0, 0, 0, 0, 0, 0], 0, 51, 0, 2]);
  // a set json from when a device had two scenes of its own: its first is the device, in both packers
  { const old = { settings: { pads: "granular", wash: { entry: 3, ramp: 8, on: "group", scenes: { ring: [[1, 2, 3, 4, 5, 6, 7], [8, 9, 10, 11, 12, 13, 14]], color: [[21, 22, 23, 24, 51], [25, 26, 27, 28, 52]], space: [[31, 32, 33, 34, 35], [36, 37, 38, 39, 40]] } } } };
    eqBytes(setRecord(old), wr, "two scenes: the first"); eqBytes(pySet(old), wr, "two scenes: the first (sprl_song)"); }
  // wash.second: each device's second scene is a sound of its own, in both packers; not without wash.devices
  { const two = { settings: { wash: { ...ws.settings.wash, second: { ring: [8, 9, 10, 11, 12, 13, 14], color: [25, 26, 27, 28, 52], space: [36, 37, 38, 39, 40] } } } }, r = setRecord(two);
    eqBytes(r, pySet(two), "a second sound");
    assert.deepEqual([r[173], [...r.subarray(178, 192)], [...r.subarray(479, 497)], r[497], r[498], r[499]],
      [2, [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14], [21, 22, 23, 24, 31, 32, 33, 34, 35, 25, 26, 27, 28, 36, 37, 38, 39, 40], 51, 0, 52]);
    assert.throws(() => setRecord({ settings: { wash: { second: two.settings.wash.second } } }), /wash\.second/); }
  assert.deepEqual([...setRecord({ settings: { wash: { entry: 0 } } }).subarray(173, 176)], [0, 0, 0]);
  // the wash's movers (bytes 501-506): none given = none, as []; shape | amount << 3, target | period << 3
  assert.deepEqual([...wr.subarray(501, 507)], [0, 0, 0, 0, 0, 0]);
  const wm = (movers) => ({ settings: { wash: { movers } } });
  assert.deepEqual([...setRecord(wm([])).subarray(501, 507)], [0, 0, 0, 0, 0, 0]);
  { const m = wm([{ shape: "square", target: "ring", period: 0.3, amount: 31 }, { shape: "saw", target: "filter", period: 60, amount: 1 }]);
    assert.deepEqual([...setRecord(m).subarray(501, 507)], [3 | 31 << 3, 6, 2 | 1 << 3, 3 | 31 << 3, 0, 0]); eqBytes(setRecord(m), pySet(m), "wash movers"); }
  { const m = wm([{ shape: null, period: 2, amount: 3 }, { target: null, period: 2, amount: 3 }, { period: 2, amount: 3 }]); // null: off, in both packers; not given: a sine on the level
    assert.deepEqual([...setRecord(m).subarray(501, 507)], [3 << 3, 1 | 11 << 3, 1 | 3 << 3, 11 << 3, 1 | 3 << 3, 1 | 11 << 3]); eqBytes(setRecord(m), pySet(m), "wash movers, null"); }
  for (const bad of [[{ period: 0.2, amount: 1 }], [{ period: 1, amount: 32 }], [{ period: 1, amount: 1, shape: "tri" }], [{ period: 1, amount: 1, target: "pitch" }], Array(4).fill({ period: 1, amount: 1 })])
    assert.throws(() => setRecord(wm(bad)), /wash\.movers/);
  assert.throws(() => setRecord({ settings: { wash: { devices: { ring: [1] } } } }), /wash\.devices\.ring: 7 values/);
  // a mover's period byte from seconds and back; what a mover costs, in words; off: nothing
  assert.deepEqual([0.3, 60, 4].map((x) => SETM.moverStep(x)), [0, 31, 15]);
  assert.ok([0, 7, 16, 31].every((n) => SETM.moverStep(SETM.moverPeriod(n)) === n));
  assert.deepEqual([SETM.moverCost({ shape: null, target: "level", amount: 9 }), SETM.moverCost({ shape: "sine", target: "level", amount: 0 })], ["", ""]);
  // the lines' numbers are the cost model's (chains.mjs moverCycles: the engine's lane and pan constants, the tuning's filter), at the song's rate
  { const eng = fs.readFileSync(path.join(REPO, "apps/sp-1ll/engine/engine.c"), "utf8"), engh = fs.readFileSync(path.join(REPO, "apps/sp-1ll/engine/engine.h"), "utf8");
    assert.deepEqual([C.CY_LANE, C.CY_LBIND, C.CY_PAN], [+eng.match(/\[ENG_CY_LANE\] = (\d+)/)[1], +eng.match(/\[ENG_CY_LBIND\] = (\d+)/)[1], +engh.match(/#define ENG_PAN_CY\s+(\d+)/)[1]]);
    const cy = Object.fromEntries(T.FIELDS.map((f) => [f[0], f[1]])), mv = (target) => ({ shape: "saw", target, amount: 9 }), up = "costs nothing with the wash down; with it up, ";
    assert.deepEqual(["level", "pan", "filter", "ring"].flatMap((t) => [1, 0].map((h) => { const c = C.moverCycles(t, cy, h); return [c.own, c.each]; })), [[5, 0], [5, 0], [5, 2], [5, 4], [5, 28], [5, 55], [2, 0], [2, 0]]);
    assert.equal(SETM.moverCost(mv("level"), 2), `${up}5 cycles a frame.`);
    assert.equal(SETM.moverCost(mv("pan"), 2), `${up}9 cycles a frame (5, and 2 a washed stem: 2).`);
    assert.equal(SETM.moverCost(mv("pan"), 2, 0), `${up}13 cycles a frame (5, and 4 a washed stem: 2).`, "a 48 kHz song: a pan is 4");
    assert.equal(SETM.moverCost(mv("pan")), `${up}5 cycles a frame and 2 more a washed stem.`);
    assert.equal(SETM.moverCost(mv("filter"), 2), `${up}61 cycles a frame (5, and a dj filter on 2 washed stems: 28 each). no room: that stem's filter is not moved.`, "the sum the model has: 61");
    assert.equal(SETM.moverCost(mv("filter"), 3, 0), `${up}170 cycles a frame (5, and a dj filter on 3 washed stems: 55 each). no room: that stem's filter is not moved.`);
    assert.equal(SETM.moverCost(mv("filter"), 1, 1, { ...cy, cy_filter: 40 }), `${up}25 cycles a frame (5, and a dj filter on 1 washed stem: 20 each). no room: that stem's filter is not moved.`, "the tuning's table");
    assert.equal(SETM.moverCost(mv("filter")), `${up}5 cycles a frame and a dj filter on each washed stem (28 cycles each). no room: that stem's filter is not moved.`);
    assert.match(SETM.moverCost(mv("ring")), /^2 cycles a frame on the ring;/); }
  assert.deepEqual([...setRecord({ settings: { wash: { movers: [{ shape: "sine", target: "filter", amount: 31, period: 60 }, { shape: null, target: "level", amount: 16, period: 6.4 }, { shape: "random", target: "space", amount: 16, period: 0.3 }] } } }).subarray(501, 507)], [249, 251, 0 | 16 << 3, 1 | SETM.moverStep(6.4) << 3, 132, 4]);
  // a set of songs with and without a baked wash is told; all with, all without, none: nothing to tell
  assert.match(SETM.washMixNote([3, 0, 4]), /^2 of 3 songs have a baked wash/);
  assert.deepEqual([SETM.washMixNote([3, 4]), SETM.washMixNote([0, 0]), SETM.washMixNote([])], ["", "", ""]);
  // the card's set as read back: its function + track mode (the default is chords); not a set record: null
  assert.deepEqual(["granular", "hot cues", undefined, "fx throws"].map((pads) => SETM.recordPads(setRecord({ settings: { pads } }))), ["granular", "hot cues", "chords", "punch pads"]);
  { const bad = setRecord({ settings: { pads: "granular" } }); bad[164] ^= 1;
    assert.deepEqual([SETM.recordPads(bad), SETM.recordPads(new Uint8Array(512))], [null, null], "a record that does not check out, a block that is none"); }
  // a baked wash and a set that does not reach it: told with the fix; a granular set: nothing
  assert.equal(SETM.washReachNote("granular"), "");
  assert.equal(SETM.washReachNote(undefined), "this song has a baked wash, but there is no set on the card (the device then plays chords on function + track): the device will not play the wash. to reach it, set function + track to granular on the set plate and upload the set.");
  assert.match(SETM.washReachNote("hot cues", 1), /^a song on the card has a baked wash, but the set on the card has function \+ track on hot cues: the device will not play the wash\. to reach it,/);
  assert.match(SETM.washReachNote(null, 3), /^3 songs on the card have a baked wash, and the set on the card could not be read: the device plays the wash only in a granular set\. to reach it,/);
  assert.throws(() => setRecord({ scenes: [...Array(17)].map(() => SET.scenes[0]) }), /16 scenes/);
});

test("e: a set uploads as the catalog's set entry; a second replaces it", async () => {
  const h = await session(path.join(TMP, "e-set.state"));
  try {
    await G.upload(S, h.link, G.packSong([stem(3000, 1)], { title: "a" }));
    const r1 = SETM.setRecord({}), r2 = SETM.setRecord(SET);
    await G.upload(S, h.link, r1, () => {}, true);
    const e2 = await G.upload(S, h.link, r2, () => {}, true);
    const lib = await G.library(S, h.link);
    const sets = lib.entries.filter((e) => e.flags & G.F_SET);
    assert.deepEqual(sets.map((e) => [e.start, e.len, e.uid]), [[e2.start, 25, new DataView(r2.buffer, r2.byteOffset).getUint32(508, true)]]);
    assert.deepEqual(lib.entries.map((e) => e.title), ["a", "set"]);
    eqBytes(await S.regionRead(h.link, e2.start, 25), r2, "read back");
  } finally { await end(h); }
});

test("l: jam pool: createPool makes one blank F_JAM extent; a formatted index lists == sprl_song.pool_jams", async () => {
  const h = await session(path.join(TMP, "l-pool.state"));
  try {
    await G.upload(S, h.link, G.packSong([stem(3000, 1)], { title: "a" }));
    const pe = await J.createPool(S, h.link, 4096);
    await assert.rejects(J.createPool(S, h.link, 4096), /has a jam pool/);
    let r = await J.jams(S, h.link);
    assert.deepEqual([r.pool.start, r.pool.len, r.pool.flags, r.jams], [pe.start, 4096, G.F_JAM, []]);
    eqBytes(await S.regionRead(h.link, pe.start, 2), new Uint8Array(1024), "blank headers");
    // as the device formats and commits: header copy 1 (seq 2), index copy 1 (2 entries)
    const idx = new Uint8Array(512), hd = new Uint8Array(512), d = new DataView(idx.buffer), e = new DataView(hd.buffer);
    for (const [i, id, start, len, fl, dur] of [[0, 1, 66, 9, 0, 3000], [1, 2, 75, 4, 1 | J.J_OVERDUB, 0]]) {
      d.setUint32(64 * i, id, true); d.setUint32(64 * i + 4, start, true); d.setUint32(64 * i + 8, len, true);
      idx[64 * i + 13] = fl; d.setUint32(64 * i + 16, dur, true); d.setUint32(64 * i + 20, 77 + i, true);
      d.setUint32(64 * i + 24, 0x53494D31, true); d.setUint32(64 * i + 28, 0xABC, true);
      idx.set(new TextEncoder().encode(`jam 00${id}`), 64 * i + 32);
    }
    hd.set(new TextEncoder().encode("SP1LJPL1"));
    e.setUint32(8, 2, true); e.setUint32(12, 79, true); e.setUint32(16, 2, true); e.setUint32(20, 3, true);
    hd[24] = 1; e.setUint32(28, G.crc32(idx.subarray(0, 128)), true); e.setUint32(508, G.crc32(hd.subarray(0, 508)), true);
    await S.songWrite(h.link, pe.start + 1, hd);
    await S.songWrite(h.link, pe.start + 34, idx);
    r = await J.jams(S, h.link);
    const blocks = await S.regionRead(h.link, pe.start, 32);
    const more = await S.regionRead(h.link, pe.start + 32, 3);
    const raw = Buffer.concat([Buffer.from(blocks), Buffer.from(more)]).toString("hex");
    const want = JSON.parse(py(`import json, sprl_song as s
b = bytes.fromhex(sys.argv[1])
sys.stdout.write(json.dumps(s.pool_jams(lambda k, n: b[512 * k:512 * (k + n)])))`, raw));
    assert.deepEqual(r.jams, want);
    assert.deepEqual(r.jams.map((j) => [j.id, j.name, j.flags, j.dur]), [[1, "jam 001", 0, 3000], [2, "jam 002", 9, 0]]);
  } finally { await end(h); }
});

test("l: send back (JAM_COMMIT, real C core): the jam at the free tail under the next id, listed; a torn jam refused, the pool unchanged", async () => {
  const h = await session(path.join(TMP, "l-send.state"));
  try {
    await G.upload(S, h.link, G.packSong([stem(3000, 1)], { title: "a" }));
    const pe = await J.createPool(S, h.link, 4096);
    // as the device formats: header copy 0 (seq 1), no jams
    const hd = new Uint8Array(512), e = new DataView(hd.buffer);
    hd.set(new TextEncoder().encode("SP1LJPL1"));
    e.setUint32(8, 1, true); e.setUint32(12, 66, true); e.setUint32(20, 1, true);
    e.setUint32(508, G.crc32(hd.subarray(0, 508)), true);
    await S.songWrite(h.link, pe.start, hd);
    const jh = new Uint8Array(512), st = new Uint8Array(512).fill(7);
    jh.set(new TextEncoder().encode("SP1LJAM1")); jh[8] = 1;
    const ev = [{ t: 5, code: 1, v: 0 }, { t: 30, code: 0, v: 0 }, { t: 40, code: X.E_FABS, v: 512 }, { t: 600, code: X.E_END, v: 0 }];
    const jam = X.packJam(jh, st, X.encodeLog(ev), { id: 9, flags: X.H_OVERDUB | X.H_EDITED, parent: 9 });
    let r = await J.jams(S, h.link);
    assert.deepEqual(await X.sendBack(S, h.link, r.pool, r.read, jam), { id: 1, name: "jam 001", start: 66 });
    r = await J.jams(S, h.link);
    assert.deepEqual(r.jams.map((j) => [j.id, j.start, j.len, j.flags, j.dur, j.name]), [[1, 66, 3, 8 | X.J_EDITED, 600, "jam 001"]]);
    const back = await r.read(pe.start + 66, 3);
    eqBytes(back, X.withId(jam, 1), "the jam");
    assert.deepEqual(X.parseJam(back).events.map((x) => [x.t, x.code]), ev.map((x) => [x.t, x.code]));
    // a torn log block: the device refuses (status 7), the header and index stay
    const bad = jam.slice();
    bad[2 * 512 + 20] ^= 1;
    const before = await S.regionRead(h.link, pe.start, 2);
    assert.equal(await status(X.sendBack(S, h.link, r.pool, r.read, bad)), 7);
    eqBytes(await S.regionRead(h.link, pe.start, 2), before, "headers unchanged");
    assert.equal((await J.jams(S, h.link)).jams.length, 1);
    // the next one goes in after it
    assert.deepEqual(await X.sendBack(S, h.link, r.pool, r.read, jam), { id: 2, name: "jam 002", start: 69 });
    assert.deepEqual((await J.jams(S, h.link)).jams.map((j) => j.id), [1, 2]);
  } finally { await end(h); }
});

test("l: wav24: a 24-bit stereo 48 kHz header, little-endian samples, clamped", () => {
  const w = X.wav24(new Int32Array([1, -1, 8388607, -9000000])), d = new DataView(w.buffer);
  assert.equal(w.length, 56);
  assert.deepEqual([d.getUint16(22, true), d.getUint16(32, true), d.getUint16(34, true), d.getUint32(40, true)], [2, 6, 24, 12]);
  assert.deepEqual([...w.subarray(44)], [1, 0, 0, 255, 255, 255, 255, 255, 127, 0, 0, 128]);
});

test("l: wavBytes: a 16-bit stereo 48 kHz header", () => {
  const w = J.wavBytes(new Int16Array([1, -1, 2, -2])), d = new DataView(w.buffer);
  assert.equal(w.length, 52);
  assert.deepEqual([d.getUint32(24, true), d.getUint16(22, true), d.getUint32(40, true), d.getInt16(46, true)], [48000, 2, 8, -1]);
});

test("m: master record: a jam's audio blocks and the recording (gaps as silence) == sprl_song.jam_audio / recording_pcm; firstDiff", () => {
  const enc = Buffer.from(py(`import sys, sprl_song as s
sys.stdout.buffer.write(s.encode_greedy([(f * 37) % 2000 - 1000 for f in range(2 * 3 * s.FRAMES)]))`), "latin1");
  const head = (seq, n) => { const h = new Uint8Array(512), d = new DataView(h.buffer); d.setUint16(0, 7, true); d.setUint16(2, seq, true); d.setUint16(6, n << 9, true); return h; };
  const gap = new Uint8Array(enc.subarray(1024)); gap[3] = 2;
  const blk0 = new Uint8Array(512); new DataView(blk0.buffer).setUint32(12, 7, true);
  const parts = [blk0, new Uint8Array(512), head(0, 2), enc.subarray(0, 512), enc.subarray(512, 1024), head(1, 1), gap, head(9, 0)];
  const jam = new Uint8Array(parts.length * 512);
  parts.forEach((p, i) => jam.set(p, i * 512));
  const a = J.jamAudio((i) => jam.subarray(i * 512, (i + 1) * 512), parts.length);
  assert.equal(a.length, 3 * 512);
  const f = path.join(TMP, "jam.bin");
  fs.writeFileSync(f, jam);
  const want = JSON.parse(py(`import sys, json, sprl_song as s
b = open(sys.argv[1], "rb").read()
a = s.jam_audio(b)
print(json.dumps([a.hex(), s.recording_pcm(a)]))`, f));
  assert.equal(Buffer.from(a).toString("hex"), want[0]);
  assert.deepEqual([...J.recordingPcm(a)], want[1]);
  assert.equal(J.recordingPcm(a, 600).length, 1200);
  assert.equal(J.firstDiff(a, a), -1);
  const b = new Uint8Array(a); b[512 + 100] ^= 1;
  assert.equal(J.firstDiff(a, b), 1);
  assert.equal(J.firstDiff(a, a.subarray(0, 1024)), 2);
});

test("m: the set's master record setting -> byte 89 (1 on, 2 off, 0 the device's default off)", () => {
  for (const [v, b] of [[true, 1], [false, 2], [undefined, 0]]) assert.equal(SETM.settingsBytes({ master_record: v })[89 - 74], b);
});

test("m: the set's scene transition -> byte 91 (1 roll, 2 all on the bar, 3 cut, 0 the device's default roll)", () => {
  for (const [v, b] of [["roll", 1], ["all on the bar", 2], ["cut", 3], [undefined, 0]]) assert.equal(SETM.settingsBytes({ scene_transition: v })[91 - 74], b);
});

test("m: the set's key routing -> byte 95 (0 stock, 1 vol+ out, 2 vol- out), = sprl_song", () => {
  for (const [v, b] of [["stock", 0], ["vol+ out", 1], ["vol- out", 2], [undefined, 0]]) {
    const j = { settings: { key_routing: v } };
    assert.equal(SETM.setRecord(j)[95], b);
    eqBytes(SETM.setRecord(j), pySet(j), `key routing ${v}`);
  }
});

test("m: the studio's playback version is the engine's; an edited jam is stamped with it", () => {
  const h = fs.readFileSync(path.join(REPO, "apps/sp-1ll/engine/engine.h"), "utf8");
  assert.equal(J.PLAY_VER, Number(/#define ENG_PLAY_VER\s+(\d+)u/.exec(h)[1]));
  const hdr = new Uint8Array(512); hdr.set(new TextEncoder().encode("SP1LJAM1")); new DataView(hdr.buffer).setUint32(16, 0xDEADBEEF, true);
  const st = new Uint8Array(512), dv = (b) => new DataView(b.buffer, b.byteOffset);
  assert.equal(dv(X.packJam(hdr, st, new Uint8Array(4), { id: 2, flags: 0, parent: 0 })).getUint32(16, true), 0xDEADBEEF);
  assert.equal(dv(X.packJam(hdr, st, new Uint8Array(4), { id: 2, flags: 0, parent: 0, ver: J.PLAY_VER })).getUint32(16, true), J.PLAY_VER);
  assert.equal(J.POOL_DEFAULT * 512, 512 * 1048576); // 512 MiB
});

test("m: a MIDI clock's outcomes (tempo 0x22, transport 0x23) parse, re-encode byte for byte, and stay in an edit's source", () => {
  const h = fs.readFileSync(path.join(REPO, "apps/sp-1ll/engine/engine.h"), "utf8");
  assert.match(h, /ENG_JE_END, ENG_JE_TEMPO, ENG_JE_XPORT \}/);
  // key 0 down (snap 0), tempo 128.5 BPM, transport play pos 32 fr 17, checkpoint, end
  const s = Uint8Array.from([5, 0x01, 0, 3, X.E_TEMPO, 0x00, 0x80, 0x80, 0x00, 1, X.E_XPORT, 2, 32, 0, 17, 0, 0, X.E_CK, 1, 2, 2, X.E_END]);
  const ev = X.parseLog(s);
  assert.deepEqual(ev.map((e) => [e.t, e.code]), [[5, 1], [8, X.E_TEMPO], [9, X.E_XPORT], [9, X.E_CK], [11, X.E_END]]);
  assert.deepEqual(ev[1].v, [0x00, 0x80, 0x80, 0x00]);
  assert.deepEqual(X.encodeLog(ev), s);
  const hdr = new Uint8Array(512); hdr.set(new TextEncoder().encode("SP1LJAM1"));
  const src = X.parseJam(X.sourceJam({ hdr, st: new Uint8Array(512), id: 3 }, ev).slice()).events;
  assert.deepEqual(src.map((e) => e.code), [1, X.E_TEMPO, X.E_XPORT, X.E_END]);
});

// (n) split into stems (split.mjs) against a fake desktop host: the button's rule, progress, the 4 stems, errors
test("o: admit (the rack's meter): songCost when nothing is refused; busy and no-room refusals in slot order; the split admitted first; MAC_DEF == engine.c mac_def", () => {
  const D = T.defaults(), cy = (n) => D[T.I[n]]; // the cost table the device compiles in
  const zero = new Uint8Array(48), on = (types, extra = {}) => G.chainRecord({ ...C.defaultChain(), ...extra,
    nodes: [0, 1, 2, 3].map((k) => (types[k] ? C.node(types[k], true) : C.node())) });
  const a = on(["filter", "color"]), b = on(["filter"]);
  const k = C.admit([a, b, zero, zero]);
  assert.equal(k.model, C.songCost([a, b, zero, zero]).model);
  assert.deepEqual(k.per, [cy("cy_filter") + cy("cy_color"), cy("cy_filter"), 0, 0]);
  assert.equal(k.room, k.budget - k.model);
  // auto-wah on two slots: the first takes the one instance
  const g = on(["auto-wah"]), r = C.admit([g, g], T.defaults(), { names: ["drums", "vocals"] });
  assert.deepEqual([r.nodes[0][0].state, r.nodes[1][0].state], ["on", "refused"]);
  assert.equal(r.nodes[1][0].why, "auto-wah is busy on drums: stays off");
  assert.equal(r.wanted, r.model + cy("cy_wah"));
  // color has two instances; a 3rd is busy
  const c3 = C.admit([on(["color"]), on(["color"]), on(["color"])]);
  assert.deepEqual(c3.nodes.map((n) => n[0].state), ["on", "on", "refused"]);
  // no room: the budget never passes
  const v = T.defaults(); v[T.I.budget_pct] = 50;
  const full = C.admit([on(["auto-wah", "space", "color", "filter"]), on(["whammy", "auto-wah"])], v);
  assert.ok(full.model <= full.budget && full.nodes.flat().some((n) => n.state === "refused" && /^no room: /.test(n.why)));
  // a split (blend < 255) costs cy_blend, admitted before the node at the split
  const s = C.admit([on(["filter", "color"], { split: 1, blend: 128 })]);
  assert.deepEqual(s.split[0], { state: "on", cost: cy("cy_blend"), why: "" });
  assert.equal(s.per[0], cy("cy_filter") + cy("cy_blend") + cy("cy_color"));
  // the default macros, byte for byte
  const src = fs.readFileSync(path.join(REPO, "apps/sp-1ll/engine/engine.c"), "utf8");
  const m = src.match(/mac_def\[4\]\[25\] = \{([^;]*)\};/)[1].match(/\{[^}]*\}/g).map((r) => r.slice(1, -1).split(",").map((x) => Number(x.trim())));
  assert.deepEqual(m, C.MAC_DEF);
  const t = C.macroTargets(C.MAC_DEF[0], C.defaultChain());
  assert.deepEqual(t.map((x) => x.label), ["dj filter", "filter resonance", "tape color drive", "beat repeat"]); // README: low-pass, resonance, drive, beat repeat
  assert.ok(t.every((x) => x.pts.length === 33 && x.pts[0][1] >= 0 && x.pts[32][1] <= 1));
});

test("n: split into stems: shown only for one unnamed mix in the desktop studio; progress, 4 stems by role, errors", async () => {
  const SPL = await import("../sp-1ll/split.mjs");
  const one = (name) => [{ name, file: new File(["x"], name) }];
  assert.equal(SPL.canSplit(one("song.mp3"), false, true), true);
  assert.equal(SPL.canSplit(one("song.mp3"), false, false), false); // browser
  assert.equal(SPL.canSplit(one("song.mp3"), true, true), false); // ticked "one mix"
  assert.equal(SPL.canSplit([...one("a.wav"), ...one("b.wav")], false, true), false);
  for (const n of ["vocals.wav", "song - Bass.flac", "song_drums.wav", "song other.ogg"]) assert.equal(SPL.canSplit(one(n), false, true), false, n);
  assert.equal(SPL.canSplit(one("bassline.wav"), false, true), true);
  const seen = [];
  const host = (events, status = 200) => async (url, o = {}) => {
    seen.push([o.method || "GET", url, o.body]);
    if (url.startsWith("/stems-api/stem/")) return new Response(new Blob([url.slice(16)]));
    if (status !== 200) return Response.json(events, { status });
    return new Response(new ReadableStream({ start(c) { // one event split across two chunks
      const s = events.map((e) => JSON.stringify(e) + "\n").join(""), h = s.length >> 1;
      c.enqueue(new TextEncoder().encode(s.slice(0, h))); c.enqueue(new TextEncoder().encode(s.slice(h))); c.close();
    } }));
  };
  const mixf = new File(["mix bytes"], "My Song.mp3"), lines = [];
  const files = await SPL.split(mixf, (l) => lines.push(l), host([{ line: "loading model" }, { line: "50%|#####" }, { line: "/m/My Song  (peak 0.98)" }, { done: true }]));
  assert.deepEqual(lines, ["loading model", "50%|#####", "/m/My Song  (peak 0.98)"]);
  assert.deepEqual(files.map((f) => f.name), ["drums.wav", "bass.wav", "other.wav", "vocals.wav"]);
  assert.deepEqual(await Promise.all(files.map((f) => f.text())), G.ROLES);
  assert.deepEqual(seen[0].slice(0, 2), ["POST", "/stems-api/split?name=My%20Song.mp3"]);
  assert.equal(seen[0][2], mixf); // the mix itself is the body
  // the roles the page gives the 4 files by name (page.mjs guessRole): drums, bass, other, vocals
  const RE = [/drum|perc|beat|kit/, /bass/, /other|inst|melod|music|accomp|keys|piano|guitar|synth/, /voc|vox|voice|acap|sing/];
  assert.deepEqual(files.map((f) => RE.findIndex((re) => re.test(f.name))), [0, 1, 2, 3]);
  await assert.rejects(SPL.split(mixf, () => {}, host([{ line: "x" }, { error: "split cancelled" }])), /^Error: split cancelled$/);
  await assert.rejects(SPL.split(mixf, () => {}, host({ error: "no stems command at /x/stems", install: "install a `stems SONG` command" }, 503)),
    /no stems command at \/x\/stems: install a `stems SONG` command/);
  seen.length = 0;
  await SPL.cancel(host([]));
  assert.deepEqual(seen.map((s) => s.slice(0, 2)), [["POST", "/stems-api/cancel"]]);
});

// ---- (n) folder queue (batch.mjs) against the real C core ---------------------------------------
const FOLDER = ["box/01 intro/drums.wav", "box/01 intro/bass.wav", "box/01 intro/other.wav", "box/01 intro/vocals.wav",
  "box/02 song/02 song - drums.flac", "box/02 song/02 song - vocals.flac", "box/flat/a_drums.wav", "box/flat/a_bass.wav",
  "box/flat/b-drums.wav", "box/flat/b-vocals.wav", "box/03 mix.mp3", "box/04 jam.wav", "box/broken.wav", "box/05 drums take.wav",
  "box/sub/06 live.flac", "box/sub/07 end.ogg", "box/.DS_Store", "box/._03 mix.mp3", "box/cover.jpg", "box/notes.txt", "box/empty.wav"];
const folder = () => FOLDER.map((p) => ({ path: p, file: new File(p.endsWith("empty.wav") ? [] : [p], p.split("/").pop()) }));
const SONGS = ["01 intro", "02 song", "03 mix", "04 jam", "05 drums take", "broken", "a", "b", "06 live", "07 end"];
/** The page's pipeline stand-in: a song image from synthetic stems (its size from its name); "broken" won't decode. */
function steps(lib, extra = {}) {
  const calls = { prepare: 0, upload: 0, split: 0 }, seed = (n) => [...n].reduce((a, c) => (a * 31 + c.charCodeAt(0)) >>> 0, 7) % 40 + 1;
  return { calls, s: {
    prepare: async (s, files) => {
      calls.prepare++;
      if (s.name === "broken" && !extra.fixed) throw new Error("can't decode broken.wav: EncodingError");
      return { image: G.packSong(files.map((f, i) => stem(1500 + 700 * files.length, seed(s.name) + i)),
        { title: s.name, roles: files.map((f) => f.role), names: s.kind === "mix" && files.length === 1 ? ["mix"] : files.map((f) => G.ROLES[f.role]) }), heavy: "" };
    },
    split: async (s) => { calls.split++; return G.ROLES.map((r, role) => ({ file: new File([r], `${r}.wav`), role })); },
    library: () => G.library(S, lib()),
    upload: async (image) => { calls.upload++; await G.upload(S, lib(), image); },
    cancelled: () => false, ...extra } };
}

test("n: group: stem folders and prefixes = songs with roles, loose files = mixes, junk skipped, a doubled role refused", async () => {
  const BT = await import("../sp-1ll/batch.mjs");
  const q = BT.group(folder());
  assert.deepEqual(q.map((s) => s.name).sort(), [...SONGS].sort());
  const by = Object.fromEntries(q.map((s) => [s.name, s]));
  assert.deepEqual(by["01 intro"].files.map((f) => f.role).sort(), [0, 1, 2, 3]);
  assert.deepEqual([by["02 song"].kind, by["02 song"].files.map((f) => f.role).sort()], ["stems", [0, 3]]);
  assert.deepEqual([by.a.files.map((f) => f.role).sort(), by.b.files.map((f) => f.role).sort()], [[0, 1], [0, 3]]);
  for (const m of ["03 mix", "04 jam", "05 drums take", "broken", "06 live", "07 end"]) assert.equal(by[m].kind, "mix", m);
  assert.ok(q.every((s) => s.state === "queued"));
  // each song its own uid (the header's crc32), not the CRC residue every song had before 0.18.0
  const u1 = G.entryFor(G.packSong([stem(900, 1)], { title: "x" }), 0).uid, u2 = G.entryFor(G.packSong([stem(700, 2)], { title: "y" }), 0).uid;
  assert.ok(u1 !== u2 && u1 !== G.UID_OLD && u2 !== G.UID_OLD);
  const d = BT.group([{ path: "x/k_drums.wav", file: new File(["1"], "k_drums.wav") }, { path: "x/k-drum.wav", file: new File(["2"], "k-drum.wav") }]);
  assert.deepEqual([d.length, d[0].state, d[0].why, d[0].bad], [1, "failed", "two drums files", true]);
});

test("n: queue: 10 songs unattended, one fails, retry, re-import skips what is on the card, card full stops cleanly, cancel, lost link", async () => {
  const BT = await import("../sp-1ll/batch.mjs");
  let h = await session(path.join(TMP, "n1.state"));
  try {
    const q = BT.group(folder()), seen = [], { calls, s } = steps(() => h.link);
    s.changed = (x) => seen.push(`${x.name}:${x.state}`);
    assert.equal(await BT.run(q, s), "done");
    const broken = q.find((x) => x.name === "broken");
    assert.deepEqual([broken.state, broken.why], ["failed", "can't decode broken.wav: encodingerror"]);
    assert.equal(q.filter((x) => x.state === "done" && !x.why).length, 9);
    assert.ok(seen.includes("01 intro:analyzing") && seen.includes("01 intro:uploading") && seen.includes("01 intro:done"));
    let lib = await G.library(S, h.link);
    assert.deepEqual(lib.entries.map((e) => e.title).sort(), SONGS.filter((n) => n !== "broken").sort());
    // retry: only the failed song runs again
    const r = steps(() => h.link, { fixed: true });
    assert.equal(await BT.run(q, r.s), "done");
    assert.deepEqual([broken.state, r.calls.prepare, r.calls.upload], ["done", 1, 1]);
    // the same folder again: every song is on the card already, nothing written
    const again = BT.group(folder()), r2 = steps(() => h.link, { fixed: true });
    assert.equal(await BT.run(again, r2.s), "done");
    assert.ok(again.every((x) => x.state === "done" && x.why === "already on the card"));
    assert.deepEqual([r2.calls.prepare, r2.calls.upload, (await G.library(S, h.link)).entries.length], [10, 0, 10]);
    assert.equal(calls.split, 0);
  } finally { await end(h); }

  // the smallest card with a song region (36 MiB): a song filling it but 64 blocks, two of 16, then
  // one of 48 that doesn't fit: 3 done, the 4th "card full", the rest queued, the catalog intact
  const cap = 262160, room = G.dataEnd(cap) - 16384, q = BT.group(folder());
  const lens = [room - 65, 15, 15, 47];
  const blank = (title, n) => { // a header + n stem blocks (the installer checks no audio)
    const img = new Uint8Array((n + 1) * 512);
    img.set(G.songHeader({ title, frames: n * 1010, stems: [{ start: 1, len: n, role: 0, name: "mix" }] }));
    return img;
  };
  h = await session(path.join(TMP, "n2.state"), cap);
  try {
    const { s } = steps(() => h.link);
    s.prepare = async (x) => ({ image: blank(x.name, lens[q.indexOf(x)] ?? 15), heavy: "" });
    assert.equal(await BT.run(q, s), "card full");
    assert.deepEqual(q.map((x) => x.state), ["done", "done", "done", "failed", ...Array(6).fill("queued")]);
    assert.match(q[3].why, /^card full: no room for \d+ blocks/);
    assert.deepEqual((await G.library(S, h.link)).entries.map((e) => e.title), q.slice(0, 3).map((x) => x.name));
  } finally { await end(h); }

  // cancel after the first song; a lost link stops the queue; a mix marked split goes through split()
  const c = BT.group(folder()), lib = { entries: [] };
  let n = 0;
  const fake = { ...steps(() => null, { fixed: true }).s, library: async () => lib, upload: async () => { n++; }, cancelled: () => n >= 1 };
  assert.equal(await BT.run(c, fake), "cancelled");
  assert.deepEqual(c.map((x) => x.state), ["done", ...Array(9).fill("queued")]);
  const mix = c.find((x) => x.name === "03 mix");
  mix.split = true;
  const fk = steps(() => null, { fixed: true });
  const st2 = { ...fk.s, library: async () => lib, upload: async () => { if (n++ >= 3) throw Object.assign(new Error("device closed the connection"), { stop: true }); }, cancelled: () => false };
  assert.equal(await BT.run(c, st2), "stopped");
  assert.equal(fk.calls.split, 1);
  assert.equal(mix.state, "done");
  assert.deepEqual(c.filter((x) => x.state === "failed").map((x) => x.why), ["device closed the connection"]);
  assert.ok(c.some((x) => x.state === "queued"));
});

// ---- (p) the preview: render.wasm's live API (live.mjs), the worklet ------------------------------
const WASM = () => new WebAssembly.Module(fs.readFileSync(new URL("../sp-1ll/render.wasm", import.meta.url)));
function previewSong(o = {}) { // 4 stems, 6 s, 120 bpm on the grid; chains on stems 1-3 unless o.dry
  const F = 6 * 48000, stems = [0, 1, 2, 3].map((n) => {
    const x = new Int16Array(2 * F);
    for (let f = 0; f < F; f++) { const v = Math.round(5000 * Math.sin(2 * Math.PI * 110 * (n + 1) * f / 48000)) + ((f * (40 + 17 * n)) % 4000 - 2000); x[2 * f] = v; x[2 * f + 1] = -v >> 1; }
    return x;
  });
  const ch = (types) => { const c = C.fromRecord(new Uint8Array(48)); types.forEach((t, k) => { c.nodes[k] = C.node(t, true); }); return G.chainRecord(c); };
  const chains = o.dry ? [] : [ch(["filter", "color"]), ch(["space"]), ch(["whammy"]), null];
  return G.packSong(stems, { bpm: 120, downbeat: 1000, tflags: G.T_GRID, chains, lofi: o.lofi || 0, wash: o.wash === "tone" ? { group: 3, shift: 0, tracks: [stems[0], stems[0]] } : o.wash ? { group: 15, shift: 0, tracks: [0, 1, 2, 3].map(() => new Int16Array(2 * F)) } : undefined });
}
/** The live API through events [block, type (1 key, 2 fader, 3 header hdrs[a]), a, v]: n blocks of int16 stereo. */
function liveRun(L, ev, n, at = 0, hdrs = []) {
  assert.equal(L.begin(at), 0);
  const out = new Int16Array(n * 192);
  for (let b = 0; b < n; b++) {
    for (const [bb, t, a, v] of ev) if (bb === b) { if (t === 3) L.header(hdrs[a]); else if (t === 1) L.key(a, v); else L.fader(a, v); }
    out.set(L.step(), b * 192);
  }
  return out;
}
const withChain = (img, n, types) => { // img's header with stem n's chain replaced
  const h = img.slice(0, 512), c = C.fromRecord(new Uint8Array(48));
  types.forEach((t, k) => { c.nodes[k] = C.node(t, true); c.nodes[k].params[0] = 20; });
  h.set(G.chainRecord(c), 200 + 48 * n);
  new DataView(h.buffer).setUint32(508, G.crc32(h.subarray(0, 508)), true);
  return h;
};
const PV_EVENTS = [[200, 2, 1, 300], [400, 1, LV.K.fn, 1], ...Array.from({ length: 30 }, (_, j) => [410 + 10 * j, 2, 0, Math.round(1023 * Math.abs(Math.cos(j / 5)))]),
  [750, 1, LV.K.fn, 0], [800, 1, LV.K.t2, 1], [810, 1, LV.K.t2, 0], [1000, 1, LV.K.t2, 1], [1010, 1, LV.K.t2, 0], [1200, 3, 0, 0]];

test("p: the preview's live API (render.wasm) == the engine built for the host, sample for sample: faders, function + fader, track cut, a chain change, a start inside the song", () => {
  const img = previewSong(), hdr = withChain(img, 3, ["filter"]);
  const src = path.join(TMP, "live.c"), exe = path.join(TMP, "live"), eng = path.join(REPO, "apps/sp-1ll/engine"), rd = path.join(REPO, "apps/sp-1ll/render");
  fs.writeFileSync(src, `#include <stdio.h>
#include <stdlib.h>
#include "engine.h"
#include "render.h"
static uint8_t *img, hdr[4][512];
static long len;
int sp1ll_card_read(uint32_t lba, uint32_t n, uint8_t *dst) {
	if ((long)(lba + n) * 512 > len) return 1;
	memcpy(dst, img + (size_t)lba * 512, (size_t)n * 512);
	return 0;
}
int main(int argc, char **argv) {
	static int ev[4096][4];
	static int16_t out[192];
	uint32_t s[23], at = (uint32_t)strtoul(argv[2], 0, 0), n = (uint32_t)strtoul(argv[3], 0, 0);
	int ne = 0;
	FILE *f = fopen(argv[1], "rb");
	fseek(f, 0, SEEK_END); len = ftell(f); rewind(f); img = malloc((size_t)len);
	if (fread(img, 1, (size_t)len, f) != (size_t)len) return 2;
	for (int i = 4; i < argc; i++) { FILE *h = fopen(argv[i], "rb"); if (fread(hdr[i - 4], 1, 512, h) != 512) return 2; }
	while (ne < 4096 && scanf("%d %d %d %d", &ev[ne][0], &ev[ne][1], &ev[ne][2], &ev[ne][3]) == 4) ne++;
	if (sp1ll_live_begin(0, (uint32_t)(len / 512), at, NULL, 0)) return 1;
	for (int i = 0; i < 4; i++) sp1ll_live_ev(2, i, 1023);
	for (int i = 0; i < 48; i++) sp1ll_live_step(out);
	sp1ll_live_stats(s);
	sp1ll_live_ev(1, ENG_PLAY, 1);
	for (uint32_t b = 0; b < n; b++) {
		for (int e = 0; e < ne; e++) if ((uint32_t)ev[e][0] == b) { if (ev[e][1] == 3) sp1ll_live_hdr(hdr[ev[e][2]]); else sp1ll_live_ev(ev[e][1], ev[e][2], ev[e][3]); }
		sp1ll_live_step(out);
		if (b == 0) sp1ll_live_ev(1, ENG_PLAY, 0);
		fwrite(out, 2, 192, stdout);
	}
	return 0;
}
`);
  const srcs = ["engine.c", "chord.c", "fx.c", "song.c", "adpcm.c", "tune.c", "live.c", "wash.c"].map((f) => path.join(eng, f));
  execFileSync("cc", ["-std=c11", "-DSP1LL_TAPS", "-D_DEFAULT_SOURCE", "-O1", "-ffp-contract=off", "-include", "string.h", "-I" + eng, "-I" + rd, ...srcs, path.join(rd, "render.c"), src, "-o", exe]);
  fs.writeFileSync(path.join(TMP, "live.img"), img); fs.writeFileSync(path.join(TMP, "live.h0"), hdr);
  const mod = WASM();
  for (const [at, n] of [[0, 1500], [48000 + 777, 600]]) {
    const ev = at ? PV_EVENTS.filter((e) => e[0] < 600) : PV_EVENTS;
    const host = execFileSync(exe, [path.join(TMP, "live.img"), String(at), String(n), path.join(TMP, "live.h0")], { input: ev.map((e) => e.join(" ")).join("\n") + "\n", maxBuffer: 64 << 20 });
    const w = liveRun(new LV.Live(mod, img.slice(0)), ev, n, at, [hdr]);
    assert.equal(host.length, w.length * 2);
    eqBytes(new Uint8Array(w.buffer), host, `at ${at}: wasm and host differ`);
    assert.ok(w.some((v) => v !== 0), "silent");
  }
});

test("w: a washed stem's bakes are its dry share and its wash in one track, a track a stem and level; the device plays them at the audition's level (a stem half in)", async () => {
  const F = 48000 * 8, mod = WASM(), eng = await WA.washEngine(mod), amt = [128, 255], levels = WA.levelsDef(2);
  let z = 7;
  const stems = [220, 331, 0, 0].map((hz, i) => { const x = new Int16Array(2 * F); for (let k = 0; hz && k < F; k++) { z = (z * 1103515245 + 12345) >>> 0; x[2 * k] = x[2 * k + 1] = Math.round(5000 * Math.sin(2 * Math.PI * hz * k / 48000) * (0.5 + 0.5 * Math.sin(2 * Math.PI * (2 + i) * k / 48000)) + ((z >>> 16) % 600 - 300)); } return x; });
  const tracks = WA.renderStemBakes(eng, { levels, lowcut: 0 }, stems, 3, amt, 0);
  assert.equal(tracks.length, 4, "2 washed stems x 2 levels");
  assert.deepEqual([1, 2, 3, 4].map(WA.maxLevels), [8, 8, 8, 7], "the levels a wash of 1 .. 4 stems can have (28 tracks)");
  // stem 1's level 2: (1 - a) x stem + wash(a x stem); stem 2 (all in): its wash alone
  // (each washed stem's levels at their make-up, measured on the stem)
  const gains = [128 / 255, 1].map((a, i) => WA.measureGains(eng, { levels, lowcut: 0 }, WA.gainSegments(stems[i], 0), a, 0));
  { const a = 128 / 255, w = WA.renderBakes(eng, { levels, lowcut: 0 }, stems[0].map((v) => Math.round(a * v)), 0, 0x40, null, gains[0])[1];
    const w2 = WA.renderBakes(eng, { levels, lowcut: 0 }, stems[1], 0, 0x40, null, gains[1])[1];
    for (let k = 96000; k < 96000 + 20000; k++) assert.equal(tracks[1][k], Math.max(-32768, Math.min(32767, w[k] + Math.round((1 - a) * stems[0][k]))), `frame ${k >> 1}`);
    eqBytes(new Uint8Array(tracks[3].buffer), new Uint8Array(w2.buffer), "a stem all in"); }
  // the device (a granular song: Function held, fader 2 to the top) against the audition (the wash at the top), each over its own dry mix
  const img = G.packSong(stems, { bpm: 120, downbeat: 1000, tflags: G.T_GRID, wash: { group: 3, amt, shift: 0, tracks } }), n = 3500;
  assert.deepEqual([G.parseSongHeader(img).bakes, G.parseBakeTable(img).bakes.length], [2, 4]);
  const rms = (x, a, b) => Math.sqrt(x.subarray(a * 192, b * 192).reduce((q, v) => q + v * v, 0) / ((b - a) * 192));
  const dry = liveRun(new LV.Live(mod, img.slice(0)), [], n), dev = liveRun(new LV.Live(mod, img.slice(0)), [[100, 1, 9, 1], [110, 2, 1, 0], [120, 2, 1, 1023]], n);
  const aud = (f) => {
    const q = new WA.WashPlayer(eng, null, null, 0), out = new Int16Array(n * 192);
    q.mix(stems.slice(0, 2), 3, 0, amt);
    q.set(WA.washPar({ levels, lowcut: 0 }, 0x40, f, false, gains));
    while (q.pos < n * 96) { const at = q.pos; out.set(q.run(Math.min(WA.N, n * 96 - at)), 2 * at); }
    return out;
  };
  const d = 20 * Math.log10(rms(dev, 2500, n) / rms(dry, 2500, n)), a = 20 * Math.log10(rms(aud(255), 2500, n) / rms(aud(0), 2500, n));
  assert.ok(Math.abs(rms(dev, 2500, n) - rms(dry, 2500, n)) > 0.02 * rms(dry, 2500, n), "the device plays the bakes");
  assert.ok(Math.abs(d - a) < 1, `the wash over the dry mix: device ${d.toFixed(2)} dB, audition ${a.toFixed(2)} dB`);
});

test("p: a fader event changes the output from its block on; a new header's chain takes effect and plays on; a lo-fi song mixes at 24 kHz", () => {
  const img = previewSong(), mod = WASM(), n = 700;
  const base = liveRun(new LV.Live(mod, img.slice(0)), [], n);
  const fad = liveRun(new LV.Live(mod, img.slice(0)), [[300, 2, 1, 0]], n);
  const rms = (x, a, b) => Math.sqrt(x.subarray(a * 192, b * 192).reduce((s, v) => s + v * v, 0) / ((b - a) * 192));
  eqBytes(new Uint8Array(base.buffer, 0, 300 * 384), new Uint8Array(fad.buffer, 0, 300 * 384), "before the fader moved");
  assert.ok(rms(fad, 400, 700) < 0.9 * rms(base, 400, 700), `fader 2 down: ${rms(fad, 400, 700)} vs ${rms(base, 400, 700)}`);
  const L = new LV.Live(mod, img.slice(0)), hdr = withChain(img, 3, ["filter"]);
  let reloaded = -9;
  const ch = (() => { assert.equal(L.begin(0), 0); const out = new Int16Array(n * 192); for (let b = 0; b < n; b++) { if (b === 300) reloaded = L.header(hdr); out.set(L.step(), b * 192); } return out; })();
  assert.equal(reloaded, 1, "one slot reloaded");
  eqBytes(new Uint8Array(base.buffer, 0, 300 * 384), new Uint8Array(ch.buffer, 0, 300 * 384), "before the chain change");
  assert.ok(rms(ch, 400, 700) < 0.97 * rms(base, 400, 700), "the low-pass on stem 4 took effect");
  const s = L.stat();
  assert.ok(s.playing && s.pos >= (n - 2) * 96 && s.pos <= n * 96, `playback ran on: ${JSON.stringify(s.pos)}`);
  assert.ok(s.model > 0 && s.model <= s.cap, `model ${s.model} / ${s.cap}`);
  // a song with a baked wash: Function held, fader 2 up: the bake plays (here a silent track for all four stems) and the stems do not
  const wimg = previewSong({ dry: true, wash: true }), dimg = previewSong({ dry: true });
  assert.equal(G.parseSongHeader(wimg).bakes, 1);
  const evs = [[100, 1, 9, 1], [110, 2, 1, 0], [120, 2, 1, 1023]], wet = liveRun(new LV.Live(mod, wimg), evs, 700), dr = liveRun(new LV.Live(mod, dimg), evs, 700);
  assert.ok(rms(wet, 0, 100) > 1000 && rms(wet, 550, 700) < 0.05 * rms(wet, 0, 100), `the preview plays the bake: ${rms(wet, 0, 100)} -> ${rms(wet, 550, 700)}`);
  assert.ok(rms(dr, 550, 700) > 500, "the same keys on a song with no bakes: the granular layer is not there, the stems play");
  // the readout (stat().wash, washTo; the page shows it beside the cycle counts): the level each slot plays, and a move
  // seen a stem at a time: slots on two levels on the way, one crossfading, all on the level at the end
  { const L = new LV.Live(mod, wimg.slice(0)), seen = new Set(); let mixed = 0, to = 0, st = null;
    assert.equal(L.begin(0), 0);
    for (let b = 0; b < 700; b++) {
      for (const [bb, t, k, v] of evs) if (bb === b) { if (t === 1) L.key(k, v); else L.fader(k, v); }
      L.step(); st = L.stat(); seen.add(st.wash.join(" ")); mixed += new Set(st.wash).size > 1; to += st.washTo.filter((v) => v >= 0).length === 1;
    }
    assert.deepEqual([st.wash, st.washTo, seen.has("0 0 0 0"), seen.size], [[1, 1, 1, 1], [-1, -1, -1, -1], true, 5], `the levels the slots play: ${[...seen].join(" | ")}`);
    assert.ok(mixed > 20 && to > 20, `the move a stem at a time: ${mixed} blocks on two levels, ${to} with one stem crossfading`); }
  // the wash's layer as the set has it (a set record's first block): the devices' sound, and color and space on the wash only
  { const timg = previewSong({ dry: true, wash: "tone" }), ev2 = [[100, 1, 9, 1], [110, 2, 1, 0], [120, 2, 1, 1023], [300, 2, 2, 0], [310, 2, 2, 1023]];
    const run = (wash) => { const l = new LV.Live(mod, timg.slice(0)); l.wash = wash ? SETM.setRecord({ settings: { wash } }).slice(0, 512) : null; return liveRun(l, ev2, 700); };
    const diff = (a, b, x, y) => { let s = 0; for (let i = x * 192; i < y * 192; i++) s += (a[i] - b[i]) ** 2; return Math.sqrt(s / ((y - x) * 192)); };
    const def = run(null), same = run({}), grp = run({ on: "group" });
    const sc = run({ devices: { ring: [128, 150, 128, 180, 80, 0, 128], color: [255, 0, 255, 60, 0], space: [150, 128, 128, 128, 160] } });
    eqBytes(new Uint8Array(def.buffer), new Uint8Array(same.buffer), "a set with no wash settings: the device's own");
    assert.ok(rms(def, 500, 700) > 500 && diff(def, grp, 0, 290) === 0 && diff(def, grp, 500, 700) > 100, `color on the wash only is another sound once color is up: ${diff(def, grp, 500, 700)}`);
    assert.ok(diff(def, sc, 0, 290) === 0 && diff(def, sc, 500, 700) > 100, `the set's color is the one played: ${diff(def, sc, 500, 700)}`); }
  const lo = new LV.Live(mod, previewSong({ lofi: 1 }));
  liveRun(lo, [], 50);
  assert.equal(lo.stat().hs, 1, "a lo-fi song: the 24 kHz mix");
  // a start inside a dry song: the same samples the whole run has there (whole stem blocks)
  const dry = previewSong({ dry: true }), at = 100 * 505, full = liveRun(new LV.Live(mod, dry.slice(0)), [], 1200), mid = liveRun(new LV.Live(mod, dry.slice(0)), [], 400, at);
  let worst = 0;
  for (let i = 2 * 2000; i < mid.length; i++) worst = Math.max(worst, Math.abs(mid[i] - full[2 * at + i]));
  assert.ok(worst <= 2, `a start at ${at}: off by ${worst}`);
});

test("p: a song begun again takes its speed step and its cuts with it: begin(at, a stat()) puts them on the engine before play; a step the keys cannot reach is left at x 1, as on the device", () => {
  const F = 48000 * 6, img = G.packSong([stem(F, 1), stem(F, 2)], { bpm: 120, tflags: G.T_GRID, speeds: [-1] }), t = G.parseBakeTable(img);
  const begun = (keep, pads = "hot cues") => {
    const reads = [], card = { length: img.length, subarray: (a, b) => { reads.push(a / 512); return img.subarray(a, b); }, set: () => {} };
    const L = new LV.Live(WASM(), card); L.set = SETM.setRecord({ settings: { pads } }).slice(0, 512);
    assert.equal(L.begin(48000, keep), 0);
    reads.length = 0; for (let b = 0; b < 300; b++) L.step();
    const s = L.stat();
    return { speed: s.speed, cut: s.cut, atStep: reads.filter((a) => t.speeds.some((x) => a >= x.start && a < x.start + x.len)).length, reads: reads.length };
  };
  const plain = begun(null);
  assert.deepEqual([plain.speed, plain.cut, plain.atStep], [0, 0, 0], "begun plain: x 1, nothing cut");
  const kept = begun({ speed: -1, cut: 2 });
  assert.deepEqual([kept.speed, kept.cut], [-1, 2], "the step and the cut of before");
  assert.ok(kept.reads > 0 && kept.atStep === kept.reads, `every block read is the step's own: ${kept.atStep} of ${kept.reads}`);
  // what the engine itself was at is what a begin can carry: its own report, read back
  { const L = new LV.Live(WASM(), img); L.set = SETM.setRecord({ settings: { pads: "hot cues" } }).slice(0, 512); L.begin(0);
    for (let b = 0; b < 200; b++) L.step();
    L.key(LV.K.fn, 1); L.step(); L.key(LV.K.rwd, 1); L.key(LV.K.rwd, 0); L.step(); L.key(LV.K.fn, 0); L.key(0, 1); L.step(); L.key(0, 0);
    for (let b = 0; b < 1500; b++) L.step();
    const s = L.stat(); assert.deepEqual([s.speed, s.cut], [-1, 1], "the report of a song stepped and cut by its keys");
    assert.equal(L.begin(s.pos, s), 0); for (let b = 0; b < 100; b++) L.step();
    const again = L.stat(); assert.deepEqual([again.speed, again.cut], [-1, 1], "begun again where it was: as it was"); }
  // a key pressed before the song's first block (the begin's own Play still down) counts all the same: function, then the rocker's tap
  { const L = new LV.Live(WASM(), img); L.set = SETM.setRecord({ settings: { pads: "hot cues" } }).slice(0, 512); L.begin(0);
    L.key(LV.K.fn, 1); for (let b = 0; b < 50; b++) L.step();
    L.key(LV.K.rwd, 1); L.key(LV.K.rwd, 0); for (let b = 0; b < 50; b++) L.step();
    L.key(LV.K.fn, 0); for (let b = 0; b < 50; b++) L.step();
    assert.equal(L.stat().speed, -1, "function down before the first block, then rwd tapped: the step down"); }
  // begun at a place inside the song, the step's tracks are read at that place: carried, and tapped by hand after the begin
  // (a stem's block is 505 frames; the start is moved on by whole dozens of blocks, 4/3 as many in a track at x 0.75; from there the
  // report's place counts the track's own frames; the engine reads up to 24 blocks ahead of where it plays)
  for (const hand of [false, true]) for (const at of [48000, 100000, 150000]) {
    const reads = [], card = { length: img.length, subarray: (a, b) => { reads.push(a / 512); return img.subarray(a, b); }, set: () => {} };
    const L = new LV.Live(WASM(), card); L.set = SETM.setRecord({ settings: { pads: "hot cues" } }).slice(0, 512);
    assert.equal(L.begin(at, hand ? null : { speed: -1, cut: 0 }), 0);
    if (hand) { for (let b = 0; b < 100; b++) L.step(); L.key(LV.K.fn, 1); L.step(); L.key(LV.K.rwd, 1); L.key(LV.K.rwd, 0); L.step(); L.key(LV.K.fn, 0); }
    for (let b = 0; b < 700; b++) L.step();
    reads.length = 0; for (let b = 0; b < 100; b++) L.step();
    const s = L.stat(), k = Math.floor(at / 505 / 12) * 12, blk = Math.floor(s.pos / 505 - k + k * 4 / 3), what = `begun at ${at}, the step ${hand ? "tapped" : "carried"}`;
    assert.equal(s.speed, -1, what);
    assert.equal(s.forced, 0, `${what}: no step landed on a stem not read ahead`);
    assert.ok(reads.length > 0, what);
    for (const a of reads) { const x = t.speeds.find((x) => a >= x.start && a < x.start + x.len);
      assert.ok(x && a - x.start >= blk - 16 && a - x.start <= blk + 24, `${what}: block ${a} read with the song at stem block ${blk} of the step's tracks (${x ? `stem ${x.stem} block ${a - x.start}` : "not in a step's track"})`); }
  }
  // a chord set: the rocker is the chords', no key steps the speed there (the engine could not have been at one); the cuts are kept
  assert.deepEqual((({ speed, cut }) => [speed, cut])(begun({ speed: -1, cut: 1 }, "chords")), [0, 1], "a chord set");
});

test("p: the preview's refusal read-out: stat().nack names the rule, with the cycles asked when the cap refused", () => {
  const h = fs.readFileSync(new URL("../../../apps/sp-1ll/engine/engine.h", import.meta.url), "utf8");
  const names = /enum \{ ENG_NK_NONE,([\s\S]*?)ENG_NK_N \}/.exec(h)[1].match(/ENG_NK_[A-Z]+/g);
  assert.equal(LV.NACK_WHY.length, names.length + 1, `a text for each of the engine's rules: ${names.join(" ")}`);
  const D = new LV.Live(WASM(), previewSong({ dry: true }));
  assert.equal(D.begin(0), 0);
  const run = (L, n) => { for (let b = 0; b < n; b++) L.step(); return L.stat(); };
  assert.deepEqual(run(D, 100).nack, { why: 0, wash: 0, line: 0, ask: 0 }, "a dry song: nothing refused");
  D.key(LV.K.rwd, 1); run(D, 5); D.key(LV.K.rwd, 0); // a cue tap with no set list
  let s = run(D, 20);
  assert.deepEqual([s.nack.why, s.nack.ask, s.nack.line > 0, LV.nackText(s.nack, s.cap, s.model)], [names.indexOf("ENG_NK_EMPTY") + 1, 0, true, "nothing there"]);
  assert.equal(LV.nackText({ why: 3, wash: 2, line: 1, ask: 0 }, 1133, 900), "no free voice (a wash move on its way)");
  // a song whose chains do not all fit is refused at the load: the read-out says so from the first stat
  const C = new LV.Live(WASM(), previewSong());
  assert.equal(C.begin(0), 0);
  s = run(C, 100);
  assert.ok(s.nacks > 0 && s.nack.why === 1 && s.nack.ask > s.cap, `the chains' load: ${JSON.stringify(s.nack)}`);
  C.key(LV.K.fn, 1); run(C, 5); C.key(LV.K.t1, 1); // a chord (the pad) on top of it: the cap again, with its numbers
  const at = s.nack.line;
  s = run(C, 40);
  assert.deepEqual([s.nack.why, s.nack.line !== at], [names.indexOf("ENG_NK_CPU") + 1, true]);
  assert.ok(s.nack.ask > s.cap && s.model <= s.cap && s.nack.ask > s.model, `asked ${s.nack.ask}, cap ${s.cap}, playing ${s.model}`);
  assert.equal(LV.nackText(s.nack, s.cap, s.model), `over the cpu budget: ${s.nack.ask} of ${s.cap} asked, ${s.model} playing`);
});

test("p: the worklet (preview-worklet.js) plays the live API's samples exactly at 48 kHz, resampled at 44.1 kHz; stop is silence", async () => {
  const sent = [];
  let Proc = null;
  globalThis.AudioWorkletProcessor = class { constructor() { this.port = { postMessage: (m) => sent.push(m) }; } };
  globalThis.registerProcessor = (_, c) => { Proc = c; };
  globalThis.sampleRate = 48000;
  await import("../sp-1ll/preview-worklet.js");
  const img = previewSong(), wasm = fs.readFileSync(new URL("../sp-1ll/render.wasm", import.meta.url));
  const run = (rate, quanta, msgs = {}) => {
    globalThis.sampleRate = rate;
    const p = new Proc(), out = [];
    p.port.onmessage({ data: { op: "load", wasm, image: img.slice(0), at: 0, frames: 6 * 48000 } });
    for (let q = 0; q < quanta; q++) {
      if (msgs[q]) p.port.onmessage({ data: msgs[q] });
      const o = [[new Float32Array(128), new Float32Array(128)]];
      p.process([], o);
      out.push(o[0]);
    }
    return out;
  };
  const q = run(48000, 300, { 100: { op: "fader", n: 0, v: 200 } }), ref = liveRun(new LV.Live(WASM(), img.slice(0)), [], 300 * 128 / 96 + 2);
  // the fader message lands before the block that fills quantum 100's first missing frame: compare up to there exactly
  for (let f = 0; f < 100 * 128; f++) {
    const qf = q[f >> 7], i = f & 127;
    assert.equal(qf[0][i], ref[2 * f] / 32768, `frame ${f} l`); assert.equal(qf[1][i], ref[2 * f + 1] / 32768, `frame ${f} r`);
  }
  assert.ok(sent.some((m) => m.stat && m.stat.playing && m.peak), "reports flow");
  const r = run(44100, 200);
  assert.ok(r.every(([l, rr]) => l.every(Number.isFinite) && rr.every(Number.isFinite)) && r.some(([l]) => l.some((v) => v !== 0)), "44.1 kHz: sound, no NaN");
  const s = run(48000, 20, { 10: { op: "stop" } });
  assert.ok(s.slice(10).every(([l, rr]) => l.every((v) => v === 0) && rr.every((v) => v === 0)), "stopped: silence");
  delete globalThis.AudioWorkletProcessor; delete globalThis.registerProcessor; delete globalThis.sampleRate;
});

// ---- (s) the summary: the signal chain in words, the processor check ---------------------------------------------
const sumLane = () => ({ src: "off", rate: 2, triplet: false, depth: 8, bind: "vol", slot: 0, node: 0, param: 0, points: [0, 85, 170, 255], morph: 255 });
const sumSet = (settings = {}) => ({ settings, lanes: [0, 1, 2, 3].map(sumLane) });
function sumSong({ lofi = 0, on = [], wash = null } = {}) { // 4 stems as page.mjs packOptions has them; on: a stem's nodes on at the start
  const chain = (types = []) => { const c = C.fromRecord(new Uint8Array(48)); types.forEach((t, k) => { c.nodes[k] = C.node(t, true); }); return types.length ? G.chainRecord(c) : new Uint8Array(48); };
  return { files: ["Kit.wav", "b.wav", "o.wav", "v.wav"], bpm: 120, wash,
    opts: { bpm: 120, downbeat: 0, beats_per_bar: 4, tflags: G.T_GRID, roles: [0, 1, 2, 3], names: G.ROLES, trims: [0, 8, 0, 0], chains: [0, 1, 2, 3].map((i) => chain(on[i])),
      macros: [null, null, null, null], bake: [0, 0, 0, 0], lofi, bits: 16, mono: 0, pan: [0, -0.5, 0, 0] } };
}

test("s: the summary's cards: a fader's source, chain, pan, send and keys; function + fader / track by the set's mode; the wash and what its devices are on; the master down to the volume keys", () => {
  const song = sumSong({ lofi: 1, on: [["filter", "color"]], wash: { group: 3, amt: [128, 255, 0, 0], levels: 4 } });
  const row = (cards, n, k) => cards[n].rows.find((r) => r[0] === k)?.[1];
  const chords = SM.describe(song, sumSet()), gran = SM.describe(song, sumSet({ pads: "granular", wash: { on: "group" } }));
  assert.deepEqual(chords.map((c) => c.title), ["fader 1: drums", "fader 2: bass", "fader 3: other", "fader 4: vocals", "wash", "master"]);
  assert.equal(row(chords, 0, "source"), "Kit.wav (drums), 24 khz");
  assert.equal(row(chords, 1, "source"), "b.wav (bass), 24 khz, trim +2 db");
  assert.equal(row(chords, 0, "chain"), "filter (on) > tape color (on) > echo-verb");
  assert.match(row(chords, 1, "chain"), /^filter > tape color > echo-verb, all off/);
  assert.deepEqual([row(chords, 0, "pan"), row(chords, 1, "pan")], ["center", "50 % left"]);
  assert.match(row(chords, 2, "send"), /^to the echo-verb's bus, function \+ fader 3: up to \d+ %$/, "the other stem's default macro sends");
  assert.equal(row(chords, 0, "send"), "none");
  // the pad mode: chords and the stems' macros, against the wash's layer of a granular set
  assert.match(row(chords, 0, "function + fader"), /^macro default \(drums\): .*beat repeat/);
  assert.deepEqual([0, 1, 2, 3].map((i) => row(chords, i, "function + track")), [1, 4, 5, 6].map((d) => `chord ${d} of the song's key`));
  assert.equal(row(SM.describe(song, sumSet({ pads: "loop rolls" })), 3, "function + track"), "a roll of 1/32 while held");
  assert.match(row(gran, 1, "function + fader"), /^the wash's level/);
  assert.match(row(gran, 3, "function + track"), /^ring: its other scene/);
  assert.match(row(SM.describe(sumSong(), sumSet({ pads: "granular" })), 1, "function + fader"), /^granulate \(default\): mix, size/, "no bakes: the live grains' map");
  // the wash: where it sits, each stem's amount, what the devices are on (set byte 500), and a set that does not play it
  assert.equal(row(gran, 4, "baked"), "4 levels of each washed stem: drums 50 %, bass 100 %");
  assert.match(row(gran, 0, "wash"), /^its bake plays here in the stem's place \(50 %/);
  assert.equal(row(gran, 2, "wash"), undefined, "a stem that is not in the wash");
  assert.equal(row(gran, 4, "color, space"), "on the wash only");
  assert.equal(row(SM.describe(song, sumSet({ pads: "granular" })), 4, "color, space"), "on the whole mix");
  assert.match(row(chords, 4, "played"), /^not played: this set's function \+ track mode is chords/);
  assert.match(row(gran, 5, "wash devices"), /^none here/);
  assert.match(row(gran, 5, "tape bed"), /^on /);
  assert.ok(/brake style says \(tape, crush or wash\)/.test(JSON.stringify(gran)) && !/tuning record/.test(JSON.stringify(gran)), "the brake's row names the setting as the page does (device tuning, brake style)");
  assert.match(row(gran, 5, "volume keys"), /the master volume, 16 steps, on the whole mix after all of the above/);
  assert.match(row(chords, 5, "brake"), /^off/);
  // a chord set has no brake whatever the setting says (function + rocker is the chords'): the card and the moves asked
  const braked = sumSet({ fn_brake: "brake" }), has = (set) => SM.moves(song, set).some((m) => /the brake/.test(m.label));
  assert.equal(row(SM.describe(song, braked), 5, "brake"), "off in a chord set: function + rocker is the chords'");
  assert.match(row(SM.describe(song, sumSet({ pads: "loop rolls", fn_brake: "brake" })), 5, "brake"), /^function \+ rwd held/);
  assert.deepEqual([has(braked), has(sumSet({ pads: "loop rolls", fn_brake: "brake" })), has(sumSet({ pads: "loop rolls" })), has(sumSet({ pads: "granular" }))], [false, true, false, true]);
});

// Every control a player has, by the test's own hand: a Track held with either side of the rocker; under Function each
// fader, each Track key held, the rocker's sides tapped and held; Play and the rocker alone, tapped and held.
function sumControls() {
  const K = LV.K, out = [], tap = (k) => [[0, 1, k, 1], [6, 1, k, 0]];
  for (const r of ["rwd", "fwd"]) for (let n = 0; n < 4; n++) out.push({ id: `t${n + 1}+${r}`, ev: [[0, 1, n, 1], [4, 1, K[r], 1], [8, 1, K[r], 0], [12, 1, n, 0]] });
  for (let n = 0; n < 4; n++) out.push({ id: `fn+f${n + 1}`, fn: true, ev: [[0, 2, n, 0], [4, 2, n, 600], [8, 2, n, 1023]] }, { id: `fn+t${n + 1}`, fn: true, ev: [[0, 1, n, 1]] });
  for (const r of ["rwd", "fwd"]) out.push({ id: `fn+${r} tap`, fn: true, ev: tap(K[r]) }, { id: `fn+${r} held`, fn: true, ev: [[0, 1, K[r], 1]] });
  for (const k of ["play", "rwd", "fwd"]) out.push({ id: `${k} tap`, ev: tap(K[k]) }, { id: `${k} held`, ev: [[0, 1, K[k], 1]] });
  return out;
}

test("s: the processor check asks every control of the set's mode: each key and fader of each mode alone on the engine at the device's cap, and none it refuses for its cost (the cap, the read rate, a voice) is missing from the check's list", async () => {
  const mod = WASM(), COST = [1, 2, 3]; // engine.h ENG_NK_CPU, _READ, _VOICE
  const refusedFor = (song, set, c) => { // the rules one control alone met, over 4 s
    const l = new LV.Live(mod, SM.probe(song, 400000)); l.set = SETM.setRecord(set).slice(0, 512);
    assert.equal(l.begin(0), 0);
    const ev = [...(c.fn ? [[30, 1, LV.K.fn, 1]] : []), ...c.ev.map(([t, ...e]) => [t + 40, ...e])], whys = new Set();
    for (let b = 0, n = 0; b < 400; b++) {
      for (const e of ev) if (e[0] === b) { if (e[1] === 1) l.key(e[2], e[3]); else l.fader(e[2], e[3]); }
      l.step();
      const s = l.stat();
      if (s.nacks > n) { n = s.nacks; whys.add(s.nack.why); }
    }
    return [...whys];
  };
  const washSong = sumSong({ wash: { group: 15, amt: null, levels: 4 } });
  const cases = [["chords", sumSong(), {}], ["chords, the brake set", sumSong(), { fn_brake: "brake" }], ["hot cues", sumSong(), { pads: "hot cues", fn_brake: "brake" }],
    ["loop rolls", sumSong(), { pads: "loop rolls", fn_brake: "brake" }], ["punch pads", sumSong(), { pads: "punch pads", fn_brake: "brake" }], ["punch pads, 24 khz", sumSong({ lofi: 1 }), { pads: "punch pads" }],
    ["granular", sumSong(), { pads: "granular" }], ["granular, a baked wash", washSong, { pads: "granular" }]];
  const listedIn = {};
  for (const [name, song, settings] of cases) {
    const set = sumSet(settings), r = await SM.check(mod, song, set), list = SM.moves(song, set);
    const listed = new Set(r.refused.filter((x) => x.labels.length === 1).flatMap((x) => list.find((m) => m.label === x.labels[0]).ids));
    const missing = sumControls().filter((c) => refusedFor(song, set, c).some((w) => COST.includes(w)) && !listed.has(c.id)).map((c) => c.id);
    assert.deepEqual(missing, [], `${name}: refused on the device, not in the check's list`);
    listedIn[name] = listed;
  }
  // the ones a check with a list by hand left out: the punch pads at 48 kHz, the speed's step down
  for (const id of ["fn+t1", "fn+t2", "fn+t3", "fn+t4", "fn+rwd tap", "fn+fwd tap"]) assert.ok(listedIn["punch pads"].has(id), `punch pads: ${id}`);
  for (const name of ["hot cues", "loop rolls", "granular"]) assert.ok(listedIn[name].has("fn+rwd tap"), `${name}: the step down`);
  assert.equal(listedIn["punch pads, 24 khz"].size, 0, "at 24 khz every pad and step is admitted");
});

test("s: the processor check: what it lists the engine at the device's cap refuses (a nack), the change it names admits it there, what it does not list is admitted; a wash's level move with 2 and 4 washed stems; the preview keeps the device's cap", async () => {
  const mod = WASM(), F = 400000, CAP = Math.floor(1333 * 85 / 100);
  // the engine at the device's cap (no pct), by the test's own hand
  const onDevice = (song, set, list, change) => { const l = new LV.Live(mod, SM.probe(song, F, change)); l.set = SETM.setRecord(set).slice(0, 512); return SM.ask(l, list); };
  const single = (r, re) => r.refused.find((x) => x.labels.length === 1 && re.test(x.labels[0]));
  // a 48 kHz song in a chord set: each macro is refused, a chord alone is not
  const song = sumSong(), set = sumSet(), r = await SM.check(mod, song, set), list = SM.moves(song, set), move = (re) => list.find((m) => re.test(m.label));
  assert.equal(r.cap, CAP);
  assert.equal(r.rest, onDevice(song, set, []).peak, "at rest: what the engine at its cap reads");
  const drums = single(r, /fader 1: the drums macro/), bass = single(r, /fader 2: the bass macro/);
  assert.ok(drums && drums.reads > CAP && r.all >= drums.reads, `the drums' macro: ${JSON.stringify(drums)}, everything ${r.all}`);
  { const d = onDevice(song, set, [move(/fader 1/)]); assert.ok(d.nacks > 0 && d.peak <= CAP, `the device refuses it: ${JSON.stringify(d)}`); }
  // the bass macro: admitted with every stem at 24 kHz, at the number the check gave
  assert.deepEqual([bass.fix.label, bass.fix.fits], ["every stem stored at 24 khz", true]);
  assert.deepEqual(onDevice(song, set, [move(/fader 2/)], { lofi: true }), { peak: bass.fix.reads, nacks: 0 });
  // the drums' macro: admitted at 24 kHz too (its beat repeat is asked for at what it costs in a 24 kHz mix), at the number the check gave
  assert.deepEqual([drums.fix.label, drums.fix.fits], ["every stem stored at 24 khz", true]);
  assert.ok(drums.fix.reads < CAP, JSON.stringify(drums.fix));
  assert.deepEqual(onDevice(song, set, [move(/fader 1/)], { lofi: true }), { peak: drums.fix.reads, nacks: 0 });
  assert.ok(r.refused.some((x) => x.labels.length === 2), "pairs of controls that are each admitted alone");
  { const d = onDevice(song, set, [move(/a chord/)]); assert.ok(!single(r, /a chord/) && d.nacks === 0, `a chord alone is not listed and not refused: ${JSON.stringify(d)}`); }
  // a chain that does not fit at rest: said first and alone, with the node to turn off
  const heavy = await SM.check(mod, sumSong({ on: [["filter", "color"], ["space"]] }), sumSet({ pads: "granular" }));
  assert.ok(heavy.rest > CAP && heavy.refused.length === 1 && /^at rest/.test(heavy.refused[0].labels[0]) && heavy.refused[0].fix.fits, JSON.stringify(heavy));
  // a 48 kHz song with a baked wash in a granular set: the level move is admitted with 2 washed stems and with 4, and reads over the rest while it
  // lasts (the two peak the same: one stem crossfades at a time)
  const washOf = (group) => sumSong({ wash: { group, amt: null, levels: 4 } }), gs = sumSet({ pads: "granular" });
  const level = (group) => onDevice(washOf(group), gs, [SM.moves(washOf(group), gs).find((m) => /the wash's level/.test(m.label))]);
  const w4 = await SM.check(mod, washOf(15), gs), l4 = level(15), l2 = level(3);
  assert.ok(l4.peak >= l2.peak && l2.peak > w4.rest && l4.peak <= CAP && !l4.nacks && !l2.nacks, `the level move: ${JSON.stringify([l2, l4])}, rest ${w4.rest}`);
  assert.ok(!single(w4, /the wash's level/));
  // the lifted cap stays in the check: the preview's engine (a Live with no set) runs at the device's cap and refuses there
  const pv = new LV.Live(mod, previewSong({ dry: true }));
  assert.equal(pv.begin(0), 0);
  assert.equal(pv.stat().cap, CAP);
  pv.wash = SETM.setRecord({ settings: { wash: {} } }).slice(0, 512);
  { const d = SM.ask(pv, [move(/fader 1/)]); assert.ok(d.nacks > 0 && d.peak <= CAP && pv.stat().cap === CAP, `the preview, the set's wash layer passed as the page does, refuses the drums' macro: ${JSON.stringify(d)}`); }
  const worklet = fs.readFileSync(new URL("../sp-1ll/preview-worklet.js", import.meta.url), "utf8");
  assert.ok(!/\.pct\b|sp1ll_live_set/.test(worklet), "the preview's worklet never lifts the cap");
  // the set's settings passed as the page does (no pct): the device's cap still, and function + track is the set's mode, not a chord
  const chord = (settings) => { const l = new LV.Live(mod, previewSong({ dry: true })); if (settings) l.set = SETM.setRecord({ settings }).slice(0, 512);
    assert.equal(l.begin(0), 0); for (let k = 0; k < 100; k++) l.step(); const rest = l.stat().model;
    l.key(LV.K.fn, 1); l.step(); l.key(LV.K.t1, 1); let peak = 0; for (let k = 0; k < 60; k++) { l.step(); peak = Math.max(peak, l.stat().model); }
    return { cap: l.stat().cap, up: peak > rest, why: l.stat().nack.why }; };
  assert.deepEqual(chord(null), { cap: CAP, up: true, why: 0 }, "no set: a chord");
  assert.deepEqual(chord({ pads: "hot cues" }), { cap: CAP, up: false, why: 9 }, "a hot cue set: its cue (none stored: nothing there), no chord");
});

// ==== set tempo (settempo.mjs): ratios, split the difference, the key check, the baked shift, the drum anchors ====
{
  const ST = await import("../sp-1ll/settempo.mjs");
  const zeroCrossHz = (y) => { // over the steady middle
    const lo = Math.round(y.length * 0.25), hi = Math.round(y.length * 0.75);
    let zc = 0;
    for (let i = lo + 1; i < hi; i++) if (y[i - 1] < 0 && y[i] >= 0) zc++;
    return zc / ((hi - lo) / SR);
  };
  const cents = (f, ref) => 1200 * Math.log2(f / ref);
  /** A low hit: 55 Hz, a 1 ms attack, a 60 ms decay (almost nothing in its first difference). */
  const kick = (x, at) => { for (let i = 0; i < 6000; i++) x[at + i] += 0.8 * Math.min(1, i / 48) * Math.exp(-i / 2880) * Math.sin(2 * Math.PI * 55 * i / SR); };
  /** A bright, quiet hit: 8 ms of noise. */
  const hat = (x, at, r) => { for (let i = 0; i < 384; i++) x[at + i] += 0.05 * Math.exp(-i / 96) * ((r() & 0xffff) / 32768 - 1); };
  /** The frame where y is the copy of x around t (+-range), and what is left of it there (dB under the hit). */
  function copyOf(x, t, y, near, range) {
    let best = Infinity, at = 0, ref = 1e-12;
    for (let i = -240; i < 480; i++) ref += x[t + i] * x[t + i];
    for (let d = -range; d <= range; d++) {
      let e = 0;
      for (let i = -240; i < 480; i++) { const v = (y[near + d + i] || 0) - x[t + i]; e += v * v; }
      if (e < best) { best = e; at = near + d; }
    }
    return { at, left: 10 * Math.log10(best / ref + 1e-20) };
  }

  test("set tempo: a song's ratios and their stretch, auto, split the difference", () => {
    const c = ST.candidates(126, 120);
    assert.deepEqual(c.map((x) => x.name), ["1:1", "2:1", "1:2", "3:2", "2:3", "4:3", "3:4"]);
    assert.ok(Math.abs(c[0].pct - (120 / 126 - 1) * 100) < 1e-9 && Math.abs(c[3].pct - (180 / 126 - 1) * 100) < 1e-9);
    assert.equal(ST.autoRatio(126, 120), 1); assert.equal(ST.autoRatio(174, 85), 2); assert.equal(ST.autoRatio(63, 120), 0.5);
    assert.equal(ST.autoRatio(180, 120), 2, "3:2 is never picked by auto"); assert.equal(ST.ratioOf(180, 120, 1.5), 1.5);
    assert.equal(ST.ratioOf(126, 120, 7), 1, "a choice that is no ratio: auto");
    assert.equal(ST.fmtPct(-4.76), "−4.8 %"); assert.equal(ST.fmtPct(3), "+3.0 %");
    // two songs: the geometric middle, the same stretch either way
    const two = ST.splitTempo([{ bpm: 100 }, { bpm: 110 }]);
    assert.ok(Math.abs(two - Math.sqrt(100 * 110)) < 0.01, `100, 110 -> ${two}`);
    // a song at double time counts 2:1 and does not pull the set tempo up; one fixed at 3:2 counts at 3:2
    const dbl = ST.splitTempo([{ bpm: 86 }, { bpm: 90 }, { bpm: 174 }]);
    assert.ok(dbl > 86 && dbl < 90, `86, 90, 174 -> ${dbl}`);
    const worst = (set, songs) => Math.max(...songs.map((s) => Math.abs(ST.stretchPct(s.bpm, set, ST.ratioOf(s.bpm, set, s.ratio)))));
    const songs = [{ bpm: 120 }, { bpm: 128 }, { bpm: 186, ratio: 1.5 }], set = ST.splitTempo(songs);
    for (const other of [118, 120, 122, 124, 126, 128]) assert.ok(worst(set, songs) <= worst(other, songs) + 1e-6, `${set} against ${other}`);
    assert.ok(worst(set, songs) < 3.3, `${set}: ${worst(set, songs)} %`);
    assert.equal(ST.splitTempo([]), 0); assert.equal(ST.splitTempo([{ bpm: 0 }]), 0);
    assert.equal(ST.splitTempo([{ bpm: 123.45 }]), 123.45);
    // a ratio by hand is in force over the whole scan: the tempo is found where that ratio puts it, not near the songs' own
    assert.equal(ST.splitTempo([{ bpm: 120, ratio: 1.5 }]), 80);
    const half = ST.splitTempo([{ bpm: 120, ratio: 2 }, { bpm: 124, ratio: 2 }]);
    assert.ok(Math.abs(half - 60.99) < 0.02 && Math.abs(ST.stretchPct(124, half, 2)) < 1.7, `${half}`);
    const mixed = [{ bpm: 148.03 }, { bpm: 100.44, ratio: 4 / 3 }, { bpm: 119.68, ratio: 1.5 }], at = ST.splitTempo(mixed);
    assert.ok(Math.max(...mixed.map((x) => Math.abs(ST.stretchPct(x.bpm, at, ST.ratioOf(x.bpm, at, x.ratio))))) < 3.9, `${at}`);
  });

  test("set tempo: the key check (same, relative, a fifth) and the smallest shift that fits", () => {
    const k = G.keyByte;
    for (const [a, b] of [["am", "am"], ["am", "c"], ["c", "am"], ["am", "em"], ["am", "dm"], ["c", "g"], ["c", "f"], ["f#m", "a"]]) assert.ok(ST.compatible(k(a), k(b)), `${a} ${b}`);
    for (const [a, b] of [["am", "bm"], ["am", "a"], ["c", "d"], ["am", "g"], ["c", "em"], ["am", "f#m"]]) assert.ok(!ST.compatible(k(a), k(b)), `${a} ${b}`);
    assert.equal(ST.transpose(k("am"), 3), k("cm")); assert.equal(ST.transpose(k("c"), -1), k("b")); assert.equal(ST.transpose(k("bm"), 13), k("cm"));
    assert.equal(ST.keyShift(k("am"), [k("am")]), 0);
    assert.equal(ST.keyShift(k("am"), [k("f#m")]), 2, "a minor into f# minor: b minor, a fifth below it");
    assert.equal(ST.keyShift(k("am"), [k("g#m")]), -1); assert.equal(ST.keyShift(k("c"), [k("bm")]), 2, "d major, b minor's relative");
    assert.equal(ST.keyShift(k("am"), [k("am"), k("d#m")]), null, "a tritone apart: nothing fits both");
    for (let a = 0; a < 12; a++) for (let b = 0; b < 12; b++) for (const m of [0, 0x80]) for (const n of [0, 0x80]) {
      const s = ST.keyShift(a | m, [b | n]);
      assert.ok(s !== null && Math.abs(s) <= 6 && ST.compatible(b | n, ST.transpose(a | m, s)));
    }
    // a note track moves with the shift; no note stays no note, the confidence stays
    assert.deepEqual([...ST.transposeNotes(Uint8Array.from([G.noteEntry(11, 7), G.noteEntry(null), G.noteEntry(0, 3)]), 2)], [G.noteEntry(1, 7), G.NOTES_NONE, G.noteEntry(2, 3)]);
    assert.equal(ST.transposeNotes(null, 2), null);
    assert.deepEqual([...ST.transposeNotes(Uint8Array.of(0x80 | G.noteEntry(11, 5)), 1)], [0x80 | G.noteEntry(0, 5)], "bit 7 (0 today) is carried, not dropped");
  });

  test("set tempo: the bake: stretch and shift together, the length exact, the pitch where asked", () => {
    const x = new Float32Array(SR * 4).map((_, i) => 0.5 * Math.sin(2 * Math.PI * 440 * i / SR));
    for (const [alpha, semis] of [[0.94, 2], [1.06, -3], [1, 1], [0.9, 0]]) {
      const [y] = ST.bake(Z.stretch, [x], alpha, semis, "pv");
      assert.equal(y.length, Math.round(x.length * alpha), `${alpha} ${semis}: length`);
      const off = cents(zeroCrossHz(y), 440 * 2 ** (semis / 12));
      assert.ok(Math.abs(off) < 5, `${alpha} ${semis}: ${off.toFixed(2)} cents off`);
      let rms = 0;
      for (let i = SR; i < 2 * SR; i++) rms += y[i] * y[i];
      assert.ok(Math.abs(20 * Math.log10(Math.sqrt(rms / SR) / (0.5 / Math.SQRT2))) < 0.5, `${alpha} ${semis}: level`);
    }
    assert.ok(ST.inRange(0.94, 2) && !ST.inRange(0.52, -2) && !ST.inRange(1.9, 2));
    // a tone above the new Nyquist is cut by a downward read, not folded
    const hi = new Float32Array(SR).map((_, i) => 0.5 * Math.sin(2 * Math.PI * 21000 * i / SR)), y = ST.resample(hi, 2 ** (4 / 12), 36000);
    assert.ok(Math.max(...y.subarray(1000, 35000).map(Math.abs)) < 0.01, "21 kHz read 4 semitones up");
  });

  test("set tempo: the detected grid is fitted to the whole song: the tempo to a part in 10000, the last beat on the grid, the beat on the kick", () => {
    for (const bpm of [100, 119.998, 87.3]) { // (a tempo from the spacing of a few beats read 100.44, 119.68, 87.21 here: the last beat 280, 14, 195 ms off)
      const n = SR * 200, x = new Float32Array(n), P = 60 / bpm * SR, r = rnd(5);
      for (let k = 0; k * P / 2 < n - SR; k++) { // eighths: a kick on the beat, a hat between (the stronger onset)
        const at0 = Math.round(SR / 2 + k * P / 2);
        if (k % 2) hat(x, at0, r); else kick(x, at0);
      }
      for (let i = 0; i < n; i++) x[i] *= 4; // (the hat's level: 0.2)
      const d = D.detect(x.slice(), x, 4), beat = 60 / d.bpm * SR, last = SR / 2 + Math.floor((n - 2 * SR) / P) * P;
      const off = (t) => { const v = ((t - d.downbeat) % beat + beat) % beat; return (v > beat / 2 ? v - beat : v) / 48; };
      assert.ok(Math.abs(d.bpm / bpm - 1) < 1e-4, `${bpm} read as ${d.bpm}`);
      assert.ok(Math.abs(off(SR / 2)) < 12 && Math.abs(off(last)) < 12, `${bpm}: the first kick ${off(SR / 2).toFixed(1)} ms off the grid, the last ${off(last).toFixed(1)}`);
    }
  });

  test("set tempo: a pre-stretched song's header keeps the ratio it was counted at (tempo flags bits 5-7): its own tempo is read back", () => {
    assert.deepEqual(ST.RATIOS.map(([r]) => ST.ratioFlags(r) >> 5), [0, 1, 2, 3, 4, 5, 6], "CONTRACTS' table: 1:1, 2:1, 1:2, 3:2, 2:3, 4:3, 3:4");
    for (const [ratio] of ST.RATIOS) {
      const tflags = G.T_GRID | G.T_STRETCH | ST.ratioFlags(ratio);
      assert.equal(ST.storedRatio(tflags), ratio);
      // a song of 119.68 counted at this ratio of a set tempo of 77: as the upload writes it, as the plate reads it
      assert.ok(Math.abs(ST.ownTempo({ tflags, orig_bpm: 119.68 / ratio }) - 119.68) < 1e-9);
      assert.equal(tflags & 0x1F, G.T_GRID | G.T_STRETCH, "the flags the device and the catalog read are as they were");
    }
    assert.equal(ST.storedRatio(G.T_GRID | 3 << 5), 0, "not pre-stretched: none");
    assert.equal(ST.storedRatio(G.T_GRID | G.T_STRETCH), 1, "a song packed before: 1:1");
    assert.equal(ST.storedRatio(G.T_STRETCH | 7 << 5), 1, "past the table: 1:1");
    // 3:2 of 77 for a song of 119.68: -3.5 %, from the stored header as from the stems
    const h = { tflags: G.T_STRETCH | ST.ratioFlags(1.5), orig_bpm: 119.68 / 1.5 };
    assert.equal(ST.fmtPct(ST.stretchPct(ST.ownTempo(h), 77, ST.storedRatio(h.tflags))), ST.fmtPct(ST.stretchPct(119.68, 77, 1.5)));
    assert.equal(ST.fmtPct(ST.stretchPct(119.68, 77, 1.5)), "−3.5 %");
  });

  test("set tempo: what the stretcher cannot reach is known before the upload: the stretch and the shift together", () => {
    assert.ok(ST.reaches(120, 77, 1, 0) && ST.reaches(120, 77, 2, 5));
    assert.ok(!ST.reaches(120, 77, 1, 5), "x 1.56 and +5 st: x 2.08"); // the upload that stopped at "alpha 2.08 not in [0.5, 2]"
    assert.ok(!ST.reaches(120, 55, 1, 0) && ST.reaches(120, 55, 2, 0), "a set tempo moved under a chosen 1:1");
    for (const [own, set, r, n] of [[120, 77, 1, 5], [120, 61, 1, 0], [100, 240, 1, -6], [90, 100, 0.5, 0], [150, 77, 2, 6]]) {
      const alpha = own / (set * r), run = () => ST.bake(Z.stretch, [new Float32Array(4800)], alpha, n, "pv");
      if (ST.reaches(own, set, r, n)) run(); else assert.throws(run, RangeError, `${own} at ${set}, ${r}, ${n} st`);
    }
    assert.equal(ST.tooFar("teeth", 5), "teeth cannot be stretched this far: pick another ratio or a smaller shift.");
    assert.equal(ST.tooFar("teeth", 0), "teeth cannot be stretched this far: pick another ratio.");
  });

  test("set tempo: a plan's by-hand tempo and key go into the song panel with their song, and leave with it", () => {
    assert.deepEqual(ST.byHand({ bpm: 120, key: 0x81 }, { bpm: 0, key: "auto" }), { bpm: 120, key: "129" });
    assert.deepEqual(ST.byHand({}, { bpm: 120, key: "129" }), { bpm: 0, key: "auto" }, "the next song, no plan: detected again");
    assert.deepEqual(ST.byHand({ bpm: 120 }, { bpm: 98, key: "3" }), { bpm: 98, key: "3" }, "what the panel has by hand stays");
    assert.deepEqual(ST.byHand({}, { bpm: 98, key: "3" }), { bpm: 98, key: "3" }, "and is nobody's plan: it stays on");
    ST.byHand({ bpm: 120 }, { bpm: 0, key: "auto" });
    assert.deepEqual(ST.byHand({ bpm: 90 }, { bpm: 120, key: "auto" }), { bpm: 90, key: "auto" }, "another song's plan takes its place");
    ST.byHand({ bpm: 120 }, { bpm: 0, key: "auto" });
    assert.deepEqual(ST.byHand({}, { bpm: 121, key: "auto" }), { bpm: 121, key: "auto" }, "changed by hand since: the hand's");
  });

  test("set tempo: the stretcher anchors low hits behind bright ones: every kick copied whole, at its place", () => {
    const r = rnd(11), x = new Float32Array(SR * 12), kicks = [];
    for (let t = SR / 2; t < x.length - SR; t += 24000) { hat(x, t - 1920, r); kick(x, t); kicks.push(t); hat(x, t + 12000, r); } // a hat 40 ms before each kick
    for (const pct of [-15, -6, 3, 10]) {
      const alpha = 1 / (1 + pct / 100), [y] = Z.stretch([x], alpha, "wsola");
      assert.equal(y.length, Math.round(x.length * alpha));
      for (const t of kicks) {
        const c = copyOf(x, t, y, Math.round(t * alpha), 600);
        assert.ok(c.left < -60, `${pct} %: the kick at ${t} is not whole (${c.left.toFixed(0)} dB left)`);
        assert.ok(Math.abs(c.at - t * alpha) <= 24, `${pct} %: the kick at ${t} is ${((c.at - t * alpha) / 48).toFixed(2)} ms off`);
      }
    }
  });

  test("set tempo: the stretcher anchors a hit that swells, and a hit 44 ms before a louder one rides with it: both copied whole", () => {
    const r = rnd(12), x = new Float32Array(SR * 12), swells = [], pairs = [];
    for (let i = 0; i < x.length; i++) x[i] = 0.004 * ((r() & 0xffff) / 32768 - 1); // a floor of noise
    /** A hit whose attack takes 15 ms: no loud block of it is 8x the four before it. */
    const swell = (at) => { for (let i = 0; i < 6000; i++) x[at + i] += 0.6 * Math.min(1, i / 720) * Math.exp(-i / 2880) * Math.sin(2 * Math.PI * 180 * i / SR); };
    for (let t = SR / 2; t < x.length - SR; t += 48000) {
      swell(t); swells.push(t);
      for (let i = 0; i < 1200; i++) x[t + 24000 - 2112 + i] += 0.3 * Math.exp(-i / 240) * Math.sin(2 * Math.PI * 300 * i / SR); // 44 ms before the kick
      kick(x, t + 24000); pairs.push(t + 24000 - 2112);
    }
    for (const pct of [-10, -4, 4, 10]) {
      const alpha = 1 / (1 + pct / 100), [y] = Z.stretch([x], alpha, "wsola");
      for (const t of swells) {
        const c = copyOf(x, t + 480, y, Math.round((t + 480) * alpha), 600);
        assert.ok(c.left < -40 && Math.abs(c.at - (t + 480) * alpha) <= 720 * Math.abs(alpha - 1) + 24, `${pct} %: the swell at ${t}: ${((c.at - (t + 480) * alpha) / 48).toFixed(2)} ms off, ${c.left.toFixed(0)} dB left`);
      }
      for (const t of pairs) { // off by its distance to the kick x (alpha - 1) at most: 44 ms x 10 % = 4.4 ms, not the search's 10
        const c = copyOf(x, t, y, Math.round(t * alpha), 600);
        assert.ok(c.left < -40 && Math.abs(c.at - t * alpha) <= 2112 * Math.abs(alpha - 1) + 24, `${pct} %: the hit before the kick at ${t}: ${((c.at - t * alpha) / 48).toFixed(2)} ms off, ${c.left.toFixed(0)} dB left`);
      }
    }
  });

  test("set tempo: a bass note out of quiet is not heard before its time: the phase vocoder keeps the attack's frame as it is", () => {
    const x = new Float32Array(SR * 8), notes = [];
    for (let t = SR; t < x.length - SR; t += 36000) { // 0.4 s notes with a 2 ms attack, a quarter second of quiet before each
      for (let i = 0; i < 19200; i++) x[t + i] += 0.6 * Math.min(1, i / 96) * Math.exp(-i / 9600) * (Math.sin(2 * Math.PI * 65 * i / SR) + 0.5 * Math.sin(2 * Math.PI * 130 * i / SR));
      notes.push(t);
    }
    /** The energy 20..5 ms before t under the loudest 5 ms of the 20 ms after it, dB. */
    const before = (y, t) => { let a = 0, pk = 0; for (let i = t - 960; i < t - 240; i++) a += y[i] * y[i]; for (let s = t; s < t + 960; s += 48) { let e = 0; for (let i = s; i < s + 240; i++) e += y[i] * y[i]; pk = Math.max(pk, e); } return 10 * Math.log10((a / 3 + 1e-12) / pk); };
    for (const alpha of [0.87, 0.96, 1.1]) { // (without: -22 .. -24 dB before the worst note of each)
      const [y] = Z.stretch([x], alpha, "pv");
      for (const t of notes) assert.ok(before(y, Math.round(t * alpha)) < -27, `alpha ${alpha}: ${before(y, Math.round(t * alpha)).toFixed(1)} dB before the note at ${t}`);
    }
  });

  test("set tempo: the stems of a song stay aligned: equal lengths, a beat at the same place in each, no drift", () => {
    const beats = [1, 5, 9, 13, 17].map((s) => s * SR), n = 19 * SR, drums = new Float32Array(n);
    // a 2 ms tick on every beat, at another pitch in each of the three other stems
    const ticks = (period) => { const x = new Float32Array(n); for (const t of beats) for (let i = 0; i < 96; i++) x[t + i] += 0.7 * Math.exp(-i / 16) * Math.cos(2 * Math.PI * i / period); return x; };
    const stems = [drums, ticks(24), ticks(6), ticks(2)];
    for (const t of beats) kick(drums, t);
    // the phase vocoder spreads a tick over its window (85 ms): where its energy is centered is its place
    const center = (y, c) => { let m = 0, e = 0; for (let i = c - 4800; i < c + 4800; i++) { m += y[i] * y[i] * i; e += y[i] * y[i]; } return m / e; };
    for (const [alpha, semis] of [[1 / 1.06, 0], [1 / 0.9, 0], [1 / 1.15, 0], [1 / 1.03, 2]]) {
      const out = stems.map((s, k) => ST.bake(Z.stretch, [s], alpha, semis, k ? "pv" : "wsola")[0]);
      for (const y of out) assert.equal(y.length, Math.round(n * alpha), `${alpha} ${semis}: length`);
      for (const k of [1, 2, 3]) {
        const off = beats.map((t) => center(out[k], Math.round(t * alpha)) - (t + 16) * alpha); // (+16: the tick's own center)
        for (const [b, o] of off.entries()) assert.ok(Math.abs(o) <= 48, `${alpha} ${semis}: stem ${k}'s beat ${b} is ${o.toFixed(0)} frames off (1 ms allowed)`);
        assert.ok(Math.abs(off.at(-1) - off[0]) <= 48, `${alpha} ${semis}: stem ${k} drifts ${(off.at(-1) - off[0]).toFixed(0)} frames over 16 s`);
      }
      if (semis) continue; // (a shifted kick is not a copy of itself: its place is the tonal stems' check above)
      for (const t of beats) {
        const drum = copyOf(drums, t, out[0], Math.round(t * alpha), 600);
        assert.ok(drum.left < -60 && Math.abs(drum.at - t * alpha) <= 24, `${alpha}: the drum beat at ${t / SR} s is ${drum.at - t * alpha} frames off, ${drum.left.toFixed(0)} dB left`);
      }
    }
  });
}

// ---- run ---------------------------------------------------------------------------------------
let fail = 0;
test("w: speed tracks supplied to the packer are stored in place of the tape-style ones (the same places and lengths) == sprl_song.pack; the engine's parse finds each where the table says; a wrong count or length is refused", () => {
  const pcm = [stem(1300, 1), stem(1300, 2)], bakes = [stem(650, 3), stem(650, 4)], o = { title: "sk", bpm: 120, tflags: G.T_GRID, lofi: 1, wash: { group: 3, shift: 1, tracks: bakes } };
  // step -1 supplied (2 stems as stored: 650 frames at x 1, then the 2 wash tracks), step 2 left to the packer
  const n = G.speedFrames(650, -1), given = [5, 6, 7, 8].map((seed) => stem(n, seed)), tracks = [{ step: -1, stems: given.slice(0, 2), wash: given.slice(2) }];
  const tape = G.packSong(pcm, { ...o, speeds: [2, -1], speedPitch: true }), js = G.packSong(pcm, { ...o, speeds: [2, -1], speedPitch: true, speedTracks: tracks });
  const out = path.join(TMP, "sk.sp1l"), t = G.parseBakeTable(js);
  py(`import array, sprl_song as s
st = []
for f in sys.argv[2:]:
    a = array.array("h"); a.frombytes(open(f, "rb").read()); st.append(a)
img = s.pack(st[:2], title="sk", bpm=120, lofi=1, speeds=[2, -1], speed_pitch=True, bakes=st[2:4], bake_group=3, bake_shift=1,
             speed_tracks=[dict(step=-1, stems=st[4:6], wash=st[6:8])])
s.check(img)
for bad in (dict(step=-1, stems=st[4:5], wash=st[6:8]), dict(step=-1, stems=st[4:6], wash=None), dict(step=-1, stems=[st[4], st[5][:-2]], wash=st[6:8]), dict(step=1, stems=st[4:6], wash=st[6:8])):
    try:
        s.pack(st[:2], lofi=1, speeds=[2, -1], bakes=st[2:4], bake_group=3, bake_shift=1, speed_tracks=[bad]); raise SystemExit("bad speed tracks passed")
    except s.SongError:
        pass
open(sys.argv[1], "wb").write(img)`, out, ...pcm.map(raw), ...bakes.map(raw), ...given.map(raw));
  eqBytes(js, fs.readFileSync(out), "image bytes (supplied speed tracks)");
  // the same table as with tape-style tracks (places, lengths), the header's bit 7; the supplied step's blocks are the given tracks, the other step's are the packer's
  assert.equal(js[199], tape[199]); assert.equal(js[199] & 0x80, 0x80); assert.equal(js.length, tape.length);
  assert.deepEqual(t.speeds.map((x) => [x.step, x.stem, x.level, x.start, x.len]), G.parseBakeTable(tape).speeds.map((x) => [x.step, x.stem, x.level, x.start, x.len]));
  t.speeds.forEach((x, i) => { const got = js.subarray(x.start * 512, (x.start + x.len) * 512);
    if (x.step === -1) { eqBytes(got, A.encodeStem(given[i]), `supplied track ${i}`); }
    else eqBytes(got, tape.subarray(x.start * 512, (x.start + x.len) * 512), `the packer's own track ${i}`); });
  for (const bad of [{ step: -1, stems: given.slice(0, 1), wash: given.slice(2) }, { step: -1, stems: given.slice(0, 2), wash: null }, { step: -1, stems: [given[0], given[1].subarray(2)], wash: given.slice(2) }])
    assert.throws(() => G.packSong(pcm, { ...o, speeds: [2, -1], speedTracks: [bad] }), /speed tracks at step -1: /);
  assert.throws(() => G.packSong(pcm, { ...o, speeds: [2, -1], speedTracks: [{ ...tracks[0], step: 1 }] }), /not among the speeds to bake/);
  eqBytes(G.packSong(pcm, { ...o, speeds: [2, -1], speedPitch: true, speedTracks: [] }), tape, "no supplied tracks: the bytes of before");
  // the engine's parse: every speed track at the block the table names
  const src = path.join(TMP, "sk.c"), exe = path.join(TMP, "sk"), eng = path.join(REPO, "apps/sp-1ll/engine");
  fs.writeFileSync(src, `#include <stdio.h>
#include "engine.h"
static uint8_t img[1 << 20];
int main(void) {
	struct eng_song s;
	size_t n = fread(img, 1, sizeof(img), stdin);
	if (eng_song_parse(img, 100, (uint32_t)(n / 512), &s)) return 1;
	printf("%d", s.spd);
	for (int k = 0; k < 6; k++) for (int lv = 0; s.spd >> k & 1 && lv <= 1; lv++) for (int i = 0; i < 2; i++) {
		uint32_t b = 0, at = eng_spd_track(&s, i, lv, eng_spd_step[k], &b);
		printf(" %d,%d,%d,%u,%u", eng_spd_step[k], i, lv, at, b);
	}
	return 0;
}
`);
  execFileSync("cc", ["-std=c11", "-Wall", "-Werror", "-I" + eng, src, path.join(eng, "song.c"), "-o", exe]);
  const got = execFileSync(exe, { input: Buffer.from(js), encoding: "utf8" }).split(" ");
  assert.equal(+got[0], js[199]);
  assert.deepEqual(got.slice(1), t.speeds.map((x) => [x.step, x.stem, x.level, 100 + x.start, x.len].join(",")));
});

test("speeds: a song's plan (steps, tape-style or pitch kept, the method), what it adds on the card, why it cannot be uploaded", () => {
  assert.deepEqual(SPD.plan(null), { steps: [], pitch: false, method: "vocoder" });
  assert.deepEqual(SPD.plan({ steps: [3, 0, -3, 9, -1], pitch: 1, method: "tape" }), { steps: [-3, -1, 3], pitch: true, method: "vocoder" });
  assert.deepEqual(SPD.toggled(SPD.toggled(SPD.plan(null), 2), -2).steps, [-2, 2]);
  assert.deepEqual(SPD.toggled(SPD.plan({ steps: [-2, 2] }), 2).steps, [-2]);
  assert.deepEqual(["vocoder", "overlap-add", "overlap-add on drums"].map((m) => [SPD.modeOf(m, true), SPD.modeOf(m, false)]), [["pv", "pv"], ["wsola", "wsola"], ["wsola", "pv"]]);
  // a track's frames at a step: the player's count (a Q16 ratio, rounded up)
  assert.deepEqual([-3, -2, -1, 1, 2, 3].map((k) => SPD.framesAt(48000, k)), [96000, 72000, 64000, 36001, 32000, 24000]);
  // the whole song at each step: every stem and every wash track; a 505-frame block
  const z = SPD.sizes(SPD.plan({ steps: [-3, 3] }), [505000, 505000, 505000, 505000], [505000, 505000]);
  assert.deepEqual(z, { steps: [{ step: -3, tracks: 6, bytes: 6 * 2000 * 512 }, { step: 3, tracks: 6, bytes: 6 * 500 * 512 }], table: 512, bytes: 6 * 2500 * 512 + 512, tracks: 12 }); // (table: the empty block before it, where the tracks' blocks divide by the wash's 2)
  assert.equal(SPD.sizeLine(SPD.plan({ steps: [-3, 3] }), z), "tape-style · x 0.5 5.9 mib · x 2 1.5 mib · 7.3 mib in all, 12 tracks");
  assert.match(SPD.sizeLine(SPD.plan({ steps: [-3, 3], pitch: true }), z), /^pitch kept · x 0\.5 5\.9 mib · /);
  assert.equal(SPD.sizeLine(SPD.plan({ steps: [3] }), SPD.sizes(SPD.plan({ steps: [3] }), [505000])), "tape-style · x 2 0.2 mib, 1 track");
  assert.match(SPD.sizeLine(SPD.plan(null), SPD.sizes(SPD.plan(null), [1])), /^no speed baked: every step is played live/);
  // the numbers are the format's own, and the size is what the packer adds: the tracks, the table's further blocks, its empty block
  assert.ok(SPD.STEPS === G.SPEED_STEPS && SPD.Q16 === G.SPEED_Q16 && SPD.framesAt === G.speedFrames);
  { const pcm = [stem(1300, 1), stem(1300, 2)], bakes = [stem(650, 3), stem(650, 4), stem(650, 5), stem(650, 6)], o = { lofi: 1 };
    for (const [wash, steps] of [[null, [2]], [null, [-3, -2, -1, 1, 2, 3]], [{ group: 3, shift: 1, tracks: bakes.slice(0, 2) }, [-2]], [{ group: 3, shift: 1, tracks: bakes }, [-3, -2, -1, 1, 2, 3]], [{ group: 3, shift: 1, tracks: bakes }, [-1, 2]]]) {
      const base = G.packSong(pcm, { ...o, wash }).length, with_ = G.packSong(pcm, { ...o, wash, speeds: steps }).length;
      assert.equal(SPD.sizes(SPD.plan({ steps }), [650, 650], wash ? wash.tracks.map(() => 650) : []).bytes, with_ - base, `the size of steps ${steps} with ${wash ? wash.tracks.length : 0} wash tracks`);
    }
    // a stretched stem as its x 1 track is stored (lo-fi, mono), of the player's frames: the packer takes it, a frame off it does not
    const kept = stem(SPD.framesAt(1300, -1) + 3, 9), given = [0, 1].map((i) => SPD.storedAt(kept, -1, 1300, { lofi: 1, mono: 2 }, i));
    assert.deepEqual(given.map((x) => x.length / 2), [G.speedFrames(650, -1), G.speedFrames(650, -1)]); assert.ok(!G.isMono(given[0]) && G.isMono(given[1]));
    const img = G.packSong(pcm, { lofi: 1, mono: 2, speeds: [-1], speedPitch: true, speedTracks: [{ step: -1, stems: given, wash: null }] });
    assert.equal(img.length, G.packSong(pcm, { lofi: 1, mono: 2, speeds: [-1] }).length);
    assert.deepEqual([SPD.fit(kept, 2).length, SPD.fit(kept.subarray(0, 4), 5).length, SPD.fit(kept, kept.length / 2) === kept], [4, 10, true]); }
  // refused only for the card's room
  // refused only for the card's room, counted as the upload asks the card for it: the image's blocks, placed by the catalog's own first fit
  { const pcm = [stem(1300, 1), stem(1300, 2)], wash = { group: 3, shift: 1, tracks: [stem(650, 3), stem(650, 4)] }, p = SPD.plan({ steps: [-3, 3], pitch: true });
    for (const w of [null, wash]) {
      const base = G.packSong(pcm, { lofi: 1, wash: w }).length / 512, n = G.packSong(pcm, { lofi: 1, wash: w, speeds: p.steps }).length / 512;
      const zz = SPD.sizes(p, [650, 650], w ? [650, 650] : []), at = (end, entries = []) => SPD.refusal(p, zz, base, { entries, end });
      assert.equal(base + zz.bytes / 512, n, "the blocks counted are the image's");
      // one layout: the packer's (it takes its table and pad from it and refuses an image that is not as long), and the page's count
      const lay = (steps) => G.songLayout({ stems: [650, 650], wash: w ? [2, 2] : [], washFrames: w ? 650 : 0, steps });
      assert.deepEqual([lay([]).total, lay(p.steps).total], [base, n], "songLayout's total is the image's blocks, with the speeds and without");
      assert.deepEqual([at(G.DATA + n - 1) !== "", at(G.DATA + n), at(G.DATA + n + 1)], [true, "", ""], "a block under, exact, a block over");
      assert.deepEqual([at(G.DATA + 16 + n - 1, [{ start: G.DATA, len: 3 }]) !== "", at(G.DATA + 16 + n, [{ start: G.DATA, len: 3 }])], [true, ""], "after a song on the card: its place starts on the catalog's 16 blocks");
      assert.throws(() => G.allocate([], n, G.DATA + n - 1)); assert.equal(G.allocate([], n, G.DATA + n), G.DATA);
    }
    assert.equal(SPD.refusal(SPD.plan(null), SPD.sizes(SPD.plan(null), [1]), 1, { entries: [], end: G.DATA }), "", "no step: nothing to refuse");
    assert.equal(SPD.refusal(SPD.plan({ steps: [-3, 3], pitch: true }), z, 2048, { entries: [], end: G.DATA + 4096 }), "the baked speeds are 7.3 mib: the song with them is 8.3 mib, and the card's song region has no place that long. bake fewer speeds, or make room on the card.");
    assert.equal(SPD.refusal(SPD.plan({ steps: [-3, 3] }), z, 2048), "", "no card read: not refused here"); }
  assert.deepEqual(SPD.forPack(SPD.plan(null)), {});
  assert.deepEqual(SPD.forPack(SPD.plan({ steps: [2, -1], pitch: true }), [{ step: -1 }]), { speeds: [-1, 2], speedPitch: true, speedTracks: [{ step: -1 }] });
});

test("speeds: a pitch-kept stem: the step's length, the pitch kept, the level of the stem, no sample over the ceiling", () => {
  // the limiter alone: peaks under the ceiling, the gain moved before the peak, what is under the ceiling far from a peak left as it was
  const x = Float32Array.from({ length: 4800 }, (_, i) => 0.5 * Math.sin(i / 7)), y = x.slice(); x[2400] = 1.6; y[2400] = -1.2;
  const quiet = x.slice(0, 1000), touched = SPD.limit([x, y]);
  assert.ok(touched > 240 && touched < 600, `${touched} frames touched`);
  const top = (p) => p.reduce((a, v) => Math.max(a, Math.abs(v)), 0);
  assert.ok(Math.max(top(x), top(y)) <= 0.985 + 1e-6);
  assert.deepEqual([...x.subarray(0, 1000)], [...quiet]);
  assert.ok(Math.abs(x[2390]) < Math.abs(0.5 * Math.sin(2390 / 7)), "the gain is down before the peak");
  assert.equal(SPD.limit([Float32Array.from([0.1, -0.9, 0.98])]), 0, "nothing over: nothing touched");
  // a loud tone with a beat's envelope, 2 s: at x 0.5 and x 1.5, vocoder and overlap-add
  const n = 96000, pcm = new Int16Array(2 * n);
  for (let i = 0; i < n; i++) { const v = 30000 * Math.sin(2 * Math.PI * 330 * i / 48000) * (0.55 + 0.45 * Math.cos(2 * Math.PI * 2 * i / 48000)); pcm[2 * i] = v; pcm[2 * i + 1] = 0.8 * v; }
  const level = (p) => { let s = 0; for (const v of p) s += v * v; return 10 * Math.log10(s / p.length); };
  const crossings = (p) => { let c = 0; for (let i = 2; i < p.length; i += 2) if (p[i - 2] < 0 && p[i] >= 0) c++; return c / (p.length / 2 / 48000); };
  for (const [step, mode] of [[-3, "pv"], [-3, "wsola"], [2, "pv"], [2, "wsola"]]) {
    const r = SPD.keptStem(pcm, step, mode), what = `step ${step} ${mode}`;
    assert.equal(r.pcm.length, 2 * SPD.framesAt(n, step), what);
    assert.ok(Math.abs(level(r.pcm) - level(pcm)) < 0.35, `${what}: the stem's level (${(level(r.pcm) - level(pcm)).toFixed(2)} dB off, ${r.gain.toFixed(2)} dB given)`);
    assert.ok(top(r.pcm) <= Math.ceil(0.985 * 32768), `${what}: no sample over the ceiling (${top(r.pcm)})`);
    assert.ok(Math.abs(crossings(r.pcm) - 330) < 4, `${what}: the pitch kept (${crossings(r.pcm).toFixed(1)} Hz)`);
  }
});

for (const [name, fn] of tests) {
  try { await fn(); console.log(`ok   ${name}`); } catch (e) { fail++; console.log(`FAIL ${name}\n     ${e.stack.split("\n").slice(0, 3).join("\n     ")}`); }
}
fs.rmSync(TMP, { recursive: true, force: true });
console.log(fail ? `FAIL (${fail} of ${tests.length})` : `PASS (${tests.length} tests)`);
process.exit(fail ? 1 : 0);
