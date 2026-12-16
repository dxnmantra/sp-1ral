// `doom` in the console: the doomgeneric engine (doom/, GPL-2.0) with Freedoom's data (BSD),
// drawn into the console as colored text (`doom`) or as pixels (`doompx`). Keys: w/s or up/down walk,
// a/d or left/right turn, q/e strafe, ctrl fires, space opens, shift runs, esc is the game's menu,
// ctrl+c leaves.
import { createDoomAudio } from "./doomaudio.mjs";
import { connectPad } from "./doompad.mjs";

export const COLS = 160, ROWS = 54; // 320x200 at 2 x 3.7 pixels per character
const RAMP = " ░▒▓█";
const HINT = '<span class="ansi-0">w/s walk · a/d turn · q/e strafe · ctrl fire · space open · shift run · '
  + '1-7 weapon · tab map · esc menu · ctrl+c quit</span>'; // shade blocks: reads as a picture, not as letters

// Browser key -> doom key (doom/doomkeys.h in doomgeneric).
const KEYS = { ArrowUp: 0xad, ArrowDown: 0xaf, ArrowLeft: 0xac, ArrowRight: 0xae, Control: 0xa3, " ": 0xa2,
  Shift: 0x80 + 0x36, Alt: 0x80 + 0x38, Escape: 27, Enter: 13, Tab: 9, Backspace: 0x7f, ",": 0xa0, ".": 0xa1,
  w: 0xad, s: 0xaf, a: 0xac, d: 0xae, q: 0xa0, e: 0xa1 }; // wasd + q/e strafe, for keyboards without arrows
export const doomKey = (k) => {
  const l = k.length === 1 ? k.toLowerCase() : k; // shift (run) turns w into W
  return KEYS[l] ?? (l.length === 1 && /[a-z0-9\-=]/.test(l) ? l.charCodeAt(0) : 0);
};

/** One frame (0x00RRGGBB, w x h) -> HTML: a ramp character per cell, colored by its average. */
export function frameHtml(px, w, h, cols = COLS, rows = ROWS) {
  const cw = w / cols, rh = h / rows;
  let out = "";
  for (let r = 0; r < rows; r++) {
    let run = "", runColor = "";
    for (let c = 0; c < cols; c++) {
      let R = 0, G = 0, B = 0, n = 0;
      for (let y = Math.floor(r * rh); y < Math.floor((r + 1) * rh); y++)
        for (let x = Math.floor(c * cw); x < Math.floor((c + 1) * cw); x++, n++) {
          const p = px[y * w + x];
          R += (p >> 16) & 255; G += (p >> 8) & 255; B += p & 255;
        }
      R /= n; G /= n; B /= n;
      const lum = (0.3 * R + 0.59 * G + 0.11 * B) / 255;
      const ch = RAMP[Math.min(RAMP.length - 1, Math.floor(Math.pow(lum, 0.6) * 1.6 * RAMP.length))];
      // the frame's own color, lifted so dark rooms still read on the dark console; 6 steps a channel
      const q = (v) => (Math.min(5, Math.round((Math.min(255, v * 1.7 + 30)) / 51)) * 51).toString(16).padStart(2, "0");
      const color = `#${q(R)}${q(G)}${q(B)}`;
      if (color !== runColor && run) { out += `<span style="color:${runColor}">${run}</span>`; run = ""; }
      runColor = color;
      run += ch === "<" ? "&lt;" : ch === "&" ? "&amp;" : ch;
    }
    out += `<span style="color:${runColor}">${run}</span>\n`;
  }
  return out;
}

/** One frame (0x00RRGGBB) into an RGBA ImageData of the same size. */
export function framePixels(px, img) {
  const d = img.data;
  for (let i = 0, j = 0; i < px.length; i++, j += 4) {
    const p = px[i];
    d[j] = (p >> 16) & 255; d[j + 1] = (p >> 8) & 255; d[j + 2] = p & 255; d[j + 3] = 255;
  }
  return img;
}

/** Start the game in `el` (pixels: a canvas, else text). -> { key(e, down), stop() }; onExit(msg) once it ends. */
export async function startDoom(el, onExit, { pixels = false } = {}) {
  const base = new URL("./doom/", import.meta.url);
  const wad = await fetch(new URL("freedoom1.wad", base)).then((r) => (r.ok ? r.arrayBuffer() : null), () => null);
  if (!wad) throw new Error("no game data: put freedoom1.wad in tools/web/device/doom/ (freedoom.github.io)");
  const { default: createDoom } = await import(new URL("doom.mjs", base).href);
  let raf = 0, done = false, M, ctx, img;
  const audio = createDoomAudio(); // made here: `doom` + Enter is the user gesture audio needs
  const held = new Set();
  const stop = (msg = "doom: bye.") => {
    if (done) return;
    done = true;
    cancelAnimationFrame(raf);
    audio.close();
    pad?.close();
    onExit(msg);
  };
  M = await createDoom({
    locateFile: (f) => new URL(f, base).href,
    print: () => {}, printErr: () => {},
    onFrame: (ptr, w, h) => {
      const px = M.HEAPU32.subarray(ptr >> 2, (ptr >> 2) + w * h);
      if (!pixels) return void (el.innerHTML = frameHtml(px, w, h) + HINT);
      if (!ctx) {
        const cv = Object.assign(document.createElement("canvas"), { width: w, height: h, className: "doom-px" });
        el.replaceChildren(cv, "\n");
        el.insertAdjacentHTML("beforeend", HINT);
        ctx = cv.getContext("2d");
        img = ctx.createImageData(w, h);
      }
      ctx.putImageData(framePixels(px, img), 0, 0);
    },
    onExit: () => stop(),
    ...audio,
    quit: () => stop(),
  });
  M.FS.writeFile("/freedoom1.wad", new Uint8Array(wad));
  // the SP-1 as a controller (doompad.mjs): buttons as keys, fader 1 turns, fader 2 walks
  const pad = await connectPad({
    key: (down, k) => M._sprl_key(down ? 1 : 0, k),
    weapon: (n) => { // press now, release a little later: doom reads the key state when it builds a tic
      M._sprl_key(1, 48 + n);
      setTimeout(() => !done && M._sprl_key(0, 48 + n), 120);
    },
  });
  M.callMain(["-iwad", "/freedoom1.wad", "-warp", "1", "1", "-skill", "3"]); // straight into a game: its menus are unreadable as text
  const loop = () => {
    if (done) return;
    if (pad) {
      const [dx, dy] = pad.frame();
      if (dx || dy) M._sprl_mouse(dx, dy);
    }
    try { M._doomgeneric_Tick(); } catch (e) { return stop(e && e.name === "ExitStatus" ? "doom: bye." : `doom stopped: ${e.message || e}`); }
    raf = requestAnimationFrame(loop);
  };
  raf = requestAnimationFrame(loop);
  return {
    key(e, down) {
      if (down && e.ctrlKey && e.key.toLowerCase() === "c") return stop();
      // held keys: doom needs the press and the release; auto-repeat presses would flood its
      // 64-event queue and lose the release
      if (down && e.repeat) return;
      const k = doomKey(e.key);
      if (!k) return;
      if (down) held.add(k); else held.delete(k);
      M._sprl_key(down ? 1 : 0, k);
    },
    /** The window lost focus: let go of everything held, or it keeps walking/turning. */
    releaseAll() { for (const k of held) M._sprl_key(0, k); held.clear(); },
    stop,
  };
}
