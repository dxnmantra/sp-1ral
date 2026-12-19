// SPDX-License-Identifier: Apache-2.0
// sp-1ll "split into stems": one mix -> drums/bass/other/vocals through the desktop studio's host route
// (tools/desktop/lib.js stemsApi, app://sprl/stems-api/). A browser has no such route: no button there.
import { ROLES } from "./song.mjs";

/** The file's name already says it is a stem (as the page's title cleanup: "song - vocals.wav"). */
const STEM_NAME = /(^|[-_ ])(drums?|bass|other|vocals?)$/i;

/** Show the button: the desktop studio, exactly one file, not ticked "one mix", not named as a stem. */
export const canSplit = (stems, mix, desktop) => desktop && stems.length === 1 && !mix && !!stems[0].file &&
  !STEM_NAME.test(stems[0].name.replace(/\.[^.]+$/, ""));

/** Split `file` (a File or Blob with a name) on the host. onLine(text) gets each progress line.
 *  Resolves to 4 Files named drums.wav, bass.wav, other.wav, vocals.wav; throws with the host's message. */
export async function split(file, onLine, fetchFn = fetch) {
  const r = await fetchFn(`/stems-api/split?name=${encodeURIComponent(file.name || "mix.wav")}`, { method: "POST", body: file });
  if (!r.ok) {
    const e = await r.json().catch(() => ({}));
    throw new Error([e.error || `split failed (${r.status})`, e.install].filter(Boolean).join(": "));
  }
  const rd = r.body.getReader(), dec = new TextDecoder();
  let buf = "", end = null;
  for (let c; !end && !(c = await rd.read()).done;) {
    buf += dec.decode(c.value, { stream: true });
    const lines = buf.split("\n");
    buf = lines.pop();
    for (const l of lines) {
      if (!l) continue;
      const m = JSON.parse(l);
      if (m.line !== undefined) onLine(m.line);
      else end = m;
    }
  }
  if (!end?.done) throw new Error([end?.error || "the split stopped", end?.install].filter(Boolean).join(": "));
  return Promise.all(ROLES.map(async (role) => {
    const s = await fetchFn(`/stems-api/stem/${role}`);
    if (!s.ok) throw new Error(`no ${role} stem from the host`);
    return new File([await s.blob()], `${role}.wav`, { type: "audio/wav" });
  }));
}

/** Stop the running split (the host kills the command; split() then throws "split cancelled"). */
export const cancel = (fetchFn = fetch) => fetchFn("/stems-api/cancel", { method: "POST" });
