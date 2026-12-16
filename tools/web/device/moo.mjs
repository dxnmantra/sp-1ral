// moo: the console's easter egg. Type `moo`: ← → fly, hold space to beam cows up, esc leaves.
// Pure game state; page.mjs draws frame() into the console and feeds step() the held keys.
const UFO = ["  _.-^-._  ", " (o o o o) ", "  '-----'  "];
const COW = [" ^__^ ", "(oo)\\_", " || ||"];
const UW = UFO[0].length, CW = COW[0].length;

/** -> { step(held), frame(), score, over, ufoX, cows }. rand: () => [0, 1). */
export function createMoo({ w = 56, h = 14, secs = 45, fps = 15, rand = Math.random } = {}) {
  const top = h - 1 - COW.length; // a standing cow's top row (the ground is the last row)
  const stars = Array.from({ length: 9 }, () => [1 + Math.floor(rand() * 3), Math.floor(rand() * w)]);
  const cow = (x) => ({ x, lift: 0, dir: rand() < 0.5 ? -1 : 1 });
  const g = { score: 0, over: false, ufoX: (w - UW) >> 1, t: 0, flash: 0, beam: false,
    cows: [cow(2), cow(w >> 1), cow(w - CW - 2)] };
  const under = (c) => c.x + 3 >= g.ufoX + 3 && c.x + 3 <= g.ufoX + UW - 4;

  g.step = (held) => {
    if (g.over) return;
    g.t++;
    g.beam = held.has(" ");
    if (held.has("ArrowLeft")) g.ufoX = Math.max(0, g.ufoX - 1);
    if (held.has("ArrowRight")) g.ufoX = Math.min(w - UW, g.ufoX + 1);
    g.cows.forEach((c, i) => {
      if (g.beam && under(c)) {
        if (g.t % 2 === 0) c.lift++;
        if (top - c.lift <= UFO.length) { g.score++; g.flash = 20; g.cows[i] = cow(rand() < 0.5 ? 0 : w - CW); }
        return;
      }
      if (c.lift > 0) { c.lift--; return; } // dropped: falls back down
      if (rand() < 0.03) c.dir = -c.dir;
      if (g.t % 4 === 0) c.x += c.dir;
      if (c.x <= 0 || c.x >= w - CW) { c.x = Math.max(0, Math.min(w - CW, c.x)); c.dir = -c.dir; }
    });
    if (g.flash) g.flash--;
    if (g.t >= secs * fps) g.over = true;
  };

  /** Rows of cells [char, cls] (cls: console color class or ""). */
  g.frame = () => {
    const grid = Array.from({ length: h }, () => Array.from({ length: w }, () => [" ", ""]));
    const put = (r, c, s, cls) => [...s].forEach((ch, i) => {
      if (ch !== " " && r >= 0 && r < h && c + i >= 0 && c + i < w) grid[r][c + i] = [ch, cls];
    });
    for (const [r, c] of stars) put(r, c, (g.t >> 3) % 5 === c % 5 ? "+" : ".", "ansi-0");
    put(0, 0, `score ${g.score}   time ${Math.max(0, secs - Math.floor(g.t / fps))}`, "ansi-0");
    if (g.flash) put(0, w - 5, "moo!", "ansi-b ansi-3");
    for (let c = 0; c < w; c++) put(h - 1, c, ",.'`"[(c * 7 + (c >> 2)) % 4], "ansi-2");
    if (g.beam) for (let r = UFO.length + 1; r < h - 1; r++)
      put(r, g.ufoX + 3, ((r + g.t) % 2 ? ": : :" : " : : "), "ansi-3");
    for (const c of g.cows) COW.forEach((s, i) => put(top - c.lift + i, c.x, s, c.lift ? "ansi-b" : "ansi-7"));
    UFO.forEach((s, i) => put(i + 1, g.ufoX, s, i === 1 && g.beam && g.t % 4 < 2 ? "ansi-3" : "ansi-4"));
    return grid;
  };
  return g;
}
