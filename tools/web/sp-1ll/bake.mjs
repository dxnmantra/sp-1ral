// SPDX-License-Identifier: Apache-2.0
// The studio's bake: the static chain nodes a stem has on at its start (chains.mjs bakeable) rendered into the
// stem's audio before upload by the engine's own effect code (render.wasm sp1ll_bake_*), at the song's engine
// rate (a lo-fi song: 24 kHz), and taken out of its chain record, so the device spends nothing on them. No DOM.
import * as C from "./chains.mjs";
import { lofi as down, isMono, chainRecord, lofiList } from "./song.mjs";

const N = 4096; // render.h SP1LL_BAKE_N
const TYPE = { filter: 1, color: 2, granular: 3, space: 4, "auto-wah": 5, whammy: 6 };

/** Instantiate render.wasm (its bytes) for baking. */
export async function bakeEngine(wasm) {
  const mod = await WebAssembly.compile(wasm), env = {};
  for (const im of WebAssembly.Module.imports(mod)) if (im.kind === "function") env[im.name] = () => 1;
  return (await WebAssembly.instantiate(mod, { env })).exports;
}

/** Node x (chains.mjs node) run over interleaved stereo Int16Array y in place, hs 1 = 24 kHz frames. */
export function bakeNode(w, x, y, hs = 0) {
  new Uint8Array(w.memory.buffer, w.sp1ll_bake_par(), 9).set(x.params);
  if (w.sp1ll_bake_begin(TYPE[x.type] || 0, hs)) throw new Error(`${x.type}: not bakeable`);
  for (let o = 0; o < y.length >> 1; o += N) {
    const n = Math.min(N, (y.length >> 1) - o), buf = new Int16Array(w.memory.buffer, w.sp1ll_bake_buf(), 2 * N);
    buf.set(y.subarray(2 * o, 2 * (o + n)));
    w.sp1ll_bake_run(n);
    y.set(new Int16Array(w.memory.buffer, w.sp1ll_bake_buf(), 2 * n), 2 * o);
  }
  return y;
}

/** pcm (per stem interleaved 48 kHz Int16Array), o: { chains (48 B records or null), macros (25 B or null), roles,
 *  lofi, mono } (packSong's), bake (per stem, at most that many nodes; default all bakeable). Returns { pcm, chains, macros, mono, baked (nodes baked per stem) } for packSong: the
 *  baked stems' audio, records without the baked nodes, macros shifted to match (custom), and o.mono without the
 *  stems a bake made stereo. lofi: a number or 4 (per stem); the nodes run at 24 kHz when every stem is lo-fi
 *  (the device's mix rate), else at 48. A lo-fi stem is baked at 24 kHz and handed back held (each frame twice), which
 *  packSong's lofi() stores as the same 24 kHz frames. */
export function bakeStems(w, pcm, o = {}) {
  const hs = lofiList(o.lofi).slice(0, pcm.length).every(Boolean) ? 1 : 0, chains = [...(o.chains || [])], macros = [...(o.macros || [])], baked = [];
  let mono = o.mono || 0;
  const out = pcm.map((x, i) => {
    const r = chains[i], role = (o.roles || [0, 1, 2, 3])[i];
    const mac = macros[i] && macros[i][0] & 1 ? macros[i] : Uint8Array.from(C.MAC_DEF[role < 4 ? role : 2]);
    const c = r && !C.isDefault(r) ? C.fromRecord(r) : null, m = c ? Math.min(C.bakeable(c, mac), o.bake?.[i] ?? 4) : 0;
    baked.push(m);
    if (!m) return x;
    let y = hs ? down(x, 1, 16) : Int16Array.from(x);
    for (let k = 0; k < m; k++) bakeNode(w, c.nodes[k], y, hs);
    if (hs) { const z = new Int16Array(2 * (y.length >> 1) * 2); for (let k = 0; k < y.length >> 1; k++) z.set([y[2 * k], y[2 * k + 1], y[2 * k], y[2 * k + 1]], 4 * k); y = z.subarray(0, x.length); }
    const b = C.bakeChain(c, mac, m);
    chains[i] = chainRecord(b.chain); macros[i] = b.mac;
    if (!isMono(y)) mono &= ~(1 << i);
    return y;
  });
  return { pcm: out, chains, macros, mono, baked };
}
