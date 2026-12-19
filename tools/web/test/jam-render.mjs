// SPDX-License-Identifier: Apache-2.0
// The studio's jam render (../sp-1ll/jam.mjs + render.wasm) from a card image, as a WAV: the
// sim tests check it against the host CLI (apps/sp-1ll/render), byte for byte.
//   node jam-render.mjs <card.img> <render.wasm> <jam lba> <jam blocks> <out.wav> [out.adpcm]
// out.adpcm: the render through the master record's encoder (renderJam's adpcm).
import { openSync, readSync, readFileSync, writeFileSync } from "node:fs";
import { jamBlocks, renderJam, wavBytes } from "../sp-1ll/jam.mjs";

const [img, wasm, lba, len, out, enc] = process.argv.slice(2);
const fd = openSync(img, "r");
const read = async (a, n) => {
  const b = new Uint8Array(n * 512);
  readSync(fd, b, 0, b.length, a * 512);
  return b;
};
const blocks = await jamBlocks(read, +lba, +len);
const { pcm, adpcm, stats } = await renderJam(readFileSync(wasm), blocks, +lba, +len);
writeFileSync(out, wavBytes(pcm));
if (enc) writeFileSync(enc, adpcm);
console.log(JSON.stringify(stats));
