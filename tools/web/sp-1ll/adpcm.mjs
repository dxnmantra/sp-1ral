// SPDX-License-Identifier: Apache-2.0
// IMA-ADPCM, the sp-1ll stem codec: byte for byte the same as apps/sp-1ll/engine/adpcm.c and
// tools/sprl_song.py (encode_block / decode_block / encode_stem). Test vectors:
// apps/sp-1ll/engine/tests/vectors/. A block is 512 bytes = 505 stereo frames: bytes 0-3 left
// (int16 frame 0, u8 step index, u8 0), 4-7 right, then byte k = frame k+1, left in the low nibble.

export const BLOCK = 512, FRAMES = 505;
const STEP = Int32Array.of(7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55,
  60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
  337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411,
  1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
  5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
  20350, 22385, 24623, 27086, 29794, 32767);
const IDX = Int8Array.of(-1, -1, -1, -1, 2, 4, 6, 8);

// one decoder step; returns pred, leaves the new index in st.idx
const st = { idx: 0 };
function apply(pred, idx, code) {
  const s = STEP[idx];
  let d = s >> 3;
  if (code & 4) d += s;
  if (code & 2) d += s >> 1;
  if (code & 1) d += s >> 2;
  pred = code & 8 ? pred - d : pred + d;
  pred = pred > 32767 ? 32767 : pred < -32768 ? -32768 : pred;
  idx += IDX[code & 7];
  st.idx = idx < 0 ? 0 : idx > 88 ? 88 : idx;
  return pred;
}

/** One block -> Int16Array of 505 interleaved stereo frames. */
export function decodeBlock(blk, out = new Int16Array(2 * FRAMES)) {
  const d = new DataView(blk.buffer, blk.byteOffset, BLOCK);
  const p = [0, 0], ix = [0, 0];
  for (let c = 0; c < 2; c++) {
    p[c] = d.getInt16(4 * c, true); ix[c] = blk[4 * c + 2];
    if (ix[c] > 88) throw new Error("bad ADPCM step index");
    out[c] = p[c];
  }
  for (let k = 0; k < FRAMES - 1; k++) {
    const b = blk[8 + k];
    p[0] = apply(p[0], ix[0], b & 15); ix[0] = st.idx;
    p[1] = apply(p[1], ix[1], b >> 4); ix[1] = st.idx;
    out[2 * k + 2] = p[0]; out[2 * k + 3] = p[1];
  }
  return out;
}

const tryBuf = new Uint8Array(FRAMES - 1), best = [new Uint8Array(FRAMES - 1), new Uint8Array(FRAMES - 1)];
// encode channel c of x (505 interleaved frames) from step index i0 into buf; returns squared error
function encChan(x, c, i0, buf) {
  let pred = x[c], idx = i0, err = 0;
  for (let k = 1; k < FRAMES; k++) {
    const v = x[2 * k + c], s = STEP[idx];
    let diff = v - pred, code = 0;
    if (diff < 0) { code = 8; diff = -diff; }
    if (diff >= s) { code |= 4; diff -= s; }
    if (diff >= s >> 1) { code |= 2; diff -= s >> 1; }
    if (diff >= s >> 2) code |= 1;
    pred = apply(pred, idx, code); idx = st.idx;
    buf[k - 1] = code;
    err += (v - pred) * (v - pred);
  }
  st.idx = idx;
  return err;
}

/** 505 interleaved stereo int16 frames -> block; idx = [L, R] start centers, updated in place
 *  (each channel: best of 5 start indices idx-4..idx+4 step 2, ties to the first). */
export function encodeBlock(x, idx, blk = new Uint8Array(BLOCK)) {
  const d = new DataView(blk.buffer, blk.byteOffset, BLOCK);
  for (let c = 0; c < 2; c++) {
    let bestErr = Infinity, bestI0 = 0, bestEnd = 0;
    for (let dd = -4; dd <= 4; dd += 2) {
      const i0 = Math.min(88, Math.max(0, idx[c] + dd));
      const e = encChan(x, c, i0, tryBuf);
      if (e < bestErr) { bestErr = e; bestI0 = i0; bestEnd = st.idx; best[c].set(tryBuf); }
    }
    d.setInt16(4 * c, x[c], true); blk[4 * c + 2] = bestI0; blk[4 * c + 3] = 0;
    idx[c] = bestEnd;
  }
  for (let k = 0; k < FRAMES - 1; k++) blk[8 + k] = best[0][k] | (best[1][k] << 4);
  return blk;
}

/** Interleaved stereo Int16Array -> ADPCM blocks; the tail block is zero-padded. */
export function encodeStem(pcm, progress) {
  const n = pcm.length >> 1, nb = Math.ceil(n / FRAMES), out = new Uint8Array(nb * BLOCK);
  const x = new Int16Array(2 * FRAMES), idx = [0, 0];
  for (let b = 0; b < nb; b++) {
    const f = b * FRAMES, part = pcm.subarray(2 * f, 2 * (f + FRAMES));
    x.set(part); x.fill(0, part.length);
    encodeBlock(x, idx, out.subarray(b * BLOCK, (b + 1) * BLOCK));
    if (progress && (b & 1023) === 1023) progress(b + 1, nb);
  }
  return out;
}

/** ADPCM blocks -> interleaved stereo Int16Array (nblocks × 505 frames). */
export function decodeStem(enc) {
  const nb = enc.length / BLOCK, out = new Int16Array(nb * 2 * FRAMES);
  for (let b = 0; b < nb; b++) decodeBlock(enc.subarray(b * BLOCK, (b + 1) * BLOCK), out.subarray(b * 2 * FRAMES));
  return out;
}
