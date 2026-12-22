// SPDX-License-Identifier: Apache-2.0
// sp-1ll offline time-stretch, pitch kept. Pure functions on 1-2 Float32Array channels at 48 kHz;
// the worker runs them at upload, node tests call them directly.
//   pv:    phase vocoder with identity phase locking (Laroche & Dolson 1999). 4096 Hann (85 ms,
//          11.7 Hz bins: resolves bass partials), 4x overlap, 1024 synthesis hop (the least overlap
//          where Hann analysis + synthesis sums flat). Frame m sits at m * 1024 out and
//          m * 1024 / alpha in, so there is no delay. Stereo: phases are propagated on the mid
//          spectrum and the same per-bin rotation is applied to L and R, so the L/R phase and level
//          difference of every bin stay as they were (no image smear). A frame centered on an
//          attack out of quiet keeps the phases it has (less of the attack before its time)
//   wsola: 32 ms Hann grains at a 16 ms synthesis hop; each grain's source is searched +-10 ms
//          around the time map for the best match (normalized cross-correlation on the mid) with
//          the natural continuation of the previous grain. Strong onsets (the rise of the energy,
//          or of the differenced energy, in 2.7 ms blocks, sharp or over 8 ms) anchor the time map
//          at (onset * alpha, onset): grains within -15..+15 ms of it copy 1:1, searched grains may
//          not contain it, so a transient is played once, intact, at its stretched time. Where two
//          are too close for a span each, the quieter rides in the louder's span (within 62 ms of
//          it: off by its distance x (alpha - 1)). Both channels use the same grain positions

/** Stretch 1-2 channels (Float32Array each, 48 kHz, equal length) to round(len * alpha) frames, pitch kept.
 *  alpha = output length / input length (a song at 120 BPM stored at 126: alpha = 120 / 126). mode "pv" | "wsola".
 *  progress(f) 0..1 optional. Returns new Float32Array channels. alpha in [0.5, 2]; alpha === 1 returns copies. */
export function stretch(channels, alpha, mode, progress) {
  if (!(alpha >= 0.5 && alpha <= 2)) throw new RangeError(`alpha ${alpha} not in [0.5, 2]`);
  if (mode !== 'pv' && mode !== 'wsola') throw new RangeError(`mode ${mode}`);
  if (alpha === 1) return channels.map((c) => c.slice());
  const outLen = Math.round(channels[0].length * alpha);
  return (mode === 'pv' ? pv : wsola)(channels, alpha, outLen, progress || (() => {}));
}

// in-place radix-2 complex FFT (as in detect.mjs); fft(im, re) is the inverse times n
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

const hann = (n) => new Float64Array(n).map((_, i) => 0.5 - 0.5 * Math.cos(2 * Math.PI * i / n)); // periodic
const TWO_PI = 2 * Math.PI;
const wrap = (a) => a - TWO_PI * Math.round(a / TWO_PI);

const N = 4096, HS = 1024, H2 = N / 2, K = H2 + 1;
const QUIET = 10; // an attack out of quiet: the hop after it has 10x the energy of the 32 ms before it

/** The output frames (by number, `count` of them) centered on an attack out of quiet, a window apart at least. */
function attackFrames(l, r, len, alpha, count) {
  const mid = new Float32Array(len + 1), at = new Uint8Array(count);
  for (let i = 0; i < len; i++) mid[i + 1] = r ? (l[i] + r[i]) / 2 : l[i];
  const energy = (a, b) => { let e = 0; for (let i = Math.max(0, a); i < Math.min(len, b); i++) e += mid[i + 1] * mid[i + 1]; return e / (b - a); };
  let last = -N;
  for (const { t } of transients(mid, 1, len)) {
    const m = Math.round(t * alpha / HS);
    if (t - last < N || m >= count || energy(t, t + HS) < QUIET * energy(t - 2 * HS, t - HS / 2)) continue;
    at[m] = 1; last = t;
  }
  return at;
}

function pv(ch, alpha, outLen, progress) {
  const len = ch[0].length, l = ch[0], r = ch[1];
  const out = ch.map(() => new Float32Array(outLen)), win = hann(N), g = 1 / (1.5 * N); // sum of w^2 at 4x = 1.5
  const zr = new Float64Array(N), zi = new Float64Array(N);
  const [lr, li, rr, ri, mag, ph, prevPh, synPh, th] = Array.from({ length: 9 }, () => new Float64Array(K));
  const rc = new Float64Array(K), rs = new Float64Array(K), peaks = new Int32Array(K);
  const m0 = -2, m1 = Math.ceil((outLen + H2) / HS), attack = attackFrames(l, r, len, alpha, m1 + 1);
  let prevPos = 0;
  for (let m = m0; m <= m1; m++) {
    const pos = Math.round(m * HS / alpha) - H2; // input frame start: centered at m * HS / alpha
    for (let i = 0; i < N; i++) {
      const j = pos + i, ok = j >= 0 && j < len;
      zr[i] = ok ? l[j] * win[i] : 0; zi[i] = ok && r ? r[j] * win[i] : 0;
    }
    fft(zr, zi); // L + iR in one transform, split by symmetry
    for (let k = 0; k < K; k++) {
      const n = (N - k) & (N - 1), ar = zr[k], ai = zi[k], br = zr[n], bi = zi[n];
      lr[k] = (ar + br) / 2; li[k] = (ai - bi) / 2; rr[k] = (ai + bi) / 2; ri[k] = (br - ar) / 2;
      const mr = lr[k] + rr[k], mi = li[k] + ri[k];
      mag[k] = mr * mr + mi * mi; ph[k] = Math.atan2(mi, mr);
    }
    th.fill(0);
    if (m > m0 && !attack[m]) { // (a frame on an attack keeps its own phases: the attack is not spread before its time)
      let np = 0;
      for (let k = 2; k < K - 2; k++) {
        const v = mag[k];
        if (v > mag[k - 1] && v > mag[k - 2] && v >= mag[k + 1] && v >= mag[k + 2]) peaks[np++] = k;
      }
      const ha = pos - prevPos;
      for (let p = 0, lo = 0; p < np; p++) { // peak: standard PV advance; its region: same rotation
        const k = peaks[p], w = TWO_PI * k / N;
        const t = synPh[k] + (w + wrap(ph[k] - prevPh[k] - w * ha) / ha) * HS - ph[k];
        let hi = K;
        if (p + 1 < np) { hi = k + 1; for (let j = k + 1; j < peaks[p + 1]; j++) if (mag[j] < mag[hi]) hi = j; }
        for (let j = lo; j < hi; j++) th[j] = t;
        lo = hi;
      }
      th[0] = th[H2] = 0; // DC, Nyquist stay real
    }
    for (let k = 0; k < K; k++) { rc[k] = Math.cos(th[k]); rs[k] = Math.sin(th[k]); synPh[k] = wrap(ph[k] + th[k]); }
    prevPh.set(ph); prevPos = pos;
    for (let k = 0; k < K; k++) {
      const c = rc[k], s = rs[k];
      const ylr = lr[k] * c - li[k] * s, yli = lr[k] * s + li[k] * c, yrr = rr[k] * c - ri[k] * s, yri = rr[k] * s + ri[k] * c;
      zr[k] = ylr - yri; zi[k] = yli + yrr;
      if (k && k < H2) { zr[N - k] = ylr + yri; zi[N - k] = yrr - yli; }
    }
    fft(zi, zr); // inverse: L in zr, R in zi
    const o = m * HS - H2;
    for (let i = Math.max(0, -o), e = Math.min(N, outLen - o); i < e; i++) {
      out[0][o + i] += zr[i] * win[i] * g;
      if (r) out[1][o + i] += zi[i] * win[i] * g;
    }
    if ((m & 63) === 0) progress(Math.min(1, Math.max(0, (m - m0) / (m1 - m0))));
  }
  progress(1);
  return out;
}

const L = 1536, WH = L / 2, TOL = 480, B = 128, PRE = 720, POST = 720, GAP = L, ROOM = PRE + POST + GAP, PAD = 2 * L + TOL + 16;
const AHEAD = 4, SWELL = 3; // blocks: an onset reaches the stem's mean level within AHEAD; a slow attack takes SWELL (8 ms)

/** Strong onsets: [{ t (input frame), level }], one an attack. A block's energy 8x the mean of four blocks before it:
 *  the four just before (a sharp hit), or the four before a slow attack's SWELL blocks (a hit that swells: its first
 *  blocks are low, the loud ones follow their own rise). In the signal as it is (a low hit: a kick, a tom) or in its
 *  first difference (a bright one: a hat, a snare's wires). */
function transients(x, off, len) {
  const nb = Math.floor(len / B), full = new Float64Array(nb), high = new Float64Array(nb);
  let fullSum = 0, highSum = 0;
  for (let b = 0; b < nb; b++) {
    let f = 0, h = 0;
    for (let i = off + b * B, end = i + B; i < end; i++) { const v = x[i] - x[i - 1]; f += x[i] * x[i]; h += v * v; }
    full[b] = f; high[b] = h; fullSum += f; highSum += h;
  }
  const peak = (e, b) => { let p = 0; for (let k = b; k <= b + AHEAD && k < nb; k++) p = Math.max(p, e[k]); return p; };
  const over = (e, b, from) => e[b] > 2 * (e[from - 1] + e[from - 2] + e[from - 3] + e[from - 4]) + 1e-12; // 8x their mean
  const rises = (e, b, mean) => peak(e, b) > mean && (over(e, b, b) || (e[b] > e[b - 1] && over(e, b, b - SWELL)));
  const out = [];
  for (let b = 4 + SWELL; b < nb; b++) {
    if (rises(full, b, fullSum / nb) || rises(high, b, highSum / nb)) { out.push({ t: b * B, level: peak(full, b) }); b += AHEAD; }
  }
  return out;
}

function wsola(ch, alpha, outLen, progress) {
  const len = ch[0].length, src = ch.map((c) => { const p = new Float32Array(len + 2 * PAD); p.set(c, PAD); return p; });
  const mid = new Float32Array(len + 2 * PAD);
  for (let i = 0; i < mid.length; i++) mid[i] = src.length > 1 ? (src[0][i] + src[1][i]) / 2 : src[0][i];
  const d = new Float32Array(mid.length >> 2); // 12 kHz copy for the coarse search
  for (let j = 0; j < d.length; j++) d[j] = (mid[4 * j] + mid[4 * j + 1] + mid[4 * j + 2] + mid[4 * j + 3]) / 4;
  // time map out -> in through the kept onsets, slope 1 across each one's span [a, b) (PRE before it to POST after),
  // the loudest first. An onset too close to a kept one for a span of its own (in the input or in the output) rides
  // in that one's span, widened to hold it, when it is within ROOM of it: copied whole, off by its distance
  // x (alpha - 1). Farther, or with no room to widen, it is left to the search.
  const spans = [], marks = [];
  const outA = (s) => s.t * alpha - (s.t - s.a), outB = (s) => s.t * alpha + (s.b - s.t);
  const apart = (p, q) => { const [lo, hi] = p.t < q.t ? [p, q] : [q, p]; return hi.a - lo.b >= GAP && outA(hi) - outB(lo) >= GAP; };
  const fits = (s, but) => s.a >= GAP && len - s.b >= GAP && outA(s) >= GAP && outLen - outB(s) >= GAP && spans.every((q) => q === but || apart(s, q));
  for (const { t } of transients(mid, PAD, len).sort((p, q) => q.level - p.level)) {
    const own = { t, a: t - PRE, b: t + POST };
    if (fits(own)) { spans.push(own); marks.push(t); continue; }
    const host = spans.find((q) => Math.abs(q.t - t) <= ROOM && !apart(own, q));
    if (!host) continue;
    const wide = { t: host.t, a: Math.min(host.a, own.a), b: Math.max(host.b, own.b) };
    if (fits(wide, host)) { host.a = wide.a; host.b = wide.b; marks.push(t); }
  }
  spans.sort((p, q) => p.t - q.t);
  marks.sort((p, q) => p - q);
  const X = [0], Y = [0];
  for (const s of spans) { X.push(outA(s), outB(s)); Y.push(s.a, s.b); }
  X.push(outLen); Y.push(len);
  const out = ch.map(() => new Float32Array(outLen)), win = hann(L), grains = Math.ceil(outLen / WH) + 1;
  const clear = (p) => { // a grain at p holds no kept onset
    let lo = 0, hi = marks.length;
    while (lo < hi) { const m = (lo + hi) >> 1; if (marks[m] + 2 * B > p - WH) hi = m; else lo = m + 1; }
    return lo === marks.length || marks[lo] - B >= p + WH;
  };
  let prev = 0, seg = 0, oi = 0;
  for (let m = 0; m < grains; m++) {
    const c = m * WH;
    while (seg + 2 < X.length && X[seg + 1] <= c) seg++;
    const nom = Math.round(Y[seg] + (c - X[seg]) * (Y[seg + 1] - Y[seg]) / (X[seg + 1] - X[seg]));
    while (oi < spans.length && outB(spans[oi]) <= c - WH) oi++;
    let p = nom;
    if (oi < spans.length && c + WH > outA(spans[oi])) p = c + Math.round(spans[oi].t * (1 - alpha)); // copy 1:1
    else if (m) { // coarse search at 12 kHz nearest-first, then +-3 at 48 kHz
      const ra = (prev + PAD) >> 2, n4 = L >> 2;
      let best = -Infinity;
      const score = (q, x, a, n) => { // normalized cross-correlation, x[a..] reference
        let xy = 0, yy = 1e-9;
        for (let i = 0; i < n; i++) { const v = x[q + i]; xy += x[a + i] * v; yy += v * v; }
        return xy / Math.sqrt(yy);
      };
      for (let k = 0; k <= TOL >> 2; k = k > 0 ? -k : 1 - k) {
        const q = nom + 4 * k;
        if (!clear(q)) continue;
        const s = score((q - WH + PAD) >> 2, d, ra, n4);
        if (s > best) { best = s; p = q; }
      }
      if (best > -Infinity) {
        const c0 = p;
        best = -Infinity;
        for (let q = c0 - 3; q <= c0 + 3; q++) {
          if (!clear(q)) continue;
          const s = score(q - WH + PAD, mid, prev + PAD, L);
          if (s > best) { best = s; p = q; }
        }
      }
    }
    p = Math.max(WH - PAD, Math.min(len + PAD - WH, p));
    prev = p;
    const o = c - WH, base = p - WH + PAD;
    for (let k = 0; k < out.length; k++) {
      const x = src[k], y = out[k];
      for (let i = Math.max(0, -o), e = Math.min(L, outLen - o); i < e; i++) y[o + i] += x[base + i] * win[i];
    }
    if ((m & 255) === 0) progress(m / grains);
  }
  progress(1);
  return out;
}
