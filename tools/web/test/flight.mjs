// SPDX-License-Identifier: Apache-2.0
// The close-up flight state machine (assets/device.mjs fly()), DOM-free: every navigation
// permutation, interrupts at the first, a middle and the last frame, and stale clip events.
// Run: node tools/web/test/flight.mjs
import assert from "node:assert/strict";
import { fly, HOME } from "../assets/device.mjs";

const N = 60;
const all = { can: () => true, frames: () => N };
const none = { can: () => false, frames: () => N }; // potato, reduced motion, no clips
const noBack = { can: (id, dir) => dir === "in", frames: () => N }; // old manifest: no reverse clips
const at = (frame, env = all) => ({ ...env, frame });
const sel = (id) => ({ type: "select", id });
const BACK = { type: "back" };
const ended = (st) => ({ type: "ended", gen: st.gen });
const failed = (st) => ({ type: "fail", gen: st.gen });

/** Run events from a state; each step: [event, env]. Returns every {st, act}. */
function walk(st, steps) {
  const out = [];
  for (const [ev, env = all] of steps) {
    const r = fly(st, typeof ev === "function" ? ev(st) : ev, env);
    out.push(r);
    st = r.st;
  }
  return out;
}
const last = (rs) => rs[rs.length - 1];
const pick = ({ s, id, next }) => ({ s, id, next });

const tests = [];
const test = (name, fn) => tests.push([name, fn]);

test("1 home -> select A: forward A, then poster A", () => {
  const [a, b] = walk(HOME, [[sel("play")], [ended]]);
  assert.deepEqual(pick(a.st), { s: "flyIn", id: "play", next: null });
  assert.deepEqual(a.act, { play: "play", dir: "in", from: 0 });
  assert.deepEqual(pick(b.st), { s: "close", id: "play", next: null });
  assert.deepEqual(b.act, { rest: "close", id: "play" });
});

test("2 close A -> back: reverse A from its first frame, then home", () => {
  const [, , c, d] = walk(HOME, [[sel("play")], [ended], [BACK], [ended]]);
  assert.deepEqual(pick(c.st), { s: "flyOut", id: "play", next: null });
  assert.deepEqual(c.act, { play: "play", dir: "out", from: 0 });
  assert.deepEqual(pick(d.st), { s: "home", id: null, next: null });
  assert.deepEqual(d.act, { rest: "home" });
});

test("3 close A -> select B: reverse A, then forward B, no home rest between", () => {
  const rs = walk(HOME, [[sel("play")], [ended], [sel("fn")], [ended], [ended]]);
  assert.deepEqual(pick(rs[2].st), { s: "flyOut", id: "play", next: "fn" });
  assert.deepEqual(rs[2].act, { play: "play", dir: "out", from: 0 });
  assert.deepEqual(pick(rs[3].st), { s: "flyIn", id: "fn", next: null }); // straight from reverse A's last frame
  assert.deepEqual(rs[3].act, { play: "fn", dir: "in", from: 0 });
  assert.ok(rs.every((r) => r.act?.rest !== "home"));
  assert.deepEqual(rs[4].act, { rest: "close", id: "fn" });
});

test("4 close A -> select A: no-op (and back at home is a no-op)", () => {
  const [, b] = walk(HOME, [[sel("play")], [ended]]);
  const r = fly(b.st, sel("play"), all);
  assert.equal(r.st, b.st);
  assert.equal(r.act, null);
  assert.equal(fly(HOME, BACK, all).st, HOME);
  assert.equal(fly(HOME, BACK, all).act, null);
});

test("5 flyIn A -> back mid-flight: reverse A from N-1-current, at t=0, mid and end", () => {
  for (const [f, from] of [[0, 59], [1, 58], [23, 36], [29.6, 29], [58, 1], [59, 0]]) {
    const r = fly(fly(HOME, sel("play"), all).st, BACK, at(f));
    assert.deepEqual(pick(r.st), { s: "flyOut", id: "play", next: null }, `frame ${f}`);
    assert.deepEqual(r.act, { play: "play", dir: "out", from }, `frame ${f}`);
  }
  // out-of-range frames clamp
  const s = fly(HOME, sel("play"), all).st;
  assert.equal(fly(s, BACK, at(99)).act.from, 0);
  assert.equal(fly(s, BACK, at(-3)).act.from, 59);
  // flyIn A -> select A: keeps flying
  assert.equal(fly(s, sel("play"), at(10)).st, s);
});

test("6 flyIn A -> select B mid-flight: reverse A from here, then forward B", () => {
  for (const [f, from] of [[0, 59], [30, 29], [59, 0]]) {
    const rs = walk(HOME, [[sel("play")], [sel("fn"), at(f)], [ended]]);
    assert.deepEqual(pick(rs[1].st), { s: "flyOut", id: "play", next: "fn" });
    assert.deepEqual(rs[1].act, { play: "play", dir: "out", from });
    assert.deepEqual(rs[2].act, { play: "fn", dir: "in", from: 0 });
  }
});

test("7 flyOut A -> select A mid-flight: forward A from N-1-current", () => {
  for (const [f, from] of [[0, 59], [20, 39], [59, 0]]) {
    const rs = walk(HOME, [[sel("play")], [ended], [BACK], [sel("play"), at(f)], [ended]]);
    assert.deepEqual(pick(rs[3].st), { s: "flyIn", id: "play", next: null });
    assert.deepEqual(rs[3].act, { play: "play", dir: "in", from });
    assert.deepEqual(rs[4].act, { rest: "close", id: "play" });
  }
});

test("8 flyOut A -> select B mid-flight: the reverse carries on, then forward B", () => {
  const rs = walk(HOME, [[sel("play")], [ended], [BACK], [sel("fn"), at(30)], [ended], [ended]]);
  assert.equal(rs[3].act, null); // no clip restarts
  assert.equal(rs[3].st.gen, rs[2].st.gen); // the reverse clip's own `ended` still counts
  assert.deepEqual(pick(rs[3].st), { s: "flyOut", id: "play", next: "fn" });
  assert.deepEqual(rs[4].act, { play: "fn", dir: "in", from: 0 });
  assert.deepEqual(rs[5].act, { rest: "close", id: "fn" });
  // ... and a back while it carries on drops B again
  const r = walk(rs[3].st, [[BACK], [ended]]);
  assert.deepEqual(pick(r[0].st), { s: "flyOut", id: "play", next: null });
  assert.equal(r[0].act, null);
  assert.deepEqual(r[1].act, { rest: "home" });
});

test("9 rapid inputs: the last intent wins, stale `ended`/`fail` are ignored", () => {
  let st = fly(HOME, sel("play"), all).st;
  const g1 = st;
  st = fly(st, BACK, at(10)).st; // reverse play
  st = fly(st, sel("play"), at(5)).st; // forward again, from 54
  assert.equal(fly(st, ended(g1), all).st, st); // the first forward clip's `ended`: stale
  assert.equal(fly(st, failed(g1), all).st, st);
  st = fly(st, sel("fn"), at(57)).st; // reverse from 2, then fn
  st = fly(st, sel("track_1"), all).st; // queue: track_1 replaces fn
  st = fly(st, sel("fwd"), all).st; // and fwd replaces track_1
  assert.deepEqual(pick(st), { s: "flyOut", id: "play", next: "fwd" });
  const r = fly(st, ended(st), all);
  assert.deepEqual(r.act, { play: "fwd", dir: "in", from: 0 });
  assert.equal(fly(r.st, ended(st), all).st, r.st); // the reverse clip's `ended` again: stale
  // every clip start or rest bumps gen
  const gens = walk(HOME, [[sel("a")], [BACK, at(3)], [sel("a"), at(1)], [ended]]).map((x) => x.st.gen);
  assert.deepEqual(gens, [1, 2, 3, 4]);
  // events at rest do nothing
  const c = last(walk(HOME, [[sel("a")], [ended]])).st;
  assert.equal(fly(c, ended(c), all).st, c);
  assert.equal(fly(HOME, ended(HOME), all).st, HOME);
});

test("10 potato / reduced motion / no clip: cut to the same end state", () => {
  const a = fly(HOME, sel("play"), none);
  assert.deepEqual(pick(a.st), { s: "close", id: "play", next: null });
  assert.deepEqual(a.act, { rest: "close", id: "play" });
  const b = fly(a.st, BACK, none);
  assert.deepEqual(pick(b.st), pick(HOME));
  assert.deepEqual(b.act, { rest: "home" });
  const c = fly(a.st, sel("fn"), none);
  assert.deepEqual(c.act, { rest: "close", id: "fn" });
  // old manifest (no `back`): forward still flies, back cuts
  const d = walk(HOME, [[sel("play"), noBack], [ended, noBack], [BACK, noBack]]);
  assert.deepEqual(d[0].act.dir, "in");
  assert.deepEqual(d[2].act, { rest: "home" });
  const e = walk(HOME, [[sel("play"), noBack], [ended, noBack], [sel("fn"), noBack]]);
  assert.deepEqual(e[2].act, { play: "fn", dir: "in", from: 0 }); // straight into B
  assert.deepEqual(fly(fly(HOME, sel("play"), noBack).st, BACK, at(30, noBack)).act, { rest: "home" });
  // turning round with no forward clip any more (failed this session): poster
  const out = last(walk(HOME, [[sel("play")], [ended], [BACK]])).st;
  assert.deepEqual(fly(out, sel("play"), at(10, none)).act, { rest: "close", id: "play" });
});

test("10 stalled / failed clip: cut to the destination", () => {
  const a = walk(HOME, [[sel("play")], [failed]]);
  assert.deepEqual(last(a).act, { rest: "close", id: "play" });
  const b = walk(HOME, [[sel("play")], [ended], [BACK], [failed]]);
  assert.deepEqual(last(b).act, { rest: "home" });
  assert.deepEqual(pick(last(b).st), pick(HOME));
  const c = walk(HOME, [[sel("play")], [ended], [sel("fn")], [failed]]);
  assert.deepEqual(last(c).act, { rest: "close", id: "fn" }); // not B's forward clip: posters from now on
});

let fail = 0;
for (const [name, fn] of tests) {
  try {
    fn();
    console.log(`ok   ${name}`);
  } catch (e) {
    fail++;
    console.log(`FAIL ${name}\n${e.stack}`);
  }
}
console.log(`${tests.length - fail}/${tests.length} passed`);
process.exit(fail ? 1 : 0);
