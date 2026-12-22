// SPDX-License-Identifier: Apache-2.0
// The wash's make-up for the audition, measured off the page's thread and off the audio thread: the same
// measure the bake runs (wash.mjs measureGains), on the same pieces of the stems (gainSegments), so the audition
// has the gains the bake will have. The page (washpanel.mjs) sends
//   { op: "stems", wasm (bytes, the first time), segs ([[Int16Array]]: a stem's pieces), hs }
//   { op: "gains", id, wash ({ levels, lowcut }), shares ([0..1] a stem: its share in the wash, 0: not in it) }
// and hears back { id, gains ([Uint8Array] a stem), ms }. Messages are handled one after the other.
import { washEngine, measureGains } from "./wash.mjs";

let engine = null, segs = [], hs = 0;

async function handle(m) {
  if (m.op === "stems") {
    if (m.wasm) engine = await washEngine(m.wasm);
    segs = m.segs;
    hs = m.hs;
    return;
  }
  const t0 = performance.now();
  const gains = m.shares.map((a, i) => measureGains(engine, m.wash, a > 0 ? segs[i] || [] : [], a, hs));
  postMessage({ id: m.id, gains, ms: Math.round(performance.now() - t0) });
}

let queue = Promise.resolve();
onmessage = ({ data }) => { queue = queue.then(() => handle(data)).catch((e) => postMessage({ error: String(e.message || e) })); };
