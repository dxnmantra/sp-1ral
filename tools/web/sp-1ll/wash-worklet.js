// SPDX-License-Identifier: Apache-2.0
// The wash's audition: an AudioWorklet that runs the wash player (wash.mjs WashPlayer -> render.wasm) on a song's
// stems in real time, at the engine's rate (the context's). The page (washpanel.mjs) talks to it over the port:
//   { op: "load", wasm (bytes, the first time), group, rest (Int16Array, interleaved), hs, par, at } start at frame at
//   { op: "par", par } the settings as they are now (levels, fader, devices: heard from the next run on)
//   { op: "seek", at } { op: "stop" }
// and hears back about 12 times a second: { pos, peak: [l, r] }. The song loops.
import { WashPlayer, washImports, N } from "./wash.mjs";

class Wash extends AudioWorkletProcessor {
  constructor() {
    super();
    this.mod = null; this.p = null; this.on = false;
    this.q = [new Float32Array(2 * N), new Float32Array(2 * N)]; this.qn = 0;
    this.peak = [0, 0]; this.k = 0; this.stuck = 0;
    this.port.onmessage = ({ data: m }) => this.msg(m);
  }

  msg(m) {
    if (m.op === "load") {
      if (m.wasm) this.mod = new WebAssembly.Module(m.wasm);
      this.p = new WashPlayer(new WebAssembly.Instance(this.mod, washImports(this.mod)).exports, m.group, m.rest, m.hs);
      this.p.set(m.par);
      if (m.at) this.p.seek(Math.min(m.at, this.p.frames - 1));
      this.qn = 0; this.on = true;
    } else if (!this.p) return;
    else if (m.op === "par") this.p.set(m.par);
    else if (m.op === "seek") { this.p.seek(Math.min(m.at, this.p.frames - 1)); this.qn = 0; }
    else if (m.op === "stop") this.on = false;
  }

  process(_, outputs) {
    try { return this.play(outputs); } catch (e) { this.on = false; this.port.postMessage({ error: String(e.message || e) }); return true; }
  }
  play(outputs) {
    const out = outputs[0], n = out[0].length, [l, r] = this.q;
    if (!this.on) return true;
    while (this.qn < n) {
      const o = this.p.run();
      for (let i = 0; i < N; i++) {
        const a = o[2 * i] / 32768, b = o[2 * i + 1] / 32768;
        l[this.qn + i] = a; r[this.qn + i] = b;
        if (Math.abs(a) > this.peak[0]) this.peak[0] = Math.abs(a);
        if (Math.abs(b) > this.peak[1]) this.peak[1] = Math.abs(b);
      }
      this.qn += N;
      // a fault: the mix one value, off zero, for half a second (a window at its rail): said, not played on
      this.stuck = o[0] && o.every((v) => v === o[0]) ? this.stuck + 1 : 0;
      if (this.stuck > 25) { this.on = false; this.port.postMessage({ error: "the wash ran to its limit and went silent" }); return true; }
      if (this.p.pos >= this.p.frames) this.p.seek(0);
      if (++this.k % 2 === 0) { this.port.postMessage({ pos: this.p.pos, peak: this.peak }); this.peak = [0, 0]; }
    }
    out[0].set(l.subarray(0, n));
    if (out[1]) out[1].set(r.subarray(0, n));
    this.qn -= n;
    l.copyWithin(0, n, n + this.qn); r.copyWithin(0, n, n + this.qn);
    return true;
  }
}

registerProcessor("sp1ll-wash", Wash);
