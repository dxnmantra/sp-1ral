// SPDX-License-Identifier: Apache-2.0
// sp-1ll page worker: detection and ADPCM encoding off the page's thread.
//   { op: "detect", id, rhythm, harm, bpb }        -> { id, result }
//   { op: "pack", id, pcm: [Int16Array], opts }     -> { id, image } (+ { id, progress } on the way)
import { detect } from "./detect.mjs";
import { packSong } from "./song.mjs";

self.onmessage = ({ data: m }) => {
  try {
    if (m.op === "detect") self.postMessage({ id: m.id, result: detect(m.rhythm, m.harm, m.bpb) });
    else if (m.op === "pack") {
      const total = m.pcm.length;
      const image = packSong(m.pcm, m.opts, (stem, b, n) => self.postMessage({ id: m.id, progress: (stem + b / n) / total }));
      self.postMessage({ id: m.id, image }, [image.buffer]);
    }
  } catch (e) {
    self.postMessage({ id: m.id, error: e.message });
  }
};
