// SPDX-License-Identifier: Apache-2.0
// sp-1ll folder import: a picked or dropped folder -> songs (stem groups and loose mixes) -> a queue
// that runs one song after another through the page's own pipeline (page.mjs gives the steps).
import { ROLES, entryFor } from "./song.mjs";

const AUDIO = /\.(wav|flac|mp3|m4a|aac|ogg|opus|aiff?)$/i;
/** A stem's name: "drums.wav", "song - vocals.flac", "song_bass.mp3" (as split.mjs's STEM_NAME). */
const STEM = /(^|[-_ ])(drums?|bass|other|vocals?)$/i;
const roleOf = (w) => ROLES.findIndex((r) => r.startsWith(w.toLowerCase()));

/**
 * entries: [{ path: "folder/sub/file.wav", file }]. Stems that share a folder and a name prefix
 * are one song with roles; every other audio file is one mix. Songs in path order.
 * -> [{ name, kind: "stems" | "mix", files: [{ file, role }], state, why }]
 */
export function group(entries) {
  const out = [], byKey = new Map();
  for (const { path, file } of [...entries].sort((a, b) => (a.path < b.path ? -1 : a.path > b.path ? 1 : 0))) {
    const parts = path.split("/"), base = parts.pop(), name = base.replace(/\.[^.]+$/, "");
    if (base.startsWith(".") || !AUDIO.test(base) || !file.size) continue; // ._ files, covers, notes
    const m = name.match(STEM);
    if (!m) { out.push({ name, kind: "mix", files: [{ file, role: 0 }], state: "queued", why: "" }); continue; }
    const prefix = name.slice(0, m.index).replace(/[-_ ]+$/, "").trim(), key = `${parts.join("/")}\0${prefix}`;
    let s = byKey.get(key);
    if (!s) byKey.set(key, (s = { name: prefix || parts.at(-1) || "untitled", kind: "stems", files: [], state: "queued", why: "" })), out.push(s);
    const role = roleOf(m[2]);
    if (s.files.some((f) => f.role === role)) Object.assign(s, { state: "failed", why: `two ${ROLES[role]} files`, bad: true });
    else s.files.push({ file, role });
  }
  for (const s of byKey.values()) s.files.sort((a, b) => a.role - b.role);
  return out;
}

/** Files under a dropped folder (DataTransferItem.webkitGetAsEntry), as group() takes them. */
export async function walk(entry, out = []) {
  if (entry.isFile) out.push({ path: entry.fullPath.replace(/^\//, ""), file: await new Promise((res, rej) => entry.file(res, rej)) });
  else if (entry.isDirectory) {
    const rd = entry.createReader();
    for (let batch; (batch = await new Promise((res, rej) => rd.readEntries(res, rej))).length;) for (const e of batch) await walk(e, out);
  }
  return out;
}

const FULL = /^no room|catalog is full/;
/** Already on the card: its catalog entry but the place. The uid alone can't tell: a header block ends
 *  in the crc32 of the rest, so the crc32 of the whole block (the uid) is the same for every song. */
const KEYS = ["uid", "len", "bpm", "key", "flags", "duration", "title", "artist"];
const onCard = (lib, image) => { const e = entryFor(image, 0); return lib.entries.some((x) => KEYS.every((k) => x[k] === e[k])); };

/**
 * Run the queue: queued and failed songs, one at a time; done ones stay done (a retry is a second run);
 * a song that can't be one (.bad: two files of a role) stays failed.
 * steps (page.mjs, or a test's fakes):
 *   split(song) -> [{ file, role }]  (desktop only; asked for a mix when song.split)
 *   prepare(song, files) -> { image, heavy }  (decode, detect, pack: the page's pipeline)
 *   library() -> { entries }         (the card's catalog now)
 *   upload(image)                    (G.upload + the page's progress); throws with .stop when the link is gone
 *   changed(song)                    (after every state change)
 *   cancelled() -> bool              (asked between steps)
 * Stops at card full or a lost link (the rest stay queued). -> "done" | "cancelled" | "card full" | "stopped"
 */
export async function run(songs, steps) {
  const set = (s, state, why = "") => { Object.assign(s, { state, why }); steps.changed?.(s); };
  for (const s of songs) {
    if (s.state === "done" || s.bad) continue;
    if (steps.cancelled()) return "cancelled";
    try {
      let files = s.files;
      if (s.kind === "mix" && s.split) { set(s, "splitting"); files = await steps.split(s); }
      if (steps.cancelled()) { set(s, "queued", "cancelled"); return "cancelled"; }
      set(s, "analyzing");
      const { image, heavy } = await steps.prepare(s, files);
      if (steps.cancelled()) { set(s, "queued", "cancelled"); return "cancelled"; }
      if (onCard(await steps.library(), image)) { set(s, "done", "already on the card"); continue; }
      set(s, "uploading", heavy || "");
      await steps.upload(image);
      set(s, "done", heavy || "");
    } catch (e) {
      const msg = String(e.message || e).toLowerCase();
      if (FULL.test(msg)) { set(s, "failed", `card full: ${msg}`); return "card full"; }
      set(s, "failed", msg);
      if (e.stop) return "stopped";
    }
  }
  return "done";
}
