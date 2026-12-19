// SPDX-License-Identifier: Apache-2.0
// sp-1ll note track: per pitched stem, a pitch class + confidence per segment. Pure functions on
// mono Float32Array at 48 kHz; the worker runs them, node tests call them directly.
//   pyin: probabilistic YIN (Mauch & Dixon 2014) at 12 kHz: difference function by FFT
//         cross-correlation, Beta(2,18) threshold distribution, HMM over 20-cent pitch bins x
//         {voiced, unvoiced}, banded Viterbi
//   tuning: median offset of the voiced frames from 12-TET on A440, all stems together
//   segments: 1/16 beat on the song grid (the device's integer math), or 50 ms without a grid

import { decimate } from "./detect.mjs";

export const HOP = 256, WIN = 2048;    // at 48 kHz: 42.7 ms window, 5.3 ms hop
const DEC = 4, SR = 48000 / DEC;       // analysis rate: 12 kHz
const H = HOP / DEC, C0 = WIN / 2 / DEC; // 12 kHz hop and frame-0 center
const L = WIN / 2 / DEC;               // integration window: 256 (1,024 at 48 kHz)
const TMIN = Math.floor(SR / 1000), TMAX = Math.ceil(SR / 40); // lags for 1,000..40 Hz
const SPAN = L + TMAX + 2, NF = 1024;  // samples per frame from center - L/2, FFT size (no wrap)
const NB = Math.round(1200 * Math.log2(1000 / 40) / 20) + 1; // 20-cent pitch bins from 40 Hz
const BW = 25, SW = 0.01, TRUST = 0.5; // max jump (bins per hop), voicing switch, yin trust
const binOf = (f) => Math.min(NB - 1, Math.max(0, Math.round(60 * Math.log2(f / 40))));
const binHz = (b) => 40 * 2 ** (b / 60);

// threshold distribution: Beta(2,18) over 0.01..1
const BETA = (() => {
  const w = new Float64Array(100).map((_, i) => { const t = (i + 1) / 100; return t * (1 - t) ** 17; });
  const s = w.reduce((a, b) => a + b);
  return w.map((v) => v / s);
})();
// triangular pitch transition over -BW..BW bins
const TW = (() => {
  const w = new Float64Array(2 * BW + 1).map((_, i) => BW + 1 - Math.abs(i - BW));
  const s = w.reduce((a, b) => a + b);
  return w.map((v) => v / s);
})();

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

/** YIN candidates of every frame: { off, f, p } (frame i owns f/p[off[i]..off[i+1])) + voiced mass. */
function candidates(x12, nf) {
  const re = new Float64Array(NF), im = new Float64Array(NF), cr = new Float64Array(NF), ci = new Float64Array(NF);
  const b = new Float64Array(SPAN), ps = new Float64Array(SPAN + 1), y = new Float64Array(TMAX + 2);
  const off = new Int32Array(nf + 1), vp = new Float32Array(nf), fs = [], pr = [], prob = new Map();
  for (let i = 0; i < nf; i++) {
    const s0 = i * H + C0 - L / 2; // integration window centered on the frame
    for (let j = 0; j < SPAN; j++) { const k = s0 + j; b[j] = k >= 0 && k < x12.length ? x12[k] : 0; ps[j + 1] = ps[j] + b[j] * b[j]; }
    off[i] = fs.length;
    if (ps[SPAN] < 1e-12) { off[i + 1] = fs.length; continue; } // digital silence
    // r(tau) = sum_{j<L} b[j] b[j+tau]: a = b[0..L) as real, b as imag, one FFT, split, cross, back
    re.fill(0); im.fill(0);
    for (let j = 0; j < SPAN; j++) { if (j < L) re[j] = b[j]; im[j] = b[j]; }
    fft(re, im);
    for (let k = 0; k < NF; k++) {
      const m = (NF - k) & (NF - 1);
      const ar = (re[k] + re[m]) / 2, ai = (im[k] - im[m]) / 2, br = (im[k] + im[m]) / 2, bi = -(re[k] - re[m]) / 2;
      cr[k] = ar * br + ai * bi; ci[k] = -(ar * bi - ai * br); // conj(conj(A) B), for the inverse
    }
    fft(cr, ci);
    // cumulative mean normalized difference
    y[0] = 1;
    for (let t = 1, sum = 0; t <= TMAX + 1; t++) {
      const d = Math.max(0, ps[L] + ps[t + L] - ps[t] - 2 * cr[t] / NF);
      sum += d; y[t] = sum > 0 ? d * t / sum : 1;
    }
    // record lows from TMIN (the first dip under any threshold starts at one), each descended to its minimum
    const rv = [], rt = [];
    let amin = TMIN;
    for (let t = TMIN, m = Infinity; t < TMAX; t++) if (y[t] < m) {
      m = y[t]; amin = t;
      let u = t; while (u + 1 < TMAX && y[u + 1] < y[u]) u++;
      rv.push(y[t]); rt.push(u);
    }
    prob.clear();
    for (let k = 0; k < 100; k++) {
      const th = (k + 1) / 100;
      let r = 0; while (r < rv.length && rv[r] >= th) r++;
      const t = r < rv.length ? rt[r] : amin, w = r < rv.length ? BETA[k] : BETA[k] * 0.01;
      prob.set(t, (prob.get(t) || 0) + w);
    }
    let pv = 0;
    for (const [t, p] of prob) {
      const a = y[t - 1], c = y[t], e = y[t + 1], den = a - 2 * c + e;
      const tt = t + (den > 0 ? Math.max(-1, Math.min(1, (a - e) / (2 * den))) : 0); // parabolic
      fs.push(SR / tt); pr.push(p); pv += p;
    }
    vp[i] = Math.min(1, pv);
    off[i + 1] = fs.length;
  }
  return { off, f: Float64Array.from(fs), p: Float64Array.from(pr), vp };
}

/** pYIN on mono 48 kHz -> { f0: Float32Array (Hz, 0 unvoiced), vp: Float32Array (0..1) }, one per hop. */
export function pyin(x48) {
  const nf = Math.max(0, Math.ceil((x48.length - WIN / 2) / HOP));
  const { off, f, p, vp } = candidates(decimate(x48), nf);
  const S = 2 * NB, bp = new Int16Array(nf * S), obs = new Float64Array(S);
  let dl = new Float64Array(S).fill(1 / S), nx = new Float64Array(S);
  const mv = new Float64Array(NB), mu = new Float64Array(NB), fv = new Uint8Array(NB), fu = new Uint8Array(NB);
  for (let i = 0; i < nf; i++) {
    // observation: voiced bins get the candidate mass x TRUST, unvoiced share the rest
    obs.fill(0, 0, NB);
    for (let k = off[i]; k < off[i + 1]; k++) obs[binOf(f[k])] += p[k] * TRUST;
    obs.fill((1 - vp[i] * TRUST) / NB, NB);
    if (i === 0) { for (let s = 0; s < S; s++) dl[s] *= obs[s]; continue; }
    // best predecessor voicing per bin, then the banded pitch transition
    for (let j = 0; j < NB; j++) {
      const vv = dl[j] * (1 - SW), uv = dl[NB + j] * SW, vu = dl[j] * SW, uu = dl[NB + j] * (1 - SW);
      if (vv >= uv) { mv[j] = vv; fv[j] = 0; } else { mv[j] = uv; fv[j] = 1; }
      if (vu > uu) { mu[j] = vu; fu[j] = 0; } else { mu[j] = uu; fu[j] = 1; }
    }
    let tot = 0;
    for (let j = 0; j < NB; j++) {
      let bv = 0, iv = j, bu = 0, iu = j;
      for (let k = Math.max(0, j - BW), e = Math.min(NB - 1, j + BW); k <= e; k++) {
        const w = TW[k - j + BW], a = mv[k] * w, c = mu[k] * w;
        if (a > bv) { bv = a; iv = k; }
        if (c > bu) { bu = c; iu = k; }
      }
      nx[j] = bv * obs[j]; nx[NB + j] = bu * obs[NB + j]; tot += nx[j] + nx[NB + j];
      bp[i * S + j] = iv + fv[iv] * NB; bp[i * S + NB + j] = iu + fu[iu] * NB;
    }
    for (let s = 0; s < S; s++) nx[s] /= tot || 1;
    [dl, nx] = [nx, dl];
  }
  const f0 = new Float32Array(nf);
  let s = 0;
  for (let k = 1; k < S; k++) if (dl[k] > dl[s]) s = k;
  for (let i = nf - 1; i >= 0; i--) {
    if (s < NB) { // voiced: the candidate in (or next to) the bin, else the bin center
      let best = binHz(s), dd = 1.5;
      for (let k = off[i]; k < off[i + 1]; k++) { const d = Math.abs(60 * Math.log2(f[k] / 40) - s); if (d < dd) { dd = d; best = f[k]; } }
      f0[i] = best;
    }
    if (i > 0) s = bp[i * S + s];
  }
  return { f0, vp };
}

/** The song tuning in cents (-50..49) from several pyin() results (0 if nothing is voiced). */
export function tuning(analyses) {
  const c = [];
  for (const { f0 } of analyses) for (const f of f0) if (f > 0) { const x = 1200 * Math.log2(f / 440); c.push(x - 100 * Math.round(x / 100)); }
  if (!c.length) return 0;
  // circular mean picks the wrap point, so a tuning near +-50 does not split in two
  let sx = 0, sy = 0;
  for (const v of c) { sx += Math.cos(v * Math.PI / 50); sy += Math.sin(v * Math.PI / 50); }
  const m = Math.atan2(sy, sx) * 50 / Math.PI;
  const w = c.map((v) => v - 100 * Math.round((v - m) / 100)).sort((a, b) => a - b);
  const r = Math.round((w[(w.length - 1) >> 1] + w[w.length >> 1]) / 2);
  return ((r + 50) % 100 + 100) % 100 - 50;
}

// floor(a / b) for integers whose magnitudes (and |q * b|) stay under 2^53
function fdiv(a, b) {
  let q = Math.floor(a / b);
  if (q * b > a) q--; else if ((q + 1) * b <= a) q++;
  return q;
}

/** Segment index of song frame s, as the device computes it. g = { bpm (Q16.16 u32), downbeat, grid (bool) }. */
export function segOf(g, s) {
  if (!g.bpm || !g.grid) return s < 0 ? -1 : Math.floor(s / 2400);
  const l16 = fdiv(720000 * 2 ** 32, g.bpm); // 1/16 beat in frames, Q16
  const db = g.downbeat * 65536;
  return fdiv(s * 65536 - db, l16) + fdiv(db + l16 - 1, l16);
}

/** Number of segments for `frames` frames. */
export function segCount(g, frames) { return frames > 0 ? segOf(g, frames - 1) + 1 : 0; }

/** The segment bytes (Uint8Array, segCount long) of one analysis. */
export function segments(an, cents, g, frames) {
  const n = segCount(g, frames), tot = new Int32Array(n), mid = Array.from({ length: n }, () => []), vps = new Float64Array(n);
  for (let i = 0; i < an.f0.length; i++) {
    const s = i * HOP + WIN / 2;
    if (s >= frames) break;
    const k = segOf(g, s);
    if (k < 0 || k >= n) continue;
    tot[k]++;
    if (an.f0[i] > 0) { mid[k].push(69 + 12 * Math.log2(an.f0[i] / 440) - cents / 100); vps[k] += an.vp[i]; }
  }
  const out = new Uint8Array(n).fill(0x0f);
  for (let k = 0; k < n; k++) {
    const m = mid[k].sort((a, b) => a - b), nv = m.length;
    if (!nv) continue;
    const med = (m[(nv - 1) >> 1] + m[nv >> 1]) / 2, q = (x) => m[Math.round(x * (nv - 1))];
    let conf = Math.round(7 * (nv / tot[k]) * (vps[k] / nv)) - (q(0.9) - q(0.1) > 1 ? 2 : 0);
    conf = Math.max(0, Math.min(7, conf));
    out[k] = (((Math.round(med) % 12) + 12) % 12) | conf << 4;
  }
  return out;
}
