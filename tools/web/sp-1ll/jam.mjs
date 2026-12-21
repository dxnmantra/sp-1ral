// SPDX-License-Identifier: Apache-2.0
// sp-1ll jams (CONTRACTS §12.5): the pool's index, creating a pool, and rendering a jam with the
// engine built for wasm (render.wasm, from apps/sp-1ll/render/build.sh). No DOM: the page and
// the node tests import it.
import { BLOCK, CAT_MAX, F_JAM, allocate, commitCatalog, crc32, library } from "./song.mjs";
import { FRAMES, decodeBlock } from "./adpcm.mjs";

export const J_AUDIO = 2, J_OVERDUB = 8; // index entry flags: bit 0 recovered, 1 master audio, 3 overdub

export const POOL_DATA = 66, POOL_JAMS = 256, POOL_DEFAULT = 1048576; // 512 MiB: ~2.5 h of master record, days of logs
/** The engine's playback version (engine.h ENG_PLAY_VER): a jam with another may sound different. */
export const PLAY_VER = 19;
const dv = (b) => new DataView(b.buffer, b.byteOffset, b.byteLength);
const text = (b) => new TextDecoder().decode(b.subarray(0, Math.max(0, b.indexOf(0) < 0 ? b.length : b.indexOf(0))));
const newer = (a, b) => ((a - b) >>> 0) !== 0 && ((a - b) >>> 0) < 0x80000000;

/** The pool's newer valid header: { raw (512 B), seq, wp, count, next, act, index (count x 64 B,
 * crc checked) }, or null (not formatted yet). read(k, n) as poolJams. */
export async function poolHead(read) {
  let best = null;
  for (const c of [0, 1]) {
    const h = await read(c, 1), d = dv(h);
    if (text(h.subarray(0, 8)) !== "SP1LJPL1" || crc32(h.subarray(0, 508)) !== d.getUint32(508, true)) continue;
    const seq = d.getUint32(8, true);
    if (!best || newer(seq, best.seq)) best = { raw: h.slice(0, BLOCK), seq, wp: d.getUint32(12, true), count: d.getUint32(16, true), next: d.getUint32(20, true), act: h[24], icrc: d.getUint32(28, true) };
  }
  if (!best) return null;
  best.index = best.count ? (await read(2 + 32 * best.act, Math.ceil(best.count * 64 / BLOCK))).slice(0, best.count * 64) : new Uint8Array(0);
  if (best.count && crc32(best.index) !== best.icrc) throw new Error("jam index: bad crc");
  return best;
}

/** The jams in a pool, oldest first. read(k, n) -> Promise<Uint8Array> of pool blocks k.. */
export async function poolJams(read) {
  const best = await poolHead(read);
  if (!best || !best.count) return [];
  const raw = best.index;
  const out = [];
  for (let i = 0; i < best.count; i++) {
    const p = raw.subarray(64 * i, 64 * i + 64), d = dv(p);
    out.push({ id: d.getUint32(0, true), start: d.getUint32(4, true), len: d.getUint32(8, true), flags: p[13],
               dur: d.getUint32(16, true), seed: d.getUint32(20, true), ver: d.getUint32(24, true),
               uid: d.getUint32(28, true), name: text(p.subarray(32, 48)) });
  }
  return out;
}

/** The device's pool: { lib, pool (catalog entry or null), jams, read(lba, n) }. S = ../sprl.js. */
export async function jams(S, link) {
  const lib = await library(S, link);
  const pool = lib.entries.find((e) => e.flags & F_JAM) || null;
  const read = async (lba, n) => {
    const out = new Uint8Array(n * BLOCK);
    for (let i = 0; i < n; i += S.READ_MAX) out.set(await S.regionRead(link, lba + i, Math.min(S.READ_MAX, n - i)), i * BLOCK);
    return out;
  };
  return { lib, pool, read, jams: pool ? await poolJams((k, n) => read(pool.start + k, n)) : [] };
}

/** Make the pool: `blocks` of the free space, its two header blocks blanked (the device formats
 * it on its next start), then a catalog with it. One pool at a time. */
export async function createPool(S, link, blocks = POOL_DEFAULT) {
  const lib = await library(S, link);
  if (lib.entries.some((e) => e.flags & F_JAM)) throw new Error("the card has a jam pool");
  if (lib.entries.length >= CAT_MAX) throw new Error(`the catalog is full (${CAT_MAX} entries)`);
  const start = allocate(lib.entries, blocks, lib.info.data_end);
  await S.songWrite(link, start, new Uint8Array(2 * BLOCK));
  const entry = { start, len: blocks, uid: 0, flags: F_JAM, title: "jams" };
  await commitCatalog(S, link, lib, [...lib.entries, entry]);
  return entry;
}

/** The blocks a render reads: the jam's, and its songs' (start state slots, scene layout). */
export async function jamBlocks(read, lba, len) {
  const blocks = new Map(), get = async (a, n) => {
    const b = await read(a, n);
    for (let i = 0; i < n; i++) blocks.set(a + i, b.subarray(i * BLOCK, (i + 1) * BLOCK));
    return b;
  };
  await get(lba, len);
  const st = blocks.get(lba + 1), d = dv(st), seen = new Set();
  for (let n = 0; n < 4; n++) {
    const s = d.getUint32(8 + 16 * n + 4, true), l = d.getUint32(8 + 16 * n + 8, true);
    if (l && !seen.has(s)) { seen.add(s); await get(s, l); }
  }
  return blocks;
}

/** A jam's master recording: its audio blocks (Uint8Array, 512 B each, in order), from the
 * jam's blocks (get(i) -> block i of the jam, 512 B). Each log block's head names the audio
 * blocks after it (u16 at 6, bits 9-15); the log ends at the first head that does not match. */
export function jamAudio(get, len) {
  const id = dv(get(0)).getUint32(12, true) & 0xFFFF, parts = [];
  for (let p = 2, k = 0; p < len; k++) {
    const h = get(p), d = dv(h), n = d.getUint16(6, true) >> 9;
    if (d.getUint16(0, true) !== id || d.getUint16(2, true) !== (k & 0xFFFF) || (d.getUint16(6, true) & 0x1FF) > 504 || p + 1 + n > len) break;
    for (let i = 1; i <= n; i++) parts.push(get(p + i));
    p += 1 + n;
  }
  const out = new Uint8Array(parts.length * BLOCK);
  parts.forEach((b, i) => out.set(b, i * BLOCK));
  return out;
}

/** The recording as stereo 48 kHz int16: each block decoded, the blocks the device dropped (u16
 * at bytes 3 + 7 of the block after them) as silence; `frames` > 0 trims to the jam's length. */
export function recordingPcm(audio, frames = 0) {
  const n = audio.length / BLOCK;
  let total = 0;
  for (let i = 0; i < n; i++) total += (1 + (audio[i * BLOCK + 3] | audio[i * BLOCK + 7] << 8)) * FRAMES;
  const pcm = new Int16Array(2 * total);
  for (let i = 0, f = 0; i < n; i++) {
    const b = audio.subarray(i * BLOCK, (i + 1) * BLOCK);
    f += (b[3] | b[7] << 8) * FRAMES;
    decodeBlock(b, pcm.subarray(2 * f, 2 * (f + FRAMES)));
    f += FRAMES;
  }
  return frames > 0 && frames < total ? pcm.subarray(0, 2 * frames) : pcm;
}

/** The first block where a recording and a render's encode (renderJam's adpcm) differ, -1 =
 * the same byte for byte. */
export function firstDiff(a, b) {
  const n = Math.max(a.length, b.length) / BLOCK;
  for (let i = 0; i < n; i++) {
    const x = a.subarray(i * BLOCK, (i + 1) * BLOCK), y = b.subarray(i * BLOCK, (i + 1) * BLOCK);
    if (x.length !== y.length || x.some((v, j) => v !== y[j])) return i;
  }
  return -1;
}

/** Render a jam: { pcm (Int16Array, stereo 48 kHz), adpcm (the replay's blocks through the
 * device's master record encoder: a recording of the jam, byte for byte, when the device and
 * this render agree), stats }. wasm = render.wasm's bytes,
 * blocks = Map lba -> 512 B (jamBlocks). */
export async function renderJam(wasm, blocks, lba, len) {
  let mem;
  const { instance } = await WebAssembly.instantiate(wasm, { env: {
    sp1ll_card_read(a, n, dst) {
      for (let i = 0; i < n; i++) {
        const b = blocks.get(a + i);
        if (!b) return 1;
        new Uint8Array(mem.buffer, dst + i * BLOCK, BLOCK).set(b);
      }
      return 0;
    },
  } });
  const x = instance.exports;
  mem = x.memory;
  if (x.sp1ll_render_begin(lba, len)) throw new Error("not a jam");
  const parts = [], enc = [], out = x.sp1ll_render_out();
  let rc;
  do {
    rc = x.sp1ll_render_next();
    const a = x.sp1ll_render_adpcm();
    if (a) enc.push(new Uint8Array(mem.buffer.slice(a, a + BLOCK)));
    if (rc === 0) parts.push(new Int16Array(mem.buffer.slice(out, out + 384)));
  } while (rc === 0);
  if (rc < 0) throw new Error(`render failed (${rc})`);
  const s = new Uint32Array(mem.buffer, x.sp1ll_render_stat(), 8);
  const pcm = new Int16Array(parts.length * 192), adpcm = new Uint8Array(enc.length * BLOCK);
  parts.forEach((p, i) => pcm.set(p, i * 192));
  enc.forEach((b, i) => adpcm.set(b, i * BLOCK));
  return { pcm, adpcm, stats: { checkpoints: s[0], bad: s[1], firstBad: s[2], snaps: s[3], late: s[4], underruns: s[5], id: s[7] } };
}

/** 16-bit stereo 48 kHz WAV bytes. */
export function wavBytes(pcm) {
  const b = new Uint8Array(44 + pcm.length * 2), d = dv(b);
  b.set(new TextEncoder().encode("RIFF"), 0); d.setUint32(4, 36 + pcm.length * 2, true);
  b.set(new TextEncoder().encode("WAVEfmt "), 8); d.setUint32(16, 16, true); d.setUint16(20, 1, true);
  d.setUint16(22, 2, true); d.setUint32(24, 48000, true); d.setUint32(28, 192000, true);
  d.setUint16(32, 4, true); d.setUint16(34, 16, true);
  b.set(new TextEncoder().encode("data"), 36); d.setUint32(40, pcm.length * 2, true);
  b.set(new Uint8Array(pcm.buffer, pcm.byteOffset, pcm.length * 2), 44);
  return b;
}
