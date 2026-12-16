// `doom` in the console: the doomgeneric engine (doom/, GPL-2.0) with Freedoom's data (BSD),
// drawn as colored text into the console. Keys: arrows move, ctrl fires, space opens, shift runs,
// alt strafes, esc is the game's menu, ctrl+c leaves.
export const COLS = 160, ROWS = 54; // 320x200 at 2 x 3.7 pixels per character
const RAMP = " ░▒▓█";
const HINT = '<span class="ansi-0">arrows move · ctrl fire · space open · shift run · alt strafe · 1-7 weapon · '
  + 'tab map · esc menu · ctrl+c quit</span>'; // shade blocks: reads as a picture, not as letters

// Browser key -> doom key (doom/doomkeys.h in doomgeneric).
const KEYS = { ArrowUp: 0xad, ArrowDown: 0xaf, ArrowLeft: 0xac, ArrowRight: 0xae, Control: 0xa3, " ": 0xa2,
  Shift: 0x80 + 0x36, Alt: 0x80 + 0x38, Escape: 27, Enter: 13, Tab: 9, Backspace: 0x7f, ",": 0xa0, ".": 0xa1 };
export const doomKey = (k) => KEYS[k] ?? (k.length === 1 && /[a-z0-9\-=]/i.test(k) ? k.toLowerCase().charCodeAt(0) : 0);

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

/** Start the game in `el`. -> { key(e, down), stop() }; onExit(msg) once it ends. */
export async function startDoom(el, onExit) {
  const base = new URL("./doom/", import.meta.url);
  const wad = await fetch(new URL("freedoom1.wad", base)).then((r) => (r.ok ? r.arrayBuffer() : null), () => null);
  if (!wad) throw new Error("no game data: put freedoom1.wad in tools/web/device/doom/ (freedoom.github.io)");
  const { default: createDoom } = await import(new URL("doom.mjs", base).href);
  let raf = 0, done = false, M;
  const stop = (msg = "doom: bye.") => {
    if (done) return;
    done = true;
    cancelAnimationFrame(raf);
    onExit(msg);
  };
  M = await createDoom({
    locateFile: (f) => new URL(f, base).href,
    print: () => {}, printErr: () => {},
    onFrame: (ptr, w, h) => { el.innerHTML = frameHtml(M.HEAPU32.subarray(ptr >> 2, (ptr >> 2) + w * h), w, h) + HINT; },
    onExit: () => stop(),
    quit: () => stop(),
  });
  M.FS.writeFile("/freedoom1.wad", new Uint8Array(wad));
  M.callMain(["-iwad", "/freedoom1.wad", "-warp", "1", "1", "-skill", "3"]); // straight into a game: its menus are unreadable as text
  const loop = () => {
    if (done) return;
    try { M._doomgeneric_Tick(); } catch (e) { return stop(e && e.name === "ExitStatus" ? "doom: bye." : `doom stopped: ${e.message || e}`); }
    raf = requestAnimationFrame(loop);
  };
  raf = requestAnimationFrame(loop);
  return {
    key(e, down) {
      if (down && e.ctrlKey && e.key.toLowerCase() === "c") return stop();
      const k = doomKey(e.key);
      if (k) M._sprl_key(down ? 1 : 0, k);
    },
    stop,
  };
}
