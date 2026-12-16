// The SP-1 as doom's controller, over USB MIDI (channel 1). Works with apps/midi as it is
// (faders CC 1-4, Track keys notes 60-63, shifted by its octave rocker) and with any app that also
// sends Play / Function / rocker / volume as notes 64-69 (note number mod 12 = 4..9).
//
//   fader 1   turn: middle = straight, up = right, down = left (further = faster)
//   fader 2   walk: middle = stand, up = forward, down = back
//   track 1   fire          track 2   open / use
//   track 3   prev weapon   track 4   next weapon
//   play      fire          function  open / use
//   rocker    strafe left / right      volume -/+  prev / next weapon
//
// Prior art: solderless.engineering also has an SP-1-controlled doom in the browser ("spoom1",
// https://solderless.engineering/doom/). I only found it after starting this one, which was written
// independently; no code from it is used here.

const DEAD = 0.12; // fader dead zone around the middle (fraction of half the travel)
export const TURN = 220, WALK = 50; // full deflection: about doom's fast turn / its max run speed

/** Fader CC value (0-127) -> -1..1 with a dead zone in the middle. */
export function axis(v) {
  const x = (v - 63.5) / 63.5;
  return Math.abs(x) < DEAD ? 0 : Math.sign(x) * ((Math.abs(x) - DEAD) / (1 - DEAD));
}

// note mod 12 -> action
const NOTE = { 0: "fire", 1: "use", 2: "prev", 3: "next", 4: "fire", 5: "use", 6: "strafel", 7: "strafer",
  8: "prev", 9: "next" };
const KEY = { fire: 0xa3, use: 0xa2, strafel: 0xa0, strafer: 0xa1 }; // doomkeys.h

/**
 * MIDI bytes -> actions on `out`: { key(down, code), weapon(n) }; `state` holds the faders and the
 * current weapon (1-7). Returns the updated state. Pure: the page feeds it Web MIDI messages.
 */
export function midiIn([st, a, b], state, out) {
  const type = st & 0xf0;
  if ((st & 0x0f) !== 0) return state; // channel 1 only
  if (type === 0xb0 && a >= 1 && a <= 2) return { ...state, [a === 1 ? "turn" : "walk"]: axis(b) };
  const on = type === 0x90 && b > 0, off = type === 0x80 || (type === 0x90 && b === 0);
  if (!on && !off) return state;
  const act = NOTE[a % 12];
  if (!act) return state;
  if (act === "prev" || act === "next") {
    if (!on) return state;
    const weapon = ((state.weapon - 1 + (act === "next" ? 1 : 6)) % 7) + 1;
    out.weapon(weapon);
    return { ...state, weapon };
  }
  out.key(on, KEY[act]);
  return state;
}

/** Listen to every MIDI input that looks like an SP-1. -> { frame() -> [dx, dy], close() } or null. */
export async function connectPad(out) {
  if (!navigator.requestMIDIAccess) return null;
  let access;
  try {
    access = await navigator.requestMIDIAccess();
  } catch {
    return null;
  }
  let state = { turn: 0, walk: 0, weapon: 2 };
  const onMsg = (m) => { state = midiIn(m.data, state, out); };
  const hook = () => {
    for (const i of access.inputs.values()) i.onmidimessage = /sp-1|sp1|stem/i.test(i.name) ? onMsg : null;
  };
  hook();
  access.onstatechange = hook; // plugged in (or switched app) mid-game
  return {
    frame: () => [Math.round(state.turn * TURN), Math.round(state.walk * WALK)],
    close() { for (const i of access.inputs.values()) i.onmidimessage = null; access.onstatechange = null; },
  };
}
