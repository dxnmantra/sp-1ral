// SPDX-License-Identifier: Apache-2.0
// sp-1ll page worker: detection, pitch tracking, stretching and ADPCM encoding off the page's thread.
//   { op: "detect", id, rhythm, harm, bpb }        -> { id, result }
//   { op: "pyin", id, x }                           -> { id, an: { f0, vp } }
//   { op: "stretch", id, channels, alpha, semis, mode } -> { id, channels } (+ { id, progress })
//   { op: "speed", id, pcm: Int16Array, step, mode } -> { id, pcm, gain, limited, peak } (+ { id, progress })
//   { op: "pack", id, pcm: [Int16Array], opts }     -> { id, image } (+ { id, progress } on the way)
//   { op: "bake", id, wasm, pcm: [Int16Array], opts } -> { id, result: bake.mjs bakeStems }
//   { op: "wash", id, wasm, pcm: [Int16Array at the engine's rate], mask, levels, cut (the cut curve), hs, key } -> { id, tracks: [encoded: a washed stem's levels, then the next one's] } (wash.mjs renderStemBakes)
//   the jam editor's session (jamedit.mjs Session, one at a time):
//   { op: "jam-open", id, wasm?, blocks?, bytes }   -> { id, result: Session.open } (wasm + blocks: a new session)
//   { op: "jam-edit", id, events }                  -> { id, result: Session.open of the saved jam }
//   { op: "jam-play", id, at, n }                   -> { id, pcm }
//   { op: "jam-tracks", id }                        -> { id, tracks }
import { detect } from "./detect.mjs";
import { packSong } from "./song.mjs";
import { encodeStem } from "./adpcm.mjs";
import { pyin } from "./notes.mjs";
import { stretch } from "./stretch.mjs";
import { Session } from "./jamedit.mjs";
import { bakeEngine, bakeStems } from "./bake.mjs";
import { washEngine, renderStemBakes } from "./wash.mjs";
import { bake } from "./settempo.mjs";
import { keptStem } from "./speeds.mjs";

let jam = null;

self.onmessage = async ({ data: m }) => {
  try {
    if (m.op === "detect") self.postMessage({ id: m.id, result: detect(m.rhythm, m.harm, m.bpb) });
    else if (m.op === "pyin") { const an = pyin(m.x); self.postMessage({ id: m.id, an }, [an.f0.buffer, an.vp.buffer]); }
    else if (m.op === "stretch") {
      const channels = bake(stretch, m.channels, m.alpha, m.semis || 0, m.mode, (f) => self.postMessage({ id: m.id, progress: f }));
      self.postMessage({ id: m.id, channels }, channels.map((c) => c.buffer));
    } else if (m.op === "speed") { // a stem at a baked speed's step, pitch kept (speeds.mjs keptStem)
      const r = keptStem(m.pcm, m.step, m.mode, (f) => self.postMessage({ id: m.id, progress: f }));
      self.postMessage({ id: m.id, ...r }, [r.pcm.buffer]);
    } else if (m.op === "pack") {
      const total = m.pcm.length;
      const image = packSong(m.pcm, m.opts, (stem, b, n) => self.postMessage({ id: m.id, progress: (stem + b / n) / total }));
      self.postMessage({ id: m.id, image }, [image.buffer]);
    } else if (m.op === "bake") {
      const result = bakeStems(await bakeEngine(m.wasm), m.pcm, m.opts);
      self.postMessage({ id: m.id, result }, result.pcm.map((x) => x.buffer));
    } else if (m.op === "wash") {
      // a track a washed stem and level, encoded as it is made (the song's worth of them is too much to hold as samples)
      const tracks = renderStemBakes(await washEngine(m.wasm), { levels: m.levels, cut: m.cut }, m.pcm, m.mask, m.amt, m.hs, m.key, (f) => self.postMessage({ id: m.id, progress: f }), (t) => encodeStem(t));
      self.postMessage({ id: m.id, tracks }, tracks.map((x) => x.buffer));
    } else if (m.op === "jam-open") {
      if (m.wasm) jam = new Session(m.wasm, m.blocks);
      self.postMessage({ id: m.id, result: await jam.open(m.bytes) });
    } else if (m.op === "jam-edit") self.postMessage({ id: m.id, result: await jam.edit(m.events) });
    else if (m.op === "jam-play") { const pcm = jam.play(m.at, m.n); self.postMessage({ id: m.id, pcm }, [pcm.buffer]); }
    else if (m.op === "jam-tracks") self.postMessage({ id: m.id, tracks: jam.tracks() });
  } catch (e) {
    self.postMessage({ id: m.id, error: e.message });
  }
};
