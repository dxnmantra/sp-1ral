// SPDX-License-Identifier: Apache-2.0
// sp-1ll page worker: detection, pitch tracking, stretching and ADPCM encoding off the page's thread.
//   { op: "detect", id, rhythm, harm, bpb }        -> { id, result }
//   { op: "pyin", id, x }                           -> { id, an: { f0, vp } }
//   { op: "stretch", id, channels, alpha, mode }    -> { id, channels } (+ { id, progress })
//   { op: "pack", id, pcm: [Int16Array], opts }     -> { id, image } (+ { id, progress } on the way)
import { detect } from "./detect.mjs";
import { packSong } from "./song.mjs";
import { pyin } from "./notes.mjs";
import { stretch } from "./stretch.mjs";

self.onmessage = ({ data: m }) => {
  try {
    if (m.op === "detect") self.postMessage({ id: m.id, result: detect(m.rhythm, m.harm, m.bpb) });
    else if (m.op === "pyin") { const an = pyin(m.x); self.postMessage({ id: m.id, an }, [an.f0.buffer, an.vp.buffer]); }
    else if (m.op === "stretch") {
      const channels = stretch(m.channels, m.alpha, m.mode, (f) => self.postMessage({ id: m.id, progress: f }));
      self.postMessage({ id: m.id, channels }, channels.map((c) => c.buffer));
    } else if (m.op === "pack") {
      const total = m.pcm.length;
      const image = packSong(m.pcm, m.opts, (stem, b, n) => self.postMessage({ id: m.id, progress: (stem + b / n) / total }));
      self.postMessage({ id: m.id, image }, [image.buffer]);
    }
  } catch (e) {
    self.postMessage({ id: m.id, error: e.message });
  }
};
