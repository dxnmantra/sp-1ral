// SPDX-License-Identifier: Apache-2.0
// The studio's preview: an AudioWorklet that runs the device's engine (render.wasm through live.mjs) block by
// block in real time. The page (preview.mjs) talks to it over the port:
//   { op: "load", wasm (bytes, the first time), image, tune, wash (a set record's first block: the wash's layer, or none), at, faders, loop: [a, b] | null } start at frame at
//   { op: "key", k, down } { op: "fader", n, v } { op: "header", h } (chains, macros: playback runs on)
//   { op: "loop", loop } { op: "stop" }
// and hears back, every ~50 ms: { stat (live.mjs stat()), peak: [l, r] (0..1) } and { ended } once the song is over. The engine's 2 ms blocks are queued into the
// render quanta; a context not at 48 kHz gets them linearly resampled.
import { Live, BLOCK_FRAMES } from "./live.mjs";

const RATE = 48000, REPORT = 25; // blocks between reports

class Preview extends AudioWorkletProcessor {
  constructor() {
    super();
    this.mod = null; this.live = null; this.on = false;
    this.q = [new Float32Array(1024), new Float32Array(1024)]; this.qn = 0; // engine frames not yet played
    this.ph = 0; // resampler phase into q
    this.peak = [0, 0]; this.k = 0;
    this.port.onmessage = ({ data: m }) => this.msg(m);
  }

  msg(m) {
    if (m.op === "load") {
      if (m.wasm) this.mod = new WebAssembly.Module(m.wasm);
      const faders = this.live?.faders;
      // a song that plays, loaded again (an edit packed, a seek): on at the song speed's step and with the cuts it has
      const keep = this.on && this.live ? this.live.stat() : null;
      this.live = new Live(this.mod, m.image, m.tune);
      this.live.wash = m.wash || null;
      this.live.set = m.set || null;
      if (m.faders || faders) this.live.faders = [...(m.faders || faders)];
      this.loop = m.loop || null; this.frames = m.frames;
      this.qn = 0; this.ph = 0;
      this.on = this.live.begin(m.at || 0, keep) === 0;
      this.pos = m.at || 0;
      this.n = m.n || 0; // (the load the reports are from: the page counts them)
      if (!this.on) this.port.postMessage({ error: "not a song" });
    } else if (!this.live) return;
    else if (m.op === "key") this.live.key(m.k, m.down);
    else if (m.op === "fader") this.live.fader(m.n, m.v);
    else if (m.op === "header") this.port.postMessage({ reloaded: this.live.header(m.h) });
    else if (m.op === "loop") this.loop = m.loop;
    else if (m.op === "stop") this.on = false;
  }

  /** One engine block into the queue (and the loop / the end checked). */
  block() {
    const o = this.live.step();
    const [l, r] = this.q;
    for (let i = 0; i < BLOCK_FRAMES; i++) {
      const a = o[2 * i] / 32768, b = o[2 * i + 1] / 32768;
      l[this.qn] = a; r[this.qn++] = b;
      if (Math.abs(a) > this.peak[0]) this.peak[0] = Math.abs(a);
      if (Math.abs(b) > this.peak[1]) this.peak[1] = Math.abs(b);
    }
    this.pos += BLOCK_FRAMES; // the song plays at its own tempo: a frame a frame
    if (this.loop && this.pos >= this.loop[1]) { this.live.begin(this.loop[0], this.live.stat()); this.pos = this.loop[0]; } // (the loop's start: begun again, as it is played)
    if (++this.k % REPORT) return;
    const stat = this.live.stat();
    this.pos = stat.pos;
    this.port.postMessage({ stat, peak: this.peak, n: this.n });
    this.peak = [0, 0];
    if (stat.pos >= this.frames || !stat.playing) { this.on = false; this.port.postMessage({ ended: true, stat, n: this.n }); }
  }

  process(_, outputs) {
    const out = outputs[0], n = out[0].length, step = RATE / sampleRate;
    if (!this.on) return true;
    const need = Math.ceil(this.ph + n * step) + 1;
    while (this.on && this.qn < need) this.block();
    if (this.qn < need) return true;
    const [l, r] = this.q;
    for (let i = 0; i < n; i++, this.ph += step) {
      const j = this.ph | 0, f = this.ph - j;
      out[0][i] = l[j] + (l[j + 1] - l[j]) * f;
      if (out[1]) out[1][i] = r[j] + (r[j + 1] - r[j]) * f;
    }
    const used = this.ph | 0;
    this.ph -= used; this.qn -= used;
    l.copyWithin(0, used, used + this.qn); r.copyWithin(0, used, used + this.qn);
    return true;
  }
}

registerProcessor("sp1ll-preview", Preview);
