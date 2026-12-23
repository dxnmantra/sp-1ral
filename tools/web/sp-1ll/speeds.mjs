// SPDX-License-Identifier: Apache-2.0
// Baked speeds, the studio's side: which of the song speed's steps a song carries its tracks for, tape-style (the
// pitch moves, as the device's own resampling) or pitch kept (a time stretch), what that adds on the card, and the
// pitch-kept tracks themselves. The song format's side (the tracks' place in the image, the header's byte) is
// song.mjs's: the steps, their ratios and a track's frames come from there, and forPack() makes its packer's options.
import { stretch } from "./stretch.mjs";
import { SPEED_STEPS, SPEED_Q16, speedFrames, songLayout, lofi, lofiList, toMono, allocate } from "./song.mjs";

/** The steps, the device's (function + rwd / fwd), and each one's speed (the format's: Q16 as the engine counts it), and its name. */
export const STEPS = SPEED_STEPS, Q16 = SPEED_Q16;
export const NAMES = { "-3": "x 0.5", "-2": "x 0.67", "-1": "x 0.75", 1: "x 1.33", 2: "x 1.5", 3: "x 2" };
export const ratio = (step) => Q16[step] / 65536;
/** How pitch kept is made: the phase vocoder on every stem, overlap-add on every stem, or overlap-add on the drums
 *  (its hits stay sharp) and the vocoder on the rest. */
export const METHODS = ["vocoder", "overlap-add", "overlap-add on drums"];
/** The stretcher's mode (stretch.mjs) for a stem under a method. */
export const modeOf = (method, drums) => (method === "overlap-add" || (method === "overlap-add on drums" && drums) ? "wsola" : "pv");

/** A song's plan: { steps (of STEPS, up), pitch (kept: true; tape-style: false), method (of METHODS) }; anything else
 *  in v is dropped. */
export function plan(v) {
  const steps = STEPS.filter((k) => Array.isArray(v?.steps) && v.steps.includes(k));
  return { steps, pitch: !!v?.pitch, method: METHODS.includes(v?.method) ? v.method : METHODS[0] };
}
/** The plan with a step turned on or off. */
export const toggled = (p, step) => plan({ ...p, steps: p.steps.includes(step) ? p.steps.filter((k) => k !== step) : [...p.steps, step] });

/** A track of n frames at a step: its frames, as the player counts them. */
export const framesAt = speedFrames;
/** A stored track's bytes on the card (4-bit stereo: 505 frames a 512-byte block). */
export const trackBytes = (frames) => Math.ceil(frames / 505) * 512;

/** What a plan adds on the card. stems: each stem's stored frames at x 1; wash: each wash track's stored frames at
 *  x 1 (levels x washed stems; none: no baked wash). A baked speed is the whole song at that speed: every stem's
 *  track and every wash track; and beside the tracks, what the packer adds for them: the table's blocks past the one
 *  a baked wash has anyway, and its empty block (song.mjs tableBlocks, speedPad).
 *  -> { steps: [{ step, bytes, tracks }], table (bytes), bytes (all of it), tracks }. */
export function sizes(p, stems, wash = []) {
  // (the packer's own layout, with the steps and without: what they add is the difference)
  const layout = (steps) => songLayout({ stems, wash: wash.map((f) => trackBytes(f) / 512), washFrames: wash[0] || 0, steps });
  const all = layout(p.steps), n = stems.length + wash.length, sum = (a) => a.reduce((x, y) => x + y, 0);
  const steps = p.steps.map((step, i) => ({ step, tracks: n, bytes: sum(all.speed.slice(i * n, (i + 1) * n)) * 512 }));
  const bytes = (all.total - layout([]).total) * 512;
  return { steps, table: bytes - sum(steps.map((x) => x.bytes)), bytes, tracks: n * p.steps.length };
}
const mib = (b) => `${(b / 1048576).toFixed(1)} mib`;
/** The size line under the keys. */
export function sizeLine(p, z) {
  if (!p.steps.length) return "no speed baked: every step is played live on the device (it resamples; a step with no room is refused).";
  const each = z.steps.map((x) => `${NAMES[x.step]} ${mib(x.bytes)}`).join(" · ");
  return `${p.pitch ? "pitch kept" : "tape-style"} · ${each}${p.steps.length > 1 ? ` · ${mib(z.bytes)} in all` : ""}, ${z.tracks} track${z.tracks === 1 ? "" : "s"}`;
}

/** The packer's options for a plan. made: a pitch-kept plan's tracks, made here: [{ step, stems: [a stem each, as
 *  stored: storedAt()], wash: the wash's tracks at that step or null }]. */
export const forPack = (p, made = null) => (p.steps.length ? { speeds: [...p.steps], speedPitch: p.pitch, ...(made ? { speedTracks: made } : {}) } : {});
/** Why a plan cannot be uploaded, in plain words; "": it can. z: sizes(); blocks: the song's without the speeds; room:
 *  the card's catalog, { entries, end } (null: no card read). The place is looked for as the upload does (allocate). */
export function refusal(p, z, blocks, room = null) {
  if (!p.steps.length || !room) return "";
  const n = blocks + z.bytes / 512; // the image the upload asks the card for, in blocks
  try { allocate(room.entries, n, room.end); return ""; } catch { /* no place for it */ }
  return `the baked speeds are ${mib(z.bytes)}: the song with them is ${mib(n * 512)}, and the card's song region has no place that long. bake fewer speeds, or make room on the card.`;
}

/** x (interleaved stereo int16) at exactly n frames: cut, or silence after it (a stretched track is a frame or two off the player's count). */
export function fit(x, n) {
  if (x.length === 2 * n) return x;
  const y = new Int16Array(2 * n); y.set(x.subarray(0, 2 * n));
  return y;
}
/** A stretched stem (48 kHz, of stem i) as the packer stores that stem at a step: mono, lo-fi and bits as its x 1
 *  track has them (po: the packer's options), of the frames the player counts there. frames: the song's, at 48 kHz. */
export function storedAt(kept, step, frames, po, i) {
  const sh = lofiList(po.lofi)[i], bits = (Array.isArray(po.bits) ? po.bits[i] : po.bits) || 16;
  return fit(lofi(po.mono >> i & 1 ? toMono(kept) : kept, sh, bits), speedFrames(Math.ceil(frames / (1 << sh)), step));
}

// ---- pitch kept: a stem at a step ------------------------------------------------------------------
const CEIL = 0.985, LOOK = 240; // the limiter: no sample over 0.985 of full scale, its gain moved over 5 ms at 48 kHz
const rms2 = (ch) => { let s = 0, n = 0; for (const c of ch) { for (let i = 0; i < c.length; i++) s += c[i] * c[i]; n += c.length; } return n ? Math.sqrt(s / n) : 0; };
const peak2 = (ch) => { let p = 0; for (const c of ch) for (let i = 0; i < c.length; i++) { const a = Math.abs(c[i]); if (a > p) p = a; } return p; };
/** Peaks over the ceiling brought under it, in place: the gain each frame needs, the least of it over the next LOOK
 *  frames (so the gain is down before the peak), smoothed over LOOK frames (no step in the gain). Both channels get
 *  one gain. -> the frames whose gain was under 1. */
export function limit(ch, ceil = CEIL, look = LOOK) {
  const n = ch[0].length, need = new Float32Array(n);
  let any = false;
  for (let i = 0; i < n; i++) { let a = 0; for (const c of ch) a = Math.max(a, Math.abs(c[i])); need[i] = a > ceil ? ceil / a : 1; any ||= a > ceil; }
  if (!any) return 0;
  // the least need over [i, i + look]: a sliding minimum (the indices of a rising run)
  const least = new Float32Array(n), q = new Int32Array(n);
  let head = 0, tail = 0, j = 0;
  for (let i = 0; i < n; i++) {
    for (; j < n && j <= i + look; j++) { while (tail > head && need[q[tail - 1]] >= need[j]) tail--; q[tail++] = j; }
    while (q[head] < i) head++;
    least[i] = need[q[head]];
  }
  // the mean of the least over the look frames before: every one of them covers frame i, so the mean is not over its need
  let sum = 0, count = 0;
  for (let i = 0; i < n; i++) {
    sum += least[i]; if (i >= look) sum -= least[i - look];
    const g = Math.min(need[i], sum / Math.min(i + 1, look));
    if (g < 1) { count++; for (const c of ch) c[i] *= g; }
  }
  return count;
}

/** A stem at a step, pitch kept. pcm: interleaved stereo int16 at 48 kHz (the stem as the packer gets it); mode: the
 *  stretcher's ("pv" | "wsola"). The stretch moves a stem's level and its peaks (measured on a song: about 1 dB
 *  down, peaks up to 3 dB up), so the track is brought to the level of the stem (the tape-style track's level, which
 *  is the stem's) and its peaks under full scale by the limiter: never clipped. -> { pcm (int16, framesAt(n, step)
 *  frames), gain (dB given), limited (frames the limiter touched), peak (dB re full scale, of the track) }. */
export function keptStem(pcm, step, mode, progress) {
  const n = pcm.length >> 1, src = [new Float32Array(n), new Float32Array(n)];
  for (let i = 0; i < n; i++) { src[0][i] = pcm[2 * i] / 32768; src[1][i] = pcm[2 * i + 1] / 32768; }
  const m = framesAt(n, step), made = stretch(src, 65536 / Q16[step], mode, progress), was = rms2(src), is = rms2(made);
  const gain = was > 0 && is > 0 ? was / is : 1;
  for (const c of made) for (let i = 0; i < c.length; i++) c[i] *= gain;
  const limited = limit(made), out = new Int16Array(2 * m), len = Math.min(m, made[0].length);
  for (let i = 0; i < len; i++) for (let c = 0; c < 2; c++) out[2 * i + c] = Math.max(-32768, Math.min(32767, Math.round(made[c][i] * 32768)));
  return { pcm: out, gain: 20 * Math.log10(gain), limited, peak: 20 * Math.log10(Math.max(peak2(made), 1e-9)) };
}
