// SPDX-License-Identifier: Apache-2.0
// The studio's jam editor (../sp-1ll/jamedit.mjs + render.wasm) on a jam from a card image: the
// sim tests edit it here, put the result in the card's pool and replay it on the sim.
//   node jam-edit.mjs <card.img> <render.wasm> <jam lba> <jam blocks> <out dir>
// Checks (exit 1 on a failure): the no-op save is the jam's own bytes and its log re-encodes to
// the same stream; quantize 100 % puts every quantized anchor on its grid point's block, loose
// faders untouched; the saved jam replays with every checkpoint matching the pass, the same
// samples, twice alike; the tracks add up to the pre-master mix within 1 LSB at 24 bit.
// Writes <out>/edited.jam (the jam, id = the source's + 1) and prints a JSON summary.
import assert from "node:assert/strict";
import { openSync, readSync, readFileSync, writeFileSync } from "node:fs";
import path from "node:path";
import { jamBlocks } from "../sp-1ll/jam.mjs";
import * as X from "../sp-1ll/jamedit.mjs";

const [img, wasmPath, lba, len, out] = process.argv.slice(2);
const fd = openSync(img, "r"), wasm = readFileSync(wasmPath);
const read = async (a, n) => { const b = new Uint8Array(n * 512); readSync(fd, b, 0, b.length, a * 512); return b; };
const blocks = await jamBlocks(read, +lba, +len);
const bytes = new Uint8Array(+len * 512);
for (let i = 0; i < +len; i++) bytes.set(blocks.get(+lba + i), i * 512);
const jam = X.parseJam(bytes);

// no-op: the same bytes; the log re-encodes to its own stream
assert.equal((await X.save(wasm, jam, jam.events, blocks)).bytes, bytes);
assert.deepEqual(X.encodeLog(jam.events), X.logStream(bytes));

// the analysis pass (the source's replay): the clock per jam block
const src = X.run(await X.engine(wasm, blocks), +lba, +len, {});
assert.equal(src.stats.bad, 0);

// edits: every key gesture quantized to 1/16 (100 %), then the last track gesture moved a beat
// later, the end trimmed 1 s after the last gesture
let ev = jam.events;
const gs = X.gestures(ev), keys = gs.map((g, i) => [g, i]).filter(([g]) => g.fader === undefined && !(g.keys & (1 << 9)));
assert.ok(keys.length >= 2, "two track gestures");
const loose = ev.filter((e, i) => gs.some((g) => g.fader !== undefined && g.first === i));
ev = X.quantize(ev, gs, keys.map(([, i]) => i), src.clock, { div: 16, strength: 1 });
for (const f of loose) assert.ok(ev.includes(f), "a loose fader moved");
const g2 = X.gestures(ev), mv = g2.findLastIndex((g) => g.fader === undefined && !(g.keys & (1 << 9)));
const before = ev;
ev = X.moveGestures(ev, g2, [mv], [Math.round(src.clock.beat.find((b) => b) / 96)]); // a beat (120 bpm: 250 blocks)
assert.equal(X.joined(before, ev), 0);
const last = X.gestures(ev).filter((g) => g.fader === undefined && !(g.keys & (1 << 9))).at(-1);
ev = X.trimEnd(ev, last.t1 + 500);

const id = jam.id + 1, s = await X.save(wasm, jam, ev, blocks, { id });
const edited = X.parseJam(s.bytes);
assert.equal(edited.id, id);
// the anchors in the new log: on their grid point's block (the move: a beat = 4 grid steps)
const eg = X.gestures(edited.events).filter((g) => g.fader === undefined && !(g.keys & (1 << 9)));
let onGrid = 0;
for (const g of eg) {
  const t = edited.events[g.anchor].t, f = X.gridPoint(s.pass.clock, t, { div: 16 });
  assert.ok(f !== null && s.pass.clock.M[t] <= f && f < s.pass.clock.M[t] + 96, `anchor at ${t} off the grid`);
  onGrid++;
}
assert.equal(onGrid, keys.length);

// the saved jam: replayed, every checkpoint matching, the pass's samples, twice alike
const blocks2 = new Map(blocks), LBA = 0x0FE00000; // past any card, inside the engine's 28-bit block
for (let i = 0; i < s.bytes.length / 512; i++) blocks2.set(LBA + i, s.bytes.subarray(i * 512, (i + 1) * 512));
const r1 = X.run(await X.engine(wasm, blocks2), LBA, s.bytes.length / 512, { tracks: true });
const r2 = X.run(await X.engine(wasm, blocks2), LBA, s.bytes.length / 512, {});
assert.ok(r1.stats.checkpoints >= 4 && r1.stats.bad === 0 && r1.stats.snaps === 0, JSON.stringify(r1.stats));
assert.deepEqual(r1.pcm, r2.pcm);
const n = Math.min(r1.pcm.length, s.pass.pcm.length);
assert.deepEqual(r1.pcm.subarray(0, n), s.pass.pcm.subarray(0, n));
assert.notDeepEqual(r1.pcm.subarray(0, n), src.pcm.subarray(0, n));

// tracks: their sum is the pre-master mix (exactly: cumulative rounding)
const T = r1.tracks;
let worst = 0, energy = 0;
for (let i = 0; i < T.pre.length; i++) {
  let sum = 0;
  for (let k = 0; k < 6; k++) sum += T.tracks[k][i];
  worst = Math.max(worst, Math.abs(sum - T.pre[i]));
  energy += Math.abs(T.tracks[0][i]) + Math.abs(T.tracks[1][i]);
}
assert.ok(worst <= 1 && energy > 0, `tracks off by ${worst}`);
// the 24-bit mix against the 16-bit output: the same within the 16-bit rounding
for (let i = 0; i < r1.pcm.length; i++) assert.ok(Math.abs(T.mix[i] / 256 - r1.pcm[i]) <= 1, `mix at ${i}`);

// the page's session (the worker's): open, edit (save + open), play from a snapshot == the render
const ses = new X.Session(wasm, blocks);
const o = await ses.open(bytes);
assert.equal(o.stats.bad, 0);
assert.ok(ses.snaps.length >= 1, "snapshots");
const so = await ses.edit(X.deleteGestures(o.events, o.gestures, [o.gestures.length - 1]));
assert.ok(so.gestures.length < o.gestures.length && so.stats.bad === 0, "edit: a gesture deleted");
const full = X.run(await X.engine(wasm, ses.blocks), ses.LBA, so.bytes.length / 512, {});
const at = ses.snaps.at(-1).at + 40, t0 = performance.now(), part = ses.play(at, 300), ms = performance.now() - t0;
assert.ok(part.length === 300 * 192 && part.some((v) => v), "play: 300 blocks of sound");
let k = -1;
for (let i = 0; k < 0 && i + part.length <= full.pcm.length; i += 192) if (part.every((v, j) => v === full.pcm[i + j])) k = i / 192;
assert.ok(k >= 0, "play == a stretch of the render");
// scrub speed: blocks rendered per second (8 bars at 120 bpm = 8000 blocks must take < 1 s)
const t1 = performance.now(); ses.play(0, 2000); const speed = 2000 / ((performance.now() - t1) / 1000);
assert.ok(speed > 8000, `render ${Math.round(speed)} blocks/s`);

writeFileSync(path.join(out, "edited.jam"), s.bytes);
writeFileSync(path.join(out, "edited.ent"), X.jamEntry(s.bytes, 0));
console.log(JSON.stringify({ id, blocks: s.bytes.length / 512, checkpoints: r1.stats.checkpoints, onGrid, worst,
  events: edited.events.length, source: jam.events.length, snaps: ses.snaps.length, playMs: Math.round(ms), blocksPerS: Math.round(speed) }));
