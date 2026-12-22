// SPDX-License-Identifier: Apache-2.0
// sp-1ll tempo, downbeat and key detection. Pure functions on mono Float32Array at 48 kHz; the
// worker runs them, node tests call them directly.
//   tempo: spectral flux (21.3 ms hop at 12 kHz), autocorrelation tempogram over 60-200 BPM
//          with a log-normal prior at 120, comb refinement; then the grid (tempo and phase)
//          fitted to the onsets of the whole song
//   downbeat: low-band (< 150 Hz) energy per beat phase over 4 phases
//   key: chroma (65 Hz - 2 kHz) against the Krumhansl-Kessler profiles, 24 keys, top 2

const SR = 12000, DEC = 4;           // analysis rate: 48 kHz / 4
const N = 512, HOP = 256;            // onset frames: 42.7 ms window, 21.3 ms hop
const HOP_S = HOP / SR;

/** 48 kHz -> 12 kHz (4-sample box average; a crude low-pass, enough for onsets and chroma). */
export function decimate(x) {
  const out = new Float32Array(Math.floor(x.length / DEC));
  for (let i = 0, j = 0; i < out.length; i++, j += DEC) out[i] = (x[j] + x[j + 1] + x[j + 2] + x[j + 3]) * 0.25;
  return out;
}

// in-place radix-2 complex FFT
function fft(re, im) {
  const n = re.length;
  for (let i = 1, j = 0; i < n; i++) {
    let bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) { [re[i], re[j]] = [re[j], re[i]]; [im[i], im[j]] = [im[j], im[i]]; }
  }
  for (let len = 2; len <= n; len <<= 1) {
    const a = -2 * Math.PI / len, wr = Math.cos(a), wi = Math.sin(a);
    for (let i = 0; i < n; i += len) {
      let cr = 1, ci = 0;
      for (let k = 0; k < len / 2; k++) {
        const p = i + k, q = p + len / 2;
        const tr = re[q] * cr - im[q] * ci, ti = re[q] * ci + im[q] * cr;
        re[q] = re[p] - tr; im[q] = im[p] - ti; re[p] += tr; im[p] += ti;
        const t = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = t;
      }
    }
  }
}

/** Magnitude spectra of x (12 kHz) with a Hann window: calls fn(frameIndex, mag). */
function spectra(x, n, hop, fn) {
  const w = new Float32Array(n).map((_, i) => 0.5 - 0.5 * Math.cos(2 * Math.PI * i / n));
  const re = new Float64Array(n), im = new Float64Array(n), mag = new Float64Array(n / 2 + 1);
  for (let f = 0, s = 0; s + n <= x.length; f++, s += hop) {
    for (let i = 0; i < n; i++) { re[i] = x[s + i] * w[i]; im[i] = 0; }
    fft(re, im);
    for (let k = 0; k <= n / 2; k++) mag[k] = Math.hypot(re[k], im[k]);
    fn(f, mag);
  }
}

/** Onset strength (half-wave rectified log spectral flux, local mean removed) + low-band energy. */
export function onsets(x12) {
  const frames = Math.max(0, Math.floor((x12.length - N) / HOP) + 1);
  const flux = new Float32Array(frames), low = new Float32Array(frames);
  let prev = new Float64Array(N / 2 + 1);
  const lowBin = Math.round(150 * N / SR);
  spectra(x12, N, HOP, (f, mag) => {
    let s = 0, e = 0;
    for (let k = 1; k <= N / 2; k++) {
      const l = Math.log1p(1000 * mag[k]), d = l - prev[k];
      if (d > 0) s += d;
      prev[k] = l;
      if (k <= lowBin) e += mag[k] * mag[k];
    }
    flux[f] = s; low[f] = e;
  });
  const W = Math.round(0.5 / HOP_S), o = new Float32Array(frames), sum = new Float64Array(frames + 1);
  for (let i = 0; i < frames; i++) sum[i + 1] = sum[i] + flux[i];
  for (let i = 0; i < frames; i++) { // minus the centered 1 s mean
    const lo = Math.max(0, i - W), hi = Math.min(frames, i + W + 1);
    o[i] = Math.max(0, flux[i] - (sum[hi] - sum[lo]) / (hi - lo));
  }
  return { o, low };
}

function autocorr(o, maxLag) {
  const r = new Float64Array(maxLag + 2);
  for (let l = 0; l <= maxLag + 1; l++) { let s = 0; for (let i = l; i < o.length; i++) s += o[i] * o[i - l]; r[l] = s / (o.length - l || 1); }
  return r;
}
const at = (r, lag) => { const i = Math.floor(lag), f = lag - i; return i + 1 < r.length ? r[i] * (1 - f) + r[i + 1] * f : 0; };
const prior = (bpm) => Math.exp(-0.5 * (Math.log2(bpm / 120) / 0.9) ** 2);
// comb score: autocorrelation at 1..4 periods
const comb = (r, bpm) => { const lag = 60 / (bpm * HOP_S); let s = 0; for (let k = 1; k <= 4; k++) s += at(r, k * lag) / k; return s; };

/** Tempo in BPM from onset strength o (0 if there is nothing to track). */
export function tempo(o) {
  const r = autocorr(o, Math.ceil(4 * 60 / (60 * HOP_S)) + 2);
  let best = 0, bpm = 0;
  for (let b = 60; b <= 200; b += 0.5) { const s = comb(r, b) * prior(b); if (s > best) { best = s; bpm = b; } }
  if (!best) return 0;
  for (let b = bpm - 0.5, top = 0; b <= bpm + 0.5; b += 0.01) { const s = comb(r, b) * prior(b); if (s > top) { top = s; bpm = Math.round(b * 100) / 100; } }
  return bpm;
}

const HARMONICS = [1, 2, 4]; // the beat, its half and its quarter: the finer ones tell the tempo, the beat tells the phase
/** The grid that fits the onsets of the whole song: of the tempos within 1.5 % of `bpm`, the one whose beat rate and
 *  its harmonics are strongest in the onset strength over all of it (a tempo taken from a few beats' spacing is off by
 *  a part in some hundreds: a beat's length over a song). -> { bpm (to 0.01), phase (onset frames, the first beat, fractional) } */
export function fitGrid(o, bpm) {
  const on = [];
  for (let t = 0; t < o.length; t++) if (o[t] > 0) on.push(t);
  /** The onset strength's component at k beats a period P: [re, im]. */
  const part = (P, k) => { let re = 0, im = 0; const w = 2 * Math.PI * k / P; for (const t of on) { re += o[t] * Math.cos(w * t); im += o[t] * Math.sin(w * t); } return [re, im]; };
  const score = (b) => { const P = 60 / (b * HOP_S); return HARMONICS.reduce((a, k) => a + Math.hypot(...part(P, k)), 0); };
  const best = (from, to, step) => { let top = -1, at = from; for (let b = from; b <= to + step / 2; b += step) { const s = score(b); if (s > top) { top = s; at = b; } } return at; };
  const coarse = best(bpm * 0.985, bpm * 1.015, 0.01), fit = Math.round(best(coarse - 0.01, coarse + 0.01, 0.001) * 1000) / 1000;
  const P = 60 / (fit * HOP_S), parts = HARMONICS.map((k) => part(P, k));
  let phase = 0, top = -Infinity;
  for (let i = 0; i < 512; i++) { // where in the period the parts agree most
    const f = P * i / 512, s = HARMONICS.reduce((a, k, j) => a + parts[j][0] * Math.cos(2 * Math.PI * k * f / P) + parts[j][1] * Math.sin(2 * Math.PI * k * f / P), 0);
    if (s > top) { top = s; phase = f; }
  }
  // the studio keeps a tempo to 0.01 BPM: that tempo's grid is laid on the fitted one at the middle of the song, so what
  // the rounding costs (0.005 BPM at most: 15 ms over 5 minutes at 100 BPM) is halved and shared between its ends
  const bpm2 = Math.round(fit * 100) / 100, P2 = 60 / (bpm2 * HOP_S), mid = Math.floor(o.length / 2 / P);
  return { bpm: bpm2, phase: ((phase + mid * (P - P2)) % P2 + P2) % P2 };
}

/** The low-band energy on a beat (its frame and the two after). */
const lowOn = (low, b) => { let s = 0; for (let k = Math.round(b); k < Math.min(low.length, Math.round(b) + 3); k++) s += low[k]; return s; };
/** Index 0..bpb-1 of the beat phase with the most low-band energy. */
export function downbeatPhase(low, beats, bpb = 4) {
  const e = new Float64Array(bpb);
  beats.forEach((b, i) => { e[i % bpb] += lowOn(low, b); });
  return e.indexOf(Math.max(...e));
}

// Krumhansl-Kessler key profiles (major, minor), tonic first
const KK_MAJ = [6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88];
const KK_MIN = [6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17];
function pearson(a, b) {
  const ma = a.reduce((s, x) => s + x, 0) / 12, mb = b.reduce((s, x) => s + x, 0) / 12;
  let n = 0, da = 0, db = 0;
  for (let i = 0; i < 12; i++) { n += (a[i] - ma) * (b[i] - mb); da += (a[i] - ma) ** 2; db += (b[i] - mb) ** 2; }
  return da && db ? n / Math.sqrt(da * db) : 0;
}

/** Chroma (12, from c) of x (12 kHz). */
export function chroma(x12) {
  const n = 4096, c = new Float64Array(12), pc = new Int8Array(n / 2 + 1).fill(-1);
  for (let k = 1; k <= n / 2; k++) {
    const f = k * SR / n;
    if (f >= 65 && f <= 2000) pc[k] = ((Math.round(12 * Math.log2(f / 440)) + 9) % 12 + 12) % 12;
  }
  spectra(x12, n, n, (_, mag) => { for (let k = 1; k <= n / 2; k++) if (pc[k] >= 0) c[pc[k]] += mag[k]; });
  return c;
}

/** The keys ranked: [{ key (tonic | 0x80 minor), r }] best first. */
export function keys(c) {
  const out = [];
  for (let t = 0; t < 12; t++) {
    const rot = (p) => Array.from({ length: 12 }, (_, i) => p[(i - t + 12) % 12]);
    out.push({ key: t, r: pearson(c, rot(KK_MAJ)) }, { key: t | 0x80, r: pearson(c, rot(KK_MIN)) });
  }
  return out.sort((a, b) => b.r - a.r);
}

/**
 * Everything the page shows. rhythm: drums stem (else the mix), harm: bass + other + vocals
 * (else the mix); both mono 48 kHz. Times in 48 kHz frames.
 * -> { bpm, beats: [frame], downbeat: frame, beats_per_bar, keys: [top 2], key, key_conf }
 */
export function detect(rhythm, harm, bpb = 4) {
  const { o, low } = onsets(decimate(rhythm));
  let bpm = tempo(o), beats = [], downbeat = 0;
  if (bpm) {
    const g = fitGrid(o, bpm), P = 60 / (g.bpm * HOP_S), bt = [], loud = 0.1 * o.reduce((a, v) => Math.max(a, v), 0);
    for (let b = g.phase; b < o.length; b += P) bt.push(b);
    // the onsets' beat may be the off-beat (a hat is a stronger onset than a kick): the beat is where the low end is
    if (bt.reduce((a, b) => a + lowOn(low, b + P / 2) - lowOn(low, b), 0) > 0) { bt.forEach((b, i) => { bt[i] = b + P / 2; }); if (bt[0] >= P) bt.unshift(bt[0] - P); }
    bpm = g.bpm;
    const ph = downbeatPhase(low, bt, bpb), first = o.findIndex((v) => v > loud); // the first downbeat with music on it
    beats = bt.map((b) => Math.round((b * HOP + N / 2) * DEC)); // a frame's onset sits about mid-window
    downbeat = beats.find((_, i) => i % bpb === ph && bt[i] >= first - P / 2) ?? 0;
  }
  const k = keys(chroma(decimate(harm)));
  const conf = Math.max(0, Math.min(254, Math.round(254 * Math.max(0, k[0].r))));
  return { bpm, beats, downbeat, beats_per_bar: bpb, keys: k.slice(0, 2), key: k[0].key, key_conf: conf };
}
