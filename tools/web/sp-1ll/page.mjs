// SPDX-License-Identifier: Apache-2.0
// sp-1ll page glue: stems -> 48 kHz PCM, detection + overrides, pack in the worker, upload and the
// library over ../sprl.js (window.SPRL, loaded first). Formats and flows: song.mjs.
import * as G from "./song.mjs";
import * as T from "./tune.mjs";

const S = globalThis.SPRL;
const $ = (id) => document.getElementById(id);
const RATE = G.RATE;
const fmtMiB = (b) => (b / 1048576).toFixed(1) + " mib";
const fmtTime = (s) => `${Math.floor(s / 60)}:${String(Math.round(s % 60)).padStart(2, "0")}`;
const say = (id, msg, error = false) => { const el = $(id); el.textContent = msg; el.classList.toggle("error", error); };

// ---- settings (IndexedDB "sp-1ll") ---------------------------------------------------------------
function db() {
  return new Promise((res, rej) => {
    const r = indexedDB.open("sp-1ll", 1);
    r.onupgradeneeded = () => r.result.createObjectStore("settings");
    r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error);
  });
}
async function setting(key, value) {
  const d = await db(), tx = d.transaction("settings", value === undefined ? "readonly" : "readwrite"), st = tx.objectStore("settings");
  const r = value === undefined ? st.get(key) : st.put(value, key);
  return new Promise((res, rej) => { r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
}

// ---- worker ------------------------------------------------------------------------------------
const worker = new Worker(new URL("./worker.mjs", import.meta.url), { type: "module" });
const calls = new Map();
let callId = 0;
worker.onmessage = ({ data: m }) => {
  const c = calls.get(m.id);
  if (!c) return;
  if (m.progress !== undefined) return c.progress?.(m.progress);
  calls.delete(m.id);
  if (m.error) c.rej(new Error(m.error)); else c.res(m);
};
const work = (msg, transfer = [], progress) => new Promise((res, rej) => {
  const id = ++callId;
  calls.set(id, { res, rej, progress });
  worker.postMessage({ ...msg, id }, transfer);
});

// ---- state -------------------------------------------------------------------------------------
const st = {
  stems: [],            // { name, buf (AudioBuffer, 48 kHz), role, trim (dB) }
  det: null,            // detection result
  bpm: 0, bpmHand: false, downbeat: 0, bpb: 4, key: "auto", match: true,
  link: null, transport: null, lib: null, busy: false, taps: [],
  tune: false,          // the installer reaches the tuning record (proto 5)
};

// ---- stems -------------------------------------------------------------------------------------
const ROLE_RE = [/drum|perc|beat|kit/, /bass/, /other|inst|melod|music|accomp|keys|piano|guitar|synth/, /voc|vox|voice|acap|sing/];
function guessRole(name, taken) {
  const n = name.toLowerCase(), i = ROLE_RE.findIndex((re) => re.test(n));
  return i >= 0 && !taken.includes(i) ? i : [0, 1, 2, 3].find((r) => !taken.includes(r)) ?? 0;
}

async function to48k(buf) {
  if (buf.sampleRate === RATE) return buf;
  const ctx = new OfflineAudioContext(2, Math.ceil(buf.duration * RATE), RATE), src = ctx.createBufferSource();
  src.buffer = buf; src.connect(ctx.destination); src.start();
  return ctx.startRendering();
}

async function addFiles(files) {
  const list = [...files].filter((f) => f.size);
  if (st.stems.length + list.length > 4) return say("stem-status", "at most 4 stems.", true);
  say("stem-status", "decoding…");
  try {
    for (const f of list) {
      // decodeAudioData on a 48 kHz context resamples; to48k() covers a browser that doesn't
      const buf = await to48k(await new OfflineAudioContext(2, 1, RATE).decodeAudioData(await f.arrayBuffer()));
      st.stems.push({ name: f.name, buf, role: guessRole(f.name, st.stems.map((s) => s.role)), trim: 0 });
    }
  } catch (e) {
    return say("stem-status", `can't decode that file: ${e.message || e}`.toLowerCase(), true);
  }
  if (!$("title").value && list.length) $("title").value = list[0].name.replace(/\.[^.]+$/, "").replace(/[-_ ]*(drums?|bass|other|vocals?)$/i, "").slice(0, 28);
  stemsChanged();
}

function stemsChanged() {
  const ul = $("stems");
  ul.replaceChildren(...st.stems.map((s, i) => {
    const li = document.createElement("li");
    li.className = "row";
    const name = Object.assign(document.createElement("span"), { textContent: s.name, className: "mono" });
    name.dataset.case = "";
    const role = Object.assign(document.createElement("select"), { ariaLabel: `role of ${s.name}` });
    G.ROLES.forEach((r, k) => role.add(new Option(r, k, false, k === s.role)));
    role.onchange = () => { s.role = +role.value; stemsChanged(); };
    role.hidden = $("mix").checked;
    const trim = Object.assign(document.createElement("input"), { type: "number", step: "0.25", min: "-32", max: "31.75", value: s.trim, ariaLabel: `trim of ${s.name}, db` });
    trim.onchange = () => { s.trim = Math.max(-32, Math.min(31.75, Math.round(+trim.value * 4) / 4 || 0)); trim.value = s.trim; };
    const db = Object.assign(document.createElement("span"), { textContent: "db", className: "muted" });
    const rm = Object.assign(document.createElement("button"), { type: "button", textContent: "remove" });
    rm.onclick = () => { st.stems.splice(i, 1); stemsChanged(); };
    li.append(name, role, trim, db, rm);
    return li;
  }));
  $("mix").disabled = st.stems.length !== 1;
  if (st.stems.length !== 1) $("mix").checked = false;
  const err = stemError();
  const secs = st.stems.length ? Math.max(...st.stems.map((s) => s.buf.length)) / RATE : 0;
  say("stem-status", err || (st.stems.length ? `${st.stems.length} stem${st.stems.length > 1 ? "s" : ""}, ${fmtTime(secs)} at 48 khz.` : "no stems yet."), !!err);
  if (!err && st.stems.length) runDetect(); else { st.det = null; draw(); }
  update();
}

function stemError() {
  if (!st.stems.length) return "";
  if ($("mix").checked) return "";
  const roles = st.stems.map((s) => s.role);
  return new Set(roles).size !== roles.length ? "two stems have the same role; fix one." : "";
}

const mono = (buf) => {
  const l = buf.getChannelData(0), r = buf.numberOfChannels > 1 ? buf.getChannelData(1) : l, out = new Float32Array(buf.length);
  for (let i = 0; i < out.length; i++) out[i] = (l[i] + r[i]) * 0.5;
  return out;
};
const sum = (bufs) => {
  const out = new Float32Array(Math.max(0, ...bufs.map((b) => b.length)));
  for (const b of bufs) { const m = mono(b); for (let i = 0; i < m.length; i++) out[i] += m[i]; }
  return out;
};

async function runDetect() {
  const mix = $("mix").checked, all = st.stems.map((s) => s.buf);
  const drums = !mix && st.stems.find((s) => s.role === 0);
  const harm = mix ? all : st.stems.filter((s) => s.role !== 0).map((s) => s.buf);
  const rhythm = drums ? mono(drums.buf) : sum(all), h = harm.length ? sum(harm) : sum(all);
  say("detect-status", "detecting…");
  const snapshot = st.stems.slice();
  try {
    const { result } = await work({ op: "detect", rhythm, harm: h, bpb: st.bpb }, [rhythm.buffer, h.buffer]);
    if (snapshot.length !== st.stems.length || snapshot.some((s, i) => s !== st.stems[i])) return; // stems changed meanwhile
    st.det = result;
    if (!st.bpmHand) { st.bpm = result.bpm; st.downbeat = result.downbeat; }
    say("detect-status", result.bpm ? "detected. check the grid and the key; fix them here if they're off." : "no steady beat found; type the bpm or tap it.");
  } catch (e) {
    say("detect-status", `detection failed: ${e.message}`.toLowerCase(), true);
  }
  show();
}

// ---- detection display + overrides -----------------------------------------------------------
const keyLabel = (k) => G.keyName(k).replace(/m$/, " minor").replace(/^([a-g]#?)$/, "$1 major");
function fillKeys() {
  const sel = $("key");
  sel.add(new Option("auto", "auto"));
  for (let t = 0; t < 12; t++) for (const m of [0, 0x80]) sel.add(new Option(keyLabel(t | m), t | m));
}

function show() {
  const d = st.det;
  $("bpm").value = st.bpm ? st.bpm.toFixed(2) : "";
  $("bpm-src").textContent = st.bpmHand ? "by hand" : d?.bpm ? "detected" : "";
  $("downbeat").textContent = st.bpm ? `${(st.downbeat / RATE).toFixed(3)} s` : "--";
  $("bpb").value = st.bpb;
  $("key").value = String(st.key);
  $("key-src").textContent = d ? `detected: ${d.keys.map((k) => keyLabel(k.key)).join(", ")} (${Math.round(d.key_conf / 2.54)}%)` : "";
  $("match").checked = st.match;
  draw();
  update();
}

function setBpm(v, hand = true) {
  if (!(v >= 30 && v <= 300)) return;
  st.bpm = Math.round(v * 100) / 100; st.bpmHand = hand;
  show();
}

function nudge(frames) {
  if (!st.bpm) return;
  const bar = Math.round(60 / st.bpm * RATE * st.bpb);
  let d = st.downbeat + frames;
  while (d < 0) d += bar;
  st.downbeat = Math.round(d);
  show();
}

function tap() {
  const t = performance.now();
  if (st.taps.length && t - st.taps.at(-1) > 2000) st.taps = [];
  st.taps = [...st.taps, t].slice(-9);
  if (st.taps.length >= 3) setBpm(60000 * (st.taps.length - 1) / (st.taps.at(-1) - st.taps[0]));
}

function draw() {
  const c = $("wave"), g = c.getContext("2d"), w = c.width, h = c.height;
  g.clearRect(0, 0, w, h);
  if (!st.stems.length) return;
  const len = Math.max(...st.stems.map((s) => s.buf.length)), col = getComputedStyle(c).color;
  g.fillStyle = col; g.globalAlpha = 0.8;
  const chans = st.stems.map((s) => s.buf.getChannelData(0)), step = Math.max(1, Math.floor(len / w));
  for (let x = 0; x < w; x++) {
    let peak = 0;
    const a = Math.floor(x * len / w);
    for (const ch of chans) for (let i = a; i < Math.min(ch.length, a + step); i += 16) peak = Math.max(peak, Math.abs(ch[i]));
    const y = Math.min(1, peak) * (h / 2 - 2);
    g.fillRect(x, h / 2 - y, 1, 2 * y || 1);
  }
  if (!st.match || !st.bpm) return;
  const P = 60 / st.bpm * RATE;
  g.strokeStyle = col;
  for (let k = Math.ceil(-st.downbeat / P), f; (f = st.downbeat + k * P) < len; k++) {
    const x = Math.round(f / len * w) + 0.5, bar = ((k % st.bpb) + st.bpb) % st.bpb === 0;
    g.globalAlpha = bar ? 0.9 : 0.3; g.lineWidth = bar ? 2 : 1;
    g.beginPath(); g.moveTo(x, 0); g.lineTo(x, h); g.stroke();
  }
  g.globalAlpha = 1;
}

// ---- pack + upload -----------------------------------------------------------------------------
function packOptions() {
  const mix = $("mix").checked, order = mix ? st.stems : st.stems.slice().sort((a, b) => a.role - b.role);
  const keyHand = st.key !== "auto";
  const key = keyHand ? +st.key : st.det ? st.det.key : 0;
  let tflags = keyHand ? G.T_KEYHAND : 0, bpm = 0, downbeat = 0, bpb = 4;
  if (st.match && st.bpm) {
    tflags |= G.T_GRID | (st.bpmHand ? G.T_BPMHAND : 0);
    bpm = st.bpm; downbeat = st.downbeat; bpb = st.bpb;
  } else if (!st.match && st.bpmHand && st.bpm) {
    tflags |= G.T_MANUAL; bpm = st.bpm; // no grid; a typed tempo for display/sync only
  }
  return {
    order,
    opts: { title: $("title").value, artist: $("artist").value, bpm, downbeat, beats_per_bar: bpb, key,
      key_conf: keyHand ? 255 : st.det?.key_conf || 0, tflags,
      roles: mix ? [0] : order.map((s) => s.role), names: mix ? ["mix"] : order.map((s) => G.ROLES[s.role]),
      trims: order.map((s) => Math.round(s.trim * 4)) },
  };
}

function pcmOf(buf, frames) {
  const out = new Int16Array(2 * frames), l = buf.getChannelData(0), r = buf.numberOfChannels > 1 ? buf.getChannelData(1) : l;
  for (let i = 0; i < buf.length; i++) {
    out[2 * i] = Math.max(-32768, Math.min(32767, Math.round(l[i] * 32767)));
    out[2 * i + 1] = Math.max(-32768, Math.min(32767, Math.round(r[i] * 32767)));
  }
  return out;
}

async function doUpload() {
  if (st.busy || !st.link) return;
  st.busy = true; update();
  const p = $("progress");
  p.hidden = false; p.value = 0;
  try {
    const { order, opts } = packOptions();
    const frames = Math.max(...order.map((s) => s.buf.length)); // aligned: every stem padded to the longest
    const pcm = order.map((s) => pcmOf(s.buf, frames));
    say("up-status", "encoding…");
    const { image } = await work({ op: "pack", pcm, opts }, pcm.map((x) => x.buffer), (f) => { p.value = f * 0.4; });
    say("up-status", `uploading ${fmtMiB(image.length)}…`);
    const e = await G.upload(S, st.link, image, (stage, done, total) => {
      p.value = stage === "write" ? 0.4 + 0.5 * done / total : stage === "verify" ? 0.9 + 0.08 * done / total : 0.98 + 0.02 * done;
      say("up-status", stage === "write" ? `writing ${fmtMiB(done * 512)} of ${fmtMiB(total * 512)}…` : stage === "verify" ? "verifying…" : "updating the catalog…");
    });
    p.value = 1;
    say("up-status", `uploaded "${e.title || "untitled"}" (${fmtMiB(e.len * 512)}).`);
    $("first-ok").checked = false;
    await refresh();
  } catch (e) {
    say("up-status", `upload stopped: ${e.message}. ${e.catalogKept ? "the song list on the device is unchanged (the previous catalog is still in place)." : "check the song list after reconnecting."}`.toLowerCase(), true);
  } finally {
    st.busy = false; update();
  }
}

// ---- device ------------------------------------------------------------------------------------
async function connect() {
  if (st.busy) return;
  st.busy = true; update();
  try {
    const usb = { usbVendorId: S.USB_VID, usbProductId: S.USB_PID };
    const port = (await navigator.serial.getPorts()).find((p) => { const i = p.getInfo(); return i.usbVendorId === usb.usbVendorId && i.usbProductId === usb.usbProductId; })
      ?? await navigator.serial.requestPort({ filters: [usb] });
    await port.open({ baudRate: 115200 });
    st.transport = S.serialTransport(port);
    st.link = new S.Link(st.transport);
    await st.link.resync();
    const inf = await S.info(st.link);
    S.needSongs(inf);
    st.tune = inf.proto >= 5;
    say("lib-status", `installer ${inf.version} connected.`);
    if (!st.tune) say("tune-status", `installer ${inf.version} can't reach the tuning record; update it (0.6.0 or later).`, true);
  } catch (e) {
    await disconnect();
    say("lib-status", `can't connect: ${e.message}`.toLowerCase(), true);
  } finally {
    st.busy = false; update();
  }
  if (st.link) await refresh();
  if (st.link && st.tune) await tuneRead();
}

async function disconnect() {
  try { await st.transport?.close(); } catch { /* gone */ }
  st.link = st.transport = st.lib = null;
  st.tune = false;
}

// ---- device tuning (tune.mjs) ---------------------------------------------------------------------
const tuneId = (name) => `tune-${name}`;
const tuneValues = () => T.FIELDS.map(([name]) => { const s = $(tuneId(name)).value; return s === "" ? NaN : +s; });

function tuneFields() {
  $("tune-fields").replaceChildren(...T.GROUPS.map(([title, first, last]) => {
    const sec = document.createElement("section");
    sec.append(Object.assign(document.createElement("h3"), { textContent: title }));
    for (const [name, def, lo, hi, units] of T.FIELDS.slice(T.I[first], T.I[last] + 1)) {
      const row = Object.assign(document.createElement("div"), { className: "row" });
      const input = Object.assign(document.createElement("input"), { type: "number", id: tuneId(name), min: lo, max: hi, step: 1, value: def });
      input.oninput = tuneCheck;
      row.append(Object.assign(document.createElement("label"), { htmlFor: input.id, textContent: name, className: "mono" }), input,
        Object.assign(document.createElement("span"), { className: "muted", textContent: `${lo}..${hi} ${units}` }));
      sec.append(row);
    }
    return sec;
  }));
}

function tuneShow(v) {
  T.FIELDS.forEach(([name], i) => { $(tuneId(name)).value = v[i]; });
}

/** After an edit: say why the device would refuse the values, if it would. */
function tuneCheck() {
  const why = T.problem(tuneValues());
  say("tune-status", why ? `can't write: ${why}.` : "edited. write to device to keep it.", !!why);
  update();
}

async function tuneRun(what, fn) {
  if (st.busy || !st.link) return;
  st.busy = true; update();
  try { await fn(); } catch (e) {
    say("tune-status", `${what} failed: ${e.message}.`, true);
  } finally { st.busy = false; update(); }
}

const tuneRead = () => tuneRun("read", async () => {
  const r = await T.read(S, st.link);
  tuneShow(r.values);
  say("tune-status", r.status === T.OK ? "the record on the device." : r.status === T.NONE ? "no record on the device: sp-1ll runs these defaults."
    : r.status === T.CLAMPED ? "the record had values out of range: shown clamped, as sp-1ll uses them (it nacks at boot)."
      : `the record on the device is refused (${r.why}): sp-1ll runs these defaults and nacks at boot.`, r.status === T.BAD);
});

const tuneWrite = () => tuneRun("write", async () => {
  await T.write(S, st.link, tuneValues());
  say("tune-status", "written and read back. sp-1ll uses it from its next start.");
});

const tuneReset = () => tuneRun("reset", async () => {
  await T.reset(S, st.link);
  tuneShow(T.defaults());
  say("tune-status", "record deleted: sp-1ll runs the defaults from its next start.");
});

function tuneExport() {
  const v = tuneValues();
  if (v.some((x) => !Number.isInteger(x))) return say("tune-status", "can't export: every field needs a whole number.", true);
  const a = Object.assign(document.createElement("a"), { download: "sp-1ll-tuning.json",
    href: URL.createObjectURL(new Blob([JSON.stringify(T.toJson(v), null, 1) + "\n"], { type: "application/json" })) });
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
}

async function tuneImport(file) {
  try {
    const v = T.fromJson(JSON.parse(await file.text()));
    tuneShow(v);
    const why = T.problem(v);
    say("tune-status", why ? `imported, but can't write: ${why}.` : "imported. write to device to keep it.", !!why);
  } catch (e) {
    say("tune-status", `can't import that file: ${e.message}.`, true);
  }
  update();
}

async function refresh() {
  if (!st.link) return;
  try {
    st.lib = await G.library(S, st.link);
    say("lib-status", st.lib.active === null ? "no song catalog on this card yet." : `${st.lib.entries.length} song${st.lib.entries.length === 1 ? "" : "s"} (catalog ${"ab"[st.lib.active]}, seq ${st.lib.seq}).`);
  } catch (e) {
    st.lib = null;
    say("lib-status", (e.status === 6 ? "no usable card or song region." : `can't read the library: ${e.message}`).toLowerCase(), true);
    if (e.status === undefined) await disconnect();
  }
  showLib();
}

function showLib() {
  const lib = st.lib;
  $("space").replaceChildren();
  $("songs").replaceChildren();
  if (!lib) return update();
  const sp = G.space(lib.entries, lib.info.data_end);
  for (const [k, v] of [["used", fmtMiB(sp.used)], ["free", fmtMiB(sp.free)], ["region", fmtMiB(sp.total)]])
    $("space").append(Object.assign(document.createElement("dt"), { textContent: k }), Object.assign(document.createElement("dd"), { textContent: v }));
  $("songs").replaceChildren(...lib.entries.map((e, i) => {
    const li = document.createElement("li");
    li.className = "row";
    const t = document.createElement("span");
    t.textContent = `${e.title || "untitled"}${e.artist ? " · " + e.artist : ""} · ${e.flags & G.F_NOGRID ? (e.bpm ? `${e.bpm.toFixed(1)} bpm, no grid` : "no grid") : `${e.bpm.toFixed(1)} bpm`} · ${G.keyName(e.key)} · ${fmtTime(e.duration)} · ${fmtMiB(e.len * 512)}`;
    t.dataset.case = "";
    const del = Object.assign(document.createElement("button"), { type: "button", textContent: "delete" });
    del.onclick = async () => {
      if (del.dataset.armed !== "1") { del.dataset.armed = "1"; del.textContent = "delete: sure?"; return; }
      if (st.busy) return;
      st.busy = true; update();
      try { await G.remove(S, st.link, i); say("lib-status", `deleted "${e.title || "untitled"}".`); } catch (err) {
        say("lib-status", `delete failed: ${err.message}. ${err.status ? "the previous catalog is still in place." : ""}`.toLowerCase(), true);
      } finally { st.busy = false; }
      await refresh();
    };
    li.append(t, del);
    return li;
  }));
  update();
}

function update() {
  const first = !!st.lib && st.lib.active === null;
  $("first").hidden = !first;
  $("refresh").hidden = !st.link;
  $("connect").textContent = st.link ? "connected" : "connect installer…";
  $("connect").disabled = st.busy || !!st.link;
  const ready = st.stems.length && !stemError() && st.lib && !st.busy && (!first || $("first-ok").checked);
  $("upload").disabled = !ready;
  const tuneReady = !!st.link && st.tune && !st.busy;
  $("tune-read").disabled = $("tune-reset").disabled = !tuneReady;
  $("tune-write").disabled = !tuneReady || !!T.problem(tuneValues());
  if (!tuneReady) { $("tune-reset").dataset.armed = ""; $("tune-reset").textContent = "reset to defaults"; }
  for (const id of ["tap", "x2", "half", "bpm"]) $(id).disabled = !st.stems.length;
  for (const id of ["db-beat-", "db-beat+", "db-ms-", "db-ms+", "bpb"]) $(id).disabled = !st.stems.length || !st.match || !st.bpm;
  if (!st.busy && !$("up-status").classList.contains("error") && !/^uploaded/.test($("up-status").textContent))
    say("up-status", ready ? "ready." : !st.lib ? "connect the installer first." : !st.stems.length ? "load stems first." : first && !$("first-ok").checked ? "acknowledge the warning above first." : "fix the stems first.");
}

// ---- wiring ------------------------------------------------------------------------------------
tuneFields();
fillKeys();
$("tune-read").onclick = tuneRead;
$("tune-write").onclick = tuneWrite;
$("tune-reset").onclick = () => {
  const b = $("tune-reset");
  if (b.dataset.armed !== "1") { b.dataset.armed = "1"; b.textContent = "reset: sure?"; return; }
  b.dataset.armed = ""; b.textContent = "reset to defaults";
  tuneReset();
};
$("tune-export").onclick = tuneExport;
$("tune-import").onchange = (e) => { if (e.target.files[0]) tuneImport(e.target.files[0]); e.target.value = ""; };
if (!("serial" in navigator)) { $("unsupported").hidden = false; $("connect").disabled = true; }
$("files").onchange = (e) => { addFiles(e.target.files); e.target.value = ""; };
const drop = document.querySelector(".col.wide");
drop.addEventListener("dragover", (e) => e.preventDefault());
drop.addEventListener("drop", (e) => { e.preventDefault(); addFiles(e.dataTransfer.files); });
$("mix").onchange = stemsChanged;
$("match").onchange = () => { st.match = $("match").checked; show(); };
$("match-default").onchange = () => setting("tempoMatch", $("match-default").checked).catch(() => {});
$("bpm").onchange = () => (+$("bpm").value ? setBpm(+$("bpm").value) : (st.bpm = 0, st.bpmHand = false, show()));
$("tap").onclick = tap;
$("x2").onclick = () => setBpm(st.bpm * 2);
$("half").onclick = () => setBpm(st.bpm / 2);
$("db-beat-").onclick = () => nudge(-60 / st.bpm * RATE);
$("db-beat+").onclick = () => nudge(60 / st.bpm * RATE);
$("db-ms-").onclick = () => nudge(-RATE / 100);
$("db-ms+").onclick = () => nudge(RATE / 100);
$("bpb").onchange = () => { st.bpb = Math.max(1, Math.min(16, Math.round(+$("bpb").value) || 4)); show(); };
$("key").onchange = () => { st.key = $("key").value; show(); };
$("first-ok").onchange = update;
$("upload").onclick = doUpload;
$("connect").onclick = connect;
$("refresh").onclick = refresh;
setting("tempoMatch").then((v) => {
  if (typeof v === "boolean") { $("match-default").checked = v; st.match = v; }
  show();
}).catch(() => show());
