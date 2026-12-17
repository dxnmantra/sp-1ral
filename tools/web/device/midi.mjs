// SPDX-License-Identifier: Apache-2.0
// The SP-1 over USB MIDI (sp1-midi, the community firmware by ericlewis): one Web MIDI access for the page, shared by doom's controller
// (doompad.mjs) and the live view of the drawn / rendered device. Listeners are added with
// addEventListener, so neither replaces the other. No sysex: Play / Function send MMC, which is
// sysex, so they don't show (the desktop shell allows "midi" only).

export const SP1 = /sp-1|sp1|stem/i; // MIDI input names that look like an SP-1

let access = null;
/** The page's MIDIAccess (asked for once), or null where Web MIDI is missing or refused. */
export function midiAccess() {
  if (!globalThis.navigator?.requestMIDIAccess) return Promise.resolve(null);
  return (access ??= navigator.requestMIDIAccess().catch(() => null));
}

/**
 * fn(bytes) for every message from an SP-1 input, now and as inputs come and go; onInputs(names)
 * with the SP-1 inputs connected, on every change. -> close() or null (no Web MIDI).
 */
export async function listenSp1(fn, onInputs = () => {}) {
  const a = await midiAccess();
  if (!a) return null;
  const h = (m) => fn(m.data);
  const sp1 = () => [...a.inputs.values()].filter((i) => SP1.test(i.name) && i.state === "connected");
  const hook = () => {
    for (const i of sp1()) {
      i.addEventListener("midimessage", h); // the same h twice is one listener
      i.open().catch(() => {}); // addEventListener, unlike onmidimessage, doesn't open the port
    }
    onInputs(sp1().map((i) => i.name));
  };
  hook();
  a.addEventListener("statechange", hook); // plugged in, or switched app
  return () => {
    for (const i of a.inputs.values()) i.removeEventListener("midimessage", h);
    a.removeEventListener("statechange", hook);
  };
}

export const TRACK_LED = 200 / 255; // sp1-midi app/main.cpp: g_leds.set_track(i, pressed ? 200 : 0)
export const PLAY_LED = 128 / 255; // sp1-midi: play LED 1 (top) at 128 while USB is up

/**
 * MIDI bytes from sp1-midi -> a live-view patch in device.mjs set() form
 * ({fader: {fader_1: 0..1}, down: {track_1: bool}, led: {led_track_1: duty}}), or null.
 * Channel 1 only. CC 1-4 = faders (127 = 1 = top); notes mod 12 = 0..3 = Track 1-4 (any octave),
 * the track LED lit while held.
 */
export function midiView([st, a, b]) {
  if ((st & 0x0f) !== 0) return null;
  const type = st & 0xf0;
  if (type === 0xb0 && a >= 1 && a <= 4) return { fader: { [`fader_${a}`]: b / 127 } };
  const on = type === 0x90 && b > 0, off = type === 0x80 || (type === 0x90 && b === 0);
  const n = a % 12;
  if ((!on && !off) || n > 3) return null;
  return { down: { [`track_${n + 1}`]: on }, led: { [`led_track_${n + 1}`]: on ? TRACK_LED : 0 } };
}

const IDLE = { down: {}, led: { led_play_1: 0 }, active: null };
for (let n = 1; n <= 4; n++) { IDLE.down[`track_${n}`] = false; IDLE.led[`led_track_${n}`] = 0; }

/**
 * Mirror the SP-1 on the page while sp1-midi runs: on the render (pic.set) or on the drawing in
 * `stage`; `tag` shows while an SP-1 input is connected. Asks for MIDI only once it is granted
 * (the desktop shell grants it; a browser after doom asked), so the page never prompts on load.
 */
export async function showLive(stage, pic, tag) {
  const q = (s) => [...stage.querySelectorAll(s)];
  const knobs = q(".knob"), keys = q(".key"), leds = q(".led > i");
  const at = (id) => +id.slice(-1) - 1;
  const apply = (p) => {
    // the render's knobs are static: a moved fader shows its readout instead
    if (pic) return pic.set(p.fader ? { ...p, active: Object.keys(p.fader)[0] } : p);
    for (const [id, v] of Object.entries(p.fader || {})) knobs[at(id)]?.style.setProperty("--v", v);
    for (const [id, d] of Object.entries(p.down || {})) keys[at(id)]?.classList.toggle("down", d);
    for (const [id, d] of Object.entries(p.led || {})) if (id.startsWith("led_track_")) leds[at(id)].style.opacity = d;
  };
  let started = false;
  const start = () => {
    if (started) return;
    started = true;
    listenSp1((m) => { const p = midiView(m); if (p) apply(p); }, (names) => {
      tag.hidden = !names.length;
      apply(names.length ? { led: { led_play_1: PLAY_LED } } : IDLE);
    });
  };
  const perm = await globalThis.navigator?.permissions?.query({ name: "midi" }).catch(() => null);
  if (!perm) return start();
  const go = () => perm.state === "granted" && start();
  perm.addEventListener("change", go);
  go();
}
