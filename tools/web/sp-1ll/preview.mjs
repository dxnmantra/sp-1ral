// SPDX-License-Identifier: Apache-2.0
// The studio's preview: the song as the device will play it, heard before the upload. The image is the upload's own
// (page.mjs packImage: stretch, bake, lo-fi, mono, ADPCM), played by the device's engine in an AudioWorklet
// (preview-worklet.js -> live.mjs -> render.wasm), live keys and faders from the rendered SP-1 (rack.mjs). An edit
// while it plays: chains and macros alone go to the engine as a new header (playback runs on); anything that changes
// the audio repacks and starts again where it was. The transport sits on the song plate: play, stop, loop, the
// position strip (drag to move, shift + drag marks the loop), the time, the output level.
const RATE = 48000, HOLES = 16;
const $ = (id) => document.getElementById(id);
const time = (f) => { const s = f / RATE; return `${Math.floor(s / 60)}:${(s % 60).toFixed(1).padStart(4, "0")}`; };

let ctx = null, ac = null, node = null, wasm = null;
/** on: playing; pos/frames: song frames; loop [a, b] or null; key: the audio's (ctx.audioKey) the image was packed
 *  for; image: the one playing (its header patched as edits go in); stat: the engine's last report. */
const pv = { on: false, busy: false, pos: 0, frames: 0, loop: null, looping: false, key: "", image: null, stat: null, peak: [0, 0], since: 0 };
export const state = () => pv;
let timer = 0, gen = 0;
const F = () => pv.frames || ctx.frames();

const tell = (t, error = false) => { const b = $("bar"); b.textContent = t; b.classList.toggle("error", error); };
const post = (m, tr) => node?.port.postMessage(m, tr);

async function audio() {
  if (!ac) {
    ac = new AudioContext({ sampleRate: RATE, latencyHint: "interactive" }); // the browser resamples to the device's rate
    await ac.audioWorklet.addModule(new URL("./preview-worklet.js", import.meta.url));
    wasm = await (await fetch(new URL("./render.wasm", import.meta.url))).arrayBuffer();
  }
  if (!node) {
    node = new AudioWorkletNode(ac, "sp1ll-preview", { numberOfInputs: 0, outputChannelCount: [2] });
    node.port.onmessage = ({ data: m }) => heard(m);
    node.connect(ac.destination);
  }
  await ac.resume();
}

// The loads asked of the audio thread (a play, a seek while it plays), counted: it says which load a report is from.
// A report from before the last load, or one that comes in after a stop (it was on its way), is not where the song
// is: taken, the time went back off 0:00.0 after a stop, and a seek's place back to where the song was.
let loads = 0;
function heard(m) {
  if (m.error) { tell(m.error, true); return stop(); }
  if (m.stat && (!pv.on || m.n !== loads)) return;
  if (m.stat) {
    pv.stat = m.stat; pv.pos = m.stat.pos; pv.since++;
    if (m.peak) pv.peak = m.peak;
    ctx.onStat(m.stat);
    draw();
  }
  if (m.reloaded !== undefined) { pv.reloaded = m.reloaded; pv.headers = (pv.headers || 0) + 1; }
  if (m.ended) { pv.pos = 0; stop(); }
}

/** Pack the song as the upload would and start it at frame `at`. */
async function load(at) {
  const g = ++gen;
  pv.busy = true; pv.pos = at; draw(); // (a seek while the song is packed moves pv.pos: the song starts there)
  tell("packing the song as the device gets it…");
  try {
    const { image, key, frames } = await ctx.pack((t) => { if (g === gen) tell(t); }); // (a long pack says what it is at: a stem stretched for a baked speed, a wash baked)
    if (g !== gen) return; // a newer load or a stop came in
    await audio();
    if (g !== gen) return; // (or while the audio came up: a stop pressed then stays a stop, a newer load is the one heard)
    pv.image = image; pv.key = key; pv.frames = frames;
    image.set(ctx.header(image), 0); // (a kept image: the chains and macros as they are now)
    const first = !node.loaded; node.loaded = true;
    post({ op: "load", wasm: first ? wasm.slice(0) : undefined, image: image.slice(0), tune: ctx.tune(), wash: ctx.wash?.(), set: ctx.set?.(), at: pv.pos, frames, faders: ctx.faders(), loop: pv.looping ? pv.loop : null, n: ++loads });
    pv.on = true;
    tell("playing");
    ctx.onState(true);
  } catch (e) {
    tell(`can't play: ${e.message}`, true);
    pv.on = false; ctx.onState(false);
  } finally {
    if (g === gen) { pv.busy = false; draw(); }
  }
}

export function play() { if (!pv.on && !pv.busy && ctx.ready()) load(pv.pos < pv.frames ? pv.pos : 0); }
export function stop() {
  gen++;
  post({ op: "stop" });
  ac?.suspend();
  pv.on = false; pv.busy = false; pv.peak = [0, 0];
  tell("stopped");
  ctx.onState(false);
  draw();
}
/** Move to song frame f (playing: the engine starts there, unless `only` the strip moves; else the next play does). */
export function seek(f, only = false) {
  pv.pos = Math.max(0, Math.min(F() - 1, Math.round(f)));
  if (pv.on && !pv.busy && !only) post({ op: "load", image: pv.image.slice(0), tune: ctx.tune(), wash: ctx.wash?.(), set: ctx.set?.(), at: pv.pos, frames: pv.frames, loop: pv.looping ? pv.loop : null, n: ++loads });
  draw();
}
export function setLoop(a, b) {
  pv.loop = a == null ? null : [Math.max(0, Math.min(a, b)), Math.min(F(), Math.max(a, b))];
  pv.looping = !!pv.loop && pv.loop[1] - pv.loop[0] > RATE / 10;
  post({ op: "loop", loop: pv.looping ? pv.loop : null });
  draw();
}

/** Live input: a key (live.mjs K) or a fader (0..1023) while it plays. */
export const key = (k, down) => pv.on && post({ op: "key", k, down });
export const fader = (n, v) => pv.on && post({ op: "fader", n, v });

/** Something was edited: playing, it reaches the engine (a new header, or a repack where it is). */
export function touch() {
  if (!pv.on) return;
  clearTimeout(timer);
  timer = setTimeout(() => {
    if (!pv.on || pv.busy) return;
    if (ctx.audioKey() === pv.key) { const h = ctx.header(pv.image); pv.image.set(h, 0); post({ op: "header", h }); } else load(pv.pos);
  }, 120);
}

// ---- the transport on the song plate ----
function draw() {
  $("play").setAttribute("aria-pressed", pv.on || pv.busy);
  $("loop").setAttribute("aria-pressed", pv.looping);
  const f = F(), s = $("strip");
  s.style.setProperty("--at", f ? pv.pos / f : 0);
  s.style.setProperty("--la", pv.loop && f ? pv.loop[0] / f : 0);
  s.style.setProperty("--lb", pv.loop && f ? pv.loop[1] / f : 0);
  s.classList.toggle("looped", !!pv.loop);
  s.setAttribute("aria-valuenow", Math.round(pv.pos / RATE));
  s.setAttribute("aria-valuetext", `${time(pv.pos)} of ${time(f)}`);
  $("pv-time").textContent = `${time(pv.pos)} / ${time(f)}`;
  const vu = $("vu");
  pv.peak.forEach((p, c) => {
    const db = p > 0 ? 20 * Math.log10(p) : -99, lit = Math.max(0, Math.min(HOLES, Math.round((db + 48) / 48 * HOLES))); // -48 .. 0 dBFS
    vu.children[c].querySelectorAll("i").forEach((h, i) => { h.className = i < lit ? (i >= HOLES - 1 ? "over" : "on") : ""; });
  });
  vu.dataset.peak = pv.peak.map((p) => p.toFixed(4)).join(" ");
}

function strip() {
  const s = $("strip");
  let a = null, mark = false;
  const at = (e) => { const r = s.getBoundingClientRect(); return Math.max(0, Math.min(1, (e.clientX - r.left) / r.width)) * F(); };
  s.addEventListener("pointerdown", (e) => {
    if (!F()) return;
    s.setPointerCapture(e.pointerId); mark = e.shiftKey; a = at(e);
    if (mark) setLoop(a, a); else seek(a, true);
  });
  s.addEventListener("pointermove", (e) => { if (!s.hasPointerCapture(e.pointerId)) return; if (mark) setLoop(a, at(e)); else seek(at(e), true); });
  s.addEventListener("pointerup", () => { if (!mark && a != null) seek(pv.pos); a = null; }); // the engine moves once, at the drop
  s.addEventListener("keydown", (e) => {
    const d = { ArrowLeft: -1, ArrowRight: 1, PageDown: -10, PageUp: 10 }[e.key];
    if (d) { seek(pv.pos + d * RATE); e.preventDefault(); }
  });
}

/** c: { pack() -> { image, key, frames }, audioKey(), header(image) -> 512 B, tune() -> record bytes, wash() -> the set's wash layer (a set record's first block) or null,
 *  set() -> the set's settings (a set record's first block: the Function + Track mode with them) or null,
 *  faders() -> 4 x 0..1023, frames(), barFrames(), ready(), onStat(stat), onState(on) } */
export function init(c) {
  ctx = c;
  $("play").onclick = () => (pv.on || pv.busy ? stop() : play());
  $("stop").onclick = () => { stop(); pv.pos = 0; draw(); };
  $("loop").onclick = () => {
    if (pv.looping) return setLoop(null);
    const f = F(), bar = ctx.barFrames() || 4 * RATE;
    if (f) setLoop(pv.loop?.[0] ?? pv.pos, pv.loop?.[1] ?? Math.min(f, pv.pos + 4 * bar));
  };
  for (const ch of $("vu").children) for (let i = 0; i < HOLES; i++) ch.append(document.createElement("i"));
  strip();
  draw();
}
export const redraw = () => ctx && draw();
