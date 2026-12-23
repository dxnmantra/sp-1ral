// SPDX-License-Identifier: Apache-2.0
// Baked speeds, the studio's side: which of the song speed's steps a song carries its tracks for, tape-style (the
// pitch moves, as the device's own resampling) or pitch kept (a time stretch), what that adds on the card, and the
// pitch-kept tracks themselves. The song format's side (the tracks' place in the image, the header's byte) is
// song.mjs's; this file meets it in one place, forPack() and formatHas(), and knows nothing else of it.
import { stretch } from "./stretch.mjs";

/** The steps, the device's (function + rwd / fwd), and each one's speed: Q16 as the engine counts it, and its name. */
export const STEPS = [-3, -2, -1, 1, 2, 3];
export const Q16 = { "-3": 32768, "-2": 43691, "-1": 49152, 1: 87381, 2: 98304, 3: 131072 };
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
export const framesAt = (n, step) => Math.floor((n * 65536 + Q16[step] - 1) / Q16[step]);
/** A stored track's bytes on the card (4-bit stereo: 505 frames a 512-byte block). */
export const trackBytes = (frames) => Math.ceil(frames / 505) * 512;

/** What a plan adds on the card. stems: each stem's stored frames at x 1; wash: each wash track's stored frames at
 *  x 1 (levels x washed stems; none: no baked wash). A baked speed is the whole song at that speed: every stem's
 *  track and every wash track. -> { steps: [{ step, bytes, tracks }], bytes, tracks }. */
export function sizes(p, stems, wash = []) {
  const all = [...stems, ...wash];
  const steps = p.steps.map((step) => ({ step, tracks: all.length, bytes: all.reduce((a, n) => a + trackBytes(framesAt(n, step)), 0) }));
  return { steps, bytes: steps.reduce((a, x) => a + x.bytes, 0), tracks: steps.reduce((a, x) => a + x.tracks, 0) };
}
const mib = (b) => (b / 1048576).toFixed(1);
/** The size line under the keys. free: bytes left in the card's song region after the song at x 1 (null: no card read). */
export function sizeLine(p, z, free = null) {
  if (!p.steps.length) return "no speed baked: every step is played live on the device (it resamples; a step with no room is refused).";
  const each = z.steps.map((x) => `${NAMES[x.step]} ${mib(x.bytes)}`).join(" · ");
  const over = free !== null && z.bytes > free ? ` · ${mib(z.bytes - free)} mib more than the card's song region holds` : "";
  return `${p.pitch ? "pitch kept" : "tape-style"} · ${each}${p.steps.length > 1 ? ` · ${mib(z.bytes)} mib in all` : " mib"}, ${z.tracks} track${z.tracks === 1 ? "" : "s"}${over}`;
}

// ---- the song format's side: one place -----------------------------------------------------------
/** What the format in this build can carry (G: song.mjs as imported). tape: the steps by number, their tracks made by
 *  the packer from the stored stems (packSong({ speeds, speedPitch })). tracks: tracks handed to it (pitch kept, and
 *  the wash at a step): packSong({ speedTracks }), told by its SPEED_TRACKS. room: the tracks a song can carry beside
 *  its wash's (0: no limit known). */
export const formatHas = (G) => ({ tape: typeof G.speedBits === "function", tracks: G.SPEED_TRACKS === true, room: G.SPEED_TRACKS === true ? 0 : G.BAKE_TRACKS || 0 });
/** The packer's options for a plan. made: the tracks made here, for a format that takes them: [{ step, stems:
 *  [Int16Array, interleaved stereo at 48 kHz, a stem each], wash: the wash's tracks at that step or null }]. */
export const forPack = (p, made = null) => (p.steps.length ? { speeds: [...p.steps], speedPitch: p.pitch, ...(made ? { speedTracks: made } : {}) } : {});
/** Why a plan cannot be uploaded, in plain words; "": it can. has: formatHas(); z: sizes(); washTracks: the wash's
 *  tracks at x 1; free: bytes left on the card after the song at x 1 (null: unknown). */
export function refusal(p, has, z, washTracks = 0, free = null) {
  if (!p.steps.length) return "";
  if (!has.tape) return "baked speeds are not in this build's song format yet: turn the speed keys off to upload.";
  if ((p.pitch || washTracks) && !has.tracks) return `${p.pitch ? "pitch kept speeds" : "a baked wash at a baked speed"} ${p.pitch ? "are" : "is"} not in this build's song format yet (it takes tape-style speeds of a song without a baked wash): ${p.pitch ? "choose tape-style, or " : ""}turn the speed keys off to upload.`;
  if (has.room && washTracks + z.tracks > has.room) return `${z.tracks} speed tracks${washTracks ? ` and ${washTracks} wash tracks` : ""}: a song carries ${has.room} at most. bake fewer speeds.`;
  if (free !== null && z.bytes > free) return `the baked speeds are ${mib(z.bytes)} mib, ${mib(z.bytes - free)} more than the card's song region holds. bake fewer speeds, or make room on the card.`;
  return "";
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
