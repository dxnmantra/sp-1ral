// SPDX-License-Identifier: Apache-2.0
// sp-1ll tempo, downbeat and key detection. Pure functions on mono Float32Array at 48 kHz; the
// worker runs them, node tests call them directly.
//   tempo: spectral flux (21.3 ms hop at 12 kHz), autocorrelation tempogram over 60-200 BPM
//          with a log-normal prior at 120, comb refinement, dynamic-programming beat tracking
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

/** Beat frames (onset-frame index) by dynamic programming (tightness 100) around period bpm. */
export function track(o, bpm) {
  const P = 60 / (bpm * HOP_S), n = o.length, C = new Float64Array(n), from = new Int32Array(n).fill(-1);
  for (let t = 0; t < n; t++) {
    let best = 0, arg = -1;
    for (let p = Math.max(0, Math.floor(t - 2 * P)); p <= t - Math.round(P / 2); p++) {
      const s = C[p] - 100 * Math.log((t - p) / P) ** 2;
      if (arg < 0 || s > best) { best = s; arg = p; }
    }
    C[t] = o[t] + (arg >= 0 ? Math.max(0, best) : 0);
    from[t] = arg >= 0 && best > 0 ? arg : -1;
  }
  let t = Math.max(0, n - Math.ceil(P));
  for (let i = t; i < n; i++) if (C[i] > C[t]) t = i;
  const beats = [];
  for (; t >= 0; t = from[t]) beats.push(t);
  return beats.reverse();
}

/** BPM refined from beat times (least squares slope), if enough beats agree with `bpm`. */
function refine(beats, bpm) {
  if (beats.length < 8) return bpm;
  const n = beats.length, mx = (n - 1) / 2, my = beats.reduce((a, b) => a + b, 0) / n;
  let sxy = 0, sxx = 0;
  beats.forEach((b, i) => { sxy += (i - mx) * (b - my); sxx += (i - mx) ** 2; });
  const r = 60 / ((sxy / sxx) * HOP_S);
  return Math.abs(r / bpm - 1) < 0.03 ? Math.round(r * 100) / 100 : bpm;
}

/** Index 0..bpb-1 of the beat phase with the most low-band energy. */
export function downbeatPhase(low, beats, bpb = 4) {
  const e = new Float64Array(bpb);
  beats.forEach((b, i) => { let s = 0; for (let k = b; k < Math.min(low.length, b + 3); k++) s += low[k]; e[i % bpb] += s; });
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
    const bt = track(o, bpm);
    bpm = refine(bt, bpm);
    const ph = downbeatPhase(low, bt, bpb);
    beats = bt.map((b) => Math.round((b * HOP + N / 2) * DEC)); // a frame's onset sits about mid-window
    downbeat = beats[ph] ?? 0;
  }
  const k = keys(chroma(decimate(harm)));
  const conf = Math.max(0, Math.min(254, Math.round(254 * Math.max(0, k[0].r))));
  return { bpm, beats, downbeat, beats_per_bar: bpb, keys: k.slice(0, 2), key: k[0].key, key_conf: conf };
}
