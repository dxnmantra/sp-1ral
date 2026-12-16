// Sound for the console doom (doomterm.mjs). Effects: the WAD's DMX lumps (8-bit PCM) played with
// Web Audio, per channel, with doom's volume (0-127) and separation (0 left .. 254 right).
// Music: the engine hands over MIDI (MUS converted by mus2mid); a small synth plays it: square/saw/
// triangle by instrument family, noise and a sine kick for drums. Not a General MIDI wavetable.

/** DMX sound lump -> { rate, samples (Float32 -1..1) } or null. */
export function dmx(bytes) {
  if (bytes.length < 8 || bytes[0] !== 3 || bytes[1] !== 0) return null;
  const rate = bytes[2] | (bytes[3] << 8);
  const n = (bytes[4] | (bytes[5] << 8) | (bytes[6] << 16) | (bytes[7] << 24)) >>> 0;
  // 16 padding bytes each side of the samples (as doom's own mixer skips them)
  const start = 8 + 16, len = Math.min(n - 32, bytes.length - start);
  if (len <= 0 || rate < 4000) return null;
  const samples = new Float32Array(len);
  for (let i = 0; i < len; i++) samples[i] = (bytes[start + i] - 128) / 128;
  return { rate, samples };
}

/** Format 0/1 MIDI -> { events: [{t (s), ch, type, a, b}], length (s) }, tempo changes applied. */
export function parseMidi(b) {
  const u32 = (i) => ((b[i] << 24) | (b[i + 1] << 16) | (b[i + 2] << 8) | b[i + 3]) >>> 0;
  if (String.fromCharCode(...b.slice(0, 4)) !== "MThd") return null;
  const ntrk = (b[10] << 8) | b[11], div = (b[12] << 8) | b[13];
  const raw = []; // {tick, ch, type, a, b} or {tick, tempo}
  let p = 8 + u32(4);
  for (let t = 0; t < ntrk && p + 8 <= b.length; t++) {
    const end = p + 8 + u32(p + 4);
    let i = p + 8, tick = 0, run = 0;
    const vlq = () => { let v = 0, c; do { c = b[i++]; v = (v << 7) | (c & 127); } while (c & 128 && i < end); return v; };
    while (i < end) {
      tick += vlq();
      let st = b[i];
      if (st & 128) i++; else st = run;
      if (st === 0xff) {
        const type = b[i++], len = vlq();
        if (type === 0x51) raw.push({ tick, tempo: (b[i] << 16) | (b[i + 1] << 8) | b[i + 2] });
        if (type === 0x2f) break;
        i += len;
      } else if (st === 0xf0 || st === 0xf7) {
        i += vlq();
      } else {
        run = st;
        const type = st >> 4, ch = st & 15, a = b[i++], two = type !== 0xc && type !== 0xd;
        raw.push({ tick, ch, type, a, b: two ? b[i++] : 0 });
      }
    }
    p = end;
  }
  raw.sort((x, y) => x.tick - y.tick);
  let tempo = 500000, lastTick = 0, sec = 0;
  const events = [];
  for (const e of raw) {
    sec += ((e.tick - lastTick) * tempo) / div / 1e6;
    lastTick = e.tick;
    if (e.tempo) tempo = e.tempo; else events.push({ t: sec, ch: e.ch, type: e.type, a: e.a, b: e.b });
  }
  return { events, length: sec };
}

export function createDoomAudio() {
  const ac = new AudioContext();
  const sfxOut = new GainNode(ac, { gain: 0.8 }), musOut = new GainNode(ac, { gain: 0.35 });
  sfxOut.connect(ac.destination);
  musOut.connect(ac.destination);
  const buffers = new Map(), chans = new Map();
  const pan = (sep) => Math.max(-1, Math.min(1, (sep - 127) / 127));

  const sfx = {
    onSfx(ch, lump, bytes, vol, sep) {
      sfx.onSfxStop(ch);
      let buf = buffers.get(lump);
      if (buf === undefined) {
        const d = dmx(bytes);
        buf = d ? new AudioBuffer({ length: d.samples.length, sampleRate: d.rate, numberOfChannels: 1 }) : null;
        if (buf) buf.copyToChannel(d.samples, 0);
        buffers.set(lump, buf);
      }
      if (!buf) return;
      const src = new AudioBufferSourceNode(ac, { buffer: buf });
      const g = new GainNode(ac, { gain: vol / 127 }), p = new StereoPannerNode(ac, { pan: pan(sep) });
      src.connect(g).connect(p).connect(sfxOut);
      src.onended = () => { if (chans.get(ch)?.src === src) chans.delete(ch); };
      chans.set(ch, { src, g, p });
      src.start();
    },
    onSfxParams(ch, vol, sep) {
      const c = chans.get(ch);
      if (c) { c.g.gain.value = vol / 127; c.p.pan.value = pan(sep); }
    },
    onSfxStop(ch) {
      const c = chans.get(ch);
      if (c) { chans.delete(ch); try { c.src.stop(); } catch {} }
    },
    onSfxPlaying: (ch) => chans.has(ch),
  };

  // ---- music ----
  let song = null, loop = false, t0 = 0, next = 0, timer = 0, paused = false, pauseAt = 0;
  const voices = new Map(); // "ch:note" -> {osc, g}
  const prog = new Array(16).fill(0), vol = new Array(16).fill(100);
  const noise = new AudioBuffer({ length: ac.sampleRate, sampleRate: ac.sampleRate });
  noise.getChannelData(0).forEach((_, i, a) => { a[i] = Math.random() * 2 - 1; });
  const wave = (p) => (p >= 32 && p < 40 ? "sawtooth" : p >= 88 && p < 104 ? "triangle" : "square");

  function noteOn(t, ch, note, vel) {
    const amp = (vel / 127) * (vol[ch] / 127) * 0.18;
    if (ch === 9) { // drums: low notes a sine kick, the rest filtered noise
      const g = new GainNode(ac, { gain: 0 });
      g.connect(musOut);
      if (note <= 36) {
        const o = new OscillatorNode(ac, { type: "sine", frequency: 120 });
        o.frequency.exponentialRampToValueAtTime(40, t + 0.15);
        o.connect(g); o.start(t); o.stop(t + 0.2);
      } else {
        const s = new AudioBufferSourceNode(ac, { buffer: noise });
        const f = new BiquadFilterNode(ac, { type: note < 45 ? "bandpass" : "highpass", frequency: note < 45 ? 1500 : 6000 });
        s.connect(f).connect(g); s.start(t); s.stop(t + 0.2);
      }
      g.gain.setValueAtTime(amp * 2, t);
      g.gain.exponentialRampToValueAtTime(0.001, t + (note <= 36 ? 0.18 : 0.12));
      return;
    }
    noteOff(t, ch, note);
    const o = new OscillatorNode(ac, { type: wave(prog[ch]), frequency: 440 * 2 ** ((note - 69) / 12) });
    const g = new GainNode(ac, { gain: 0 });
    o.connect(g).connect(musOut);
    g.gain.setValueAtTime(0, t);
    g.gain.linearRampToValueAtTime(amp, t + 0.01);
    g.gain.setTargetAtTime(amp * 0.6, t + 0.01, 0.2);
    o.start(t);
    voices.set(`${ch}:${note}`, { o, g });
  }
  function noteOff(t, ch, note) {
    const v = voices.get(`${ch}:${note}`);
    if (!v) return;
    voices.delete(`${ch}:${note}`);
    v.g.gain.cancelScheduledValues(t);
    v.g.gain.setTargetAtTime(0, t, 0.04);
    v.o.stop(t + 0.3);
  }
  function silence() {
    for (const [k, v] of voices) { try { v.o.stop(); } catch {} voices.delete(k); }
  }
  function pump() { // schedule what falls in the next 0.25 s
    if (!song || paused) return;
    const horizon = ac.currentTime + 0.25;
    while (next < song.events.length && t0 + song.events[next].t < horizon) {
      const e = song.events[next++], t = Math.max(ac.currentTime, t0 + e.t);
      if (e.type === 0x9 && e.b > 0) noteOn(t, e.ch, e.a, e.b);
      else if (e.type === 0x8 || e.type === 0x9) noteOff(t, e.ch, e.a);
      else if (e.type === 0xc) prog[e.ch] = e.a;
      else if (e.type === 0xb && e.a === 7) vol[e.ch] = e.b;
      else if (e.type === 0xb && (e.a === 120 || e.a === 123)) silence();
    }
    if (next >= song.events.length && ac.currentTime > t0 + song.length) {
      if (loop) { t0 = ac.currentTime + 0.05; next = 0; } else { song = null; silence(); }
    }
  }
  const music = {
    onMusic(bytes, looping) {
      music.onMusicStop();
      song = parseMidi(bytes);
      if (!song) return;
      loop = looping; paused = false; next = 0; t0 = ac.currentTime + 0.1;
      prog.fill(0); vol.fill(100);
      timer = setInterval(pump, 50);
    },
    onMusicStop() { clearInterval(timer); song = null; silence(); },
    onMusicVolume(v) { musOut.gain.value = (v / 127) * 0.35; },
    onMusicPause(p) {
      if (p === paused || !song) return;
      paused = p;
      if (p) { pauseAt = ac.currentTime; silence(); } else t0 += ac.currentTime - pauseAt;
    },
    onMusicPlaying: () => !!song,
  };

  return { ...sfx, ...music, close() { music.onMusicStop(); ac.close(); } };
}
