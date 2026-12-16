/*
 * Virtual SP-1 preview: pure logic (key map, LED frame diff, input lines), no DOM.
 * Protocol: docs/CONTRACTS.md §7. Served by tools/sprl_sim.py; tested by tools/web/test/run.mjs.
 * Classic script, not an ES module. Browser: window.PREVIEW. Node: require("./preview.js").
 * SPDX-License-Identifier: Apache-2.0
 */
(function (root) {
  "use strict";
  const LEDS = ["track_1", "track_2", "track_3", "track_4", "play_1", "play_2", "play_3", "play_4"];
  const KEYS = ["track_1", "track_2", "track_3", "track_4", "play", "rwd", "fwd", "vol_down", "vol_up", "fn"];
  // KeyboardEvent.key -> bridge key
  const KEYMAP = {
    "1": "track_1", "2": "track_2", "3": "track_3", "4": "track_4", " ": "play", "p": "play",
    "f": "fn", "ArrowLeft": "rwd", "ArrowRight": "fwd", "-": "vol_down", "=": "vol_up", "+": "vol_up",
  };

  /** Input line for a key event, or null if the key is not mapped (or is an auto-repeat). */
  function keyInput(key, down, repeat) {
    const k = KEYMAP[key];
    return k && !repeat ? { key: k, down: !!down } : null;
  }

  function faderInput(n, v) {
    return { fader: n, v: Math.round(Math.min(1, Math.max(0, +v || 0)) * 1000) / 1000 };
  }

  /**
   * Fold one bridge line into state (LED name -> duty 0..1). Returns the LED names whose
   * duty changed (the frame diff); [] for non-LED lines and repeats.
   */
  function applyLine(state, line) {
    if (!line || !LEDS.includes(line.led)) return [];
    const duty = line.period > 0 ? Math.min(1, Math.max(0, line.pulse / line.period)) : 0;
    if (state[line.led] === duty) return [];
    state[line.led] = duty;
    return [line.led];
  }

  /** Display opacity for a duty: off = dim, any light clearly visible (PWM is perceived ~sqrt). */
  function ledOpacity(duty) {
    return duty > 0 ? Math.min(1, 0.35 + 0.65 * Math.sqrt(duty)) : 0.12;
  }

  /** Telemetry: a 0..1 history (oldest first, at most TELE_N) -> polyline points in a 235x32 box. */
  const TELE_N = 48;
  function telePoints(hist) {
    return hist.slice(-TELE_N).map((v, i) => `${i * 5},${(30 - Math.min(1, Math.max(0, v)) * 27).toFixed(1)}`).join(" ");
  }

  const PREVIEW = { LEDS, KEYS, KEYMAP, keyInput, faderInput, applyLine, ledOpacity, TELE_N, telePoints };
  if (typeof module === "object" && module.exports) module.exports = PREVIEW;
  else root.PREVIEW = PREVIEW;
})(typeof globalThis !== "undefined" ? globalThis : this);
