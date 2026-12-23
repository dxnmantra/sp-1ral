// SPDX-License-Identifier: Apache-2.0
// The wash's audition: an AudioWorklet that runs the wash player (wash.mjs WashPlayer -> render.wasm) on a song's
// stems in real time, at the engine's rate (the context's). The page (washpanel.mjs) talks to it over the port:
//   { op: "load", wasm (bytes, the first time), stems ([Int16Array], interleaved), group, mute (masks), hs, par, at } start at frame at
//   { op: "par", par } the settings as they are now (levels, fader, devices: heard from the next run on)
//   { op: "mix", group, mute } the stems in the wash and the muted ones, as they are now
//   { op: "seek", at } a short fade out, the move, a fade in   { op: "speed", r } the read rate (the pitch goes with it, as a tape's)
//   { op: "stop" }
// and hears back about 12 times a second: { pos, peak: [l, r] }. The song loops.
import { WashPlayer, washImports, N } from "./wash.mjs";

const QN = 2 * N + 4096, FADE = 1 / 160; // the queue (a run and the most a quantum reads at x 2); a seek's fade, a step a frame

class Wash extends AudioWorkletProcessor {
  constructor() {
    super();
    this.mod = null; this.p = null; this.on = false;
    this.q = [new Float32Array(QN), new Float32Array(QN)]; this.qn = 0;
    this.ph = 0; this.r = 1; this.g = 1; this.gd = 0; this.to = null;
    this.n = 0; this.ton = 0; // the move (a load, a seek: the page counts them) the position is from; the one a seek on its way is
    this.peak = [0, 0]; this.k = 0; this.stuck = 0;
    // (a message that cannot be taken, a load above all: said to the page, which then drops this node and starts whole)
    this.port.onmessage = ({ data: m }) => { try { this.msg(m); } catch (e) { this.on = false; this.p = null; this.port.postMessage({ error: String(e.message || e) }); } };
  }

  msg(m) {
    if (m.op === "load") {
      if (m.wasm) this.mod = new WebAssembly.Module(m.wasm);
      this.p = new WashPlayer(new WebAssembly.Instance(this.mod, washImports(this.mod)).exports, null, null, m.hs);
      this.p.mix(m.stems, m.group, m.mute, m.amt);
      this.p.set(m.par);
      if (m.at) this.p.seek(Math.min(m.at, this.p.frames - 1));
      this.qn = 0; this.ph = 0; this.g = 0; this.gd = FADE; this.to = null; this.on = true; this.n = m.n || 0;
    } else if (!this.p) return;
    else if (m.op === "par") this.p.set(m.par);
    else if (m.op === "mix") this.p.mix(this.p.stems, m.group, m.mute, m.amt);
    else if (m.op === "seek") { this.to = Math.max(0, Math.min(m.at, this.p.frames - 1)); this.ton = m.n || 0; this.gd = -FADE; }
    else if (m.op === "speed") this.r = Math.max(0.25, Math.min(2, +m.r || 1));
    else if (m.op === "stop") this.on = false;
  }

  process(_, outputs) {
    try { return this.play(outputs); } catch (e) { this.on = false; this.port.postMessage({ error: String(e.message || e) }); return true; }
  }
  play(outputs) {
    const out = outputs[0], n = out[0].length, [l, r] = this.q;
    if (!this.on) return true;
    if (this.to !== null && this.g <= 0) { this.p.seek(this.to); this.to = null; this.n = this.ton; this.qn = 0; this.ph = 0; this.gd = FADE; } // silent: the move
    const need = Math.min(QN - N, Math.floor(this.ph + n * this.r) + 2);
    while (this.qn < need) {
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
      if (++this.k % 2 === 0) { this.port.postMessage({ pos: this.p.pos, peak: this.peak, n: this.n }); this.peak = [0, 0]; }
    }
    for (let i = 0; i < n; i++) { // the queue read at the speed (between two frames: a line), under the fade
      const j = Math.floor(this.ph), f = this.ph - j;
      out[0][i] = this.g * (l[j] + f * (l[j + 1] - l[j]));
      if (out[1]) out[1][i] = this.g * (r[j] + f * (r[j + 1] - r[j]));
      this.ph += this.r;
      this.g = Math.max(0, Math.min(1, this.g + this.gd));
    }
    const used = Math.min(this.qn, Math.floor(this.ph));
    this.ph -= used; this.qn -= used;
    l.copyWithin(0, used, used + this.qn); r.copyWithin(0, used, used + this.qn);
    return true;
  }
}

registerProcessor("sp1ll-wash", Wash);
