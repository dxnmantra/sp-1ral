// SPDX-License-Identifier: Apache-2.0
// sp-1ll offline time-stretch, pitch kept. Pure functions on 1-2 Float32Array channels at 48 kHz;
// the worker runs them at upload, node tests call them directly.
//   pv:    phase vocoder with identity phase locking (Laroche & Dolson 1999). 4096 Hann (85 ms,
//          11.7 Hz bins: resolves bass partials), 4x overlap, 1024 synthesis hop (the least overlap
//          where Hann analysis + synthesis sums flat). Frame m sits at m * 1024 out and
//          m * 1024 / alpha in, so there is no delay. Stereo: phases are propagated on the mid
//          spectrum and the same per-bin rotation is applied to L and R, so the L/R phase and level
//          difference of every bin stay as they were (no image smear)
//   wsola: 32 ms Hann grains at a 16 ms synthesis hop; each grain's source is searched +-10 ms
//          around the time map for the best match (normalized cross-correlation on the mid) with
//          the natural continuation of the previous grain. Strong onsets (the rise of the energy,
//          or of the differenced energy, in 2.7 ms blocks; where two are too close, the louder)
//          anchor the time map at (onset * alpha, onset): grains within -15..+15 ms of it copy
//          1:1, searched grains may not contain it, so a transient is played once, intact, at
//          its stretched time. Both channels use the same grain positions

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

function pv(ch, alpha, outLen, progress) {
  const len = ch[0].length, l = ch[0], r = ch[1];
  const out = ch.map(() => new Float32Array(outLen)), win = hann(N), g = 1 / (1.5 * N); // sum of w^2 at 4x = 1.5
  const zr = new Float64Array(N), zi = new Float64Array(N);
  const [lr, li, rr, ri, mag, ph, prevPh, synPh, th] = Array.from({ length: 9 }, () => new Float64Array(K));
  const rc = new Float64Array(K), rs = new Float64Array(K), peaks = new Int32Array(K);
  const m0 = -2, m1 = Math.ceil((outLen + H2) / HS);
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
    if (m > m0) {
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

const L = 1536, WH = L / 2, TOL = 480, B = 128, PRE = 720, POST = 720, GAP = L, PAD = 2 * L + TOL + 16;

/** Strong onsets: [{ t (input frame), level }]. A block's energy rising 8x over the last 4 blocks, in the signal
 *  as it is (a low hit: a kick, a tom) or in its first difference (a bright one: a hat, a snare's wires). */
function transients(x, off, len) {
  const nb = Math.floor(len / B), full = new Float64Array(nb), high = new Float64Array(nb);
  let fullSum = 0, highSum = 0;
  for (let b = 0; b < nb; b++) {
    let f = 0, h = 0;
    for (let i = off + b * B, end = i + B; i < end; i++) { const v = x[i] - x[i - 1]; f += x[i] * x[i]; h += v * v; }
    full[b] = f; high[b] = h; fullSum += f; highSum += h;
  }
  const rises = (e, b, mean) => e[b] > mean && e[b] > 2 * (e[b - 1] + e[b - 2] + e[b - 3] + e[b - 4]) + 1e-12; // 8x their mean
  const out = [];
  for (let b = 4; b < nb; b++) {
    if (rises(full, b, fullSum / (nb || 1)) || rises(high, b, highSum / (nb || 1))) out.push({ t: b * B, level: full[b] });
  }
  return out;
}

function wsola(ch, alpha, outLen, progress) {
  const len = ch[0].length, src = ch.map((c) => { const p = new Float32Array(len + 2 * PAD); p.set(c, PAD); return p; });
  const mid = new Float32Array(len + 2 * PAD);
  for (let i = 0; i < mid.length; i++) mid[i] = src.length > 1 ? (src[0][i] + src[1][i]) / 2 : src[0][i];
  const d = new Float32Array(mid.length >> 2); // 12 kHz copy for the coarse search
  for (let j = 0; j < d.length; j++) d[j] = (mid[4 * j] + mid[4 * j + 1] + mid[4 * j + 2] + mid[4 * j + 3]) / 4;
  // time map out -> in through the kept onsets, slope 1 across each [onset - PRE, onset + POST]
  // the loudest first: where two onsets are too close for both (in the input or in the output), the louder is kept
  const room = (PRE + POST + GAP) / Math.min(1, alpha), on = [];
  const inside = (t, end) => t - PRE >= GAP && end - t - POST >= GAP;
  for (const { t } of transients(mid, PAD, len).sort((p, q) => q.level - p.level)) {
    if (inside(t, len) && inside(t * alpha, outLen) && on.every((k) => Math.abs(k - t) >= room)) on.push(t);
  }
  on.sort((p, q) => p - q);
  const X = [0], Y = [0];
  for (const t of on) { X.push(t * alpha - PRE, t * alpha + POST); Y.push(t - PRE, t + POST); }
  X.push(outLen); Y.push(len);
  const out = ch.map(() => new Float32Array(outLen)), win = hann(L), grains = Math.ceil(outLen / WH) + 1;
  const clear = (p, k0) => { // span of a grain at p holds no kept onset
    for (let k = Math.max(0, k0 - 1); k < on.length && on[k] - B < p + WH; k++) if (on[k] + 2 * B > p - WH) return false;
    return true;
  };
  let prev = 0, seg = 0, oi = 0;
  for (let m = 0; m < grains; m++) {
    const c = m * WH;
    while (seg + 2 < X.length && X[seg + 1] <= c) seg++;
    const nom = Math.round(Y[seg] + (c - X[seg]) * (Y[seg + 1] - Y[seg]) / (X[seg + 1] - X[seg]));
    while (oi < on.length && on[oi] * alpha + POST <= c - WH) oi++;
    let p = nom;
    if (oi < on.length && c + WH > on[oi] * alpha - PRE) p = c + Math.round(on[oi] * (1 - alpha)); // copy 1:1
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
        if (!clear(q, oi)) continue;
        const s = score((q - WH + PAD) >> 2, d, ra, n4);
        if (s > best) { best = s; p = q; }
      }
      if (best > -Infinity) {
        const c0 = p;
        best = -Infinity;
        for (let q = c0 - 3; q <= c0 + 3; q++) {
          if (!clear(q, oi)) continue;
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
