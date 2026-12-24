// SPDX-License-Identifier: Apache-2.0
// The studio's preview engine: render.wasm's live API (apps/sp-1ll/render/render.c sp1ll_live_*) playing one packed
// song image (packSong's bytes, block 0 the header) as the device plays it, keys and faders as they come, a 2 ms
// block (96 stereo 48 kHz frames) a step. No DOM: the preview worklet and the node tests import it.
export const K = { t1: 0, t2: 1, t3: 2, t4: 3, play: 4, rwd: 5, fwd: 6, vdn: 7, vup: 8, fn: 9 }; // engine.h enum eng_key
export const BLOCK_FRAMES = 96;
const PREROLL = 48; // blocks stopped before play: the voices' rings fill (reads are served at once)
// which rule a refusal (the double flash) met: engine.h ENG_NK_*
export const NACK_WHY = ["", "over the cpu budget", "the card's read rate is full", "no free voice", "a song, scene or jam is missing or still loading",
  "the jam pool or the take is full", "the effect is busy elsewhere", "the cpu guard took it", "not while things stand as they do", "nothing there",
  "the end of its range", "the app"];
/** A refusal in words: k = stat().nack, cap and playing (the model after it) = the same stat's cap and model. */
export function nackText(k, cap, playing) {
  const cpu = k.ask ? `: ${k.ask} of ${cap} asked, ${playing} playing` : "";
  return `${NACK_WHY[k.why] || `rule ${k.why}`}${cpu}${["", " (a wash move, no stem gone yet)", " (a wash move on its way)"][k.wash] || ""}`;
}

export class Live {
  /** mod: render.wasm as a WebAssembly.Module; image: the packed song (Uint8Array); tune: a tuning record
   *  (tune.mjs pack) or null for the defaults. */
  constructor(mod, image, tune = null) {
    this.image = image; this.tune = tune;
    this.x = new WebAssembly.Instance(mod, { env: { sp1ll_card_read: (a, n, dst) => {
      if ((a + n) * 512 > this.image.length) return 1;
      this.reads.push(a); if (this.reads.length > 32) this.reads.shift(); // (the last blocks read: which of the image's tracks are playing)
      new Uint8Array(this.x.memory.buffer, dst, n * 512).set(this.image.subarray(a * 512, (a + n) * 512));
      return 0;
    } } }).exports;
    this.faders = [1023, 1023, 1023, 1023];
    this.reads = [];
  }

  /** Start at 48 kHz song frame `at` (whole stem blocks), the faders where they are; the next step is the first
   *  played block. 0, or < 0 (not a song). */
  begin(at = 0, keep = null) {
    const x = this.x, buf = x.sp1ll_live_buf(), t = this.tune && this.tune.length <= 512 ? this.tune : null;
    if (t) new Uint8Array(x.memory.buffer, buf, 512).set(t);
    const rc = x.sp1ll_live_begin(0, this.image.length / 512, Math.max(0, Math.floor(at)), t ? buf : 0, t ? t.length : 0);
    if (rc) return rc;
    if (this.wash?.length === 512) { new Uint8Array(x.memory.buffer, buf, 512).set(this.wash); x.sp1ll_live_wash(buf); } // the wash's layer as the set has it
    // the whole set as the device takes it (its first block: the pad mode, the lanes), and this run's cap in percent
    // (0: the tuning record's): the summary's processor check (summary.mjs)
    if (this.set?.length === 512) { new Uint8Array(x.memory.buffer, buf, 512).set(this.set); x.sp1ll_live_set(buf, this.pct || 0); }
    this.faders.forEach((v, i) => x.sp1ll_live_ev(2, i, v));
    if (keep) this.carry(keep);
    for (let i = 0; i < PREROLL; i++) x.sp1ll_live_next();
    this.held = this.stat().refused; // the preroll out of the cycle mean; the load's refusals kept for the next stat
    x.sp1ll_live_ev(1, K.play, 1);
    this.up = true; // play's key-up after the first block
    this.early = [];
    return 0;
  }

  // (a key that comes while the begin's own Play is still down waits for its release: under a held Play, Function is no layer)
  key(k, down) { if (this.up) this.early.push([k, down]); else this.x.sp1ll_live_ev(1, k, down ? 1 : 0); }
  fader(n, v) { this.faders[n] = v = Math.max(0, Math.min(1023, Math.round(v))); this.x.sp1ll_live_ev(2, n, v); }

  /** A new header (512 B) for the same audio: the chains and macros that changed reload, playback runs on. */
  header(h) {
    const x = this.x, buf = x.sp1ll_live_buf();
    new Uint8Array(x.memory.buffer, buf, 512).set(h.subarray(0, 512));
    this.image.set(h.subarray(0, 512), 0);
    return x.sp1ll_live_hdr(buf);
  }

  /** What a song loaded again takes with it (keep: a stat()'s speed and cut), put on the engine by the keys a hand would
   *  press, before play: the song speed's steps (stopped, a step is taken at once) and the slots cut. */
  carry(keep) {
    const x = this.x, tap = (k) => { x.sp1ll_live_ev(1, k, 1); x.sp1ll_live_next(); x.sp1ll_live_ev(1, k, 0); x.sp1ll_live_next(); };
    for (let n = 0; n < 4; n++) if (keep.cut >> n & 1) tap(n); // (the cuts first: after function, a set may have the track keys on something else)
    // (a chord set, or no set: the rocker with function is the chords', no key steps the speed there. Set byte 164: 0 the default, 1 chords)
    const chords = !(this.set?.length === 512) || this.set[164] < 2;
    if (keep.speed && !chords) {
      x.sp1ll_live_ev(1, K.fn, 1); x.sp1ll_live_next();
      for (let i = 0; i < Math.abs(keep.speed); i++) tap(keep.speed < 0 ? K.rwd : K.fwd);
      x.sp1ll_live_ev(1, K.fn, 0); x.sp1ll_live_next();
    }
  }

  /** One block: a view of 192 int16 (interleaved stereo) valid until the next call. */
  step() {
    const x = this.x;
    x.sp1ll_live_next();
    if (this.up) { this.up = false; x.sp1ll_live_ev(1, K.play, 0); for (const [k, down] of this.early) this.key(k, down); }
    return new Int16Array(x.memory.buffer, x.sp1ll_render_out(), 192);
  }

  /** { pos (48 kHz song frame), model, cap, mean (cycles a frame since the last call), nacks, refusals, playing, hs,
   *  forced (song speed steps landed with a stem not read ahead: expected 0), leds (8 x 0..1023), blocks, refused (bit 5 x slot + node, 4 = the split), wash, washTo (4 x a level),
   *  nack (the last refusal: why = its rule, NACK_WHY; ask = the cycles asked when the cap refused, else 0;
   *  wash = inside a wash move, 1 or 2; line = where in engine.c) }. */
  stat() {
    const s = new Uint32Array(this.x.memory.buffer, this.x.sp1ll_live_stat(), 24);
    const refused = s[17] | (this.held || 0);
    this.held = 0;
    return { reads: [...this.reads], speed: s[21] - 3, cut: s[22], forced: s[23], pos: s[0], model: s[1], cap: s[2], mean: s[3], nacks: s[4], refusals: s[5], playing: !!s[6], hs: s[7],
      leds: [...s.subarray(8, 16)], blocks: s[16], refused, nack: { why: s[19] & 15, wash: s[19] >>> 4 & 3, line: s[19] >>> 8, ask: s[20] },
      // the baked wash: the level each slot's voice reads (0: its stem; -1: none), and the one it crossfades to (-1: none)
      wash: [0, 1, 2, 3].map((n) => ((s[18] >>> (4 * n) & 15) + 1 & 15) - 1), washTo: [0, 1, 2, 3].map((n) => ((s[18] >>> (16 + 4 * n) & 15) + 1 & 15) - 1) };
  }
}
